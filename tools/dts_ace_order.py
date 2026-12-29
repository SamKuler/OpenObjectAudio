#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recover an ACE source order from a time-aligned, pre-gain reference WAVE.

Each WAVE can cover a subset of declared speakers and a known sample range.
For edited references, select --coded-stream N --timeline movie. Compare
all supplied samples. Replay shared slots of all matching orders through the decoder.
Use --fixed-slots for regrouped stream sets known to keep their flattened order.
Use --per-streamset for synchronous set replacements in raw, MP4 or Matroska inputs.
Select a Matroska or MP4 track with --coded-stream N.
Use --select-profile to test the host spectral profiles and prediction syntax together.
Use ace_source_roles with the host API, keeping null positions unknown.
Exit 0 for a verified order, 1 for ambiguous or unmatched PCM, 2 for input or decode errors.
"""
import argparse
from array import array
from bisect import bisect_right
from contextlib import ExitStack, closing
from dataclasses import dataclass, replace
import json
import math
from pathlib import Path
import subprocess
import tempfile
from typing import Optional

from verify_audio import CHUNK_FRAMES, FloatWave, floats, mask_layout


# Translate WAVE identities to the names printed by "streams decode dts-ace".
# DTS Ls/Rs (110 degrees) are distinct from side and rear speakers.
WAVE_NAMES = {
    'front_left': 'FL', 'front_right': 'FR', 'centre': 'FC', 'lfe': 'LFE',
    'rear_left': 'Lsr', 'rear_right': 'Rsr', 'side_left': 'Lss', 'side_right': 'Rss',
    'front_left_of_centre': 'FLC', 'front_right_of_centre': 'FRC', 'back_centre': 'BC',
    'top_centre': 'TC', 'top_front_left': 'TFL', 'top_front_centre': 'TFC', 'top_front_right': 'TFR',
    'top_rear_left': 'TBL', 'top_rear_centre': 'TBC', 'top_rear_right': 'TBR',
}


def reference_roles(wave, order, rate, frames, start):
    if wave.sample_rate != rate:
        raise ValueError(f"reference must use {rate} Hz")
    if start is None and wave.frames != frames:
        raise ValueError(f"reference must contain {frames} frames at {rate} Hz")
    if not wave.frames or (start is not None and not 0 <= start <= frames - wave.frames):
        raise ValueError('reference window must be nonempty and fit in the decoded timeline')
    names = [WAVE_NAMES[name] for name in mask_layout(wave)['speakers'] or []]
    if wave.channel_mask and not names:
        raise ValueError('unrecognized reference speaker mask')
    if order is not None and order != 'mask':
        roles = order.split(',')
        if roles[:len(names)] != names:
            raise ValueError('reference order disagrees with the WAVE speaker mask')
        names = roles
    if len(names) != wave.channels or len(set(names)) != wave.channels:
        raise ValueError('supply one distinct speaker per reference channel with --reference-order')
    return names


def match_planes(raw, wave, frames, roles, known, slots, atol, peaks):
    """Intersect compatible coded slots and retain each surviving slot's worst error."""
    for role in roles:
        if role not in peaks:
            peaks[role] = {i: 0.0 for i, name in enumerate(known) if name in (None, role)}
    while frames:
        take = min(frames, CHUNK_FRAMES)
        reference = floats(wave.read(take))
        frames -= take
        if not all(map(math.isfinite, reference)):
            raise ValueError('non-finite reference sample')
        count = len(reference) // wave.channels * len(known)
        actual = floats(raw.read(4 * count))
        if len(actual) != count:
            raise ValueError('incomplete decoder output')
        for j, role in enumerate(roles):
            plane = reference[j::wave.channels]
            for i in list(peaks[role]):
                error = max(abs(x - y) for x, y in zip(plane, actual[slots[i]::len(known)]))
                if error > atol:
                    del peaks[role][i]
                else:
                    peaks[role][i] = max(peaks[role][i], error)


