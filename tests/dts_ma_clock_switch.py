# SPDX-License-Identifier: Apache-2.0
"""Check Subwoofa MA and mixed-rate XLL against the integer masters.

Build the two independent drivers as in docs/formats/dts-independent.md.
"""
import argparse
from contextlib import nullcontext
import hashlib
from itertools import permutations, product
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

from cli_tests import get_bits, wav_payload
from dts_hd_mp4_cli import hd
from dts_ma_switch import mixed, predictor
from dts_reference import PLAYBACK_ORDER, WAV_51
from dts_reference_mix import BED, NAMES, prefetch
from dts_xll_subwoofa import LAYOUTS, encode_words, unpack_frames
from fixtures.dts_embedded import asset, reference_clock, split
from fixtures.dts_mix import Direct, Matrix, mix_au
from fixtures.mix_resample import prototype
from streams_oracle import worker

AUS = 24
BITS = {24000: 20, 48000: 24, 96000: 24}
ORDERS = tuple(permutations(range(3)))
CODES = (61, 55, 49, 43)


def stimulus(rate, bits, channels):
    # Whole cycles over 24 AUs. LFE has its own low tone. Double-rate
    # inputs carry additional energy above the Core Nyquist.
    size = 512 * rate // reference_clock(rate)
    length = AUS * size
    t = np.arange(length)[:, None]
    c = np.arange(channels)[None, :]
    cycles = np.where(c == 3, 15 if rate == 24000 else 21, 123 + c*83)
    signal = np.sin(2*np.pi*t*cycles/length + 0.23*c)
    if rate > 48000:
        signal += (c != 3)*np.sin(2*np.pi*t*(7000+111*c)/length)/2
    signal += ((t + c*37) % size == 0) * 0.25
    return np.rint(signal * 2**(bits-4)).reshape(AUS, size, channels).astype('<i4')


def set_masks(frame):
    # Read each XLL set's channel count and independent-channel mask.
    width = get_bits(frame, 44, 5) + 1
    cursor = 8*(get_bits(frame, 36, 8) + 1)
    masks = []
    for _ in range(get_bits(frame, 49+width, 4) + 1):
        channels = get_bits(frame, cursor+10, 4) + 1
        masks.append((channels, get_bits(frame, cursor+14, channels)))
        cursor += 8*(get_bits(frame, cursor, 10) + 1)
    return masks


def carriers(args):
    # Verify original packets before replacing the ExSS directory.
    high = {}
    settings = product((44100, 48000, 88200, 96000), (16, 20, 24), (False, True), (6, 8))
    for rate, bits, stereo, channels in settings:
        words = stimulus(rate, bits, channels)
        roles, layout = (WAV_51, '5.1') if channels == 6 else (BED, '7.1-side-rear')
        masks = [(2, 3), (4, 0)] if stereo else [(6, 0)]
        if channels == 8:
            masks.append((2, 3))
        for x96 in ((False, True) if rate == 96000 else (False,)):
            command = [args.driver, 'ma', layout, str(rate), str(bits),
                       'x96' if x96 else 'core', 'stereo' if stereo else 'plain']
            raw = subprocess.check_output(command, input=words.tobytes())
            packets = unpack_frames(raw, AUS, bytes.fromhex('7ffe8001'))
            cores, frames = zip(*map(split, packets))
            for core, frame in zip(cores, frames):
                assert get_bits(core, 80, 4) == (5 if x96 else 0)
                assert set_masks(frame) == masks
            stream = b''.join(packets)
            pcm, info = worker(args.tool, 'dts-xll-core', stream, 'decode')
            assert (info['speakers'], info['sample_rate'], info['fallback_units']) == (list(roles), rate, 0)
            np.testing.assert_array_equal(np.frombuffer(pcm, '<f4')*2**(bits-1), words.flatten())
            print(json.dumps(dict(ma=layout, rate=rate, bits=bits, x96=x96, sets=masks, samples=words.size,
                                  sha256=hashlib.sha256(stream).hexdigest())), flush=True)
            if rate == 96000 and channels == 8 and bits == 24:
                if not x96:
                    high['ma-stereo' if stereo else 'ma'] = cores, frames
                elif stereo:
                    high['ma-x96'] = cores, frames
    return high


