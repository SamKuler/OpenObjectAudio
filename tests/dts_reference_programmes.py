# SPDX-License-Identifier: Apache-2.0
"""Cold reads and indexed seeks in harlettizer 14894ce single- and two-programme streams."""
import argparse
import json
from pathlib import Path
from struct import Struct, iter_unpack
import subprocess
import tempfile

from cli_tests import wav_payload
from dts_mp4_cli import clip
from dts_reference import WAV_51, WAV_714
from dts_reference_clock import OUTPUT, check, decode, reference


def core(ffmpeg, stream, units):
    # Decode only the original Core, with its own ADPCM and synthesis histories.
    raw = subprocess.check_output([ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-flags', '+bitexact',
                                   '-core_only', '1', '-f', 'dts', '-i', 'pipe:0', '-f', 's32le', 'pipe:1'],
                                  input=stream)
    if len(raw) != units * 512 * 6 * 4:
        raise AssertionError('incomplete Core reference')
    return list(iter_unpack('<6i', raw))


def cold_suffix(master, warm, cold, begin, first):
    # The first XLL frame is independent. On every later frame this
    # encoder uses all six Core channels, with a Q16 inverse scale of 92682.
    def inverse(s32):
        return max(-8388608, min(8388607, ((s32 >> 8) * 92682 + 32768) >> 16))

    result = bytearray(master[first * 512 * 12 * 4:])
    primary = Struct('<6f')
    changed = span = 0
    for i, row in enumerate(cold[(first - begin) * 512:]):
        earlier = warm[first * 512 + i]
        if row == earlier:
            continue
        delta = [inverse(c) - inverse(w) for c, w in zip(row, earlier)]
        offset = i * 12 * 4
        values = primary.unpack_from(result, offset)
        primary.pack_into(result, offset, *(v + d / 2**23 for v, d in zip(values, delta)))
        changed += sum(d != 0 for d in delta)
        if any(delta):
            span = i // 512 + 1
    return result, changed, span


def ranges(cli, root, path, profile, selection, skip, expected, channels):
    length = len(expected) // (4 * channels)
    cuts = [(length - 23, 23), (0, 57), (length // 2 - 11, 57), (0, 57)]
    schedule, wave = root / 'cuts.tsv', root / 'seek.wav'
    schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
    start = ['--dts-start-at-xll'] if channels == 12 else []
    target = '7.1.4' if channels == 12 else '5.1'
    subprocess.run([cli, 'render', path, '--dts-native-' + profile, *selection, *start, '--target', target,
                    '--ranges', schedule, '--interval', '512', '--overwrite', '-o', wave], check=True,
                   stdout=subprocess.DEVNULL)
    header, _, *report = map(json.loads, wave.with_suffix('.wav.jsonl').read_text().splitlines())
    if (header['decoded_samples'] != length or header.get('xll_preroll_aus', 0) != skip
            or header.get('xll_preroll_samples', 0) != skip * 512
            or (length > 512 and not report[0]['checkpoint_frame'])):
        raise AssertionError((header, report))
    wanted = b''.join(clip(expected, a, a + n, channels) for a, n in cuts)
    return check(profile, wav_payload(wave), wanted, OUTPUT[channels])


def verify(cli, directory, ffmpeg, root):
    # Byte offsets and sync deadlines come from the external ExSS writer.
    index = (directory / 'programmes.txt').read_text().splitlines()
    fixed, independent, paired, due = zip(*(map(int, line.split()) for line in index))
    streams = [(directory / f'{name}.dts').read_bytes()
               for name in ('fixed_714_smooth', 'independent', 'programmes')]
    if len(index) != 24 or -1 not in due or not any(v > i for i, v in enumerate(due)):
        raise AssertionError('missing smoothed XLL sync and continuation data')
    warm = core(ffmpeg, streams[0], len(index))
    master = reference((directory / 'fixed_714.s32le').read_bytes(), WAV_714, len(index))
    alternate = reference((directory / 'ma_51.s32le').read_bytes(), WAV_51, len(index))
    source = root / 'suffix.dts'
    exact = indexed = changed = span = starts = 0
    for begin in range(len(index)):
        first = next((v for v in due[begin:] if v >= 0), None)
        if first is not None:
            cold = core(ffmpeg, streams[0][fixed[begin]:], len(index) - begin) if begin else warm
            primary, count, tail = cold_suffix(master, warm, cold, begin, first)
            changed += count
            span = max(span, tail)
        # Programme numbers intentionally differ from the asset IDs.
        for data, at, profile, programme in ((streams[0], fixed, 'fixed-heights', None),
                                             (streams[1], independent, 'xll-core', None),
                                             (streams[2], paired, 'fixed-heights', 1),
                                             (streams[2], paired, 'xll', 0)):
            source.write_bytes(data[at[begin]:])
            options = [] if programme is None else ['--presentation', str(programme)]
            if profile == 'fixed-heights':
                if first is None:
                    # The last continuation has no later sync. The other
                    # programme in this AU must still be independently playable.
                    out = root / 'unavailable.wav'
                    result = subprocess.run([cli, 'render', source, '--dts-native-fixed-heights', *options,
                                             '--dts-start-at-xll', '--target', '7.1.4', '-o', out],
                                            capture_output=True)
                    if result.returncode != 1 or out.exists():
                        raise AssertionError('unavailable fixed-height interval was exported')
                    continue
                channels, skip, expected = 12, first - begin, primary
            else:
                channels, skip, expected = 6, 0, alternate[begin * 512 * 6 * 4:]
            actual, info = decode(cli, root, source, 'dts-' + profile, *options, '--preroll', str(skip))
            if (info['sample_rate'] != 48000 or info['speakers'] != list(OUTPUT[channels])
                    or info['fallback_units'] or info.get('preroll_units', 0) != skip
                    or (options and (info['presentation'], info['asset_index']) != (programme, 1 - programme))):
                raise AssertionError(info)
            exact += check(f'{profile} start {begin}', actual, expected, OUTPUT[channels])
            indexed += ranges(cli, root, source, profile, options, skip, expected, channels)
            starts += 1
    if span < 2:
        raise AssertionError('no Core prediction history beyond the first AU')
    print(json.dumps(dict(starts=starts, samples=exact, range_samples=indexed,
                          changed=changed, longest_cold_tail=span)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('vectors', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        verify(args.cli.resolve(), args.vectors, args.ffmpeg, Path(tmp))
