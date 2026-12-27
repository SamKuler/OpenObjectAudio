#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Trace DTS-UHD recovery across XLL segment and channel-set clock conflicts."""
import argparse
from binascii import crc_hqx
from collections import Counter
from dataclasses import replace
import json
from pathlib import Path
import subprocess
import tempfile

from loss_clock import check_packets, complete_units
from mbcontrol_clock import tables, with_pause
from receiver_clock import build, mp4, packets, pcm_track, timed_bursts, timestamps, track
from cli_tests import wave_planes
from dts_cli import source_pair
from transport_pbr_receiver import pbr_frames, pbr_payloads, render
from transport_resync import change_set_rate, change_xll_segments, pause
from transport_uhd_receiver import reference


def xll_error(au, rate, duration):
    # TS 102 114 Table 8-1. Read the two exponents independently for
    # these authored 16-byte headers with a 16-bit frame length field.
    pos = au.index(bytes.fromhex('41a29547'))
    header = au[pos:pos + 16]
    bits = int.from_bytes(header, 'big')
    if crc_hqx(header[4:], 0xffff) or (bits >> 84 & 255) != 15 or (bits >> 79 & 31) != 15:
        raise AssertionError('unexpected common header')
    if 1 + (bits >> 63 & 65535) != len(au) - pos or (bits >> 59 & 15):
        raise AssertionError('expected one complete XLL channel set')
    segments = 1 << (bits >> 55 & 15)
    samples = 1 << (bits >> 51 & 15)
    if segments * samples * (1 if rate == 48000 else 2) != duration * rate:
        return 'duration'
    if samples > (256 if rate == 48000 else 512):
        return 'segment'
    # Table 8-4. The second CRC covers only the channel-set header.
    data = au[pos + 16:]
    fields = int.from_bytes(data[:4], 'big')
    size = 1 + (fields >> 22)
    if (fields >> 16 & 63) != 7 or len(data) < size or crc_hqx(data[:size], 0xffff):
        raise AssertionError('unexpected stereo subheader')
    if {6: 44100, 8: 176400, 12: 48000, 14: 192000}[fields >> 2 & 15] != rate:
        return 'set_rate'


def logical_frames(units, prefetched):
    if not prefetched:
        yield from (au for _, _, au in units)
        return
    # Follow the initial marker and countdown once. Subsequent delays
    # describe cold entry, not the time at which queued audio is due.
    queue = bytearray()
    wait = None
    for frame, payload, marker in pbr_payloads(b''.join(au for _, _, au in units)):
        if wait is None:
            if marker is None:
                yield None
                continue
            payload = payload[marker:]
            wait = frame[4]
        queue.extend(payload)
        if wait:
            wait -= 1
            yield None
            continue
        size = 1 + (int.from_bytes(queue[6:9], 'big') >> 7 & 65535)
        yield bytes(queue[:size])
        del queue[:size]
    if queue:
        raise AssertionError('unconsumed XLL audio')


