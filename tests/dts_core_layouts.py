# SPDX-License-Identifier: Apache-2.0
"""Compare libdcaenc v3 Core with FFmpeg, dcadec and direct LFE convolution.

See docs/formats/dts-independent.md for the optional offline build and inputs.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np

from cli_tests import get_bits
from dts_core_reference import encode_dcaenc, load_dcaenc, packet_reference
from dts_corpus import SPEAKERS

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'python'), str(ROOT / 'tools')]
import ooa  # noqa: E402
from extract_dts_tables import PDF_SHA256, indexed_rows  # noqa: E402
from extract_etsi_tables import checked  # noqa: E402

# Table 5-4, in playback order with LFE. AMODE 1 selects A or B as FC.
ROLES = ('FC LFE', 'FC LFE', 'FL FR LFE', 'FL FR LFE', 'FL FR LFE',
         'FL FR FC LFE', 'FL FR LFE BC', 'FL FR FC LFE BC', 'FL FR LFE Ls Rs', 'FL FR FC LFE Ls Rs')
# Encoder flags and target bit/s at 48 kHz. Preserve the per-frame bit
# budgets at lower clocks. Each stream includes a separate LFE channel.
FORMATS = (('be16', 6, 1509000), ('le14', 5, 1056000), ('be14', 15, 1440000), ('le16', 12, 754500))
SEQUENCE = (0, 1, 0, 3, 2, 0, 1, 2, 3)


def tables(pdf):
    data = checked(pdf.read_bytes(), PDF_SHA256, pdf)
    text = subprocess.check_output(['pdftotext', '-layout', '-enc', 'UTF-8', '-', '-'], input=data).decode()
    annex = text.rpartition('Annex D (normative):')[-1].replace(',', '.')
    scales = indexed_rows(annex, 'D.1.2', 3, 128)
    fir = indexed_rows(annex, 'D.8', 5, 512)
    return [int(row[0]) for row in scales[:125]], np.array([float(row[2]) for row in fir])


def logical(packet):
    # Unwrap transport words independently of the reader's byte accounting.
    little = packet[:2] in (b'\xfe\x7f', b'\xff\x1f')
    words = np.frombuffer(packet, '<u2' if little else '>u2').astype('>u2')
    if words[0] == 0x7ffe:
        return words.tobytes()
    bits = np.unpackbits(words.view('u1')).reshape(-1, 16)
    return np.packbits(bits[:, 2:]).tobytes()


def lfe_reference(packets, channels, scales, fir):
    # libdcaenc v3 writes one subframe with 32 allocated bands per channel,
    # linear codes, no prediction, no joint channels and no high-band VQ.
    start = 116 + 493 * channels
    impulses = np.zeros(512 * len(packets))
    for i, packet in enumerate(packets):
        au = logical(packet)
        values = get_bits(au, start, 72).to_bytes(9, 'big')
        # §5.6: 0.035 quantizer step, using the decoder's Q25 step and Q4 gain.
        gain = int(scales[values[-1]] * round(.035 * 2**25) / 2**21 + .5)
        codes = np.array(struct.unpack('8b', values[:8]))
        impulses[512*i:512*(i+1):64] = np.clip(codes * gain // 16, -8388608, 8388607)
    samples = np.convolve(impulses, fir)[:len(impulses)]
    return np.clip(samples, -8388608, 8388607).astype(np.int32) / 2**23


def pair_planes(program, packets, mode=None):
    # The fixture reports native int32 values in Q23 and counts simultaneous
    # nonzero M and S at the input to C.3.5.
    data = b''.join(struct.pack('=I', len(p)) + p for p in packets)
    raw = subprocess.check_output([program, mode] if mode else [program], input=data)
    frames = 1024 if mode else 512
    channels = 6 if mode == '--hra' else 4
    rows = np.frombuffer(raw, np.int32).reshape(len(packets), 1 + channels * frames)
    active = rows[:, 0]
    matrix = np.array([get_bits(logical(p), 60, 6) == 3 for p in packets])
    np.testing.assert_array_equal(active > 0, matrix)
    values = rows[:, 1:].reshape(-1, channels, frames).transpose(0, 2, 1).reshape(-1, channels)
    return values[:, :2], values[:, 2:], active, matrix


def pair_reference(program, packets, ffmpeg):
    stock, before, active, matrix = pair_planes(program, packets)
    np.testing.assert_array_equal(stock, ffmpeg[:, :2] * 2**23)
    diff = np.abs(before - stock).reshape(-1, 512, 2)
    # When returning to direct L/R, the previous matrix can affect only
    # the first 480 samples of the 512-tap bank, which advances by 32.
    changes = np.flatnonzero(matrix[:-1] & ~matrix[1:]) + 1
    for i in changes:
        assert diff[i, :480].any() and not diff[i, 480:].any()
    assert active.sum() > 0 and diff.any()
    return before / 2**23, dict(both_active=int(active.sum()), different=int(np.count_nonzero(diff)),
                               peak=int(diff.max()), direct_tail=int(np.count_nonzero(diff[changes])))


def carriers(encoder, mode, channels, rate):
    t = np.arange(512 * (len(SEQUENCE) - 1))
    primary = [.16 * np.sin(2*np.pi*t*(300+137*i)/48000 + .21*i)
               + .04 * np.cos(2*np.pi*t*(151+90*i)/48000) for i in range(channels)]

    def encode(variant, coding):
        _, flags, bitrate = FORMATS[variant]
        bass = (.05 + .012*(t//512)) * np.sin(2*np.pi*t/1152 + .4*variant)
        samples = (np.column_stack([*primary, bass]) * 2**31).astype('i4').ravel().tolist()
        return encode_dcaenc(encoder, rate, flags, coding, bitrate * rate // 48000, samples)

    runs = [encode(v, mode) for v in range(len(FORMATS))]
    for (packing, _, _), packets in zip(FORMATS, runs):
        yield packing, packets
    if mode != 3:
        yield 'switch', [runs[v][i] for i, v in enumerate(SEQUENCE)]
    else:
        # Keep FILTS constant across a matrix change so synthesis-order
        # differences can be measured separately from filter switching.
        for v in (0, 2):
            direct = encode(v + 1, 2)
            yield f'pair{v//2}', [runs[v][i] if i % 4 in (0, 1) else direct[i] for i in range(len(SEQUENCE))]


def read(library, packets, rate, profile, roles, expected, first):
    offset = 193 + sum(map(len, packets[:first]))
    data = b''.join(packets[first:])
    parent = library.dts_reader(input_mode='byte_stream', presentation=profile, epoch=7,
                                start_sample=31+512*first, source_byte_offset=offset)
    if first:
        with parent:
            # No ADPCM here. One preceding AU covers both the QMF and LFE tails.
            parent.preroll(packets[first-1])
            split = first + 1
            used, frame = parent.push(data[:split])
            assert used == split and frame is None
            reader = parent.clone(8)
            data = data[split:]
    else:
        reader = parent
    with reader:
        count = 0
        for i, frame in enumerate(reader.decode([data]), first):
            with frame:
                f, d, scene = frame.info(), frame.dts_info(), frame.copy()
                assert (f.epoch, f.access_unit, f.source_byte_offset, d.access_unit_bytes) == (
                    8 if first else 7, count, offset, len(packets[i]))
                assert (f.start_sample, f.sample_count, f.sample_rate, d.core_padding_samples) == (
                    31+512*i, 512, rate, 0)
                assert [s.name for s in scene.elements[0].speakers] == [SPEAKERS[r] for r in roles]
                actual = np.array(scene.planes).T
                want = expected[512*i:512*(i+1)]
                np.testing.assert_array_equal(actual.view(np.uint32), want.view(np.uint32),
                                              err_msg=f'{profile} AU {i}')
                count += 1
                offset += len(packets[i])
        assert count == len(packets) - first
    return count * 512 * len(roles)


def verify(library, encoder, ff, filters, pairs, mode, rate):
    roles = ROLES[mode].split()
    count = len(roles) + (mode == 1)
    slot = count - 1 if mode == 1 else roles.index('LFE')
    for variant, packets in carriers(encoder, mode, count - 1, rate):
        ref = np.frombuffer(packet_reference(ff, packets, rate, count), '<f4').reshape(-1, count).astype(np.float32)
        floating = packet_reference(ff, packets, rate, count, fixed=False)
        bass = lfe_reference(packets, count - 1, *filters)
        gap = np.max(np.abs(ref[:, slot] - bass)) * 2**23
        error = np.max(np.abs(np.frombuffer(floating, '<f4')[slot::count] - bass)) * 2**23
        assert error <= 2, (mode, rate, variant, error)
        ref[:, slot] = bass
        matrix = {}
        if mode == 3:
            ref[:, :2], matrix = pair_reference(pairs, packets, ref)
        assert np.all(np.max(np.abs(ref[-512:]), axis=0) > 0)
        samples = restored = 0
        lengths = list(map(len, packets))
        presentations = [('native_core_v1', ref)] if mode != 1 else [
            ('native_mono_a_v1', ref[:, [0, 2]]), ('native_mono_b_v1', ref[:, [1, 2]])]
        for profile, expected in presentations:
            samples += read(library, packets, rate, profile, roles, expected, 0)
            if len(set(lengths)) > 1:
                for first in (8, 4, 2, 1):
                    restored += read(library, packets, rate, profile, roles, expected, first)
        yield dict(mode=mode, rate=rate, variant=variant, lengths=lengths,
                   sha256=hashlib.sha256(b''.join(packets)).hexdigest(), samples=samples, restored=restored,
                   fixed_lfe_peak=gap, float_lfe_peak=error, **matrix)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library', type=Path)
    parser.add_argument('encoder', type=Path)
    parser.add_argument('pdf', type=Path)
    parser.add_argument('pairs', type=Path, help='dcadec 0.2.0 reference built from fixtures/dts_core_pairs.c')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    config = (ooa.Library(args.library), load_dcaenc(args.encoder),
              [args.ffmpeg, '-nostdin', '-v', 'error', '-xerror'], tables(args.pdf), args.pairs)
    for rate in (48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000):
        for mode in range(10):
            for result in verify(*config, mode, rate):
                print(json.dumps(result), flush=True)
