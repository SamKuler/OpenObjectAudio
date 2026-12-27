#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare changing DTS-UHD burst periods within an eight-AU XLL prefetch group."""
import argparse
from collections import Counter
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import struct
import subprocess
import tempfile

import receiver_clock as clock
from transport_uhd_receiver import build, read_native, sequences, stream


def native_results(args, native, wire, expected, lanes, rate):
    """Record direct demuxer output independently of software reassembly."""
    data = subprocess.check_output([native, str(lanes), str(rate)], input=wire)
    oversized, units = read_native(BytesIO(data))
    probe = subprocess.run([args.ffprobe, '-v', 'error', '-f', 'spdif', '-show_entries', 'packet=data_hash',
                            '-show_data_hash', 'sha256', '-of', 'json', 'pipe:0'], input=wire, capture_output=True)
    packets = json.loads(probe.stdout).get('packets', [])
    hashes = ['SHA256:' + sha256(b).hexdigest() for b in expected]
    return dict(runs=1, rust_oversize=oversized, rust_units=len(units), rust_exact=int(units == tuple(expected)),
                spdif_failed=int(probe.returncode != 0), spdif_packets=len(packets),
                spdif_exact=int([p['data_hash'] for p in packets] == hashes))


def carriers(args, root, clip, mapping, native, samples):
    # Each sender keeps its fixed configuration. Splice only whole AUs
    # from independent encodings of the same eight physical inputs.
    result = {}
    direct = Counter()
    for count in (1, 2, 4, 8):
        for delay in (1, 2, 4, 8):
            out = root / 'fixed.iec'
            subprocess.check_output([args.tool, 'pack', 'dts-uhd', clip, out, '--coded-stream', '1',
                                     '--carrier-channels', '8', '--bursts-per-au', str(count),
                                     '--delay-factor', str(delay), '--uhd-payload', mapping, '--chunk-frames', '257'])
            wire = out.read_bytes()
            out.unlink()
            if len(wire) != 8 * 32768:
                raise AssertionError('unexpected carrier length')
            result[count, delay] = wire
            if delay == 1:
                direct.update(native_results(args, native, wire, samples, 8, 192000))
    return result, direct


def receive(receiver, scanner, wire, fefe, controls, extract, stats):
    # Use physical Pa offsets. The Sniffer's shortest learned period
    # cannot predict when the sender switches back to a longer burst.
    _, records = clock.listen(receiver, wire, 8, 192000)
    data = BytesIO()
    parts = []
    while header := records.read(10):
        at, size = struct.unpack('<QH', header)
        payload = records.read(size + size % 2)
        pc, = struct.unpack_from('<H', wire, at + 4)
        data.write(struct.pack('<QHH', at, pc, size) + payload)
        extract.update(sniffer_payloads=1)
        controls.add(payload[0])
        if fefe:
            parts.append((at, payload[12:size]))
    if fefe:
        if stream(scanner, wire) != parts:
            raise AssertionError('X88 and IEC word extraction disagree on chunk locations or data')
        extract.update(x88_fragments=len(parts))
    # The project adapter interprets MBControl, not the third-party readers.
    data.seek(0)
    return sequences(data, len(wire), 192000 * 16, stats, fefe)


