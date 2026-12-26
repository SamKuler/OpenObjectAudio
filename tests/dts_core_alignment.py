# SPDX-License-Identifier: Apache-2.0
"""Physical ExSS intervals with different Core, residual and mix update periods."""
import argparse
from pathlib import Path
from struct import iter_unpack
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from fixtures.dts_embedded import aligned_units, alignment_parts, asset, joined_core, low_rate_core, multiplex, split
from fixtures.dts_mix import Direct, core_range, mix_au


def single(parts):
    return tuple(multiplex((part,), order=(0,), masks=(1,), links=(0,), static=not i)
                 for i, part in enumerate(parts))


def mix(primary, secondary, channels):
    layout = {2: 2, 8: 0x84b}[channels]
    return tuple(mix_au(pair, (None, Direct((61, 49, 0, 55)[i % 4])), order=(i % 2, 1 - i % 2),
                        layouts=(layout,), channels=(channels, 2))
                 for i, pair in enumerate(zip(primary, secondary)))


class Alignment(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.cores = hd(cls.root / 'core-varying.dts', repeat=3).samples[:8]
        cls.hra = hd(cls.root / 'xxch-5.dts', repeat=3).samples[:8]

    def ma(self, hz, shift=0):
        # The XLL bits stay fixed. Vary only Core amplitudes across the
        # subframes of the long Core before attaching each XLL payload.
        name = 'stereo' if hz == 48000 else str(hz)
        units = hd(self.root / f'ma-{name}.dts', repeat=3).samples
        cores = self.cores[shift:] + self.cores[:shift]
        return tuple(c + au[len(c):] for c, au in zip(cores, units))

    def decode(self, units, mode, preroll=0, reject=False):
        src, dst = self.root / 'input.dts', self.root / 'samples.f32'
        src.write_bytes(b''.join(units))
        opts = ['--presentation', '0'] if mode == 'mix' else []
        if preroll:
            opts += ['--preroll', str(preroll)]
        p = subprocess.run([args.streams, 'decode', 'dts-' + mode, src, dst, *opts],
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, int(reject), p.stderr)
        if reject:
            self.assertFalse(dst.exists())
            return
        info, = rows(p.stdout)
        data = dst.read_bytes()
        dst.unlink()
        self.assertEqual(info['access_units'], len(units) - preroll)
        self.assertEqual(len(data), info['channels'] * info['frames'] * 4)
        return info, data

    def compare(self, mode, original, fragmented, period):
        expected, reference = self.decode(original, mode)
        report, actual = self.decode(fragmented, mode)
        for key in ('frames', 'sample_rate', 'speakers', 'fallback_units', 'exss_xll', 'exss_drc'):
            self.assertEqual(report.get(key), expected.get(key), key)
        self.assertEqual(report['exss_core_max_aus'], period)
        self.assertTrue(actual == reference, 'PCM differs from independent 512-sample Core frames')
        for skip in (period - 1, period):
            if skip < len(fragmented):
                primed, after = self.decode(fragmented, mode, preroll=skip)
                self.assertEqual(primed['fallback_units'], 0)
                if mode == 'mix':
                    self.assertEqual(primed['exss_xll']['core_mask'], 0)
                self.assertTrue(after == reference[skip * len(reference) // len(fragmented):])
        return report, actual

    def test_residual(self):
        for hz, period in ((48000, 2), (96000, 4), (192000, 8)):
            with self.subTest(rate=hz, period=period):
                ma = self.ma(hz)
                units = single(alignment_parts(ma, period, rate=hz))
                info, pcm = self.compare('xll-core', ma, units, period)
                length = 512 * hz // 48000
                self.assertEqual((info['sample_rate'], info['frames']), (hz, len(ma) * length))
                # Only AUs containing a residual should change when the
                # Core reference is shifted by one physical interval.
                _, changed = self.decode(self.ma(hz, 1), 'xll-core')
                changed_at = [i for i in range(len(ma))
                              if clip(pcm, i * length, (i + 1) * length, 2) !=
                              clip(changed, i * length, (i + 1) * length, 2)]
                self.assertEqual(changed_at, [2, 6] if hz == 48000 else [1, 4, 7])

    def test_xll_prefetch(self):
        # The sync word of a residual frame arrives at the end of the
        # preceding Core group. Only interval zero needs the lossy bed.
        ma = self.ma(48000)
        plain = single(alignment_parts(ma, 1, buffered=True))
        split = single(alignment_parts(ma, 2, buffered=True))
        report, _ = self.compare('xll-core', plain, split, 2)
        self.assertEqual(report['fallback_units'], 1)

        # An incompatible rate or layout requires one priming AU inside
        # the Core window. It still contributes to the residual reference.
        wider = hd(self.root / 'd4-history.dts').samples
        for ma, channels, hz in ((self.ma(192000), 2, 192000), (wider, 8, 48000)):
            with self.subTest(rate=hz, channels=channels):
                split = single(alignment_parts(ma, 4, channels=channels, rate=hz, buffered=True))
                self.decode(split, 'xll-core', reject=True)
                _, reference = self.decode(ma, 'xll-core', preroll=1)
                _, after = self.decode(split, 'xll-core', preroll=1)
                self.assertTrue(after == reference)

    def test_recovery_counts_physical_intervals(self):
        cores, extras = zip(*(split(au) for au in self.ma(48000)[:4]))
        coded = joined_core(cores)
        size = len(coded) // 4
        parts = [asset(coded[i * size:(i + 1) * size], kind=21, static=i == 0, extra=extra,
                       distance=4, sync=i == 0, delay=2) for i, extra in enumerate(extras)]
        for n in (0, 1, 2):
            report, _ = self.decode(single(parts), 'xll-core', preroll=n)
            self.assertEqual(report['fallback_units'], 2 - n)

    def test_quarter_clock_residual(self):
        # The first XLL sync and first four Core bytes share AU 0.
        # The first residual is due halfway through a 256-sample Core group.
        for rate, clock in ((8000, 0), (12000, 2)):
            xll = (self.root / f'ma-{rate}.xll').read_bytes()
            for distance in (2, 4, 8):
                with self.subTest(rate=rate, distance=distance):
                    original = tuple(low_rate_core(c, rate) for c in self.cores[:distance // 2])
                    _, raw = self.decode(original, 'core')
                    coded = joined_core(original)
                    cuts = [0, 4, *(len(coded) * i // distance for i in range(2, distance + 1))]
                    packets = []
                    for i, (start, end) in enumerate(zip(cuts, cuts[1:])):
                        payload = xll[:4] if i == 0 else xll[4:] if i == 1 else xll
                        part = asset(coded[start:end], kind=21, rate=rate, extra=payload, delay=int(i == 0),
                                     offset=None if i == 1 else 0, distance=distance, sync=not i, static=not i)
                        packets.append(multiplex((part,), order=(0,), masks=(1,), links=(0,),
                                                 clock=clock, static=not i))
                    info, pcm = self.decode(packets, 'xll-core')
                    self.assertEqual((info['sample_rate'], info['frames'], info['fallback_units']),
                                     (rate, 128 * distance, 1))
                    self.assertEqual(len(pcm), len(raw))
                    self.assertEqual(pcm[:128 * 8], raw[:128 * 8])
                    decoded = iter_unpack('<2f', pcm[128 * 8:])
                    reference = iter_unpack('<2f', raw[128 * 8:])
                    for i, ((left, right), (base, _)) in enumerate(zip(decoded, reference)):
                        sign = -1 if i % 2 else 1
                        self.assertEqual(left * 2**23, base * 2**23 + sign * (1301 + i % 128))
                        self.assertEqual(right * 2**23, sign * (2602 + i % 128))
                    primed, suffix = self.decode(packets, 'xll-core', preroll=1)
                    self.assertEqual(primed['fallback_units'], 0)
                    self.assertEqual(suffix, pcm[128 * 8:])
                    self.decode(packets[:-1], 'xll-core', reject=True)

    def test_xxch(self):
        # Each rear pair has its own downmix scale. Its LFE reference
        # comes from the matching subframes in the 5.1 Core.
        units = single(alignment_parts(self.hra, 4, kind=20, channels=8))
        report, pcm = self.compare('hra', self.hra, units, 4)
        self.assertEqual(report['channels'], 8)
        for role in ('LFE', 'Lsr', 'Rsr'):
            index = report['speakers'].index(role)
            self.assertTrue(any(frame[index] for frame in iter_unpack('<8f', pcm)))

    def test_fixed_heights(self):
        ordinary = hd(self.root / 'fixed.dts').samples
        # Independent and residual beds alternate in the same Core window.
        units = (ordinary[0], (self.root / 'residual.dts').read_bytes(), *ordinary[1:]) * 2
        _, pcm = self.decode(units, 'fixed-heights')
        self.assertNotEqual(clip(pcm, 0, 512, 12), clip(pcm, 512, 1024, 12))
        for i in range(8, 12):
            self.assertTrue(any(frame[i] for frame in iter_unpack('<12f', pcm)))
        for period in (2, 4, 8):
            with self.subTest(distance=period):
                report, _ = self.compare('fixed-heights', units, aligned_units(units, period), period)
                self.assertEqual((report['channels'], report['height_units']), (12, 8))
        # AU 1 needs both the prefix sent in AU 0 and the filters primed by its Core.
        delayed = aligned_units(units, 4, buffered=True)
        self.decode(delayed, 'fixed-heights', reject=True)
        info, after = self.decode(delayed, 'fixed-heights', preroll=1)
        self.assertEqual(info['height_units'], 7)
        self.assertTrue(after == clip(pcm, 512, 4096, 12))

    def test_mixed_periods(self):
        # Gain and wire order change every AU. The delayed XLL uses an
        # independent Core, with twice as many syncs as the 7.1 asset.
        for channels in (2, 8):
            with self.subTest(channels=channels):
                def sequence(a, b):
                    if channels == 8:
                        primary = alignment_parts(self.hra, a, kind=20, channels=8, mix=True)
                    else:
                        ranged = [core_range(c, (103 + i, 139 - i)) for i, c in enumerate(self.cores)]
                        primary = alignment_parts(ranged, a, kind=19, mix=True)
                    secondary = alignment_parts(self.ma(48000, 1), b, buffered=True, mix=True)
                    return mix(primary, secondary, channels)

                report, _ = self.compare('mix', sequence(1, 1), sequence(4, 2), 4)
                self.assertEqual(report['exss_xll']['core_mask'], 2)
                self.assertEqual(report['exss_drc']['asset_mask'], int(channels == 2))

    def test_variable_periods(self):
        # The 2+4 and 4+2 coding windows close together at six intervals.
        def parts(source, distance, kind):
            return alignment_parts(source, distance, kind=kind, mix=True)

        ma = self.ma(48000, 1)[:6]
        a = parts(self.cores[:2], 2, 19) + parts(self.cores[2:6], 4, 19)
        b = parts(ma[:4], 4, 21) + parts(ma[4:], 2, 21)
        ordinary = mix(parts(self.cores[:6], 1, 19), parts(ma, 1, 21), 2)
        self.compare('mix', ordinary, mix(a, b, 2), 6)

        # One asset changes period while its peer has eight AUs in flight.
        # The first common boundary would lie beyond the eight-AU limit.
        a = parts(self.cores, 8, 19) + parts(self.cores[:2], 2, 19)
        b = parts(ma[:2], 2, 21) + parts(self.ma(48000, 1), 8, 21)
        self.decode(mix(a, b, 2), 'mix', reject=True)

    def test_separate_primary(self):
        # The primary is stored before ExSS. Asset 1 carries a distinct
        # Core reference for its residuals, even when the first AU is primed.
        def sequence(period):
            parts = alignment_parts(self.ma(48000, 1), period, buffered=True, mix=True)
            return tuple(c + mix_au((c, p), (None, Direct(49)), order=(1,), masks=(3,))
                         for c, p in zip(self.cores, parts))

        self.compare('mix', sequence(1), sequence(4), 4)

    def test_damaged_group(self):
        for mode, parts in [('xll-core', alignment_parts(self.ma(48000), 4)),
                            ('hra', alignment_parts(self.hra, 4, kind=20, channels=8))]:
            with self.subTest(mode=mode):
                valid = single(parts)
                self.decode(valid[:-1], mode, reject=True)
                # Damage only the first extension's audio parameters.
                # Both fixtures have 32 bytes of headers after the Core
                # sync, so the directory and component probes still pass.
                descriptor, payload = parts[0]
                damaged = bytearray(payload)
                damaged[4 + 32] ^= 0xff
                self.decode(single(((descriptor, bytes(damaged)), *parts[1:])), mode, reject=True)
        a = alignment_parts(self.cores, 4, kind=19, mix=True)
        b = alignment_parts(self.ma(48000), 2, mix=True)
        # Only the secondary repeats its sync while it owes a continuation.
        self.decode(mix(a, (b[0], *b[2:], b[-1]), 2), 'mix', reject=True)

    def test_seek(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        schedule = self.root / 'ranges.txt'
        dest = self.root / 'out.wav'
        ma = self.ma(192000)
        xxch = single(alignment_parts(self.hra, 4, kind=20, channels=8))
        mixed = mix(alignment_parts(self.cores, 2, kind=19, mix=True),
                    alignment_parts(self.ma(48000, 1), 4, mix=True), 2)
        for mode, units in [('xll-core', single(alignment_parts(ma, 4, rate=192000))),
                            ('hra', xxch), ('mix', mixed)]:
            with self.subTest(mode=mode):
                report, pcm = self.decode(units, mode)
                channels = report['channels']
                end = report['frames']
                cuts = ((end - 12, 12), (end // 2 - 7, 35), (0, 11), (end // 2 - 7, 35))
                schedule.write_text(''.join(f'{start} {n}\n' for start, n in cuts), encoding='ascii')
                opts = ['--presentation', '0'] if mode == 'mix' else []
                p = subprocess.run([args.cli, 'render', self.root / 'input.dts', '--dts-native-' + mode, *opts,
                                    '--target', '7.1' if channels == 8 else '2.0', '--ranges', schedule,
                                    '--interval', '256', '--overwrite', '-o', dest], capture_output=True, text=True)
                self.assertEqual(p.returncode, 0, p.stderr)
                want = b''.join(clip(pcm, a, a + n, channels) for a, n in cuts)
                self.assertTrue(wav_payload(dest) == want, 'random access differs from linear decoding')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args = parser.parse_args()
    unittest.main(argv=['dts_core_alignment'])
