# SPDX-License-Identifier: Apache-2.0
"""Independent DTS Core, MA and fixed-height carriers, then a local mixed-rate ExSS directory.

Build the two Rust libraries as in docs/formats/dts.md, with harlettizer
14894ce38e7c2229b3f88ec92ef608c82f1ab942 and tests/fixtures/dts_reference_clock.rs.
Run python3 -B tests/dts_reference_clock.py build/ooa vectors --library build/libooa.dylib
"""
import argparse
from array import array
from itertools import cycle, islice, permutations
import json
from pathlib import Path
from struct import Struct, iter_unpack, pack
import subprocess
import sys
import tempfile

from cli_tests import wav_payload
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip
from dts_reference import PLAYBACK_ORDER, WAV_51, WAV_714
from dts_reference_mix import Q15, TO_PLAYBACK, prefetch
from fixtures.dts_embedded import core_parts
from fixtures.dts_mix import Direct, Matrix, mix_au
from fixtures.mix_resample import resample

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_dts_pcm import BED, NAMES, OUTPUT, reference, seek


# C, L, R, LFE, rear pair, side pair mapped to stereo (Table 7-10).
STEREO = ((43, 43), (61, 0), (0, 61), (31, 16), (49, 0), (0, 49), (0, 55), (55, 0))
RATES = ((48000, 12000, 24000), (24000, 48000, 12000), (12000, 24000, 48000))


def decode(cli, root, path, mode, *options):
    out = root / 'decode.f32'
    out.unlink(missing_ok=True)
    report = subprocess.check_output([cli, 'streams', 'decode', mode, path, out, *options])
    return out.read_bytes(), json.loads(report)


