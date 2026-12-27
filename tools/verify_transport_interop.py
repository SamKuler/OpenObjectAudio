#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline IEC 61937 interop with FFmpeg 9.1 and optional DTS-HD corpus references."""
import argparse
from collections import Counter, defaultdict
from fractions import Fraction
from hashlib import sha256
from itertools import product
import json
from pathlib import Path
from struct import pack
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from dts_core_reference import core_frames
from fixtures.dts_embedded import split_core
from streams_cli import HERE as TESTS, swap
from streams_oracle import encode, exact, worker
from transport_cli import chain
from transport_unpack import mat_crossings
from truehd_containers import access_units, interleave_ac3
from truehd_pcm import AU_FRAMES
from truehd_probe import SMPTE_TIMESTAMP
from truehd_render_clock import stream


def remux(ff, data, source, target, *options):
    return subprocess.check_output([*ff, '-f', source, '-i', 'pipe:0', '-c:a', 'copy',
                                    *options, '-f', target, 'pipe:1'], input=data)


def pack14(frame):
    # Each Core frame starts on a fresh, sign-extended 14-bit word.
    bits = ''.join(f'{byte:08b}' for byte in frame)
    return b''.join(int(bits[i] * 2 + bits[i:i+14].ljust(14, '0'), 2).to_bytes(2, 'big')
                    for i in range(0, len(bits), 14))


def receive_periods(tool, codec, reference, original, rate, counts=None):
    """Receive FFmpeg periods with an authored pause, STOP and clean restart."""
    frames, lanes, hz, spacing = {
        'ac3': (1536, 2, rate, 12),
        'eac3': (6144, 2, rate * 4, 16),
        'truehd': (3840, 8, 192000 if rate % 48000 == 0 else 176400, 16),
    }[codec]
    stride = 2 * lanes
    period = frames * stride
    n = len(reference) // period
    if counts is None:
        counts = [1] * n
        sizes = [int.from_bytes(reference[i+6:i+8], 'little') // (8 if codec == 'ac3' else 1)
                 for i in range(0, len(reference), period)]
    else:
        units = iter(access_units(original))
        sizes = [sum(len(next(units)) for _ in range(count)) for count in counts]
    if len(counts) != n or sum(sizes) != len(original):
        raise AssertionError(f'{codec} reference boundaries do not cover the source')
    pause = pack('<6H', 0xf872, 0x4e1f, 3, 32, 127, 0).ljust(spacing, b'\0')
    stop = pack('<6H', 0xf872, 0x4e1f, 0x103, 32, 0, 0).ljust(spacing, b'\0')
    capture = reference[:period] + pause + reference[period:] + stop + reference
    with tempfile.TemporaryDirectory() as tmp:
        dest = Path(tmp) / 'received.bin'
        report = subprocess.check_output([tool, 'unpack', codec, '-', dest], input=capture)
        exact(f'{codec} {rate} Hz restored', dest.read_bytes(), original * 2, 2 * len(original))
    rows = list(map(json.loads, report.splitlines()))
    offset = first = 0
    if len(rows) != 2 * n:
        raise AssertionError(f'{codec} wrong number of periods')
    for index, row in enumerate(rows):
        paused = spacing if index in (1, n) else 0
        offset += paused
        expected = dict(period=index, segment_index=index // n, first_au=first, access_units=counts[index % n],
                        byte_offset=offset, byte_count=sizes[index % n], capture_first_carrier_frame=offset // stride,
                        first_carrier_frame=offset // stride if index < n else (index - n) * frames,
                        carrier_rate_hz=hz, carrier_channels=lanes, carrier_frames=frames, source_rate_hz=rate,
                        pause_carrier_frames=paused // stride, first_gap_length=127 if index == 1 else 0,
                        stop=index == n)
        if any(row[k] != v for k, v in expected.items()):
            raise AssertionError(f'{codec} period {index}: {row} differs from {expected}')
        offset += period
        first += counts[index % n]


