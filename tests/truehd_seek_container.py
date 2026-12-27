# SPDX-License-Identifier: Apache-2.0
"""Indexed container reads. Add --isf for expanded rooms, --binaural for filters and --ffmpeg for 192 kHz compatibility beds."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest

from cli_tests import ebml, matroska_tracks, mkv_audio
from truehd_containers import (access_units, audible, clock, cut, edit_list, fourth_96k_cases,
                               matroska, mp4, segmented_track)
from truehd_eight import surround
from truehd_fourth import THREE, evolution, fourth, minor
from truehd_fragmented import COVERED_RUNS, covered_movie96, fragment, initialization, retimed, split_fragments
from truehd_matrix import rate_vector
from truehd_pcm import encode
from truehd_render import INSTANT, LAYOUTS, RAMP_64, points, timeline
from truehd_render_clock import levels, stream
from truehd_render_isf import EXPANDED, mixed_stimulus
from truehd_seek import SeekCase


class ContainerSeekTests(SeekCase):
    def setUp(self):
        raw = timeline(last_extra=evolution(points('L', timing=RAMP_64), 16))
        self.units = access_units(raw)
        slots = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(353))
        self.references = [(slots, 3, '--presentation', '3'), (self.render(raw), 6, '--target', '5.1')]
        if self.binaural:
            self.references.append((self.render(raw, 'binaural'), 2, '--target', 'binaural'))

    def check(self, data, spans, ranges, *selection):
        for pcm, channels, mode, value in self.references:
            with self.subTest(mode=mode, value=value):
                self.check_ranges(data, audible(pcm, spans, 4 * channels), channels, ranges, mode, value,
                                  *selection, '--interval', '80', '--max-checkpoints', '12')

    def test_render_96k_edits(self):
        # The only OAMD update precedes the edited timeline. Recover the
        # assignment for the final partial AU and the repeated MP4 range.
        extra = evolution(points('L', 'R', lfe=True, snap=True), 0)
        for name, data, signals, scale in fourth_96k_cases(extra=extra):
            if scale is None:
                continue
            with self.subTest(container=name):
                pcm = b''.join(struct.pack('<6f', a / 2**23, b / 2**23, 0, low / 2**23, 0, 0)
                               for low, a, b in signals)
                cuts = [(len(signals) - 1, 1), (61, 48), (0, len(signals)), (61, 48)]
                stats = self.check_ranges(data, pcm, 6, cuts, '--target', '5.1', '--interval', '80')
                self.assertEqual(stats['sample_rate'], 96000)

    def test_duration_with_omitted_zero_offsets(self):
        # AU 1 swaps at source sample 94. AU 2 omits its zero outer offset,
        # then waits 8 inner ticks to switch back at the last valid sample, 176.
        values = (32, 96, -64)
        direct = points('L', 'R', lfe=True, snap=True)
        swapped = points('R', 'L', lfe=True, snap=True)
        delayed = points('L', 'R', lfe=True, snap=True, timing='0100' + INSTANT[2:])
        a = struct.pack('<6f', 96/512, -64/512, 0, 32/512, 0, 0)
        b = struct.pack('<6f', -64/512, 96/512, 0, 32/512, 0, 0)
        edits = edit_list((155, 25), (-1, 3), (89, 88))
        expected = b*21 + a + bytes(3*24) + a*5 + b*82 + a
        for clock, scale in [('pcm', 1), ('metadata-48k', 2)]:
            def movie(delta=0):
                first = evolution(direct, None, duration=94//scale)
                second = evolution(swapped, 14//scale, duration=82//scale + delta)
                last = evolution(delayed, None)
                units = [fourth(THREE, 0, rate=1, values=values, steps=(14,)*3, extra=first),
                         minor(1, values, size=80, extra=second), minor(2, values, size=80, extra=last, pad=63)]
                return mp4((units, 96000, None, 116), rate=96000, movie_clock=96000, elst=edits)

            with self.subTest(clock=clock):
                options = ('--evolution-clock', clock)
                data = movie()
                self.render(data, '5.1', *options, error='missing_oamd_offset')
                self.render(data, '5.1', '--assume-au-offset', error='unsupported_oamd_clock')
                options += ('--assume-au-offset',)
                self.assertEqual(self.render(data, '5.1', *options), expected)
                self.check_ranges(data, expected, 6, [(110, 3), (19, 14), (0, 113), (19, 14)],
                                  '--target', '5.1', '--interval', '80', *options)
                for delta in (-1, 1):
                    self.render(movie(delta), '5.1', *options, error='unsupported_oamd_duration')

    def test_covered_replays_across_nonzero_fragments(self):
        for clock, times in [('pcm', (7, 893, 2249)), ('metadata-48k', (14, 906, 2258))]:
            raw, movie = covered_movie96(clock, repeat=True)
            options = ('--evolution-clock', clock)
            linear = self.render(raw, '5.1', *options)
            self.assertEqual(len(linear), 3137 * 24)
            # A 64-tick ramp takes 129 source samples at 96 kHz. The
            # middle event swaps L and R; the last restores direct routing.
            def gain(i, start):
                return min(1, max(0, i - start + 1) / 129)

            for i, row in enumerate(struct.iter_unpack('<6f', linear)):
                lfe, left, right = (v / 512 for v in levels(i // 80))
                level = gain(i, times[0])
                swap = gain(i, times[1]) - gain(i, times[2])
                direct = level - swap
                expected = (direct * left + swap * right, direct * right + swap * left, 0, level * lfe, 0, 0)
                if any(abs(x - y) > 1e-7 for x, y in zip(row, expected)):
                    self.fail(f'{clock} at {i}: {row} vs {expected}')
            for layout in (['5.1', 'binaural'] if self.binaural else ['5.1']):
                with self.subTest(clock=clock, layout=layout):
                    flags = options
                    channels = 6
                    ref = linear
                    if layout == 'binaural':
                        flags += ('--binaural-96k',)
                        channels = 2
                        ref = self.render(raw, layout, *flags)
                    runs = COVERED_RUNS[layout]
                    pcm = audible(ref, runs, 4 * channels)
                    self.assertEqual(self.render(movie, layout, *flags), pcm)
                    length = len(pcm) // (4 * channels)
                    cuts = [(length - 1, 1), (0, length)]
                    edge = 0
                    for run in runs[:-1]:
                        edge += run if isinstance(run, int) else run[1] - run[0]
                        cuts.append((edge - 1, 2))
                    stats = self.check_ranges(movie, pcm, channels, cuts, '--target', layout, *flags,
                                              '--interval', '40', '--max-checkpoints', '7')
                    self.assertGreater(stats['preroll_frames'], 0)
                    if layout == 'binaural':
                        self.assertEqual((stats['source_first_sample'], stats['source_frames'],
                                          stats['delay_samples']), (65521, 3137, 295))

    def test_laced_blocks(self):
        # Opposite cuts on adjacent Blocks remove [72, 216). A repeated
        # read crosses the hole after a backward seek through both ramps.
        u = self.units
        gap = matroska((0, u[:3], 1_000_000, 'xiph', 3), (3, u[3:8], -2_000_000, 'fixed', 4), (7, u[8], 0))
        self.check(gap, [(0, 72), (216, 353)], [(208, 1), (63, 40), (0, 56), (63, 40), (176, 33)])
        # Leading DiscardPadding overlaps CodecDelay. The next Block packs
        # three AUs in one packet and ends with seven codec padding samples.
        lead = matroska((0, u[:6], -1_000_000, 'ebml', 5), (5, b''.join(u[6:]), 0), delay=2_000_000)
        self.check(lead, [(96, 353)], [(140, 10), (240, 17), (0, 57), (144, 1), (140, 10)])

    def test_split_access_units(self):
        # Packets end inside AUs 1, 3, 5 and in the restart AU 8. The byte
        # map spans packets, and each checkpoint stays on an AU boundary.
        raw = b''.join(self.units)
        o = [sum(map(len, self.units[:i])) for i in range(len(self.units))]
        pieces, frames = cut(raw, o[1] + 1, o[3] + 400, o[5] + 9, o[8] + 6)
        ms = clock(frames)
        ranges = [(208, 1), (41, 40), (0, 56), (315, 38), (41, 40)]
        lace = matroska((0, pieces[:3], 0, 'xiph', None), *[(t, piece, 0) for t, piece in zip(ms[3:], pieces[3:])])
        self.check(lace, [(0, 353)], ranges)
        edits = (40, 60), (200, 50), (40, 60)
        # Every MP4 sample holds an AU start, so each has a positive duration.
        pieces, frames = cut(raw, o[1] + 1, o[3] + 400, o[5] + 9, o[7] + 6)
        movie = mp4((pieces, 48000, None, 170, frames), elst=edit_list(*edits))
        self.check(split_fragments(self.units, scale=10000), [(0, 353)], ranges)
        for data in (movie, split_fragments(self.units, edits=edit_list(*edits))):
            self.check(data, [(40, 100), (200, 250), (40, 100)], [(169, 1), (50, 70), (0, 170), (105, 20)])

    def test_matroska_segments(self):
        data, second = segmented_track(self.units)
        self.check(data, [(96, 353)], [(256, 1), (0, 257), (100, 97)], '--segment', '0')
        # Segment-local frame 256 resumes at source frame 400. The first
        # four AUs share one packet, then six laces share a Block position.
        for first, channels, mode, target in self.references:
            with self.subTest(mode=mode, target=target):
                if mode == '--target':
                    raw = self.render(second, target)
                else:
                    raw = b''.join(struct.pack('<3f', 32/512, (64 + i//40)/512, 16/512) for i in range(560))
                stride = 4 * channels
                audible = raw[48*stride:304*stride] + raw[400*stride:]
                result = self.check_ranges(data, audible, channels, [(415, 1), (253, 6), (0, 416), (253, 6)],
                                           mode, target, '--stream', '0', '--segment', '1', '--interval', '80')
                self.assertEqual((result['segment'], result['segment_pts'], result['time_base']),
                                 (1, 171, [1, 1000]))
                joined = first[96*stride:] + audible
                ranges = [(672, 1), (251, 10), (0, 673), (256, 2), (251, 10)]
                result = self.check_ranges(data, joined, channels, ranges, mode, target, '--segment', 'all',
                                           '--interval', '40', '--max-checkpoints', '2')
                self.assertEqual(result['segments'], [dict(first=0, frames=257, segment_pts=123),
                                                      dict(first=257, frames=416, segment_pts=171)])
                self.assertLessEqual(result['checkpoints'], 2)
        self.invoke(data, '0 1\n415 2', '--target', '5.1', '--segment', '1', reject=True)
        self.invoke(data, '0 1', '--target', '5.1', '--segment', '2', reject=True)

    def test_joined_96k_clock_and_empty_programme(self):
        # The output clock restarts before each decimation. The first
        # programme has 303 source samples, the last has 319.
        def programme(values, swap, offset, pad):
            positions = ('R', 'L') if swap else ('L', 'R')
            extra = evolution(points(*positions, lfe=True, snap=True), offset)
            return [fourth(THREE, 0, rate=1, values=values, steps=(14,)*3, extra=extra),
                    minor(1, values, size=80), minor(2, values, size=80), minor(3, values, size=80, pad=pad)]

        first = programme((32, 96, -64), False, 7, 17)
        last = programme((-48, -16, 80), True, 9, 1)
        middle = [fourth(THREE, 0, rate=1)] + [minor(i, (1, 2, 3), size=80) for i in range(1, 6)]
        track = mkv_audio(b'A_TRUEHD', channels=8, rate=96000, codec_delay_ns=31_250)
        # Three samples of track delay, six fully trimmed AUs, then a
        # seven-sample leading cut. Split the final restart across laces.
        data = matroska_tracks([track], [(1, 0, first, 0, 'ebml', None),
            (1, 40, b''.join(middle), 5_000_000),
            (1, 90, [last[0][:9], last[0][9:], *last[1:]], -72_917, 'xiph', None)])
        for name, factor in [('pcm', 1), ('metadata-48k', 2)]:
            flags = ('--evolution-clock', name)
            a = struct.pack('<6f', 96/512, -64/512, 0, 32/512, 0, 0)
            b = struct.pack('<6f', 80/512, -16/512, 0, -48/512, 0, 0)
            room = bytes(24 * (7*factor-3)) + a * (303-7*factor)
            room += bytes(24 * (9*factor-7)) + b * (319-9*factor)
            for target in (['5.1', 'binaural'] if self.binaural else ['5.1']):
                with self.subTest(target=target, clock=name):
                    options = flags
                    channels, boundary, total, pcm = 6, 300, 612, room
                    if target == 'binaural':
                        options += ('--binaural-96k',)
                        channels, boundary, total = 2, 150, 306
                        pcm = self.render(b''.join(first), target, *options)[2*8:]
                        pcm += self.render(b''.join(last), target, *options)[4*8:]
                    cuts = [(boundary, 21), (boundary-1, 17), (total-1, 1), (0, total), (boundary-1, 17)]
                    result = self.check_ranges(data, pcm, channels, cuts, '--segment', 'all',
                                               '--target', target, *options)
                    self.assertEqual([s['frames'] for s in result['segments']], [boundary, 0, total-boundary])
                    if target == 'binaural':
                        self.assertEqual((result['source_frames'], result['sample_rate']), (1102, 48000))

    def test_joined_programme_scope(self):
        # A distant request needs only the selected programme's object
        # renderer. The preceding programme has source signals but no OAMD.
        earlier = fourth(THREE, 0) + b''.join(minor(i, (1, 2, 3)) for i in range(1, 120))
        final = fourth(THREE, 0, values=(32, 96, -64), steps=(14,)*3,
                       extra=evolution(points('L', 'R', lfe=True, snap=True), 0))
        data = matroska((0, earlier, 0), (170, final, 0))
        flags = ('--target', '5.1', '--segment', 'all')
        raw, stats = self.invoke(data, '4800 1', *flags)
        self.assertEqual(raw, struct.pack('<6f', 96/512, -64/512, 0, 32/512, 0, 0))
        self.assertEqual(stats['bytes_read'], len(final))
        self.invoke(data, '4800 1\n0 1', *flags, reject=True)
        self.invoke(data, '4800 41', *flags, reject=True)
        self.invoke(data, '0 1', *flags, '--segment', '1', reject=True)
        self.invoke(mp4(([final], 48000, None, 40)), '0 1', *flags, reject=True)
        # Equal width, different slot zero: LFE vs the first dynamic signal.
        changed = matroska((0, final, 0), (40, fourth('1f9e2800', 0), 0))
        raw, _ = self.invoke(changed, '40 1', '--segment', 'all', '--presentation', '3')
        self.assertEqual(raw, struct.pack('<3f', 1/2**23, 2/2**23, 3/2**23))
        self.invoke(changed, '39 2', '--segment', 'all', '--presentation', '3', reject=True)

    def test_joined_partial_last_au(self):
        flags = ('--target', '5.1', '--segment', 'all')
        values = (32, 96, -64)
        active = struct.pack('<6f', 96/512, -64/512, 0, 32/512, 0, 0)
        payload = points('L', 'R', lfe=True, snap=True)

        def unit(offset, duration=None):
            return fourth(THREE, 0, values=values, steps=(14,)*3, extra=evolution(payload, offset, duration=duration))

        # Matroska hides the last sample, but the update there is valid.
        self.check_ranges(matroska((0, unit(39), 0)), bytes(39*24) + active, 6,
                          [(0, 1), (39, 1), (0, 40)], *flags)
        self.check_ranges(matroska((0, unit(39), 20_833)), bytes(39*24), 6, [(0, 39)], *flags)
        self.check_ranges(matroska((0, unit(0, 40), 20_833)), active * 39, 6, [(0, 39)], *flags)
        for invalid, reason in [(unit(40), 'oamd_update_out_of_range'), (unit(41), 'oamd_update_out_of_range'),
                                (unit(0, 41), 'unsupported_oamd_duration')]:
            for trim, count in [(0, 1), (20_833, 39)]:
                data = matroska((0, invalid, trim))
                self.assertIn(reason, self.invoke(data, f'0 {count}', *flags, reject=True))

        # The final AU straddles two laces and the 16 KiB input window.
        # Its update falls in encoder padding. Prefetch alone must not
        # reject the preceding sample. Headphone playback adds lookahead.
        prefix = unit(0) + b''.join(minor(i, values) for i in range(1, 20))
        last = minor(20, values, extra=evolution(payload, 33), pad=7)
        data = matroska((0, [prefix, last[:9], last[9:]], 0, 'xiph', None))
        self.assertEqual(self.invoke(data, '799 1', *flags)[0], active)
        self.assertIn('oamd_update_out_of_range', self.invoke(data, '799 1\n800 1', *flags, reject=True))
        if self.binaural:
            ears = ('--target', 'binaural', '--segment', 'all')
            self.invoke(data, '544 1', *ears)
            self.assertIn('oamd_update_out_of_range', self.invoke(data, '545 1', *ears, reject=True))

    def test_joined_compatibility_clocks(self):
        # The last minor AU has just one valid sample. The predictor
        # starts over at the next programme on both rate families.
        for code, hz in [(0, 48000), (8, 44100)]:
            for shift in range(3):
                rate, length = hz << shift, 40 << shift
                with self.subTest(rate=rate):
                    raw, rows = rate_vector(code + shift, length)
                    track = mkv_audio(b'A_TRUEHD', channels=6, rate=rate)
                    data = matroska_tracks([track], [(1, 0, raw, 0), (1, 42, raw, 0)])
                    pcm = b''.join(struct.pack('<6f', *(v / 2**23 for v in row)) for row in rows)
                    cuts = [(length, 2), (0, 2 * len(rows)), (length, 2)]
                    result = self.check_ranges(data, pcm * 2, 6, cuts, '--presentation', '1', '--segment', 'all')
                    self.assertEqual(result['sample_rate'], rate)

    def test_fragment_media_timebase(self):
        # Media ticks run at 10 kHz. The two output splices revisit the
        # restart and interrupt the earlier object gain transition.
        data = retimed(self.units, 10000, edits=edit_list((63, 40), (-1, 5), (12, 66), (66, 26)))
        self.check(data, [(303, 343), 5, (58, 124), (317, 343)],
                   [(109, 24), (0, 60), (41, 4), (17, 65), (109, 24)])

    def test_distinct_fourteen_channel_routes(self):
        # A splice replays a location update. Both targets have stride 56,
        # but the first source addresses a different speaker in each.
        for target, speaker, channel in [('7.1.6', 'Tsl', 10), ('9.1.4', 'Lw', 8)]:
            first = evolution(points(speaker, 'Tbr', snap=True), 0)
            second = evolution(points('Tbr', speaker, snap=True), 0)
            values = (64, 96, -32)
            units = [fourth(THREE, 0, values=values, steps=(14, 14, 14), extra=first),
                     minor(1, values, extra=second), minor(2, values)]

            def row(left, right):
                pcm = [0.] * 14
                pcm[channel], pcm[-1] = left / 512, right / 512
                return struct.pack('<14f', *pcm)

            a, b = row(96, -32), row(-32, 96)
            movie = mp4((units, 48000, None, 96), elst=edit_list((48, 48), (16, 48)))
            fragments = initialization(movie) + fragment(1, (1, 0, units[:1])) + fragment(2, (1, 40, units[1:]))
            mkv = matroska((0, units, 500000, 'xiph', 3))
            for carrier, data, expected in [('mp4', movie, b*48 + a*24 + b*24),
                                            ('fmp4', fragments, b*48 + a*24 + b*24),
                                            ('mkv', mkv, a*40 + b*56)]:
                with self.subTest(target=target, carrier=carrier):
                    self.check_ranges(data, expected, 14, [(95, 1), (35, 42), (0, 96), (35, 42)],
                                      '--target', target, '--interval', '40')

    @unittest.skipUnless('--isf' in sys.argv, 'optional ISF coefficients')
    def test_overlap_profile_edits(self):
        # The second gain ramp starts at frame 331, after the coded channels
        # rotate at 320. MP4 replays the restart and MKV trims its lead-in.
        raw, _ = mixed_stimulus()
        units = access_units(raw)
        spans = [(290, 530), (80, 200), (310, 361)]
        edits = [(a, b - a) for a, b in spans]
        movie = mp4((units, 48000, None, sum(n for _, n in edits)), elst=edit_list(*edits))
        parts = initialization(movie) + fragment(1, (1, 0, units[:8])) + fragment(2, (1, 320, units[8:]))
        laced = matroska((0, units[:8], 500000, 'xiph', 7), (7, units[8:], 0, 'xiph', 7))
        profile = ('--profile', 'ooa-isf-overlap-v1')
        for target in EXPANDED:
            roles = LAYOUTS[target].split()
            channels = len(roles)
            linear = self.render(raw, target, *profile)
            for carrier, data, cuts, restart in [('mp4', movie, spans, 30), ('fmp4', parts, spans, 30),
                                                ('mkv', laced, [(0, 296), (320, 640)], 296)]:
                with self.subTest(target=target, carrier=carrier):
                    pcm = audible(linear, cuts, 4 * channels)
                    samples = list(struct.iter_unpack(f'<{channels}f', pcm))
                    for i, role in enumerate(roles):
                        if role in ('Lw', 'Rw', 'Tsl', 'Tsr'):
                            self.assertTrue(any(row[i] for row in samples), role)
                    # Resume inside the ramp, then cross its start twice from a previous checkpoint.
                    around = (restart - 7, 84)
                    ranges = [(len(samples) - 1, 1), (restart + 13, 45), around, (0, len(samples)), around]
                    self.check_ranges(data, pcm, channels, ranges, '--target', target, *profile, '--interval', '80')

    def test_mapped_runs(self):
        # Discard one millisecond per two-AU Block. A single continuous
        # read must only restore one decoder and walk across all cuts.
        u = self.units
        data = matroska((0, u[0]+u[1], 1_000_000), (2, u[2]+u[3], 1_000_000),
                        (3, u[4]+u[5], 1_000_000), (5, b''.join(u[6:]), 0))
        spans = [(0, 32), (80, 112), (160, 192), (240, 353)]
        pcm = self.references[1][0]
        result = self.check_ranges(data, b''.join(pcm[a*24:b*24] for a, b in spans),
                                   6, [(0, 209)], '--target', '5.1')
        self.assertEqual(result['preroll_frames'], 0)
        if self.binaural:
            # The 255-frame filter delay already covers each 48-frame
            # gap. Restoring every 80 frames would reread those same AUs.
            ears = self.references[2][0]
            audible = b''.join(ears[a*8:b*8] for a, b in spans)
            result = self.check_ranges(data, audible, 2, [(0, 209)], '--target', 'binaural', '--interval', '80')
            self.assertEqual(result['bytes_read'], sum(map(len, u)))

        # Each cut here discards the final sample of an already decoded
        # AU. Even with one snapshot per AU, the read stays sequential.
        data = matroska(*[(round(5*i/6), unit, 20833) for i, unit in enumerate(u)])
        audible = b''.join(pcm[i*24:(i+39)*24] for i in range(0, 320, 40)) + pcm[320*24:]
        result = self.check_ranges(data, audible, 6, [(0, len(audible)//24)], '--target', '5.1',
                                   '--interval', '40')
        self.assertEqual(result['bytes_read'], sum(map(len, u)))

    def test_long_discarded_span(self):
        # Only the first and last Blocks survive. The second half of
        # this two-frame request can resume inside the omitted span.
        raw = stream(24 * 240)
        u = access_units(raw)
        data = matroska(*[(5*i, b''.join(u[6*i:6*i+6]), 5_000_000 if 0 < i < 23 else 0)
                           for i in range(24)])
        for _, channels, mode, target in self.references:
            if mode != '--target':
                continue
            with self.subTest(target=target):
                pcm = self.render(raw, target)
                length = 240 * channels * 4
                audible = pcm[:length] + pcm[-length:]
                result = self.check_ranges(data, audible, channels, [(239, 2)], '--target', target,
                                           '--interval', '2400')
                self.assertLess(result['bytes_read'], len(raw) // 2)

    def test_header_stripping_seek(self):
        # A random read of the first AU crosses two physical file ranges.
        raw = b''.join(self.units)
        encoding = ebml('6d80', ebml('6240', ebml('5034',
                        ebml('4254', b'\x03') + ebml('4255', raw[:2]))))
        data = matroska_tracks([mkv_audio(b'A_TRUEHD', channels=8) + encoding],
                               [(1, 0, raw[2:], 0)])
        self.assertEqual(self.render(data), self.references[1][0])
        self.check(data, [(0, 353)], [(161, 101), (1, 10), (0, 353)])

    def test_selected_mp4_edit(self):
        short, u = [surround()], self.units
        plain = mp4((short, 48000, None, 40), (u, 90000, 72, 264))
        init = initialization(mp4((short, 48000, None, 0), (u, 48000, 72, 264)), tracks=2)
        # The first two AUs and the third lie on opposite sides of track 1's run.
        parts = [fragment(1, (2, 0, u[:2]), (1, 0, short), (2, None, u[2:3])),
                 fragment(2, (2, 120, u[3:6])), fragment(3, (2, 240, u[6:]))]
        for fragmented, data in ((False, plain), (True, init + b''.join(parts))):
            with self.subTest(fragmented=fragmented):
                # The two fragment boundaries are audible frames 48 and 168.
                self.check(data, [(72, 336)], [(263, 1), (45, 126), (0, 16), (45, 126)], '--stream', '1')
                row = struct.pack('<2f', 10 / 2**23, 20 / 2**23)
                self.check_ranges(data, row * 40, 2, [(39, 1), (0, 40)], '--stream', '0', '--presentation', '0')
                self.invoke(data, '0 1', '--presentation', '0', reject=True)
                self.invoke(data, '0 1\n263 2', '--stream', '1', '--target', '5.1', reject=True)

    def test_multiple_mp4_edits(self):
        # The two slices in AU 3 follow a hidden OAMD update. Only six of
        # the final edit's thirteen samples precede the encoder padding.
        edits = edit_list((0, 41), (121, 4), (130, 13), (219, 29), (347, 13), version=1)
        movie = mp4((self.units, 48000, None, 100), elst=edits)
        parts = [fragment(i + 1, (1, 120 * i, self.units[3*i:3*i+3])) for i in range(3)]
        spans = [(0, 41), (121, 125), (130, 143), (219, 248), (347, 353)]
        for fragmented, data in ((False, movie), (True, initialization(movie) + b''.join(parts))):
            with self.subTest(fragmented=fragmented):
                self.check(data, spans, [(92, 1), (40, 7), (45, 15), (0, 93), (40, 7), (86, 7)])
                self.invoke(data, '0 1\n92 2', '--target', '5.1', reject=True)

    def test_replayed_mp4_edits(self):
        # Output frames 110 to 169 read AUs 1 and 2 again after B. Reads
        # cross both pass boundaries, in both directions.
        u = self.units
        parts = [fragment(i + 1, (1, 120 * i, u[3*i:3*i+3])) for i in range(3)]
        cases = (((40, 60), (200, 50), (40, 60)), [(40, 100), (200, 250), (40, 100)],
                 [(169, 1), (50, 70), (0, 170), (105, 20), (55, 60), (50, 70)]), \
                (((300, 53), (40, 60)), [(300, 353), (40, 100)], [(112, 1), (45, 20), (0, 113), (52, 2)])
        for edits, spans, ranges in cases:
            extent = sum(duration for _, duration in edits)
            movie = mp4((u, 48000, None, extent), elst=edit_list(*edits))
            for fragmented, data in ((False, movie), (True, initialization(movie) + b''.join(parts))):
                with self.subTest(edits=edits, fragmented=fragmented):
                    self.check(data, spans, ranges)
                    total = sum(b - a for a, b in spans)
                    self.invoke(data, f'0 1\n{total - 1} 2', '--target', '5.1', reject=True)

    def test_wide_empty_edit(self):
        # At 24 bytes per frame, exporting this entire silent range would
        # wrap the byte count to zero. Short reads at either end remain valid.
        gap = 1 << 61
        data = mp4((self.units, 48000, None, 0), elst=edit_list((-1, gap), (80, 3), version=1))
        pcm, stats = self.invoke(data, f'0 2\n{gap - 1} 2', '--target', '5.1')
        self.assertEqual(stats['frames'], gap + 3)
        self.assertEqual(pcm, bytes(3 * 24) + self.references[1][0][80 * 24:81 * 24])
        self.invoke(data, f'0 {gap}', '--target', '5.1', reject=True)
        wide = edit_list((80, 3), (-1, gap), (82, 2), (-1, gap), version=1)
        data = mp4((self.units, 48000, None, 0), elst=wide)
        pcm, stats = self.invoke(data, f'{2 * gap + 4} 1\n{gap + 2} 4\n2 2', '--target', '5.1')
        self.assertEqual(stats['frames'], 2 * gap + 5)
        self.assertEqual(pcm, audible(self.references[1][0], [2, (82, 84), 1, (82, 83), 1], 24))

    def test_interleaved_empty_edits(self):
        # A replay begins and ends with an AU whose last seven samples
        # are encoder padding. Random reads span both media and silence.
        edits = edit_list((-1, 2), (-1, 3), (300, 60), (-1, 5), (40, 60), (-1, 2),
                          (300, 60), (-1, 7), version=1)
        movie = mp4((self.units, 48000, None, 199), elst=edits)
        parts = [fragment(i + 1, (1, 120 * i, self.units[3*i:3*i+3])) for i in range(3)]
        spans = [5, (300, 353), 5, (40, 100), 2, (300, 353), 7]
        for data in (movie, initialization(movie) + b''.join(parts)):
            self.check(data, spans, [(184, 1), (56, 9), (3, 180), (123, 3), (0, 185), (56, 9)])
            pcm, stats = self.invoke(data, '178 7\n58 5\n123 2', '--target', '5.1')
            self.assertEqual((pcm, stats['frames'], stats['bytes_read']), (bytes(14 * 24), 185, 0))
            self.invoke(data, '184 2', '--target', '5.1', reject=True)
        clipped = edit_list((347, 13), (-1, 7), (356, 2), (-1, 3), (40, 6), (-1, 5))
        movie = mp4((self.units, 48000, None, 36), elst=clipped)
        self.check(movie, [(347, 353), 10, (40, 46), 5], [(25, 2), (0, 27), (4, 14)])

    def test_fractional_media_end_with_silence(self):
        valid = edit_list((657, 18), (-1, 15))
        movie = mp4((self.units, 90000, None, 33), movie_clock=90000, elst=valid)
        self.check(movie, [(351, 353), 8], [(9, 1), (1, 3), (0, 10)])
        invalid = edit_list((-1, 2), (660, 17))
        movie = mp4((self.units, 90000, None, 19), movie_clock=90000, elst=invalid)
        self.invoke(movie, '0 1', '--target', '5.1', reject=True)

    def test_leading_empty_edit(self):
        # 100 ticks at 44.1 kHz place media sample 72 at output frame 109.
        # The movie sum ends the output at 381, one frame before the sum of
        # separately rounded durations.
        u = self.units
        plain = mp4((u, 48000, None, 350), movie_clock=44100, elst=edit_list((-1, 100), (72, 250)))
        parts = [fragment(i + 1, (1, 120 * i, u[3*i:3*i+3])) for i in range(3)]
        cases = [(False, plain, [109, (72, 344)])]
        for edits, spans in ((((-1, 100), (72, 250)), [109, (72, 344)]), (((-1, 100), (72, 0)), [109, (72, 353)])):
            init = initialization(mp4((u, 48000, None, 350), movie_clock=44100, elst=edit_list(*edits)))
            cases.append((True, init + b''.join(parts), spans))
        for fragmented, data, spans in cases:
            with self.subTest(fragmented=fragmented, spans=spans):
                end = spans[0] + spans[1][1] - spans[1][0]
                # Silence alone, a range across the boundary, the fragment
                # boundaries at frames 157 and 277, then the tail.
                ranges = [(end - 1, 1), (100, 20), (3, 50), (109, 1), (140, 160), (0, end), (100, 20)]
                self.check(data, spans, ranges)
                self.invoke(data, f'0 1\n{end - 1} 2', '--target', '5.1', reject=True)
                # A read wholly inside the empty edit touches no media bytes.
                pcm, stats = self.invoke(data, '20 89', '--target', '5.1')
                self.assertEqual((pcm, stats['frames'], stats['bytes_read']), (bytes(89 * 24), end, 0))

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg 192 kHz compatibility track')
    def test_192khz_edits(self):
        for channels, layout in ((4, '4.0'), (5, '4.1'), (6, '5.1(side)')):
            with self.subTest(layout=layout):
                self.check_192khz_edits(channels, layout)

    def check_192khz_edits(self, channels, layout):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'surround.thd'
            raw = encode(source, channels, 'tones', 3513, 8, 192000, layout=layout)
            units = access_units(source.read_bytes())
        # 160 frames per AU, with a jump across a restart.
        edits = edit_list((11, 617), (1035, 709), (3301, 219))
        movie = mp4((units, 192000, None, 1545), movie_clock=192000, rate=192000, channels=channels, elst=edits)
        parts = [fragment(i + 1, (1, 160 * a, units[a:b]), durations=[160] * (b - a))
                 for i, (a, b) in enumerate(((0, 6), (6, 16), (16, 22)))]
        pcm = b''.join(struct.pack('<f', int.from_bytes(raw[i:i+3], 'little', signed=True) / 2**23)
                       for i in range(0, len(raw), 3))
        expected = audible(pcm, [(11, 628), (1035, 1744), (3301, 3513)], 4 * channels)
        ranges = [(1537, 1), (605, 221), (0, 1538), (1325, 2), (605, 221)]
        for fragmented, data in ((False, movie), (True, initialization(movie) + b''.join(parts))):
            with self.subTest(fragmented=fragmented):
                stats = self.check_ranges(data, expected, channels, ranges, '--presentation', '1', '--interval', '320')
                self.assertEqual(stats['sample_rate'], 192000)


if __name__ == '__main__':
    ContainerSeekTests.seek = sys.argv.pop(1)
    ContainerSeekTests.exe = sys.argv.pop(1)
    ContainerSeekTests.binaural = '--binaural' in sys.argv
    if ContainerSeekTests.binaural:
        sys.argv.remove('--binaural')
    if '--isf' in sys.argv:
        sys.argv.remove('--isf')
    if '--ffmpeg' in sys.argv:
        sys.argv.remove('--ffmpeg')
    unittest.main()
