# SPDX-License-Identifier: Apache-2.0
"""Cold starts with independently coded XXCH, X96, XBR and smoothed MA assets."""
import argparse
from collections.abc import Callable
import hashlib
from itertools import permutations
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from typing import NamedTuple

import numpy as np

from cli_tests import get_bits, wav_payload
from dts_core_layouts import tables
from dts_corpus import unpack
from dts_ma_clock_switch import convert, set_masks
from dts_reference_mix import BED, Q15, TO_PLAYBACK
from dts_subwoofa import ffmpeg_pcm, packets
from fixtures.dts_embedded import asset, bits, split
from fixtures.dts_mix import Direct, Matrix, mix_au
from streams_oracle import worker

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
import ooa  # noqa: E402

AUS = 24
TICKS = 512
# Table 7-10. Native order for 7.1 is L R C LFE Lss Rss Lsr Rsr.
# FFmpeg's coded order matches group order on both these layouts.
ORDER_51 = [2, 0, 1, 4, 5, 3]  # integer master -> C L R Ls Rs LFE
ORDERS = tuple(permutations(range(3)))


def ma(args):
    source = (args.vectors / 'ma_51_24_smooth.dts').read_bytes()
    originals = tuple(packets(source, 'ma', 9))
    cores, chunks = zip(*map(split, originals))
    # Use the original payloads, including the continuation packets whose
    # upstream directory is missing the final flag. Derive all frame starts
    # and deadlines from the XLL common headers, independently of libooa.
    xll = b''.join(chunks)
    starts, direct = [0], []
    while starts[-1] < len(xll):
        frame = xll[starts[-1]:]
        assert frame[:4] == bytes.fromhex('41a29547')
        width = get_bits(frame, 44, 5) + 1
        starts.append(starts[-1] + get_bits(frame, 49, width) + 1)
        (channels, mask), = set_masks(frame)
        assert channels == 6
        direct.append(mask)
    assert starts[-1] == len(xll) and len(direct) == len(cores) == AUS
    residual = (np.array(direct)[:, None] & (1 << np.arange(6))) == 0
    counts = residual.sum(axis=1)
    assert 0 in counts and 6 in counts and np.any((counts > 0) & (counts < 6))
    before = np.cumsum([0] + list(map(len, chunks)))
    due = np.searchsorted(starts, before[:-1])
    assert np.all(before[1:] >= starts[1:]) and due[-1] == AUS
    parts = []
    for i, (core, chunk) in enumerate(zip(cores, chunks)):
        n = due[i]
        offset = starts[n] - before[i] if starts[n] < before[i+1] else None
        # For these 5.1 short headers the component mask starts at bit 154.
        header = originals[i][len(core):-len(chunk)]
        assert get_bits(header, 154, 12) == 0x201 and get_bits(header, 166, 16) + 1 == len(chunk)
        assert get_bits(header, 182, 1) == (offset is not None)
        count = 20  # XLL size, sync present and stream ID.
        if offset is not None:
            width = get_bits(header, 187, 5) + 1
            assert get_bits(header, 192, width) == n-i and get_bits(header, 192+width, 16) == offset
            count += 25 + width
        # The 33 bits through the embedded Core sync distance come from
        # construction 21. Preserve all original XLL navigation fields.
        nav, body = asset(core, kind=21, static=False, extra=chunk)
        parts.append((nav[:33] + bits((count, get_bits(header, 166, count))), body))
    master = np.fromfile(args.vectors / 'ma_51_24.s32le', '<i4').reshape(AUS, TICKS, 6)
    master = (master[:, :, ORDER_51] >> 8).astype(float)
    warm = ffmpeg_pcm(args.ffmpeg, b''.join(cores), 6, core=True).reshape(master.shape)
    # D.8 compatibility LFE and the fixed predictor have different filters.
    request = b''.join(struct.pack('=I', len(c)) + c for c in cores)
    raw = subprocess.check_output([args.pairs, '--lfe'], input=request)
    impulses = np.zeros((AUS, TICKS))
    impulses[:, ::64] = np.frombuffer(raw, np.int32).reshape(AUS, 8)
    _, fir = tables(args.pdf)

    def cut(i):
        # The six-channel set has no fold. Adjust only the components
        # that actually use the compatible Core in this lossless frame.
        cold = ffmpeg_pcm(args.ffmpeg, b''.join(cores[i:]), 6, core=True).reshape(-1, TICKS, 6)
        samples = master[i:] + (cold - warm[i:])*residual[i:, None, :]
        n = due[i] - i
        if n:
            samples[:n] = cold[:n]
            bass = np.convolve(impulses[i:i+n].ravel(), fir)[:n*TICKS]
            samples[:n, :, 5] = np.clip(bass, -8388608, 8388607).astype(np.int32).reshape(n, TICKS)
        return samples

    print(json.dumps(dict(source='ma', sha256=hashlib.sha256(source).hexdigest(), masks=direct,
                          residual=residual.sum(axis=0).tolist(), due=due.tolist())))
    return parts, due, master, cut