def round_trips(tool, ff, root):
    def check(label, codec, source, original, size, presentation=None, *, rate=48000):
        fmt = codec if presentation is None else 'dts-compatible'
        options = ['--chunk-frames', '257']
        if presentation is not None:
            options += ['--presentation', str(presentation)]
        wire = worker(tool, fmt, source, options=options)
        reference = remux(ff, original, codec, 'spdif')
        exact(label + ' carrier', wire, reference, size)
        if codec in ('ac3', 'eac3'):
            receive_periods(tool, codec, reference, original, rate)
        exact(label + ' payload', original, remux(ff, wire, 'spdif', codec), len(original))

    for rate in (32000, 44100, 48000):
        # AC-3 and E-AC-3 include 256 samples of encoder delay.
        for codec, kbps, period in (('ac3', 448, 6144), ('eac3', 640, 24576)):
            audio = encode(ff, codec, rate, 6, 13 * 1536 - 256, kbps)
            check(f'{codec} {rate} LE', codec, swap(audio), audio, 13 * period, rate=rate)

        audio = encode(ff, 'dts', rate, 2, 16 * 512, 768)
        packed = b''.join(map(pack14, core_frames(audio)))
        for name, data in (('BE16', audio), ('LE16', swap(audio)), ('BE14', packed), ('LE14', swap(packed))):
            check(f'DTS I {rate} {name}', 'dts', data, audio, 16 * 2048)

    # Encode one complete group so each repetition starts at convsync.
    for blocks, kbps in ((1, 6140), (2, 3072), (3, 1500)):
        group = encode(ff, 'eac3', 48000, 2, 1536 - 256, kbps)
        if (1, 2, 3, 6)[(group[4] >> 4) & 3] != blocks:
            raise AssertionError(f'unexpected E-AC-3 block count at {kbps} kbit/s')
        check(f'E-AC-3 {blocks} blocks/frame', 'eac3', (group + swap(group)) * 2, group * 4, 4 * 24576)
    joc = (TESTS / 'c_api_room.ec3').read_bytes()
    check('E-AC-3 JOC', 'eac3', (joc + swap(joc)) * 3, joc * 6, 6 * 24576)

    # Only OOA sees the ExSS directories. FFmpeg receives the selected Core.
    units = core_frames(encode(ff, 'dts', 48000, 2, 32 * 512, 768))
    low, high = units[:16], units[16:]
    both = b''.join(chain(a, b) for a, b in zip(low, high))
    for index, selected in enumerate((low, high), 1):
        check(f'DTS I programme {index}', 'dts', both, b''.join(selected), 16 * 2048, index)
    for kind, distance in (('II', 2), ('III', 4)):
        audio = (root / f'core-span-{distance * 512}.dts').read_bytes()
        source = b''.join(part for unit in core_frames(audio) for part in split_core(unit, distance, inherit=True))
        check(f'DTS {kind} split', 'dts', source, audio, 3 * distance * 2048, 0)


def variable_type_iv(tool, ff, root):
    # Each fixture holds three AUs. Switch period in both directions without
    # changing the 48 kHz base clock or the number of carrier channels.
    for fmt, lanes, ticks in (('dts-hd', 8, (512, 1024, 512)), ('dts-hd-2ch', 2, (2048, 1024, 512, 4096, 512))):
        source = b''.join((root / f'ma-ticks-{n}.dts').read_bytes() for n in ticks)
        wire = worker(tool, fmt, source, options=('--chunk-frames', '257'))
        reference = remux(ff, source, 'dts', 'spdif', '-dtshd_rate', str(48000 * 2 * lanes))
        exact(f'DTS IV {lanes} lanes', wire, reference, 3 * sum(ticks) * 4 * lanes * 2)


def dtshd_packets(tool, ffprobe, path, title):
    from dts_mp4_cli import rows

    probe = json.loads(subprocess.check_output([
        ffprobe, '-v', 'error', '-f', 'dtshd', '-show_data_hash', 'sha256', '-show_entries',
        'packet=pts,duration,pos,size,data_hash:packet_side_data=skip_samples:stream=time_base,sample_rate',
        '-of', 'json', path]))
    stream, = probe['streams']
    base, packets = Fraction(stream['time_base']), probe['packets']
    directory = rows(subprocess.check_output([tool, 'inspect', 'dts', path], text=True))
    if len(directory) != len(packets) or len(packets) != title.units or int(stream['sample_rate']) != title.rate:
        raise AssertionError(f'{path}: FFprobe presentation differs from AUPR-HDR')
    end = 0
    for i, (au, packet) in enumerate(zip(directory, packets)):
        size = au['bytes']
        digest = 'SHA256:' + sha256(title.stream[end:end + size]).hexdigest()
        skip = sum(d.get('skip_samples', 0) for d in packet.get('side_data_list', []))
        payload = int(packet['pos']), int(packet['size']), packet['data_hash']
        clock = base * packet['pts'] * title.rate, base * packet['duration'] * title.rate, skip
        if (au['offset'] != title.offset + end or payload != (au['offset'], size, digest)
                or clock != (i * title.block, title.block, title.delay if i == 0 else 0)):
            raise AssertionError(f'{path}: AU {i} position, payload or clock mismatch')
        end += size
    if end != len(title.stream):
        raise AssertionError(f'{path}: incomplete STRMDATA')
    return base, packets, directory