def assignments(info, peaks):
    """Each coded pair consumes one intact left/right mask bit. Mono slots can split pairs."""
    declared = info['declared_speakers']
    positions = info['declared_positions']
    pairs = [(declared[i], declared[i + 1]) for i, (a, b) in enumerate(zip(positions, positions[1:]))
             if a and b and a['azimuth'] == -b['azimuth'] > 0 and a['elevation'] == b['elevation']]
    single = [(role,) for role in declared]
    known = info['coded_speakers']
    if info['binding'] == 'calibration':
        # Each grouping ends in stereo pairs. With fixed slots, the
        # longest paired suffix imposes all the other groups' constraints.
        pair_start = len(known) - 2 * max(info['stereo_stream_counts'])
    else:
        slots = info.get('stream_order', [])
        pair_start = next((i for i, slot in enumerate(slots) if slot.startswith('pair_')), len(known))

    def visit(order):
        i = len(order)
        if i == len(known):
            yield order
            return
        groups = pairs if i >= pair_start else single
        for group in groups:
            if all(role not in order and known[j] in (None, role) and (role not in peaks or j in peaks[role])
                   for j, role in enumerate(group, i)):
                yield from visit(order + group)

    return visit(())


SPECTRAL_KEYS = ('ace-masking', 'ace-partition', 'ace-refinement', 'ace-lts-flag')
HOST_PROFILES = {'default': ('peak', 'joint', 'per-band', 'reuse'),
                 'envelope_v1': ('envelope', 'centered', 'per-bin-tail', 'reuse')}
ACE_OPTIONS = ('ace-prediction', *SPECTRAL_KEYS, 'ace-channel-mask')
DECODE_OPTIONS = ('coded-stream', 'timeline', 'preroll', *ACE_OPTIONS)


def command(tool, action, source):
    streams = ['streams'] if Path(tool).stem.lower() == 'ooa' else []
    return [tool, *streams, action, 'dts-ace', source]


def source_hints(order):
    return ['--ace-source-order', order] if order is not None else []


class _Timeline:
    """Map presentation intervals to decoded PCM. Only explicit gaps yield silence."""

    def __init__(self, report):
        self.frames = report['frames']
        self.movie = report.get('timeline') == 'movie'
        coded = report['coded_frames'] if self.movie else self.frames
        cuts = report['movie_cuts'] if self.movie else [(0, 0, coded)]
        self.starts, self.sources = [], []
        cursor = 0
        for dest, source, count in cuts:
            if not (cursor <= dest <= self.frames - count and 0 <= source <= coded - count and count > 0):
                raise ValueError('invalid ACE movie cut')
            if dest > cursor:
                self.starts.append(cursor)
                self.sources.append(None)
            self.starts.append(dest)
            self.sources.append(source)
            cursor = dest + count
        if not cuts:
            raise ValueError('expected at least one ACE media cut')
        if cursor < self.frames:
            self.starts.append(cursor)
            self.sources.append(None)
        self.starts.append(self.frames)

    def slices(self, start, count):
        i = bisect_right(self.starts, start) - 1
        stop = start + count
        while start < stop:
            source = self.sources[i]
            if source is not None:
                source += start - self.starts[i]
            end = min(stop, self.starts[i + 1])
            yield start, source, end - start
            i += 1
            start = end


@dataclass
class _Window:
    wave: FloatWave
    roles: list
    start: int
    frames: int
    offset: int = 0
    movie_start: Optional[int] = None


def segment_windows(segments, references, timeline, rate):
    """Group all occurrences by coded stream set, without copying reference PCM."""
    starts = [part['start_sample'] for part in segments]
    groups = [[] for part in segments]
    gap_peak = None
    for start, order, wave in references:
        roles = reference_roles(wave, order, rate, timeline.frames, start)
        origin = start or 0
        for at, source, count in timeline.slices(origin, wave.frames):
            if source is None:
                wave.seek(at - origin)
                while count:
                    take = min(count, CHUNK_FRAMES)
                    samples = floats(wave.read(take))
                    if not all(map(math.isfinite, samples)):
                        raise ValueError('non-finite reference sample')
                    gap_peak = max(gap_peak or 0., max(map(abs, samples)))
                    count -= take
                continue
            i = bisect_right(starts, source) - 1
            while count:
                size = min(count, starts[i] + segments[i]['frames'] - source)
                groups[i].append(_Window(wave, roles, source, size, at - origin, at if timeline.movie else None))
                at += size
                source += size
                count -= size
                i += 1
    return groups, gap_peak


class _PayloadFailure(Exception):
    """A spectral stream failed, independently of transport or file errors."""


