#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recover an ACE source order from a time-aligned, pre-gain reference WAVE.

Each WAVE can cover a subset of declared speakers and a known sample range.
For edited MP4 references, select --coded-stream N --timeline movie. Compare
all supplied samples. Replay shared slots of all matching orders through the decoder.
Use --fixed-slots for regrouped stream sets known to keep their flattened order.
Use ace_source_roles with the host API, keeping null positions unknown.
Exit 0 for a verified order, 1 for ambiguous or unmatched PCM, 2 for input errors.
"""
import argparse
import json
import math
from pathlib import Path
import subprocess
import tempfile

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


def reference_roles(wave, order, info, start):
    if wave.sample_rate != info['sample_rate']:
        raise ValueError(f"reference must use {info['sample_rate']} Hz")
    if start is None and wave.frames != info['frames']:
        raise ValueError(f"reference must contain {info['frames']} frames at {info['sample_rate']} Hz")
    if not wave.frames or (start is not None and not 0 <= start <= info['frames'] - wave.frames):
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
    if not set(names).issubset(info['declared_speakers']):
        raise ValueError(f"reference roles must be drawn from {info['declared_speakers']}")
    return names


def match_planes(raw, wave, roles, known, slots, atol, peaks):
    """Intersect compatible coded slots and retain each surviving slot's worst error."""
    for role in roles:
        if role not in peaks:
            peaks[role] = {i: 0.0 for i, name in enumerate(known) if name in (None, role)}
    while wave.remaining:
        reference = floats(wave.read(CHUNK_FRAMES))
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


DECODE_OPTIONS = ('coded-stream', 'timeline', 'preroll', 'ace-prediction', 'ace-masking', 'ace-partition',
                  'ace-refinement', 'ace-lts-flag')


def calibrate(args, folder):
    command = [args.tool]
    if Path(args.tool).stem.lower() == 'ooa':
        command.append('streams')
    command.extend(['decode', 'dts-ace', args.input])
    extra = [item for key in DECODE_OPTIONS if getattr(args, key) is not None
             for item in ('--' + key, getattr(args, key))]

    def decode(destination, *options):
        result = subprocess.run([*command, destination, *extra, *options], check=True, stdout=subprocess.PIPE)
        return json.loads(result.stdout)

    coded = folder / 'coded.f32le'
    hints = ['--ace-source-order', args.ace_source_order] if args.ace_source_order is not None else []
    calibration = ['--ace-calibration'] if args.fixed_slots else []
    info = decode(coded, *hints, *calibration)
    known = info['coded_speakers']
    # A supplied order may already resolve the mix. The decoder then writes
    # declared order, while the constraints still refer to coded slots.
    slots = ([info['speakers'].index(name) for name in known] if info['binding'] == 'external'
             else range(len(known)))
    # Even two ambiguous excerpts can identify every pair. Keep their
    # candidate sets until all the constraints have been applied.
    references = [(args.reference_start, args.reference_order, args.reference)]
    references.extend((int(start), order, Path(path)) for start, order, path in args.reference_window)
    peaks = {}
    windows = []
    with coded.open('rb') as raw:
        for start, order, path in references:
            with FloatWave(path) as wave:
                roles = reference_roles(wave, order, info, start)
                offset = start or 0
                raw.seek(4 * offset * len(known))
                match_planes(raw, wave, roles, known, slots, args.atol, peaks)
                windows.append(dict(start_sample=offset, frames=wave.frames, reference_order=roles))
    report = dict(frames=info['frames'], sample_rate=info['sample_rate'],
                  reference_order=windows[0]['reference_order'], atol=args.atol, decode_options=extra)
    if args.fixed_slots:
        report['stereo_stream_counts'] = info['stereo_stream_counts']
    if args.reference_start is not None or args.reference_window:
        report['reference_windows'] = windows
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
    parser.add_argument('--ace-source-order', help='known coded slots from an earlier calibration, _ for unknown')
    parser.add_argument('--fixed-slots', action='store_true',
                        help='assume each coded position keeps the same speaker when stream sets regroup')
    parser.add_argument('--atol', type=float, default=0, help='absolute error allowed per sample (default 0)')
    for name in DECODE_OPTIONS:
        parser.add_argument('--' + name, dest=name, metavar='VALUE', help='pass to both ACE decodes')
    args = parser.parse_args()
    if not math.isfinite(args.atol) or args.atol < 0:
        parser.error('--atol must be finite and non-negative')
    try:
        with tempfile.TemporaryDirectory() as tmp:
            result = calibrate(args, Path(tmp))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    print(json.dumps(result))
    return 0 if result['status'] == 'verified' else 1


if __name__ == '__main__':
    raise SystemExit(main())
