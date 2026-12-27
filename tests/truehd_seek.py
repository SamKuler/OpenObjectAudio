# SPDX-License-Identifier: Apache-2.0
"""Compare indexed FBA reads with authored source columns and sequential renders."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from truehd_fourth import THREE, evolution, fourth, high_rate_vectors, matrix, minor
from truehd_render import INSTANT, LAYOUTS, RAMP_64, RenderCase, points, timeline
from truehd_matrix import EXPECT_FIR_STATE, predictor, rate_vector, six_channel, segment
from truehd_probe import SMPTE_TIMESTAMP, major, unit, word
from truehd_render_clock import FRAMES, WRAP, levels, stream


class SeekCase(RenderCase):
    def invoke(self, data, schedule, *options, reject=False, existing=None):
        with tempfile.TemporaryDirectory() as tmp:
            source, ranges, output = (Path(tmp) / name for name in ('input.thd', 'ranges.tsv', 'out.f32le'))
            source.write_bytes(data)
            ranges.write_text(schedule, encoding='ascii')
            if existing is not None:
                output.write_bytes(existing)
            result = subprocess.run([self.seek, *options, '--ranges', ranges, source, output],
                                    capture_output=True, text=True)
            if reject:
                self.assertIn(result.returncode, (1, 2), result.stderr)
                if existing is None:
                    self.assertFalse(output.exists())
                else:
                    self.assertEqual(output.read_bytes(), existing)
                return result.stderr
            self.assertEqual(result.returncode, 0, result.stderr)
            return output.read_bytes(), json.loads(result.stdout)

    def check_ranges(self, data, pcm, channels, cuts, *options):
        schedule = '\n'.join(f'{start}\t{count}' if i else f'{start} {count}'
                             for i, (start, count) in enumerate(cuts))
        actual, stats = self.invoke(data, schedule, *options)
        stride = 4 * channels
        self.assertEqual((stats['frames'] * stride, stats['channels'], stats['ranges']),
                         (len(pcm), channels, len(cuts)))
        self.assertGreater(stats['bytes_read'], 0)
        self.assertGreaterEqual(stats['indexing_ms'], 0)
        self.assertGreaterEqual(stats['ranges_ms'], 0)
        pos = 0
        for start, count in cuts:
            end = pos + count * stride
            self.assertEqual(actual[pos:end], pcm[start * stride:(start + count) * stride],
                             f'range at frame {start} for {count} frames')
            pos = end
        self.assertEqual(len(actual), pos)
        return stats


class SeekTests(SeekCase):
    @unittest.skipUnless('--layout-file' in sys.argv, 'requires the JSON layout reader')
    def test_custom_polar_ranges(self):
        # The LFE signal follows its role to the last column. The first
        # column is a separate LFE2 route and remains silent.
        speakers = [{'role': 'LFE2'}] + [
            {'id': 400 - i, 'azimuth': 5 * i - 155, 'elevation': 10, 'distance': 1.25} for i in range(62)
        ] + [{'role': 'LFE', 'azimuth': 0, 'elevation': -15}]
        data = timeline()
        with tempfile.TemporaryDirectory() as tmp:
            layout, source, output = (Path(tmp) / name for name in ('room.json', 'raw.thd', 'ref.f32le'))
            source.write_bytes(data)
            layout.write_text(json.dumps({'speakers': speakers}))
            args = ('--layout-file', layout)
            subprocess.run([self.exe, *args, source, output], check=True, capture_output=True)
            pcm = output.read_bytes()
            rows = list(struct.iter_unpack('<64f', pcm))
            self.assertTrue(all(row[0] == 0 for row in rows))
            self.assertGreater(max(abs(row[63]) for row in rows), 0.01)
            cuts = [(352, 1), (54, 66), (39, 49), (86, 75), (319, 34), (54, 66)]
            for profile in ((), ('--profile', 'ooa-polar-v1')):
                stats = self.check_ranges(data, pcm, 64, cuts, *profile, *args, '--interval', '40')
                self.assertEqual(stats['preroll_frames'], sum(start % 40 for start, _ in cuts))
                self.assertEqual((stats['target'], stats['native_profile']), ('custom', 6))
                order = stats['channel_order']
                self.assertEqual([s['custom_id'] for s in order], [s.get('id', 0) for s in speakers])
                self.assertEqual((order[0]['name'], order[-1]['name']), ('lfe2', 'lfe'))
                self.assertEqual((order[0]['polar'], order[1]['polar'], order[-1]['polar']),
                                 (None, [-155, 10, 1.25], [0, -15, 1]))
            # The last of 64 outputs must retain the LFE through sample 79
            # and after a checkpoint with no new metadata in the short tail.
            high = fourth(THREE, 0, rate=1, values=(64, 0, 0), steps=(14,) * 3,
                          extra=evolution(points(lfe=True), 0))
            high += minor(1, (-32, 0, 0), size=80, pad=63)
            ref = b''.join((bytes(63 * 4) + struct.pack('<f', level / 512)) * n for level, n in ((64, 80), (-32, 17)))
            stats = self.check_ranges(high, ref, 64, [(96, 1), (79, 3), (0, 97)], *args, '--interval', '80')
            self.assertEqual(stats['sample_rate'], 96000)
            # A metadata-clock offset of 8 in the second AU addresses
            # the very last valid sample of this custom output.
            delayed = fourth(THREE, 0, rate=1, values=(64, 0, 0), steps=(14,) * 3)
            delayed += minor(1, (-32, 0, 0), size=80, pad=63, extra=evolution(points(lfe=True), 8))
            self.check_ranges(delayed, bytes(96 * 64 * 4) + ref[-64*4:], 64, [(96, 1), (79, 18)],
                              *args, '--evolution-clock', 'metadata-48k', '--interval', '80')
            for incompatible in (('--target', '5.1'), ('--presentation', '3'), ('--profile', 'ooa-room-v1'),
                                 ('--filters', 'oar-direct'), ('--head-poses', layout), args):
                self.invoke(data, '0 1', *args, *incompatible, reject=True)
            layout.write_text(json.dumps({'speakers': [{'role': 'LFE2'}]}))
            self.invoke(data, '0 1', *args, reject=True)

    def test_smpte_file_checkpoints(self):
        # The index crosses multiple input buffers. Restore at later AUs
        # and at byte zero, where the first physical AU follows the stamp.
        data = stream(3200)
        pcm = b''.join(struct.pack('<3f', *(x / 512 for x in levels(i))) * 40 for i in range(80))
        self.check_ranges(SMPTE_TIMESTAMP + data, pcm, 3, [(3111, 89), (0, 66), (1239, 120), (3111, 89)],
                          '--presentation', '3', '--interval', '120')

    def test_interleaved_ac3_checkpoint_positions(self):
        from truehd_containers import interleave_ac3

        # Exercise a full cadence cycle, all five discontinuities, a short
        # last group, restores in both directions and an AU clock wrap.
        count = 201
        pcm = b''.join(struct.pack('<3f', *(x / 512 for x in levels(i))) * 40 for i in range(count))
        cuts = [(i * 40 - 11, 33) for i in (192, 77, 39, 116, 154, 77)]
        cuts += [(0, 1), (40 * count - 1, 1)]
        data = interleave_ac3(stream(count * 40))
        self.check_ranges(data, pcm, 3, cuts, '--stream', '0', '--presentation', '3', '--interval', '80')

    def test_copied_surround_bed_across_wrap(self):
        # Four restart intervals, starting 320 samples before clock wrap.
        data = bytearray()
        pcm = bytearray()
        for au in range(32):
            row = (au, -au, 40 + au, 80 + au, -80 - au)
            clock = (65536 - 320 + 40 * au) % 65536
            if au % 8 == 0:
                data += six_channel(11, row, time=clock)
            else:
                data += unit(b'', [segment(0, row[:2], time=None), segment(2, row[2:], time=None)],
                             input_timing=(clock - 40) % 65536)
            pcm += struct.pack('<5f', *(v / 2**23 for v in row)) * 40
        for index in ('1', '2'):
            self.check_ranges(data, pcm, 5, [(1180, 100), (313, 56), (0, 47), (313, 56)],
                              '--presentation', index, '--interval', '80', '--max-checkpoints', '4')

    @unittest.skipUnless('--measure' in sys.argv, 'optional 40.96 s random access comparison')
    def test_replay_cost(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        frames = 1966080
        data = stream(frames)
        pcm = self.render(data)
        # Four wraps, pending updates, interrupted ramps and distant nonaligned cuts.
        cuts = [(454853, 512), (1903660, 617), (789852, 512), (920620, 617),
                (982960, 512), (0, 512), (1946128, 512), (1286599, 512),
                (frames - 1, 1), (frames - 512, 512), (561710, 512), (1655737, 512),
                (1345797, 512), (1069421, 512), (93425, 512), (195367, 512),
                (38454, 53), (1535102, 512), (983041, 512), (55, 1),
                (68652, 617), (956713, 512), (38440, 1541), (3116, 617)]
        for budget in (1, 64, 128):
            stats = self.check_ranges(data, pcm, 6, cuts, '--target', '5.1', '--interval', '24000',
                                      '--max-checkpoints', str(budget))
            self.assertLessEqual(stats['checkpoints'], budget)
            if budget == 1:
                self.assertEqual(stats['preroll_frames'], sum(first for first, _ in cuts))
            else:
                self.assertLess(stats['bytes_read'], len(data))
            print(json.dumps({'budget': budget, 'source_bytes': len(data), **stats}))

    def test_native_rate_short_tail(self):
        for code, rate in ((0, 48000), (8, 44100), (1, 96000), (9, 88200), (2, 192000), (10, 176400)):
            with self.subTest(rate=rate):
                size = 40 << (code & 7)
                data, rows = rate_vector(code, size)
                pcm = b''.join(struct.pack('<6f', *(x / 2**23 for x in row)) for row in rows)
                stats = self.check_ranges(data, pcm, 6, [(size, 1), (0, size+1), (size-3, 4)],
                                          '--presentation', '1', '--interval', '27')
                self.assertEqual(stats['sample_rate'], rate)

    def test_fourth_96k(self):
        from truehd_containers import access_units, audible, edit_list, mp4

        # The final 17 frames depend on the matrix state from the first two
        # 80-frame AUs. Restore it both at a checkpoint and from the origin.
        data, raw = next((data, raw) for name, data, raw in high_rate_vectors() if name == 'delta-tail')
        pcm = b''.join(struct.pack('<f', int.from_bytes(raw[i:i+3], 'little', signed=True) / 2**23)
                       for i in range(0, len(raw), 3))
        mode = ('--presentation', '3', '--interval', '80')
        cuts = [(176, 1), (79, 83), (0, 177), (160, 17), (79, 83)]
        for limit in (1, 3):
            stats = self.check_ranges(data, pcm, 3, cuts, *mode, '--max-checkpoints', str(limit))
            self.assertEqual(stats['sample_rate'], 96000)
            self.assertEqual(stats['preroll_frames'], sum(i if limit == 1 else i % 80 for i, _ in cuts))
        self.invoke(data, '176 2', *mode, reject=True)

        # Repeat material across the 80-frame boundary after a silent edit.
        edits = edit_list((152, 25), (-1, 3), (71, 19))
        movie = mp4((access_units(data), 96000, None, 47), movie_clock=96000, rate=96000, elst=edits)
        expected = audible(pcm, [(152, 177), 3, (71, 90)], 12)
        self.check_ranges(movie, expected, 3, [(22, 19), (0, 47), (45, 2)], *mode)

    def test_render_96k(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        from truehd_native_rate import speaker96, speaker96_rows

        # AU 1 inherits the first route. AU 2 swaps the two objects for
        # the last 17 samples. Restore both routes across the clock wrap.
        data = speaker96()
        pcm = b''.join(struct.pack('<6f', *row) for row in speaker96_rows())
        cuts = [(176, 1), (95, 66), (79, 3), (160, 17), (0, 177), (95, 66)]
        mode = ('--target', '5.1', '--interval', '79')
        for limit in (1, 3):
            stats = self.check_ranges(data, pcm, 6, cuts, *mode, '--max-checkpoints', str(limit))
            self.assertEqual((stats['sample_rate'], stats['checkpoints']), (96000, limit))
            self.assertEqual(stats['preroll_frames'], sum(i if limit == 1 else i % 80 for i, _ in cuts))
        self.invoke(data, '176 2', *mode, reject=True)
        self.invoke(data, '0 1', '--target', 'binaural', reject=True)

    def test_pending_render_96k(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        # Signal the event in AU 0. At the next checkpoint it is pending,
        # at the following one the ramp is in flight and the AU ends early.
        timing = '0101' + '000' + '000001' + '1110001' + '1'
        payload = points('L', snap=True, timing=timing)
        values = (0, 64, 0)
        data = fourth(THREE, 0, rate=1, values=values, steps=(14,) * 3, extra=evolution(payload, 0))
        data += minor(1, values, size=80) + minor(2, values, size=80, pad=63)
        # Check the uninterrupted ramp from the origin before comparing
        # checkpoint reads against its exact float32 samples.
        pcm, _ = self.invoke(data, '0 177', '--target', '5.1', '--max-checkpoints', '1')
        # (16 + 32) and 64 OAMD ticks become 96 and 128 PCM frames.
        self.compare(pcm, [(max(0, i - 95) / 129 / 8, 0, 0, 0, 0, 0) for i in range(177)])
        cuts = [(160, 17), (80, 17), (95, 66), (176, 1)]
        stats = self.check_ranges(data, pcm, 6, cuts, '--target', '5.1', '--interval', '80')
        self.assertEqual(stats['preroll_frames'], sum(start % 80 for start, _ in cuts))

    def test_evolution_clock(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        # First event has an inner 16-tick delay. The next event takes
        # over the first payload's coverage at AU 2 plus the outer offset.
        left = points('L', snap=True, timing='0101' + INSTANT[2:])
        right = points(None, 'R', snap=True)
        values = (0, -64, 32)
        mode = ('--target', '5.1')
        for rate, size in ((0, 40), (1, 80)):
            for clock, scale in (('pcm', 1), ('metadata-48k', size // 40)):
                with self.subTest(rate=rate, clock=clock):
                    start, swap = 16 * scale + 16 * (size // 40), 2 * size + 16 * scale
                    data = fourth(THREE, 0, rate=rate, values=values, steps=(14,) * 3,
                                  extra=evolution(left, 16, duration=2 * size // scale))
                    data += minor(1, values, size=size)
                    data += minor(2, values, size=size, pad=7, extra=evolution(right, 16))
                    end = 3 * size - 7
                    pcm = bytes(24 * start) + struct.pack('<6f', -1/8, 0, 0, 0, 0, 0) * (swap - start)
                    pcm += struct.pack('<6f', 0, 1/16, 0, 0, 0, 0) * (end - swap)
                    cuts = [(swap-1, 2), (size, 1), (start-1, 2), (0, end)]
                    self.check_ranges(data, pcm, 6, cuts, *mode, '--evolution-clock', clock, '--interval', str(size))
                    if rate:
                        # A different clock breaks duration continuity even
                        # for a read that ends before the second payload.
                        other = 'pcm' if clock == 'metadata-48k' else 'metadata-48k'
                        self.invoke(data, '0 1', *mode, reject=True)
                        self.invoke(data, '0 1', *mode, '--evolution-clock', other, reject=True)
        for target in (('--presentation', '3'), ('--target', 'binaural')):
            self.invoke(timeline(), '0 1', *target, '--evolution-clock', 'metadata-48k', reject=True)

    def test_explicit_fir_state(self):
        # Column 0 runs x[n] = 2x[n-1] - x[n-2] + 1. A seed (newest, older)
        # gives x[k] = newest + (k+1)(newest-older) + (k+1)(k+2)/2.
        def series(newest, older, count):
            return [newest + (k+1) * (newest-older) + (k+1) * (k+2) // 2 for k in range(count)]

        def fir(*state):
            return predictor([256, -128], scale=1, state=state or None)

        def fold(rows):
            check = 0
            for row in rows:
                for column, sample in enumerate(row):
                    for byte in ((sample & 0xffffff) << column).to_bytes(4, 'little'):
                        check ^= byte
            return check

        def stream(restart_filter, after):
            header = major('', 0x3c, 0, 2)
            rest = (-5, 6, 7, -8)
            # AU 1 depends on AU 0, then its second block replaces the history.
            left = series(-3, 9, 48) + series(50, -20, 320 - 48)
            rows = [(x, -4, *rest) for x in left]
            units = [unit(header, [segment(0, (1, -4), filters={(0, 0): (fir(-3, 9), '0')}),
                                   segment(2, rest)], input_timing=65496)]
            units += [unit(b'', [segment(0, (1, -4), time=None, lengths=(8, 32),
                                         filters={(1, 0): (fir(50, -20), '0')}),
                                 segment(2, rest, time=None)], input_timing=0)]
            # Keep the eight-AU minimum distance between file restart points.
            for i in range(2, 8):
                units.append(unit(b'', [segment(0, (1, -4), time=None), segment(2, rest, time=None)],
                                  input_timing=40 * (i - 1)))
            # The restart clears the carried history. The minor AU ends 13
            # samples early, so 67 of the 80 restarted samples remain.
            units += [unit(header, [segment(0, (1, -4), time=320, filters={(0, 0): (restart_filter, '0')}),
                                    segment(2, rest, time=320, check=fold(rows))], input_timing=280)]
            trim = word(0xd234) + word(0xe000 + 13)
            units += [unit(b'', [segment(0, (1, -4), time=None) + trim, segment(2, rest, time=None) + trim],
                           input_timing=320)]
            rows += [(x, -4, *rest) for x in after[:67]]
            return units, b''.join(struct.pack('<6f', *(v / 2**23 for v in row)) for row in rows)

        units, pcm = stream(fir(-11, 4), series(-11, 4, 67))
        data = b''.join(units)
        if not EXPECT_FIR_STATE:
            reason = self.invoke(data, '0 1', '--presentation', '1', reject=True)
            self.assertIn('unsupported_filter_state', reason)
            return
        cuts = [(0, 387), (340, 30), (47, 3), (319, 68), (360, 27), (5, 1), (386, 1)]
        for limit in (10, 1):
            with self.subTest(limit=limit):
                stats = self.check_ranges(data, pcm, 6, cuts, '--presentation', '1', '--interval', '40',
                                          '--max-checkpoints', str(limit))
                # Verify the read actually restores snapshots instead of replaying from byte zero.
                expected = sum(start % 40 if limit > 1 else start for start, _ in cuts)
                self.assertEqual(stats['preroll_frames'], expected)
        # A file that starts at the second restart needs only its seed.
        self.check_ranges(b''.join(units[8:]), pcm[320*24:], 6, [(0, 67), (41, 26)], '--presentation', '1')
        # Without a seed the restarted filter starts from zero history.
        units, pcm = stream(fir(), series(0, 0, 67))
        self.check_ranges(b''.join(units), pcm, 6, [(0, 387), (330, 57)], '--presentation', '1')

    def test_presentations(self):
        data = fourth(assignment=[*range(1, 12), 0])
        for presentation, channels in enumerate((2, 6, 8, 12)):
            with self.subTest(presentation=presentation):
                # API signal order retains side before rear in presentation 2.
                levels = [12, *range(1, 12)] if presentation == 3 else range(1, channels + 1)
                row = struct.pack(f'<{channels}f', *(x / 2**23 for x in levels))
                stats = self.check_ranges(data, row * 40, channels, [(0, 40)], '--presentation', str(presentation))
                self.assertEqual(stats['bytes_read'], len(data))

    def test_matrix_history_and_checkpoint_budget(self):
        values = (-65, -22, 33)
        controls = matrix([(2, 15, -1, 0, {0: 0})], [1], precision=3)
        data = fourth(THREE, 0, values=values, steps=(14, 0, 0), controls=controls)
        data += b''.join(minor(i, values) for i in range(1, 21))
        # One 2^-19 increment acts on -65 * 2^14. The next AU advances
        # by exactly -65/32, while the in-AU ramp uses floor(-65/32) = -3.
        pcm = b''.join(struct.pack('<3f', -65/512, -22 / 2**23,
                                   ((-65 * au * 1024 - 3 * i * 819) // 32768) / 2**23)
                       for au in range(21) for i in range(40))
        cuts = [(839, 1), (319, 89), (0, 1), (400, 42), (319, 89), (798, 42)]
        dense = sum(start % 40 for start, _ in cuts)
        replay = sum(start for start, _ in cuts)
        for limit in (32, 3, 1):
            with self.subTest(limit=limit):
                stats = self.check_ranges(data, pcm, 3, cuts, '--presentation', '3', '--interval', '40',
                                          '--max-checkpoints', str(limit))
                self.assertLessEqual(stats['checkpoints'], limit)
                if limit == 1:
                    self.assertEqual(stats['preroll_frames'], replay)
                elif limit == 3:
                    self.assertGreater(stats['preroll_frames'], dense)
                    self.assertLess(stats['preroll_frames'], replay)
                else:
                    self.assertEqual(stats['preroll_frames'], dense)

    def test_invalid_requests_and_output_ownership(self):
        data = timeline()
        mode = ('--presentation', '3')
        # The final major sync drops seven of its 40 coded samples.
        pcm = b''.join(struct.pack('<3f', 64 / 512, -96 / 512, (32 + i // 40) / 512) for i in range(353))
        self.check_ranges(data, pcm, 3, [(352, 1), (318, 35)], *mode, '--interval', '47')
        for schedule in ('', '0 0', '-1 1', '0 1 2', '0 1\n353 1', '352 2', '1 18446744073709551615'):
            with self.subTest(schedule=schedule):
                self.invoke(data, schedule, *mode, reject=True)
        for option in ('--interval', '--max-checkpoints'):
            with self.subTest(option=option):
                self.invoke(data, '0 1', *mode, option, '0', reject=True)
        self.invoke(data[:-1], '0 1', *mode, reject=True)
        self.invoke(data, '0 1', *mode, existing=b'previous PCM', reject=True)

    def test_interrupted_ramp_and_short_final_au(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        payload = points('L', timing=RAMP_64)
        data = timeline(last_extra=evolution(payload, 32))
        cuts = [(352, 1), (54, 66), (39, 49), (86, 75), (319, 34), (352, 1)]
        for target, speakers in LAYOUTS.items():
            with self.subTest(target=target):
                self.check_ranges(data, self.render(data, target), len(speakers.split()), cuts,
                                  '--target', target, '--interval', '40')
        # The last AU carries 33 valid samples. Even a request at the
        # beginning must reject a metadata update one sample past EOF.
        late = timeline(last_extra=evolution(payload, 33))
        self.invoke(late, '0 1', '--target', '5.1', reject=True)

    def test_sparse_events_and_clock_wraps(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        data = stream()
        # At the restart at 38440 a change for frame 38455 is already pending.
        cuts = [(FRAMES - 1, 1), (38440, 1541), (0, 56)]
        cuts += [(WRAP + i * 65536 - 11, 617) for i in reversed(range(4))]
        stats = self.check_ranges(data, self.render(data), 6, cuts, '--target', '5.1',
                                  '--interval', '1240', '--max-checkpoints', '192')
        self.assertLess(stats['bytes_read'], len(data))
        self.assertLess(stats['preroll_frames'], len(cuts) * 1240)

    def test_omitted_outer_offset(self):
        if not self.exe:
            self.skipTest('speaker rendering disabled')
        row = struct.pack('<6f', 2 / 2**23, 0, 0, 0, 0, 0)
        for code, frames in ((0, 40), (1, 80)):
            data = fourth(THREE, 0, rate=code, extra=evolution(points('L', snap=True), None))
            self.invoke(data, '0 1', '--target', '5.1', reject=True)
            self.check_ranges(data, row * frames, 6, [(frames - 1, 1), (17, 2)],
                              '--target', '5.1', '--assume-au-offset')


if __name__ == '__main__':
    if '--layout-file' in sys.argv:
        sys.argv.remove('--layout-file')
    if '--measure' in sys.argv:
        sys.argv.remove('--measure')
    SeekTests.seek = sys.argv.pop(1)
    SeekTests.exe = sys.argv.pop(1) if len(sys.argv) > 1 else None
    unittest.main()
