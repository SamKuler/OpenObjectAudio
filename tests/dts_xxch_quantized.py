# SPDX-License-Identifier: Apache-2.0
"""Repartition real OxideAV Core codewords into XXCH and compare four named outputs.

The offline helper uses oxideav-dts b37b11b. FFmpeg decodes the original
stereo pairs. The other reference uses the pre-prediction subbands, a
dense cosine matrix and the ETSI FIR prototypes. See dts-independent.md.
"""
import argparse
import hashlib
from itertools import product
import json
from pathlib import Path
import subprocess
from typing import NamedTuple

import numpy as np

from dts_core_reference import core_frames
from dts_xxch_reference_extensions import block, byte_pack, embed_xxch, protected, set_header, xxch_frame
from extract_dts_tables import PDF_SHA256, indexed_rows
from extract_etsi_tables import checked
from fixtures.dts_embedded import CLOCKS, RATE_FIELDS, bits, multiplex
from streams_oracle import worker

AUS = 18
ROLES = ['FL', 'FR', 'Lsr', 'Rsr']
MASKS = (2, 4, 128, 256)
# Source stereo pairs A0/A1 and B0/B1 in canonical playback order.
ORDERS = dict(pair=(0, 1, 2, 3), split=(0, 1, 2, 3), reverse=(0, 1, 3, 2), core=(0, 2, 3, 1))


def signal(pair):
    # Different low-frequency probes. The upper bands are deliberately
    # correlated with different gains so JOINX carries a measurable signal.
    t = np.arange(512 * (AUS - 1)) * (2 * np.pi / 48000)
    burst = np.where(np.arange(len(t)) % 1800 < 900, 1, .004)
    high = (.011 * np.sin(t * (20403 - pair * 150) + .1) +
            .005 * np.sin(t * (23212 - pair * 126) + .45) +
            .013 * np.sin(t * (14312 + pair * 33)) * burst)

    def channel(k):
        f = pair * 79 + k * 27
        return (.115 * np.sin(t * (391 + f) + .6 * k) + .039 * np.sin(t * (2534 + f * 3) + .3 * k) +
                .044 * np.sin(t * (6084 - f * 2) + .3 * k + .1) + high * (1 + .71 * k))

    pcm = np.column_stack([channel(0), channel(1)])
    return np.pad(pcm * 2**31, ((512, 0), (0, 0))).astype('<i4')


def encode(codec, pcm, rate, bitrate, filts, joint, scales):
    command = [codec, 'encode', str(rate), str(bitrate), str(filts), str(joint), scales, str(pcm.shape[1])]
    return subprocess.check_output(command, input=pcm.tobytes())


class Channel(NamedTuple):
    header: list
    audio: list


def planes(codec, data):
    lengths = subprocess.check_output([codec, 'ranges'], input=data).splitlines()
    result = []
    for frame, row in zip(core_frames(data), lengths, strict=True):
        # Original AMODE 2, both SUM flags clear and HFLAG set.
        assert (int.from_bytes(frame[7:9], 'big') >> 6) & 63 == 2
        assert not frame[12] & 0x30 and frame[10] & 1
        text = bits((8 * len(frame), int.from_bytes(frame, 'big')))
        pos = 111  # End of PCHS in this encoder's BE16 format.

        def take(n):
            nonlocal pos
            pos += n
            return text[pos - n:pos]

        pair = [Channel([], []), Channel([], [])]
        # Table 5-21. ADJ occurs only when SEL selects an entropy code.
        selectors = (1, 2, 2, 2, 2, 3, 3, 3, 3, 3)
        for width in (5, 5, 3, 2, 3, 3, *selectors):
            for ch in pair:
                ch.header.append(take(width))
        for k, width in enumerate(selectors, 6):
            for ch in pair:
                ch.header.append(take(0 if ch.header[k] == '1' * width else 2))
        partition = take(5)
        assert partition == '01000'  # Two subsubframes, no partial block.
        for i, length in enumerate(json.loads(row)):
            pair[i % 2].audio.append(take(length))
        sync = take(16)
        assert sync == '1' * 16 and '1' not in text[pos:]
        result.append(pair)
    return result


