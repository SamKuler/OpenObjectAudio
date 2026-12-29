# SPDX-License-Identifier: Apache-2.0
"""Compare native DTS selection with explicit readers and their coded clocks."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_express_presentations import programme_units, reordered
from dts_hd_file import wrap
from dts_hd_mp4_cli import hd
from dts_mp4_fixture import pcm_track
from dts_standalone_xll_cli import standalone
from fixtures.dts_embedded import aligned_units, asset, layers, multiplex, packet, split, split_core


class NativeAuto(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.caps = json.loads(subprocess.check_output([args.cli, 'capabilities']))

    def invoke(self, *cmd, status=0):
        result = subprocess.run([args.cli, *cmd], capture_output=True, text=True)
        self.assertEqual(result.returncode, status, (cmd, result.stderr))
        return [json.loads(line) for line in result.stdout.splitlines()]

    def decode(self, path, *options, mode='dts-native-auto', reject=False):
        dest = self.root / 'samples.f32le'
        rows = self.invoke('streams', 'decode', mode, path, dest, *options, status=int(reject))
        if reject:
            self.assertFalse(dest.exists())
            self.assertEqual(rows, [])
            return
        report, = rows
        data = dest.read_bytes()
        dest.unlink()
        self.assertTrue(any(data))
        self.assertEqual(len(data), report['frames'] * report['channels'] * 4)
        return report, data

    def test_default_decoder(self):
        self.assertTrue(self.caps['dts_native_auto'])
        self.assertTrue(self.caps['dts_native_auto_clone'])
        path = self.root / 'core-varying.dts'
        report, pcm = self.decode(path, mode='dts')
        if args.compat:
            self.assertEqual(report['backend_profile'], 'core')
            self.assertTrue(pcm == self.decode(path, mode='dts-bed')[1])
        else:
            self.assertFalse(self.caps['features']['dts_decode'])
            self.assertEqual(report['backend_profile'], 'native_core')
            self.assertTrue(pcm == self.decode(path, mode='dts-core')[1])

    def test_channel_beds(self):
        cases = [('core-varying', 'core'), ('xch', 'es'), ('ma-split', 'xll-core'),
                 ('xll-switch', 'xll'), ('d0-51', 'xll-core'), ('d4-mixed', 'xll-core')]
        if args.vq or args.x96 or args.hra:
            cases.append(('adpcm', 'core'))
        if args.x96 or args.hra:
            cases.append(('x96', '96-24'))
        else:
            self.decode(self.root / 'x96.dts', reject=True)
        if args.hra:
            cases.extend([('hra', 'hra'), ('xxch-3', 'hra'), ('xxch-13', 'hra')])
        if args.express:
            cases.append(('express', 'express'))
        for name, mode in cases:
            with self.subTest(name=name):
                path = self.root / (name + '.dts')
                expected, pcm = self.decode(path, mode='dts-' + mode)
                actual, selected = self.decode(path)
                self.assertTrue(selected == pcm)
                self.assertEqual(actual, expected)
                self.assertEqual(actual['height_units'], 0)

    def test_fixed_heights(self):
        path = self.root / 'fixed.dts'
        report, reference = self.decode(path, mode='dts-fixed-heights')
        self.assertEqual((report['height_units'], report['channels']), (3, 12))
        actual, decoded = self.decode(path)
        self.assertEqual(actual, report)
        self.assertTrue(decoded == reference)
        default, decoded = self.decode(path, mode='dts')
        self.assertEqual(default['backend_profile'], 'hd_ma_x' if args.compat else 'native_fixed_heights')
        self.assertTrue(decoded == reference)
        if args.compat:
            bed, folded = self.decode(path, mode='dts-bed')
            self.assertEqual((bed['height_units'], bed['channels']), (0, 8))
            self.assertTrue(folded == self.decode(path, mode='dts-xll-core')[1])

        # A raw PCM file requires a single layout. Discard the initial
        # compatible Core to start at the first complete 7.1.4 interval.
        split = self.root / 'fixed-split.dts'
        self.decode(split, reject=True)
        actual, decoded = self.decode(split, '--preroll', '1')
        self.assertEqual(actual, dict(report, height_units=2, access_units=2, frames=1024, preroll_units=1))
        self.assertTrue(decoded == reference[512 * 12 * 4:])
        if args.file:
            _, *frames, _ = self.inspect(split, '--dts-start-at-xll')
            self.assertEqual([(f['au'], f['standard_heights'], len(f['signal_ids'])) for f in frames],
                             [(1, True, 12), (2, True, 12)])

    def render(self, path, option, *extra, target='7.1.4'):
        dst = self.root / 'spatial.wav'
        self.invoke('render', path, option, '--target', target, '-o', dst, '--overwrite', *extra)
        pcm = wav_payload(dst)
        dst.unlink()
        return pcm

    def test_independent_spatial_assets(self):
        if not args.file:
            self.skipTest('requires file CLI')
        schedule = self.root / 'cuts.tsv'
        schedule.write_text('505 23\n23 61\n', encoding='ascii')
        # Strip only the Core. Keep all XLL samples and spatial payloads.
        # Deliver each reference across two packets, with a one-AU lead.
        for name, channels, points in [('fixed', 8, 0), ('d0-51', 6, 1), ('d4-mixed', 8, 5)]:
            with self.subTest(name=name):
                reference = self.root / (name + '.dts')
                frames = hd(reference).samples
                independent = self.root / 'independent.dts'
                independent.write_bytes(b''.join(
                    packet([b''], kind=17, channels=channels, extra=part, delay=1, offset=offset,
                           links=(None,), static=not i)
                    for i, (_, part, offset) in enumerate(layers((frames[0], *frames), True))))
                path = self.root / 'independent.mp4'
                contents, offsets = movie(standalone(independent, channels), fragmented=True, fragment_size=1)
                path.write_bytes(contents)
                option = '--dts-native-objects' if points else '--dts-native-fixed-heights'
                entry, = self.invoke('tracks', path)
                self.assertEqual((entry['dts_profile_option'], entry['xll_preroll_aus'], entry['channels']),
                                 (option, 1, channels if points else 12))
                start = '--dts-start-at-xll'
                _, *output, _ = self.invoke('inspect', path, option, start)
                self.assertEqual([f['source_byte'] for f in output], offsets[0][1:])
                for f in output:
                    self.assertFalse(f['compatibility_fallback'])
                    self.assertEqual(f['dts_active_ids'], list(range(points)))
                    self.assertEqual(f['standard_heights'], channels == 8)
                if not points:
                    auto = self.decode(independent, '--preroll', '1')
                    self.assertEqual(auto[0]['backend_profile'], 'native_fixed_heights')
                    self.assertTrue(auto[1] == self.decode(reference, mode='dts-fixed-heights')[1])
                else:
                    self.assertTrue(self.decode(independent, '--preroll', '1')[1] ==
                                    self.decode(reference, mode='dts-xll-core')[1])
                if self.caps['features']['scene_render']:
                    target = '5.1' if channels == 6 else '7.1.4'
                    expected = self.render(reference, option, target=target)
                    self.assertTrue(self.render(path, option, start, target=target) == expected)
                    stride = 4 * (6 if channels == 6 else 12)
                    self.assertEqual(len(expected), stride * 512 * len(frames))
                    sliced = self.render(path, option, start, '--ranges', schedule, '--interval', '512',
                                         target=target)
                    self.assertTrue(sliced == expected[505*stride:528*stride] + expected[23*stride:84*stride])

    def test_independent_object_history(self):
        if not args.file or not self.caps['features']['scene_render']:
            self.skipTest('requires file rendering')
        option = '--dts-native-objects'
        reference = self.root / 'd1-position.dts'
        first, second = [split(au)[1] for au in hd(reference).samples]
        source = self.root / 'object-programme.dts'
        select = ('--presentation', '0')
        expected = self.render(reference, option)
        # Alternating wire order leaves logical ID 0 and both position
        # ramps intact. A damaged sibling cannot affect playback.
        damaged = second[:-1] + bytes([second[-1] ^ 1])

        def encode(data):
            return asset(b'', kind=17, channels=8, extra=data)

        def unit(data, index):
            return multiplex((encode(data), encode(damaged)), order=(index, 1 - index),
                             masks=(1, 2), links=(None, None))

        units = unit(first, 0), unit(second, 1)
        mkv = self.root / 'independent.mkv'
        mkv.write_bytes(matroska_tracks([mkv_entry(8, 48000)], [(1, 0, units, 0, 'ebml', 32)]))
        entry, = self.invoke('tracks', mkv)
        primary, alternate = entry['dts_presentations']
        self.assertEqual(primary['dts_profile_option'], option)
        self.assertEqual(alternate['dts_profile_option'], '--dts-native-xll')
        self.assertTrue(alternate['dts_spatial_diagnostic'])
        self.assertTrue(self.render(mkv, option, *select) == expected)
        self.invoke('inspect', mkv, option, '--presentation', '1', status=1)
        self.assertTrue(self.render(mkv, '--dts-native-xll', '--presentation', '1', target='7.1') ==
                        self.render(reference, '--dts-native-xll-core', target='7.1'))

        # Now change the selected logical asset with the same stream ID.
        # Its first position must start from its own target, as on a cold read.
        assets = encode(first), encode(second)

        def select_id(i):
            return multiplex(assets, order=(i, 1 - i), masks=(1 << i, 2 >> i), links=(None, None))

        source.write_bytes(select_id(1))
        fresh = self.render(source, option, *select)
        self.assertTrue(fresh != expected[len(fresh):])
        source.write_bytes(select_id(0) + select_id(1))
        self.assertTrue(self.render(source, option, *select) == expected[:len(fresh)] + fresh)

    def test_grouped_heights(self):
        # AU 0 primes both a four-interval Core and the XLL sync of AU 1.
        # The residual in AU 1 needs the original Core filter history.
        units = hd(self.root / 'fixed.dts').samples
        sequence = (units[0], (self.root / 'residual.dts').read_bytes(), *units[1:])
        path = self.root / 'grouped-heights.dts'
        path.write_bytes(b''.join(sequence))
        _, reference = self.decode(path, mode='dts-fixed-heights')
        path.write_bytes(b''.join(aligned_units(sequence, 4, buffered=True)))
        self.decode(path, reject=True)
        report, decoded = self.decode(path, '--preroll', '1')
        self.assertEqual((report['height_units'], report['channels'], report['fallback_units']), (3, 12, 0))
        self.assertTrue(decoded == reference[512 * 12 * 4:])

    def test_grouped_carrier_profiles(self):
        if not args.compat:
            self.skipTest('requires compatibility selectors')
        # The two tails identify different MA carriers on the same 7.1 bed.
        # Combining their Core windows must preserve PCM and the file summary.
        pair = tuple(hd(self.root / name).samples[0] for name in ('d1.dts', 'd3.dts'))
        path = self.root / 'grouped-profiles.dts'
        for mode in ('dts', 'dts-bed'):
            with self.subTest(mode=mode):
                path.write_bytes(b''.join(aligned_units(pair, 1)))
                report, reference = self.decode(path, mode=mode)
                self.assertEqual(report['backend_profile'], 'mixed')
                path.write_bytes(b''.join(aligned_units(pair, 2)))
                grouped, pcm = self.decode(path, mode=mode)
                self.assertEqual(grouped, dict(report, core_frames=1, exss_core_max_aus=2))
                self.assertTrue(pcm == reference)
                suffix, pcm = self.decode(path, '--preroll', '1', mode=mode)
                self.assertEqual((suffix['backend_profile'], suffix['access_units']), ('hd_ma', 1))
                self.assertTrue(pcm == reference[512 * 8 * 4:])

    def test_split_core_preroll(self):
        source = self.root / 'core-span-1024.dts'
        path = self.root / 'fragments.dts'
        units = [u for c in hd(source).samples for u in split_core(c, 2, cuts=(4,), inherit=True)]
        path.write_bytes(b''.join(units))
        _, pcm = self.decode(source, mode='dts-core')
        self.decode(path, '--preroll', '1', reject=True)
        report, selected = self.decode(path, '--preroll', '2')
        self.assertEqual((report['access_units'], report['core_frames'], report['exss_core_max_aus']), (4, 2, 2))
        self.assertTrue(selected == pcm[1024 * 2 * 4:])
        path.write_bytes(b''.join(units[:-1]))
        self.decode(path, reject=True)

    def test_reordered_express(self):
        if not args.express:
            self.skipTest('requires Express tables')
        units = programme_units()
        path = self.root / 'programmes.dts'
        path.write_bytes(b''.join(reordered(units)))
        self.decode(path, reject=True)
        reference = self.root / 'stereo.dts'
        reference.write_bytes(units[0] * 3)
        _, pcm = self.decode(reference, mode='dts-express')
        options = ('--presentation', '1')
        report, selected = self.decode(path, *options, '--preroll', '1')
        self.assertEqual((report['presentation'], report['asset_index']), (1, 0))
        self.assertTrue(selected == pcm[4096 * 2 * 4:])
        if args.file:
            _, *frames, _ = self.inspect(path, *options)
            self.assertEqual([(f['dts_profile'], f['exss_asset']) for f in frames], [(8, 0)] * 3)

    def test_reject_ambiguous_or_changing_profile(self):
        self.decode(self.root / 'core-dual.dts', reject=True)
        # Both beds have two channels at 48 kHz. A PCM format check alone
        # would accept the transition, including after discarding the Core.
        changed = self.root / 'changed.dts'
        changed.write_bytes(hd(self.root / 'core-varying.dts').samples[0] + (self.root / 'ma-stereo.dts').read_bytes())
        self.decode(changed, reject=True)
        self.decode(changed, '--preroll', '1', reject=True)

    def inspect(self, path, *options):
        rows = self.invoke('inspect', path, '--dts-native-auto', *options)
        self.assertEqual(rows[0]['codec'], 'dts_native_auto_v1')
        return rows

    def test_file_clocks(self):
        if not args.file:
            self.skipTest('requires file CLI')
        self.assertTrue(self.caps['dts_native_auto_v1'])
        _, *frames, _ = self.inspect(self.root / 'ma-split.dts')
        self.assertEqual([(f['dts_profile'], f['compatibility_fallback']) for f in frames],
                         [(1, True)] + [(5, False)] * 3)
        # A standalone asset starts muted. MP4 sample offsets include a second track.
        raw = self.root / 'xll-delay.dts'
        data, offsets = movie(pcm_track(), standalone(raw, 6), fragmented=True, fragment_size=2)
        mp4 = self.root / 'lossless.mp4'
        mp4.write_bytes(data)
        _, *frames, _ = self.inspect(mp4, '--stream', '1')
        self.assertEqual([f['source_byte'] for f in frames], offsets[1])
        self.assertEqual([(f['base_decoded'], f['xll_muted']) for f in frames],
                         [(False, True), (True, False), (True, False)])
        self.assertEqual(self.decode(mp4, '--coded-stream', '1'), self.decode(raw, mode='dts-xll'))

        # A delayed Core-backed bed has a different output clock from the Core.
        if self.caps['dts_native_xll_core_double_rate']:
            units = hd(self.root / 'ma-96000-split.dts').samples
            mkv = self.root / 'lossless.mkv'
            mkv.write_bytes(matroska_tracks([mkv_entry(2, 96000)], [(1, 0, units, 0, 'ebml', 32)]))
            head, *frames, _ = self.inspect(mkv, '--dts-start-at-xll')
            self.assertEqual((head['sample_rate'], head['xll_preroll_samples']), (96000, 1024))
            self.assertEqual([(f['au'], f['start_sample']) for f in frames], [(1, 1024), (2, 2048)])

    def test_hd_file(self):
        path = self.root / 'audio.dtshd'
        data, offset = wrap((self.root / 'core-varying.dts').read_bytes() * 2)
        path.write_bytes(data)
        _, pcm = self.decode(path, '--presentation', '0')
        if args.file:
            _, *frames, _ = self.inspect(path, '--presentation', '0')
            self.assertEqual([f['source_byte'] for f in frames], [offset + 192 * i for i in range(6)])
        if self.caps.get('dts_native_auto_seek'):
            schedule = self.root / 'ranges'
            schedule.write_text('500 200\n0 16\n', encoding='ascii')
            wave = self.root / 'cut.wav'
            self.invoke('render', path, '--dts-native-auto', '--target', '2.0', '--ranges', schedule,
                        '--interval', '512', '-o', wave)
            # The file directory trims 537 samples before the first range.
            self.assertTrue(wav_payload(wave) == pcm[1037*8:1237*8] + pcm[537*8:553*8])


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('cli')
    parser.add_argument('fixture')
    for flag in ('compat', 'file', 'vq', 'x96', 'hra', 'express'):
        parser.add_argument('--' + flag, action='store_true')
    args = parser.parse_args()
    unittest.main(argv=['dts_auto_cli'])