def calibrate(args, source, folder, references, *, segment=None):
    # Segments are already demultiplexed. Preserve the track declaration
    # through both isolated decodes, even when a raw prefix is ambiguous.
    keys = ACE_OPTIONS if segment else DECODE_OPTIONS
    extra = [item for key in keys if getattr(args, key) is not None for item in ('--' + key, getattr(args, key))]
    if segment and 'udts_channel_mask' in segment and getattr(args, 'ace-channel-mask') is None:
        extra.extend(('--ace-channel-mask', str(segment['udts_channel_mask'])))

    def decode(destination, *options, trial=False):
        invocation = [*command(args.tool, 'decode', source), destination, *extra, *options]
        if not trial:
            return json.loads(subprocess.check_output(invocation))
        # Only a failure located inside a spectral payload can eliminate
        # a profile. File I/O, framing and option errors abort selection.
        failure = folder / 'failure.jsonl'
        result = subprocess.run([*invocation, '--ace-trace-failure', failure], capture_output=True)
        if result.returncode == 1 and failure.exists() and failure.stat().st_size:
            raise _PayloadFailure(dict(json.loads(failure.read_bytes()),
                                       start_sample=segment['start_sample'] if segment else 0))
        if result.returncode:
            raise ValueError(result.stderr.decode(errors='replace').strip() or 'ACE decode failed')
        return json.loads(result.stdout)

    coded = folder / 'coded.f32le'
    hints = source_hints(args.ace_source_order)
    calibration = ['--ace-calibration'] if args.fixed_slots else []
    info = decode(coded, *hints, *calibration, trial=args.select_profile)
    known = info['coded_speakers']
    start_sample = segment['start_sample'] if segment else 0
    if segment and (info['frames'] != segment['frames'] or info['sample_rate'] != segment['sample_rate']):
        raise ValueError('decoded segment timing differs from the inspected access units')
    # A supplied order may already resolve the mix. The decoder then writes
    # declared order, while the constraints still refer to coded slots.
    slots = ([info['speakers'].index(name) for name in known] if info['binding'] == 'external'
             else range(len(known)))
    # Even two ambiguous excerpts can identify every pair. Keep their
    # candidate sets until all the constraints have been applied.
    peaks = {}
    windows = []
    if not segment:
        references = [_Window(wave, reference_roles(wave, order, info['sample_rate'], info['frames'], start),
                              start or 0, wave.frames) for start, order, wave in references]
    with coded.open('rb') as raw:
        for ref in references:
            if not set(ref.roles).issubset(info['declared_speakers']):
                raise ValueError(f"reference roles at sample {ref.start} must be drawn from {info['declared_speakers']}")
            raw.seek(4 * (ref.start - start_sample) * len(known))
            ref.wave.seek(ref.offset)
            match_planes(raw, ref.wave, ref.frames, ref.roles, known, slots, args.atol, peaks)
            windows.append(dict(start_sample=ref.start, frames=ref.frames, reference_order=ref.roles))
            if ref.movie_start is not None:
                windows[-1]['movie_start'] = ref.movie_start
    report = dict(frames=info['frames'], sample_rate=info['sample_rate'],
                  reference_order=windows[0]['reference_order'], atol=args.atol, decode_options=extra)
    if 'udts_channel_mask' in info:
        report['udts_channel_mask'] = info['udts_channel_mask']
    if args.fixed_slots:
        report['stereo_stream_counts'] = info['stereo_stream_counts']
    if segment or args.reference_start is not None or args.reference_window:
        report['reference_windows'] = windows
    if segment:
        report.update(segment, declared_speakers=info['declared_speakers'], declared_positions=info['declared_positions'])
    if hints:
        report['input_source_order'] = args.ace_source_order
    orders = assignments(info, peaks)
    first = next(orders, None)
    if first is None:
        return dict(report, status='unmatched')
    # Two orders establish ambiguity but can still agree on a role that
    # changes in a later permutation. Known slots are a lower bound.
    common = list(first)
    for other in orders:
        common = [a if a == b else None for a, b in zip(common, other)]
        if common == known:
            break

    names = ','.join(name or '_' for name in common)
    partial = None in common
    mapped = folder / 'mapped.f32le'
    # A complete assignment must pass normal playback checks at every
    # regrouping. Only partial hints can still require unbound slots.
    replay_options = calibration if partial else []
    result = decode(mapped, '--ace-source-order', names, *replay_options)
    speakers = None if partial else info['declared_speakers']
    binding = 'calibration' if replay_options else 'partial' if partial else 'external'
    if (result['binding'] != binding or result['coded_speakers'] != common
            or result['speakers'] != speakers or result['frames'] != info['frames']
            or result['sample_rate'] != info['sample_rate']):
        raise ValueError('decoder did not confirm the assignment')
    # Partial assignments preserve the entire coded PCM order.
    indices = slots if partial else [slots[common.index(role)] for role in speakers]
    with coded.open('rb') as original, mapped.open('rb') as replay:
        while block := original.read(4 * len(common) * CHUNK_FRAMES):
            a, b = memoryview(block).cast('I'), memoryview(replay.read(len(block))).cast('I')
            if any(a[src::len(common)] != b[dst::len(common)] for dst, src in enumerate(indices)):
                raise ValueError('replayed samples disagree with the coded planes')
    # Older stream tools supply names only.
    if 'coded_role_ids' in result:
        report['ace_source_roles'] = result['coded_role_ids']
    if partial:
        return dict(report, status='ambiguous', ace_source_hints=names)
    errors = {role: scores[common.index(role)] for role, scores in peaks.items()}
    return dict(report, status='verified', ace_source_order=names, max_abs=errors)


