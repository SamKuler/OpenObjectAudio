# SPDX-License-Identifier: Apache-2.0
"""Part 2 main and associated channel groups mixed by ooa streams decode ac4-mix.

ETSI TS 103 190-2 §§4.8.3.17, 4.8.4 and 5.10.2.3. Each group's reference is
the same coded element decoded alone as a single-group presentation.
"""
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from ac4_grouped_channels import SPEAKERS, options
from ac4_mp4 import bits, movie
from ac4_rate_cli import TICKS
from fixtures.ac4_associated import frame, mix_dsi, mono_audio, presentation_data, _audio
from fixtures.ac4_grouped_channels import frame as single
from fixtures.ac4_hfr import RATES

# Clockwise pan angles of the 5.X horizontal plane, with L/R as in the stereo mapping.
ANGLES = {'C': 0, 'R': 30, 'Rs': 110, 'Ls': 250, 'L': 330}
TOLERANCE = 1e-8  # The references peak near 5e-3.


def db(value):
    return 0.0 if value == -math.inf else 10 ** (value / 20)


def pan(speakers, degrees):
    gains = [0.0] * len(speakers)
    if speakers == ('C',):
        return [1.0]
    alpha = degrees
    if speakers == ('L', 'R'):
        if 30 < alpha <= 150:
            alpha = 30
        elif 150 < alpha <= 180:
            alpha = 180 - alpha
        elif 180 < alpha < 210:
            alpha = 540 - alpha
        elif 210 <= alpha < 330:
            alpha = 330
    plane = sorted((ANGLES[s], i) for i, s in enumerate(speakers) if s in ANGLES)
    for j, (a, i) in enumerate(plane):
        b, k = plane[(j + 1) % len(plane)]
        b += 360 if b <= a else 0
        x = alpha if alpha >= a else alpha + 360
        if a <= x < b:
            r = (x - a) / (b - a)
            gains[i] += math.cos(r * math.pi / 2)
            gains[k] += math.sin(r * math.pi / 2)
            return gains
    raise AssertionError(degrees)


class Metadata:
    """Presentation substream fields of one frame and their decoded values."""

    def __init__(self, gains=None, keep=False, associated=None):
        self.gains, self.keep, self.associated = gains, keep, associated

    def data(self, mode):
        return presentation_data(mode, gains=self.gains, keep=self.keep, associated=self.associated)


def scale(code):
    return 0.0 if code is None else -math.inf if code == 255 else -0.3 * code


def model(metas, main_mode, associated_mode, modes, user_db=0.0, positions=(0, 1)):
    """Per-frame (main gains, associated matrix) after b_keep, as in §§4.8.3.17 and 4.8.4."""
    out, sg = [], [0.0, 0.0]
    speakers = SPEAKERS[main_mode]
    for meta, mode in zip(metas, modes):
        if meta.gains is not None and not meta.keep:
            sg = [-math.inf if g == 63 else -0.25 * g for g in meta.gains]
        elif meta.gains is None and not meta.keep:
            sg = [0.0, 0.0]
        main_sg, associated_sg = db(sg[positions[0]]), db(sg[positions[1]])
        a = meta.associated
        main = [0.0] * len(speakers)
        if mode != 'associated':
            for ch, s in enumerate(speakers):
                level = 0.0
                if mode == 'combined' and a is not None:
                    level = scale(a.get('main')) + (scale(a.get('centre')) if s == 'C' else 0) + \
                        (scale(a.get('front')) if s in ('L', 'R') else 0)
                main[ch] = main_sg * db(level)
        factor = 0.0 if mode == 'main' else associated_sg * db(user_db)
        if associated_mode == 0:
            degrees = 1.5 * a['pan'] if a is not None and a.get('pan') is not None else 0.0
            matrix = [[g * factor] for g in pan(speakers, degrees)]
        else:
            inputs = SPEAKERS[associated_mode]
            matrix = [[factor if s == t else 0.0 for t in inputs] for s in speakers]
        out.append((main, matrix))
    return out


