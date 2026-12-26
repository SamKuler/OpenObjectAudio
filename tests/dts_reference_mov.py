# SPDX-License-Identifier: Apache-2.0
"""QuickTime DTS playback against pre-encode masters. Run via dts_reference.py --cli."""
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from itertools import accumulate
from math import ceil
from pathlib import Path
from random import Random
from struct import unpack_from
import subprocess
import sys
import tempfile

from cli_tests import box, wav_payload
from dts_hd_mp4_cli import hd
from dts_ma_container import HEIGHTS, MA, quicktime_description
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import mp4, pcm_track
from dts_reference import WAV_71, WAV_714

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_dts_pcm import NAMES, OUTPUT, compare, reference


# Both media tracks use 90 kHz. The starts are deliberately off the PCM grid.
# Convert each duration to whole movie ticks before computing the sample instants.
PLANS = (
    ((3, 2327), (3211, 5486), (9101, 3519), (14014, 5656), (20433, 2593)),
    ((267, 3168), (3872, 3808), (8187, 4329), (15557, 3899), (19743, 3284)),
)

# Start near the tail, revisit a complete interval, overlap only its
# final portion, then return to the first packet.
REPLAYS = tuple((last, second, second, (second[0] + second[1] - 513, 3409), first)
                for first, second, _, _, last in PLANS)


def windows(edits, movie_clock):
    for tick, duration in edits:
        start = Fraction(tick * 48000, 90000)
        yield ceil(start), ceil(start + Fraction(duration * 48000, movie_clock))


def movie(tracks, version, clock, step, reverse):
    # Both tracks declare the physical 7.1 bed. Reserve a description slot
    # in the shared table writer so the packet offsets remain unchanged.
    description = quicktime_description(version, 48000, 8, 512 if version == 2 else 0)
    slot = bytes(len(description) - 20 - 8)  # legacy fields and box header
    ordered = [replace(track, udts=slot, fourcc=b'dtsc') for track in tracks]
    if reverse:
        ordered.reverse()
    data, offsets = mp4(pcm_track(), *ordered, movie_clock=clock, co64=reverse, sync=False,
                        fragmented=bool(step), fragment_size=step, separate_mdats=clock == 48000)
    data[8:24] = b'qt  \x00\x00\x02\x00qt  isom'
    for _ in ordered:
        at = data.index(box('udts', slot)) - 20
        data[at:at + len(description)] = description
    return data, offsets


def requests(spans):
    ends = list(accumulate(b - a for a, b in spans))
    length = ends[-1]
    cuts = [(length - 525, 525), (0, 1)]
    cuts.extend((end - 29, 83) for end in reversed(ends[:-1]))
    cuts.extend([(ends[0] - 1, 2), (ends[2], 1), (length - 1, 1), cuts[2]])
    rng = Random(55104)
    for _ in range(8):
        count = rng.randint(1, 957)
        cuts.append((rng.randrange(length - count), count))
    return cuts + [cuts[-1], (0, length)]