class _MatroskaClock:
    """A Block is timed at the first AU start it contains, after any continuation."""

    def __init__(self, row):
        self.rate = row['sample_rate']
        if self.rate != row['track_sample_rate']:
            raise ValueError('Matroska sample rate disagrees with ACE')
        self.tick = row['timestamp_scale_ns'] * self.rate
        self.low = self.high = None

    def check(self, pts_ns, sample):
        # Quantization of any two timestamps can differ by one tick.
        # Compare all pairs via the span of their exact residuals.
        phase = pts_ns * self.rate - sample * 1_000_000_000
        if self.low is None:
            self.low = self.high = phase
        else:
            self.low, self.high = min(self.low, phase), max(self.high, phase)
            if self.high - self.low > self.tick:
                raise ValueError(f'discontinuous Matroska ACE clock at sample {sample}')


def _append_range(segment, offset, count):
    ranges = segment.setdefault('source_ranges', [])
    if ranges and ranges[-1][0] + ranges[-1][1] == offset:
        ranges[-1][1] += count
    else:
        ranges.append([offset, count])


def streamsets(tool, source, stream, mask, order, *, movie):
    """Use the native packet parser. Same-ID sync AUs still share overlap history."""
    segments = []
    samples = 0
    previous_rem = False
    declaration = None
    clock = plan = None
    invocation = [*command(tool, 'inspect', source), '--ace-calibration', *source_hints(order)]
    if stream is not None:
        invocation.extend(('--coded-stream', str(stream)))
    if mask is not None:
        invocation.extend(('--ace-channel-mask', str(mask)))
    if movie:
        invocation.extend(('--timeline', 'movie'))
    with subprocess.Popen(invocation, stdout=subprocess.PIPE) as inspector:
        for line in inspector.stdout:
            row = json.loads(line)
            if 'movie_cuts' in row:
                plan = row
                continue
            if 'streamset_id' not in row:
                raise ValueError('ACE inspection requires streamset_id support')
            if not segments or row['streamset_id'] != segments[-1]['streamset_id']:
                if not row['sync']:
                    raise ValueError(f"stream set at byte {row['offset']} needs a sync AU for independent playback")
                # Only a selected matrix can leave gains for the following AU.
                # Selection depends on the target layout, so retain all candidates.
                current = row['declared_speakers'], row['declared_positions']
                carry = previous_rem and bool(row.get('smoothing_code')) and current == declaration
                segments.append(dict(streamset_id=row['streamset_id'], sample_rate=row['sample_rate'],
                                     declared_speakers=current[0], declared_positions=current[1],
                                     source_byte_offset=row['offset'],
                                     source_bytes=0, start_sample=samples, frames=0, rem_continuation=carry))
                if 'udts_channel_mask' in row:
                    segments[-1]['udts_channel_mask'] = row['udts_channel_mask']
                declaration = current
            if stream is not None:
                part = segments[-1]
                if 'source_ranges' in row:
                    if clock is None:
                        clock = _MatroskaClock(row)
                    for i, span in enumerate(row['source_ranges']):
                        if 'block_pts_ns' in span:
                            clock.check(span['block_pts_ns'], samples + (row['samples'] if i else 0))
                        _append_range(part, span['source_byte'], span['bytes'])
                elif 'source_byte' in row and 'udts_channel_mask' in part:
                    _append_range(part, row['source_byte'], row['bytes'])
                else:
                    raise ValueError('ACE inspection requires physical track offsets and MP4 layout support')
            previous_rem = bool(row.get('rem_matrix_count'))
            segments[-1]['source_bytes'] += row['bytes']
            segments[-1]['frames'] += row['samples']
            samples += row['samples']
        if inspector.wait():
            raise subprocess.CalledProcessError(inspector.returncode, invocation)
    if not segments:
        raise ValueError('expected an ACE stream')
    report = dict(frames=samples, sample_rate=segments[0]['sample_rate'])
    if stream is not None:
        report.update(coded_stream=int(stream), timeline='coded')
    if movie:
        if plan is None:
            raise ValueError('ACE inspection requires movie timeline support')
        report.update(timeline='movie', frames=plan['movie_frames'], coded_frames=samples, movie_cuts=plan['movie_cuts'])
    return segments, report