class Hra(NamedTuple):
    cores: list[bytes]
    parts: list[tuple[str, bytes]]
    rate: int
    cut: Callable[[int], np.ndarray]


def hra(args, name):
    source = unpack(args.corpus / (name + '.dtshd'))
    # Keep every coded sample, including the two encoder-delay AUs.
    # Repeat the six-packet excerpt with continuous synthesis history.
    original = tuple(packets(source.stream, 'xxch', 9))
    assert len(original) == source.units == 6
    parts = []
    for packet in original:
        core, extra = split(packet)
        header = packet[len(core):-len(extra)]
        # This corpus uses one short descriptor with a 12-bit group mask.
        # Keep the navigation sizes for the separate Core plus two layers.
        mask = get_bits(header, 163, 12)
        if mask == 0x41:
            parts.append(asset(core, kind=20, static=False, extra=extra))
        else:
            assert mask in (0x61, 0xc1)
            width = 12 if mask == 0xc1 else 14
            assert get_bits(header, 175, 14) + get_bits(header, 189, width) + 2 == len(extra)
            parts.append((bits((4, 0), (26+width, get_bits(header, 163, 26+width))), extra))

    def cut(i):
        return ffmpeg_pcm(args.ffmpeg, b''.join((original*4)[i:]), 8).reshape(-1, source.block, 8)

    print(json.dumps(dict(source=name, sha256=hashlib.sha256(source.stream).hexdigest())))
    return Hra([split(u)[0] for u in original]*4, parts*4, source.rate, cut)


