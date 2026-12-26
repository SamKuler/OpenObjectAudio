#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
r"""Prepare test signals and compare a local DTS-HD HRA encode with named mono WAVs.

  python3 -B tools/verify_dts_hra.py prepare /tmp/test --rate 96000 --layout 7.1
  # Encode test_L.wav, test_R.wav, ... with a licensed encoder, retaining the settings.
  python3 -B tools/verify_dts_hra.py check build/ooa_streams /tmp/test.dtshd /tmp/test \
      --source "encoder and version" --reference-kind master --require xxch x96 sumf --min-snr-db 20

Build ooa_streams and ooa_dts_hra_activity together with DTS VQ and BUILD_TESTING.
The source label and reference kind describe the supplied files. Activity is measured
using OOA's subband decoder. Independent evidence comes from the paired waveforms.
matching_ranges are half-open sample ranges relative to the start of the reference WAVs.
"""
import argparse
from collections import Counter
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import wave

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from dts_core_reference import stereo_noise
from dts_corpus import ALIASES, WAV_ORDER
from verify_audio import FloatWave, floats, sha256


LAYOUTS = {'2.0': ('L', 'R'), '4.0': ('L', 'R', 'Lsr', 'Rsr'),
           '5.1': WAV_ORDER[6], '6.1': WAV_ORDER[7], '7.1': WAV_ORDER[8]}
LAYERS = ('xxch', 'xbr', 'x96')


def wave_path(prefix, role):
    return prefix.with_name(f'{prefix.name}_{ALIASES.get(role, role)}.wav')


def reference_names(prefix):
    return {path.name for path in prefix.parent.iterdir()
            if path.name.startswith(prefix.name + '_') and path.suffix == '.wav'}


def prepare(prefix, rate, layout):
    """Distinct noise per channel, including same/opposite polarity for each L/R pair."""
    roles = LAYOUTS[layout]
    frames = rate
    planes = {}
    for i in range(0, len(roles), 2):
        pair = stereo_noise(frames, 2026 + i)
        for j, role in enumerate(roles[i:i+2]):
            planes[role] = pair[j::2]
    for left, right in (('L', 'R'), ('Ls', 'Rs'), ('Lss', 'Rss')):
        if left in planes:
            n = rate // 4
            planes[right][:n] = planes[left][:n]
            planes[right][n:2*n] = [-x for x in planes[left][n:2*n]]
    if 'LFE' in planes:
        planes['LFE'] = [round((1 << 27) * math.sin(2 * math.pi * 53 * i / rate)) for i in range(frames)]
    paths = {role: wave_path(prefix, role) for role in roles}
    if reference_names(prefix):
        raise ValueError('one or more master WAVs already exist')
    for role, path in paths.items():
        with path.open('xb') as f, wave.open(f, 'wb') as wav:
            wav.setparams((1, 3, rate, frames, 'NONE', 'not compressed'))
            wav.writeframes(b''.join((x >> 8).to_bytes(3, 'little', signed=True) for x in planes[role]))
    return {k: {'path': str(p), 'sha256': sha256(p)} for k, p in paths.items()}