class _CodedSource:
    """Read a logical byte interval directly from its original file ranges."""

    def __init__(self, raw, segments):
        self.raw = raw
        self.starts, self.physical = [], []
        position = 0
        for part in segments:
            ranges = part.get('source_ranges', [(position, part['source_bytes'])])
            for offset, size in ranges:
                if offset < 0 or size <= 0:
                    raise ValueError('invalid ACE source range')
                self.starts.append(position)
                self.physical.append(offset)
                position += size
            if position != part['source_byte_offset'] + part['source_bytes']:
                raise ValueError('ACE file ranges disagree with stream set length')
        self.starts.append(position)

    def chunks(self, part, offset):
        # Restore both cursors before a clone emits buffered frames. At
        # segment EOF stay at the end of this part's last physical range.
        stop = part['source_byte_offset'] + part['source_bytes']
        i = bisect_right(self.starts, min(offset, stop - 1)) - 1
        self.offset = offset
        self.raw.seek(self.physical[i] + offset - self.starts[i])
        return self._read_until(i, stop)

    def _read_until(self, i, stop):
        while self.offset < stop:
            end = self.starts[i + 1]
            while self.offset < end:
                data = self.raw.read(min(end - self.offset, 65536))
                if not data:
                    raise ValueError('source ended inside an ACE stream set')
                self.offset += len(data)
                yield data
            if self.offset < stop:
                i += 1
                self.raw.seek(self.physical[i])


def host_decoder_options(options):
    # Stream experiments can combine settings outside the host profiles.
    args = dict(zip(options[::2], options[1::2]))
    spectral = tuple(args.get('--' + key, base) for key, base in zip(SPECTRAL_KEYS, HOST_PROFILES['default']))
    profile = next((name for name, settings in HOST_PROFILES.items() if settings == spectral), None)
    if profile is None:
        raise ValueError('ACE spectral settings unavailable in the host API')
    mask = args.get('--ace-channel-mask')
    return dict(ace_prediction=args.get('--ace-prediction'), ace_spectral_profile=profile,
                ace_channel_mask=int(mask) if mask is not None else None)


def _verified_segments(report):
    if report['status'] != 'verified' or not report.get('segments'):
        raise ValueError('expected verified per-streamset ACE bindings')
    sample = offset = 0
    for part in report['segments']:
        roles = part.get('ace_source_roles')
        if part['status'] != 'verified' or not roles or None in roles:
            raise ValueError(f'incomplete ACE binding at sample {sample}')
        if 'coded_stream' in report and not part.get('source_ranges'):
            raise ValueError(f'missing ACE file ranges at sample {sample}')
        if (part['start_sample'] != sample or part['source_byte_offset'] != offset
                or part['frames'] <= 0 or part['source_bytes'] <= 0 or part['sample_rate'] != report['sample_rate']):
            raise ValueError(f'inconsistent ACE segment at sample {sample}')
        sample += part['frames']
        offset += part['source_bytes']
    if sample != report.get('coded_frames', report['frames']):
        raise ValueError('inconsistent ACE programme length')
    return report['segments']


def movie_report(tool, source, report):
    """Apply the original track's edit map to its verified coded calibration."""
    if report.get('timeline') != 'coded' or 'coded_stream' not in report:
        raise ValueError('expected a coded ACE container calibration')
    parts = _verified_segments(report)
    first = parts[0]
    options = first['decode_options']
    mask = dict(zip(options[::2], options[1::2])).get('--ace-channel-mask')
    segments, movie = streamsets(tool, source, report['coded_stream'], mask, first.get('input_source_order'), movie=True)
    if (len(parts) != len(segments) or first.get('udts_channel_mask') != segments[0].get('udts_channel_mask')
            or any(part.get(k) != v for part, index in zip(parts, segments) for k, v in index.items())):
        raise ValueError('ACE container index differs from the calibrated track')
    return {**report, **movie}