def interleave(fields):
    return ''.join(''.join(row) for row in zip(*fields, strict=True))


def coded(pair):
    header = interleave([ch.header for ch in pair])
    audio = interleave([ch.audio for ch in pair])
    return header, audio + '1' * 16


def primary(original, pair):
    # A0, B0 form a new primary pair when B1 references the Core.
    header, audio = coded(pair)
    text = bits((8 * len(original), int.from_bytes(original, 'big')))[:111] + header + '01000' + audio
    return byte_pack(text, len(original))


def unpack(text, width):
    return [int(text[i:i + width], 2) for i in range(0, len(text), width)]


def reference_tables(codec, pdf):
    doc = checked(pdf.read_bytes(), PDF_SHA256, pdf)
    text = subprocess.check_output(['pdftotext', '-layout', '-enc', 'UTF-8', '-', '-'], input=doc).decode()
    annex = text.rpartition('Annex D (normative):')[-1].replace(',', '.')
    fir = np.array(indexed_rows(annex, 'D.8', 5, 512), float)
    x96 = np.array(indexed_rows(annex, 'D.9', 2, 1024, first=1), float).ravel()
    scales = np.array([float(r[0]) for r in indexed_rows(annex, 'D.1.1', 3, 64)[:63]])
    books = np.frombuffer(subprocess.check_output([codec, 'books'], input=b''), '<f8')
    return (fir[:, 1], fir[:, 0], x96), scales, books[:16384].reshape(-1, 4), books[16384:].reshape(-1, 32)


def synthesize(bands, taps):
    # C.3.6, D.8 and D.9. Direct DCT-IV and a 16-block convolution.
    n = bands.shape[-1]
    k = np.arange(n) + .5
    dct = np.sqrt(2/n) * np.cos(np.outer(k, k) * np.pi/n)
    z = bands.reshape(-1, bands.shape[-2], n) @ dct
    pcm = np.zeros_like(z)
    for age, h in enumerate(taps.reshape(16, n)):
        x = z[:len(z) - age]
        pcm[age:] += ((x if age % 2 == 0 else -x) - x[..., ::-1]) * h
    return pcm.transpose(0, 2, 1).reshape(-1, bands.shape[-2]) * (512 if n == 64 else 128 * np.sqrt(2))


def predict(residual, pvq, joins=None, keep=True, source=None):
    # C.3.3–4. Keep a second model where the jointly copied bands reach
    # synthesis but their four most recent samples do not reach prediction.
    y = np.zeros((4 + AUS * 16, *residual.shape[2:]))
    rendered = np.zeros_like(residual)
    for i in range(AUS):
        start = 4 + 16 * i
        for m in range(16):
            t = start + m
            y[t] = residual[i, m] + np.einsum('knm,nmk->nm', y[t-4:t][::-1], pvq[i])
        rendered[i] = y[start:start+16]
        if joins and joins[i] is not None:
            lower, upper, gains = joins[i]
            src = rendered[i, :, 0] if source is None else source[i]
            rendered[i, :, 1, lower:upper] = src[:, lower:upper] * gains
            if keep:
                y[start:start+16] = rendered[i]
    return rendered


def low_bands(codec, data, frames, adpcm):
    values = subprocess.check_output([codec, 'residual'], input=data)
    residual = np.frombuffer(values, '<f8').reshape(AUS, 2, 16, 32).transpose(0, 2, 1, 3)
    coeff = np.zeros((AUS, 2, 32, 4))
    joins = [None] * AUS
    for i, pair in enumerate(frames):
        for k, ch in enumerate(pair):
            pmode, codes = ch.audio[:2]
            selected = [n for n, p in enumerate(pmode) if p == '1']
            coeff[i, k, selected] = adpcm[unpack(codes, 12)]
        tail = pair[1].audio[5]
        if tail:
            assert pair[1].header[2] == '001' and tail[:3] == '110'
            lower, upper = (len(pair[k].audio[0]) for k in (1, 0))
            levels = unpack(tail[3:], 7)
            assert len(levels) == upper - lower > 0
            joins[i] = lower, upper, 10**(np.array(levels) / 40)
    return residual, coeff, joins