def coverage(rows, activity, required, rate, delay, length, asset_index):
    """Count simultaneous raw flags and nonzero corrections on the requested coded pair."""
    pairs = []
    if required & {'sumf', 'amode3'}:
        pairs.append(0x006)  # Table 6-22, front L/R
    if 'sums' in required:
        pairs.append(0x618)  # Ls/Rs or Lss/Rss
    flag_counts = Counter()
    layers = Counter()
    matches = []
    ranges = []
    units = []
    position = 0
    if len(rows) != len(activity):
        raise ValueError('activity and inspect disagree on the number of access units')
    for i, (row, masks) in enumerate(zip(rows, activity)):
        if row['offset'] != masks['offset']:
            raise ValueError(f'AU {i}: activity and inspect disagree on byte offset')
        core = masks.pop('core_window', row)
        flags = {key for key in ('sumf', 'sums') if core[key]}
        if core['audio_mode'] == 3:
            flags.add('amode3')
        flag_counts.update(flags)
        # Table 7-15 combines Core-substream and ExSS component flags.
        mask = 0
        if row.get('assets'):
            asset = next((a for a in row['assets'] if a['index'] == asset_index), None)
            if asset is None:
                raise ValueError(f'AU {i}: expected selected asset {asset_index}')
            mask = asset['component_mask']
        declared = set()
        if mask & 0x042 or core.get('core_extension_id') == 6:
            declared.add('xxch')
        if mask & 0x020:
            declared.add('xbr')
        if mask & 0x084 or core.get('core_extension_id') == 2:
            declared.add('x96')
        layers.update(declared)
        factor = 2 if 'x96' in declared else 1
        if core['core_rate_hz'] * factor != rate:
            raise ValueError(f'AU {i}: decoded rate disagrees with Core and X96')
        end = position + factor * core.get('core_output_samples', core['core_samples'])
        # Keep trimmed preroll out of the coverage count even when it excites a layer.
        included = position >= delay and end <= delay + length
        units.append(dict(audio_mode=core['audio_mode'], sumf=core['sumf'], sums=core['sums'],
                          core_extension_id=core.get('core_extension_id'), component_mask=mask,
                          compared_in_full=included, **masks))
        if included and required <= flags | declared:
            active = all(masks[k] for k in required.intersection(LAYERS))
            paired = all(masks['active_primary'] & pair for pair in pairs)
            corrected = all(masks[k] & masks['primary'] & pair
                            for k in required & {'xbr', 'x96'} for pair in pairs)
            if active and paired and corrected:
                matches.append(i)
                # The WAV and the cropped decoder output both start after the coded delay.
                ranges.append((position - delay, end - delay))
        position = end
    return dict(required=sorted(required), flag_counts=flag_counts, declared=layers, matching_aus=matches,
                matching_ranges=ranges, coded_frames=position, activity_masks=units)


def score(ref, values, ranges, threshold):
    power = error = peak = 0.0
    for start, end in ranges:
        for i in range(start, end):
            x, y = ref[i], values[i]
            power += x*x
            error += (x-y)**2
            peak = max(peak, abs(x-y))
    if not math.isfinite(error):
        raise ValueError('non-finite PCM in reference or decoded audio')
    # An unrelated channel may be intentionally silent throughout the matching AUs.
    snr = 10 * math.log10(power / error) if error and power else None
    return dict(snr_db=snr, exact=error == 0, reference_silent=power == 0, peak_q23=peak * 2**23,
                minimum_db=threshold, passed=error == 0 or (snr is not None and snr >= threshold))


def compare(path, values, rate, threshold, ranges):
    with FloatWave(path) as wav:
        if (wav.sample_rate, wav.channels, wav.frames) != (rate, 1, len(values)):
            raise ValueError(f'{path}: expected {len(values)} mono samples at {rate} Hz')
        ref = floats(wav.read(wav.frames))
    if not any(ref) or not any(values):
        raise ValueError(f'{path}: silent channel')
    full = score(ref, values, [(0, len(values))], threshold)
    full['reference_sha256'] = sha256(path)
    return full, score(ref, values, ranges, threshold) if ranges else None