@dataclass
class _Checkpoint:
    reader: object
    output: object
    offset: int
    declared: tuple


def _play(library, output, coded, parts, first, bed_order, point=None, save=None):
    previous = point.declared if point else None
    for i in range(first, len(parts)):
        part = parts[i]
        offset = part['source_byte_offset']
        end = part['start_sample'] + part['frames']
        if point and point.reader:
            decoder = point.reader.clone(0)
            offset = point.offset
        else:
            decoder = library.dts_reader(presentation='native_ace_v1', ace_source_order=part['ace_source_roles'],
                                         start_sample=part['start_sample'], source_byte_offset=offset,
                                         uhd_bed_order=bed_order, **host_decoder_options(part['decode_options']))
        with decoder as reader:
            chunks = coded.chunks(part, offset)
            sample = part['start_sample']
            for index, frame in enumerate(reader.decode(chunks)):
                with frame:
                    source = frame
                    if index == 0:
                        # A fresh reader has no prior bed. Compare the actual
                        # declaration, including heights, in mask order.
                        current = frame.ace_info().declared
                        if previous is not None and previous != current:
                            scene = frame.copy()
                            bed, = scene.elements
                            if bed.gain_smoothing:
                                source = replace(scene, elements=(replace(bed, reset_gain_history=True),))
                        previous = current
                    block = output.process(source)
                sample = block.start_sample + block.sample_count
                if save:
                    save(sample, reader if sample < end else None, output, previous)
                yield block
            if sample != end:
                raise ValueError(f'ACE segment ended at sample {sample}, expected {end}')
        point = None


def render_segments(library, output, raw, report, *, uhd_bed_order='strict'):
    """Yield rendered blocks from a verified calibration on one coded output clock."""
    if report.get('timeline') == 'movie':
        raise ValueError('use AceRangeReader for edited ACE playback')
    parts = _verified_segments(report)
    yield from _play(library, output, _CodedSource(raw, parts), parts, 0, uhd_bed_order)


