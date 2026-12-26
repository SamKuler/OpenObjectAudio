# SPDX-License-Identifier: Apache-2.0
"""Check multi-asset DTS-HD against harlettizer's pre-encode integer masters.

python3 -B tests/dts_reference_mix.py build/ooa_streams vectors [--cli build/ooa]
"""
import argparse
from bisect import bisect_left
from itertools import accumulate, permutations
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from cli_tests import wav_payload
from dts_mp4_cli import clip
from dts_reference import PLAYBACK_ORDER, indexed_units
from fixtures.dts_embedded import asset, split
from fixtures.dts_mix import Direct, mix_au, xll_parts
from streams_oracle import worker

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_dts_pcm import BED, NAMES, compare


# Table 7-10 for 0x84b: centre, front pair, LFE, rear pair, side pair.
TO_PLAYBACK = (1, 2, 0, 3, 6, 7, 4, 5)
# Table D.11, Q15 at 0, -3, -6, -9, -15, -30, -40 dB and mute.
Q15 = {61: 32768, 55: 23170, 49: 16423, 43: 11627, 31: 5827, 16: 1036, 11: 328, 0: 0}
SOURCES = ('ma_71_16', 'ma_71_24', 'x_714_24')
MASKS = (7, 3, 5, 6)


def gains(au):
    codes = tuple(Q15)
    k = au % len(codes)
    return codes[k:] + codes[:k]


def master(path):
    # Source WAVE stores rear before side. All masters use left-aligned S32.
    return [tuple(row[i] >> 8 for i in PLAYBACK_ORDER[:8])
            for row in struct.iter_unpack('<8i', path.read_bytes())]


def reference(beds, mask):
    # IDs 0/1 add at unity in Q23. ID 2 scales that sum and adds the
    # independently folded height master. Round the C.7 gains at each sample.
    data = bytearray()
    for au in range(24):
        before, after = gains(max(0, au - 1)), gains(au)
        for i in range(512):
            low, full, fold = (bed[au * 512 + i] for bed in beds)
            row = []
            for ch, slot in enumerate(TO_PLAYBACK):
                main = (low[ch] if mask & 1 else 0) + (full[ch] if mask & 2 else 0)
                if mask & 4:
                    g = ((512 - i) * Q15[before[slot]] + i * Q15[after[slot]] + 256) // 512
                    row.append((main * g + fold[ch] * 32768) / 2**38)
                else:
                    row.append(main / 2**23)
            data.extend(struct.pack('<8f', *row))
    return bytes(data)


def prefetch(plain, smooth):
    # Smoothing redistributes the exact same XLL bytes. Recover sync
    # positions and due AUs from the original unsmoothed frame lengths.
    cores, frames = zip(*map(split, plain))
    current, chunks = zip(*map(split, smooth))
    if cores != current or b''.join(frames) != b''.join(chunks):
        raise AssertionError('prefetch changed the source Core or XLL bytes')
    starts = list(accumulate(map(len, frames), initial=0))
    positions = accumulate(map(len, chunks), initial=0)
    parts, due = [], []
    continuation = False
    for i, (at, core, chunk) in enumerate(zip(positions, cores, chunks)):
        j = bisect_left(starts, at)
        offset = starts[j] - at if starts[j] < at + len(chunk) else None
        continuation |= offset is None
        parts.append(asset(core, kind=21, static=False, extra=chunk, offset=offset, delay=j - i))
        due.append(j)
    if not continuation or not any(j > i + 1 for i, j in enumerate(due)):
        raise AssertionError('expected cross-AU XLL prefetch with continuation packets')
    return parts, due


def programme(voices, rotate):
    orders = tuple(permutations(range(3)))
    for i, parts in enumerate(zip(*voices)):
        order = orders[i % len(orders)] if rotate else orders[0]
        yield mix_au(parts, (None, Direct(61, secondary=False), Direct(gains(i))),
                     channels=(8, 8, 8), pcm_bits=(16, 24, 24), masks=MASKS, layouts=(0x84b,), order=order)


def check(tool, units, mask, expected, *, presentation, begin=0, first=0):
    options = ('--presentation', str(presentation), '--preroll', str(first - begin))
    pcm, info = worker(tool, 'dts-mix', b''.join(units[begin:]), 'decode', options=options)
    n = 24 - first
    fields = dict(format='f32le', backend_profile='native_exss_mix', sample_rate=48000, channels=8,
                  speakers=list(BED), asset_mask=mask, asset_index=(mask & -mask).bit_length() - 1,
                  presentation=presentation, access_units=n, frames=n * 512,
                  height_units=0, fallback_units=0, xll_muted_units=0, xll_fade_in_units=0,
                  exss_xll=dict(asset_mask=mask, core_mask=0, muted_mask=0, fade_in_mask=0))
    if any(info.get(k) != v for k, v in fields.items()) or info.get('preroll_units', 0) != first - begin:
        raise AssertionError(f'asset mask {mask}, input {begin}, output {first}: {info}')
    return compare(f'mask {mask}, AU {begin}..{first}', pcm, clip(expected, first * 512, 24 * 512), 8)