def check(args):
    tool = args.streams.resolve()
    probe = tool.with_name('ooa_dts_hra_activity' + tool.suffix)
    track = ['--coded-stream', str(args.coded_stream)] if args.coded_stream is not None else []
    options = track.copy()
    if args.presentation is not None:
        options.extend(['--presentation', str(args.presentation)])
    if args.joint_coding:
        options.extend(['--joint-coding', args.joint_coding])
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / 'bed.f32le'
        meta = json.loads(subprocess.check_output([tool, 'decode', 'dts-hra', args.input, out, *options]))
        if meta['backend_profile'] != 'native_hra' or meta['fallback_units']:
            raise ValueError('expected complete HRA decoding')
        pcm = floats(out.read_bytes())
    rate, channels, frames = meta['sample_rate'], meta['channels'], meta['frames']
    if len(pcm) != channels * frames:
        raise ValueError('decoded length differs from HRA summary')
    expected = {wave_path(args.prefix, role).name for role in meta['speakers']}
    supplied = reference_names(args.prefix)
    if expected != supplied:
        raise ValueError(f'WAV channel mismatch: missing {sorted(expected - supplied)}, '
                         f'unmapped {sorted(supplied - expected)}')
    rows = [json.loads(row) for row in subprocess.check_output([tool, 'inspect', 'dts', args.input, *track]).splitlines()]
    timing, *activity = map(json.loads, subprocess.check_output([probe, args.input, *options]).splitlines())
    if timing:
        delay, length = timing['delay'], timing['samples']
        if rate != timing['sample_rate'] or args.delay not in (None, delay):
            raise ValueError('sample rate or delay differs from AUPR-HDR')
    else:
        if args.delay is None:
            raise ValueError('raw DTS and coded tracks require --delay in decoded samples')
        delay = args.delay
        with FloatWave(wave_path(args.prefix, meta['speakers'][0])) as wav:
            length = wav.frames
    if delay < 0 or length <= 0 or delay + length > frames:
        raise ValueError('reference interval lies outside the decoded audio')
    evidence = coverage(rows, activity, set(args.require), rate, delay, length, meta.get('asset_index', 0))
    if len(rows) != meta['access_units'] or evidence['coded_frames'] != frames:
        raise ValueError('inspected units or output clock differ from decoded audio')
    results, matching = {}, {}
    for i, role in enumerate(meta['speakers']):
        values = pcm[delay*channels+i:(delay+length)*channels:channels]
        results[role], focused = compare(wave_path(args.prefix, role), values, rate, args.min_snr_db,
                                         evidence['matching_ranges'])
        if focused is not None:
            matching[role] = focused
    passed = bool(matching) and all(row['passed'] for group in (results, matching) for row in group.values())
    return dict(source=args.source, reference_kind=args.reference_kind, input_sha256=sha256(args.input),
                coded_stream=args.coded_stream, presentation=args.presentation, asset_index=meta.get('asset_index'),
                joint_coding=meta.get('joint_coding', 'automatic'),
                streams_sha256=sha256(tool), activity_probe_sha256=sha256(probe),
                sample_rate=rate, delay=delay, delay_source='AUPR-HDR' if timing else 'supplied',
                samples=length, access_units=len(rows), coverage=evidence, channels=results,
                matching_channels=matching, passed=passed)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    subs = parser.add_subparsers(dest='action', required=True)
    make = subs.add_parser('prepare', help='write one second of 24-bit test signals as PREFIX_L.wav, ...')
    make.add_argument('prefix', type=Path)
    make.add_argument('--rate', type=int, required=True, choices=(44100, 48000, 88200, 96000))
    make.add_argument('--layout', choices=LAYOUTS, required=True)
    run = subs.add_parser('check', help='measure one HRA presentation in a file or coded track')
    run.add_argument('streams', type=Path, help='ooa_streams in the DTS VQ test build')
    run.add_argument('input', type=Path)
    run.add_argument('prefix', type=Path, help='mono reference stem, e.g. refs/probe for refs/probe_L.wav')
    run.add_argument('--source', required=True, help='reported encoder/version or corpus revision')
    run.add_argument('--reference-kind', choices=('master', 'decoder', 'self-test'), required=True)
    run.add_argument('--coded-stream', type=int, help='MP4 or Matroska track index, before edits and trims')
    run.add_argument('--presentation', type=int, choices=range(8), help='DTS-HD presentation index')
    run.add_argument('--joint-coding', choices=('local', 'dca'),
                     help='select the same joint source numbering for PCM and subband activity')
    run.add_argument('--delay', type=int, help='raw input delay at output rate, read from AUPR-HDR for .dtshd')
    run.add_argument('--require', nargs='+', choices=(*LAYERS, 'amode3', 'sumf', 'sums'), required=True,
                     help='one complete compared AU must exercise all named features together')
    run.add_argument('--min-snr-db', type=float, required=True,
                     help='minimum on every channel over the full reference and over the matching AUs')
    args = parser.parse_args()
    if args.action == 'prepare':
        result = prepare(args.prefix, args.rate, args.layout)
    else:
        if not set(args.require).intersection(LAYERS):
            parser.error('require at least one of xxch, xbr, x96')
        result = check(args)
    print(json.dumps(result, allow_nan=False, indent=2))
    return 0 if result.get('passed', True) else 1


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