def clocked_capture(args, root, wire, rate, lanes, start, frames):
    # Carry the LE16 words losslessly in NUT. Drop the middle copy in
    # FFmpeg, retaining its time interval in the recorded packet PTS.
    ff = [args.ffmpeg, '-v', 'error', '-nostdin', '-xerror']
    filters = (f"asetnsamples=n=256:p=0,aselect='not(between(pts,{frames},{2 * frames - 1}))',"
               f"asetpts=PTS+{start}")
    captured = subprocess.check_output([
        *ff, '-f', 's16le', '-ar', str(rate), '-ac', str(lanes), '-i', 'pipe:0',
        '-af', filters, '-c:a', 'pcm_s16le', '-f', 'nut', 'pipe:1'], input=wire * 3)
    probe = json.loads(subprocess.check_output([
        args.ffprobe, '-v', 'error', '-f', 'nut', '-show_entries', 'packet=pts,duration,size:stream=time_base',
        '-of', 'json', 'pipe:0'], input=captured))
    stream, = probe['streams']
    if Fraction(stream['time_base']) * rate != 1:
        raise AssertionError('capture uses a different time base')
    clock = root / 'capture.clock'
    with clock.open('w', encoding='ascii') as log:
        for p in probe['packets']:
            if p['duration'] * lanes * 2 != int(p['size']):
                raise AssertionError('capture packet length differs from carrier duration')
            print(p['pts'], rate, lanes, p['duration'], file=log)
    recorded = remux(ff, captured, 'nut', 's16le')
    if recorded != wire * 2:
        raise AssertionError('capture altered the carrier words')
    return recorded, clock


def received_aus(tool, dest, wire, rate, lanes, base, packets, mapping, bursts, factor,
                 pause_frames=0, gap_hint=0):
    """Compare the production receiver with demuxed packet clocks and hashes."""
    output = subprocess.check_output([tool, 'unpack', 'dts-iv', '-', dest], input=wire)
    data = dest.read_bytes()
    dest.unlink()
    rows = [json.loads(line) for line in output.splitlines()]
    # In single-AU captures the pause follows the last programme frame.
    if pause_frames and len(packets) == 1:
        if not rows or rows.pop() != dict(type='trailing_pause', pause_carrier_frames=pause_frames,
                                          first_gap_samples=gap_hint):
            raise AssertionError('missing or inaccurate trailing pause')
    if len(rows) != len(packets):
        raise AssertionError('receiver packet count mismatch')
    pos = 0
    for i, (row, packet) in enumerate(zip(rows, packets)):
        size = int(packet['size'])
        frames = base * packet['duration'] * rate
        delay = frames + frames / factor if factor else 0
        digest = 'SHA256:' + sha256(data[pos:pos + size]).hexdigest()
        first = base * packet['pts'] * rate + (pause_frames if i else 0)
        expected = dict(au=i, byte_offset=first * lanes * 2, byte_count=size, mapping=mapping,
                        carrier_rate_hz=rate, carrier_channels=lanes, carrier_frames=frames,
                        pause_carrier_frames=pause_frames if i == 1 else 0, first_gap_samples=gap_hint if i == 1 else 0,
                        first_carrier_frame=first, bursts_per_au=bursts,
                        delay_factor=factor, nominal_delay_frames=delay)
        if any(row[k] != v for k, v in expected.items()) or digest != packet['data_hash']:
            raise AssertionError(f'received AU {i} differs from FFprobe: {row}, {packet}')
        pos += size
    duration = sum(p['duration'] for p in packets) * base
    if pos != len(data) or (duration * rate + pause_frames) * lanes * 2 != len(wire):
        raise AssertionError('unaccounted carrier or payload bytes')
    return data, rows