def high_bands(scales, adpcm, vectors, count=4):
    # Table 6-10. Here each X96 band contains 16 samples. Change bandwidth
    # independently by speaker and include transitions from no high band.
    residual = np.zeros((AUS, 16, count, 32))
    coeff = np.zeros((AUS, count, 32, 4))
    frames = []
    for i in range(AUS):
        channels = []
        for ch in range(count):
            end = (32, 33, 40, 49, 64, 64, 57, 64, 63)[(i + 3 * ch) % 9]
            fields = [''] * 7  # PMODE, PVQ, ABITS, SCALES, HFREQ, two scalar groups
            for b in range(32, end):
                predicted = (ch + b + i) % 4 != 1
                fields[0] += str(int(predicted))
                if predicted:
                    index = (ch + 3 * b + i) % 6
                    fields[1] += bits((12, index))
                    coeff[i, ch, b-32] = adpcm[index]
                scale = 22 + (ch + b) % 7
                fields[3] += bits((6, scale))
                if (ch + b + i) % 3 != 1:
                    index = (i * 198 + ch * 71 + 17 * b) % 1024
                    fields[2] += '001'
                    fields[4] += bits((10, index))
                    row = vectors[index, :16]
                else:
                    # ABITS96=3 selects unit-step, five-level block codes.
                    fields[2] += '011'
                    row = np.zeros(16, dtype=int)
                    for k in (0, 1):
                        row[8 * k + (b + ch + i + 3 * k) % 8] = (-1)**(b+i)
                        fields[5+k] += block(row[k*8:k*8+8])
                residual[i, :, ch, b-32] = scales[scale] * row
            channels.append(Channel([bits((6, end-1)), '000', '101', '111', '1' * 12], fields))
        frames.append(channels)
    return frames, predict(residual, coeff)


def x96(channels, cuts=0):
    # All eight contiguous partitions of four transmitted channels.
    groups = [[]]
    for i, channel in enumerate(channels):
        if i and cuts & (1 << (i-1)):
            groups.append([])
        groups[-1].append(channel)
    sets = []
    for group in groups:
        header, audio = coded(group)
        sets.append(set_header('0' + header) + byte_pack(audio))
    size = (45 + 15 * len(sets) + 7) // 8 + 2
    head = bits((32, 0x1d95f262), (6, size-1), (4, 8), (1, 1), (2, len(sets)-1))
    head += ''.join(bits((12, len(part)-1)) for part in sets)
    head += ''.join(bits((3, len(g)-1)) for g in groups)
    return protected(head, 4) + b''.join(sets)


def pad(data):
    return data + bytes(-len(data) % 4)


