# SPDX-License-Identifier: Apache-2.0
"""DTS-HD XLL Lo/Ro matrices and replacement groups in scheduled ExSS assets.

StandaloneMatrices needs only the default build. MixSets needs native DTS
HRA tables, because it decodes through the ExSS mixer.
"""
import argparse
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload
from dts_hd_mp4_cli import hd
from dts_mp4_cli import rows
from dts_standalone_xll_cli import standalone
from fixtures.dts_mix import Direct, mix_au, xll_parts


def ramp(channel, t):
    # Signed ramp per coded channel, rebuilt here, not read from the decoder.
    value = (channel + 1) * 1301 + t
    return -value if t % 2 else value


def replacement_bed(au, i, core=None):
    # Each physical channel has a distinct ramp. Only the second C
    # version can be a residual. The last two AUs split four low bits.
    t = 1000 * au + i
    centre = ramp(4 if au in (1, 2) else 3, t)
    if core is not None and au in (1, 2):
        quantum = 16 if au == 2 else 1
        centre += (core[512 * au + i] + quantum // 2) // quantum * quantum
    return ramp(0, t), ramp(1, t), centre, *(ramp(ch, t) for ch in (2, 7, 8, 5, 6))


def check_loro(test, path, bits, residual=False):
    # Reconstruct the inputs from the fixture recipe. Only the MA case
    # needs a Core reference, decoded separately at its original precision.
    scale = 1 << (bits - 1)
    dst = path.with_suffix('.f32')
    if residual:
        subprocess.run([args.streams, 'decode', 'dts-core', path, dst], check=True, capture_output=True)
        reference = [int(fc * scale) for _, _, fc, *_ in iter_unpack('<6f', dst.read_bytes())]
        dst.unlink()
        test.assertTrue(any(reference))
    expected = bytearray()
    for au in range(4):
        for i in range(512):
            c, l, r, ls, rs, sub = (ramp(ch, au * 1000 + i) if i >= 96 or i // 16 == ch else 0
                                     for ch in range(6))
            if residual:
                c += reference[512 * au + i]
            # D.11 equal-power, -6 dB and unity. Round on each input.
            left_fx = (-23170 * ls + 16384) // 32768 + (16423 * sub + 16384) // 32768
            right_fx = (23170 * rs + 16384) // 32768 - sub
            if au == 1:
                left_fx, right_fx = right_fx, left_fx
            left = l + (23170 * c + 16384) // 32768 + left_fx
            right = r + (-23170 * c + 16384) // 32768 + right_fx
            if au == 3:
                left, right = right, left
            expected.extend(pack('<2f', left / scale, right / scale))
    mode = 'dts-xll-core-loro' if residual else 'dts-xll-loro'
    command = [args.streams, 'decode', mode, path, dst, '--presentation', '0']
    report, = rows(subprocess.check_output(command, text=True))
    test.assertEqual((report['backend_profile'], report['frames'], report['speakers'], report['fallback_units']),
                     ('native_xll_core_loro' if residual else 'native_xll_loro', 2048, ['FL', 'FR'], 0))
    test.assertTrue(dst.read_bytes() == expected)
    dst.unlink()
    subprocess.run([*command, '--preroll', '1'], check=True, capture_output=True)
    test.assertTrue(dst.read_bytes() == expected[512 * 8:])
    if args.ffmpeg:
        external = subprocess.check_output([args.ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-flags', '+bitexact',
                                            '-downmix', 'stereo', '-f', 'dts', '-i', path, '-f', 'f32le', 'pipe:1'])
        test.assertEqual(len(external), len(expected))
        # The last matrix sends FL and FR across the stereo pair.
        test.assertTrue(external[:3 * 512 * 8] == expected[:3 * 512 * 8])
        difference = sum(x != y for x, y in zip(iter_unpack('<f', external), iter_unpack('<f', expected)))
        print(f'{path.name} swapped front pair: {difference}/1024 samples differ from FFmpeg')


class StandaloneMatrices(unittest.TestCase):
    def test_replacement_loro(self):
        # A B B A changes the C polarity independently of the right
        # surround tap. The tap also changes the short matrix interpretation.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)
            path, dst = root / 'xll-replacement-loro.dts', root / 'out.f32'
            subprocess.run([args.streams, 'decode', 'dts-xll-loro', path, dst], check=True, capture_output=True)
            expected = bytearray()
            for au in range(4):
                for i in range(512):
                    l, r, c, sub, ls, rs, lr, rr = replacement_bed(au, i)
                    if au in (1, 2):
                        c = -c
                    lo = l + (16423 * sub + 16384) // 32768 + (23170 * c + 16384) // 32768 + lr + rs
                    ro = r - sub + (-23170 * c + 16384) // 32768 + rr
                    ro += ((16423 if au % 2 else -23170) * ls + 16384) // 32768
                    expected.extend(pack('<2f', lo / (1 << 23), ro / (1 << 23)))
            self.assertTrue(dst.read_bytes() == expected)

    def test_loro(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True, stdout=subprocess.DEVNULL)
            for bits in (16, 24):
                check_loro(self, root / f'xll-loro-{bits}.dts', bits)
            # The matrix is missing from the first due frame. Even the
            # initially scheduled silence must be removed from disk.
            dst = root / 'partial.f32'
            result = subprocess.run([args.streams, 'decode', 'dts-xll-loro', root / 'xll-delay.dts', dst],
                                    capture_output=True)
            self.assertEqual(result.returncode, 1)
            self.assertFalse(dst.exists())

    def test_primary_loro(self):
        # With two physical C inputs either the fixed set or the
        # selected C carries the matrix. Rebuild the signed sums.
        def reference(selected):
            expected = bytearray()
            for au, centre in enumerate((2, 6, 6, 2)):
                for i in range(512):
                    l, r, c, ls, rs, sub = (ramp(ch, 1000 * au + i) * scale for ch, scale in
                                             zip((0, 1, centre, 3, 4, 5), (1, 1, 16, 256, 256, 256)))
                    if selected and centre == 6:
                        c = -c
                    left = l + (23170 * c + 16384) // 32768 + (-23170 * ls + 16384) // 32768
                    left += (16423 * sub + 16384) // 32768
                    right = r + (-23170 * c + 16384) // 32768 + (23170 * rs + 16384) // 32768 - sub
                    expected.extend(pack('<2f', left / (1 << 23), right / (1 << 23)))
            return expected

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)
            fixed, selected = reference(False), reference(True)
            for name, expected, delay in (('xll-primary-loro.dts', fixed, 0), ('xll-physical-loro.dts', fixed, 0),
                                          ('xll-selected-loro.dts', selected, 0),
                                          ('xll-selected-loro-split.dts', selected, 1)):
                path = root / name
                with self.subTest(stream=path.name):
                    dst = path.with_suffix('.f32')
                    command = [args.streams, 'decode', 'dts-xll-loro', path, dst]
                    report, = rows(subprocess.check_output(command, text=True))
                    self.assertEqual((report['backend_profile'], report['frames'], report['fallback_units'],
                                      report['xll_muted_units']), ('native_xll_loro', 2048 + 512 * delay, 0, delay))
                    self.assertTrue(dst.read_bytes() == bytes(delay * 512 * 8) + expected)
                    dst.unlink()
                    subprocess.run([*command, '--preroll', '1'], check=True, capture_output=True)
                    self.assertTrue(dst.read_bytes() == expected[(1 - delay) * 512 * 8:])

    # A codes C as channel 2, B as channel 6. The 48 kHz compatibility
    # stream embeds rows in both versions. In the 192 kHz stream only
    # the fixed surround set is folded into the primary L/R pair.
    def test_selected_matrix(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True, stdout=subprocess.DEVNULL)
            self.check_versions(root / 'xll-alternate-matrices.dts', 512, [2, 2, 4])
            # The fixed surround fold precedes the two C versions on the
            # last two AUs. Physical inactive masks move with the sets.
            self.check_versions(root / 'xll-alternate-192.dts', 2048, [2, 4, 8])

    def check_versions(self, path, samples, inactive):
        directory = rows(subprocess.check_output([args.streams, 'inspect', 'dts', path], text=True))
        sets = [(a.get('xll_channel_sets'), a.get('xll_inactive_sets'))
                for row in directory for a in row['assets']]
        # AU 0 announces one AU of delay. AU 1 completes frame A.
        self.assertEqual(sets, [(None, None)] * 2 + [(4, mask) for mask in inactive])
        if samples == 2048:
            for row in directory[2:]:
                xll = row['assets'][0]
                self.assertEqual((xll['xll_bands'], xll['xll_band_rate'], xll['xll_speaker_mask']),
                                 (2, 96000, 0x3f))
        # FL FR FC LFE Ls Rs. Coded L R are 24-bit, the surround set is
        # 16-bit, so it gains 8 bits on the 24-bit output scale.
        expected = bytearray(samples * 6 * 4)
        for au, centre in enumerate((2, 6, 6, 2), 1):
            for i in range(samples):
                sign = -1 if i & (2 if samples == 2048 else 1) else 1
                frame = ((channel + 1) * 1301 + 1000 * au + i for channel in (0, 1, centre, 5, 3, 4))
                expected.extend(pack('<6f', *(sign * x * scale / (1 << 23)
                                               for x, scale in zip(frame, (1, 1, 16, 256, 256, 256)))))
        dst = path.with_suffix('.f32')
        command = [args.streams, 'decode', 'dts-xll', path, dst]
        report, = rows(subprocess.check_output(command, text=True))
        self.assertEqual((report['access_units'], report['xll_muted_units'], report['frames'],
                          report['sample_rate'], report['channels'], report['speakers']),
                         (5, 1, samples * 5, 48000 * samples // 512, 6, ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']))
        self.assertTrue(dst.read_bytes() == expected)
        dst.unlink()
        subprocess.run([*command, '--preroll', '2'], check=True, capture_output=True)
        self.assertTrue(dst.read_bytes() == expected[2 * samples * 24:])


class MixSets(unittest.TestCase):
    def test_replacement_surround_mix(self):
        # MA uses the current Core C. The independent XLL asset arrives
        # one AU early and selects the opposite centre on alternate AUs.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)
            ma = root / 'ma-replacement-loro.dts'
            src, dst = root / 'mix.dts', root / 'out.f32'
            subprocess.run([args.streams, 'decode', 'dts-core', ma, dst], check=True, capture_output=True)
            core = [int(c * (1 << 23)) for _, _, c, *_ in iter_unpack('<6f', dst.read_bytes())]
            dst.unlink()
            primary = xll_parts(hd(ma).samples, buffered=False)
            source = standalone(root / 'xll-replacement-loro.dts', 8).samples
            extra = xll_parts(source[1:] + source[:1], kind=17)
            src.write_bytes(b''.join(mix_au(pair, (None, Direct(61)), channels=(8, 8),
                                            layouts=(0x84b,), order=(i % 2, 1 - i % 2))
                                     for i, pair in enumerate(zip(primary, extra))))
            command = [args.streams, 'decode', 'dts-mix', src, dst, '--presentation', '0']
            report, = rows(subprocess.check_output(command, text=True))
            self.assertEqual((report['asset_mask'], report['frames'], report['exss_xll']['muted_mask']),
                             (3, 2048, 2))
            self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Lss', 'Rss', 'Lsr', 'Rsr'])
            expected = bytearray()
            for au in range(4):
                for i in range(512):
                    bed = replacement_bed(au, i, core)
                    if au:
                        bed = tuple(a + b for a, b in zip(bed, replacement_bed((au + 1) % 4, i)))
                    expected.extend(pack('<8f', *(x / (1 << 23) for x in bed)))
            self.assertTrue(dst.read_bytes() == expected)

    def test_loro_with_core(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True, stdout=subprocess.DEVNULL)
            check_loro(self, root / 'ma-loro.dts', 24, residual=True)

    def test_ma_core_location_change(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)

            def decode(mode, units, *options):
                src, dst = root / f'{mode}.dts', root / f'{mode}.f32'
                src.write_bytes(b''.join(units))
                command = [args.streams, 'decode', f'dts-{mode}', src, dst, *options]
                report, = rows(subprocess.check_output(command, text=True))
                data = dst.read_bytes()
                dst.unlink()
                return data, report

            # The leading AU primes XLL. The residual at AU 3 needs the
            # variable Core history and the sync sent while ID 0 was off.
            ma = hd(root / 'ma-stereo.dts').samples
            cores = hd(root / 'core-varying.dts', repeat=2).samples
            track = tuple(c + au[len(c):] for c, au in zip(cores, ma[:1] + ma))
            # Both tracks share the first compatible Core. Subsequent
            # amplitudes differ, so ID 1 cannot supply ID 0's history.
            other = cores[:1] + cores[2:]
            lossless, _ = decode('xll-core', track)
            alternate, _ = decode('core', other)
            parts = {kind: xll_parts(track, kind=kind) for kind in (14, 21)}
            masks = (5, 5, 6, 5, 5)
            # Construction 14 references the preceding Core (0x201).
            # Construction 21 carries it in the same asset as XLL (0x210).
            for start, end in ((14, 21), (21, 14)):
                for switch in (2, 3):
                    with self.subTest(start=start, switch=switch):
                        units = []
                        for i, mask in enumerate(masks):
                            kind = start if i < switch else end
                            prefix = cores[i] if kind == 14 else b''
                            packet = mix_au((parts[kind][i], other[i], cores[0]),
                                            (None, None, Direct(0, secondary=False)),
                                            order=(1, 2, 0) if i % 2 else (0, 2, 1), masks=(mask,))
                            units.append(prefix + packet)
                        pcm, report = decode('mix', units, '--presentation', '0')
                        self.assertEqual((report['frames'], report['fallback_units']), (512 * len(masks), 1))
                        for i, mask in enumerate(masks):
                            span = slice(i * 512 * 8, (i + 1) * 512 * 8)
                            reference = alternate if i == 0 or mask == 6 else lossless
                            self.assertTrue(pcm[span] == reference[span], f'PCM mismatch at AU {i}')

    def test_hierarchy_versions(self):
        # The selected C moves from outside the primary group to between
        # L and R. Its signal bypasses both columns of the surround fold.
        self.check_fold_versions('xll-hierarchy-versions.dts')

    def test_primary_parallel(self):
        # The selected primary C receives the third parallel column.
        self.check_fold_versions('xll-primary-parallel.dts')

    def test_physical_columns(self):
        # C alternates between the third and fourth columns independently
        # for each asset. Optional stereo reductions leave the full bed intact.
        for name in ('xll-physical-parallel.dts', 'xll-physical-hierarchy.dts', 'xll-occupied-mask.dts',
                     'xll-selected-loro.dts'):
            with self.subTest(name=name):
                self.check_fold_versions(name)

    def check_fold_versions(self, name):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)
            source = standalone(root / name, 6).samples
            primary = xll_parts(source, kind=17, buffered=False)
            extra = xll_parts(source[1:] + source[:1], kind=17)
            src = root / 'mix.dts'
            src.write_bytes(b''.join(mix_au(pair, (None, Direct(61)), channels=(6, 6),
                                            layouts=(15,), order=(i % 2, 1 - i % 2))
                                     for i, pair in enumerate(zip(primary, extra))))
            expected = bytearray()
            for au in range(4):
                # The second asset has a one-AU wait, then plays B, A, A.
                playing = (au, (au + 1) % 4) if au else (au,)
                for t in range(512):
                    values = [0] * 6
                    for n in playing:
                        centre = (2, 6, 6, 2)[n]
                        for c, ch in enumerate((0, 1, centre, 5, 3, 4)):
                            values[c] += ramp(ch, 1000 * n + t) * (1, 1, 16, 256, 256, 256)[c]
                    expected.extend(pack('<6f', *(x / (1 << 23) for x in values)))
            dst = root / 'mixed.f32'
            command = [args.streams, 'decode', 'dts-mix', src, dst, '--presentation', '0']
            report, = rows(subprocess.check_output(command, text=True))
            self.assertEqual((report['asset_mask'], report['frames'], report['exss_xll']['muted_mask']),
                             (3, 2048, 2))
            self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'])
            self.assertTrue(dst.read_bytes() == expected)
            dst.unlink()
            subprocess.run([*command, '--preroll', '2'], check=True, capture_output=True)
            self.assertTrue(dst.read_bytes() == expected[1024 * 24:])

    def test_selected_versions(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            subprocess.run([args.fixture, root], check=True)
            path = root / 'xll-alternates.dts'
            source = standalone(path, 2).samples
            directory = rows(subprocess.check_output([args.streams, 'inspect', 'dts', path], text=True))
            sets = [row['assets'][0] for row in directory]
            self.assertEqual([(s['xll_channel_sets'], s['xll_inactive_sets']) for s in sets],
                             [(2, 2), (2, 1), (2, 1), (2, 2)])
            # Asset 1 selects a different sequence and delivers each sync
            # one AU early. Swap physical asset order on every interval.
            primary = xll_parts(source, kind=17, buffered=False)
            extra = xll_parts(source[1:] + source[:1], kind=17)
            units = [mix_au(pair, (None, Direct(61)), order=(i % 2, 1 - i % 2))
                     for i, pair in enumerate(zip(primary, extra))]
            src, dst = root / 'program.dts', root / 'program.f32'
            src.write_bytes(b''.join(units))
            command = [args.streams, 'decode', 'dts-mix', src, dst, '--presentation', '0']
            report, = rows(subprocess.check_output(command, text=True))
            self.assertEqual((report['asset_mask'], report['frames'], report['channels']), (3, 2048, 2))
            self.assertEqual(report['exss_xll']['muted_mask'], 2)
            # A signed ramp identifies both versions of each channel. The
            # waiting asset has no contribution in the first interval.
            expected = bytearray()
            for a, b in ((0, None), (2, 2), (2, 0), (0, 0)):
                for i in range(512):
                    for c in (1, 2):
                        sample = (a + c) * 1301 + i
                        if b is not None:
                            sample += (b + c) * 1301 + i
                        expected.extend(pack('<f', (-sample if i % 2 else sample) / (1 << 23)))
            self.assertTrue(dst.read_bytes() == expected)
            dst.unlink()
            subprocess.run([*command, '--preroll', '1'], check=True, capture_output=True)
            self.assertTrue(dst.read_bytes() == expected[512 * 8:])
            if args.cli:
                schedule, out = root / 'cuts.txt', root / 'out.wav'
                cuts = ((1528, 17), (501, 39), (1022, 31))
                schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
                subprocess.run([args.cli, 'render', src, '--dts-native-mix', '--presentation', '0',
                                '--target', '2.0', '--ranges', schedule, '--interval', '256', '-o', out],
                               check=True, stdout=subprocess.DEVNULL)
                self.assertEqual(wav_payload(out), b''.join(expected[8*a:8*(a+n)] for a, n in cuts))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    parser.add_argument('--ffmpeg', help='optional independent decoder for Lo/Ro comparisons')
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