def check_received(args, root, wire, rate, lanes, base, packets, mapping='hd', bursts=1, factor=0,
                   pause_frames=0, gap_hint=0):
    tool = args.tool
    dest = root / 'received.dts'
    data, rows = received_aus(tool, dest, wire, rate, lanes, base, packets, mapping, bursts, factor,
                              pause_frames, gap_hint)
    if not pause_frames:
        # Lose Pa's first byte on entry, then delete the last seven
        # stuffing bytes before a fresh copy of the reference stream.
        # No marker or clock is provided to the production scanner.
        n = int(base * packets[0]['duration'] * rate * lanes * 2)
        prefix, interrupted = wire[1:n], wire[:n - 7]
        capture = prefix + wire + interrupted + wire
        report = subprocess.check_output([tool, 'unpack', 'dts-iv', '-', dest, '--resync'], input=capture)
        if dest.read_bytes() != data * 2:
            raise AssertionError('reacquired payloads differ from the FFprobe-verified AUs')
        dest.unlink()
        recovered = list(map(json.loads, report.splitlines()))
        if len(recovered) != 2 * len(rows):
            raise AssertionError('incomplete receiver reacquisition')
        start = 0
        for segment, gap in enumerate((prefix, interrupted)):
            start += len(gap)
            for i, row in enumerate(rows):
                index = segment * len(rows) + i
                expected = dict(row, au=index, byte_offset=start + row['byte_offset'],
                                segment_index=segment, discarded_bytes=0 if i else len(gap))
                if recovered[index] != expected:
                    raise AssertionError(f'receiver segment {segment} AU {i}: {recovered[index]} != {expected}')
            start += len(wire)
        # Omit one whole programme between identical copies. All Pa/Pb
        # boundaries survive. Only the capture frame numbers reveal loss.
        frames = len(wire) // (lanes * 2)
        capture_start = (1 << 32) + 117
        recorded, clock = clocked_capture(args, root, wire, rate, lanes, capture_start, frames)
        stamps = [capture_start, capture_start + 2 * frames]
        report = subprocess.check_output([tool, 'unpack', 'dts-iv', '-', dest, '--clock', clock], input=recorded)
        timed = list(map(json.loads, report.splitlines()))
        if len(timed) != 2 * len(rows) or dest.read_bytes() != data * 2:
            raise AssertionError('clock gap changed the received AUs')
        dest.unlink()
        for index, row in enumerate(timed):
            segment, i = divmod(index, len(rows))
            expected = dict(rows[i], au=index, segment_index=segment, discarded_bytes=0,
                            byte_offset=segment * len(wire) + rows[i]['byte_offset'],
                            capture_first_carrier_frame=stamps[segment] + rows[i]['first_carrier_frame'],
                            missing_carrier_frames=frames if segment and not i else 0)
            if row != expected:
                raise AssertionError(f'capture AU {index}: {row} != {expected}')
    return len(data)


def uhd_wire(tool, source, samples, duration, lanes, count, factor, mapping, *options):
    from transport_uhd_receiver import reference

    # These streams use the 48 kHz base clock, regardless of the source time base.
    period = int(duration * 192000 * lanes * 2 / count)
    expected, _ = reference(samples, period, count, factor, mapping == 'fefe')
    wire = worker(tool, 'dts-uhd', source, options=(
        '--carrier-channels', str(lanes), '--bursts-per-au', str(count), '--delay-factor', str(factor),
        '--uhd-payload', mapping, '--chunk-frames', '257', *options))
    if wire != expected:
        raise AssertionError(f'{mapping} carrier differs at {lanes} lanes, {count} bursts, factor {factor}')
    return wire


