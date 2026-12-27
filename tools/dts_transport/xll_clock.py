#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Trace ordinary DTS-UHD XLL recovery when only the protected segment clock is wrong."""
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
from transport_resync import change_xll_segments, pause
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
    for i, ((_, _, au), (_, duration, _, sync, _)) in enumerate(zip(units, timeline, strict=True)):
        if i == 6:
            locked = False
        error = xll_error(au, rate, duration)
        if error:
            totals[error] += 1
        locked = not error and (locked or sync)
        if locked:
            kept.append(i)
    if kept != [0, 1, 4, 5, 6, 7]:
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
    start = 0
    for j, (i, row) in enumerate(zip(kept, rows, strict=True)):
        at, span, au = units[i]
        pa = at + (3 * width if i >= 6 else 0)
        factor = 1 << (i % 4)
        expected = dict(au=j, segment_index=j // 2, mapping=mapping, byte_offset=pa, byte_count=len(au),
                        carrier_channels=lanes, carrier_rate_hz=192000,
                        bursts_per_au=count, carrier_frames=span // width, first_carrier_frame=2048 * (j % 2),
                        capture_first_carrier_frame=origin + pa // width, pause_carrier_frames=3 if i == 6 else 0,
                        discarded_bytes=2 * span if i == 4 else 0, missing_carrier_frames=0, delay_factor=factor,
                        nominal_delay_frames=2048 + 2048 // factor)
        if any(row[k] != v for k, v in expected.items()):
            raise AssertionError(f'wrong delivery at {pa}: {row} vs {expected}')
        if j % 2:
            end = start + rows[j - 1]['byte_count'] + row['byte_count']
            compare_pcm(args.cli, root, data[start:end], i - 1, int(timeline[i][1] * rate), totals)
            start = end
    totals.update(runs=1, kept=len(kept), discarded=len(units) - len(kept))


def verify(args, root):
    spec = tables(args.pdf)
    receiver = build(args, root)
    subprocess.run([args.fixture, root], check=True)
    seen = {'raw': set(), 'fefe': set()}
    totals = Counter()
    for lanes, name, counts in ((2, 'objects', (1, 2, 4)), (8, 'objects-192000', (1, 2, 4, 8))):
        audio = track(root / f'{name}-pbr-reference.dtsuhd', clock=96000)
        samples = list(audio.samples)
        cut = samples[2].index(bytes.fromhex('41a29547')) + 8
        head, tail = samples[2][:cut], samples[2][cut:]
        samples[2] = head + change_xll_segments(head, tail, 0, same_duration=audio.rate == 48000)
        source = root / 'input.mp4'
        source.write_bytes(mp4(pcm_track(), replace(audio, samples=tuple(samples)),
                               fragmented=True, fragment_size=2)[0])
        timeline = timestamps(*packets(args.ffprobe, source))
        width = 2 * lanes
        for mapping, codes in seen.items():
            for count in counts:
                wire = b''.join(reference([au], 2048 * width // count, count, 1 << (i % 4), mapping == 'fefe')[0]
                                for i, au in enumerate(samples))
                wire, events = with_pause(wire, pause(0, lanes, stop=True), width, 6 * 2048)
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
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))