def packetize(frames, cores=None, kind=17):
    parts, due = [], []
    start = 0
    for i, frame in enumerate(frames):
        # Alternate a bare sync word with a partial header. Each frame
        # after the first depends on bytes transmitted in the preceding AU.
        prefix = 0 if i == AUS-1 else (4 if i % 2 else 13)
        data = frame[start:] + (frames[i+1][:prefix] if prefix else b'')
        offset = 0 if not i else len(frame)-start if prefix else None
        parts.append(asset(cores[i] if cores else b'', kind=kind, static=False, extra=data,
                           offset=offset, delay=int(i != 0)))
        due.append(i + int(i != 0))
        start = prefix
    return parts, due


def standalone(driver, rate):
    roles, mask, order = LAYOUTS[-1]
    assert tuple(roles) == tuple(BED)
    words = stimulus(rate, BITS[rate], 8)
    frames, master = encode_words(driver, rate, BITS[rate], mask, order, words)
    return (*packetize(frames), master * 2**23)


def fixed(directory):
    # The harlettizer driver encodes all six compatible channels against
    # Core on every AU after the first. Fold the four height signals.
    master = np.fromfile(directory / 'fixed_714.s32le', '<i4').astype(np.int64).reshape(AUS, 512, 12) >> 8
    master[:, :, [0, 1, 4, 5]] += (master[:, :, 8:]*23170 + 16384) >> 15
    plain, packed = (hd(directory / f'fixed_714{s}.dts').samples for s in ('', '_smooth'))
    parts, due = prefetch(plain, packed)
    return (parts, due, master[:, :, PLAYBACK_ORDER[:8]]), packed


def control(i, j, primary):
    if primary:
        return Direct(CODES[(i+j) % 4], secondary=False)
    rows = tuple(tuple(CODES[(i+j+src) % 4] if dst == (src+j+2*i) % 8 else 0
                       for dst in range(8)) for src in range(8))
    return Matrix(61, rows)


def programme(tracks, rates, prefix=None):
    units, masks = [], []
    for i in range(AUS):
        # Gaps are tied to the source clock, independently of the logical
        # ID and the physical permutation. The returning voice can swap roles.
        absent = 48000 if i in (2, 7, 21) else {4: 96000, 5: 24000}.get(i % 6)
        active = [j for j, rate in enumerate(rates) if rate != absent]
        masks.append(sum(1 << j for j in active))
        parts = [tracks[rate][0][i] for rate in rates]
        controls = [control(i, j, j == active[0]) for j in range(3)]
        layer = mix_au(parts, controls, channels=(8,)*3, rates=rates, pcm_bits=[BITS[r] for r in rates],
                       layouts=(0x84b,), order=ORDERS[i % len(ORDERS)], masks=(masks[-1],))
        units.append(prefix[i] + layer if prefix else layer)
    return tuple(units), masks


def convert(bed, rate, output):
    if rate == output:
        return bed
    # Filter the complete active interval at once. Each new interval
    # starts with silence, even if compressed data was buffered earlier.
    low, high = sorted((rate, output))
    ratio = high // low
    taps = np.asarray(prototype(low, high))
    radius = len(taps)//2
    channels = bed.shape[-1]
    x = bed.reshape(-1, channels)
    if rate == low:
        up = np.zeros((len(x)*ratio, channels))
        up[::ratio] = x
        x = up
    y = np.stack([np.convolve(ch, taps)[radius:radius+len(x)] for ch in x.T], axis=1)
    if output == low:
        y = y[::ratio]
    else:
        phases = taps[:-1].reshape(-1, ratio).sum(axis=0)
        phases[0] += taps[-1]
        y.reshape(-1, ratio, channels)[:] /= phases[:, None]
    return y.astype(np.float32).reshape(len(bed), -1, channels)