def controls(i):
    # Each of the eight outputs receives a 5.1 signal. Rotate the source
    # assignments and gains independently at consecutive AU boundaries.
    slots = (61, 55, 49, 43, 31)
    rows = tuple(tuple(slots[(i+j) % len(slots)] if (i+3*j+j//2) % 6 == s else 0
                       for j in range(8)) for s in range(6))
    return Matrix(61, rows)


def programme(first, second, lossless, switch):
    packets, masks = [], []
    for i in range(AUS):
        mask = 7
        if switch:
            mask = 3 if i in (0, 6, 8, 9, 10) else (5, 6, 7, 6, 5)[i % 5]
        masks.append(mask)
        tracks = (first.parts[i], second.parts[i], lossless[i])
        control = (None, Direct(55, secondary=False), controls(i))
        layer = mix_au(tracks, control, channels=(8, 8, 6), rates=(first.rate, second.rate, 48000),
                       layouts=(0x84b,), order=ORDERS[i % len(ORDERS)], masks=(mask,))
        packets.append(first.cores[i] + layer)
    return packets, masks


def reference(beds, rates, masks):
    rate = rates[0] if masks[0] & 1 else rates[1]
    # Advance every coded stream from the cut. Only active intervals feed
    # the rate converter. Restart the FIR after each gap.
    size = TICKS * rate // 48000
    signals = []
    for j, (bed, hz) in enumerate(zip(beds, rates)):
        active = np.array([bool(m & (1 << j)) for m in masks])
        edges = np.flatnonzero(np.diff(active, prepend=False, append=False))
        data = np.zeros((len(masks), size, bed.shape[2]), dtype=np.float32)
        for a, b in edges.reshape(-1, 2):
            data[a:b] = convert(bed[a:b], hz, rate)
        signals.append(data)
    t = np.arange(size)[:, None, None]
    output = []
    previous = None
    for n, mask in enumerate(masks):
        # ID 1's direct gain scales its own contribution in both roles.
        row = signals[0][n].astype(float) + signals[1][n].astype(float)*Q15[55]/32768
        row = row.astype(np.float32)
        if mask & 4:
            send = np.array([[Q15[v] for v in r] for r in controls(AUS-len(masks)+n).rows])
            prior = send if previous is None else previous
            matrix = ((size-t)*prior + t*send + size//2)//size
            row = (row.astype(float) + (signals[2][n, :, None, :] @ matrix)[:, 0, :]/32768).astype(np.float32)
            previous = send
        else:
            previous = None
        output.append(row[:, TO_PLAYBACK])
    return rate, np.array(output)


def snapshots(lib, units, masks, start, due, rates, rate, expected):
    # Clone at the boundaries of prefetch, acquisition, and role changes.
    # Fill the input buffers with zeroes after every push and release the
    # earlier reader. The pending AU and the XLL queue must survive both.
    reader = lib.dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                            exss_presentation=0, exss_mix_resample=True)
    index, offset, epoch = start, 0, 0
    ticks = expected.shape[1]

    def check(frame):
        nonlocal index, offset
        with frame:
            h, d = frame.info(), frame.dts_info()
            mask = masks[index]
            primary = 0 if mask & 1 else 1
            lead = max((40*max(1, rate//hz) for j, hz in enumerate(rates)
                        if mask & (1 << j) and rate != hz), default=0)
            assert (h.epoch, h.access_unit, h.start_sample) == (epoch, index-start, (index-start)*ticks)
            assert (h.source_byte_offset, d.access_unit_bytes) == (offset, len(units[index]))
            assert (h.sample_rate, h.sample_count, d.exss_mix_lookahead_samples) == (rate, ticks, lead)
            assert (d.exss_asset, d.exss_asset_mask) == (primary, mask)
            fallback = mask & 4 if index < due else 0
            assert d.exss_xll == ooa.dts.DtsExssXll(mask & 4, fallback, 0, 0)
            assert d.compatibility_fallback == bool(fallback)
            np.testing.assert_array_equal(np.array(frame.copy().planes).T*2**23, expected[index-start])
        offset += len(units[index])
        index += 1

    try:
        for i in range(start, AUS):
            if i > start and (i == due or i == 10 or masks[i-1] != masks[i]):
                epoch += 1
                branch = reader.clone(epoch)
                reader.close()
                reader = branch
            buf = bytearray(units[i])
            used, frame = reader.push(buf)
            assert used == len(buf)
            buf[:] = bytes(used)
            if frame:
                check(frame)
        frame = reader.finish()
        if frame is not ooa.END:
            check(frame)
            assert reader.finish() is ooa.END
        assert index == AUS
    finally:
        reader.close()
    return epoch


def seek(cli, root, stream, skip, rate, expected, boundary):
    path, schedule, wave = (root / name for name in ('mix.dts', 'cuts', 'mix.wav'))
    path.write_bytes(stream)
    n, ticks, width = expected.shape
    edge = boundary*ticks if boundary else n*ticks//2
    cuts = ((n*ticks-101, 101), (edge-31, 89), (0, 73), (edge-31, 89))
    schedule.write_text(''.join(f'{a} {b}\n' for a, b in cuts))
    flags = ('--dts-start-at-xll',) if skip else ()
    subprocess.run([cli, 'render', path, '--dts-native-mix', *flags, '--presentation', '0',
                    '--target', '7.1', '--ranges', schedule, '--interval', str(ticks), '--overwrite',
                    '-o', wave], stdout=subprocess.DEVNULL, check=True)
    header, _, *reports = map(json.loads, wave.with_suffix('.wav.jsonl').read_text().splitlines())
    assert (header['sample_rate'], header['decoded_samples']) == (rate, n*ticks)
    assert (header.get('xll_preroll_aus', 0), header.get('xll_preroll_samples', 0)) == (skip, skip*ticks)
    requests = [s for s in reports if s['type'] == 'range']
    assert [(s['start'], s['count']) for s in requests] == list(cuts)
    if n > 2:
        assert requests[0]['checkpoint_frame'] > 0
    wanted = np.concatenate([expected.reshape(-1, width)[a:a+b] for a, b in cuts])
    np.testing.assert_array_equal(np.frombuffer(wav_payload(wave), '<f4')*2**23, wanted.ravel())
    return wanted.size


def verify(args, root):
    lib = ooa.Library(args.library) if args.library else None
    parts, due, master, lossless = ma(args)
    second = hra(args, 'xxch_71_24_48_2046')
    firsts = [hra(args, name) for name in ('xbr_xxch_71_24_48_3840', 'x96_xxch_71_24_96_3840')]
    streams = [(j, switch, *programme(first, second, parts, switch))
               for j, first in enumerate(firsts) for switch in (False, True)]
    # The last packet has no later XLL sync. Both modes must roll back
    # the export, even when an audible Core interval was available.
    if args.cli:
        path, out = root / 'tail.dts', root / 'tail.wav'
        for j, switch, units, masks in streams:
            path.write_bytes(units[-1])
            for flags in ((), ('--dts-start-at-xll',)):
                result = subprocess.run([args.cli, 'render', path, '--dts-native-mix', *flags,
                                         '--presentation', '0', '--target', '7.1', '-o', out], capture_output=True)
                assert result.returncode == 1 and not out.exists() and not out.with_suffix('.wav.jsonl').exists()
            print(json.dumps(dict(primary=('XBR', 'X96')[j], switch=switch, tail_rejected=2)))
    for start in range(AUS-1):
        ma_pcm = lossless(start)
        other = second.cut(start)
        primary = [source.cut(start) for source in firsts]
        for j, switch, units, masks in streams:
            rates = (firsts[j].rate, 48000, 48000)
            rate, expected = reference((primary[j], other, ma_pcm), rates, masks[start:])
            stream = b''.join(units[start:])
            data, info = worker(args.tool, 'dts-mix', stream, 'decode', options=('--presentation', '0'))
            count = sum(bool(mask & 4) for mask in masks[start:due[start]])
            assert (info['speakers'], info['sample_rate'], info['fallback_units']) == (list(BED), rate, count), info
            np.testing.assert_array_equal(np.frombuffer(data, '<f4')*2**23, expected.ravel())
            delay = int(due[start]-start)
            record = dict(primary=('XBR', 'X96')[j], switch=switch, rate=rate, start=start,
                          delay=delay, fallback=count, samples=expected.size)
            if not start:
                assert np.all(np.any(expected, axis=(0, 1)))
                record.update(sha256=hashlib.sha256(stream).hexdigest(), masks=masks,
                              nonzero=np.count_nonzero(expected, axis=(0, 1)).tolist())
            if not switch and delay:
                # Explicit preroll skips delivery only. The first lossless
                # samples at 96 kHz still depend on the preceding 48 kHz Core.
                options = ('--presentation', '0', '--preroll', str(delay))
                raw, status = worker(args.tool, 'dts-mix', stream, 'decode', options=options)
                assert status['preroll_units'] == delay and status['fallback_units'] == 0
                np.testing.assert_array_equal(np.frombuffer(raw, '<f4')*2**23, expected[delay:].ravel())
                record['preroll'] = expected[delay:].size
                muted = ma_pcm.copy()
                muted[:delay] = 0
                _, alt = reference((primary[j], other, muted), rates, masks[start:])
                delta = (expected[delay:] - alt[delay:]).reshape(-1, 8)
                assert bool(delta.any()) == (rate == 96000) and not delta[80:].any()
                record['zero_history'] = int(np.count_nonzero(delta))
            elif not switch and start:
                # Only the differential channels need a correction for
                # the Core filter history lost on an immediate cold start.
                _, alt = reference((primary[j], other, master[start:]), rates, masks[start:])
                record['no_cold_adjustment'] = int(np.count_nonzero(expected != alt))
            if lib:
                record['clones'] = snapshots(lib, units, masks, start, due[start], rates, rate, expected)
            if args.cli:
                record['ranges'] = seek(args.cli, root, stream, 0, rate, expected, delay)
                if delay and masks[start] & 4:
                    record['lossless_ranges'] = seek(args.cli, root, stream, delay, rate, expected[delay:], 0)
            print(json.dumps(record), flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('vectors', type=Path)
    parser.add_argument('corpus', type=Path)
    parser.add_argument('pairs', type=Path)
    parser.add_argument('pdf', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--cli', type=Path)
    parser.add_argument('--library', type=Path)
    with tempfile.TemporaryDirectory() as temp:
        verify(parser.parse_args(), Path(temp))