def combine(main_blocks, associated_blocks, gains):
    out = []
    for m, a, (g, matrix) in zip(main_blocks, associated_blocks, gains):
        channels, inputs = len(g), len(matrix[0])
        for i in range(len(m) // channels):
            for ch in range(channels):
                out.append(g[ch] * m[i*channels + ch] +
                           sum(matrix[ch][k] * a[i*inputs + k] for k in range(inputs)))
    return out


class AssociatedMix(unittest.TestCase):
    def run_tool(self, data, *args, reject=None):
        with tempfile.TemporaryDirectory() as directory:
            source, output = Path(directory) / 'input', Path(directory) / 'audio.f32le'
            source.write_bytes(data)
            result = subprocess.run([self.tool, 'decode', 'ac4-mix', source, output, *map(str, args)],
                                    capture_output=True)
            if reject is not None:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(reject, result.stderr.decode())
                self.assertFalse(output.exists())
                return None
            self.assertEqual(result.returncode, 0, result.stderr)
            pcm = output.read_bytes()
            return json.loads(result.stdout), list(struct.unpack(f'<{len(pcm)//4}f', pcm))

    def references(self, count, main_mode, associated_mode, *, index=13, independent=None):
        """Per-block PCM of each group decoded alone, with the same elements."""
        independent = independent or (lambda i: i % 2 == 0)
        result = []
        for mode, audio in ((main_mode, _audio(main_mode, index)),
                            (associated_mode, mono_audio(index) if associated_mode == 0
                             else _audio(associated_mode, index))):
            units = [single(mode, i, index=index, independent=independent(i), audio=audio) for i in range(count)]
            with library.ac4_reader(**options(mode)) as reader:
                result.append([list(block.pcm) for block in reader.decode(units)])
        return result

    def assertClose(self, actual, expected):
        self.assertEqual(len(actual), len(expected))
        worst = max((abs(x - y) for x, y in zip(actual, expected)), default=0.0)
        self.assertLess(worst, TOLERANCE)

    def test_stereo_main_with_mono_commentary(self):
        units = [frame(i, independent=i % 2 == 0) for i in range(4)]
        main, associated = self.references(4, 1, 0)
        flat = [x for block in main for x in block]
        summary, pcm = self.run_tool(b''.join(units), '--mix', 'main')
        self.assertEqual(pcm, flat)  # Main only passes the main group unchanged.
        self.assertEqual((summary['profile'], summary['speakers'], summary['main_group'], summary['associated_group'],
                          summary['associated_channels'], summary['associated_classifier'], summary['mix'],
                          summary['frames'], summary['access_units']),
                         ('ac4_main_associated_asf', ['L', 'R'], 0, 1, 1, None, 'main', 8192, 4))
        metas = [Metadata()] * 4
        for mode, gain in (('associated', 0.0), ('combined', 0.0), ('combined', -6.0), ('associated', -40.0)):
            with self.subTest(mode=mode, gain=gain):
                summary, pcm = self.run_tool(b''.join(units), '--mix', mode, '--associated-gain', gain)
                self.assertEqual((summary['mix'], summary['associated_gain_db']), (mode, gain))
                self.assertClose(pcm, combine(main, associated, model(metas, 1, 0, [mode] * 4, gain)))
        # Without pan_associated the commentary sits at 0 degrees, between L and R.
        self.assertAlmostEqual(pan(('L', 'R'), 0)[0], math.sqrt(0.5))

    def test_presentation_gains_follow_each_frame(self):
        metas = [Metadata([4, 12], associated=dict(main=10, centre=20, front=5, pan=20)),
                 Metadata(keep=True, associated=dict(pan=100)),
                 Metadata(),
                 Metadata([0, 63], associated=dict(main=255, pan=0)),
                 Metadata(keep=True, associated=dict(pan=160)),
                 Metadata([2, 0], associated=dict(front=255, pan=0xef))]
        units = [frame(i, 4, independent=i % 2 == 0, presentation=m.data(4)) for i, m in enumerate(metas)]
        main, associated = self.references(len(units), 4, 0)
        for mode in ('main', 'associated', 'combined'):
            with self.subTest(mode=mode):
                summary, pcm = self.run_tool(b''.join(units), '--mix', mode, '--associated-gain', -3)
                self.assertEqual((summary['speakers'], summary['associated_metadata_frames']),
                                 (list(SPEAKERS[4]), 5))
                self.assertClose(pcm, combine(main, associated, model(metas, 4, 0, [mode] * 6, -3.0)))

    def test_stereo_commentary_in_surround_main(self):
        metas = [Metadata([8, 4], associated=dict(main=3, centre=6, front=9)), Metadata(keep=True)]
        units = [frame(i, 4, 1, independent=i == 0, presentation=m.data(4)) for i, m in enumerate(metas)]
        main, associated = self.references(2, 4, 1, independent=lambda i: i == 0)
        summary, pcm = self.run_tool(b''.join(units))
        self.assertEqual(summary['associated_channels'], 2)
        self.assertClose(pcm, combine(main, associated, model(metas, 4, 1, ['combined'] * 2)))

    def test_presentation_layout_embeds_both_groups(self):
        # §6.3.3.1.27. In the 5.1 + 7.0 cases neither group alone gives
        # the presentation layout. Check both LFE directions and all three pairs.
        for m, a, output in ((0, 1, 1), (0, 4, 4), (1, 4, 4), (3, 4, 4),
                             (4, 5, 6), (4, 7, 8), (4, 9, 10), (5, 4, 6), (7, 4, 8), (9, 4, 10)):
            with self.subTest(main=m, associated=a, output=output):
                pres = presentation_data(output, gains=[8, 16], associated=dict(main=4, centre=2, front=8),
                                         lfe_mix=9 if 'LFE' in SPEAKERS[output] else None)
                units = [frame(i, m, a, independent=i != 1, presentation=pres) for i in range(3)]
                summary, pcm = self.run_tool(b''.join(units), '--mix', 'main', '--associated-gain', -6,
                                             '--mix-switch', '1:associated,2:combined')
                self.assertEqual(summary['speakers'], list(SPEAKERS[output]))
                main, commentary = self.references(3, m, a)
                n = len(SPEAKERS[output])
                self.assertEqual(len(pcm), 3*2048*n)
                for i in range(3):
                    for ch, speaker in enumerate(SPEAKERS[output]):
                        # Scale the original main channels before embedding.
                        source = 'C' if m == 0 and output == 1 else speaker
                        level = 4 + (2 if source == 'C' else 8 if source in ('L', 'R') else 0)
                        g = db(-2 - (0.3 * level if i == 2 else 0))
                        if m == 0 and output == 1:
                            g *= 0.707  # Part 1 §6.2.17.6, mono centre to stereo.
                        bed = [0.0] * 2048
                        if i != 1 and source in SPEAKERS[m]:
                            bed = main[i][SPEAKERS[m].index(source)::len(SPEAKERS[m])]
                        voice = [0.0] * 2048
                        if i != 0 and speaker in SPEAKERS[a]:
                            voice = commentary[i][SPEAKERS[a].index(speaker)::len(SPEAKERS[a])]
                        plane = pcm[i*n*2048+ch:(i+1)*n*2048:n]
                        self.assertClose(plane, [g*x + db(-10)*y for x, y in zip(bed, voice)])

    def test_presentation_layout_fragmented_movie(self):
        # 5.1 + 7.0 rear, including a switch within the last codec frame.
        units = [frame(i, 4, 5, index=11, fraction=4, identifier=7,
                       presentation=presentation_data(6, lfe_mix=9)) for i in range(8)]
        opts = ('--mix', 'main', '--mix-switch', '5:associated', '--presentation-id', 7)
        _, pcm = self.run_tool(b''.join(units), *opts)
        main, commentary = self.references(2, 4, 5, index=3, independent=lambda _: True)
        expected = []
        # 1601 samples in the first codec frame, 401 in the next transmission.
        for block in (main[0], main[1][:401*6]):
            for i in range(0, len(block), 6):
                expected.extend(block[i:i+5] + [0.0, 0.0, block[i+5]])
        for i in range(401*7, len(commentary[1]), 7):
            expected.extend(commentary[1][i:i+7] + [0.0])
        self.assertEqual(pcm, expected)

        def track(mode, mask):
            dsi = mix_dsi(11, mode=mode, mask=mask, groups=((7, 0), (15, 0)), fraction=4, compat=7)
            return movie([u[4:] for u in units], [2002]*8, dsi=dsi, sync=[i % 4 == 0 for i in range(8)],
                         edits=[(100, 9960)])[0]
        summary, cut = self.run_tool(track(6, 15), *opts, '--coded-stream', 1, '--timeline', 'movie')
        self.assertEqual(summary['speakers'], list(SPEAKERS[6]))
        self.assertEqual(cut, expected[1992*8:2012*8])
        for mode, mask in ((5, 15), (6, 7)):
            self.run_tool(track(mode, mask), *opts, '--coded-stream', 1, reject='channels disagree with dac4')

    def test_presentation_layout_file_callback(self):
        try:
            _ = library.io_abi
        except FileNotFoundError:
            self.skipTest('optional libooa_io unavailable')
        # The 7.0 commentary is first in the presentation. The 5.1 main
        # LFE moves to signal 7 even while the commentary is muted.
        units = [frame(i, 4, 5, config=5, refs=(1, 0), classifiers=(0, 5),
                       presentation=presentation_data(6, lfe_mix=9)) for i in range(2)]
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'mix.ac4'
            source.write_bytes(b''.join(units))
            blocks = []
            library.ac4_mix(source, mode='main', switches=[(1, 'associated')], on_block=blocks.append)
        self.assertEqual([b.roles for b in blocks], [(0, 1, 2, 6, 7, 8, 9, 3)] * 2)
        main, commentary = self.references(2, 4, 5, independent=lambda _: True)
        self.assertEqual(list(blocks[0].pcm[7::8]), main[0][5::6])
        self.assertEqual(list(blocks[1].pcm[5::8]), commentary[1][5::7])
        self.assertFalse(any(blocks[1].pcm[7::8]))

    def test_roles_from_content_classifiers(self):
        # Table 54. The presentation lists the commentary first, and its
        # payload takes the lower substream index. sg_gain follows the list.
        metas = [Metadata([12, 4], associated=dict(pan=10)), Metadata([20, 0])]
        units = [frame(i, 1, 0, independent=True, config=5, refs=(1, 0), classifiers=(0, 5), swap_slots=True,
                       presentation=m.data(1)) for i, m in enumerate(metas)]
        main, associated = self.references(2, 1, 0, independent=lambda i: True)
        summary, pcm = self.run_tool(b''.join(units))
        self.assertEqual((summary['main_group'], summary['associated_group'], summary['associated_classifier']),
                         (1, 0, 5))
        self.assertClose(pcm, combine(main, associated, model(metas, 1, 0, ['combined'] * 2, positions=(1, 0))))
        for classifiers in ((2, 5), (0, 1), (0, 4)):
            data = frame(0, config=5, classifiers=classifiers)
            self.run_tool(data, reject='unsupported AC-4 substream group roles')
        self.run_tool(frame(0, config=5, classifiers=(0, None)), reject='without content classifier')

    def test_switching_keeps_both_histories(self):
        count = 6
        units = [frame(i, independent=i % 3 == 0, swap_slots=i >= 3) for i in range(count)]
        main, associated = self.references(count, 1, 0, independent=lambda i: i % 3 == 0)
        modes = ['main', 'associated', 'associated', 'combined', 'main', 'combined']
        summary, pcm = self.run_tool(b''.join(units), '--mix', 'main',
                                     '--mix-switch', '1:associated,3:combined,4:main,5:combined')
        self.assertEqual((summary['mix_switches'], summary['access_units']), (4, count))
        self.assertClose(pcm, combine(main, associated, model([Metadata()] * count, 1, 0, modes)))
        # A preroll keeps the clock and mixes the remaining blocks the same way.
        _, later = self.run_tool(b''.join(units), '--mix', 'main', '--preroll', 2,
                                 '--mix-switch', '1:associated,3:combined,4:main,5:combined')
        self.assertEqual(later, pcm[2*2048*2:])

    def test_last_frame_drains_with_its_own_mode(self):
        # 30000/1001 fps resamples each group. The final block leaves on finish.
        index, count = 3, 6
        units = [frame(i, index=index, independent=i % 2 == 0) for i in range(count)]
        main, associated = self.references(count, 1, 0, index=index)
        self.assertEqual(len(main), count)
        modes = ['combined'] * (count - 1) + ['associated']
        summary, pcm = self.run_tool(b''.join(units), '--mix-switch', f'{count-1}:associated')
        self.assertEqual((summary['stage'], summary['frames']), ('resampled_imdct', sum(len(b) for b in main) // 2))
        self.assertClose(pcm, combine(main, associated, model([Metadata()] * count, 1, 0, modes)))
        tail = len(main[-1])
        self.assertGreater(tail, 0)
        self.assertClose(pcm[-tail:], [g * x for x in associated[-1] for g in pan(('L', 'R'), 0)])

    def test_fragmented_groups_switch_on_transmission_boundaries(self):
        # Compare each programme to its unfragmented, separately decoded elements.
        # Config 5 puts commentary first in the gain list, independently of slots.
        metas = [Metadata([12, 4], associated=dict(pan=20)), Metadata(keep=True, associated=dict(pan=10)),
                 Metadata([4, 8], associated=dict(main=12, pan=210)), Metadata(keep=True)]
        for (index, fraction), clock in RATES.items():
            with self.subTest(index=index, fraction=fraction):
                units = [frame(i*fraction+j, index=index, fraction=fraction, independent=i % 2 == 0,
                               config=5, refs=(0, 1) if j else (1, 0), classifiers=(0, 5), swap_slots=i >= 2,
                               presentation=meta.data(1))
                         for i, meta in enumerate(metas) for j in range(fraction)]
                main, associated = self.references(len(metas), 1, 0, index=clock)
                switches = [(1, 'associated'), (fraction, 'combined'), (2*fraction+1, 'main'),
                            (3*fraction+1, 'associated')]
                options = ('--mix', 'main', '--associated-gain', -6, '--mix-switch',
                           ','.join(f'{au}:{mode}' for au, mode in switches))
                summary, pcm = self.run_tool(b''.join(units), *options)
                self.assertEqual((summary['frame_rate_index'], summary['access_units'], summary['mix_switches'],
                                  summary['associated_metadata_frames'], summary['main_group'],
                                  summary['associated_classifier']), (index, 4, 4, 3, 1, 5))
                self.assertEqual(summary['input_dialnorm_dbfs'], dict(min=-24, max=-24))
                reference = {}
                for mode in ('main', 'associated', 'combined'):
                    gains = model(metas, 1, 0, [mode]*len(metas), -6, positions=(1, 0))
                    reference[mode] = combine(main, associated, gains)
                expected = []
                for au, mode in [(0, 'main'), *switches]:
                    start = 2 * (au*TICKS[index] // 5)
                    expected[start:] = reference[mode][start:]
                self.assertClose(pcm, expected)
                if (index, fraction) == (11, 4):
                    _, later = self.run_tool(b''.join(units), *options, '--preroll', 1)
                    self.assertEqual(later, pcm[len(main[0]):])

    def test_fragmented_mix_splice_clock(self):
        # Phase 4 at the splice comes from the preceding AU. Counter 9
        # resumes at phase 4 again. Both intervals have 401 samples.
        units = [frame(seq, main_mode=4, index=11, fraction=4, identifier=7, neighbor=None if seq else 3)
                 for seq in (0, 1, 2, 3, 0, 9, 10, 11)]
        data = b''.join(units)
        _, main = self.run_tool(data, '--presentation-id', 7, '--mix', 'main')
        _, commentary = self.run_tool(data, '--presentation-id', 7, '--mix', 'associated')
        summary, mixed = self.run_tool(data, '--presentation-id', 7, '--mix', 'main',
                                       '--mix-switch', '5:associated,6:main')
        begin, end = (1601+401)*6, (1601+802)*6
        self.assertEqual(summary['frames'], 1601+1602)
        self.assertEqual((summary['presentation_id'], summary['presentation_index'], summary['presentation_count']),
                         (7, 1, 2))
        self.assertNotEqual(main[begin:end], commentary[begin:end])
        self.assertEqual(mixed, main[:begin] + commentary[begin:end] + main[end:])

    def test_fragmented_mix_movie(self):
        units = [frame(i, index=11, fraction=4, identifier=7) for i in range(8)]
        opts = ('--mix-switch', '5:associated', '--presentation-id', 7)
        _, pcm = self.run_tool(b''.join(units), *opts)
        # 100 ticks around the sixth AU, inside the final codec frame.
        def track(start, fraction):
            return movie([u[4:] for u in units], [2002]*8, dsi=mix_dsi(11, fraction=fraction),
                         sync=[i % 4 == 0 for i in range(8)], start=start, edit_version=int(start is not None),
                         edits=[(100, (start or 0)+9960)])[0]
        for start in (None, 2**35):
            summary, cut = self.run_tool(track(start, 4), *opts, '--coded-stream', 1, '--timeline', 'movie')
            self.assertEqual((summary['decoded_access_units'], summary['frames']), (2, 20))
            self.assertEqual(cut, pcm[1992*2:2012*2])
        self.run_tool(track(None, 2), '--coded-stream', 1, reject='presentation clock disagrees')

    def test_partial_mix_frames_report_their_first_fragment(self):
        units = [frame(i, index=11, fraction=4) for i in range(8)]
        prefix = b''.join(units[:4])
        expected = f'byte {len(prefix)}: '
        self.run_tool(units[0], reject='byte 0: truncated AC-4 audio fragment sequence')
        self.run_tool(b''.join(units[:-1]), reject=expected + 'truncated AC-4 audio fragment sequence')
        self.run_tool(prefix + units[4] + units[6], reject=expected + 'discontinuous AC-4 fragment sequence')
        # Only the commentary changes its coding during assembly.
        bad = frame(6, index=11, fraction=4, associated_mode=1)
        self.run_tool(b''.join(units[:6]) + bad, reject=expected + 'AC-4 audio coding changed during assembly')

    def test_fragmented_file_callbacks(self):
        try:
            _ = library.io_abi
        except FileNotFoundError:
            self.skipTest('optional libooa_io unavailable')
        units = [frame(i, index=11, fraction=4, main_mode=4, identifier=7) for i in range(16)]
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'mix.ac4'
            source.write_bytes(b''.join(units))
            blocks = []
            library.ac4_mix(source, presentation_id=7, mode='main', preroll=1, switches=[(5, 'associated')],
                            on_block=blocks.append)
            self.assertEqual([(b.start_sample, b.frames) for b in blocks], [(0, 1602), (1602, 1601), (3203, 1602)])
            # AU 4 has 401 samples of main. Mono commentary then occupies only centre.
            self.assertEqual(blocks[0].roles, (0, 1, 2, 4, 5, 3))
            samples = blocks[0].pcm
            self.assertTrue(any(samples[:401*6:6]))
            self.assertEqual([ch for ch in range(6) if any(samples[401*6+ch::6])], [2])
            source.write_bytes(b''.join(units[:-1]))
            prefix = []
            with self.assertRaises(ooa.Error) as caught:
                library.ac4_mix(source, on_block=prefix.append)
            self.assertEqual((caught.exception.status, caught.exception.diagnostic['byte']),
                             (-7, sum(map(len, units[:12]))))
            # Three complete input frames, one still waiting for resampler lookahead.
            self.assertEqual([b.frames for b in prefix], [1601, 1602])

    def test_track_limits_and_speaker_embedding(self):
        # Table 55 excludes the LFE in each channel element. An associated
        # 5.1 LFE belongs at the end of 7.1, after the extra pair.
        for main_mode, assoc_mode, level in ((4, 0, 1), (6, 1, 2), (8, 4, 7), (10, 4, 7), (4, 4, 3)):
            with self.subTest(main=main_mode, associated=assoc_mode):
                data = frame(0, main_mode, assoc_mode, compat=level)
                summary, pcm = self.run_tool(data, '--mix', 'associated')
                self.assertEqual(summary['speakers'], list(SPEAKERS[main_mode]))
                main, associated = self.references(1, main_mode, assoc_mode)
                gains = model([Metadata()], main_mode, assoc_mode, ['associated'])
                self.assertClose(pcm, combine(main, associated, gains))
        for main, associated, compat in ((1, 0, 0), (4, 1, 1), (4, 4, 2), (8, 4, 3)):
            with self.subTest(main=main, associated=associated, compat=compat):
                self.run_tool(frame(0, main, associated, compat=compat), '--mix', 'main',
                              reject='exceed md_compat level')

    def test_gain_history_at_restart(self):
        # A splice or a new programme must not inherit a mute via b_keep.
        muted = frame(1, identifier=7, presentation=presentation_data(1, gains=[63, 63]))
        for seq, identifier in ((0, 7), (2, 9)):
            with self.subTest(seq=seq, identifier=identifier):
                keep = frame(seq, identifier=identifier, presentation=presentation_data(1, keep=True))
                unity = frame(seq, identifier=identifier, presentation=presentation_data(1, gains=[0, 0]))
                _, expected = self.run_tool(muted + unity)
                _, actual = self.run_tool(muted + keep)
                self.assertGreater(max(map(abs, expected)), 0)
                self.assertEqual(actual, expected)

    def test_opposite_groups_cancel_at_equal_gain(self):
        # Opposite book 1 coefficients. Verify the decoded inputs before
        # testing cancellation at a non-binary group gain (−6 dB).
        def tone(code):
            return bits([(0, 2), (1, 1), (1, 6), (1, 4), (0, 5), (code, 5), (112, 8), (0, 1)])

        def pair(gains):
            return frame(0, 0, 0, presentation=presentation_data(0, gains=gains),
                         main_audio=tone(0b01100), associated_audio=tone(0b01011))

        data = pair([24, 24])
        _, main = self.run_tool(data, '--mix', 'main')
        _, other = self.run_tool(data, '--mix', 'associated')
        self.assertTrue(any(main))
        self.assertEqual(main, [-x for x in other])
        _, mixed = self.run_tool(data)
        self.assertEqual(sum(x != 0 for x in mixed), 0)
        _, offset = self.run_tool(pair([24, 25]))
        self.assertTrue(any(offset))
        self.assertClose(offset, [x * (1 - db(-0.25)) for x in main])

    def test_inactive_routes_leave_positive_silence(self):
        # Only stereo commentary reaches this 5.1 presentation. Switching
        # its muted main group in and out must preserve even the zero bits.
        data = frame(0, 4, 1, presentation=presentation_data(4, gains=[63, 0]))
        for mode in ('combined', 'associated'):
            with self.subTest(mode=mode):
                _, samples = self.run_tool(data, '--mix', mode)
                self.assertTrue(any(samples[::6]))
                for ch in range(2, 6):
                    silent = samples[ch::6]
                    self.assertFalse(any(struct.pack(f'<{len(silent)}f', *silent)))
        _, quiet = self.run_tool(data, '--associated-gain', -400)
        self.assertTrue(0 < max(map(abs, quiet)) < 1e-20)
        _, underflow = self.run_tool(data, '--associated-gain', -1000)
        self.assertFalse(any(struct.pack(f'<{len(underflow)}f', *underflow)))

    def test_mix_overflow_reports_the_source_frame(self):
        # Sixteen short windows, 65 SNF deltas of +4. Either mono element
        # fits in float32, but summing both exceeds the sample range.
        info = [(0, 2), (0, 1), (0, 2), (0, 2), (9, 4), (0, 15)]
        sections = [(1, 4), (0, 3), (0, 4), (7, 3), (0, 3)] + [(0, 4), (7, 3), (1, 3)] * 15
        # The first transmission counter seeds SNF. With seed 4, increase
        # the gain by two steps to keep a single element above half scale.
        for index, fraction, level in ((13, 1, 114), (3, 1, 114), (11, 4, 116)):
            with self.subTest(index=index):
                rising = bits(info + sections + [(0b01100, 5), (level, 8), (1, 1)] +
                              [(0b000111, 6)] * 65 + [(0b0011, 4)] * 78)
                first = b''.join(frame(i, 0, 0, index=index, fraction=fraction) for i in range(fraction))
                data = first + b''.join(frame(i, 0, 0, index=index, fraction=fraction, main_audio=rising,
                                              associated_audio=rising) for i in range(fraction, 2*fraction))
                _, solo = self.run_tool(data, '--mix', 'main')
                self.assertTrue(all(map(math.isfinite, solo)))
                self.assertGreater(max(map(abs, solo)), 2 ** 127)
                error = f'byte {len(first)}: AC-4 PCM exceeds float32 range'
                self.run_tool(data, reject=error)
                if index != 13:  # Filter lookahead delivers the same interval on push or finish.
                    self.run_tool(data + first, reject=error)

    def test_mute_and_switch_summary(self):
        data = frame(0, identifier=7) + frame(1, identifier=7)
        summary, pcm = self.run_tool(data, '--associated-gain', '-inf', '--mix-switch', '1:associated,2:main',
                                     '--presentation-id', 7)
        _, main = self.run_tool(frame(0, identifier=7), '--mix', 'main')
        self.assertEqual(pcm, main + [0.0] * len(main))
        self.assertEqual((summary['associated_gain_db'], summary['mix_switches']), ('-inf', 1))
        self.assertEqual((summary['presentation_index'], summary['presentation_count'], summary['presentation_id']),
                         (0, 1, 7))

    def test_movie_selection_and_group_descriptors(self):
        # The movie edit crosses the mode change at sample 1601. The DSI
        # references groups in presentation order, independent of audio slots.
        packets = [frame(i, index=3, identifier=7, swap_slots=i == 1) for i in range(2)]
        opts = ('--mix-switch', '1:associated', '--presentation-id', 7)
        _, pcm = self.run_tool(b''.join(packets), *opts)

        def track(units, start=None, **fields):
            return movie([p[4:] for p in units], [8008] * 2, dsi=mix_dsi(3, **fields), start=start,
                         edits=[(100, (start or 0) + 7990)], edit_version=int(start is not None))[0]

        for start in (None, 2**35):
            summary, edited = self.run_tool(track(packets, start=start), *opts, '--coded-stream', 1,
                                            '--timeline', 'movie')
            self.assertEqual((summary['frames'], summary['access_units']), (20, 2))
            self.assertEqual(edited, pcm[1598*2:1618*2])
        for fields in (dict(mode=0, mask=2), dict(mask=2), dict(groups=((1, 0), (1, 0))),
                       dict(groups=((1, 0), (2, 1)))):
            with self.subTest(fields=fields):
                self.run_tool(track(packets, **fields), '--coded-stream', 1, reject='dac4')

        reversed_units = [frame(i, index=3, identifier=7, config=5, refs=(1, 0), classifiers=(0, 5))
                          for i in range(2)]
        groups = ((2, 0), (1, 0))
        data = track(reversed_units, groups=groups, classifiers=(5, 0))
        self.assertEqual(self.run_tool(data, *opts, '--coded-stream', 1)[1], pcm)
        for channels, classifiers in ((groups, (0, 5)), (groups + ((2, 0),), (5, 0, 2))):
            data = track(reversed_units, groups=channels, classifiers=classifiers)
            self.run_tool(data, '--coded-stream', 1, reject='dac4')

    def test_rejected_layouts(self):
        cases = (
            (frame(0, 6, 7), 'unsupported AC-4 presentation channel layout'),
            (frame(0, 9, 5), 'unsupported AC-4 presentation channel layout'),
            (frame(0, 1, 4, presentation=presentation_data(4, lfe_mix=9)[:-1]), 'metadata exceeds substream'),
            (frame(0, 2, 0), 'unsupported standalone AC-4 3.0 presentation'),
            (frame(0, 1, 1, multipliers=(True, False)), 'sampling frequency difference between main and associated'),
            (frame(0, config=0), 'unsupported AC-4 presentation configuration for main and associated mixing'),
            (frame(0, presentation=presentation_data(1, associated=dict(pan=0xf0))), 'invalid AC-4 pan_associated'),
            (frame(0, 1, 1, presentation=presentation_data(1, associated=dict(pan=4))),
             'conflicting AC-4 associated mono flag'),
            (frame(0, presentation=presentation_data(1, associated=dict(main=2))),
             'conflicting AC-4 associated mono flag'),
            (frame(0) + frame(1, independent=False, swap_slots=True), 'dependent substream change'),
            (frame(0) + frame(1, global_sync=False), 'conflicting AC-4 I-frame flags'),
            (single(1, 0), 'requires main and associated substream groups'),
        )
        for data, message in cases:
            with self.subTest(message=message):
                self.run_tool(data, reject=message)
        # The single-group decoders keep refusing a presentation with two groups.
        with library.ac4_reader(grouped_channels=True) as reader:
            with self.assertRaises(ooa.Error) as failed:
                list(reader.decode([frame(0)]))
            self.assertEqual(failed.exception.status_name, 'unsupported')


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    AssociatedMix.tool = sys.argv[3]
    unittest.main(argv=sys.argv[:1])
