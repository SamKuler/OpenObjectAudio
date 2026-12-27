# SPDX-License-Identifier: Apache-2.0
"""Compare restored TrueHD headphone ranges with a continuous 7.1.4-to-ear render.
--library adds scene API references for pre-scheduled head motion."""
import argparse
import array
import math
from pathlib import Path
import struct
import sys
import tempfile
import unittest

from truehd_eight import pack
from truehd_fourth import THREE, evolution, fourth, minor, plain_block
from truehd_probe import unit
from truehd_render import points, ramp, timeline
from truehd_render_binaural import EARS, FILTERS, speaker_sweep
from truehd_render_clock import FRAMES, WRAP, restated96, stream
from truehd_seek import SeekCase


def turn(yaw, pitch=0.0):
    """Turn left by yaw, then raise the gaze by pitch (radians)."""
    cy, sy, cp, sp = math.cos(yaw / 2), math.sin(yaw / 2), math.cos(pitch / 2), math.sin(pitch / 2)
    return (cy * cp, cy * sp, sy * sp, sy * cp)


def pulses(role, units):
    """A unit impulse at the first sample of every AU after the first, on one snapped object."""
    silence = (0, 0, 0)
    data = fourth(THREE, 0, values=silence, steps=(14,) * 3, extra=evolution(points(role, snap=True), 0))
    raw = ''.join(f'{x+128:08b}' for i in range(40) for x in (0, 96 if i == 0 else 0, 0))
    parts = [plain_block([0] * n) for n in (2, 6, 8)] + [pack('0' + raw + '1')]
    for i in range(1, units):
        data += unit(b'', parts, input_timing=40 * (i - 1))
    return data


def level(pcm, begin, end):
    """Left over right ear energy in dB for frames [begin, end)."""
    rows = list(EARS.iter_unpack(pcm[begin * EARS.size:end * EARS.size]))
    left, right = (sum(row[ear] ** 2 for row in rows) for ear in (0, 1))
    return 10 * math.log10(left / right)