def check(label, actual, expected, roles):
    if len(actual) != len(expected):
        raise AssertionError(f'{label}: {len(actual)} bytes, expected {len(expected)}')
    if actual != expected:
        offset = next(i for i, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1])
        frame, channel = divmod(offset // 4, len(roles))
        raise AssertionError(f'{label}: first difference at frame {frame}, {roles[channel]}')
    return len(actual) // 4


def carriers(cli, root, directory):
    # The external encoder reconstructs the lossy Core. The two lossless
    # layouts have pre-encode integer masters, in WAV channel order.
    signals, parts = {}, {}
    for rate in (12000, 24000):
        path = directory / f'core_{rate}.dts'
        raw = path.with_suffix('.s32le').read_bytes()
        signals[rate] = [tuple(v / 2**31 for v in row) for row in iter_unpack('<2i', raw)]
        expected = b''.join(pack('<2f', *row) for row in signals[rate])
        pcm, info = decode(cli, root, path, 'dts-core')
        if (info['sample_rate'], info['speakers']) != (rate, ['FL', 'FR']):
            raise AssertionError(info)
        print(json.dumps(dict(source=path.name, exact=check(path, pcm, expected, info['speakers']))))
        parts[rate] = [part for core in hd(path).samples for part in core_parts(core, 48000 // rate, mix=True)]

    fixed = (directory / 'fixed_714.s32le').read_bytes()
    signals[48000] = []
    for row in iter_unpack('<12i', fixed):
        bed = [v >> 8 for v in row[:8]]
        for height, corner in enumerate((0, 1, 4, 5)):
            bed[corner] += ((row[8 + height] >> 8) * 23170 + 16384) >> 15
        signals[48000].append(tuple(bed[i] / 2**23 for i in PLAYBACK_ORDER[:8]))
    folded = b''.join(pack('<8f', *row) for row in signals[48000])
    heights = reference(fixed, WAV_714, 24)
    primary = reference((directory / 'ma_51.s32le').read_bytes(), WAV_51, 24)
    plain, smooth = (directory / name for name in ('fixed_714.dts', 'fixed_714_smooth.dts'))
    for path, channels, expected in ((directory / 'ma_51.dts', 6, primary),
                                     (plain, 12, heights), (smooth, 12, heights),
                                     (plain, 8, folded), (smooth, 8, folded)):
        mode = 'dts-fixed-heights' if channels == 12 else 'dts-xll-core'
        pcm, info = decode(cli, root, path, mode)
        if (info['sample_rate'], info['speakers'], info['fallback_units'], info['height_units']) != (
                48000, list(OUTPUT[channels]), 0, 24 if channels == 12 else 0):
            raise AssertionError(info)
        print(json.dumps(dict(source=path.name, mode=mode, exact=check(path, pcm, expected, OUTPUT[channels]),
                              seek=seek(cli, root, path, expected, channels))))
    # Recover the timing of the encoder's prefetch from its plain and
    # smoothed streams. Only the directory and Core framing are local.
    parts[48000], _ = prefetch(hd(plain).samples, hd(smooth).samples)
    return parts, signals


def scale(rate, au):
    # The two stereo sources reach each gain in different AUs.
    return (61, 49, 55)[(au + rate // 12000) % 3]


def programme(parts, rates):
    channels = tuple(8 if rate == 48000 else 2 for rate in rates)
    order = cycle(permutations(range(3)))
    for i, row in enumerate(zip(*(parts[rate] for rate in rates))):
        controls = (None, *(Matrix(61, STEREO) if rate == 48000 else Direct(scale(rate, i), secondary=False)
                            for rate in rates[1:]))
        yield mix_au(row, controls, channels=channels, order=next(order), masks=(7,),
                     layouts=(0x84b if channels[0] == 8 else 2,), rates=rates)


def mixed_pcm(signals, rates):
    # Convolve the entire programme independently of AU groups. Each
    # converter and mix stage stores float32 PCM before the next stage.
    output = rates[0]
    ticks = 512 * output // 48000
    main = signals[output]
    for rate in rates[1:]:
        extra = resample(signals[rate], rate, output)
        result = []
        for n, (row, voice) in enumerate(zip(main, extra)):
            values = list(row)
            if rate == 48000:
                for source, slot in zip(array('f', voice), TO_PLAYBACK):
                    for channel, code in enumerate(STEREO[slot]):
                        values[channel] += source * Q15[code] / 32768
            else:
                au, i = divmod(n, ticks)
                a, b = Q15[scale(rate, max(0, au - 1))], Q15[scale(rate, au)]
                gain = ((ticks - i) * a + i * b + ticks // 2) // ticks
                for channel, source in enumerate(array('f', voice)):
                    values[channel] += source * gain / 32768
            result.append(array('f', values))
        main = result
    frame = Struct(f'<{len(main[0])}f')
    return b''.join(frame.pack(*row) for row in main)


def seek_mix(cli, root, path, rate, expected, roles):
    ticks = 512 * rate // 48000
    # Jump into a continuation, cross the burst onset and revisit the tail.
    cuts = [(23 * ticks, ticks), (11 * ticks - 7, 2 * ticks + 15), (0, 17), (23 * ticks, ticks)]
    schedule, wave = root / 'ranges.txt', root / 'mix.wav'
    schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
    layout = '7.1' if len(roles) == 8 else '2.0'
    subprocess.run([cli, 'render', path, '--dts-native-mix', '--presentation', '0', '--target', layout,
                    '--ranges', schedule, '--interval', '512', '--overwrite', '-o', wave], check=True)
    header, segment, *rows = map(json.loads, wave.with_suffix('.wav.jsonl').read_text().splitlines())
    if (header['sample_rate'] != rate or not rows[0]['checkpoint_frame']
            or [s['name'] for s in segment['speakers']] != [NAMES[r] for r in roles]):
        raise AssertionError((header, segment, rows))
    selected = b''.join(clip(expected, a, a + n, len(roles)) for a, n in cuts)
    return check(f'seek {rate}', wav_payload(wave), selected, roles)


def verify(cli, directory, library, root):
    parts, signals = carriers(cli, root, directory)
    path = root / 'mix.dts'
    with library.dts_reader(presentation='native_exss_mix_v1', exss_presentation=0,
                            exss_mix_resample=True, input_mode='access_unit') as reader:
        for epoch, rates in enumerate(RATES, 1):
            rate = rates[0]
            roles = BED if rate == 48000 else ('FL', 'FR')
            ticks = 512 * rate // 48000
            units = tuple(programme(parts, rates))
            path.write_bytes(b''.join(units))
            expected = mixed_pcm(signals, rates)
            counts = {}
            for skip in (0, 13):
                pcm, info = decode(cli, root, path, 'dts-mix', '--presentation', '0', '--preroll', str(skip))
                if (info['sample_rate'], info['speakers'], info['frames'], info['exss_core_max_aus'],
                        info['exss_mix_lookahead_samples'], info['exss_xll']['asset_mask']) != (
                        rate, list(roles), (24 - skip) * ticks, 4, 40 * rate // 12000, 1 << rates.index(48000)):
                    raise AssertionError(info)
                suffix = expected[skip * ticks * len(roles) * 4:]
                counts['preroll' if skip else 'full'] = check(f'{rate} Hz, {skip} AU', pcm, suffix, roles)
            counts['seek'] = seek_mix(cli, root, path, rate, expected, roles)
            # Leave one group in the resampler and one partial Core from
            # another clock before resetting to the next programme.
            reader.reset()
            previous = RATES[epoch - 2]
            for unit in islice(programme(parts, previous), 5):
                if reader.push(unit) != (len(unit), None):
                    raise AssertionError('unexpected frame before resampler lookahead')
            reader.reset(epoch=epoch)
            frame = Struct(f'<{len(roles)}f')
            actual = bytearray()
            for block in reader.decode(units):
                with block:
                    info = block.info()
                    if (info.epoch, info.sample_rate, info.start_sample) != (epoch, rate, len(actual) // frame.size):
                        raise AssertionError(f'wrong output clock after reset at epoch {epoch}')
                    actual.extend(b''.join(frame.pack(*row) for row in zip(*block.copy().planes)))
            counts['reset'] = check(f'reset {rate}', actual, expected, roles)
            print(json.dumps(dict(mix_rates=rates, speakers=roles, exact=counts)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('vectors', type=Path)
    parser.add_argument('--library', required=True, type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
    import ooa

    with tempfile.TemporaryDirectory() as tmp:
        verify(args.cli.resolve(), args.vectors, ooa.Library(args.library), Path(tmp))