def androidx_clocks(args, root):
    from dts_ace import N, androidx_units, read_androidx
    from dts_mp4_fixture import SYNC

    ts, dump = args.androidx_ts
    raw = root / 'androidx.dtsx'
    subprocess.run([args.ffmpeg, '-v', 'error', '-nostdin', '-f', 'mpegts', '-i', ts,
                    '-map', '0:0', '-c', 'copy', '-f', 'data', raw], check=True)
    data = read_androidx(raw)
    # The Media3 extractor dump supplies byte boundaries, Java hashes, sync flags and times.
    samples, offsets = androidx_units(data, dump)
    probe = json.loads(subprocess.check_output([
        args.ffprobe, '-v', 'error', '-f', 'mpegts', '-show_entries', 'packet=pts,size,data_hash:stream=time_base',
        '-show_data_hash', 'sha256', '-of', 'json', ts]))
    stream, = probe['streams']
    base, packets = Fraction(stream['time_base']), probe['packets']
    origin = packets[0]['pts']
    duration = Fraction(N, 48000)
    for i, (packet, sample) in enumerate(zip(packets, samples, strict=True)):
        packet['pts'] -= origin
        if (packet['pts'] * base != i * duration or int(packet['size']) != len(sample)
                or packet['data_hash'] != 'SHA256:' + sha256(sample).hexdigest()):
            raise AssertionError(f'AndroidX dump and MPEG-TS packet {i} differ')
    # FFprobe identifies the private PES stream as data. Use adjacent PTS
    # for measured intervals, and the nominal duration only for the last AU.
    for packet, following in zip(packets, packets[1:]):
        packet['duration'] = following['pts'] - packet['pts']
    packets[-1]['duration'] = duration / base

    # Start one byte late. After the second sync, mark the next burst invalid
    # and recover again at the third sync, past a long run of predictive AUs.
    _, middle, last = (i for i, au in enumerate(samples) if au.startswith(SYNC))
    dest = root / 'androidx-received.dtsx'
    totals = defaultdict(Counter)
    for lanes, count, factor, mapping in product((2, 8), (1, 2, 4, 8), (1, 2, 4, 8), ('raw', 'fefe')):
        wire = uhd_wire(args.tool, data, samples, duration, lanes, count, factor, mapping)
        _, rows = received_aus(args.tool, dest, wire, 192000, lanes, base, packets, mapping, count, factor)
        capture = bytearray(wire)
        capture[rows[middle + 1]['byte_offset'] + 4] |= 0x80
        report = subprocess.check_output([args.tool, 'unpack', 'dts-iv', '-', dest, '--resync'], input=capture[1:])
        if dest.read_bytes() != samples[middle] + data[offsets[last]:]:
            raise AssertionError('unexpected AndroidX AUs after reacquisition')
        dest.unlink()
        expected = []
        start = 1
        for segment, (first, stop) in enumerate(((middle, middle + 1), (last, len(samples)))):
            segment_frame = rows[first]['first_carrier_frame']
            for row in rows[first:stop]:
                expected.append(dict(row, au=len(expected), segment_index=segment,
                                     byte_offset=row['byte_offset'] - 1, discarded_bytes=row['byte_offset'] - start,
                                     first_carrier_frame=row['first_carrier_frame'] - segment_frame))
                start = row['byte_offset'] + row['carrier_frames'] * lanes * 2
        if list(map(json.loads, report.splitlines())) != expected:
            raise AssertionError('unexpected AndroidX recovery clock or discarded bytes')
        totals[mapping].update(cases=1, aus=len(rows), bursts=count * len(rows), carrier_bytes=len(wire),
                               coded_bytes=len(data), resynced_aus=len(expected))
    print(json.dumps(dict(androidx_ts=totals, first_pts=origin, time_base=str(base), sync=[0, middle, last]), indent=2))