def check_track(cli, path, stream, positions, mode, channels, spans, master):
    label = f'{path.name} stream {stream} {mode}'
    expected = b''.join(clip(master, a, b, channels) for a, b in spans)
    target = '7.1.4' if channels == 12 else '7.1'
    out = path.with_suffix('.wav')

    def render(*options):
        subprocess.run([cli, 'render', path, mode, '--stream', str(stream), '--target', target,
                        '-o', out, '--overwrite', *options], check=True, stdout=subprocess.DEVNULL)
        head, segment, *events = rows(out.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))
        if ((head['stream'], head['time_base'], head['sample_rate']) != (stream, [1, 90000], 48000)
                or [s['name'] for s in segment['speakers']] != [NAMES[r] for r in OUTPUT[channels]]):
            raise AssertionError(f'{label}: unexpected clock or speaker order')
        wave = out.read_bytes()
        if unpack_from('<HI', wave, wave.index(b'fmt ') + 10) != (channels, 48000):
            raise AssertionError(f'{label}: unexpected WAVE format')
        if options and (head['edited_samples'] * channels * 4 != len(expected)
                        or head['decoded_samples'] * channels * 4 != len(master) or segment['delay_samples']):
            raise AssertionError(f'{label}: unexpected seek duration or delay')
        return wav_payload(out), events

    pcm, events = render()
    frames = [r for r in events if r['type'] == 'frame']
    if ([(f['source_byte'], f['packet_pts']) for f in frames] != [(at, i * 960) for i, at in enumerate(positions)]
            or any(f['compatibility_fallback'] or f['render']['delay_samples'] for f in frames)):
        raise AssertionError(f'{label}: unexpected AU coordinates, delay or fallback')
    # Silence in the isolated-channel signals can hide a one-sample edit error.
    written = sorted((w for f in frames for w in f.get('written', ())), key=lambda w: w['output_sample'])
    source = []
    for w in written:
        if w['output_sample'] != len(source):
            raise AssertionError(f'{label}: missing or duplicate output positions')
        source.extend(range(w['source_sample'], w['source_sample'] + w['samples']))
    if source != [i for a, b in spans for i in range(a, b)]:
        raise AssertionError(f'{label}: incorrect media sample positions')
    total = compare(label, pcm, expected, channels)

    cuts = requests(spans)
    schedule = path.with_suffix('.txt')
    schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
    pcm, events = render('--ranges', schedule, '--interval', '512', '--max-checkpoints', '16')
    reads = [r for r in events if r['type'] == 'range']
    if ([(r['start'], r['count']) for r in reads] != cuts
            or [r['output_sample'] for r in reads] != list(accumulate([0] + [n for _, n in cuts[:-1]]))):
        raise AssertionError(f'{label}: unexpected range requests')
    selected = b''.join(clip(expected, a, a + n, channels) for a, n in cuts)
    return Counter(full=total, reads=len(cuts), ranged=compare(label + ' ranges', pcm, selected, channels))


def reject(cli, path, mode, *options):
    out = path.with_name('rejected.wav')
    target = '7.1.4' if mode == HEIGHTS else '7.1'
    args = [cli, 'render', path, mode, '--target', target, '-o', out, *options]
    result = subprocess.run(args, capture_output=True)
    if result.returncode != 1 or out.exists() or out.with_suffix('.wav.jsonl').exists():
        raise AssertionError(f'{path.name}: unexpected success or partial output for {args}')


def verify_mov(cli, directory):
    def master(name, roles=WAV_71):
        return reference((directory / f'{name}.s32le').read_bytes(), roles, 24)

    heights = master('x_714_24', WAV_714)
    folded = master('x_714_24_fold71')
    other = master('ma_71_24')
    totals = Counter()
    with tempfile.TemporaryDirectory() as work:
        for suffix in ('', '_smooth'):
            sources = [hd(directory / f'{stem}{suffix}.dts', clock=90000)
                       for stem in ('x_714_24', 'ma_71_24')]
            # One pair uses identical timing but different 8-channel signals.
            for version, clock, size, plans in ((2, 90000, 3, PLANS), (2, 48000, 5, PLANS),
                                                 (1, 90000, 4, PLANS), (2, 90000, 1, (PLANS[0],) * 2),
                                                 (2, 90000, 2, REPLAYS), (1, 48000, 5, REPLAYS)):
                shared = plans[0] == plans[1]
                tracks = [replace(t, edits=tuple((a, d * clock // 90000) for a, d in plans[i]),
                                  edit_version=i) for i, t in enumerate(sources)]
                x_edits, ma_edits = (list(windows(t.edits, clock)) for t in tracks)
                if shared and all(clip(folded, a, b) == clip(other, a, b) for a, b in x_edits):
                    raise AssertionError('the shared edits must distinguish the two 7.1 masters')
                for step, reverse in ((0, shared), (size, not shared)):
                    first, second = (2, 1) if reverse else (1, 2)
                    path = Path(work) / f'pair{suffix}-v{version}-{clock}-{step}-{first}.mov'
                    data, offsets = movie(tracks, version, clock, step, reverse)
                    path.write_bytes(data)
                    cases = ((first, HEIGHTS, 12, x_edits, heights),
                             (first, MA, 8, x_edits, folded),
                             (second, MA, 8, ma_edits, other))
                    for stream, mode, channels, spans, source in cases:
                        totals.update(check_track(cli, path, stream, offsets[stream], mode, channels, spans, source))
                    if shared:
                        reject(cli, path, MA)
                        reject(cli, path, HEIGHTS, '--stream', str(second))
    print(f"MOV: {totals['full']} channel samples exact, {totals['reads']} ranges, "
          f"{totals['ranged']} range samples exact")