def reference(tracks, rates, masks, begin, delta):
    output = rates[(masks[begin] & -masks[begin]).bit_length()-1]
    size = 512 * output // 48000
    inputs = np.zeros((3, AUS, size, 8), dtype=np.float32)
    first = begin
    for j, rate in enumerate(rates):
        _, due, master = tracks[rate]
        current = master.copy()
        if rate == 48000 and begin:
            current[begin:, :, :6] += delta
        current[:due[begin]] = 0
        active = np.array([i >= begin and bool(m & (1 << j)) for i, m in enumerate(masks)])
        edges = np.flatnonzero(np.diff(active, prepend=False, append=False))
        for start, end in edges.reshape(-1, 2):
            inputs[j, start:end] = convert(current[start:end], rate, output)
    while first < AUS and any(first < tracks[r][1][begin] and masks[first] & (1 << j)
                              for j, r in enumerate(rates)):
        first += 1
    return first, output, mixed(inputs, masks, begin)[first-begin:]


def snapshot(reader, units, rates, masks, begin, first, output, expected):
    # Leave the prior clock's first regular AU waiting for FIR lookahead.
    # Reset discards it. The clone resumes after that first push.
    size = expected.shape[1]
    offset = sum(map(len, units[:first]))
    reader.reset(start_sample=first*size, source_byte_offset=offset)
    for packet in units[begin:first]:
        reader.preroll(packet)
    initial = bytearray(units[first])
    used, frame = reader.push(initial)
    assert (used, frame) == (len(initial), None)
    with reader.clone(1000+reader.epoch) as branch:
        initial[:] = bytes(len(initial))
        count = 0
        for i, frame in enumerate(branch.decode(units[first+1:]), first):
            with frame:
                info, d = frame.info(), frame.dts_info()
                assert (info.epoch, info.access_unit, info.sample_rate) == (branch.epoch, i-first, output)
                assert (info.start_sample, info.sample_count, info.source_byte_offset) == (i*size, size, offset)
                active = [j for j in range(3) if masks[i] & (1 << j)]
                lead = max(40*max(1, output//rates[j]) for j in active if rates[j] != output)
                assert (d.access_unit_bytes, d.exss_mix_lookahead_samples) == (len(units[i]), lead)
                assert (d.exss_asset, d.exss_asset_mask) == (active[0], masks[i])
                assert d.exss_xll == ooa.dts.DtsExssXll(masks[i], 0, 0, 0)
                np.testing.assert_array_equal(np.asarray(frame.copy().planes).T*2**23, expected[i-first])
                offset += len(units[i])
                count += 1
        assert count == AUS-first
    return count*size*8


def seek(cli, root, stream, skip, output, expected):
    source, ranges, wave = (root / name for name in ('cut.dts', 'cuts', 'mix.wav'))
    size = expected.shape[1]
    length = len(expected)*size
    seam = len(expected)//2*size if len(expected) > 1 else size//2
    cuts = [(length-73, 73), (seam-29, 93), (0, 1), (seam-29, 93)]
    ranges.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
    source.write_bytes(stream)
    subprocess.run([cli, 'render', source, '--dts-native-mix', '--dts-start-at-xll', '--presentation', '0',
                    '--target', '7.1', '--interval', str(size), '--ranges', ranges, '--overwrite', '-o', wave],
                   check=True, stdout=subprocess.DEVNULL)
    header, segment, *report = map(json.loads, wave.with_suffix('.wav.jsonl').read_text().splitlines())
    assert (header['sample_rate'], header['decoded_samples']) == (output, length)
    assert (header.get('xll_preroll_aus', 0), header.get('xll_preroll_samples', 0)) == (skip, skip*size)
    assert [s['name'] for s in segment['speakers']] == [NAMES[r] for r in BED]
    requests = [r for r in report if r['type'] == 'range']
    assert [(r['start'], r['count']) for r in requests] == cuts
    # A checkpoint is taken before a push. The final push releases the
    # penultimate AU, then finish releases the last without a new point.
    last_point = max(len(expected)-2, 0)
    assert [r['checkpoint_frame'] for r in requests] == [min(a//size, last_point)*size for a, _ in cuts]
    selected = np.concatenate([expected.reshape(-1, 8)[a:a+n] for a, n in cuts])
    np.testing.assert_array_equal(np.frombuffer(wav_payload(wave), '<f4')*2**23, selected.flatten())
    return selected.size


def verify(args, root, reader):
    high = carriers(args)
    ma, packed = fixed(args.clock)
    tracks = {48000: ma, **{rate: standalone(args.driver, rate) for rate in (24000, 96000)}}
    warm = predictor(args.ffmpeg, b''.join(packed), AUS)
    # At 96 kHz each restart beyond AU 0 preloads at least one Core
    # interval before XLL becomes available. All variants therefore
    # have the same high-rate integer oracle, including cold starts.
    programmes = {}
    for variant in ('xll', *high):
        # Construction 16 keeps the X96-bearing Core ahead of ExSS,
        # where it belongs to asset 0. Construction 21 embeds a plain Core.
        prefix = None
        sources = dict(tracks)
        if variant != 'xll':
            cores, frames = high[variant]
            if variant == 'ma-x96':
                prefix = cores
            sources[96000] = (*packetize(frames, cores, 16 if prefix else 21), tracks[96000][2])
        for rates in permutations(BITS):
            if not prefix or rates[0] == 96000:
                programmes[variant, rates] = (sources, *programme(sources, rates, prefix))
    for begin in range(AUS-1):
        delta = predictor(args.ffmpeg, b''.join(packed[begin:]), AUS-begin) - warm[begin:] if begin else None
        for (variant, rates), (sources, units, masks) in programmes.items():
            first, output, expected = reference(sources, rates, masks, begin, delta)
            stream = b''.join(units[begin:])
            data, info = worker(args.tool, 'dts-mix', stream, 'decode',
                                options=('--presentation', '0', '--preroll', str(first-begin)))
            assert info['fallback_units'] == 0 and info['speakers'] == list(BED) and info['sample_rate'] == output
            np.testing.assert_array_equal(np.frombuffer(data, '<f4')*2**23, expected.flatten())
            record = dict(high=variant, rates=rates, begin=begin, first=first, output=output, samples=expected.size)
            if not begin:
                record['sha256'] = hashlib.sha256(stream).hexdigest()
            if reader:
                record['snapshot'] = snapshot(reader, units, rates, masks, begin, first, output, expected)
            if args.cli:
                record['seek'] = seek(args.cli, root, stream, first-begin, output, expected)
            print(json.dumps(record), flush=True)
    if args.cli:
        # Each final packet contains only continuations. No requested
        # programme can recover a complete lossless frame at this boundary.
        source, wave = root / 'tail.dts', root / 'tail.wav'
        for (variant, rates), (_, units, _) in programmes.items():
            source.write_bytes(units[-1])
            result = subprocess.run([args.cli, 'render', source, '--dts-native-mix', '--dts-start-at-xll',
                                     '--presentation', '0', '--target', '7.1', '-o', wave], capture_output=True)
            assert result.returncode == 1 and not wave.exists() and not wave.with_suffix('.wav.jsonl').exists()
            print(json.dumps(dict(high=variant, rates=rates, begin=AUS-1, rejected=True)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('clock', type=Path)
    parser.add_argument('driver', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--library', type=Path)
    parser.add_argument('--cli', type=Path)
    args = parser.parse_args()
    host = nullcontext(None)
    if args.library:
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
        import ooa
        host = ooa.Library(args.library).dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                                                   exss_presentation=0, exss_mix_resample=True)
    with tempfile.TemporaryDirectory() as tmp, host as reader:
        verify(args, Path(tmp), reader)