def profile3_clocks(args, root, totals):
    from verify_dts_transport import mp4, packets, pcm_track, track

    # Two independently seekable fragments with whole prediction groups.
    for name, presentations, waves, repeats in (('presentations', 3, 2, 2), ('playback-aps', 2, 1, 1),
                                                ('point-activity', 1, 2, 2)):
        audio = track(root / f'{name}.dtsuhd', presentations=presentations, waveforms=waves,
                      repeat=repeats, clock=96000)
        source = mp4(pcm_track(), audio, fragmented=True, fragment_size=len(audio.samples) // 2)[0]
        path = root / f'{name}.mp4'
        path.write_bytes(source)
        base, records = packets(args.ffprobe, path)
        for (lanes, count, factor), mapping in product(((2, 4, 2), (8, 8, 4)), ('raw', 'fefe')):
            wire = uhd_wire(args.tool, source, audio.samples, base * records[0]['duration'], lanes, count, factor,
                            mapping, '--coded-stream', '1')
            size = check_received(args, root, wire, 192000, lanes, base, records, mapping, count, factor)
            totals[name].update(cases=1, aus=len(records), bursts=count * len(records), carrier_bytes=len(wire),
                                coded_bytes=size, resynced_aus=2 * len(records), timed_aus=2 * len(records))


def receiver_clocks(args, root):
    # FFprobe reads the MP4 clock. The multi-burst sender is a local
    # Python reference, independent of the C++ packetizer.
    from transport_uhd_receiver import reference
    from verify_dts_transport import LBR_CARRIERS, cases, exss_carrier, movie, mp4, packets, pcm_track

    pause = None
    if args.kodi_refs:
        sys.path.insert(0, str(Path(__file__).resolve().parent / 'dts_transport'))
        from mbcontrol_clock import build_pause, kodi_gaps
        pause = build_pause(argparse.Namespace(kodi=args.kodi_refs, cxx=args.cxx), root)
    totals = defaultdict(Counter)
    for name, track, clock, modes in cases(root):
        uhd = track.fourcc in (b'dtsx', b'dtsy')
        fragmented = name in ('ace', '192000-pbr', 'xll-switch', 'lbr-6144', 'lbr-6144-51')
        container = root / f'{name}.mp4'
        container.write_bytes((mp4 if uhd else movie)(pcm_track(), track, fragmented=fragmented, fragment_size=2)[0])
        base, records = packets(args.ffprobe, container)
        for lanes, count, delay in modes:
            for mapping in (('raw', 'fefe') if uhd else ('hd',)):
                if uhd:
                    period = int(base * records[0]['duration'] * clock * 4 * lanes * 2 / count)
                    wire, _ = reference(track.samples, period, count, delay, mapping == 'fefe')
                else:
                    if args.exss_ffmpeg:
                        wire = exss_carrier(args.exss_ffmpeg, container, clock, lanes)
                        totals[track.fourcc.decode() + '-hd'].update(ffmpeg_exss_bytes=len(wire))
                    else:
                        fmt = 'dts-hd' if lanes == 8 else 'dts-hd-2ch'
                        wire = worker(args.tool, fmt, b''.join(track.samples))
                    if name in LBR_CARRIERS and sha256(wire).hexdigest() != LBR_CARRIERS[name]:
                        raise AssertionError(f'{name}: carrier differs from the pinned FFmpeg proposal')
                size = check_received(args, root, wire, clock * 4, lanes, base, records, mapping, count, delay)
                totals[track.fourcc.decode() + '-' + mapping].update(
                    cases=1, aus=len(records), bursts=count * len(records), carrier_bytes=len(wire), coded_bytes=size,
                    resynced_aus=2 * len(records), timed_aus=2 * len(records))
                if pause:
                    gap, paired, report = kodi_gaps(pause, lanes, clock * 4, track.rate)
                    at = int(base * records[0]['duration'] * clock * 4 * lanes * 2)
                    for train, key in ((gap, 'declared'), (paired, 'paired_declared')):
                        if not train:
                            continue
                        capture = wire[:at] + train + wire[at:]
                        check_received(args, root, capture, clock * 4, lanes, base, records, mapping, count,
                                       delay, len(train) // (lanes * 2), report[key])
                        totals['kodi-' + key].update(cases=1, aus=len(records), pause_bytes=len(train))
    profile3_clocks(args, root, totals)
    print(json.dumps(totals, indent=2))


def dtshd_corpus(args, ff, root):
    from dts_corpus import unpack
    from verify_dts_transport import kodi_reference, receive

    paths = sorted(args.dtshd_corpus.glob('*.dtshd'))
    if len(paths) != 19:
        raise ValueError(f'expected 19 dcadec samples, found {len(paths)}')
    kodi = kodi_reference(args.kodi_refs, root, args.cxx) if args.kodi_refs else None
    totals = defaultdict(Counter)
    for path in paths:
        title = unpack(path)
        base, packets, directory = dtshd_packets(args.tool, args.ffprobe, path, title)
        totals['ffprobe'].update(files=1, aus=title.units, bytes=len(title.stream))
        core = title.stream.startswith(bytes.fromhex('7ffe8001'))
        hd = title.profile in ('hd_ma', 'hd_hra')
        modes = ['dts-compatible'] if core else []
        modes += ['dts-hd', 'dts-hd-2ch'] if hd else ['dts']
        for fmt in modes:
            # All 19 files use a 48 kHz base clock, including 96/192 kHz programmes.
            type_iv = fmt.startswith('dts-hd')
            lanes = 8 if fmt == 'dts-hd' else 2
            rate = 192000 if type_iv else 48000
            frames = rate * title.block // title.rate
            period = frames * lanes // 2  # IEC 60958 frames, two 16-bit words each.
            stats = totals[fmt if core else fmt + '-standalone']
            target = root / f'{path.stem}.{fmt}.iec'
            cmd = [args.tool, 'pack', fmt, path, target, '--chunk-frames', '257']
            options = []
            if fmt == 'dts-compatible':
                cmd += ['--presentation', '0']
                options = ['-bsf:a', 'dca_core']
            if type_iv:
                # 8-byte preamble and 12-byte wrapper, aligned to 16 bytes
                # with at least 8 bytes of stuffing before the next preamble.
                large = next((au for au in directory if au['bytes'] > period * 4 - 36), None)
                if large:
                    result = subprocess.run(cmd, capture_output=True, text=True)
                    at = large['offset'] + large['bytes'] - large['exss_bytes']
                    if (result.returncode != 1 or target.exists() or result.stderr.strip() !=
                            f'byte {at}: DTS-HD access unit exceeds burst capacity'):
                        raise AssertionError(f'{path}: unexpected capacity rejection at {at}: {result.stderr}')
                    stats.update(rejected=1)
                    continue
                options = ['-dtshd_rate', str(rate * lanes // 2)]
            info = json.loads(subprocess.check_output(cmd))
            wire = target.read_bytes()
            expected = dict(format=fmt if type_iv else 'dts', access_units=title.units, bursts=title.units,
                            carrier_rate_hz=rate, carrier_channels=lanes, carrier_frames=frames * title.units,
                            bytes=period * 4 * title.units)
            if fmt == 'dts-compatible':
                expected['core_presentation'] = 0
            if any(info[k] != v for k, v in expected.items()) or len(wire) != expected['bytes']:
                raise AssertionError(f'{path} {fmt}: unexpected carrier clock {info}')
            stats.update(files=1, aus=title.units, bytes=len(wire))
            if type_iv:
                if b''.join(receive(wire, rate, lanes, 1, 0, base, packets)) != title.stream:
                    raise AssertionError(f'{path}: Type IV payload differs from STRMDATA')
                if kodi and period * 4 <= 61440:
                    command = [kodi, str(period), *(p['size'] for p in packets)]
                    if subprocess.check_output(command, input=title.stream) != wire:
                        raise AssertionError(f'{path} {fmt}: Kodi carrier differs')
                    stats.update(kodi_bytes=len(wire))
            if core or args.exss_ffmpeg:
                muxer = ff if core else [args.exss_ffmpeg, *ff[1:]]
                if not core:
                    options += ['-dtshd_strict', '1']
                reference = subprocess.check_output([*muxer, '-f', 'dtshd', '-i', path, '-map', '0:a:0',
                                                     '-c:a', 'copy', *options, '-f', 'spdif', 'pipe:1'])
                exact(f'{path.name} {fmt}', wire, reference, expected['bytes'])
                stats['ffmpeg_bytes' if core else 'ffmpeg_exss_bytes'] += len(wire)
                if type_iv:
                    stats['received_bytes'] += check_received(args, root, reference, rate, lanes, base, packets)
                    stats['resynced_aus'] += 2 * len(packets)
                    stats['timed_aus'] += 2 * len(packets)
    print(json.dumps(totals, indent=2))


def mat_tails(tool, ff):
    def check(label, encoded, periods, rate, tail):
        ticks = AU_FRAMES[rate]
        units = access_units(encoded)
        times = [int.from_bytes(unit[2:4], 'big') for unit in units]
        if len(units) != 24 * periods + 1 or any((b - a) % 65536 != ticks for a, b in zip(times, times[1:])):
            raise AssertionError(f'{label} unexpected TrueHD input clock')
        source = b''.join(units[:24 * (periods - 1) + tail])
        wire = worker(tool, 'truehd', source, options=('--chunk-frames', '257'))
        # FFmpeg only emits a pending period on further input. Give it the
        # first AU of the next period at its original FIFO timestamp. Nothing
        # from this extra AU belongs to the periods compared here.
        reference = remux(ff, source + units[-1], 'truehd', 'spdif')
        exact(f'{label} tail {tail}/24', wire, reference, periods * 61440)
        receive_periods(tool, 'truehd', reference, source, rate, [24] * (periods - 1) + [tail])
        stamped = worker(tool, 'truehd', SMPTE_TIMESTAMP + source)
        exact(f'{label} SMPTE', stamped, reference, periods * 61440)
        if rate % 48000 == 0:
            for phase in range(0, 40, 8):
                paired = worker(tool, 'truehd', interleave_ac3(source, phase), options=('--chunk-frames', '257'))
                exact(f'{label} AC-3 phase {phase}', paired, reference, periods * 61440)

    # Cross a full 16-bit clock cycle before the final period. An odd period
    # count places the extra AU between FFmpeg's 16-AU major syncs.
    for rate, channels, tail in ((44100, 2, 1), (48000, 6, 12), (88200, 6, 13),
                                 (96000, 2, 23), (176400, 2, 24), (192000, 6, 1)):
        ticks = AU_FRAMES[rate]
        periods = (65536 // (ticks * 24) + 2) | 1
        audio = encode(ff, 'truehd', rate, channels, (24 * periods + 1) * ticks)
        check(f'TrueHD {rate} Hz {channels} ch', audio, periods, rate, tail)
    check('TrueHD 4 substreams with OAMD', stream((24 * 210 + 1) * 40), 210, 48000, 13)
    # Place the pause between the two halves of one FBA unit.
    units = mat_crossings()
    raw = b''.join(units[:-1])
    wire = worker(tool, 'truehd', interleave_ac3(raw, 24), options=('--chunk-frames', '257'))
    reference = remux(ff, b''.join(units), 'truehd', 'spdif')
    exact('TrueHD divider and period crossings', wire, reference, 3 * 61440)
    receive_periods(tool, 'truehd', reference, raw, 48000, (23, 25, 24))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--dtshd-corpus', type=Path, help='optional directory of 19 wrapped dcadec samples')
    parser.add_argument('--ffprobe', default='ffprobe', help='read packet clocks and hashes from DTS-HD, MP4 or TS')
    parser.add_argument('--androidx-ts', nargs=2, type=Path, metavar=('TS', 'DUMP'),
                        help='AndroidX sample_dts_uhd.ts and Media3 sample_dts_uhd.ts.0.dump')
    parser.add_argument('--receiver-clocks', action='store_true', help='verify Type IV reception against MP4 clocks')
    parser.add_argument('--kodi-refs', type=Path, help='directory of five pinned Kodi 21.3 source files')
    parser.add_argument('--cxx', default='c++', help='C++20 compiler for the optional Kodi adapter')
    parser.add_argument('--exss-ffmpeg', type=Path, help='FFmpeg proposal 24424 for standalone XLL and LBR')
    args = parser.parse_args()
    if args.kodi_refs and not (args.dtshd_corpus or args.receiver_clocks):
        parser.error('--kodi-refs requires --dtshd-corpus or --receiver-clocks')
    if args.exss_ffmpeg and not (args.dtshd_corpus or args.receiver_clocks):
        parser.error('--exss-ffmpeg requires --dtshd-corpus or --receiver-clocks')
    args.tool = args.tool.resolve()
    ffmpeg = [args.ffmpeg, '-nostdin', '-v', 'error', '-xerror']
    print(subprocess.check_output([args.ffmpeg, '-version'], text=True).splitlines()[0])
    if args.dtshd_corpus or args.receiver_clocks or args.androidx_ts:
        print(subprocess.check_output([args.ffprobe, '-version'], text=True).splitlines()[0])
    if args.exss_ffmpeg:
        print(subprocess.check_output([args.exss_ffmpeg, '-version'], text=True).splitlines()[0])
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([args.fixture.resolve(), tmp], check=True)
        round_trips(args.tool, ffmpeg, Path(tmp))
        variable_type_iv(args.tool, ffmpeg, Path(tmp))
        mat_tails(args.tool, ffmpeg)
        if args.receiver_clocks:
            receiver_clocks(args, Path(tmp))
        if args.androidx_ts:
            androidx_clocks(args, Path(tmp))
        if args.dtshd_corpus:
            dtshd_corpus(args, ffmpeg, Path(tmp))
