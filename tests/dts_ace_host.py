# SPDX-License-Identifier: Apache-2.0
"""Check C, C++ and Python hosts against known AU boundaries, coded PCM and binaural ranges."""
import argparse
from contextlib import nullcontext
from dataclasses import replace
from itertools import accumulate
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from unittest.mock import patch

import dts_ace as ace

TOOLS = Path(__file__).resolve().parents[1] / 'tools'
sys.path.insert(0, str(TOOLS))
from dts_ace_order import AceRangeReader, movie_report, render_segments  # noqa: E402


ENVELOPE = dict(refinement='per-bin-tail', partition='centered', masking='envelope')


def check(host, tool, units, channels, rate=48000, prediction='uniform11', *, plain=None, split=False,
          static_ld=False, gain=False, rem=False, envelope=False, source_roles=None, coded_pcm=None):
    stream = b''.join(units)
    if coded_pcm is None:
        info, coded_pcm = ace.decode(tool, stream if plain is None else b''.join(plain), prediction=prediction,
                                     **(ENVELOPE if envelope else {}))
        if info['channels'] != channels or info['sample_rate'] != rate:
            raise AssertionError(info)
    if len(coded_pcm) != channels * ace.N * len(units):
        raise AssertionError('reference PCM length differs from the encoded timeline')
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / 'mix.dtsx'
        reference = Path(tmp) / 'reference.pcm'
        source.write_bytes(stream)
        reference.write_bytes(coded_pcm.tobytes())  # Native floats, interleaved in coded order.
        flags = ['--static-ld'] if static_ld else ['--split-pair'] if split else []
        if gain:
            flags.append('--object-gain')
        if rem:
            flags.append('--rem')
        if envelope:
            flags.append('--envelope-v1')
        if source_roles is not None:
            order = Path(tmp) / 'order.u32'
            order.write_bytes(struct.pack(f'={channels}I', *(0xffffffff if r is None else r for r in source_roles)))
            flags.extend(['--source-roles', order])
        subprocess.run([host, source, reference, str(channels), str(rate), prediction, *flags,
                        *(str(len(unit)) for unit in units)], check=True)
    return coded_pcm


def check_regrouping(host, tool, library):
    # Reference each set in isolation, including its final LFE and overlap.
    independent = ace.regrouped(2, sync=True)
    stereo = ace.decode(tool, b''.join(independent[:2]))[1]
    split = ace.decode(tool, b''.join(independent[2:4]))[1]
    pcm = stereo + split + stereo
    # The C host retains the first frame with the new grouping past reset
    # and checks both the queued output and the byte-stream snapshot.
    roles = (3, 2, 4, 5, 0, 1)
    units = ace.regrouped(2)
    check(host, tool, units, 6, source_roles=roles, coded_pcm=pcm)
    if library and library.can_decode_dts_native_ace_partial_order():
        check_source_order(library, units, pcm, (None, 2, 4, None, None, None), roles, (2, 0, 1, 4, 5, 3))


def check_replacement_layouts(library, tool):
    # Four complete sets in ID order 1,0,1,0. A single LFE and a single
    # centre have equal channel counts but incompatible synthesis states.
    stereo = tuple(ace.frame(ace.spectral(True, pred), True, sync=not pred, set_code='10')
                   for pred in (False, True))
    low = ace.lfe_only()[:2]
    units = stereo + low + (ace.frame(ace.spectral(False, False), False, set_code='10'),
                            ace.frame(ace.spectral(True, False), True))
    offsets = list(accumulate(map(len, units), initial=0))
    # A flat PCM file cannot describe a change in channel count.
    ace.decode(tool, b''.join(units), reject=True)
    bass = ace.decode(tool, b''.join(low))[1]
    pair = ace.expected(True, 2)
    expected = [((0, 1), [p[:ace.N] for p in pair]), ((0, 1), [p[ace.N:] for p in pair]),
                ((3,), [bass[:ace.N]]), ((3,), [bass[ace.N:]]),
                ((2,), ace.expected(False, 1)), ((0, 1), ace.expected(True, 1))]

    def verify(reader, start, chunks):
        index = start
        for frame in reader.decode(chunks):
            with frame:
                info, meta, scene = frame.info(), frame.ace_info(), frame.copy()
                roles, planes = expected[index]
                if ((info.start_sample, info.source_byte_offset) != (index * ace.N, offsets[index])
                        or meta.binding != 'unique' or meta.coded_roles != roles
                        or tuple(s.role for s in scene.elements[0].speakers) != roles
                        or len(scene.planes) != len(planes)):
                    raise AssertionError((index, info, meta))
                for ch, reference in enumerate(planes):
                    ace.compare(scene.planes[ch], reference, ch)
                index += 1
        if index != len(units):
            raise AssertionError(f'last delivered frame {index - 1}')

    with library.dts_reader(presentation='native_ace_v1') as reader:
        verify(reader, 0, units)
        for start in (1, 2, 3, 4):
            reader.reset(start_sample=start * ace.N, source_byte_offset=offsets[start])
            for unit in units[:start]:
                reader.preroll(unit)
            # Clone with one AU waiting for output and five bytes of its
            # successor in the framer. Resume with different chunk sizes.
            prefix = units[start] + units[start + 1][:5]
            if reader.push(prefix) != (len(prefix), None):
                raise AssertionError('incomplete successor completed the pending ACE frame')
            rest = units[start + 1][5:] + b''.join(units[start + 2:])
            with reader.clone(reader.epoch + 1) as copy:
                verify(copy, start, [rest])
            verify(reader, start, (rest[i:i + 7] for i in range(0, len(rest), 7)))

    # Neither the old stereo assignment nor the following centre can
    # label the two pairs in the intervening full mix. Inspect the frames
    # after drain to catch stale channel bindings on either side.
    with library.dts_reader(presentation='native_ace_v1', input_mode='access_unit') as reader:
        old, mixed, last = reader.decode([stereo[0], ace.surround(2, False), units[4]])
    with old, mixed, last:
        scene = mixed.copy()
        if (old.ace_info().coded_roles != (0, 1) or last.ace_info().coded_roles != (2,)
                or mixed.ace_info().coded_roles != (3, 2, None, None, None, None)
                or mixed.info().scene_bound or scene.elements):
            raise AssertionError('ACE role binding crossed a layout change')
        signals = [*ace.expected(False, 1), *ace.expected(True, 1), *ace.expected(True, 1, 1)]
        for ch, signal in enumerate(signals, 1):
            ace.compare(scene.planes[ch], signal, ch)