def packet(core, rate, xx=b'', hi=b'', embedded=False, primaries=2):
    # ExSS 0. Core Ls/Rs become Lss/Rss when rear surrounds are added.
    mask = 1
    if embedded:
        core = embed_xxch(pad(core), pad(xx))
        mask = 3
        if not hi:
            return core
    sizes, payload = '', b''
    for flag, component, width in ((64, b'' if embedded else xx, 14), (128, hi, 12)):
        if component:
            part = pad(component)
            mask |= flag
            payload += part
            sizes += bits((width, len(part)-1))
    code, clock = RATE_FIELDS[rate * (2 if hi else 1)]
    channels = primaries + 2 * bool(xx)
    groups = {2: 2, 4: 6, 5: 7}[primaries]
    if xx:
        groups = (groups & 3) | 0x40 | (0x800 if primaries >= 4 else 0)
    desc = bits((3, 0), (5, 23), (4, code), (8, channels-1), (1, 1))
    desc += '0' * ((channels > 2) + (channels > 6))
    desc += bits((1, 1), (2, 2), (12, groups), (7, 0), (12, mask)) + sizes
    return pad(core) + multiplex([(desc, payload)], order=[0], masks=[1], links=[0],
                                 clock=clock, ticks=512 * CLOCKS[clock] // rate)


def extensions(rears, groups, fold, primary_mask=6):
    # Table 6-23. A second set contributes to both front channels and the
    # first set. Its target order follows the speaker bits.
    payload, stages = [], []
    for j, group in enumerate(groups):
        header = bits((3, len(group)-1), (5, sum(MASKS[k] for k in group) >> 6))
        if not fold:
            header += '0'
        else:
            if len(group) == 2:
                scale, rows = 59, [[(0, 48), (1, 121)], [(0, 43), (1, 101)]]
            elif not j:
                scale, rows = 55, [[(0, 49), (1, 118)]]
            else:
                scale, rows = 57, [[(0, 43), (1, 111), (groups[0][0], 45)]]
            header += '11' + bits((6, scale))
            header += ''.join(bits((11, sum(MASKS[k] for k, _ in row))) for row in rows)
            header += ''.join(bits((7, c)) for row in rows for _, c in row)
            stages.append((scale, group, rows))
        config, audio = coded([rears[c - 2] for c in group])
        payload.append(set_header(header + config) + byte_pack(audio))
    return xxch_frame(payload, 11, primary_mask), stages


def inverse(samples, stages):
    # The selected six-bit codes index every fourth row of the final
    # D.11 region. That is a half-dB step with a special equal-power row.
    def gain(code):
        return np.sqrt(.5) if code == 55 else 10**((code - 61) / 40)

    x = samples.copy()
    for scale, group, rows in stages:
        inv = round(65536 / gain(scale))
        sources = [x[:, k].copy() for k in group]
        targets = set()
        for source, row in zip(sources, rows):
            for target, code in row:
                if target not in targets:
                    x[:, target] = np.floor(x[:, target] * inv / 65536 + .5)
                    targets.add(target)
                level = round(32768 * gain(code & 63)) * (1 if code & 64 else -1)
                weight = np.floor(level * inv / 65536 + .5)
                x[:, target] -= np.floor(source * weight / 32768 + .5)
        x = np.clip(x, -8388608, 8388607)
    return x


def snr(ref, actual):
    return 10 * np.log10(np.sum(ref**2, axis=0) / np.sum((ref - actual)**2, axis=0))


def fixed(ffmpeg, data, count=2):
    raw = subprocess.check_output([ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-flags', '+bitexact',
                                   '-f', 'dts', '-i', 'pipe:0', '-f', 's32le', 'pipe:1'], input=data)
    return np.frombuffer(raw, '<i4').reshape(-1, count) / 256


def decode(args, data, rate, roles, joint=None, skip=0):
    options = ('--joint-coding', joint) if joint else ()
    raw, info = worker(args.tool, 'dts-hra' if joint else 'dts-core', data, 'decode',
                       options=options + ('--preroll', str(skip)))
    assert (info['speakers'], info['sample_rate'], info['frames'], info['fallback_units']) == (
        roles, rate, (AUS-skip) * (1024 if rate > 48000 else 512), 0)
    return np.frombuffer(raw, '<f4').reshape(-1, len(roles)) * 2**23


def groups_for(variant, channels, i):
    if variant == 'pair':
        return [(2, 3)]
    # A joint target must follow its source. Independent intervals
    # alternate between the opposite wire order and a single stereo set.
    order = (3, 2) if variant == 'reverse' else (2, 3)
    if not any(ch.audio[5] for ch in channels):
        if i % 6 == 4:
            return [(2, 3)]
        if i % 3 == 1:
            order = order[::-1]
    return [(k,) for k in order]


class Reference(NamedTuple):
    packets: list
    channels: list
    summary: dict
    low: np.ndarray
    base: tuple
    doubled: tuple


def pair_matrix(args, front, rear, high, tables, filts):
    # In this layout B0 is S, carried by the last Core channel. B1
    # imports its upper bands from S before C.3.5 restores L and R.
    m, s = front.low[:, :, 0], rear.low[:, :, 0]
    coded_rear = low_bands(args.codec, b''.join(rear.packets), rear.channels, tables[2])
    wrong_rear = predict(*coded_rear, source=m-s)
    inputs = np.concatenate((front.low, rear.low), axis=2)
    inputs[:, :, 0], inputs[:, :, 2] = m+s, m-s
    taps = tables[0][2 if high is not None else filts]
    if high is not None:
        inputs = np.concatenate((inputs, high), axis=3)
        inputs[:, :, 0, 32:] = high[:, :, 0] + high[:, :, 2]
        inputs[:, :, 2, 32:] = high[:, :, 0] - high[:, :, 2]
    reference = synthesize(inputs, taps)
    # Counterexamples use the decoded R as a joint source, and add the
    # X96 upper bands after the stereo matrix instead of before it.
    inputs[:, :, 3, :32] = wrong_rear[:, :, 1]
    if high is not None:
        inputs[..., 32:] = high
    return reference.reshape(AUS, -1, 4), synthesize(inputs, taps).reshape(AUS, -1, 4)


def compare(args, front, rear, variant, rate, high, fixed_pcm, direct, embedded, contrary=None):
    order = ORDERS[variant]
    packets, exact, model, source_control, order_control = [], [], [], [], []
    for i, (a, b) in enumerate(zip(front.channels, rear.channels)):
        channels = [(a + b)[k] for k in order]
        core = primary(front.packets[i], channels[:2]) if variant == 'core' else front.packets[i]
        if contrary is not None:
            core = core[:8] + bytes([core[8] | 0x40]) + core[9:]  # AMODE 2 to 3
        groups = groups_for(variant, channels, i)
        xx, stages = extensions(channels[2:], groups, i % 3 != 0)
        hi = b''
        if high:
            wire = [0, 1] + [c for group in groups for c in group]
            hi = x96([high[i][order[k]] for k in wire], i % 8)
        packets.append(packet(core, rate, xx, hi, embedded))
        exact.append(inverse(fixed_pcm[i][:, order], stages))
        model.append(inverse(direct[i][:, order], stages))
        if contrary is not None:
            # Isolate the two controls before the inverse downmix can
            # propagate a rear discrepancy to the front channels.
            alternate = contrary[i][:, order]
            source_control.append(inverse(alternate, stages)[:, 2])
            if high:
                alternate[:, 2:] = direct[i][:, order[2:]]
                order_control.append(inverse(alternate, stages)[:, :2])
    data = b''.join(packets)
    joint = 'local' if variant == 'pair' else 'dca'
    clock = rate * (2 if high else 1)
    pcm = decode(args, data, clock, ROLES, joint)
    # FFmpeg references each original pair. In the matrix variant only
    # the rear pair retains the original synthesis inputs.
    first = 2 if source_control else 0
    np.testing.assert_array_equal(pcm[:, first:], np.vstack(exact)[:, first:])
    skip = 7 if embedded else 13
    tail = decode(args, data, clock, ROLES, joint, skip)
    np.testing.assert_array_equal(tail, pcm[-len(tail):])
    direct_db = snr(np.vstack(model), pcm)
    assert np.min(direct_db) > 85, direct_db
    result = dict(variant=variant, rate=clock, embedded=embedded, direct_db=direct_db.tolist(),
                  samples=pcm.size, preroll_samples=tail.size, sha256=hashlib.sha256(data).hexdigest())
    if source_control:
        wrong = snr(np.concatenate(source_control), pcm[:, 2])
        assert wrong < 60, wrong
        result.update(variant='matrix', wrong_source_db=wrong)
    if order_control:
        wrong = snr(np.vstack(order_control), pcm[:, :2])
        assert max(wrong) < 60, wrong
        result['wrong_order_db'] = wrong.tolist()
    return result


def reference(args, source, rate, filts, tables, high, start, switched):
    data = b''.join(source)
    frames = planes(args.codec, data)
    residual, coeff, joins = low_bands(args.codec, data, frames, tables[2])
    low = predict(residual, coeff, joins)
    model = synthesize(low, tables[0][filts])
    actual = decode(args, data, rate, ROLES[:2])
    reference_pcm = fixed(args.ffmpeg, data)
    np.testing.assert_array_equal(actual, reference_pcm)
    rust = subprocess.check_output([args.codec, 'decode'], input=data)
    stock = np.frombuffer(rust, '<i4').reshape(-1, 2) / 256
    alt = synthesize(predict(residual, coeff, joins, keep=False), tables[0][filts]) if switched else model
    native_db = snr(model, actual)
    rust_db = snr(alt, stock)
    assert min(*native_db, *rust_db) > 85, (native_db, rust_db)
    extra = {}
    if switched:
        # Which of the copied bands carries a four-sample predictor into
        # the next AU? A low SNR against the other model isolates this branch.
        hits = sum(frames[i][1].audio[0][j[0]:j[1]].count('1')
                   for i, j in enumerate(joins[:-1], 1) if j is not None)
        cross = [snr(alt, actual)[1], snr(model, stock)[1]]
        assert hits and max(cross) < 60, (hits, cross)
        extra = dict(joint_to_predicted=hits, contrary_db=cross)
    result = dict(sha256=hashlib.sha256(data).hexdigest(), core_db=native_db.tolist(), oxide_db=rust_db.tolist(),
                  huff=sum(int(c.header[4], 2) < 5 for pair in frames for c in pair),
                  predictors=int(np.count_nonzero(np.any(coeff, axis=-1))),
                  vectors=sum(len(c.audio[6])//10 for pair in frames for c in pair),
                  joint_aus=sum(j is not None for j in joins), **extra)
    hi_frames, hi_samples = high
    stream = b''.join(packet(core, rate, hi=x96(rows[start:start+2]))
                      for core, rows in zip(source, hi_frames))
    combined = synthesize(np.concatenate((low, hi_samples[:, :, start:start+2]), axis=-1), tables[0][2])
    return Reference(source, frames, result, low, (reference_pcm, model), (fixed(args.ffmpeg, stream), combined))


def measurements(args, front, rear, rate, filts, tables, high, switched):
    for doubled in (False, True):
        ref = (front.doubled, rear.doubled) if doubled else (front.base, rear.base)
        fixed_pcm, direct = (np.column_stack(p).reshape(AUS, -1, 4) for p in zip(*ref))
        layers = high[0] if doubled else None
        for variant, embedded in product(ORDERS, (False, True)):
            yield compare(args, front, rear, variant, rate, layers, fixed_pcm, direct, embedded)
        if switched:
            model, wrong = pair_matrix(args, front, rear, high[1] if doubled else None, tables, filts)
            for embedded in (False, True):
                yield compare(args, front, rear, 'core', rate, layers, fixed_pcm, model, embedded, wrong)


def verify(args):
    tables = reference_tables(args.codec, args.pdf)
    high = high_bands(*tables[1:])
    for rate, filts, scales in product((44100, 48000), (0, 1), ('linear', 'huff')):
        def stereo(pair, bitrate, joint):
            data = encode(args.codec, signal(pair), rate, bitrate, filts, joint, scales)
            return core_frames(data)

        front = reference(args, stereo(0, 384000, 'off'), rate, filts, tables, high, 0, False)
        for bitrate in (128000, 192000):
            plain, coupled = stereo(1, bitrate, 'off'), stereo(1, bitrate, 15)
            switched = [plain[i] if i % 3 == 1 else coupled[i] for i in range(AUS)]
            for mode, source in [('plain', plain), ('joint', coupled), ('switch', switched)]:
                rear = reference(args, source, rate, filts, tables, high, 2, mode == 'switch')
                assert rear.summary['joint_aus'] == dict(plain=0, joint=AUS, switch=12)[mode]
                assert rear.summary['predictors'] and (bitrate != 128000 or rear.summary['vectors'])
                tests = measurements(args, front, rear, rate, filts, tables, high, mode == 'switch')
                yield dict(rate=rate, filts=filts, scales=scales, bitrate=bitrate, mode=mode,
                           front=front.summary, rear=rear.summary, measurements=list(tests))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams with native Core VQ and HRA')
    parser.add_argument('codec', type=Path, help='offline Rust helper from fixtures/dts_subband_reference.rs')
    parser.add_argument('pdf', type=Path, help='TS 102 114 V1.6.1')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    for result in verify(parser.parse_args()):
        print(json.dumps(result), flush=True)