class AceRangeReader:
    """Read calibrated ACE on a fixed scene layout. Borrow the source and report.

    Use as a context manager. Consume each read before starting another.
    Snapshots are made on demand, at evenly spaced AU boundaries.
    """

    def __init__(self, library, layout, raw, report, *, uhd_bed_order='strict', adapt_bed=False,
                 max_checkpoints=32):
        if not isinstance(max_checkpoints, int) or max_checkpoints < 0:
            raise ValueError('expected a non-negative checkpoint budget')
        self._parts = _verified_segments(report)
        self._library, self._bed_order = library, uhd_bed_order
        self._coded = _CodedSource(raw, self._parts)
        self._timeline = _Timeline(report)
        self.frames, self.sample_rate = self._timeline.frames, report['sample_rate']
        self._coded_frames = report.get('coded_frames', self.frames)
        self._starts = [part['start_sample'] for part in self._parts]
        self._entries = []
        entry = 0
        for part in self._parts:
            # Filters can cross any bed replacement. Older reports without
            # transition metadata also replay from the programme origin.
            if layout != 'binaural' and not part.get('rem_continuation', True):
                entry = part['start_sample']
            self._entries.append(entry)
        # ACE always delivers 1024 samples per AU. Exclude the end point.
        self._stride = ((self._coded_frames - 1) // (max_checkpoints + 1) // 1024 + 1) * 1024
        self._points = {}
        self._resources = ExitStack()
        self._base = self._resources.enter_context(
            library.renderer(layout, sample_rate=self.sample_rate, adapt_bed=adapt_bed, cloneable=True))
        self.speakers = self._base.speakers
        self._channels = 2 if layout == 'binaural' else len(self.speakers)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        if self._resources is not None:
            self._resources.close()
            self._resources = None
            self._points.clear()

    def _entry(self, sample):
        return self._entries[bisect_right(self._starts, sample) - 1]

    def _save(self, sample, reader, output, declared):
        if sample >= self._coded_frames or sample % self._stride or sample in self._points or self._entry(sample) == sample:
            return
        # The reader owns the pending lookahead AU and any unconsumed
        # chunk suffix. Resume the file after that chunk, even at EOF.
        offset = self._coded.offset
        with ExitStack() as snapshot:
            saved = snapshot.enter_context(reader.clone(0)) if reader else None
            mix = snapshot.enter_context(output.clone(0))
            self._points[sample] = _Checkpoint(saved, mix, offset, declared)
            self._resources.enter_context(snapshot.pop_all())

    def _blocks(self, output, first, point):
        yield from _play(self._library, output, self._coded, self._parts, first, self._bed_order, point, self._save)
        if output.tail_samples:
            yield output.drain()

    def read(self, start, count):
        """Yield delay-compensated RenderedBlocks on the report's presentation clock."""
        if self._resources is None:
            raise ValueError('ACE range reader is closed')
        if not (isinstance(start, int) and isinstance(count, int) and 0 <= start and 0 < count <= self.frames - start):
            raise ValueError('range outside ACE programme')
        for dest, source, frames in self._timeline.slices(start, count):
            if source is None:
                from ooa.render import RenderedBlock
                while frames:
                    take = min(frames, CHUNK_FRAMES)
                    planes = tuple(array('f', [0.]) * take for _ in range(self._channels))
                    yield RenderedBlock(dest, (None, None), planes)
                    frames -= take
                    dest += take
            else:
                yield from self._read_coded(source, frames, dest)

    def _read_coded(self, start, count, destination):
        entry = self._entry(start)
        at = max((sample for sample in self._points if entry < sample <= start), default=entry)
        point = self._points.get(at)
        first = bisect_right(self._starts, at) - 1
        renderer = point.output if point else self._base
        stop = start + count
        with renderer.clone(0) as output, closing(self._blocks(output, first, point)) as blocks:
            for block in blocks:
                origin = block.start_sample - output.delay_samples
                lo, hi = max(0, start - origin), min(block.sample_count, stop - origin)
                if lo >= hi:
                    continue
                if lo or hi < block.sample_count or output.delay_samples:
                    block = replace(block, start_sample=origin + lo, delay_samples=0, codec_valid=(None, None),
                                    planes=tuple(p[lo:hi] for p in block.planes))
                if start != destination:
                    block = replace(block, start_sample=block.start_sample + destination - start)
                yield block
                if origin + hi == stop:
                    return
        raise ValueError('short ACE replay')


def run(args):
    with ExitStack() as files:
        def reference(path):
            return files.enter_context(FloatWave(path))

        references = [(args.reference_start, args.reference_order, reference(args.reference))]
        references.extend((int(start), order, reference(Path(path))) for start, order, path in args.reference_window)
        if not args.per_streamset:
            with tempfile.TemporaryDirectory() as tmp:
                return calibrate(args, args.input, Path(tmp), references)

        segments, report = streamsets(args.tool, args.input, getattr(args, 'coded-stream'),
                                      getattr(args, 'ace-channel-mask'), args.ace_source_order,
                                      movie=args.timeline == 'movie')
        windows, gap_peak = segment_windows(segments, references, _Timeline(report), report['sample_rate'])
        if args.coded_reference_window:
            extra = [(int(start), order, reference(Path(path))) for start, order, path in args.coded_reference_window]
            coded_windows, _ = segment_windows(segments, extra, _Timeline(dict(frames=report['coded_frames'])),
                                              report['sample_rate'])
            for group, more in zip(windows, coded_windows):
                group.extend(more)
        for segment, group in zip(segments, windows):
            if not group:
                raise ValueError(f"stream set at sample {segment['start_sample']} requires a reference window")
        results = []
        with args.input.open('rb') as raw:
            coded = _CodedSource(raw, segments)
            for segment, group in zip(segments, windows):
                with tempfile.TemporaryDirectory() as tmp:
                    source = Path(tmp) / 'segment.dtsx'
                    with source.open('wb') as part:
                        part.writelines(coded.chunks(segment, segment['source_byte_offset']))
                    results.append(calibrate(args, source, Path(tmp), group, segment=segment))
        states = {result['status'] for result in results}
        if gap_peak is not None:
            report['gap_max_abs'] = gap_peak
            if gap_peak > args.atol:
                states.add('unmatched')
        status = 'unmatched' if 'unmatched' in states else 'ambiguous' if 'ambiguous' in states else 'verified'
        report.update(status=status, segments=results)
        return report


def select_profile(args):
    """A single host configuration must satisfy all windows of every stream set."""
    prediction = getattr(args, 'ace-prediction')
    trials = []
    matches = []
    for name, settings in HOST_PROFILES.items():
        for mode in ([prediction] if prediction else ('uniform11', 'unary21')):
            options = vars(args) | dict(zip(SPECTRAL_KEYS, settings)) | {'ace-prediction': mode}
            trial = dict(ace_spectral_profile=name, ace_prediction=mode)
            trials.append(trial)
            try:
                report = run(argparse.Namespace(**options))
            except _PayloadFailure as error:
                trial.update(status='decode_failed', **error.args[0])
                continue
            trial.update(status=report['status'])
            # A profile with multiple orders is still a viable alternative.
            if report['status'] != 'unmatched':
                matches.append((trial, report))
    if all(trial['status'] == 'decode_failed' for trial in trials):
        return dict(status='decode_failed', profile_trials=trials)
    if len(matches) != 1:
        return dict(status='ambiguous' if matches else 'unmatched', profile_trials=trials)
    trial, report = matches[0]
    report.update(trial, profile_trials=trials)
    # The file CLI reads raw ACE and MP4 with its own udts. Other
    # carriers and externally supplied masks need the host reader.
    track = getattr(args, 'coded-stream')
    raw = track is None and getattr(args, 'ace-channel-mask') is None
    if report['status'] == 'verified' and not args.per_streamset and (raw or 'udts_channel_mask' in report):
        report['file_options'] = [*(['--stream', track] if track is not None else []),
                                  '--dts-ace-spectral-profile', trial['ace_spectral_profile'],
                                  '--dts-ace-prediction', trial['ace_prediction'],
                                  '--dts-ace-order', report['ace_source_order']]
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams or ooa with DTS-UHD ACE')
    parser.add_argument('input', type=Path)
    parser.add_argument('reference', type=Path)
    parser.add_argument('--reference-order', help='reference channels in WAVE order, e.g. TBL,TFR,Ls')
    parser.add_argument('--reference-start', type=int, metavar='SAMPLE',
                        help='first sample of the reference in decoded PCM (default: require a full-length WAVE)')
    parser.add_argument('--reference-window', nargs=3, action='append', default=[], metavar=('SAMPLE', 'ORDER', 'WAVE'),
                        help='additional reference at a decoded sample offset; use mask or a comma-separated order. Repeatable')
    parser.add_argument('--coded-reference-window', nargs=3, action='append', default=[], metavar=('SAMPLE', 'ORDER', 'WAVE'),
                        help='supplement movie calibration with a coded reference, e.g. for a hidden set. Repeatable')
    parser.add_argument('--ace-source-order', help='known coded slots from an earlier calibration, _ for unknown')
    parser.add_argument('--select-profile', action='store_true',
                        help='match host profiles and both predictions, or pin one with --ace-prediction')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--fixed-slots', action='store_true',
                      help='assume each coded position keeps the same speaker when stream sets regroup')
    mode.add_argument('--per-streamset', action='store_true',
                      help='calibrate each synchronous set replacement independently')
    parser.add_argument('--atol', type=float, default=0, help='absolute error allowed per sample (default 0)')
    hints = {'coded-stream': 'zero-based MP4 or Matroska track index',
             'timeline': 'coded (default) or movie (MP4, also Matroska with --per-streamset)',
             'preroll': 'discard the first N AUs (fixed order)',
             'ace-channel-mask': 'decimal Table B-5 mask, matching udts if present'}
    for name in DECODE_OPTIONS:
        parser.add_argument('--' + name, dest=name, metavar='VALUE', help=hints.get(name, 'pass to both ACE decodes'))
    args = parser.parse_args()
    if not math.isfinite(args.atol) or args.atol < 0:
        parser.error('--atol must be finite and non-negative')
    if args.per_streamset and (args.timeline not in (None, 'coded', 'movie') or args.preroll not in (None, '0')):
        parser.error('--per-streamset requires coded or movie time without manual preroll')
    if args.coded_reference_window and not (args.per_streamset and args.timeline == 'movie'):
        parser.error('--coded-reference-window requires --per-streamset --timeline movie')
    if args.select_profile and any(getattr(args, key) is not None for key in SPECTRAL_KEYS):
        parser.error('--select-profile uses complete host profiles, omit individual spectral settings')
    try:
        result = select_profile(args) if args.select_profile else run(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    print(json.dumps(result))
    if result['status'] == 'decode_failed':
        return 2
    return 0 if result['status'] == 'verified' else 1


if __name__ == '__main__':
    raise SystemExit(main())