def check_segment_ranges(library, source, report, rendered, *, last_entry, checkpoints=3):
    """Start with the tail, then seek both ways across every cut, including one-AU sets."""
    frames, parts = report['frames'], report['segments']
    cuts = [(frames - 137, 137)] * 2
    cuts += [(parts[1]['start_sample'] - 13, frames - parts[1]['start_sample'] + 13),
             (0, 17), (ace.N - 79, ace.N + 90)]
    cuts += [(part['start_sample'] - 1, 2) for part in reversed(parts[1:])]
    cuts += [(3 * ace.N + 17, 99), (frames - 1, 1), cuts[2]]

    def compare(layout, blocks, budget, first_byte):
        delay = blocks[0].delay_samples
        reference = [b''.join(p.tobytes() for p in planes) for planes in zip(*(b.planes for b in blocks))]
        with source.open('rb') as raw, AceRangeReader(library, layout, raw, report, max_checkpoints=budget) as access:
            read = raw.read
            offsets, costs = [], []

            def short_read(count):
                offsets.append(raw.tell())
                return read(min(37, count))

            with patch.object(raw, 'read', short_read):
                for start, count in cuts:
                    before = len(offsets)
                    cursor = start
                    for block in access.read(start, count):
                        if (block.start_sample != cursor or block.delay_samples or len(block.planes) != len(reference)
                                or block.valid() != block.planes):
                            raise AssertionError((layout, cursor, block.start_sample))
                        for c, plane in enumerate(block.planes):
                            a = 4 * (cursor + delay)
                            if plane.tobytes() != reference[c][a:a + 4 * block.sample_count]:
                                raise AssertionError((layout, start, count, cursor, c))
                        cursor += block.sample_count
                    if cursor != start + count:
                        raise AssertionError((start, count, cursor))
                    costs.append(len(offsets) - before)
                if offsets[0] != first_byte or (budget and costs[1] >= costs[0]):
                    raise AssertionError((layout, budget, first_byte, offsets[0], costs))
            for start, count in ((-1, 1), (0, 0), (frames - 1, 2)):
                try:
                    list(access.read(start, count))
                except ValueError:
                    continue
                raise AssertionError((start, count))

    def entry_byte(index):
        part = parts[index]
        return part['source_ranges'][0][0] if 'source_ranges' in part else part['source_byte_offset']

    for budget in (0, checkpoints):
        compare('5.1.4', rendered, budget, entry_byte(last_entry))
    if library.can_clone('scene_binaural'):
        with source.open('rb') as raw, library.renderer('binaural', sample_rate=48000) as output:
            ears = list(render_segments(library, output, raw, report))
            ears.append(output.drain())
        compare('binaural', ears, 4, entry_byte(0))


