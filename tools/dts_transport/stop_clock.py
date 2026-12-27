#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare paired PBR captures differing only in the IEC STOP bit."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import tempfile

from loss_clock import check_packets, complete_units
from mbcontrol_clock import build_pause, kodi_gaps, tables, with_pause
from receiver_clock import build, mp4, packets, pcm_track, timed_bursts, timestamps, track
from transport_pbr_receiver import pbr_frames, render
from transport_uhd_receiver import reference


def unpack(tool, root, wire, records, timeline, lanes, mapping, stop, hint, spec):
    rate, width = 192000, 2 * lanes
    units = complete_units(records, wire, width, mapping, *spec)
    check_packets(units, timeline, rate * width)
    origin = (1 << 32) + 71
    clock, out = root / 'capture.txt', root / 'received.es'
    clock.write_text(f'{origin} {rate} {lanes} {len(wire) // width}\n', encoding='ascii')
    report = subprocess.check_output([tool, 'unpack', 'dts-iv', '-', out, '--clock', clock], input=wire)
    data = out.read_bytes()
    out.unlink()
    rows = list(map(json.loads, report.splitlines()))

    # The external sniffer supplies Pa offsets and the accumulated gap.
    # The table lookup and the STOP interpretation are local to this test.
    periods, controls = spec
    index = cursor = 0
    for i, (row, packet) in enumerate(zip(rows, timeline, strict=True)):
        pts, duration, size, _, digest = packet
        at, held, body = records[index]
        count, _, factor = controls[body[0]]
        for j in range(count):
            pa, _, fragment = records[index + j]
            if controls[fragment[0]] != (count, j, factor):
                raise AssertionError(f'inconsistent MBControl at {pa}')
            period = periods[wire[pa + 5] & 7] // (lanes // 2)
            deadline = pa // width + (count - j) * period + count * period // factor
            if deadline != (pts + duration + duration / factor) * rate + held:
                raise AssertionError(f'wrong nominal output time at {pa}')
        index += count
        segment = int(stop and i >= 4)
        start = (pts - timeline[4][0]) * rate if segment else pts * rate + held
        expected = dict(segment_index=segment, byte_offset=at, byte_count=size, mapping=mapping,
                        capture_first_carrier_frame=origin + at // width, first_carrier_frame=start,
                        missing_carrier_frames=0, discarded_bytes=0, carrier_frames=duration * rate,
                        carrier_rate_hz=rate, carrier_channels=lanes, bursts_per_au=count, delay_factor=factor,
                        nominal_delay_frames=(duration + duration / factor) * rate,
                        pause_carrier_frames=held if i == 4 else 0, first_gap_samples=hint if i == 4 else 0)
        if any(row[key] != value for key, value in expected.items()):
            raise AssertionError(f'wrong delivery at {at}: {row} vs {expected}')
        if 'SHA256:' + sha256(data[cursor:cursor + size]).hexdigest() != digest:
            raise AssertionError(f'AU {i} differs from MP4')
        cursor += size
    if index != len(records) or cursor != len(data):
        raise AssertionError('unaccounted carrier bursts or compressed bytes')
    return rows, data


def render_segments(cli, root, rows, data, rate, totals):
    # Follow the delivered segment boundaries. A continuous decoder consumes AU 4
    # from its queue. A fresh decoder waits for the marker due at AU 5.
    starts = [i for i, row in enumerate(rows) if row['first_carrier_frame'] == 0]
    frames = list(pbr_frames(data))
    for first, end in zip(starts, starts[1:] + [len(rows)]):
        audible = next(i + frames[i][4] for i in range(first, end) if frames[i][4] is not None)
        render(cli, root, [(at, unit) for at, unit, *_ in frames[first:end]], rate, first, audible, totals)


def verify(args, root):
    spec = tables(args.pdf)
    receiver, pause = build(args, root), build_pause(args, root)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    seen = {'raw': set(), 'fefe': set()}
    for lanes, name, counts in ((2, 'objects-pbr', (1, 2, 4)), (8, 'objects-192000-pbr', (1, 2, 4, 8))):
        audio = track(root / f'{name}.dtsuhd', clock=96000)
        container = root / 'source.mp4'
        container.write_bytes(mp4(pcm_track(), audio, fragmented=lanes == 8, fragment_size=2)[0])
        timeline = timestamps(*packets(args.ffprobe, container))
        gap, _, info = kodi_gaps(pause, lanes, 192000, audio.rate)
        width = 2 * lanes
        frames = int(timeline[0][1] * 192000)
        for mapping, controls_seen in seen.items():
            for count in counts:
                # The Python reference supplies all audio periods. Vary
                # DelayFactor in each half without disturbing the XLL queue.
                wire = b''.join(reference([au], frames * width // count, count, 1 << (i % 4), mapping == 'fefe')[0]
                                for i, au in enumerate(audio.samples))
                capture, events = with_pause(wire, gap, width, 4 * frames)
                for stop in (False, True):
                    totals = stats.setdefault('stop' if stop else 'pause', Counter())
                    if stop:
                        # Table 9. Turn the second Kodi pause into STOP,
                        # preserving the first gap hint and every timestamp.
                        at = (4 * frames + 3) * width + 5
                        capture = capture[:at] + b'\x01' + capture[at + 1:]
                    records = list(timed_bursts(receiver, capture, lanes, 192000, events, totals))
                    controls_seen.update(body[0] for _, _, body in records)
                    rows, data = unpack(args.tool, root, capture, records, timeline, lanes, mapping, stop,
                                        info['declared'], spec)
                    render_segments(args.cli, root, rows, data, audio.rate, totals)
                    totals.update(runs=1, bursts=len(records), aus=len(rows), wire_bytes=len(capture))
    if any(values != spec[1].keys() for values in seen.values()):
        raise AssertionError('incomplete MBControl coverage')
    print(json.dumps(dict(controls_per_mapping=len(spec[1]), results=stats), indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture')
    parser.add_argument('--cli', type=Path, required=True, help='ooa with DTS-UHD XLL rendering')
    parser.add_argument('--iec', type=Path, required=True, help='bitstream-decoders iec.rs')
    parser.add_argument('--kodi', type=Path, required=True, help='Kodi 21.3 AEPackIEC61937 sources')
    parser.add_argument('--pdf', type=Path, required=True, help='IEC 61937-5:2006/AMD1:2019 preview')
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--cxx', default='c++')
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))
