#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Recover an ACE source order from a time-aligned, pre-gain reference WAVE.

The WAVE can contain a subset of the declared speakers. For edited MP4
references, select --coded-stream N --timeline movie. Compare all selected
samples. Replay the shared slots of all matching orders through the decoder.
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


def reference_roles(wave, order, info):
    if (wave.sample_rate, wave.frames) != (info['sample_rate'], info['frames']):
        raise ValueError(f"reference must contain {info['frames']} frames at {info['sample_rate']} Hz")
    names = [WAVE_NAMES[name] for name in mask_layout(wave)['speakers'] or []]
    if wave.channel_mask and not names:
        raise ValueError('unrecognized reference speaker mask')
    if order is not None:
        roles = order.split(',')
        if roles[:len(names)] != names:
            raise ValueError('reference order disagrees with the WAVE speaker mask')
        names = roles
    if len(names) != wave.channels or len(set(names)) != wave.channels:
        raise ValueError('supply one distinct speaker per reference channel with --reference-order')
    if not set(names).issubset(info['declared_speakers']):
        raise ValueError(f"reference roles must be drawn from {info['declared_speakers']}")
    return names


def match_planes(pcm, wave, roles, known, slots, atol):
    """Keep each reference role's maximum error for all still compatible slots."""
    peaks = {role: {i: 0.0 for i, name in enumerate(known) if name in (None, role)} for role in roles}
    with pcm.open('rb') as raw:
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
    return peaks


def assignments(info, peaks):
    """Each coded pair consumes one intact left/right mask bit. Mono slots can split pairs."""
    declared = info['declared_speakers']
    positions = info['declared_positions']
    pairs = [(declared[i], declared[i + 1]) for i, (a, b) in enumerate(zip(positions, positions[1:]))
             if a and b and a['azimuth'] == -b['azimuth'] > 0 and a['elevation'] == b['elevation']]
    single = [(role,) for role in declared]
    known = info['coded_speakers']
    slots = info.get('stream_order', [''] * len(known))

    def visit(order):
        i = len(order)
        if i == len(known):
            yield order
            return
        groups = pairs if slots[i].startswith('pair_') else single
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
    info = decode(coded, *hints)
    known = info['coded_speakers']
    # A supplied order may already resolve the mix. The decoder then writes
    # declared order, while the constraints still refer to coded slots.
    slots = ([info['speakers'].index(name) for name in known] if info['binding'] == 'external'
             else range(len(known)))
    with FloatWave(args.reference) as wave:
        roles = reference_roles(wave, args.reference_order, info)
        peaks = match_planes(coded, wave, roles, known, slots, args.atol)
    report = dict(frames=info['frames'], sample_rate=info['sample_rate'], reference_order=roles,
                  atol=args.atol, decode_options=extra)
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
    result = decode(mapped, '--ace-source-order', names)
    speakers = None if partial else info['declared_speakers']
    if (result['binding'] != ('partial' if partial else 'external') or result['coded_speakers'] != common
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
    errors = {role: peaks[role][common.index(role)] for role in roles}
    return dict(report, status='verified', ace_source_order=names, max_abs=errors)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams or ooa with DTS-UHD ACE')
    parser.add_argument('input', type=Path)
    parser.add_argument('reference', type=Path)
    parser.add_argument('--reference-order', help='reference channels in WAVE order, e.g. TBL,TFR,Ls')
    parser.add_argument('--ace-source-order', help='known coded slots from an earlier calibration, _ for unknown')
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