class BinauralSeekTests(SeekCase):
    library = None

    def poses_file(self, tmp, poses):
        path = Path(tmp) / 'poses.txt'
        path.write_text(''.join(f'{f} {w!r} {x!r} {y!r} {z!r}\n' for f, (w, x, y, z) in poses), encoding='ascii')
        return str(path)

    def test_head_motion_between_keyframes(self):
        # Impulses every 40 frames on L at +30 degrees. The head holds still
        # until frame 1200, then turns left by 60 degrees until frame 6000,
        # so the source passes the front at frame 3600. Reads restore from
        # snapshots before and inside the turn.
        data = pulses('L', 150)
        poses = [(0, turn(0)), (1200, turn(0)), (6000, turn(math.pi / 3))]
        with tempfile.TemporaryDirectory() as tmp:
            options = ('--target', 'binaural', '--filters', 'oar-direct', '--head-poses', self.poses_file(tmp, poses))
            pcm, stats = self.invoke(data, '0 6000', *options)
            self.assertEqual(stats['frames'], 6000)
            fixed, _ = self.invoke(data, '0 6000', '--target', 'binaural', '--filters', 'oar-direct')
            # liboar defers turns of one degree and less. At frame 1280 the
            # head is exactly one degree around, so the first 256-sample
            # block to turn ends at frame 1536.
            split = 1280 * EARS.size
            self.assertTrue(pcm[:split] == fixed[:split])
            self.assertFalse(pcm[split:split + 256 * EARS.size] == fixed[split:split + 256 * EARS.size])
            start, middle, end = level(pcm, 256, 768), level(pcm, 3344, 3856), level(pcm, 5544, 6000)
            self.assertGreater(start, 3)
            self.assertLess(end, -3)
            self.assertLess(abs(middle), min(start, -end) / 4)
            self.assertAlmostEqual(level(fixed, 3344, 3856), start, delta=0.5)
            cuts = [(5999, 1), (3400, 400), (1000, 300), (0, 6000), (4999, 642), (3400, 400)]
            stats = self.check_ranges(data, pcm, 2, cuts, *options, '--interval', '800', '--max-checkpoints', '5')
            self.assertLessEqual(stats['checkpoints'], 5)

    def test_head_motion_scene_reference(self):
        # The library's scene renderer with the same keyframes on the bed
        # clock from frame 0, in a single call per filter set.
        if self.library is None:
            self.skipTest('scene API reference needs --library')
        from fixtures.mix_resample import resample

        self.check_head_motion_scene(*speaker_sweep())
        # The 96 kHz stream starts at 65520 and crosses the restart wrap.
        # Schedule the same motion on the 48 kHz, zero-based output clock.
        sweep, high = speaker_sweep(rate=1)
        rows = resample(zip(*high), 96000, 48000)
        planes = tuple(array.array('f', ch) for ch in zip(*rows))
        self.check_head_motion_scene(sweep, planes, '--binaural-96k')

    def motion_scene(self, planes):
        count = len(planes[0])
        with self.library.renderer('7.1.4', sample_rate=48000) as bed:
            speakers = bed.speakers
        ids = tuple(range(1, len(speakers) + 1))
        element = ooa.scene.Element(1, 'direct_speakers', ids, speakers)
        return ooa.scene.SceneFrame(0, 48000, 0, count, (None, None), ids, planes, (element,))

    def motion_reference(self, scene, poses, name):
        with self.library.renderer('binaural', sample_rate=48000, binaural_filters=name) as renderer:
            for f, pose in poses:
                renderer.add_head_pose(f, pose)
            block = renderer.process(scene)
            tail = renderer.drain()
            return b''.join(EARS.pack(*row) for row in zip(
                *((a + b)[255:255 + scene.sample_count] for a, b in zip(block.planes, tail.planes))))

    def check_head_motion_scene(self, sweep, planes, *rate_options):
        scene = self.motion_scene(planes)
        count = scene.sample_count
        poses = [(f, turn(1.2 * math.sin(f / 97), 0.5 * math.sin(f / 151))) for f in range(0, count + 400, 96)]
        with tempfile.TemporaryDirectory() as tmp:
            path = self.poses_file(tmp, poses)
            for name in FILTERS:
                with self.subTest(filters=name, rate_options=rate_options):
                    expected = self.motion_reference(scene, poses, name)
                    options = ('--target', 'binaural', '--filters', name, '--head-poses', path, *rate_options)
                    self.assertEqual(self.render(sweep, *options[1:]), expected)
                    self.check_ranges(sweep, expected, 2, [(0, count), (517, 300), (40, 1), (839, 1)],
                                      *options, '--interval', '200')

    def test_split_programme_head_pose_clock(self):
        if self.library is None:
            self.skipTest('scene API reference needs --library')
        from cli_tests import matroska_tracks, mkv_audio
        from fixtures.mix_resample import resample
        from truehd_containers import audible

        # The first restart splits inside its length field, the second
        # across three Blocks. The programmes share the same authored
        # speaker feeds, with distinct restart clocks and cuts.
        first, high = speaker_sweep(rate=1)
        second, _ = speaker_sweep(rate=1, start=0)
        track = mkv_audio(b'A_TRUEHD', channels=8, rate=96000, codec_delay_ns=31_250)
        data = matroska_tracks([track], [(1, 0, first[:1], 0), (1, 1, first[1:], 135_417),
            (1, 57, [second[:3], second[3:61]], -72_917, 'xiph', None),
            (1, 58, second[61:112], 0), (1, 58, second[112:], 0)])
        poses = [(0, turn(-.75)), (300, turn(.9, .2)), (700, turn(-.6))]
        rows = resample(zip(*high), 96000, 48000)
        scene = self.motion_scene(tuple(array.array('f', ch) for ch in zip(*rows)))
        pcm = self.motion_reference(scene, poses, 'oar-ambient')
        # Source ranges [3,1667) and [7,1680) keep each programme's
        # even instants, after rendering the complete unedited scene.
        expected = audible(pcm, [(2, 834), (4, 840)], EARS.size)
        cuts = [(831, 3), (1667, 1), (832, 271), (0, 1668), (831, 3)]
        with tempfile.TemporaryDirectory() as tmp:
            stats = self.check_ranges(data, expected, 2, cuts, '--segment', 'all', '--target', 'binaural',
                                      '--binaural-96k', '--head-poses', self.poses_file(tmp, poses),
                                      '--interval', '80', '--max-checkpoints', '4')
        self.assertEqual([s['frames'] for s in stats['segments']], [832, 836])

    def test_restated_targets_between_programmes(self):
        if self.library is None:
            self.skipTest('scene API reference needs --library')
        from cli_tests import matroska_tracks, mkv_audio
        from fixtures.mix_resample import resample

        # Each programme restarts the FIR grid and head pose clock. The
        # first keeps [3,1903), the second [7,1915) on the 96 kHz clock.
        track = mkv_audio(b'A_TRUEHD', channels=8, rate=96000, codec_delay_ns=31_250)
        poses = [(0, turn(.6)), (311, turn(-.7, .2)), (809, turn(.4))]
        # After reaching the tail, restore from inside the pending
        # reversal, then from the middle of the return ramp.
        cuts = [(949, 3), (1903, 1), (950 + 327, 76), (950 + 686, 90), (301, 231), (0, 1904), (949, 3)]
        with tempfile.TemporaryDirectory() as tmp:
            options = ('--segment', 'all', '--target', 'binaural', '--binaural-96k',
                       '--head-poses', self.poses_file(tmp, poses), '--interval', '80', '--max-checkpoints', '6')
            for clock in ('pcm', 'metadata-48k'):
                with self.subTest(clock=clock):
                    first, a = restated96(clock)
                    second, b = restated96(clock, reverse=True)
                    data = matroska_tracks([track], [(1, 0, first, 0), (1, 57, second, -72_917)])
                    expected = b''
                    for bed, begin in ((a, 2), (b, 4)):
                        filtered = resample(bed + [(0.,)*12], 96000, 48000)
                        scene = self.motion_scene(tuple(array.array('f', ch) for ch in zip(*filtered)))
                        expected += self.motion_reference(scene, poses, 'oar-ambient')[begin*EARS.size:]
                    pcm, stats = self.invoke(data, '\n'.join(f'{s} {n}' for s, n in cuts),
                                             *options, '--evolution-clock', clock)
                    self.assertEqual([s['frames'] for s in stats['segments']], [950, 954])
                    wanted = b''.join(expected[s*EARS.size:(s+n)*EARS.size] for s, n in cuts)
                    self.compare(pcm, list(EARS.iter_unpack(wanted)), delta=4e-7)

    def test_angular_isf_with_head_motion_and_edit_replay(self):
        if self.library is None or not self.library.feature_support('truehd_isf'):
            self.skipTest('scene API and ISF coefficients required')
        from fixtures.mix_resample import resample
        from truehd_containers import access_units, audible, edit_list
        from truehd_fragmented import retimed
        from truehd_render_isf import shared_angular_stream

        # Replay the second transition twice, including the restart.
        # Window one extends into encoder padding. Its following empty
        # edit covers movie frames [620,629) and contributes five samples.
        edits = edit_list((1291, 620), (-1, 9), (621, 242), (7, 410), (661, 202))
        spans = [(646, 947), 5, (311, 432), (4, 209), (331, 432)]
        poses = [(0, turn(.7)), (257, turn(-1, .2)), (740, turn(.8)), (980, turn(-.3))]
        cuts = [(732, 1), (295, 16), (10, 62), (335, 47), (0, 733), (10, 62)]
        for clock in ('pcm', 'metadata-48k'):
            stream, sources = shared_angular_stream(clock, interleaved=True)
            raw = b''.join(struct.pack('<15f', *row) for row in sources)
            self.check_ranges(stream, raw, 15, [(1279, 82), (0, 1893), (636, 91)],
                              '--presentation', '3', '--interval', '80')
            movie = retimed(access_units(stream), 96000, rate=96000, movie_clock=96000, edits=edits)
            options = ('--profile', 'ooa-isf-reference-v1', '--evolution-clock', clock)
            # Render the same transitions in announcement order for the
            # reference. Filter all 1893 frames at once on the scene API.
            ordered, _ = shared_angular_stream(clock)
            bed = self.render(ordered, '7.1.4', *options)
            rows = list(struct.iter_unpack('<12f', bed))
            filtered = resample(rows + [(0.,) * 12], 96000, 48000)
            scene = self.motion_scene(tuple(array.array('f', column) for column in zip(*filtered)))
            with tempfile.TemporaryDirectory() as tmp:
                path = self.poses_file(tmp, poses)
                for name in FILTERS:
                    with self.subTest(clock=clock, filters=name):
                        args = ('binaural', '--binaural-96k', *options, '--head-poses', path, '--filters', name)
                        pcm = self.motion_reference(scene, poses, name)
                        expected = audible(pcm, spans, EARS.size)
                        self.assertEqual(self.render(movie, *args), expected)
                        self.check_ranges(movie, expected, 2, cuts, '--target', *args, '--interval', '80')

    def test_binaural_96k_clocks_and_tail(self):
        from truehd_native_rate import motion96
        from truehd_probe import SMPTE_TIMESTAMP

        data = motion96((7, 11))
        mode = ('--target', 'binaural', '--binaural-96k')
        self.invoke(data, '0 1', *mode, reject=True)
        # All 89 aligned samples come from drain. Restore inside the
        # resampler lookahead and again just before the short final AU.
        for clock in ('pcm', 'metadata-48k'):
            with self.subTest(clock=clock):
                options = (*mode, '--evolution-clock', clock, '--profile', 'ooa-room-v1')
                expected = self.render(data, 'binaural', *options[2:])
                cuts = [(88, 1), (39, 41), (0, 89), (80, 9), (38, 4), (88, 1)]
                stats = self.check_ranges(SMPTE_TIMESTAMP + data, expected, 2, cuts, *options, '--interval', '40')
                self.assertEqual((stats['frames'], stats['sample_rate'], stats['delay_samples']), (89, 48000, 295))
                self.assertEqual((stats['source_first_sample'], stats['source_frames'], stats['source_sample_rate']),
                                 (65520, 177, 96000))
                self.assertEqual(stats['preroll_frames'], sum(start % 40 for start, _ in cuts))
                self.invoke(data, '88 2', *options, reject=True)
        old = timeline()
        reference, _ = self.invoke(old, '0 353', '--target', 'binaural')
        raw, stats = self.invoke(old, '0 353', *mode)
        self.assertEqual(raw, reference)
        self.assertEqual((stats['source_frames'], stats['source_sample_rate'], stats['delay_samples']),
                         (353, 48000, 255))

    def test_binaural_96k_input_selection(self):
        for mode in (('--target', '7.1.4'), ('--presentation', '3')):
            self.invoke(timeline(), '0 1', '--binaural-96k', *mode, reject=True)

    def test_binaural_96k_container_cuts(self):
        from truehd_containers import audible, fourth_96k_cases

        extra = evolution(points('L', 'R', lfe=True, snap=True), 0)
        (_, data, _, _), *containers = fourth_96k_cases(extra=extra)
        raw = self.render(data, 'binaural', '--binaural-96k')
        # MKV CodecDelay and Block padding keep source samples [12,144).
        # MP4 keeps [16,104), six silent samples, [176,223), [64,92).
        for name, movie, _, _ in containers:
            with self.subTest(container=name):
                runs = [(6, 72)] if name.endswith('.mkv') else [(8, 52), 3, (88, 112), (32, 46)]
                expected = audible(raw, runs, EARS.size)
                self.assertEqual(self.render(movie, 'binaural', '--binaural-96k'), expected)
                count = len(expected) // EARS.size
                cuts = [(count - 1, 1), (42, 13), (0, count), (count - 18, 18)]
                stats = self.check_ranges(movie, expected, 2, cuts, '--target', 'binaural',
                                          '--binaural-96k', '--interval', '40')
                self.assertEqual((stats['source_frames'], stats['delay_samples']), (223, 295))

    def test_binaural_96k_replay_on_odd_boundaries(self):
        from truehd_containers import access_units, audible, edit_list, mp4

        data, _ = speaker_sweep(rate=1)
        edits = ((697, 291), (-1, 9), (83, 502), (251, 777), (923, 153))
        movie = mp4((access_units(data), 96000, None, sum(n for _, n in edits)),
                    movie_clock=96000, rate=96000, elst=edit_list(*edits))
        # Retain the even instants of each media window. The movie's empty
        # edit spans [291,300), so its instants are 292, 294, 296 and 298.
        runs = [(349, 494), 4, (42, 293), (126, 514), (462, 538)]
        options = ('binaural', '--binaural-96k')
        fixed = self.render(data, *options)
        self.assertEqual(self.render(movie, *options), audible(fixed, runs, EARS.size))
        with tempfile.TemporaryDirectory() as tmp:
            poses = [(0, turn(0)), (200, turn(.9)), (320, turn(-.3)), (840, turn(.6))]
            mode = ('--target', *options, '--head-poses', self.poses_file(tmp, poses))
            moving, _ = self.invoke(data, '0 840', *mode, '--max-checkpoints', '1')
            self.assertNotEqual(moving, fixed)
            expected = audible(moving, runs, EARS.size)
            self.assertEqual(self.render(movie, *mode[1:]), expected)
            sliced = self.render(movie, *mode[1:], '--start-sample', '142', '--frames', '260')
            self.assertEqual(sliced, expected[142 * EARS.size:402 * EARS.size])
            cuts = [(863, 1), (142, 12), (397, 10), (782, 32), (0, 864), (142, 12)]
            self.check_ranges(movie, expected, 2, cuts, *mode, '--interval', '40')

    def test_binaural_96k_single_sample_edit(self):
        from truehd_containers import access_units, edit_list, mp4
        from truehd_native_rate import speaker96

        # The empty edits contribute three and four frames. Only the
        # even media instant survives on the 48 kHz grid.
        data = speaker96()
        mode = ('binaural', '--binaural-96k')
        second = self.render(data, *mode)[EARS.size:2 * EARS.size]
        for start, kept in ((1, b''), (2, second)):
            with self.subTest(start=start):
                edits = edit_list((-1, 5), (start, 1), (-1, 8))
                movie = mp4((access_units(data), 96000, None, 14), movie_clock=96000, rate=96000, elst=edits)
                expected = bytes(3 * EARS.size) + kept + bytes(4 * EARS.size)
                self.assertEqual(self.render(movie, *mode), expected)
                count = len(expected) // EARS.size
                pcm, stats = self.invoke(movie, f'3 1\n0 {count}', '--target', *mode)
                self.assertEqual(pcm, expected[3 * EARS.size:4 * EARS.size] + expected)
                self.assertEqual(stats['frames'], count)
                self.assertEqual(bool(stats['bytes_read']), bool(kept))

    def test_head_pose_options(self):
        data = timeline()
        with tempfile.TemporaryDirectory() as tmp:
            good = self.poses_file(tmp, [(0, turn(0)), (300, turn(1))])
            for options in [('--target', '5.1', '--head-poses', good),
                            ('--presentation', '3', '--head-poses', good)]:
                with self.subTest(options=options):
                    self.invoke(data, '0 1', *options, reject=True)
            for poses in ([(10, turn(0)), (9, turn(1))], [(0, (0.5, 0, 0, 0))]):
                with self.subTest(poses=poses):
                    self.invoke(data, '0 1', '--target', 'binaural', '--head-poses', self.poses_file(tmp, poses),
                                reject=True)
            broken = Path(tmp) / 'broken.txt'
            for row in ('0 1 0 0', '0 1-0-0-0', 'invalid 1 0 0 0', '9223372036854775808 1 0 0 0'):
                with self.subTest(row=row):
                    broken.write_text(f'0 1 0 0 0\n{row}\n', encoding='ascii')
                    self.invoke(data, '0 1', '--target', 'binaural', '--head-poses', str(broken), reject=True)

    def test_delayed_output_and_short_final_au(self):
        data = timeline()
        pcm = self.render(data, 'binaural', '--filters', 'oar-ambient')
        self.assertEqual(len(pcm), 353 * EARS.size)
        # The last AU has 33 frames. The delayed stream contributes frames
        # [0, 98), and drain supplies exactly the remaining 255.
        cuts = [(352, 1), (97, 2), (98, 255), (0, 353), (254, 3), (319, 34), (97, 2)]
        for limit in (1, 9):
            with self.subTest(limit=limit):
                stats = self.check_ranges(data, pcm, 2, cuts, '--target', 'binaural',
                                          '--interval', '40', '--max-checkpoints', str(limit))
                self.assertLessEqual(stats['checkpoints'], limit)
                self.assertEqual(stats['preroll_frames'], sum(s if limit == 1 else s % 40 for s, _ in cuts))
        self.invoke(data, '0 1\n352 2', '--target', 'binaural', reject=True)
        late = timeline(last_extra=evolution(points('L'), 33))
        self.invoke(late, '0 1', '--target', 'binaural', reject=True)

    def test_timed_objects_across_edited_fragments(self):
        from truehd_containers import access_units, audible, edit_list
        from truehd_fragmented import split_fragments

        # The middle payload covers [87, 336), crossing a major sync.
        # The last one reaches the final audible sample in a shortened AU.
        last = points('L', timing=ramp(16))
        raw = timeline(last_extra=evolution(last, 16))
        edits = edit_list((300, 60), (-1, 5), (56, 80), (320, 40), version=1)
        poses = [(0, turn(-.6)), (255, turn(.8)), (500, turn(0))]
        with tempfile.TemporaryDirectory() as tmp:
            options = ('--target', 'binaural', '--head-poses', self.poses_file(tmp, poses))
            pcm, _ = self.invoke(raw, '0 353', *options)
            expected = audible(pcm, [(300, 353), 5, (56, 136), (320, 353)], EARS.size)
            for duration in (17, 24):
                # The endpoint may include the encoder's seven padding samples.
                data = timeline(last_extra=evolution(last, 16, duration=duration), second_duration=249)
                movie = split_fragments(access_units(data), edits=edits)
                self.assertEqual(self.render(movie, *options[1:]), expected)
                self.check_ranges(movie, expected, 2, [(0, 171), (135, 36), (51, 12), (170, 1), (51, 12)],
                                  *options, '--interval', '40')

    def test_partial_first_block_and_offset_opt_in(self):
        values = (0, 96, 0)
        data = fourth(THREE, 0, values=values, steps=(14,) * 3,
                      extra=evolution(points('Ls', snap=True), None))
        data += minor(1, values) + minor(2, values)
        self.invoke(data, '0 1', '--target', 'binaural', reject=True)
        options = ('--filters', 'oar-direct', '--assume-au-offset')
        pcm = self.render(data, 'binaural', *options)
        self.assertEqual(len(pcm), 120 * EARS.size)
        self.assertGreater(max(abs(left) for left, _ in EARS.iter_unpack(pcm)), 1e-4)
        self.check_ranges(data, pcm, 2, [(119, 1), (39, 42), (0, 120)],
                          '--target', 'binaural', *options, '--interval', '40')

    def test_virtual_speaker_history(self):
        # The 12 speaker bursts and their signed mix end at frame 520.
        # The checkpoint there receives silence for the entire replay.
        data, planes = speaker_sweep()
        pcm = self.render(data, 'binaural')
        silent = len(planes[0]) - 520
        residual = pcm[520 * EARS.size:]
        self.assertGreater(max(abs(x) for row in EARS.iter_unpack(residual) for x in row), 1e-4)
        stats = self.check_ranges(data, pcm, 2, [(520, silent)], '--target', 'binaural', '--interval', '520')
        self.assertEqual(stats['preroll_frames'], 0)

    def test_filter_history_and_clock_wraps(self):
        data = stream()
        # Round 8821 up to 221 AUs. The first checkpoint is past the
        # longest filter, and checkpoints 15 and 17 land eight samples
        # before and after a 256-frame block boundary, respectively.
        period = 8840
        cuts = [(FRAMES - 1, 1), (15 * period, 513), (period - 1, 257),
                (17 * period, 1031), (period, 517), (38440, 1541), (0, 256)]
        cuts += [(WRAP + i * 65536 - 11, 617) for i in reversed(range(4))]
        cuts += [(FRAMES - 512, 512), (15 * period, 513)]
        for filters in FILTERS:
            with self.subTest(filters=filters):
                pcm = self.render(data, 'binaural', '--filters', filters)
                self.assertEqual(len(pcm), FRAMES * EARS.size)
                stats = self.check_ranges(data, pcm, 2, cuts, '--target', 'binaural',
                                          '--filters', filters, '--interval', '8821')
                self.assertEqual(stats['sample_rate'], 48000)
                self.assertEqual(stats['preroll_frames'], sum(start % period for start, _ in cuts))
                self.assertLess(stats['bytes_read'], len(data))

    def test_filter_selection(self):
        data = timeline()
        for mode, name in [(('--target', 'binaural'), 'unknown'), (('--target', '5.1'), 'oar-direct'),
                           (('--presentation', '3'), 'oar-ambient')]:
            with self.subTest(mode=mode, filters=name):
                self.invoke(data, '0 1', *mode, '--filters', name, reject=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('seek')
    parser.add_argument('renderer')
    parser.add_argument('--library', type=Path)
    args, remaining = parser.parse_known_args()
    BinauralSeekTests.seek = args.seek
    BinauralSeekTests.exe = args.renderer
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
        import ooa.scene
        BinauralSeekTests.library = ooa.Library(args.library)
    unittest.main(argv=[sys.argv[0], *remaining])