def short_preroll(tool, units, index, warm, root):
    source, out = root / 'cut.dts', root / 'short.f32le'
    source.write_bytes(b''.join(units))
    result = subprocess.run([tool, 'decode', 'dts-mix', source, out, '--presentation', str(index),
                             '--preroll', str(warm)], capture_output=True, text=True)
    offset = sum(map(len, units[:warm]))
    if (result.returncode != 1 or out.exists() or
            f'byte {offset}: unsupported_dts_mix_xll_requires_preroll' not in result.stderr):
        raise AssertionError(f'expected missing XLL at byte {offset} without output: {result}')


def seek(cli, units, mask, expected, root):
    source, out, schedule = (root / name for name in ('mix.dts', 'seek.wav', 'ranges.txt'))
    source.write_bytes(b''.join(units))
    cuts = [(24*512-513, 513), (8*512-19, 1132), (0, 513), (12*512-1, 517), (8*512-19, 1132)]
    schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
    subprocess.run([cli, 'render', source, '--dts-native-mix', '--presentation', str(MASKS.index(mask)),
                    '--target', '7.1', '--ranges', schedule, '--interval', '512', '--overwrite', '-o', out],
                   check=True, stdout=subprocess.DEVNULL)
    report = list(map(json.loads, out.with_suffix('.wav.jsonl').read_text(encoding='utf-8').splitlines()))
    requests = [r for r in report if r['type'] == 'range']
    segment, = (r for r in report if r['type'] == 'segment')
    if (report[0]['sample_rate'] != 48000 or [s['name'] for s in segment['speakers']] != [NAMES[r] for r in BED]
            or [(r['start'], r['count']) for r in requests] != cuts or not requests[0]['checkpoint_frame']):
        raise AssertionError(f'unexpected mix seek result: {report}')
    selected = b''.join(clip(expected, a, a + n) for a, n in cuts)
    return compare(f'mask {mask} seek', wav_payload(out), selected, 8)


def verify(tool, directory, cli, root):
    beds = [master(directory / f'{name}.s32le') for name in (*SOURCES[:2], 'x_714_24_fold71')]
    expected = {mask: reference(beds, mask) for mask in MASKS}
    plain = [indexed_units(tool, directory / f'{name}.dts')[0] for name in SOURCES]
    immediate = [xll_parts(units, buffered=False) for units in plain]
    smooth = [indexed_units(tool, directory / f'{name}_smooth.dts')[0] for name in SOURCES[1:]]
    full, due_full = prefetch(plain[1], smooth[0])
    fold, due_fold = prefetch(plain[2], smooth[1])
    prefetched = tuple(programme((immediate[0], full, fold), True))
    totals = {}
    for label, units in [('stable', tuple(programme(immediate, False))),
                         ('permuted', tuple(programme(immediate, True))), ('prefetch', prefetched)]:
        totals[label] = sum(check(tool, units, mask, expected[mask], presentation=i)
                            for i, mask in enumerate(MASKS))
    # A cut may start inside a continuation. The next complete sync of
    # each selected asset determines when that asset can deliver XLL.
    totals['cold'] = 0
    rejected = 0
    for begin in (7, 8, 9, 12):
        for i, mask in enumerate(MASKS):
            first = max(begin + 1, due_full[begin] if mask & 2 else 0, due_fold[begin] if mask & 4 else 0)
            totals['cold'] += check(tool, prefetched, mask, expected[mask], presentation=i, begin=begin, first=first)
            if first > begin + 1:
                short_preroll(tool, prefetched[begin:], i, first - begin - 1, root)
                rejected += 1

    # Two physical assets: ID 0 refers to a separate preceding Core,
    # ID 1 carries its own. Prefix only one XLL by a single AU at a time.
    totals['one_au_delay'] = 0
    for buffer_main in (False, True):
        main = xll_parts(plain[1], kind=14, buffered=buffer_main)
        extra = xll_parts(plain[2], buffered=not buffer_main)
        pair = [split(plain[1][i])[0] + mix_au(parts, (None, Direct(gains(i))), channels=(8, 8),
                                              masks=(3,), layouts=(0x84b,), order=(i % 2, 1 - i % 2))
                for i, parts in enumerate(zip(main, extra))]
        short_preroll(tool, pair, 0, 0, root)
        rejected += 1
        totals['one_au_delay'] += check(tool, pair, 3, expected[6], presentation=0, first=1)
    if cli:
        totals['seek'] = sum(seek(cli, prefetched, mask, ref, root) for mask, ref in expected.items())
    print(json.dumps(dict(asset_masks=MASKS, exact_channel_samples=totals, rejected_short_prerolls=rejected)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('vectors', type=Path)
    parser.add_argument('--cli', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        verify(args.streams.resolve(), args.vectors, args.cli.resolve() if args.cli else None, Path(tmp))