def check_calibrated_tracks(library, tool, folder, sets, beds, orders, rendered):
    """Clock, boundaries and physical source locations are independent of track interleaving."""
    from cli_tests import ebml, matroska_tracks, mkv_audio
    from dts_ace_mp4 import track
    from dts_mp4_fixture import mp4, pcm_track
    from verify_audio_tests import write_pcm_wave, write_wave

    source = folder / 'interleaved.bin'
    reference = folder / 'reference.wav'
    units = tuple(unit for group in sets for unit in group)
    anchors = [[v for bed in beds for v in bed[role]] for role in (0, 2, 11, 16)]
    write_wave(reference, 48000, anchors, extensible=True, mask=0xc005)
    args = [sys.executable, '-B', TOOLS / 'dts_ace_order.py', tool, source, reference, '--atol', '1e-6',
            '--per-streamset', '--coded-stream', '1', '--timeline', 'coded']

    def validate(data, offsets=None):
        source.write_bytes(data)
        report = json.loads(subprocess.check_output(args))
        if (report['frames'] != len(units) * ace.N or report['coded_stream'] != 1 or report['timeline'] != 'coded'
                or [tuple(p['ace_source_roles']) for p in report['segments']] != orders):
            raise AssertionError(report)
        expected = []
        for group, part in zip(sets, report['segments']):
            ranges = part['source_ranges']
            if b''.join(data[start:start + n] for start, n in ranges) != b''.join(group):
                raise AssertionError(ranges)
            expected.extend(start for start, n in ranges)
        if offsets and expected != offsets:
            raise AssertionError((expected, offsets))
        with source.open('rb') as raw, library.renderer('5.1.4', sample_rate=48000) as output:
            if list(render_segments(library, output, raw, report)) != rendered:
                raise AssertionError('container playback differs from the calibrated elementary stream')
        check_segment_ranges(library, source, report, rendered, last_entry=len(sets) - 1, checkpoints=len(units))
        return report

    edited = folder / 'edited.wav'
    movie_args = [*args[:5], edited, '--per-streamset', '--coded-stream', '1', '--timeline', 'movie',
                  '--atol', '1e-6', '--reference-order', 'FL,FC,TFR,TBL']

    def check_movie(coded, intervals, *, ears=False):
        # Each interval is a half-open coded slice. None marks an empty edit.
        def splice(plane, gap):
            return [x for start, end in intervals for x in (gap * end if start is None else plane[start:end])]

        expected = [splice(plane, [0.]) for plane in anchors]
        # The first reference in movie order is often the last stream set
        # in coding order. Seek the 24-bit WAVE payload in both directions.
        write_pcm_wave(edited, 48000, [[round(x * 2**23) for x in p] for p in expected], 24)
        direct = json.loads(subprocess.check_output(movie_args))
        reused = movie_report(tool, source, coded)
        if (direct['movie_cuts'] != reused['movie_cuts'] or direct['coded_frames'] != len(units) * ace.N
                or [tuple(p['ace_source_roles']) for p in direct['segments']] != orders):
            raise AssertionError((direct, reused))

        def compare(layout, blocks, report):
            size = len(expected[0])
            delay = blocks[0].delay_samples
            planes = [splice([x for p in channel for x in p][delay:], [0.])
                      for channel in zip(*(block.planes for block in blocks))]
            with source.open('rb') as raw, AceRangeReader(library, layout, raw, report, max_checkpoints=8) as access:
                if access.frames != size:
                    raise AssertionError((size, access.frames))
                for start, count in ((size - 91, 91), (0, size), (95, size - 125), (size - 1, 1), (0, 1)):
                    cursor = start
                    for block in access.read(start, count):
                        if block.start_sample != cursor or block.delay_samples or len(block.planes) != len(planes):
                            raise AssertionError((layout, cursor, block.start_sample))
                        for ch, plane in enumerate(block.planes):
                            if list(plane) != planes[ch][cursor:cursor + block.sample_count]:
                                raise AssertionError((layout, cursor, ch))
                        cursor += block.sample_count
                    if cursor != start + count:
                        raise AssertionError((layout, start, count, cursor))

        compare('5.1.4', rendered, direct)
        if ears and library.can_clone('scene_binaural'):
            with source.open('rb') as raw, library.renderer('binaural', sample_rate=48000) as output:
                binaural = list(render_segments(library, output, raw, coded))
                binaural.append(output.drain())
            compare('binaural', binaural, reused)
        return expected

    def reject(data, *options):
        source.write_bytes(data)
        result = subprocess.run([*args, *options], capture_output=True)
        if result.returncode != 2 or result.stdout:
            raise AssertionError(result)

    other = replace(pcm_track(), samples=pcm_track().samples * 4)
    mix = replace(track(units, 0x0180a03f, clock=96000),
                  edits=((-1, 9), (11845, 2269), (7521, 569), (11845, 2269), (-1, 5)))
    for fragmented in (False, True):
        movie, locations = mp4(other, mix, movie_clock=48000, co64=True, fragmented=fragmented, fragment_size=2)
        coded = validate(movie, locations[1])
        if not fragmented:
            ordinary = coded
        slices = ((None, 9), (5923, 8192), (3761, 4330), (5923, 8192), (None, 5))
        expected = check_movie(coded, slices, ears=fragmented)
    # Check both occurrences of repeated media and the silent interval.
    for index in (-6, 4):
        expected[0][index] += .25
        write_wave(edited, 48000, expected)
        result = subprocess.run(movie_args, capture_output=True)
        if result.returncode != 1 or json.loads(result.stdout)['status'] != 'unmatched':
            raise AssertionError(result)
        expected[0][index] -= .25
    struct.pack_into('>Q', movie, movie.rindex(b'tfdt') + 8, 6 * mix.ticks + 1)
    reject(movie)

    # A wholly omitted set can still contribute filter history. Require
    # its own evidence even when both neighbours share a stream-set ID.
    hidden = replace(mix, edits=((12288, 2048), (0, 1600)))
    source.write_bytes(mp4(other, hidden, movie_clock=48000)[0])
    write_wave(edited, 48000, [p[6144:] + p[:1600] for p in anchors])
    if subprocess.run(movie_args, capture_output=True).returncode != 2:
        raise AssertionError('hidden set accepted without evidence')
    middle = folder / 'middle.wav'
    write_wave(middle, 48000, [p[4160:4672] for p in anchors], extensible=True, mask=0xc005)
    supplied = [*movie_args, '--coded-reference-window', '4160', 'mask', middle]
    mapped = json.loads(subprocess.check_output(supplied))
    if [tuple(p['ace_source_roles']) for p in mapped['segments']] != orders:
        raise AssertionError(mapped)
    # A trailing moov can change its edits without moving the coded media.
    # The same bytes in fragments have a different physical range map.
    reused = movie_report(tool, source, ordinary)
    if reused['movie_cuts'] != mapped['movie_cuts'] or reused['frames'] != 3648:
        raise AssertionError(reused)
    try:
        movie_report(tool, source, coded)
    except ValueError:
        pass
    else:
        raise AssertionError('accepted a range map for a different interleaving')

    # AU 0, AU 2 and AU 5 cross Blocks. The last Block starts with
    # the continuation of AU 5. Its timestamp points to AU 6.
    pcm = mkv_audio(b'A_PCM/INT/LIT', channels=2)
    dts = mkv_audio(b'A_DTS', codec_delay_ns=125000, channels=10)
    tail = units[5][3:] + units[6] + units[7]
    split = len(tail) // 2
    blocks = [(2, 0, units[0][:7], None),
              (2, 21, (units[0][7:], units[1], units[2][:13]), 0, 'xiph', 43),
              (1, 21, b''.join(units[:2]), None),
              (2, 64, (units[2][13:], units[3], units[4], units[5][:3]), 0, 'ebml', 64),
              (2, 128, (tail[:split], tail[split:]), 3_000_000, 'fixed', 43)]
    coded = validate(matroska_tracks([pcm, dts], blocks))
    check_movie(coded, ((6, 8048),))
    # Negative head padding overlaps CodecDelay. Both signs can trim
    # across lace boundaries and a split AU only counts in its first Block.
    cropped = [(2, 0, units[0][:7], -250000),
               (2, 21, blocks[1][2], 30000000, 'xiph', 43),
               blocks[2], (2, 64, blocks[3][2], -22000000, 'ebml', 64), blocks[4]]
    source.write_bytes(matroska_tracks([pcm, dts], cropped))
    check_movie(json.loads(subprocess.check_output(args)), ((12, 1632), (4128, 8048)))
    for invalid in ([(2, 0, units[0][:4], 0), (2, 21, units[0][4:7], 1), *blocks[1:]],
                    [(2, 0, units[0][:7], -22000000), *blocks[1:]]):
        reject(matroska_tracks([pcm, dts], invalid), '--timeline', 'movie')
    # A whole-AU overlap or hole is far outside one timestamp tick.
    for changed in (107, 149):
        shifted = [*blocks[:-1], (2, changed, *blocks[-1][2:])]
        reject(matroska_tracks([pcm, dts], shifted))
    reject(matroska_tracks([pcm, mkv_audio(b'A_DTS', rate=44100, channels=10)], blocks))

    # A stripped header is physically stored once. Every restored lace
    # references it, including the first sync after a set replacement.
    prefix = units[0][:4]
    compression = ebml('4254', bytes([3])) + ebml('4255', prefix)
    header = dts + ebml('6d80', ebml('6240', ebml('5034', compression)))
    stripped = [a[4:] + b for a, b in zip(units[::2], units[1::2])]
    validate(matroska_tracks([pcm, header], [(2, 0, stripped, 0, 'ebml', 171)]))

    # A raw decoder cannot distinguish this TBL/TBR vs FL/FR prefix.
    # The selected udts resolves it. Gain code 56 belongs to FL/FR only.
    unit, planes, _ = list(ace.ambiguous_layouts())[1]
    source.write_bytes(mp4(other, track((unit,), 6), fragmented=True)[0])
    write_wave(reference, 48000, [planes[1]], extensible=True, mask=1)
    report = json.loads(subprocess.check_output(args))
    part, = report['segments']
    if part['ace_source_roles'] != [1, 0]:
        raise AssertionError(part)
    with source.open('rb') as raw, AceRangeReader(library, '2.0', raw, report) as reader:
        block, = reader.read(13, ace.N - 13)
        for role, plane in enumerate(block.planes):
            ace.compare(plane, [x * 26029 / 32768 for x in planes[1 - role][13:]], role)

    # At 44.1 kHz two AUs span 46.44 ms. Block timestamps follow
    # absolute sample positions, independent of the intervening cuts.
    rate = 44100
    codes = ('0', '10', '0', '10')
    units = tuple(ace.frame(ace.spectral(True, pred, i), True, rate=rate, sync=not pred, set_code=code)
                  for i, code in enumerate(codes) for pred in (False, True))
    planes = [[x for i in range(4) for x in ace.expected(True, 2, i)[c]] for c in range(2)]
    write_wave(reference, rate, planes[:1], extensible=True, mask=1)
    blocks = [(2, round(k * ace.N * 1000 / rate), unit, None) for k, unit in enumerate(units)]
    movie, _ = mp4(other, track(units, 6, clock=2 * rate, profile=3, rate=rate), fragmented=True, fragment_size=2)
    mkv = matroska_tracks([pcm, mkv_audio(b'A_DTS', rate=rate, channels=2)], blocks)
    for carrier in (movie, mkv):
        source.write_bytes(carrier)
        report = json.loads(subprocess.check_output(args))
        with source.open('rb') as raw, AceRangeReader(library, '2.0', raw, report) as reader:
            for start, count in ((6077, 2115), (77, 7097), (0, 1)):
                audio = list(reader.read(start, count))
                for c, plane in enumerate(planes):
                    ace.compare([x for b in audio for x in b.planes[c]], plane[start:start + count], c)
    reject(matroska_tracks([pcm, mkv_audio(b'A_DTS', rate=rate, channels=6)], blocks), '--ace-channel-mask', '6')

    # A 5 ms delay and a 5 ms tail crop each round from 220.5 to 221.
    delayed = mkv_audio(b'A_DTS', rate=rate, channels=2, codec_delay_ns=5000000)
    source.write_bytes(matroska_tracks([pcm, delayed], [*blocks[:-1], (2, blocks[-1][1], units[-1], 5000000)]))
    report = movie_report(tool, source, json.loads(subprocess.check_output(args)))
    with source.open('rb') as raw, AceRangeReader(library, '2.0', raw, report) as reader:
        audio = list(reader.read(0, reader.frames))
        for c, plane in enumerate(planes):
            ace.compare([x for b in audio for x in b.planes[c]], plane[221:-221], c)

    # A 1 Hz movie clock puts the audio beyond the 32-bit sample range.
    # Seek across the gap without reading the track or expanding the silence.
    late = replace(track(units, 6, profile=3, rate=rate), edits=((-1, 100000), (0, 1)))
    source.write_bytes(mp4(other, late, movie_clock=1)[0])
    origin = 100000 * rate
    report = json.loads(subprocess.check_output([*args, '--timeline', 'movie', '--reference-start', str(origin)]))
    with source.open('rb') as raw, AceRangeReader(library, '2.0', raw, report) as reader:
        with patch.object(raw, 'read', side_effect=AssertionError('media read during empty edit')):
            gap, = reader.read(origin - 33, 33)
            if gap.start_sample != origin - 33 or gap.sample_count != 33 or any(map(any, gap.planes)):
                raise AssertionError(gap)
        audio = list(reader.read(origin - 7, 7 + len(planes[0])))
        for c, plane in enumerate(planes):
            ace.compare([x for b in audio for x in b.planes[c]], [0.] * 7 + plane, c)