def check(args, root, name, mapping, native, scanner, receiver):
    clip = root / 'source.mp4'
    audio = clock.track(root / (name + '.dtsuhd'), clock=96000)
    clip.write_bytes(clock.mp4(clock.pcm_track(), audio, fragmented=True, fragment_size=2)[0])
    timeline = clock.timestamps(*clock.packets(args.ffprobe, clip))
    stats = Counter()
    extract = Counter()
    fixed, direct = carriers(args, root, clip, mapping, native, audio.samples)
    controls = set()
    schedule = root / 'capture.txt'
    schedule.write_text(''.join(f'{71+i*2048} 192000 8 2048\n' for i in range(8)), encoding='ascii')
    for rotation in range(4):
        counts = (8, 1, 4, 2, 8, 2, 1, 4)
        choices = [(count, (2, 4, 1, 8)[(i+rotation) % 4]) for i, count in enumerate(counts)]
        wire = b''.join(fixed[key][i*32768:(i+1)*32768] for i, key in enumerate(choices))
        bursts = receive(receiver, scanner, wire, mapping == 'fefe', controls, extract, stats)
        output = root / 'recovered.es'
        report = subprocess.check_output([args.tool, 'unpack', 'dts-iv', '-', output, '--clock', schedule], input=wire)
        if output.read_bytes() != b''.join(audio.samples):
            raise AssertionError('timed receiver changed the physical AU sequence')
        output.unlink()
        rows = map(json.loads, report.splitlines())
        for burst, row, expected, choice in zip(bursts, rows, timeline, choices, strict=True):
            au, count, delay, start, stop = burst
            pts, duration, size, _, digest = expected
            if (start, stop - start, len(au), 'SHA256:' + sha256(au).hexdigest()) != (pts, duration, size, digest):
                raise AssertionError('physical AU content or Pa time differs from fragmented MP4')
            if (count, delay) != choice or (row['bursts_per_au'], row['delay_factor']) != choice:
                raise AssertionError('MBControl changed')
            if (row['segment_index'] or row['discarded_bytes'] or row['byte_count'] != size or
                    row['byte_offset'] != start * 192000 * 16 or row['mapping'] != mapping):
                raise AssertionError('unexpected physical AU boundary or loss of lock')
            if (row['capture_first_carrier_frame'] != 71 + start * 192000 or row['missing_carrier_frames'] or
                    row['first_carrier_frame'] != start * 192000 or row['carrier_frames'] != duration * 192000 or
                    Fraction(row['nominal_delay_frames'], 192000) != duration + duration / delay):
                raise AssertionError('capture or nominal clock differs from the packet clock')
        stats.update(physical_aus=len(choices), wire_bytes=len(wire), changes=len(choices) - 1)
    if len(controls) != 60:
        raise AssertionError('incomplete MBControl coverage')
    report = dict(source=name, mapping=mapping, direct_fixed=direct, extraction=extract,
                  ooa_mbcontrol=dict(controls=len(controls), **stats))
    if direct['rust_units'] or direct['spdif_packets']:
        report['review'] = 'Check direct profile 1 demuxing against the exact AU counts and hashes.'
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('tool', 'fixture', 'refs', 'ffprobe'):
        parser.add_argument('--' + key, required=True, type=Path)
    parser.add_argument('--cc', default='cc')
    args = parser.parse_args()
    version = subprocess.check_output([args.ffprobe, '-version'], text=True).splitlines()[0]
    if version.split()[2] != '9.1':
        raise ValueError('expected FFprobe 9.1')
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        subprocess.run([args.fixture, root], check=True)
        native, scanner = build(args.refs, root, args.cc)
        receiver = clock.build(argparse.Namespace(iec=args.refs / 'iec.rs'), root)
        # Three self-authored, fixed-size core frames establish that both
        # direct demuxers can actually read the 16-bit carrier.
        source, output = root / 'core.dts', root / 'core.iec'
        subprocess.check_output([args.tool, 'pack', 'dts', source, output])
        core = source.read_bytes()
        control = native_results(args, native, output.read_bytes(), [core[i:i+192] for i in range(0, len(core), 192)],
                                 2, 48000)
        if not control['rust_exact'] or not control['spdif_exact']:
            raise AssertionError(f'DTS Core control failed: {control}')
        print(json.dumps(dict(source='core', direct_fixed=control)))
        for name in ('objects-pbr', 'objects-192000-pbr'):
            for mapping in ('raw', 'fefe'):
                print(json.dumps(check(args, root, name, mapping, native, scanner, receiver)))


if __name__ == '__main__':
    main()
