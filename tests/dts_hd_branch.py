# SPDX-License-Identifier: Apache-2.0
"""DTS-HD branch playback: --branch-path segments between BRANCHPT entries (ATSC A/103 Annex E Table E.20)."""
import argparse
from array import array
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload
from dts_hd_file import wrap
from dts_hd_markers import branch_points
from dts_hd_mp4_cli import hd
from dts_standalone_xll_cli import standalone
from fixtures.dts_embedded import alignment_parts
from fixtures.dts_hd_file import aupr, programmes
from fixtures.dts_mix import Direct, mix_au, xll_parts

# Both paths play the opening segment, part ways at entry 0 and meet again at
# entry 2: A plays [0, 1), B plays [1, 2). Path A names the presentation's
# ends by the table entries in the leading and trailing trims, B by start and
# end. The table is out of order on purpose.
PATH_A = 'trim-start 0\n0 1\n# A skips [1, 2)\n2 trim-end\n'
PATH_B = 'start 0\n\n1 2   # B skips [0, 1)\n2 end\n'


def ceil_div(a, b):
    return -(-a // b)


def channels(pcm, count):
    data = array('f')
    data.frombytes(pcm)
    return [data[c::count] for c in range(count)]


class DtsHdBranch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-hd-branch-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        # Twelve 512-sample Core AUs at 48 kHz, and twelve 1024-sample Core
        # plus XLL AUs at 96 kHz, as dts_hd_file.py repeats them.
        cls.core = (cls.root / 'core-varying.dts').read_bytes() * 4
        cls.ma = (cls.root / 'ma-96000.dts').read_bytes() * 4
        cls.wav = cls.root / 'out.wav'

    def path(self, text, name='path.txt'):
        p = self.root / name
        p.write_text(text, encoding='ascii')
        return p

    def run_cli(self, *cmd, code=0):
        p = subprocess.run([args.cli, *cmd], text=True, capture_output=True)
        self.assertEqual(p.returncode, code, (cmd, p.stderr))
        return p

    def render(self, src, *options, target='2.0'):
        self.run_cli('render', src, '--target', target, *options, '--overwrite', '-o', self.wav)
        report = [json.loads(line) for line in self.wav.with_suffix('.wav.jsonl').read_text().splitlines()]
        return wav_payload(self.wav), report

    def check_paths(self, src, profile, rate, origin, length, points):
        """points: table entry -> edited sample of the branch point at the output rate, before clamping."""
        full, _ = self.render(src, profile)
        self.assertEqual(len(full), 2 * 4 * length)
        at = {'start': 0, 'end': length, 'trim-start': 0, 'trim-end': length}
        at.update({str(e): min(max(s, 0), length) for e, s in points.items()})
        entry = {name: str(e) for name, e in (('trim-start', min(points, key=points.get)),
                                               ('trim-end', max(points, key=points.get)))}
        self.assertLess(points[int(entry['trim-start'])], 0)
        self.assertGreater(points[int(entry['trim-end'])], length)
        played = {}
        for name, text in (('A', PATH_A), ('B', PATH_B)):
            for alias, value in entry.items():
                text = text.replace(alias, value)
            segments = [line.split('#')[0].split() for line in text.splitlines()]
            segments = [(at[a], at[b]) for a, b in (s for s in segments if s)]
            expected = b''.join(full[2 * 4 * a:2 * 4 * b] for a, b in segments)
            for interval in (256, 1 << 30):
                with self.subTest(profile=profile, path=name, interval=interval):
                    pcm, report = self.render(src, profile, '--branch-path', self.path(text),
                                              '--interval', str(interval))
                    header, segment, *ranges, end = report
                    self.assertEqual((header['export_extent'], header['sample_rate'], header['edited_samples']),
                                     ('branch_path', rate, length))
                    self.assertEqual(segment['type'], 'segment')
                    # Each channel equals the explicit concatenation of full-render slices.
                    self.assertEqual(len(pcm), len(expected))
                    for c, (got, want) in enumerate(zip(channels(pcm, 2), channels(expected, 2))):
                        self.assertTrue(got == want, f'channel {c} differs from the spliced render')
                    output = 0
                    for i, (row, (a, b)) in enumerate(zip(ranges, segments)):
                        self.assertEqual((row['type'], row['segment'], row['start'], row['count'],
                                          row['output_sample']), ('range', i, a, b - a, output))
                        self.assertEqual(row['jump'], i > 0 and segments[i - 1][1] != a)
                        # Preroll runs from the checkpoint to the segment's
                        # first source sample, the edited start after the delay.
                        self.assertEqual(row['source_sample'], a + origin)
                        self.assertEqual(row['preroll_frames'], row['source_sample'] - row['checkpoint_frame'])
                        if interval > 1 << 20:
                            self.assertEqual(row['checkpoint_frame'], 0)
                        else:
                            self.assertLessEqual(row['preroll_frames'], 2 * 1024 * rate // 48000)
                        # The first frame after each jump is the full render at its source position.
                        first = slice(2 * 4 * output, 2 * 4 * (output + 64))
                        self.assertEqual(pcm[first], full[2 * 4 * a:2 * 4 * (a + 64)])
                        if row['jump']:
                            self.assertTrue(any(full[2 * 4 * a:2 * 4 * (a + 64)]), 'silent jump target')
                        output += b - a
                    self.assertEqual(len(ranges), len(segments))
                    self.assertEqual((end['ranges'], end['branch_jumps'], end['exported_samples']),
                                     (len(segments), 1, output))
                    played[name, interval] = [(r['from'], r['to'], r['from_frame'], r['to_frame']) for r in ranges]
        self.assertEqual(played['A', 256], played['A', 1 << 30])
        return played

    def test_core_paths(self):
        # 48 kHz, 537 samples of encoder delay. Branch points at frames
        # 2, 4 and 6; frame 0 lies in the leading trim and frame 11 in the
        # trailing trim of a 5000-sample presentation.
        src = self.root / 'core.dtshd'
        file, _ = wrap(self.core, 12, length=5000)
        frames = [2, 4, 6, 0, 11]
        src.write_bytes(file + branch_points(frames))
        played = self.check_paths(src, '--dts-native-core', 48000, 537, 5000,
                                  {e: f * 512 - 537 for e, f in enumerate(frames)})
        self.assertEqual(played['B', 256], [('start', 0, None, 2), (1, 2, 4, 6), (2, 'end', 6, None)])
        self.assertEqual(played['A', 256], [(3, 0, 0, 2), (0, 1, 2, 4), (2, 4, 6, 11)])

    def test_presentation_and_core_clocks(self):
        # 96 kHz Core plus XLL with an odd delay. The compatible Core runs
        # at 48 kHz, so each point lands on the first sample at or after its
        # instant, like the presentation window itself.
        src = self.root / 'ma.dtshd'
        file, _ = wrap(self.ma, 12, 96000, 1024, 192, length=10000, delay=221)
        frames = [3, 6, 9, 0, 11]
        src.write_bytes(file + branch_points(frames, width=1))
        for profile, rate in (('--dts-native-xll-core', 96000), ('--dts-native-core', 48000)):
            origin = ceil_div(221 * rate, 96000)
            length = ceil_div((221 + 10000) * rate, 96000) - origin
            points = {e: ceil_div(f * 1024 * rate, 96000) - origin for e, f in enumerate(frames)}
            self.check_paths(src, profile, rate, origin, length, points)

    def test_shared_points_across_presentations(self):
        # P0 uses the 48 kHz Core. P1 and P2 share one 96 kHz MA asset
        # with one AU of XLL preroll, ending on either side of the edit.
        raw = [self.root / 'core-varying.dts', self.root / 'ma-96000.dts']
        reference = []
        for source, mode in zip(raw, ['dts-core', 'dts-xll-core']):
            dst = source.with_suffix('.f32')
            subprocess.run([args.streams, 'decode', mode, source, dst], check=True, stdout=subprocess.DEVNULL)
            reference.append(dst.read_bytes())
        core = hd(raw[0]).samples
        ma = xll_parts(hd(raw[1]).samples)
        data = b''.join(mix_au(pair, (None, None), masks=(1, 2, 2), rates=(48000, 96000))
                        for pair in zip(core, ma))
        headers = [aupr(2, 3, 96000, 1024, 1023, 1407), aupr(0, 3, 48000, 512, 11, 1200),
                   aupr(1, 3, 96000, 1024, 1025, 1801)]
        src = self.root / 'shared.dtshd'
        src.write_bytes(programmes(data, headers, before=1, metadata=branch_points([2, 1, 2], 8))[0])
        # Entries 0 and 2 refer to the same frame. Only the backward seek jumps.
        branch = self.path('0 end\nstart 2\n0 end\n')
        windows = ((48000, 1200, 1013, 11), (96000, 1801, 1023, 1), (96000, 1406, 1024, 0))
        for i, (rate, length, split, first) in enumerate(windows):
            with self.subTest(presentation=i):
                options = ['--presentation', str(i)]
                if i == 2:
                    options.append('--dts-start-at-xll')
                origin = first + (1024 if i else 0)
                full = reference[1 if i else 0][origin * 8:(origin + length) * 8]
                pcm, report = self.render(src, *options, '--branch-path', branch,
                                          '--interval', '1', '--max-checkpoints', '1')
                header, _, *ranges, end = report
                self.assertEqual((header['presentation'], header['sample_rate'], header['edited_samples']),
                                 (i, rate, length))
                self.assertTrue(any(full) and pcm == full[split * 8:] + full)
                self.assertEqual([(r['from'], r['to'], r['jump']) for r in ranges],
                                 [(0, 'end', False), ('start', 2, True), (0, 'end', False)])
                for row, start in zip(ranges, [split, 0, split]):
                    self.assertEqual((row['start'], row['source_sample'], row['preroll_frames']),
                                     (start, first + start, first + start))
                self.assertEqual((end['checkpoints'], end['branch_jumps']), (1, 1))

    def test_mix_encoder_delay(self):
        # The primary Core plays throughout AU 0. Rendering that AU before
        # trimming leaves audible history in the binaural filters.
        caps = json.loads(self.run_cli('capabilities').stdout)
        target = 'binaural' if caps['dts_native_exss_mix_binaural_seek'] else '2.0'
        primary = hd(self.root / 'core-varying.dts').samples
        ma = xll_parts(hd(self.root / 'ma-stereo.dts').samples[:3])
        xll = xll_parts(standalone(self.root / 'xll-96.dts', 2, 96000).samples, kind=17)
        raw, src = self.root / 'mix.dts', self.root / 'mix.dtshd'
        options = ('--dts-native-mix', '--presentation', '0')
        branch = self.path('0 end\nstart 0\n')
        for rate, voice in ((48000, ma), (96000, xll)):
            factor = rate // 48000
            data = b''.join(mix_au(pair, (None, Direct(61)), masks=(3,), rates=(48000, rate))
                            for pair in zip(primary, voice))
            raw.write_bytes(data)
            full, _ = self.render(raw, *options, target=target)
            primed, _ = self.render(raw, *options, '--dts-start-at-xll', target=target)
            # The first retained sample is 511 or 512 on the 48 kHz clock.
            # At 96 kHz the latter lands on an odd encoder-delay boundary.
            for delay, skip, reference in ((511 * factor, 0, full), (511 * factor + 1, 512, primed)):
                with self.subTest(rate=rate, delay=delay):
                    timing = aupr(0, 3, rate, 512 * factor, delay, 950 * factor)
                    src.write_bytes(programmes(data, [timing], metadata=branch_points([2]))[0])
                    first = ceil_div(delay, factor)
                    expected = reference[8 * (first - skip):8 * (first - skip + 950)]
                    split = 8 * (1024 - first)
                    pcm, report = self.render(src, '--branch-path', branch, target=target)
                    self.assertTrue(any(expected) and pcm == expected[split:] + expected[:split])
                    self.assertEqual(report[0].get('xll_preroll_samples', 0), skip)
                    self.assertEqual([r['source_sample'] for r in report if r['type'] == 'range'],
                                     [1024 - skip, first - skip])

    def test_mix_without_simultaneous_xll(self):
        # Each standalone asset delivers frames on alternate AUs. Switching
        # stream IDs mutes only that asset, so there is no common XLL start.
        stereo = (self.root / 'xll-stereo.dts').read_bytes()

        def voice(stream, count=1):
            return xll_parts([stereo] * count, kind=17, buffered=False, stream_id=stream)

        first = voice(0) + voice(1, 2) + voice(2)
        second = xll_parts([stereo] * 2, kind=17) + voice(1, 2)
        missing = second[:1] + voice(1) + voice(2) + voice(3)
        # A split Core groups the two alternating intervals into a single
        # output frame whose mute mask covers both XLL assets.
        core = alignment_parts(hd(self.root / 'core-varying.dts', repeat=2).samples[:4], 2, kind=19, mix=True)
        raw, src = self.root / 'switch.dts', self.root / 'switch.dtshd'
        for grouped in (False, True):
            controls = (None, Direct(61, secondary=False), Direct(61)) if grouped else (None, Direct(61))
            for complete, extra in ((True, second), (False, missing)):
                with self.subTest(grouped=grouped, complete=complete):
                    parts = zip(core, first, extra) if grouped else zip(first, extra)
                    data = b''.join(mix_au(row, controls, masks=(7 if grouped else 3,)) for row in parts)
                    src.write_bytes(programmes(data, [aupr(0, 4, 48000, 512, 512, 1500)])[0])
                    programme = json.loads(self.run_cli('programmes', src).stdout)
                    self.assertEqual(programme['codec_supported'], complete, programme)
                    render = ('render', src, '--target', '2.0', '--overwrite', '-o', self.wav)
                    if not complete:
                        self.run_cli(*render, code=1)
                        continue
                    raw.write_bytes(data)
                    full, _ = self.render(raw, '--dts-native-mix', '--presentation', '0')
                    pcm, _ = self.render(src)
                    self.assertTrue(any(pcm) and pcm == full[512 * 8:2012 * 8])
                    self.run_cli(*render, '--dts-start-at-xll', code=1)

    def test_first_invalid_line_preserves_existing_outputs(self):
        src = self.root / 'invalid.dtshd'
        src.write_bytes(wrap(self.core, 12, length=5000)[0] + branch_points([2]))
        report = self.wav.with_suffix('.wav.jsonl')
        self.render(src, '--dts-native-core')
        before = self.wav.read_bytes(), report.read_bytes()
        path = self.path('# one valid segment\nstart 0\n0 1\nextra fields here\n')
        p = self.run_cli('render', src, '--target', '2.0', '--overwrite', '-o', self.wav,
                         '--branch-path', path, code=1)
        self.assertIn('line 3: no BRANCHPT entry 1', p.stderr)
        self.assertTrue(before == (self.wav.read_bytes(), report.read_bytes()))

    def test_errors(self):
        src = self.root / 'errors.dtshd'
        file, _ = wrap(self.core, 12, length=5000)
        src.write_bytes(file + branch_points([2, 4, 0]))
        render = ('render', src, '--dts-native-core', '--target', '2.0', '--overwrite', '-o', self.wav)
        for text, message in (('0 3\n', 'line 1: no BRANCHPT entry 3'),
                              ('start 0\n1 0\n', 'line 2: branch segment is empty or reversed'),
                              ('2 start\n', 'line 1: branch segment is empty or reversed'),
                              ('end end\n', 'line 1: branch segment is empty or reversed'),
                              ('# nothing\n\n', 'empty or unreadable branch path'),
                              ('start\n', 'line 1: expected FROM TO'),
                              ('start 0 1\n', 'line 1: expected FROM TO'),
                              ('start -1\n', 'line 1: expected start, end or a BRANCHPT entry'),
                              ('0x1 end\n', 'line 1: expected start, end or a BRANCHPT entry')):
            with self.subTest(text=text):
                self.wav.unlink(missing_ok=True)
                p = self.run_cli(*render, '--branch-path', self.path(text), code=1)
                self.assertIn(message, p.stderr)
                self.assertFalse(self.wav.exists())
        branch = self.path('start end\n')
        cuts = self.path('0 1\n', 'cuts.txt')
        p = self.run_cli(*render, '--branch-path', branch, '--ranges', cuts, code=2)
        self.assertIn('--ranges and --branch-path are mutually exclusive', p.stderr)
        p = self.run_cli(*render, '--interval', '256', code=2)
        self.assertIn('checkpoint options require --ranges or --branch-path', p.stderr)
        raw = self.root / 'core.dts'
        raw.write_bytes(self.core)
        for profile in (('--dts-native-core',), ('--dts-native-mix', '--presentation', '0')):
            p = self.run_cli('render', raw, *profile, '--target', '2.0', '--branch-path', branch,
                             '--overwrite', '-o', self.wav, code=2)
            self.assertIn('--branch-path requires a .dtshd file', p.stderr)
        # Without a BRANCHPT table only start and end exist.
        plain = self.root / 'plain.dtshd'
        plain.write_bytes(file)
        full, _ = self.render(plain, '--dts-native-core')
        pcm, report = self.render(plain, '--dts-native-core', '--branch-path', branch)
        self.assertTrue(pcm == full)
        self.assertEqual([(r['from'], r['to'], r['jump']) for r in report if r['type'] == 'range'],
                         [('start', 'end', False)])
        p = self.run_cli('render', plain, '--dts-native-core', '--target', '2.0', '--branch-path',
                         self.path('start 0\n'), '--overwrite', '-o', self.wav, code=1)
        self.assertIn('no BRANCHPT entry 0', p.stderr)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('streams')
    parser.add_argument('fixture')
    parser.add_argument('--cli', required=True)
    args, rest = parser.parse_known_args()
    unittest.main(argv=[__file__, *rest])