def compare_pcm(cli, root, data, first, frames, totals):
    src, dest = root / 'segment.dtsuhd', root / 'pcm.wav'
    src.write_bytes(data)
    subprocess.run([cli, 'render', src, '--target', '5.1', '--output', dest, '--overwrite'],
                   stdout=subprocess.DEVNULL, check=True)
    planes = wave_planes(dest)
    if [len(p) for p in planes] != [frames * 2] * 6:
        raise AssertionError('expected two access units of 5.1 PCM')
    peak = 0.
    for i, sample in enumerate(zip(*planes), first * frames):
        expected = [0.] * 6
        left = 4 if (i // frames) % 2 else 0
        expected[left:left + 2] = source_pair(i)
        errors = [abs(x - y) for x, y in zip(sample, expected)]
        if not all(e <= 1e-6 for e in errors):
            raise AssertionError(f'wrong PCM sample at {i}: {sample} vs {expected}')
        peak = max(peak, *errors)
    totals.update(pcm_frames=frames * 2)
    totals['peak_error'] = max(totals['peak_error'], peak)


def capture(args, root, wire, lanes, mapping, count, units, timeline, rate, totals):
    # Recompute lock from the received header, MP4 sync flags and STOP.
    kept = []
    locked = False
    pbr = args.fault == 'prefetch'
    for i, (au, (_, duration, _, sync, _)) in enumerate(zip(logical_frames(units, pbr), timeline, strict=True)):
        if i == 6 and not pbr:
            locked = False
        error = xll_error(au, rate, duration) if au else None
        if error:
            totals[error] += 1
        locked = not error and (locked or sync)
        if locked:
            kept.append(i)
    if kept != ([0, 1, 2, 3, 4, 6, 7] if pbr else [0, 1, 4, 5, 6, 7]):
        raise AssertionError(f'unexpected reference timeline {kept}')

    origin, width = (1 << 32) + 11, 2 * lanes
    clock, dest = root / 'clock.txt', root / 'out.dtsuhd'
    length = len(wire) // width
    clock.write_text(''.join(f'{origin + i} 192000 {lanes} {min(257, length - i)}\n'
                             for i in range(0, length, 257)), encoding='ascii')
    output = subprocess.check_output([args.tool, 'unpack', 'dts-iv', '-', dest, '--clock', clock], input=wire)
    data = dest.read_bytes()
    dest.unlink()
    rows = list(map(json.loads, output.splitlines()))
    if data != b''.join(units[i][2] for i in kept):
        raise AssertionError('wrong compressed payload after recovery')
    start = cursor = segment = 0
    for j, (i, row) in enumerate(zip(kept, rows, strict=True)):
        at, span, au = units[i]
        pa = at + (3 * width if i >= (5 if pbr else 6) else 0)
        stopped = i == 6 and not pbr
        if j and (i != kept[j - 1] + 1 or stopped):
            segment += 1
            start = j
        factor = 1 << (i % 4)
        expected = dict(au=j, segment_index=segment, mapping=mapping, byte_offset=pa, byte_count=len(au),
                        carrier_channels=lanes, carrier_rate_hz=192000,
                        bursts_per_au=count, carrier_frames=span // width, first_carrier_frame=2048 * (j - start),
                        capture_first_carrier_frame=origin + pa // width, pause_carrier_frames=3 if stopped else 0,
                        discarded_bytes=pa - cursor - (3 * width if stopped else 0),
                        missing_carrier_frames=0, delay_factor=factor,
                        nominal_delay_frames=2048 + 2048 // factor)
        if any(row[k] != v for k, v in expected.items()):
            raise AssertionError(f'wrong delivery at {pa}: {row} vs {expected}')
        cursor = pa + span
    starts = [i for i, row in enumerate(rows) if row['first_carrier_frame'] == 0]
    cursor = 0
    for start, end in zip(starts, starts[1:] + [len(rows)]):
        stop = cursor + sum(row['byte_count'] for row in rows[start:end])
        if pbr:
            frames = list(pbr_frames(data[cursor:stop]))
            audible = next(i + f[4] for i, f in enumerate(frames, kept[start]) if f[4] is not None)
            peak = render(args.cli, root, [(at, au) for at, au, *_ in frames], rate, kept[start], audible, totals)
            totals['peak_error'] = max(totals['peak_error'], peak)
        else:
            compare_pcm(args.cli, root, data[cursor:stop], kept[start], int(timeline[0][1] * rate), totals)
        cursor = stop
    totals.update(runs=1, kept=len(kept), discarded=len(units) - len(kept))


def verify(args, root):
    spec = tables(args.pdf)
    receiver = build(args, root)
    subprocess.run([args.fixture, root], check=True)
    seen = {'raw': set(), 'fefe': set()}
    totals = Counter()
    pbr = args.fault == 'prefetch'
    for lanes, name, counts in ((2, 'objects', (1, 2, 4)), (8, 'objects-192000', (1, 2, 4, 8))):
        suffix = 'pbr' if pbr else 'pbr-reference'
        audio = track(root / f'{name}-{suffix}.dtsuhd', clock=96000)
        samples = list(audio.samples)
        i = 4 if pbr else 2
        pos = samples[i].index(bytes.fromhex('41a29547'))
        if args.fault == 'segment':
            head, tail = samples[i][:pos + 8], samples[i][pos + 8:]
            samples[i] = head + change_xll_segments(head, tail, 0, same_duration=audio.rate == 48000)
        else:
            # In the smoothed signal AU 4 supplies 1024 bytes of AU 5.
            samples[i] = change_set_rate(samples[i], pos + 16, 6 if audio.rate == 48000 else 8)
        source = root / 'input.mp4'
        source.write_bytes(mp4(pcm_track(), replace(audio, samples=tuple(samples)),
                               fragmented=True, fragment_size=2)[0])
        timeline = timestamps(*packets(args.ffprobe, source))
        width = 2 * lanes
        for mapping, codes in seen.items():
            for count in counts:
                wire = b''.join(reference([au], 2048 * width // count, count, 1 << (i % 4), mapping == 'fefe')[0]
                                for i, au in enumerate(samples))
                wire, events = with_pause(wire, pause(0, lanes, stop=not pbr), width, (5 if pbr else 6) * 2048)
                records = list(timed_bursts(receiver, wire, lanes, 192000, events, totals))
                units = list(complete_units(records, wire, width, mapping, *spec))
                check_packets(units, timeline, width * 192000)
                for n, (pa, held, body) in enumerate(records):
                    i, index = divmod(n, count)
                    pts, duration = timeline[i][:2]
                    bursts, ordinal, factor = spec[1][body[0]]
                    period = spec[0][wire[pa + 5] & 7] // (lanes // 2)
                    deadline = pa // width + (bursts - ordinal) * period + bursts * period // factor
                    if (bursts, ordinal, factor) != (count, index, 1 << (i % 4)) or (
                            deadline != (pts + duration + duration / factor) * 192000 + held):
                        raise AssertionError(f'wrong control or deadline at {pa}')
                    codes.add(body[0])
                totals.update(bursts=len(records), physical=len(units))
                capture(args, root, wire, lanes, mapping, count, units, timeline, audio.rate, totals)
    if any(codes != spec[1].keys() for codes in seen.values()):
        raise AssertionError('incomplete MBControl coverage')
    print(json.dumps(dict(controls_per_mapping=len(spec[1]), results=totals), indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture')
    parser.add_argument('--cli', type=Path, required=True, help='ooa with DTS-UHD XLL rendering')
    parser.add_argument('--iec', type=Path, required=True, help='bitstream-decoders iec.rs')
    parser.add_argument('--pdf', type=Path, required=True, help='IEC 61937-5:2006/AMD1:2019 preview')
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--fault', choices=('segment', 'rate', 'prefetch'), default='segment')
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))
