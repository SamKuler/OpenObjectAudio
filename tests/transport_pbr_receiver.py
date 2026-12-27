# SPDX-License-Identifier: Apache-2.0
"""Offline DTS-UHD reception, physical framing and cold XLL acquisition. See docs/TRANSPORT_API.md."""
import argparse
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from cli_tests import wave_planes
from dts_cli import source_pair
from dts_mp4_fixture import PREDICTIVE, SYNC, mp4, pcm_track, track
from transport_uhd_receiver import build_scanner, reads_pd, scanner_records, stream, stream_chunks
from verify_dts_transport import burst, packets


def pbr_payloads(data):
    """TS 103 491 Tables 6-11, 6-12, 6-20 and 6-26 for the one-presentation XLL fixtures."""
    def read(width):
        nonlocal pos
        value = 0
        for _ in range(width):
            value = value * 2 + ((data[pos // 8] >> (7 - pos % 8)) & 1)
            pos += 1
        return value

    def variable(widths=(2, 4, 6, 8)):
        base = 0
        for width in widths[:-1]:
            if not read(1):
                return base + read(width)
            base += 1 << width
        return base + read(widths[-1])

    at = 0
    ids = {}
    while at < len(data):
        pos = (at + 4) * 8
        sync = data.startswith(SYNC, at)
        header = variable((5, 8, 10, 12)) + 1
        if sync:
            ids.clear()
            if read(1):
                raise AssertionError('expected a general mix')
            read(6 if read(1) else 12)  # Stream version
            ticks = (512, 480, 384)[read(2)] * (1 + read(3))
            clock = (32000, 44100, 48000)[read(2)]
            if read(1):
                read(36)
            rate = clock << read(2)
            read(2)  # Reserved and interactive limits
            if variable((0, 2, 4, 5)) or not read(1):
                raise AssertionError('expected one selectable presentation')
        elif not at or not data.startswith(PREDICTIVE, at):
            raise AssertionError(f'unexpected FTOC at {at}')

        for _ in range(variable()):
            header += variable((6, 9, 12, 15))
            read(1)  # CRC already counted in the metadata chunk size
        for _ in range(variable()):
            index = variable()
            if sync or read(1):
                ids[index] = variable()
            if ids[index]:
                variable((9, 11, 13, 16))  # Logical audio due, independent of bytes sent
        if sync and not read(1):
            raise AssertionError('expected PBR smoothing')
        width = 9 + 3 * read(2)
        physical = 1 + read(width)
        delay = offset = None
        if read(1):
            read(2)  # Buffer size
            delay = read(8)
            offset = 4 * read(width - 2)
        # §6.4.16.7 aligns the start of the transmitted audio to a DWORD.
        end = at + ((header + 3) & ~3) + physical
        if end > len(data):
            raise AssertionError(f'incomplete PBR frame at {at}')
        yield (at, data[at:end], Fraction(ticks, clock), rate, delay), data[end - physical:end], offset
        at = end


def pbr_frames(data):
    for frame, _, _ in pbr_payloads(data):
        yield frame


def frames(scanner, chunks, lookahead, expected):
    # Preserve arrival boundaries. The second HAL instance sees neither
    # MBControl nor carrier offsets. It closes a frame at the next sync word.
    data = b''.join(struct.pack('<H', len(chunk)) + chunk for _, chunk in chunks + lookahead)
    found = list(scanner_records([scanner, 'stream-es'], data))
    if len(found) != expected:
        raise AssertionError(f'X88 returned {len(found)} of {expected} AUs')
    return found


def render(cli, root, units, rate, first, audible, totals):
    path, wav = root / 'received.dtsuhd', root / 'received.wav'
    path.write_bytes(b''.join(unit for _, unit in units))
    subprocess.run([cli, 'render', path, '--target', '5.1', '--output', wav, '--overwrite'],
                   stdout=subprocess.DEVNULL, check=True)
    planes = wave_planes(wav)
    rows = map(json.loads, wav.with_suffix('.wav.jsonl').read_text().splitlines())
    width = 512 * rate // 48000
    intervals = [(row['source_byte'], row['access_unit_bytes'], row['sample_rate'], row['start_sample'],
                  row['sample_count'], row['uhd_pbr']['muted']) for row in rows if row['type'] == 'frame']
    origin = units[0][0]
    if intervals != [(at - origin, len(data), rate, i * width, width, first + i < audible)
                     for i, (at, data) in enumerate(units)]:
        raise AssertionError('wrong physical frame, acquisition time or sample clock')
    if [len(p) for p in planes] != [width * len(units)] * 6:
        raise AssertionError('wrong length for the received timeline')
    # XLL markers and delays from fixtures/dts_uhd_pbr.hpp. Only audio
    # available after cold acquisition is audible, at its original position.
    peak = 0.
    for i, sample in enumerate(zip(*planes), first * width):
        au = i // width
        expected = [0.] * 6
        if au >= audible:
            left = 4 if au % 2 else 0
            expected[left:left + 2] = source_pair(i)
        errors = [abs(x - y) for x, y in zip(sample, expected)]
        if not all(error <= 1e-6 for error in errors):
            raise AssertionError(f'wrong received 5.1 sample at {i}: {sample} != {expected}')
        peak = max(peak, *errors)
    totals.update(pcm_frames=len(planes[0]), muted_frames=(audible - first) * width)
    return peak


def check_phases(scanner, wire, lanes, expected, totals):
    # Every carrier-frame position modulo the 512-byte read size, all
    # within the first burst. The initial two-byte read shifts the split.
    for cut in range(2 * lanes, 513, 2 * lanes):
        direct = list(stream_chunks(scanner, wire[cut:], 2))
        if len(direct) != len(expected):
            raise AssertionError(f'X88 fragment count changed at byte {cut}')
        for (start, data), (pa, chunk) in zip(direct, expected):
            if 8 < (cut + 2) % 512 <= 20:
                if not reads_pd(wire, pa, cut + start, data):
                    raise AssertionError(f'unexpected partial header read at {pa}')
                totals.update(pd_reads=1)
            elif (cut + start, data) != (pa + 20, chunk):
                raise AssertionError(f'wrong direct fragment at {pa}')
        if stream(scanner, wire[cut:], cut, defer=True) != expected:
            raise AssertionError(f'wrong deferred fragments after byte {cut}')
        totals.update(phases=1, deferred_chunks=len(expected))

    # Transport-only probe. Start the second fragment with Pa/Pb bytes,
    # leaving twelve bytes from that marker to the first read boundary.
    # Withholding all twelve would cut the real wrapper at byte twenty.
    pa, chunk = expected[0]
    probe = wire[pa:pa + 20] + wire[:4] + wire[pa + 24:2 * pa]
    if stream(scanner, probe, first=32, defer=True) != [(0, b'\xf8\x72\x4e\x1f' + chunk[4:])]:
        raise AssertionError('payload marker displaced the FEFE header')


def starts_at(scanner, wire, bursts, count, lookahead, records, totals):
    yield 0, bursts
    for first in range(1, len(records)):
        if 'K' in records[first]['flags']:
            # Start a fresh IEC scan just before the final chunk of the
            # preceding predictive frame. Keep its absolute Pa position.
            orphan = first * count - 1
            start = bursts[orphan][0] - 30
            chunks = stream(scanner, wire[start:], start)
            if chunks != bursts[orphan:]:
                raise AssertionError('unexpected recovery from partial carrier')
            # The ES scanner measures sync-to-sync distances, but the first
            # marker and the next arrive in different calls. The first
            # marker position is local to a call, so the read cursor lags.
            packets_left = records[first:]
            shifted = frames(scanner, chunks, lookahead, len(packets_left))
            data = b''.join(chunk for _, chunk in chunks)
            cursor = 0
            for (offset, unit), record in zip(shifted, packets_left):
                n = int(record['size'])
                if ((offset, unit) != (cursor, data[cursor:cursor + n])
                        or 'SHA256:' + sha256(unit).hexdigest() == record['data_hash']):
                    raise AssertionError('unexpected orphan handling in the pinned HAL')
                cursor += n
            totals.update(orphan_shifted_aus=len(shifted), restarts=1)
        else:
            # Cut inside the first FEFE wrapper of a sync AU. The next
            # complete sequence has a predictive FTOC, even at index zero.
            start = bursts[(first - 1) * count][0] + 16
            chunks = stream(scanner, wire[start:], start, defer=True)
            totals.update(predictive_restarts=1)
        # Only the test host reads BurstIndex. Give the ES scanner every
        # chunk from the first complete sequence, including predictions.
        index = next(i for i, (pa, _) in enumerate(chunks) if (wire[pa + 9] & 0x1c) == 0)
        yield first, chunks[index:]


def compare(units, starts, byte_rate, base, records):
    if len(units) != len(records):
        raise AssertionError(f'recovered {len(units)} of {len(records)} AUs')
    for (at, unit), record in zip(units, records):
        pa, end = starts[at], starts[at + len(unit)]
        actual = (Fraction(pa, byte_rate), Fraction(end - pa, byte_rate), len(unit),
                  unit.startswith(SYNC), 'SHA256:' + sha256(unit).hexdigest())
        expected = (base * record['pts'], base * record['duration'], int(record['size']),
                    'K' in record['flags'], record['data_hash'])
        if actual != expected:
            raise AssertionError(f'physical AU differs at Pa {pa}: {actual} != {expected}')


def check_ftoc(args, root, wire, info, rate, timeline, totals):
    # Strip each wrapper independently. Keep Pa positions for the clock
    # comparison, but give the field reader only the compressed bytes.
    data = bytearray()
    starts = {}
    pa = 0
    first_chunks = []
    count = info['bursts_per_au']
    while pa < len(wire):
        index = len(starts) % count
        starts[len(data)] = pa
        if not index:
            first_chunks.append(len(data))
        pa, body = burst(wire, pa, 1)
        ctrl = body[0]
        if (ctrl >> 7, (1, 2, 4, 8)[ctrl >> 5 & 3], ctrl >> 2 & 7, (8, 4, 2, 1)[ctrl & 3]) != (0, count, index, 2):
            raise AssertionError('unexpected PBR multi-burst control')
        if args.ftoc == 'fefe':
            if (len(body) <= 12 or body[1:10] != bytes.fromhex('01000000000000fefe')
                    or int.from_bytes(body[10:12], 'big') != len(body) - 12):
                raise AssertionError('invalid PBR FEFE header')
            data.extend(body[12:])
        else:
            data.extend(body[1:])
    starts[len(data)] = pa
    parsed = list(pbr_frames(data))
    if [frame[0] for frame in parsed] != first_chunks or (len(starts) - 1) % count:
        raise AssertionError('physical frames do not align with complete burst sequences')
    units = [(at, unit) for at, unit, *_ in parsed]
    base, records = timeline
    compare(units, starts, 2 * info['carrier_channels'] * info['carrier_rate_hz'], base, records)
    for i, (_, unit, interval, hz, _) in enumerate(parsed):
        if (interval, hz) != (base * records[i]['duration'], rate):
            raise AssertionError(f'FTOC clock differs at AU {i}')
        if unit.startswith(SYNC):
            # §6.4.16.6. Only the first XLL marker after acquisition sets the delay.
            audible = next(j + parsed[j][4] for j in range(i, len(parsed)) if parsed[j][4] is not None)
            render(args.cli, root, units[i:], rate, i, audible, totals)
            totals.update(acquisitions=1)
    totals.update(configs=1, chunks=len(starts) - 1, physical_aus=len(units))


def check(args, root, scanner, wire, info, rate, timeline, totals):
    base, records = timeline
    byte_rate = 2 * info['carrier_channels'] * info['carrier_rate_hz']
    count = info['bursts_per_au']
    bursts = stream(scanner, wire)
    # Even for eight bursts the first two chunks together cover the
    # eight bytes of lookahead required by the HAL sync scanner.
    lookahead = bursts[:2]
    totals.update(configs=1, chunks=len(bursts))
    check_phases(scanner, wire, info['carrier_channels'], bursts[1:], totals)
    for first, chunks in starts_at(scanner, wire, bursts, count, lookahead, records, totals):
        packets_left = records[first:]

        # Map the ES scanner's compressed-byte offsets back to the IEC
        # scanner's Pa positions, independently of the configured count.
        starts = {}
        cursor = 0
        for pa, data in chunks:
            starts[cursor] = pa
            cursor += len(data)
        starts[cursor] = len(wire)
        units = frames(scanner, chunks, lookahead, len(packets_left))
        compare(units, starts, byte_rate, base, packets_left)
        # A complete sequence alone cannot establish the decoder history.
        # Locate the sync signature on frames returned by the ES scanner,
        # independently of fragment sizes or the MP4 sample table.
        skip = next((i for i, (_, data) in enumerate(units) if data.startswith(SYNC)), len(units))
        if skip:
            totals.update(skipped_predictions=skip, after_prediction_aus=len(units) - skip)
        else:
            totals['resumed_aus' if first else 'continuous_aus'] += len(units)
        if skip == len(units):
            totals.update(no_sync_tails=1)
            continue
        acquired = first + skip
        audible = {0: 3, 2: 4, 4: 5, 6: 6}[acquired]
        render(args.cli, root, units[skip:], rate, acquired, audible, totals)


def verify(args, root):
    scanner = build_scanner(args.refs, root, args.cc) if args.refs else None
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, lanes, counts in (('objects-pbr', 2, (2, 4)), ('objects-192000-pbr', 8, (4, 8))):
        audio = track(root / f'{name}.dtsuhd', clock=96000)
        if args.ftoc:
            # AU 0 carries the discarded end of an earlier XLL frame. Put
            # both sync patterns inside it after fixing the sample boundaries.
            first = audio.samples[0][:-8] + SYNC + PREDICTIVE
            audio = replace(audio, samples=(first, *audio.samples[1:]))
        container = root / f'{name}.mp4'
        container.write_bytes(mp4(pcm_track(), audio, fragmented=lanes == 8, fragment_size=2)[0])
        timeline = packets(args.ffprobe, container)
        totals = Counter()
        for count in counts:
            dst = root / f'{name}-{count}.iec'
            info = json.loads(subprocess.check_output([
                args.tool, 'pack', 'dts-uhd', container, dst, '--coded-stream', '1',
                '--carrier-channels', str(lanes), '--bursts-per-au', str(count),
                '--delay-factor', '2', '--uhd-payload', args.ftoc or 'fefe', '--chunk-frames', '257']))
            if (info['carrier_channels'], info['bursts_per_au']) != (lanes, count):
                raise AssertionError('unexpected carrier configuration')
            if args.ftoc:
                check_ftoc(args, root, dst.read_bytes(), info, audio.rate, timeline, totals)
            else:
                check(args, root, scanner, dst.read_bytes(), info, audio.rate, timeline, totals)
        stats[name] = totals
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--cli', type=Path, required=True, help='ooa with native DTS-UHD scene rendering')
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--refs', type=Path, help='directory containing aml_dtsx_dec_api.c')
    mode.add_argument('--ftoc', choices=('raw', 'fefe'), help='frame by PBR fields with sync patterns in audio')
    parser.add_argument('--cc', default='cc', help='C11 compiler')
    parser.add_argument('--ffprobe', default='ffprobe')
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))