def check_streamset_calibration(library, tool):
    """Keep two same-ID sync AUs together. A returning ID can use a fresh pair order."""
    from verify_audio_tests import write_wave

    groups = ace.regrouped(4, sync=True)
    final = tuple(ace.surround(2, predicted, set_code='1' * 32) for predicted in (False, True))
    sets = [groups[:2] * 2, groups[2:4], groups[4:], final]
    orders = [(3, 2, 16, 17, 10, 11, 4, 5, 0, 1), (3, 17, 2, 16, 4, 5, 10, 11, 0, 1),
              (3, 2, 0, 1, 4, 5, 16, 17, 10, 11), (3, 2, 4, 5, 0, 1)]
    # Coded full-band planes calculated from the pulses in each segment.
    def paired(count):
        return [*ace.expected(False, 2, repeat=count),
                *(ch for p in range(4) for ch in ace.expected(True, 2, p, repeat=count))]

    split = [p[2 * ace.N:4 * ace.N] for p in ace.regrouped_reference(4)]
    full = paired(1)
    signals = [paired(2), split, full, full[:5]]
    beds = [dict(zip(order[1:], planes)) for order, planes in zip(orders, signals)]
    encoded = [b''.join(units) for units in sets]
    script = TOOLS / 'dts_ace_order.py'
    output = library.renderer('5.1.4', sample_rate=48000) if library.capabilities()['scene_render'] else nullcontext()
    with tempfile.TemporaryDirectory() as tmp, output as renderer:
        source, front, high = (Path(tmp) / name for name in ('mix.dtsx', 'front.wav', 'high.wav'))
        stream = b''.join(encoded)
        source.write_bytes(stream)
        # Front-left spans all three boundaries. The remaining anchors end
        # exactly where the height speakers disappear.
        write_wave(front, 48000, [[x for bed in beds for x in bed[0]]], extensible=True, mask=1)
        write_wave(high, 48000, [[x for bed in beds[:3] for x in bed[r]] for r in (2, 11, 16)])
        command = [sys.executable, '-B', script, tool, source, front, '--atol', '1e-6', '--per-streamset']
        report = json.loads(subprocess.check_output([*command, '--reference-window', '0', 'FC,TFR,TBL', high]))
        if report['status'] != 'verified' or report['frames'] != 10 * ace.N or len(report['segments']) != 4:
            raise AssertionError(report)
        if renderer:
            with source.open('rb') as raw:
                rendered = list(render_segments(library, renderer, raw, report))
            if len(rendered) != 10:
                raise AssertionError('missing rendered ACE blocks')
            check_segment_ranges(library, source, report, rendered, last_entry=3)
            if library.can_decode_dts_native_ace_channel_mask():
                check_calibrated_tracks(library, tool, Path(tmp), sets[:3], beds[:3], orders[:3], rendered[:8])
            # The front reference alone leaves several distinct pair orders.
            partial = subprocess.run(command, capture_output=True)
            if partial.returncode != 1:
                raise AssertionError(partial)
            unresolved = json.loads(partial.stdout)
            if unresolved['status'] != 'ambiguous':
                raise AssertionError(unresolved)
            with source.open('rb') as raw:
                try:
                    AceRangeReader(library, '5.1.4', raw, unresolved)
                except ValueError:
                    pass
                else:
                    raise AssertionError('anonymous ACE pairs accepted for range rendering')
        sample = offset = 0
        ids = [0, 1, 0, 65576]
        for i, part in enumerate(report['segments']):
            if ((part['streamset_id'], part['source_byte_offset'], part['source_bytes'], part['start_sample'],
                 part['frames'], tuple(part['ace_source_roles'])) !=
                    (ids[i], offset, len(encoded[i]), sample, len(sets[i]) * ace.N, orders[i])):
                raise AssertionError(part)
            # Compare low-pass history and the last lookahead block against
            # a separate coded-order decode. All other planes use the IMDCT.
            bass = ace.decode(tool, encoded[i])[1][::len(orders[i])]
            beds[i][3] = bass
            begin, size = part['source_byte_offset'], part['source_bytes']
            data = stream[begin:begin + size]
            with library.dts_reader(presentation='native_ace_v1', ace_source_order=part['ace_source_roles'],
                                    start_sample=part['start_sample'], source_byte_offset=begin) as reader:
                for au, frame in enumerate(reader.decode(data[j:j + 17] for j in range(0, len(data), 17))):
                    with frame:
                        info, scene = frame.info(), frame.copy()
                        if (info.start_sample, info.source_byte_offset, info.sample_count) != (sample, offset, ace.N):
                            raise AssertionError(info)
                        roles = [s.role for s in scene.elements[0].speakers]
                        if set(roles) != set(orders[i]) or len(scene.planes) != len(orders[i]):
                            raise AssertionError(roles)
                        for role, plane in zip(roles, scene.planes):
                            ace.compare(plane, beds[i][role][au * ace.N:(au + 1) * ace.N], role)
                        if renderer:
                            block = rendered[sample // ace.N]
                            if block.start_sample != sample or len(block.planes) != 10:
                                raise AssertionError('rendered timeline lost a segment boundary')
                            for speaker, plane in zip(renderer.speakers, block.planes):
                                role = speaker.role
                                if role in roles:
                                    if plane != scene.planes[roles.index(role)]:
                                        raise AssertionError((i, au, role))
                                elif any(plane):
                                    raise AssertionError('previous height samples leaked across the new mask')
                        sample += ace.N
                        offset += len(sets[i][au])
        if sample != report['frames'] or offset != source.stat().st_size:
            raise AssertionError('segmented playback lost the final AU')


def check_calibrated_profiles(library, tool):
    """A second stream set distinguishes predictions while changing all four pair positions."""
    from cli_tests import matroska_tracks, mkv_audio
    from verify_audio_tests import write_wave

    units = ace.profile_mix() + ace.profile_mix((3, 2, 0, 1), set_code='10')
    roles = (2, 16, 17, 10, 11, 4, 5, 0, 1)
    expected = dict(zip(roles, ace.profile_reference()))
    cut = 4 * ace.N
    # The first excerpt stops before the first prediction contributes
    # to overlap. The second includes all four output AUs.
    anchors = [expected[i] for i in (0, 2, 11, 16)]
    with tempfile.TemporaryDirectory() as tmp:
        source, first, second = (Path(tmp) / name for name in ('sets.dtsx', 'a.wav', 'b.wav'))
        source.write_bytes(b''.join(units))
        write_wave(first, 48000, [p[:ace.N // 2] for p in anchors], extensible=True, mask=0xc005)
        write_wave(second, 48000, anchors, extensible=True, mask=0xc005)
        command = [sys.executable, '-B', TOOLS / 'dts_ace_order.py', tool, source, first, '--atol', '1e-6',
                   '--per-streamset', '--select-profile', '--reference-start', '0',
                   '--reference-window', str(cut), 'mask', second]
        report = json.loads(subprocess.check_output(command))
        if 'file_options' in report or report['ace_prediction'] != 'unary21':
            raise AssertionError(report)
        with source.open('rb') as raw, AceRangeReader(library, '5.1.4', raw, report) as reader:
            for start, count in ((cut - 731, 1297), (0, 2 * cut), (2 * cut - 121, 121)):
                blocks = list(reader.read(start, count))
                for i, speaker in enumerate(reader.speakers):
                    if speaker.role != 3:  # LFE has a separate interpolation path.
                        ace.compare([v for b in blocks for v in b.planes[i]],
                                    (2 * expected[speaker.role])[start:start + count], speaker.role)

        # Matroska slots still resolve, but the file CLI only has a
        # direct ACE reader for raw streams and udts tracks.
        track = mkv_audio(b'A_DTS', rate=48000, channels=10)
        source.write_bytes(matroska_tracks([track], [(1, 0, b''.join(units[:4]), None)]))
        result = subprocess.check_output([sys.executable, '-B', TOOLS / 'dts_ace_order.py', tool, source, second,
                                          '--atol', '1e-6', '--select-profile', '--coded-stream', '0'])
        mkv = json.loads(result)
        if 'file_options' in mkv or tuple(mkv['ace_source_roles']) != (3, *roles):
            raise AssertionError(mkv)


def check_calibrated_matrices(library, tool):
    """A new set preserves matrix history until the bed changes, including height."""
    from fixtures import dts_ace_rem as rem
    from verify_audio_tests import write_wave

    # Four sets with alternating signs, all sharing TFL and TFR. The last
    # has only one AU, delivered entirely by drain. Only AU 4 changes beds.
    units = []
    for i, mask in enumerate((0x20, 0x20, 0x40000, 0x40000)):
        code, level = ('10', -60) if i % 2 else ('0', 60)
        matrix = rem.metadata('1111' + f'{mask:032b}', ((level, -level),) * 2,
                              smoothing=31 if i else 0, extend=True)
        units.append(ace.frame(ace.spectral(True, False), True, metadata=matrix, set_code=code))
        if i < 3:
            units.append(ace.frame(ace.spectral(True, True), True, sync=False, set_code=code))
    signals = [p * 3 + q for p, q in zip(ace.expected(True, 2), ace.expected(True, 1))]
    script = TOOLS / 'dts_ace_order.py'
    with tempfile.TemporaryDirectory() as tmp:
        source, wave = Path(tmp) / 'sets.dtsx', Path(tmp) / 'left.wav'
        source.write_bytes(b''.join(units))
        write_wave(wave, 48000, signals[:1], extensible=True, mask=0x1000)
        command = [sys.executable, '-B', script, tool, source, wave, '--atol', '1e-6', '--per-streamset']
        report = json.loads(subprocess.check_output(command))
        with source.open('rb') as raw, library.renderer('5.1.4', sample_rate=48000) as output:
            rendered = list(render_segments(library, output, raw, report))
        check_segment_ranges(library, source, report, rendered, last_entry=2)

    if len(rendered) != len(units):
        raise AssertionError('missing matrix output at drain')
    with library.dts_reader(presentation='native_ace_v1') as continuous, \
            library.renderer('5.1.4', sample_rate=48000) as output:
        for au, frame in enumerate(continuous.decode(units)):
            with frame:
                if output.process(frame) != rendered[au]:
                    raise AssertionError(f'segmented matrix output differs at AU {au}')

    # Direct sum into the left bus, inverted into the right bus.
    gain = 1.
    left = []
    for n, (a, b) in enumerate(zip(*signals)):
        if n == 4 * ace.N:
            gain = 0.
        if n >= 2 * ace.N:
            target = -1 if n // (2 * ace.N) % 2 else 1
            gain = .9999 * gain + (1 - .9999) * target
        left.append(gain * (a + b))
    for channel, sign in enumerate((1, -1)):
        plane = [value for block in rendered for value in block.planes[channel]]
        ace.compare(plane, [sign * value for value in left], channel)


def check_envelope(host, tool):
    # End the prediction chain with coding off, preserving the analytic
    # reference for the first three AUs through the lookahead.
    units = ace.refinement_units(44100) + (ace.frame(b'\x40', True, sync=False),)
    default = check(host, tool, units, 2, 44100, 'unary21')
    uniform = check(host, tool, units, 2, 44100, 'uniform11', envelope=True)
    unary = check(host, tool, units, 2, 44100, 'unary21', envelope=True)
    if unary == default or unary == uniform:
        raise AssertionError('ACE fixture must distinguish spectral profile and prediction')
    for ch in range(2):
        ace.compare(unary[ch:6 * ace.N:2], ace.refinement_reference(ch), ch)

    # The rising mono envelope exercises masking. Of the two stereo
    # streams, the first has 128 additional bits to force vector splits.
    # Reserve two additional bytes per channel for tail refinement.
    def mix(predicted, metadata=None):
        mono = ace.spectral(False, True, delta='100') if predicted else ace.envelope_payload()
        streams = [mono + b'\x55' * 2]
        streams.extend(ace.spectral(True, predicted, i, delta='100') + b'\x55' * size
                       for i, size in enumerate((20, 4)))
        return ace.surround_frame(streams, predicted, metadata=metadata)

    sync, following = mix(False), mix(True)
    plain = (sync, following, sync, following, sync)
    mapped = (mix(False, ace.rem_metadata(22, second=True)), following,
              mix(False, ace.rem_metadata(0)), following, sync)
    check(host, tool, mapped, 6, rem=True, plain=plain, envelope=True)


def check_source_order(library, units, pcm, hints, coded, declared):
    """Compare every plane, including the delayed final AU, in the promised output order."""
    channels = len(coded)
    mask = sum(1 << i for i, role in enumerate(coded) if role is not None)
    partial = None in coded
    indices = range(channels) if partial else [coded.index(role) for role in declared]
    count = 0
    with library.dts_reader(presentation='native_ace_v1', input_mode='access_unit',
                            ace_source_order=iter(hints)) as reader:
        for frame in reader.decode(units):
            with frame:
                info, scene = frame.ace_info(), frame.copy()
                if (info.binding != ('partial' if partial else 'external') or info.coded_known_mask != mask
                        or info.coded_roles != coded or tuple(s.role for s in info.declared) != declared):
                    raise AssertionError((count, info))
                beds = tuple(element.speakers for element in scene.elements)
                if (scene.binding_unresolved != partial or bool(frame.info().scene_bound) == partial
                        or beds != (() if partial else (info.declared,))):
                    raise AssertionError((count, scene))
                start = count * channels * ace.N
                if scene.planes != tuple(pcm[start + i:start + channels * ace.N:channels] for i in indices):
                    raise AssertionError(f'ACE plane order mismatch at AU {count}: {hints}')
                count += 1
    if count != len(units):
        raise AssertionError(f'expected {len(units)} ACE frames, got {count}')


def check_calibration(host, tool, library, units, pcm):
    """Pass only positions that agree across every compatible role assignment."""
    from verify_audio_tests import write_wave
    declared = (2, 0, 1, 4, 5, 3, 10, 11, 16, 17)
    complete = (3, 2, 16, 17, 10, 11, 4, 5, 0, 1)
    script = TOOLS / 'dts_ace_order.py'
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / 'source.dtsx'
        source.write_bytes(b''.join(units))
        reference = Path(tmp) / 'reference.wav'

        def match(mask, plane, expected, hints=None, *options):
            write_wave(reference, 48000, [plane], extensible=True, mask=mask)
            command = [sys.executable, '-B', script, tool, source, reference, '--atol', '1e-6', *options]
            if hints:
                command.extend(['--ace-source-order', hints])
            result = subprocess.run(command, capture_output=True)
            status = 'unmatched' if expected is None else 'ambiguous' if None in expected else 'verified'
            if result.returncode != int(status != 'verified'):
                raise AssertionError(result)
            report = json.loads(result.stdout)
            if report['status'] != status or ('ace_source_order' in report) != (status == 'verified'):
                raise AssertionError(report)
            if expected is None:
                if 'ace_source_hints' in report or 'ace_source_roles' in report:
                    raise AssertionError(report)
                return
            roles = report['ace_source_roles']
            if tuple(roles) != expected:
                raise AssertionError(report)
            check_source_order(library, units, pcm, roles, expected, declared)
            check(host, tool, units, 10, source_roles=roles)
            return report['ace_source_hints' if status == 'ambiguous' else 'ace_source_order']

        # One front-left reference leaves six permutations. The first two
        # also agree on another pair, which later permutations must exclude.
        front = ace.expected(True, 2, 3, repeat=2)[0]
        high = ace.expected(True, 2, 1, repeat=2)[1]
        rear = ace.expected(True, 2, 0, repeat=2)[0]
        first = match(0x1, front, (3, 2) + (None,) * 6 + (0, 1))
        second = match(0x4000, high, (3, 2, None, None, 10, 11, None, None, 0, 1), first)
        verified = match(0x8000, rear, complete, second)
        # Complete hints make the first decode emit declared order.
        match(0x1, front, complete, verified)
        match(0x1, rear, None, first)

        # Independent excerpts cross an AU boundary and include the drained tail.
        # Confirm the resulting role IDs through both C and Python consumers.
        top, back = Path(tmp) / 'top.wav', Path(tmp) / 'back.wav'
        write_wave(top, 48000, [high[997:1060]])
        write_wave(back, 48000, [rear[-240:]], extensible=True, mask=0x8000)
        match(0x1, front[768:910], complete, None, '--reference-start', '768',
              '--reference-window', '997', 'TFR', top,
              '--reference-window', str(len(rear) - 240), 'mask', back)


def check_hints(library, units, pcm):
    import ooa
    # Coded LFE, C, Ls/Rs, L/R. Only Rs is supplied for the partial-order request.
    declared = (2, 0, 1, 4, 5, 3)
    order = (3, 2, 4, 5, 0, 1)
    hints = (None, None, None, 5, None, None)
    feature = 'dts_native_ace_partial_order'
    check_source_order(library, units, pcm, order, order, declared)
    with patch.object(library, 'abi', (1, 94)):
        try:
            with library.dts_reader(presentation='native_ace_v1', ace_source_order=hints):
                raise AssertionError('partial ACE source order accepted on ABI 1.94')
        except ooa.CapabilityError as error:
            if error.feature != feature:
                raise
    if library.capability_report()[feature] != (library.abi >= (1, 95)):
        raise AssertionError(library.abi)
    if library.abi < (1, 95):
        return
    check_source_order(library, units, pcm, hints, order, declared)
    # The two distinct roles belong to different stereo pairs.
    with library.dts_reader(presentation='native_ace_v1', input_mode='access_unit',
                            ace_source_order=(None, None, 4, 1, None, None)) as reader:
        try:
            reader.push(units[0])
        except ooa.Error as error:
            if error.status_name != 'binding_unresolved' or error.diagnostic['stage'] != 'binding':
                raise
        else:
            raise AssertionError('conflicting stereo assignment accepted')


def trace_predictions(decoder, units, rows, **options):
    """Attribute each AndroidX model-4 budget to the start of its prediction chain."""
    lanes = ace.androidx_lanes(units, rows)

    def read(stream, mode):
        with decoder.dts_reader(presentation='native_ace_v1', input_mode='access_unit', ace_prediction=mode,
                                **options) as reader:
            result = []
            for frame in reader.decode(stream):
                with frame:
                    result.append(frame.ace_info())
            if len(result) != len(units):
                raise AssertionError('incomplete ACE stream')
            return result

    for mode in ('uniform11', 'unary21'):
        full = read(units, mode)
        isolated = [read(lane, mode) for lane in lanes]
        origins = [None] * len(lanes)
        chains = {}
        for au, combined in enumerate(full):
            parts = [lane[au] for lane in isolated]
            if (combined.allocation_models != tuple(map(sum, zip(*(p.allocation_models for p in parts))))
                    or combined.over_budget_streams != sum(p.over_budget_streams for p in parts)
                    or combined.max_deficit_bits != max(p.max_deficit_bits for p in parts)):
                raise AssertionError(f'isolated allocation mismatch at AU {au} ({mode})')
            for i, part in enumerate(parts):
                model = part.allocation_models.index(1)
                if model != 4:
                    origins[i] = model
                    continue
                if part.sync_frame:
                    origins[i] = 'sync'
                bucket = chains.setdefault(origins[i], dict(streams=0, over=0, deficit_bits=0))
                bucket['streams'] += 1
                bucket['over'] += part.over_budget_streams
                bucket['deficit_bits'] += part.max_deficit_bits
        print(options.get('ace_spectral_profile', 'default'), mode, 'model 4 by reference', chains)


def check_sync(library, tool, path, data, dump):
    """Compare raw midstream entry with Media3's independent AU lengths and sync flags."""
    import ooa
    from dts_mp4_fixture import SYNC
    units, offsets = ace.androidx_units(data, dump)
    keys = [(pos, len(unit)) for pos, unit in zip(offsets, units) if unit.startswith(SYNC)]
    scan = subprocess.check_output([tool, "inspect", "dts-uhd-sync", path])
    actual = [(row["offset"], row["frame_bytes"], row["skipped_bytes"]) for row in map(json.loads, scan.splitlines())]
    if actual != [(pos, size, 0) for pos, size in keys]:
        raise AssertionError(actual)
    if library.abi >= (1, 100):
        # Remove each possible nonempty tail of the preceding packet. Keep
        # at least one byte on either side of the expected boundary.
        for previous, unit in zip(units, units[1:]):
            if not unit.startswith(SYNC):
                continue
            for lost in range(1, min(len(previous), len(unit))):
                window = previous[:-lost] + unit
                result = library.dts_uhd_find_sync(window, expected_offset=len(previous), at_end=True)
                if (result.status, result.offset, result.frame_bytes) != (ooa.OK, len(previous) - lost, len(unit)):
                    raise AssertionError((len(previous), lost, result))
    for start in range(len(data) + 1):
        next_key = next((pair for pair in keys if pair[0] >= start), None)
        result = library.dts_uhd_find_sync(data[start:], at_end=True)
        if next_key is None:
            if result.status != ooa.END or result.offset != len(data) - start:
                raise AssertionError((start, result))
        elif result.status != ooa.OK or (start + result.offset, result.frame_bytes) != next_key:
            raise AssertionError((start, result, next_key))
    return offsets


def recover_ace_tail(reader, library, data, offsets, target, lost, origin):
    """Find the new stream using the last delivered AU and the actual error."""
    import ooa
    pos = offsets[target] - lost
    damaged = data[:pos] + data[offsets[target]:]
    reader.reset(epoch=1, source_byte_offset=origin)
    base = origin
    try:
        for frame in reader.decode([damaged]):
            with frame:
                base = frame.info().source_byte_offset + frame.dts_info().access_unit_bytes
    except ooa.Error as error:
        diag = error.diagnostic
        # Losing one byte leaves a decodable payload and breaks the next
        # probe. Losing three in the padded sample breaks the payload itself.
        stage, failed = ("framing", target) if lost == 1 else ("carrier", target - 1)
        if (error.status_name != "corrupt" or diag["stage"] != stage or
                (diag["access_unit"], diag["sample"], diag["byte"]) !=
                (failed, failed * ace.N, origin + offsets[failed])):
            raise AssertionError((target, lost, diag)) from error
    else:
        raise AssertionError(f'accepted damaged AU before {target}')

    # Keep the AU still waiting for lookahead. The diagnostic may be
    # either before or after the true beginning of the next sync.
    window = memoryview(damaged)[base - origin:]
    found = library.dts_uhd_find_sync(window, expected_offset=diag["byte"] - base, at_end=True)
    if found.status != ooa.OK or base + found.offset != origin + pos:
        raise AssertionError((target, lost, found))
    return window[found.offset:], base + found.offset


def check_lfe_recovery(library, tool):
    # Lose one byte immediately before the second sync. The failed reader
    # still has an AU waiting for lookahead when the sync search starts.
    units = ace.lfe_only(0x1000)
    data = b''.join(units)
    offsets = list(accumulate(map(len, units), initial=0))
    _, pcm = ace.decode(tool, data)
    with library.dts_reader(presentation='native_ace_v1') as reader:
        tail, base = recover_ace_tail(reader, library, data, offsets, 2, 1, (1 << 35) + 19)
        reader.reset(epoch=2, start_sample=2 * ace.N, source_byte_offset=base)
        first = len(units[2])
        if reader.push(tail[:first]) != (first, None):
            raise AssertionError('stale LFE output after reset')
        count = 0
        for frame in reader.decode([tail[first:]]):
            with frame:
                start = (2 + count) * ace.N
                offset = base + offsets[2 + count] - offsets[2]
                info, meta, scene = frame.info(), frame.ace_info(), frame.copy()
                if ((info.epoch, info.start_sample, info.source_byte_offset) != (2, start, offset)
                        or meta.declared[0].name != 'lfe2' or meta.sync_frame != (count == 0)
                        or scene.planes != (pcm[start:start + ace.N],)):
                    raise AssertionError((count, meta))
                count += 1
        if count != 2:
            raise AssertionError('missing LFE tail after recovery')


def check_ace_recovery(library, tool, data, offsets, pcm, prediction, profile):
    """Compare reset with a fresh cold decoder and preroll with continuous PCM."""
    origin = (1 << 35) + 19
    stride = ace.N * 10
    with library.dts_reader(presentation="native_ace_v1", ace_prediction=prediction,
                            ace_spectral_profile=profile) as reader:
        # Bounds measured on this pinned stream only.
        for target, warmup in ((93, 1), (187, 3)):
            _, cold = ace.decode(tool, data[offsets[target]:], prediction=prediction,
                                 **(ENVELOPE if profile == "envelope_v1" else {}))
            full = pcm[target * stride:]
            if (cold[::10].tobytes() != full[::10].tobytes() or
                    cold[warmup * stride:].tobytes() != full[warmup * stride:].tobytes()):
                raise AssertionError((target, prediction, profile, "LFE or warmed PCM"))
            words = (memoryview(x)[:warmup * stride].cast("B").cast("I") for x in (cold, full))
            last = max((n // 10 for n, (x, y) in enumerate(zip(*words)) if x != y), default=-1)
            print("ACE recovery", prediction, profile, target, "last difference", last)

            for lost, skip in ((1, 0), (3, 0), (1, warmup), (3, warmup)):
                tail, base = recover_ace_tail(reader, library, data, offsets, target, lost, origin)
                first = target + skip
                # Media3 supplies the clock and the lengths of the preroll AUs.
                start = offsets[first] - offsets[target]
                reader.reset(epoch=2, start_sample=first * ace.N, source_byte_offset=base + start)
                for i in range(target, first):
                    reader.preroll(tail[offsets[i] - offsets[target]:offsets[i + 1] - offsets[target]])

                reference = full if skip else cold
                count = 0
                chunks = (tail[i:i + 73] for i in range(start, len(tail), 73))
                for au, frame in enumerate(reader.decode(chunks), first):
                    with frame:
                        info, meta, scene = frame.info(), frame.ace_info(), frame.copy()
                    if ((info.epoch, info.access_unit, info.source_byte_offset, info.start_sample) !=
                            (2, au - first, origin + offsets[au] - lost, au * ace.N) or
                            (info.sample_rate, info.sample_count, info.delay_samples) != (48000, ace.N, 0) or
                            (meta.binding, meta.lookahead_samples, len(scene.planes)) != ("partial", ace.N, 10)):
                        raise AssertionError((au, info, meta))
                    offset = (au - target) * stride
                    for ch, plane in enumerate(scene.planes):
                        if plane.tobytes() != reference[offset + ch:offset + stride:10].tobytes():
                            raise AssertionError((prediction, profile, target, lost, skip, au, ch))
                    count += 1
                if count != len(offsets) - first:
                    raise AssertionError((target, skip, count))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host')
    parser.add_argument('tool')
    parser.add_argument('--androidx', type=Path, help='optional demuxed AndroidX DTS-UHD sample')
    parser.add_argument('--androidx-dump', type=Path, help='verify raw sync search against the Media3 dump')
    parser.add_argument('--library', type=Path, help='libooa for Python host and AndroidX allocation checks')
    parser.add_argument('--python-dir', type=Path)
    parser.add_argument('--seek-host', type=Path, help='C++ DTS seek host with scene binaural support')
    args = parser.parse_args()
    if args.androidx_dump and not (args.library and args.androidx):
        parser.error('--androidx-dump requires --library and --androidx')
    if args.seek_host and not args.androidx:
        parser.error('--seek-host requires --androidx')
    library = None
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        if args.python_dir:
            sys.path.insert(0, str(args.python_dir))
        import ooa
        library = ooa.Library(args.library)
        check_replacement_layouts(library, args.tool)
        check_streamset_calibration(library, args.tool)
        if library.capabilities()['scene_render'] and library.can_decode_dts_native_ace_envelope_v1():
            check_calibrated_profiles(library, args.tool)
        if library.can_render_layout_mix_smoothing('scene_render'):
            check_calibrated_matrices(library, args.tool)
        if library.abi >= (1, 100):
            check_lfe_recovery(library, args.tool)

    # A host compiled with the old view or linked against the old library
    # continues to consume default-profile frames only.
    envelope = 'envelope-v1' in subprocess.check_output([args.host, '--enabled'], text=True).split()
    if envelope:
        check_envelope(args.host, args.tool)

    # Only the first mono AU has spare bytes. The last AU has coding off.
    # Both distinguish the delivered frame's statistics from its lookahead.
    mono = (ace.frame(ace.spectral(False, False) + bytes(40) + b'\x01', False),
            ace.frame(ace.spectral(False, True), False, sync=False),
            ace.frame(ace.spectral(False, False), False),
            ace.frame(b'\x40', False, sync=False))
    check(args.host, args.tool, mono, 1)
    # Compare against the same audio without L&D. Drain the inherited
    # second set in one run and the sync AU clearing it in the other.
    plain = ace.frame(ace.spectral(True, False), True)
    for compat, count in ((True, 4), (False, 5)):
        units = ace.static_frames(compat=compat)[:count]
        reference = [unit if i % 2 else plain for i, unit in enumerate(units)]
        check(args.host, args.tool, units, 2, plain=reference, static_ld=True)
        scaled = ace.static_frames(compat=compat, gains=(0, 54))[:count]
        check(args.host, args.tool, scaled, 2, plain=reference, static_ld=True, gain=True)
    for rate, prediction, delta in ((44100, 'uniform11', '000'), (48000, 'unary21', '001')):
        first = ace.frame(ace.spectral(True, False), True, rate=rate)
        second = ace.frame(ace.spectral(True, True, delta=delta), True, sync=False)
        check(args.host, args.tool, (first, second) * 2, 2, rate, prediction)
    for pairs in (2, 3, 4):
        units = (ace.surround(pairs, False), ace.surround(pairs, True)) * 2
        pcm = check(args.host, args.tool, units, 2 + pairs * 2)
        if pairs == 2:
            if library:
                check_hints(library, units, pcm)
            # Exercise both LFE and full-band history across a snapshot.
            # Compare the 32-bit set ID against the ID-zero reference.
            tagged = tuple(ace.surround(2, prediction, set_code='1' * 32) for prediction in (False, True))
            check(args.host, args.tool, tagged * 2, 6, plain=units)
            scaled = (ace.surround(2, False, gain=0), units[1], ace.surround(2, False, gain=54), units[3])
            check(args.host, args.tool, scaled, 6, plain=units, gain=True)
        elif pairs == 4 and library and library.can_decode_dts_native_ace_partial_order():
            check_calibration(args.host, args.tool, library, units, pcm)
            # One top rear hint determines its partner. Three pairs remain ambiguous.
            check_source_order(library, units, pcm, (None, None, 16) + (None,) * 7,
                               (3, 2, 16, 17) + (None,) * 6, (2, 0, 1, 4, 5, 3, 10, 11, 16, 17))
    for pairs, count in ((0, 2), (1, 6), (3, 10)):
        units = (ace.split_pair(pairs, False), ace.split_pair(pairs, True)) * 2
        pcm = check(args.host, args.tool, units, count, split=True)
        if pairs == 1 and library and library.can_decode_dts_native_ace_partial_order():
            # Rs in a mono slot rules out the surround pair for the sole stereo stream.
            check_source_order(library, units, pcm, (None, 5, 2, None, None, None),
                               (3, 5, 2, 4, 0, 1), (2, 0, 1, 4, 5, 3))
    baseline = tuple(ace.surround(2, bool(i % 2)) for i in range(5))
    check(args.host, args.tool, ace.rem_frames(), 6, rem=True, plain=baseline)
    check_regrouping(args.host, args.tool, library)
    check(args.host, args.tool, tuple(ace.mixed_groups()), 9)
    check(args.host, args.tool, tuple(ace.pair_switches()), 10)
    if args.androidx:
        data = ace.read_androidx(args.androidx)
        offsets = None
        if args.androidx_dump:
            offsets = check_sync(library, args.tool, args.androidx, data, args.androidx_dump)
        rows = ace.inspect(args.tool, data)
        if len(rows) != 234 or [i for i, row in enumerate(rows) if row['sync']] != [0, 93, 187]:
            raise ValueError('expected the demuxed AndroidX DTS-UHD sample')
        units = [data[r['offset']:r['offset'] + r['bytes']] for r in rows]
        for profile in (("default", "envelope_v1") if envelope else ("default",)):
            for prediction in ("uniform11", "unary21"):
                pcm = check(args.host, args.tool, units, 10, prediction=prediction, envelope=profile == "envelope_v1")
                if offsets is not None and library.abi >= (1, 100):
                    check_ace_recovery(library, args.tool, data, offsets, pcm, prediction, profile)
        if args.seek_host:
            lengths = ' '.join(str(len(unit)) for unit in units)
            subprocess.run([args.seek_host, '--androidx', args.androidx], input=lengths, text=True, check=True)
        if library:
            trace_predictions(library, units, rows)
            if (hasattr(library, 'can_decode_dts_native_ace_envelope_v1') and
                    library.can_decode_dts_native_ace_envelope_v1()):
                trace_predictions(library, units, rows, ace_spectral_profile='envelope_v1')


if __name__ == '__main__':
    main()
