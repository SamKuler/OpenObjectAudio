# SPDX-License-Identifier: Apache-2.0
"""Adaptive Full A-JOC matrix, signal identity and dual OAMD histories."""
from array import array
from functools import lru_cache
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile, frame, mp4, transform_length
import ac4_ajoc_wet_cli as qmf
from ac4_rate_cli import TICKS
from fixtures.ac4_adaptive import (assigned_packet, bed_code, bed_list, bed_mask, combine, isf_config, matrix,
                                   packet, position, program, routed_packet, timing)
from fixtures.ac4_hfr import fragment


BED_50 = bed_code(2)  # L R C Ls Rs.
ISF_4 = isf_config(0)  # M1 M2 M3 U1.


@lru_cache(None)
def source(track, n, count=3):
    # Hand-derived spectra in transmission order, before Part 2 pseudocode 14a.
    level = (32, 8, -4, 16, -2, 1, -.25, .125, 4, -2, 8, -1, .5, -.125, .0625, 2, -1)[track]
    line = 1 + (track-1) % 7 if track else 0
    dry = 1025/1024 if track else 1
    bands = qmf.analyze(n, (line,), (level / 2**i for i in range(count)))
    slots = [[dry*x for x in row] for row in bands]
    return slots, qmf.synthesize(slots, n, count)


def reference(m, lfe, index, wet):
    # The final pair or triple supplies the first matrix columns. A single
    # group keeps its coded order. The LFE bypasses both matrices.
    n = transform_length(index)
    first = max(1, 2*(m//2)-1)
    order = [*range(first, m+1), *range(1, first)]
    planes = [source(i, n)[1] for i in order]
    if wet:
        # The first diagonal feeds one all-pass filter. Its contribution
        # appears both in the first output and alone in the last output.
        w = 820/1024
        slots = source(order[0], n)[0]
        noise = qmf.decorrelate([[w*x for x in row] for row in slots], 0)
        extra = qmf.synthesize(([w*y for y in row] for row in noise), n, 3)
        planes[0] = [x+y for x, y in zip(planes[0], extra)]
    else:
        extra = [(x if m > 1 else 0)-y for x, y in zip(planes[0], planes[-1])]
    planes.append(extra)
    if lfe:
        planes.insert(0, source(0, n)[1])
    return [qmf.resample(array('f', row), index, range(3)) for row in planes]


@lru_cache(None)
def channel_plane(index, coefficients, gain=1):
    # SIMPLE, config 0. Recover each channel's complete spectrum before
    # the IMDCT and PCM rounding, including coupled and LFE tracks.
    n = transform_length(index)
    lines = [(k, v) for k, v in enumerate(coefficients) if v]
    bands = qmf.analyze_blocks(n, [(n, lines)]*3)
    pcm = qmf.synthesize(bands, n, 3)
    return qmf.resample(array('f', (gain*x for x in pcm)), index, range(3))


def mixed_downmix(seq, index):
    # Three static 5.0 rows and three adaptive rows plus LFE.
    return (frame(3, seq, index=index, independent=not seq, objects=3, sample_offset=23),
            packet(2, True, seq, index=index, wet=True))


def dual_group(seq, index, *, mixed, standard=True):
    from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC, ISF_CONTINUE, bed_mask, isf_config
    from fixtures.ac4_main import direct, elements

    # Four ISF signals, optional wet matrix, a split L/R/C/LFE | Ls/Rs/LFE2 bed and a point.
    mask = bed_mask(0x20f if standard else 0x1003f, standard=standard)
    roles = (isf_config(0), ISF_CONTINUE, mask, BED_CONTINUE, DYNAMIC)
    group = direct(seq, (2, 2, 3, 2, 1), roles, index=index, bed_lfe_lane=(2, 3), offset=7+seq)
    if mixed:
        group.lanes.insert(2, elements(packet(2, False, seq, index=index, wet=True), index=index).lanes[0])
    return group


class AdaptiveCli(AjocFile):
    kind = 'ac4-ajoc-adaptive'

    def test_main_dual_lfe_qmf(self):
        from ac4_adaptive_core import check_pcm, plane
        from fixtures.ac4_main import channels, unit

        # Direct spectra are constant across the three AUs. The two
        # independent LFE bins have different frequencies and polarities.
        for index in (11, 13):
            raw = b''.join(unit(i, (dual_group(i, index, mixed=True), channels(i, 1, index=index)),
                                refs=(1, 0), index=index, reverse=True, gains=gains)
                           for i, gains in enumerate(((24, 12), 'keep', (0, 63))))
            report, pcm = self.run_file(raw, kind='ac4-main')
            self.assertEqual((report['lfe_signal_index'], report['lfe2_signal_index'], report['channels'],
                              report['channel_signal_mask'], report['direct_object_count'],
                              report['ajoc_downmix_count']), (0, 1, 17, 12, 12, 2))
            lows = [channel_plane(index, coeffs) for coeffs in ((32,), (0, 0, -16))]
            stereo = [plane(k, index, (0, 1, 2)) for k in (1, 2)]
            levels = (8, -4, 16, -2, 1, -.25, .125, 4, -2, 8)
            direct = [channel_plane(index, (0,)*(k % 7 + 1) + (level,)) for k, level in enumerate(levels)]
            rows = [*lows, *stereo, *direct[:4], *reference(2, False, index, True), *direct[4:]]
            cut = 4096 if index == 13 else 2*TICKS[index]//5
            expected = []
            for ch, row in enumerate(rows):
                cas = ch in (2, 3)
                gain = 10**((-6 if cas else -3)/20)
                expected.append([x * (gain if n < cut else int(cas)) for n, x in enumerate(row)])
            check_pcm(self, struct.unpack(f'<{len(pcm)//4}f', pcm), expected)

    def test_main_dual_lfe_movie(self):
        from ac4_direct_substreams_mp4 import fragmented
        from ac4_hfr_movie import track
        from fixtures.ac4_main import dsi, elements, fragments

        frames = [p for i in (0, 1, 0) for p in fragments(
            i, (elements(packet(2, False, i, index=3), index=3), dual_group(i, 3, mixed=False)),
            index=11, fraction=4, reverse=True)]
        kind = 'ac4-ajoc-main'
        report, pcm = self.run_file(b''.join(frames), kind=kind)
        self.assertEqual((report['channels'], report['lfe_signal_index'], report['lfe2_signal_index']), (15, 0, 1))
        # DSI E.15 retains each continuation's type. An edit crosses
        # the splice into the second movie fragment.
        record = dsi(11, 4, (((2, 3, 4),), tuple((0, 0, flag) for flag in (2, 2, 8, 8, 4))))
        edits = [(155, 3190*5)]
        for movie in (track(frames, 11, 4, dsi=record, movie_scale=240000, edits=edits),
                      fragmented(frames, 11, 4, dsi=record, splits=(8,), edits=edits)):
            _, cut = self.run_file(movie, '--coded-stream', '1', '--timeline', 'movie', kind=kind)
            self.assertEqual(cut, pcm[3190*60:3221*60])

    def test_main_mixed_downmix_signals(self):
        from ac4_adaptive_core import check_pcm, plane
        from ac4_surround_cli import SPECTRA
        from fixtures.ac4_main import channels, elements, unit

        for index in (11, 13):
            # The static rows select L, R, C at a constant gain. The
            # adaptive final row carries only the wet return.
            fixed = [channel_plane(index, (0, *row), 1025/1024) for row in SPECTRA[0][:3]]
            low, *adaptive = reference(2, True, index, True)
            stereo = [plane(k, index, (0, 1, 2)) for k in (1, 2)]
            cut = 4096 if index == 13 else 2*TICKS[index]//5
            for order in (1, -1):
                with self.subTest(index=index, order=order):
                    # The two A-JOC substreams share the second group
                    # gain, including the separate LFE moved to signal 0.
                    raw = b''.join(unit(i, (elements(*mixed_downmix(i, index)[::order], index=index),
                                            channels(i, 1, index=index)), refs=(1, 0), reverse=True,
                                        index=index, gains=gains)
                                   for i, gains in enumerate(((24, 12), 'keep', (63, 0))))
                    report, pcm = self.run_file(raw, kind='ac4-main')
                    self.assertEqual((report['channels'], report['main_groups'], report['channel_signal_mask'],
                                      report['ajoc_downmix_count'], report['max_decorrelators']), (9, 2, 6, 8, 1))
                    rows = [low, *stereo, *(fixed + adaptive if order == 1 else adaptive + fixed)]
                    expected = []
                    for ch, row in enumerate(rows):
                        cas = ch in (1, 2)
                        gain = 10**((-6 if cas else -3)/20)
                        expected.append([x * (gain if n < cut else int(not cas)) for n, x in enumerate(row)])
                    check_pcm(self, struct.unpack(f'<{len(pcm)//4}f', pcm), expected)

    def test_main_direct_and_ajoc_in_one_group(self):
        from ac4_adaptive_core import check_pcm, plane
        from ac4_direct_qmf import direct
        from ac4_surround_cli import SPECTRA
        from fixtures.ac4_main import channels, elements, unit

        # A direct stereo element bypasses both the static matrix and
        # the adaptive wet return. All three elements share one sg_gain.
        for index in (11, 13):
            low, *wet = reference(2, True, index, True)
            dry = [channel_plane(index, (0, *row), 1025/1024) for row in SPECTRA[0][:3]]
            points = [plane(k, index, (0, 1, 2)) for k in (1, 2)]
            cut = 4096 if index == 13 else 2*TICKS[index]//5
            for position in (0, 1, 2):
                packets = []
                for i, gains in enumerate(((24, 12), 'keep', (0, 63))):
                    group = elements(direct(2, i, index), index=index)
                    lanes = elements(*mixed_downmix(i, index), index=index).lanes
                    lanes.insert(position, group.lanes[0])
                    group.lanes = lanes
                    packets.append(unit(i, (group, channels(i, 0, index=index)), index=index,
                                        gains=gains, reverse=True, compat=3))
                report, pcm = self.run_file(b''.join(packets), kind='ac4-main')
                self.assertEqual((report['channels'], report['channel_signal_mask'], report['direct_object_count'],
                                  report['ajoc_downmix_count'], report['max_decorrelators']), (10, 512, 2, 8, 1))
                rows = [dry, wet]
                rows.insert(position, points)
                expected = [[x * (10**(-6/20) if n < cut else 1) for n, x in enumerate(row)]
                            for row in (low, *rows[0], *rows[1], *rows[2])]
                expected.append([x * 10**(-3/20) if n < cut else 0 for n, x in enumerate(points[0])])
                check_pcm(self, struct.unpack(f'<{len(pcm)//4}f', pcm), expected)

    def test_main_direct_and_ajoc_movie(self):
        from ac4_direct_qmf import direct
        from ac4_direct_substreams_mp4 import fragmented
        from ac4_hfr_movie import track
        from fixtures.ac4_adaptive import group_fragments
        from fixtures.ac4_main import dsi

        parts = [p for i in (0, 1, 0) for p in group_fragments(
            4*i, [direct(2, i, 3), *mixed_downmix(i, 3)], index=11, fraction=4, slots=(4, 2, 3), identifier=7)]
        entries = ((0, 0, 4), (0, 3, 4), (2, 3, 4))
        record = dsi(11, 4, (entries,))
        raw = b''.join(parts)
        kind = 'ac4-ajoc-main'
        report, pcm = self.run_file(raw, kind=kind)
        self.assertEqual((report['channels'], report['main_groups'], report['direct_object_count']), (9, 1, 2))
        for typed in ('ac4-objects-qmf', 'ac4-ajoc-wet', 'ac4-ajoc-adaptive'):
            self.run_file(raw, kind=typed, reject=True)
        options = ('--coded-stream', '1', '--presentation-id', '7')
        for origin in (0, 2**54+9):
            edits = [(90, origin+3197*5), (10, -1), (55, origin+30)]
            data = (fragmented(parts, 11, 4, origin=origin, splits=(8,), edits=edits, dsi=record) if origin else
                    track(parts, 11, 4, movie_scale=240000, edits=edits, dsi=record))
            self.assertEqual(self.run_file(data, *options, kind=kind)[1], pcm)
            _, clip = self.run_file(data, *options, '--timeline', 'movie', kind=kind)
            self.assertEqual(clip, pcm[3197*36:3215*36] + bytes(72) + pcm[6*36:17*36])
        wrong = dsi(11, 4, ((entries[1], entries[0], entries[2]),))
        self.run_file(track(parts, 11, 4, dsi=wrong), *options, kind=kind, reject=True)

    def test_main_single_mixed_group_movie(self):
        from ac4_direct_substreams_mp4 import CONTAINERS, fragmented
        from ac4_hfr_movie import track
        from fixtures.ac4_adaptive import group_fragments
        from fixtures.ac4_main import dsi

        entries = ((0, 3, 4), (2, 3, 4))
        kind = 'ac4-ajoc-main'
        for index, fraction in CONTAINERS:
            parts = [p for i in (0, 1, 0) for p in group_fragments(i*fraction, mixed_downmix(i, 3), index=index,
                                                                   fraction=fraction, slots=(2, 1), identifier=7)]
            raw = b''.join(parts)
            report, pcm = self.run_file(raw, kind=kind)
            self.assertEqual((report['main_groups'], report['channels'], report['ajoc_downmix_count']), (1, 7, 8))
            for typed in ('ac4-ajoc-wet', 'ac4-ajoc-adaptive'):
                self.run_file(raw, kind=typed, reject=True)
            record = dsi(index, fraction, (entries,))
            options = ('--coded-stream', '1', '--presentation-id', '7')
            wrapped = [p for i in (0, 1, 0) for p in group_fragments(i*fraction, mixed_downmix(i, 3), index=index,
                                                                     fraction=fraction, identifier=7, embedded=True)]
            inner = track(wrapped, index, fraction, dsi=dsi(index, fraction, (entries,), version=1))
            self.assertEqual(self.run_file(inner, *options, kind=kind)[1], pcm)
            for origin in (0, 2**54+3):
                cut = (90, origin+3197*5)
                edits = [cut, (10, -1), (55, origin+30), cut]
                data = (fragmented(parts, index, fraction, origin=origin, splits=(2*fraction,),
                                   edits=edits, dsi=record) if origin else
                        track(parts, index, fraction, movie_scale=240000, edits=edits, dsi=record))
                self.assertEqual(self.run_file(data, *options, '--preroll', '2', kind=kind)[1], pcm[3203*28:])
                out, excerpt = self.run_file(data, *options, '--timeline', 'movie', kind=kind)
                clip = pcm[3197*28:3215*28]
                self.assertEqual(excerpt, clip + bytes(56) + pcm[6*28:17*28] + clip)
                self.assertEqual((out['frames'], out['decoded_access_units'], out['access_units']), (49, 3, 3))
            for invalid in (dsi(index, fraction, (entries[::-1],)), dsi(index, fraction, (entries,), core=3)):
                self.run_file(track(parts, index, fraction, dsi=invalid), *options, kind=kind, reject=True)

    def test_main_channel_qmf_and_assignments(self):
        from ac4_adaptive_core import check_pcm, plane
        from ac4_direct_qmf import direct
        from ac4_surround_cli import SPEAKERS, spectra
        from fixtures.ac4_main import channels, elements, unit

        for mode, index in [(m, 11) for m in range(11)] + [(4, 13)]:
            with self.subTest(mode=mode, index=index):
                groups = [[elements(direct(1, i, index), index=index), channels(i, mode, index=index)]
                          for i in range(3)]
                raw = b''.join(unit(i, g, index=index, compat=1 if mode <= 4 else 2,
                                    gains=gain, reverse=True)
                               for i, (g, gain) in enumerate(zip(groups, ((24, 12), 'keep', (63, 0)))))
                report, pcm = self.run_file(raw, kind='ac4-main')
                roles = {0: ('C',), 1: ('L', 'R'), 2: ('L', 'R', 'C'), **SPEAKERS}[mode]
                width = len(roles) + 1
                self.assertEqual((report['channels'], report['objects'], report['object_count'],
                                  report['channel_signal_count'], report['direct_object_count'],
                                  report['ajoc_downmix_count'], report['object_signal_count']),
                                 (width, width, width, width-1, 1, 0, 1))
                point = int('LFE' in roles)
                self.assertEqual(report['channel_signal_mask'], ((1 << width) - 1) ^ (1 << point))
                slots = [dict(kind='dynamic', ordinal=0)]
                signal = plane(1, index, (0, 1, 2))
                cut = 4096 if index == 13 else 2*TICKS[index]//5
                expected = [[x * 10**(-6/20) if n < cut else 0 for n, x in enumerate(signal)]]
                for ch, role in enumerate(roles):
                    if mode < 2:
                        row = plane(1+ch, index, (0, 1, 2))
                    else:
                        coeffs = ((32,) if role == 'LFE' else
                                  ((0, 8), (0, 0, -4), (0, 0, 0, 16))[ch] if mode == 2 else
                                  (0, *spectra(mode)[0][ch]))
                        row = channel_plane(index, coeffs)
                    pos = 0 if role == 'LFE' else len(slots)
                    slots.insert(pos, dict(kind='bed', speaker=role))
                    expected.insert(pos, [x * 10**(-3/20) if n < cut else x for n, x in enumerate(row)])
                self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=len(signal), slots=slots)])
                check_pcm(self, struct.unpack(f'<{len(pcm)//4}f', pcm), expected)

    def test_main_channel_and_direct_movies(self):
        from ac4_direct_substreams_mp4 import CONTAINERS, fragmented
        from ac4_hfr_movie import track
        from fixtures.ac4_direct import DYNAMIC, bed_code
        from fixtures.ac4_main import channels, direct, dsi, elements, fragments, presentation

        # The physical and TOC orders differ. A channel LFE does not
        # turn the static 5.0 A-JOC core into a 5.1 core (Table 71).
        for second, entry, core in (
                (lambda i: elements(frame(3, i, index=3, objects=3), index=3), ((0, 3, 4),), 3),
                (lambda i: direct(i, (1,), (DYNAMIC,), index=3), ((0, 0, 4),), None)):
            for channel in (True, False):
                if not channel and core:
                    continue
                groups = [(second(i), channels(i, 4, index=3) if channel else
                           direct(i, (2,), (bed_code(0),), index=3)) for i in (0, 1, 0)]
                entries = (0x47 if channel else ((0, 0, 8),), entry)
                for index, fraction in CONTAINERS:
                    frames = [u for i, pair in enumerate(groups)
                              for u in fragments(i, pair, index=index, fraction=fraction,
                                                 refs=(1, 0), config=5, classifiers=(4, 1),
                                                 pres=presentation(static_core=bool(core), corrections=True))]
                    report, pcm = self.run_file(b''.join(frames), kind='ac4-main')
                    if fraction == 1:
                        expected = pcm
                    self.assertEqual(pcm, expected)
                    stride = report['channels'] * 4
                    record = dsi(index, fraction, entries, classifiers=(1, 4), core=core)
                    edits = [(155, 1590*5), (85, 3196*5)]
                    regular = track(frames, index, fraction, dsi=record, movie_scale=240000, edits=edits)
                    split = fragmented(frames, index, fraction, dsi=record, edits=edits, splits=(2*fraction,))
                    for movie in (regular, split):
                        options = ('--coded-stream', '1', '--presentation-id', '7')
                        summary, excerpt = self.run_file(movie, *options, '--timeline', 'movie', kind='ac4-main')
                        self.assertEqual(excerpt, pcm[1590*stride:1621*stride] + pcm[3196*stride:3213*stride])
                        self.assertEqual(summary['slot_ranges'][0]['frames'], 48)
                for wrong in (dsi(11, 4, entries, classifiers=(1, 4), core=4),
                              dsi(11, 4, entries, classifiers=(1, 4), differs=False),
                              dsi(11, 4, (1, entry), classifiers=(1, 4), core=core)):
                    self.run_file(track(frames, 11, 4, dsi=wrong), '--coded-stream', '1',
                                  kind='ac4-main', reject=True)

    def test_regrouped_main_movie(self):
        from ac4_direct_substreams_mp4 import CONTAINERS, fragmented
        from ac4_hfr_movie import track
        from fixtures.ac4_main import dsi, regrouped

        # DSI E.15 identifies direct dynamic substreams, not their
        # individual widths. Both sides have three points, stereo and LFE.
        options = ('--presentation-id', '7')
        cut, stride = 3203, 6*4
        for index, fraction in CONTAINERS:
            parts = regrouped(index, fraction)
            fixed = [self.run_file(b''.join(regrouped(index, fraction, (n,)*3)), *options, kind='ac4-main')
                     for n in (1, 2)]
            before, after = [pcm for _, pcm in fixed]
            expected = before[:cut*stride] + after[cut*stride:]
            slots = {r['channel_signal_mask']: r['slot_ranges'][0]['slots'] for r, _ in fixed}
            self.assertNotEqual(slots[12], slots[24])
            record = dsi(index, fraction, (((0, 0, 4),), 1, ((0, 0, 4),)), classifiers=(1, 4, 1))
            for origin in (0, 2**55+7):
                def movie(edits):
                    absolute = [(duration, origin+t if t >= 0 else t) for duration, t in edits]
                    if origin:
                        return fragmented(parts, index, fraction, dsi=record, origin=origin, edits=absolute,
                                          splits=(2*fraction,))
                    return track(parts, index, fraction, dsi=record, movie_scale=240000, edits=absolute)

                def export(data, *args):
                    return self.run_file(data, *options, '--coded-stream', '1', *args, kind='ac4-main')

                with self.subTest(index=index, fraction=fraction, origin=origin):
                    # Replay a splice, with an empty edit and a media
                    # interval shorter than a sample between the cuts.
                    cross = (50, 5*(cut-4))
                    data = movie([(35, 5*(cut+3)), cross, (6, -1), (1, 5*(cut+7)+1), (38, 5*(cut-10)), cross])
                    report, coded = export(data, '--preroll', '2')
                    self.assertEqual(coded, expected[cut*stride:])
                    self.assertEqual((report['channel_signal_mask'], report['access_units']), (24, 1))
                    result, pcm = export(data, '--timeline', 'movie')
                    excerpt = expected[(cut-4)*stride:(cut+6)*stride]
                    samples = struct.unpack('<60f', excerpt)
                    self.assertTrue(all(any(samples[ch::6]) for ch in range(6)))
                    self.assertEqual(pcm, expected[(cut+3)*stride:(cut+10)*stride] + excerpt + bytes(2*stride)
                                     + expected[(cut-10)*stride:(cut-3)*stride] + excerpt)
                    self.assertEqual((result['decoded_access_units'], result['access_units'],
                                      result['empty_edit_frames']), (3, 2, 2))
                    self.assertNotIn('channel_signal_mask', result)
                    ranges = [(0, 7, 24), (7, 4, 12), (11, 6, 24), (19, 11, 12), (30, 6, 24)]
                    self.assertEqual(result['slot_ranges'], [
                        dict(first_frame=start, frames=n, channel_signal_mask=mask, channel_signal_count=2,
                             object_signal_count=4, main_groups=3, direct_object_count=4, slots=slots[mask])
                        for start, n, mask in ranges])
                    # The last decoded source contributes no PCM here.
                    tiny = movie([(1, 5*(cut+3)+1), (50, 0)])
                    report, pcm = export(tiny, '--timeline', 'movie')
                    self.assertEqual((report['channel_signal_mask'], report['access_units'], pcm),
                                     (12, 1, before[:10*stride]))

    def test_main_lfe_moves_between_channel_and_object_coding(self):
        from ac4_hfr_movie import track
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE
        from fixtures.ac4_main import channels, direct, dsi, fragments

        # E.10.3 permits the same full-band mask for 5.0 and 5.1.
        # The slot identities agree, but the LFE changes source and gain.
        before, after = [fragments(0, (channels(0, mode, index=3), direct(0, (1,), (role,), index=3)),
                                   index=11, fraction=4, gains=(0, 12))
                         for mode, role in ((4, DYNAMIC), (3, DYNAMIC_LFE))]
        record = dsi(11, 4, (7, ((0, 0, 4),)))
        data = track(before + after, 11, 4, dsi=record, movie_scale=240000, edits=[(60, 1595*5)])
        report, pcm = self.run_file(data, '--coded-stream', '1', '--timeline', 'movie', kind='ac4-main')
        a, b = report['slot_ranges']
        self.assertEqual(a['slots'], b['slots'])
        self.assertEqual([(r['first_frame'], r['frames'], r['channel_signal_mask'], r['direct_object_count'])
                          for r in (a, b)], [(0, 6, 63, 1), (6, 6, 62, 2)])
        x, y = [self.run_file(b''.join(u*2), kind='ac4-main')[1] for u in (before, after)]
        self.assertEqual(pcm, x[1595*28:1601*28] + y[1601*28:1607*28])

    def test_main_group_signals(self):
        from ac4_adaptive_core import check_pcm, plane
        from ac4_direct_qmf import direct
        from fixtures.ac4_main import elements, unit
        # Independent IMDCT, QMF, wet convolution and SRC sums. The LFE
        # belongs to the second group, and shares its gain even under mute.
        for index in (11, 13):
            raw = b''.join(unit(i, [elements(packet(2, True, i, wet=True, index=index), index=index),
                                    elements(direct(2, i, index), index=index)],
                                index=index, compat=1, refs=(1, 0), gains=gains)
                           for i, gains in enumerate(((12, 24), 'keep', (0, 63))))
            report, pcm = self.run_file(raw, kind='ac4-ajoc-main')
            self.assertEqual((report['main_groups'], report['ajoc_downmix_count'], report['direct_object_count'],
                              report['channels'], report['lfe_signal_index'], report['max_decorrelators']),
                             (2, 3, 2, 6, 0, 1))
            self.assertTrue(report['group_gains_applied'])
            cut = 4096 if index == 13 else 2*TICKS[index]//5
            low, *objects = reference(2, True, index, True)
            planes = [low, plane(1, index, (0, 1, 2)), plane(2, index, (0, 1, 2)), *objects]
            expected = []
            for ch, row in enumerate(planes):
                gain = 10**((-3 if ch in (1, 2) else -6)/20)
                tail = 1 if ch in (1, 2) else 0
                expected.append([x * (gain if n < cut else tail) for n, x in enumerate(row)])
            check_pcm(self, struct.unpack(f'<{6*report["frames"]}f', pcm), expected)

    def test_main_movie_fragments(self):
        from ac4_direct_substreams_mp4 import fragmented
        from ac4_hfr_movie import track
        from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC, bed_mask
        from fixtures.ac4_main import direct, dsi, elements, fragments
        # Two independently cut A-JOC elements and a split direct bed,
        # with both the group and physical orders permuted.
        groups = [(direct(i, (3, 2, 1), (bed_mask(11), BED_CONTINUE, DYNAMIC), index=3),
                   elements(packet(2, True, i, wet=True, index=3), packet(1, False, i, index=3), index=3))
                  for i in (0, 1, 0)]
        args = dict(refs=(1, 0), config=5, classifiers=(4, 1), reverse=True)
        entries = (((2, 3, 4), (1, 2, 4)), ((0, 0, 8), (0, 0, 8), (0, 0, 4)))
        kind = 'ac4-ajoc-main'
        for index, fraction in ((3, 1), (8, 2), (11, 4)):
            frames = [u for i, pair in enumerate(groups)
                      for u in fragments(i, pair, index=index, fraction=fraction, **args)]
            report, pcm = self.run_file(b''.join(frames), kind=kind)
            if fraction == 1:
                expected = pcm
            self.assertEqual(pcm, expected)
            self.assertEqual((report['channels'], report['frames']), (12, 4804))
            record = dsi(index, fraction, entries, classifiers=(1, 4))
            cut = [(150, 1590*5), (80, 3196*5)]
            regular = track(frames, index, fraction, dsi=record, movie_scale=240000, edits=cut)
            split = fragmented(frames, index, fraction, dsi=record, edits=cut, splits=(2*fraction,))
            for movie in (regular, split):
                options = ('--coded-stream', '1', '--presentation-id', '7')
                self.assertEqual(self.run_file(movie, *options, kind=kind)[1], expected)
                summary, excerpt = self.run_file(movie, *options, '--timeline', 'movie', kind=kind)
                self.assertEqual(excerpt, pcm[1590*48:1620*48] + pcm[3196*48:3212*48])
                self.assertEqual(summary['slot_ranges'][0]['frames'], 46)
        for wrong in (dsi(11, 4, entries, classifiers=(4, 1)),
                      dsi(11, 4, entries, classifiers=(1, 4), stereo=True),
                      dsi(11, 4, entries, classifiers=(1, 4), core=4),
                      dsi(11, 4, entries, classifiers=(1, 4), multi_pid=True),
                      dsi(11, 4, entries, classifiers=(1, 4), differs=False),
                      dsi(11, 4, (entries[0], entries[1][::-1]), classifiers=(1, 4))):
            self.run_file(track(frames, 11, 4, dsi=wrong), '--coded-stream', '1', kind=kind, reject=True)

    def test_ajoc_group_reconstruction_and_core(self):
        from ac4_adaptive_core import check_pcm, order, plane

        for index in (11, 13):
            # Distinct Qin rotations, one wet return, LFE in the second
            # substream. Physical slots run opposite to declaration order.
            left = program(2, False, index=index)
            right = program(5, True, index=index, wet=True)
            raw = b''.join(combine(i, pair, slots=(2, 1), index=index, compat=2)
                           for i, pair in enumerate(zip(left, right)))
            for core in (False, True):
                kind = 'ac4-ajoc-adaptive-core-qin' if core else self.kind
                report, pcm = self.run_file(raw, '--assignment', 'declared', kind=kind)
                width = 8 if core else 10
                self.assertEqual((report['channels'], report['object_count'], report['ajoc_downmix_count'],
                                  report['lfe_signal_index']), (width, 10, 8, 0))
                if core:
                    tracks = [0, *order(2, False), *order(5, False)]
                    expected = [plane(track, index, (0, 1, 2)) for track in tracks]
                else:
                    self.assertEqual(report['max_decorrelators'], 1)
                    low, *dry_wet = reference(5, True, index, True)
                    expected = [low, *reference(2, False, index, False), *dry_wet]
                check_pcm(self, struct.unpack(f'<{width*report["frames"]}f', pcm), expected)
                slots = [dict(kind='bed', speaker='LFE')] + [
                    dict(kind='dynamic', ordinal=i) for i in range(width - 1)]
                self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=len(expected[0]), slots=slots)])
            self.run_file(raw, kind='ac4-ajoc-adaptive-core', reject=True)

    def test_three_substream_movie(self):
        from ac4_mp4 import bits, dsi_v1, movie

        # Annex E.11.1. The physical order is 2, 3, 1. The index and the
        # elementary stream describe the same three matrices in TOC order.
        widths = (1, 3, 2)
        frames = [combine(i, [packet(n, n == 3, i, wet=n == 2) for n in widths], slots=(3, 1, 2), compat=1)
                  for i in range(3)]
        report, raw = self.run_file(b''.join(frames))
        self.assertEqual((report['ajoc_downmix_count'], report['channels']), (7, 10))

        def container(entries):
            body = [(31, 5), (1, 3), (0, 21), (2, 2), (0, 1), (4, 3), (3, 8)]
            for n in entries:
                body += [(0, 3), (2, 2), (n-1, 4), (n, 6), (4, 4)]
            record = bits(body + [(0, 5)])
            dsi = dsi_v1(13, presentations=[bytes([1, len(record)]) + record])
            return movie([p[4:] for p in frames], [2048]*3, scale=48000, movie_scale=48000,
                         dsi=dsi, edits=[(31, 2030), (19, 4089)], sync=[True, False, False])[0]

        args = ('--coded-stream', '1')
        self.assertEqual(self.run_file(container(widths), *args)[1], raw)
        _, actual = self.run_file(container(widths), *args, '--timeline', 'movie')
        self.assertEqual(actual, raw[2030*40:2061*40] + raw[4089*40:4108*40])
        self.run_file(container((1, 2, 3)), *args, reject=True)

    def test_static_substreams(self):
        from fixtures.ac4_adaptive import assigned_full

        for mode in ('objects', 'wet'):
            wet = mode == 'wet'
            units = [[assigned_full(n, low, i, bed_code(0), fixed=2, mode=mode) for i in range(3)]
                     for n, low in ((4, False), (3, wet))]
            args = ('--assignment', 'declared')
            kind = 'ac4-ajoc-' + mode
            packed = b''.join(combine(i, pair, compat=3, assignments=[(1, 6)]*2)
                              for i, pair in enumerate(zip(*units)))
            report, raw = self.run_file(packed, *args, kind=kind)
            self.assertEqual((report['channels'], report['ajoc_downmix_count']), (7+wet, 10+wet))
            slots = report['slot_ranges'][0]['slots']
            self.assertEqual([s.get('instance', 0) for s in slots if s.get('speaker') == 'L'], [0, 1])
            self.assertEqual([s['ordinal'] for s in slots if 'ordinal' in s], [0, 1, 2])
            separate = []
            for series in units:
                single, pcm = self.run_file(b''.join(series), *args, kind=kind)
                width = single['channels']
                values = struct.unpack(f'<{width*single["frames"]}f', pcm)
                separate.extend(values[ch::width] for ch in range(width))
            if wet:
                separate.insert(0, separate.pop(4))
            values = struct.unpack(f'<{(7+wet)*report["frames"]}f', raw)
            self.assertEqual([values[ch::7+wet] for ch in range(7+wet)], separate)
            self.run_file(packed, kind='ac4-ajoc-core', reject=True)

    def test_spliced_input_width_and_qmf_drain(self):
        # TS 103 190-2 table 47. The first two sources each close after
        # one frame, before normal QMF delivery. Counter 0 inherits the
        # phase, while QMF uses a fresh bank and the new Qin order.
        index = 11
        packets = []
        samples = [[] for _ in range(6)]
        for inputs, phases, tracks in ((4, (0,), (3, 4, 1, 2, 3)),
                                       (1, (1,), (1, 1, 1, 1, 1)),
                                       (3, (2, 1, 2), (1, 2, 3, 1, 2))):
            columns = tuple(i % inputs for i in range(5))
            packets += [routed_packet(inputs, True, i, columns, index=index) for i in range(len(phases))]
            for plane, track in zip(samples, (0, *tracks)):
                _, pcm = source(track, transform_length(index), len(phases))
                plane.extend(qmf.resample(array('f', pcm), index, phases))
        report, raw = self.run_file(b''.join(packets))
        self.assertEqual((report['min_ajoc_downmix_count'], report['max_ajoc_downmix_count'],
                          report['ajoc_downmix_count'], report['channels'], report['frames']), (2, 5, 4, 6, 2002))
        for plane in samples:
            self.assertEqual(len(plane), 2002)
        actual = struct.unpack('<12012f', raw)
        for ch, plane in enumerate(samples):
            self.assertLess(max(abs(x-y) for x, y in zip(plane, actual[ch::6])), 2e-8)
        trimmed, audio = self.run_file(b''.join(packets), '--preroll', '2')
        self.assertEqual(audio, raw[800*6*4:])
        self.assertEqual((trimmed['min_ajoc_downmix_count'], trimmed['max_ajoc_downmix_count']), (2, 5))
        self.run_file(b''.join(packets), kind='ac4-ajoc-adaptive-core-qin', reject=True)
        # The same DSI v1 is valid for the first source only.
        for start in (None, 2**35):
            def movie(units):
                return mp4(units, mode=4, objects=5, adaptive_inputs=4, index=index, start=start, edits=[])

            self.assertEqual(self.run_file(movie(packets[:1]), '--coded-stream', '1')[1], raw[:400*6*4])
            self.run_file(movie(packets), '--coded-stream', '1', reject=True)

    def test_bed_distribution_by_output(self):
        from fixtures.ac4_adaptive import assigned_full

        declared = ('--assignment', 'declared')
        distributed = ('--assignment', 'distributed')
        for mode, count in (('objects', 5), ('wet', 5), ('adaptive', 5),
                            ('adaptive-core', 2), ('adaptive-core-qin', 4)):
            kind = 'ac4-ajoc-' + mode
            core = mode.startswith('adaptive-core')
            lfe = mode != 'objects'

            def unit(seq, flag):
                common = [(1, 1), (int(flag), 1), (0, 1)]
                if core:
                    return assigned_packet(count, lfe, seq, bed_code(0), 2, common=common)
                return assigned_full(count, lfe, seq, bed_code(0), 2, mode=mode, common=common)

            with self.subTest(mode=mode):
                raw = unit(0, False) + unit(1, True)
                self.run_file(raw, *declared, kind=kind, reject=True)
                baseline = unit(0, False) + unit(1, False)
                _, expected = self.run_file(baseline, *declared, kind=kind)
                report, pcm = self.run_file(raw, *distributed, kind=kind)
                self.assertEqual(pcm, expected)
                slots = ([dict(kind='bed', speaker='LFE')] * lfe +
                         [dict(kind='bed', speaker=s) for s in ('L', 'R')] +
                         [dict(kind='dynamic', ordinal=i) for i in range(count-2)])
                self.assertEqual(report['slot_ranges'], [
                    dict(first_frame=2048*i, frames=2048, slots=slots, distribute_bed_channels=bool(i))
                    for i in range(2)])
                if mode in ('adaptive', 'adaptive-core-qin'):
                    # The other side of the matrix has only points and an independent LFE.
                    other = 'ac4-ajoc-adaptive' if core else 'ac4-ajoc-adaptive-core-qin'
                    report, audio = self.run_file(raw, *distributed, kind=other)
                    self.assertEqual(audio, self.run_file(baseline, *declared, kind=other)[1])
                    result, = report['slot_ranges']
                    self.assertEqual((result['first_frame'], result['frames']), (0, 4096))
                    self.assertIs(result['distribute_bed_channels'], False)

    def test_full_output_ranges(self):
        from fixtures.ac4_adaptive import assigned_full
        args = ('--assignment', 'declared')
        for mode, profile in (('objects', 'dry'), ('wet', 'wet'), ('adaptive', 'adaptive')):
            lfe = mode != 'objects'
            kind = 'ac4-ajoc-' + mode
            stride = 4 * (5 + lfe)

            def slots(third):
                return ([{'kind': 'bed', 'speaker': 'LFE'}]*lfe +
                        [{'kind': 'bed', 'speaker': s} for s in ('L', 'R', third)] +
                        [{'kind': 'dynamic', 'ordinal': i} for i in range(2)])

            with self.subTest(mode=mode):
                units = [assigned_full(5, lfe, i, a, 3, mode=mode)
                         for a in (bed_code(1), bed_list(5, 0, 1, 4)) for i in (0, 1)]
                raw = b''.join(units)
                self.run_file(raw, kind=kind, reject=True)
                report, pcm = self.run_file(raw, *args, kind=kind)
                self.assertEqual(report['profile'], 'ac4_ajoc_' + profile + '_objects')
                self.assertEqual(report['slot_ranges'], [
                    dict(first_frame=0, frames=4096, slots=slots('C')),
                    dict(first_frame=4096, frames=4096, slots=slots('Ls'))])
                dynamic = b''.join(assigned_full(5, lfe, i, [(1, 1)], mode=mode) for i in (0, 1))
                self.assertEqual(pcm, self.run_file(dynamic, kind=kind)[1]*2)
                # Both segments have a bed and a dynamic suffix. The edit
                # crosses the splice, leaves a gap, then revisits the first bed.
                movie = mp4(units, mode=3+lfe, objects=5, object_flags=12,
                            adaptive_inputs=4 if mode == 'adaptive' else None,
                            edits=[(16, 4092), (7, -1), (20, 100)])
                edited, audio = self.run_file(movie, *args, '--coded-stream', '1', '--timeline', 'movie', kind=kind)
                self.assertEqual(audio, pcm[4092*stride:4108*stride] + bytes(7*stride) + pcm[100*stride:120*stride])
                self.assertEqual(edited['slot_ranges'], [
                    dict(first_frame=0, frames=4, slots=slots('C')),
                    dict(first_frame=4, frames=12, slots=slots('Ls')),
                    dict(first_frame=23, frames=20, slots=slots('C'))])

    def test_movie_static_upmix_flags(self):
        from fixtures.ac4_adaptive import assigned_full, metadata
        args = ('--assignment', 'declared')
        # Annex E describes the upmix. With every full-band row static,
        # the separate LFE alone determines the dynamic-object bit.
        for m, upmix, downmix, flag in ((5, BED_50, ISF_4, 8), (4, ISF_4, bed_code(1), 2)):
            for lfe in (False, True):
                with self.subTest(rows=m, lfe=lfe):
                    units = [assigned_full(m, lfe, i, upmix, m, dmx_assignment=downmix,
                                           dmx=metadata(m-1, lfe, i, True, fixed=m-1)) for i in range(3)]
                    expected = self.run_file(b''.join(units), *args)
                    flags = flag | (4 if lfe else 0)
                    for bits in (flags, flags ^ 4, flags ^ 10):
                        movie = mp4(units, mode=3+lfe, objects=m, adaptive_inputs=m-1, object_flags=bits)
                        result = self.run_file(movie, *args, '--coded-stream', '1', reject=bits != flags)
                        if bits == flags:
                            self.assertEqual(result, expected)

    def check(self, m, lfe, *, wet=False, index=13, triple=False, units=None):
        data = b''.join(units or program(m, lfe, wet=wet, index=index, triple=triple))
        report, pcm = self.run_file(data)
        width = m + 1 + lfe
        frames = 6144 if index == 13 else 3*TICKS[index]//5
        stage = 'ajoc_wet_qmf' if index == 13 else 'resampled_ajoc_wet_qmf'
        expected = dict(profile='ac4_ajoc_adaptive_objects', stage=stage, objects=width,
                        object_count=width, channels=width, ajoc_downmix_count=m+lfe,
                        frames=frames, access_units=3, max_decorrelators=int(wet))
        self.assertEqual({k: report[k] for k in expected}, expected)
        self.assertNotIn('speakers', report)
        self.assertEqual(report.get('lfe_signal_index'), 0 if lfe else None)
        actual = struct.unpack(f'<{frames*width}f', pcm)
        for ch, row in enumerate(reference(m, lfe, index, wet)):
            self.assertEqual(len(row), frames)
            error, sample = max((abs(x-y), i) for i, (x, y) in enumerate(zip(actual[ch::width], row)))
            self.assertLess(error, max(4e-9, max(map(abs, row))*2**-23), f'signal {ch}, sample {sample}')

    def test_assigned_core_inputs(self):
        # The LFE and LFE2 bits in tables 64–65 do not add full-band signals.
        standard = bed_mask(0b1000001111)
        nonstandard = bed_mask(0x1003f, standard=False)
        explicit = bed_list(5, 0, 1, 2)
        for m, fixed, assignment, lfe, wet, index in (
                (5, 5, BED_50, False, False, 13), (6, 5, BED_50, True, True, 3),
                (4, 4, ISF_4, True, True, 11), (5, 4, ISF_4, False, False, 13),
                (6, 5, standard, True, False, 13), (5, 5, nonstandard, False, True, 13),
                (5, 3, explicit, True, False, 13)):
            with self.subTest(m=m, assignment=assignment, lfe=lfe):
                units = [assigned_packet(m, lfe, seq, assignment, fixed, wet=wet, index=index)
                         for seq in range(3)]
                self.check(m, lfe, wet=wet, index=index, units=units)

    def test_movie_signals_describe_the_upmix(self):
        units = [assigned_packet(5, True, seq, ISF_4, 4) for seq in range(3)]
        reference = self.run_file(b''.join(units))
        for start in (None, 2**35):
            data = mp4(units, mode=4, start=start, adaptive_inputs=5)
            self.assertEqual(self.run_file(data, '--coded-stream', '1'), reference)
        for flags in (0, 8, 6):
            data = mp4(units, mode=4, adaptive_inputs=5, object_flags=flags)
            self.run_file(data, '--coded-stream', '1', reject=True)

    def test_input_order_and_lfe(self):
        for m in range(1, 17):
            for lfe in (False, True):
                with self.subTest(m=m, lfe=lfe):
                    self.check(m, lfe, triple=lfe and m >= 3 and m % 2 == 1)

    def test_decorrelation_and_fractional_clock(self):
        for m, index in ((1, 13), (5, 13), (16, 13), (4, 3), (4, 11)):
            with self.subTest(m=m, index=index):
                self.check(m, True, wet=True, index=index)

    def test_movie_edits_after_reconstruction(self):
        # Revisit a cut through the last AU boundary, including a pending
        # QMF block, the resampler tail and the separate LFE signal.
        for index in (3, 11, 13):
            packets = program(4, True, index=index, wet=True)
            report, pcm = self.run_file(b''.join(packets))
            stride = 6 * 4
            ticks = 5 * 2048 if index == 13 else TICKS[index]
            scale = 5 if ticks % 5 else 1
            first = 2*ticks//5 - 11
            for start in (None, 2**35 + 7):
                with self.subTest(index=index, start=start):
                    origin = start or 0
                    cut = (37, origin + first*scale)
                    data = mp4(packets, start=start, objects=5, adaptive_inputs=4, index=index,
                               edits=[cut, (5, -1), (21, origin), cut])
                    args = ('--coded-stream', '1')
                    self.assertEqual(self.run_file(data, *args), (report, pcm))
                    summary, audio = self.run_file(data, *args, '--timeline', 'movie')
                    excerpt = pcm[first*stride:(first+37)*stride]
                    self.assertEqual(audio, excerpt + bytes(5*stride) + pcm[:21*stride] + excerpt)
                    self.assertEqual((summary['decoded_access_units'], summary['empty_edit_frames']), (3, 5))

    def test_matrix_history_and_splice(self):
        for m, wet in ((2, False), (16, True)):
            with self.subTest(m=m):
                packets = program(m, False, wet=wet)
                data = b''.join(packets)
                _, pcm = self.run_file(data)
                delta = matrix(m, wet, delta=True)
                packets[1] = packet(m, False, 1, control=delta)
                self.assertEqual(self.run_file(b''.join(packets) + data)[1], pcm*2)
                self.run_file(data + packet(m, False, 0, control=delta), reject=True)

    def test_silence_mask(self):
        _, pcm = self.run_file(packet(2, False, 0, silence=True))
        values = struct.unpack('<6144f', pcm)
        self.assertFalse(any(values[::3]))
        self.assertTrue(any(values[1::3]))
        self.assertEqual(values[2::3], tuple(-v for v in values[1::3]))

    def test_profile_boundaries(self):
        # Five dynamic inputs and a 5.0 bed have the same width.
        adaptive = packet(5, False, 0)
        for mode in ('core', 'objects', 'wet'):
            self.run_file(adaptive, kind='ac4-ajoc-' + mode, reject=True)
        bed = [(0, 2), (1, 1), (2, 3)]
        for bad in (frame(3, 0), adaptive + frame(3, 0), packet(5, False, 1),
                    packet(5, False, 0, dmx_assignment=bed), packet(5, False, 0, assignment=bed),
                    packet(7, True, 0, compat=1), packet(9, False, 0, compat=2), packet(11, True, 0, compat=3),
                    packet(2, False, 0, control=matrix(2, False, hold=True)),
                    packet(2, False, 0, spx=True), packet(2, False, 0, extension=b'\xf0'),
                    packet(2, False, 0, dmx=[(0, 1)]), packet(2, False, 0, dmx=timing(0)),
                    packet(2, False, 0, umx=timing(0)), packet(2, False, 0, umx=[(0, 2)])):
            self.run_file(bad, reject=True)


class AdaptiveHost(unittest.TestCase):
    def test_main_dual_lfe_fragmented_updates(self):
        from fixtures.ac4_main import channels, fragments

        # A stereo channel group precedes the direct bed in presentation
        # order. The wet matrix has a different update clock from the bed.
        frames = [p for i in range(3) for p in fragments(
            i, (dual_group(i, 3, mixed=True, standard=False), channels(i, 1, index=3)),
            index=11, fraction=4, refs=(1, 0), reverse=True)]
        options = dict(ajoc='main', grouped_channels=True, bind_slots=True, hfr=True)
        with library.ac4_reader(**options) as old:
            with self.assertRaises(ooa.Error) as error:
                list(old.decode(frames))
            self.assertEqual(error.exception.status_name, 'unsupported')
        with library.ac4_reader(**options, direct_dual_lfe=True) as r:
            raw = b''.join(frames)
            blocks = list(r.decode(raw[i:i+3] for i in range(0, len(raw), 3)))
            r.reset(epoch=0)
            self.assertEqual(list(r.decode(frames, preroll=1)), blocks[1:])
        self.assertEqual([b.frames for b in blocks], [1601, 1602, 1601])
        for i, b in enumerate(blocks):
            self.assertEqual((b.access_unit, b.lookahead_access_units, b.channels, b.lfe_count,
                              b.channel_signal_mask), (4*i, 7, 17, 2, 12))
            self.assertEqual([(s.bed_instance, s.bed_role) for s in b.slots if s.kind == 2],
                             [(1, 3), (1, 16), (0, 0), (0, 1), (1, 0), (1, 1), (1, 2), (1, 4), (1, 5)])
            self.assertEqual([(s.isf_ring, s.isf_number) for s in b.slots[4:8]],
                             [(0, 1), (0, 2), (0, 3), (1, 1)])
            self.assertEqual([s.dynamic_ordinal for s in b.slots if s.kind == 4], list(range(4)))
            when, ramp = ((53, 1536), (39, 512), (117, 1536))[i]
            self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for u in b.object_updates],
                             [(2, 0, 0), (3, 0, 0)] +
                             [(ch, 7+i, 512) for ch in (0, 1, 4, 5, 6, 7, 11, 12, 13, 14, 15, 16)] +
                             [(ch, when, ramp) for ch in (8, 9, 10)])
            for u, db in zip(b.object_updates[2:14], (8, 11, 1, 2, 3, 4, 5, 6, 7, 9, 10, 0), strict=True):
                self.assertAlmostEqual(u.gain, 10**(-db/20), delta=1e-14)
        caps = library.capabilities()
        if caps['isf'] and caps['oamd_render'] and library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            for b, rendered in zip(blocks, render_objects(library, blocks, layout='5.1'), strict=True):
                left, right = b.pcm[::17], b.pcm[1::17]
                for n, value in enumerate(rendered.planes[3]):
                    phase = min(1, max(0, (b.start_sample+n-6)/513))
                    target = left[n] * 10**(-8/20) + right[n] * 10**(-11/20)
                    self.assertAlmostEqual(value, phase*target, delta=2e-8)

    def test_main_dual_lfe_group_splice(self):
        from fixtures.ac4_main import channels, elements, unit

        # Both short segments are still in QMF lookahead at the splice.
        # Move the bed from a mixed group into a separate direct group,
        # changing its gain, instance and position relative to the CAS.
        mixed, separate = [], []
        for i in (0, 1):
            pair = channels(i, 1, index=12)
            matrix = elements(packet(2, False, i, index=12, wet=True), index=12)
            mixed.append(unit(i, (pair, dual_group(i, 12, mixed=True)), index=12, gains=(0, 24)))
            separate.append(unit(i, (dual_group(i, 12, mixed=False), matrix, pair), index=12, reverse=True,
                                 config=5, classifiers=(1, 1, 4), gains=(12, 24, 0)))
        with library.ac4_reader(ajoc='main', grouped_channels=True, bind_slots=True, direct_dual_lfe=True) as r:
            blocks = list(r.decode(mixed+separate))
            self.assertEqual([b.start_sample for b in blocks], [0, 400, 800, 1200])
            for k, segment in enumerate((mixed, separate)):
                r.reset()
                for b, fresh in zip(blocks[2*k:2*k+2], r.decode(segment), strict=True):
                    self.assertEqual((b.pcm, b.slots, b.object_updates), (fresh.pcm, fresh.slots, fresh.object_updates))
                    self.assertEqual(b.channel_signal_mask, (12, 3 << 15)[k])
                    self.assertEqual([s.bed_instance for s in b.slots[:2]], [1-k]*2)
        for a, b in zip(blocks[:2], blocks[2:], strict=True):
            for ch in (0, 1):
                self.assertTrue(any(a.pcm[ch::17]))
                self.assertLess(max(abs(x * 10**(3/20) - y) for x, y in zip(a.pcm[ch::17], b.pcm[ch::17])), 2e-8)

    def test_main_dual_lfe_sources(self):
        from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC_LFE, bed_mask
        from fixtures.ac4_main import channels, direct, elements, unit

        bed = direct(0, (3, 2), (bed_mask(0x20f), BED_CONTINUE), bed_lfe_lane=(0, 1))
        ajoc = elements(packet(2, False, 0))
        with library.ac4_reader(ajoc='main', bind_slots=True, direct_dual_lfe=True) as r:
            b, = r.decode([unit(0, (ajoc, bed), compat=2)])
            self.assertEqual((b.lfe_count, b.channels, b.channel_signal_mask), (2, 10, 0))
            self.assertEqual([s.bed_role for s in b.slots[:2]], [3, 16])
        with library.ac4_reader(ajoc='main', bind_slots=True, direct_dual_lfe=True, wide_objects=True) as r:
            rows = elements(routed_packet(2, False, 0, (0, 1)*12 + (0,)))
            wide, = r.decode([unit(0, (rows, bed))])
            self.assertEqual((wide.channels, wide.lfe_count, len(wide.object_updates)), (32, 2, 32))
            for i in range(2):
                self.assertEqual(wide.pcm[i::32], b.pcm[i::10])
            self.assertEqual(wide.pcm[31::32], b.pcm[9::10])
        low = direct(0, (1,), (DYNAMIC_LFE,))
        displaced = direct(0, (2, 3), (bed_mask(0x20f), BED_CONTINUE), bed_lfe_lane=(0, 1))
        with library.ac4_reader(ajoc='main', grouped_channels=True, bind_slots=True, direct_dual_lfe=True) as r:
            for groups in ((low, low), (low, channels(0, 4)), (low, elements(packet(2, True, 0))),
                           (bed, low), (bed, bed), (displaced, ajoc)):
                with self.assertRaises(ooa.Error) as error:
                    list(r.decode([unit(0, groups)]))
                self.assertEqual(error.exception.status_name, 'unsupported')
                r.reset()
            # Same bed next to channel-coded stereo. Its second lane
            # carries only LFE2; the first now contains both surrounds.
            compact = direct(0, (5, 0), (bed_mask(0x20f), BED_CONTINUE), bed_lfe_lane=(0, 1))
            cas, = r.decode([unit(0, (channels(0, 1), compact))])
            self.assertEqual((cas.lfe_count, cas.channels, cas.channel_signal_mask), (2, 9, 12))
            for src, dest in zip((0, 1, 5, 6, 7, 8, 9), (0, 1, 4, 5, 6, 7, 8), strict=True):
                self.assertEqual(b.pcm[src::10], cas.pcm[dest::9])

    def test_main_direct_bed_with_interleaved_matrices(self):
        from dataclasses import replace
        from ac4_group_timing import UMX_GROUP, UP, properties
        from fixtures.ac4_adaptive import assigned_full
        from fixtures.ac4_direct import DYNAMIC, assigned, bed_mask
        from fixtures.ac4_group_timing import group, packet as shared
        from fixtures.ac4_main import channels, direct, elements, fragments

        # Adaptive L/R + point, direct 5.1, static matrix, direct point.
        # The direct bed carries LFE at metadata index 3 and ASF plane 5.
        # The second matrix shares the direct group's time, the first
        # uses its own, then borrows the downmix's time in frame 1.
        counts, roles = (5, 1), (bed_mask(15), DYNAMIC)
        packets, left, bed, right = [], [], [], []
        for i in range(3):
            left.append(assigned_full(3, False, i, bed_code(0), 2, index=3, wet=True))
            # No group updates in frame 1. In frame 2 direct ASF
            # restarts while its separate metadata reuses frame 0.
            schedule = timing(7) if i == 1 else timing(7, (0, 1))
            empty = group(schedule) if i == 1 else None
            bed.append(assigned(i, counts, roles, index=3, bed_lfe_lane=0, oamd=empty))
            values = (properties(UP), [], [(6, 4)]*3)[i]
            right.append(shared(i, UMX_GROUP + values, index=3, oamd=group(schedule)))
            source = direct(i, counts, roles, index=3, bed_lfe_lane=0, oamd=empty)
            if i == 2:
                source.lanes = [(descriptor, True, data) for descriptor, _, data in source.lanes]
            source.lanes.insert(0, elements(left[-1], index=3, umx_assignment_bits=6).lanes[0])
            source.lanes.insert(2, elements(right[-1], index=3).lanes[0])
            packets.extend(fragments(i, (source, channels(i, 0, index=3)), index=11, fraction=4, reverse=True))
        with library.ac4_reader(ajoc='adaptive', bind_slots=True) as r:
            adaptive = list(r.decode(left))
        with library.ac4_reader(direct_objects=True, direct_qmf=True, direct_lfe=True,
                                bind_oamd=True, bind_slots=True) as r:
            direct_blocks = list(r.decode(bed))
        with library.ac4_reader(ajoc='wet', bind_slots=True) as r:
            static = list(r.decode(right))
        with library.ac4_reader(ajoc='main', grouped_channels=True, hfr=True, bind_slots=True) as r:
            data = b''.join(packets)
            blocks = list(r.decode(data[i:i+3] for i in range(0, len(data), 3)))
            r.reset(epoch=0)
            self.assertEqual(list(r.decode(packets, preroll=1)), blocks[1:])
        for i, (b, x, y, z) in enumerate(zip(blocks, adaptive, direct_blocks, static, strict=True)):
            self.assertEqual((b.access_unit, b.frames, b.channels, b.channel_signal_mask), (4*i, x.frames, 14, 1<<13))
            self.assertEqual([s.bed_instance for s in b.slots if s.kind == 2], [1, 0, 0, 1, 1, 1, 1, 1, 2])
            self.assertEqual([s.dynamic_ordinal for s in b.slots if s.kind == 4], list(range(5)))
            expected = []
            for src, dest in ((x, (1, 2, 3)), (y, (0, 4, 5, 6, 7, 8, 12)), (z, (9, 10, 11))):
                for k, ch in enumerate(dest):
                    self.assertEqual(b.pcm[ch::14], src.pcm[k::src.channels])
                expected.extend(replace(u, signal_index=dest[u.signal_index]) for u in src.object_updates)
            self.assertEqual(list(b.object_updates[1:]), sorted(expected, key=lambda u: (u.sample_offset, u.signal_index)))

    def test_main_mixed_oamd_sources_and_reset(self):
        from ac4_direct_qmf import direct
        from fixtures.ac4_adaptive import common_trim
        from fixtures.ac4_direct import DYNAMIC
        from fixtures.ac4_main import channels, direct as points, elements, unit

        # Equal widths and static flags cannot identify a direct lane:
        # its predictor, matrix and signal source are different.
        def source(seq, mixed, *, trim=(), damaged=False):
            count = 1 if mixed else 2
            group = points(0, (2,)*count, (DYNAMIC,)*count, index=12)
            if damaged:
                group.oamd = group.oamd[:-1]
            if mixed:
                group.lanes.extend(elements(routed_packet(2, False, 0, (1, 0), index=12,
                                                          common=trim or [(1, 1), (0, 2)]),
                                            index=12, common_bits=sum(n for _, n in trim) or 3).lanes)
            group.lanes.extend(elements(packet(1, False, 0, index=12), index=12).lanes)
            return unit(seq, (group, channels(0, 0, index=12)), index=12)

        common = common_trim(height=8)
        first = source(0, True, trim=common)
        splice = source(0, False)
        missing = combine(0, [packet(2, False, 0, index=12), direct(2, 0, 12)], index=12)
        with library.ac4_reader(ajoc='main', grouped_channels=True, bind_slots=True) as r:
            for packets, status, stage in (([first, source(1, False)], 'unsupported', 'base'),
                                           ([source(0, True, damaged=True)], 'corrupt', 'oamd'),
                                           ([missing], 'unsupported', 'oamd')):
                with self.assertRaises(ooa.Error) as error:
                    list(r.decode(packets))
                self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']), (status, stage))
                r.reset()
            x, y = r.decode([first, splice])
            r.reset()
            fresh, = r.decode([splice])
        self.assertEqual((y.pcm, y.object_updates), (fresh.pcm, fresh.object_updates))
        self.assertNotEqual(x.pcm, y.pcm)
        for u in x.object_updates:
            self.assertAlmostEqual(u.gain, 10**(-1.2/20) if u.signal_index < 6 else 1.)

    def test_main_direct_group_inheritance(self):
        from ac4_mp4 import bits
        from fixtures.ac4_direct import DYNAMIC, bed_mask
        from fixtures.ac4_main import direct, elements, unit

        # Two directly coded mono beds. The first gives -6 dB and
        # the second copies the preceding object's gain (Table 101).
        def signal(position, distribute):
            fields = [(1, 1), (1, 1), (distribute, 1), (0, 1)] + timing(7, (0, 1))
            fields += [(0, 4), (20, 6), (0, 1), (3, 5), (0, 1)]
            group = direct(0, (1, 1), (bed_mask(2), bed_mask(2)), oamd=bits(fields))
            common = [(1, 1), (distribute, 1), (0, 1)]
            group.lanes.insert(position, elements(packet(1, False, 0, common=common)).lanes[0])
            return unit(0, (group, direct(0, (1,), (DYNAMIC,))))

        with library.ac4_reader(ajoc='main', bind_slots=True) as r:
            for position, distribute in ((1, False), (2, True)):
                with self.assertRaises(ooa.Error) as error:
                    r.push(signal(position, distribute))
                self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']),
                                 ('unsupported', 'oamd'))
                r.reset()
        with library.ac4_reader(ajoc='main', bind_slots=True, allow_distributed_beds=True) as r:
            block, = r.decode([signal(0, True)])
        self.assertTrue(block.distribute_bed_channels)
        gains = [u.gain for u in block.object_updates if u.signal_index in (2, 3)]
        self.assertEqual(len(gains), 2)
        for gain in gains:
            self.assertAlmostEqual(gain, 10**(-6/20))

    def test_main_mixed_group_timing_and_preroll(self):
        from dataclasses import replace
        from ac4_group_timing import CORE, DOWN, UP, UMX_DMX, UMX_GROUP, properties
        from fixtures.ac4_adaptive import group_fragments
        from fixtures.ac4_group_timing import group, packet as shared

        # The static lane uses group timing. The adaptive lane derives
        # its own Full timing from its Core, with LFE ahead of the rows.
        fixed, adaptive, parts = [], [], []
        for i in range(3):
            common = group(CORE)
            points = properties(UP) if not i else [(6, 4)]*3
            down = properties(DOWN, True) if not i else [(2, 3)] + [(6, 4)]*2
            fixed.append(shared(i, UMX_GROUP + points, oamd=common, index=3))
            adaptive.append(shared(i, UMX_DMX + [(2, 3)] + points, lfe=True, oamd=common, index=3,
                                   dmx=timing(7, (i, 1)) + down))
            parts.extend(group_fragments(4*i, [fixed[-1], adaptive[-1]], index=11, fraction=4,
                                         slots=(3, 2), identifier=7))
        with library.ac4_reader(ajoc='wet', bind_slots=True) as r:
            left = list(r.decode(fixed))
        with library.ac4_reader(ajoc='adaptive', bind_slots=True) as r:
            right = list(r.decode(adaptive))
        with library.ac4_reader(ajoc='main', bind_slots=True, hfr=True, presentation_id=7) as r:
            stream = b''.join(parts)
            blocks = list(r.decode(stream[i:i+3] for i in range(0, len(stream), 3)))
            r.reset(epoch=0)
            self.assertEqual(list(r.decode(parts, preroll=1)), blocks[1:])
            # A static lane has no Core schedule, even next to an
            # adaptive lane with a valid one.
            bad = shared(0, UMX_DMX + properties(UP), oamd=group(CORE), index=3)
            r.reset()
            with self.assertRaises(ooa.Error) as error:
                list(r.decode([combine(0, [adaptive[0], bad], index=3, identifier=7)]))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']), ('corrupt', 'oamd'))
        for i, (b, x, y) in enumerate(zip(blocks, left, right, strict=True)):
            self.assertEqual((b.frames, b.access_unit, b.lookahead_access_units), (x.frames, 4*i, 7))
            self.assertEqual([b.pcm[j::7] for j in range(7)],
                             [y.pcm[::4]] + [x.pcm[j::3] for j in range(3)] + [y.pcm[j::4] for j in range(1, 4)])
            expected = [replace(u, signal_index=u.signal_index+1) for u in x.object_updates]
            expected += [replace(u, signal_index=u.signal_index+3 if u.signal_index else 0) for u in y.object_updates]
            self.assertEqual(list(b.object_updates), sorted(expected, key=lambda u: (u.sample_offset, u.signal_index)))
            self.assertEqual({u.sample_offset for u in b.object_updates}, {49, 7 + 32*i})
            self.assertEqual([s.dynamic_ordinal for s in b.slots[1:]], list(range(6)))

    def test_main_one_and_two_group_splices(self):
        from fixtures.ac4_main import elements, unit

        # At 120 fps, the old three intervals can all be pending when
        # the two elements split into separately attenuated groups.
        single, split = [], []
        for i in range(3):
            pair = mixed_downmix(i, 12)
            single.append(combine(i, pair, index=12, identifier=7))
            groups = [elements(source, index=12) for source in pair]
            split.append(unit(i, groups, index=12, gains=(24, 12) if not i else 'keep'))
        with library.ac4_reader(ajoc='main', bind_slots=True, presentation_id=7) as r:
            blocks = list(r.decode(single + split + single))
        self.assertEqual([b.start_sample for b in blocks], list(range(0, 3600, 400)))
        for x, y, z in zip(blocks[:3], blocks[3:6], blocks[6:], strict=True):
            self.assertEqual(x.pcm, z.pcm)
            self.assertEqual((x.slots, x.object_updates), (y.slots, y.object_updates))
            self.assertEqual(x.object_updates, z.object_updates)
            for j in range(7):
                gain = 10**((-6 if 1 <= j <= 3 else -3)/20)
                self.assertEqual(y.pcm[j::7], array('f', (gain*v for v in x.pcm[j::7])))

    def test_main_equal_width_downmix_change(self):
        # Five adaptive inputs have a different Qin order and OAMD
        # syntax from static 5.0. Both produce six full-band objects.
        first = packet(1, False, 0)
        fixed = frame(3, 0, objects=6)
        adaptive = packet(5, False, 0, wet=True)
        start = combine(0, [first, fixed])
        splice = combine(0, [first, adaptive])
        with library.ac4_reader(ajoc='main', bind_slots=True) as r:
            with self.assertRaises(ooa.Error) as error:
                list(r.decode([start, combine(1, [first, adaptive])]))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['access_unit']),
                             ('unsupported', 1))
            r.reset()
            a, b = r.decode([start, splice])
            self.assertNotEqual(a.pcm, b.pcm)
            r.reset()
            fresh, = r.decode([splice])
            self.assertEqual((b.pcm, b.object_updates), (fresh.pcm, fresh.object_updates))

    def test_main_speaker_bed_and_delayed_objects(self):
        from dataclasses import replace
        from fixtures.ac4_direct import DYNAMIC, assigned
        from fixtures.ac4_main import channels, direct, fragments
        from ooa.ac4_scene import render_objects

        # At 120 fps, the splice arrives with both previous frames pending.
        # The mono dialogue and 5.1 occupy independent beds. Direct objects
        # retain their separately clocked updates and trim.
        seqs = (0, 1, 0, 1, 2)
        gains = ((0, 24, 63), 'keep', 'keep', (12, 0, 0), None)
        audio = []
        points = []
        for i, seq in enumerate(seqs):
            points.append(assigned(seq, (2,), (DYNAMIC,), index=12))
            groups = (direct(seq, (2,), (DYNAMIC,), index=12),
                      channels(seq, 0, index=12), channels(seq, 4, index=12))
            audio.extend(fragments(seq, groups, config=5, classifiers=(4, 4, 1), refs=(1, 2, 0),
                                   index=12, gains=gains[i], reverse=True))
        options = dict(bind_slots=True, trim_layout='5.1')
        with library.ac4_reader(direct_objects=True, bind_oamd=True, direct_qmf=True, **options) as r:
            separate = list(r.decode(points))
        with library.ac4_reader(ajoc='main', grouped_channels=True, **options) as r:
            combined = list(r.decode(audio))
        self.assertEqual(len(combined), len(seqs))
        for i, (block, point) in enumerate(zip(combined, separate)):
            self.assertEqual((block.channels, block.access_unit, block.source_bytes, block.frames, block.start_sample,
                              block.lookahead_access_units), (9, i, len(audio[i]), 400, i*400, 3))
            self.assertEqual((block.channel_signal_mask, block.channel_signal_count,
                              block.object_signal_count, block.object_count), (127, 7, 2, 9))
            self.assertEqual([s.bed_role for s in block.slots[:7]], [3, 2, 0, 1, 2, 4, 5])
            self.assertEqual([s.bed_instance for s in block.slots[:7]], [1, 0, 1, 1, 1, 1, 1])
            self.assertEqual(block.slots[7:], point.slots)
            states = [(u.signal_index, u.sample_offset, u.ramp_samples, u.active, u.gain)
                      for u in block.object_updates[:7]]
            self.assertEqual(states, [(j, 0, 0, True, 1) for j in range(7)])
            self.assertEqual(block.object_updates[7:], tuple(replace(u, signal_index=u.signal_index+7)
                                                             for u in point.object_updates))
            self.assertTrue(all(any(block.pcm[ch::9]) for ch in range(7)))
            for ch in range(2):
                actual = block.pcm[ch+7::9]
                if i < 2:
                    self.assertFalse(any(actual))
                else:
                    self.assertEqual(actual, point.pcm[ch::2])
        if library.can_render_adm_allocentric() and library.capabilities()['oamd_render']:
            # The 5.1 speaker layout is L R C LFE Ls Rs. The mono
            # dialogue joins C and the separately rendered points.
            together = render_objects(library, combined, layout='5.1')
            individual = render_objects(library, separate, layout='5.1')
            for i, (out, point, block) in enumerate(zip(together, individual, combined, strict=True)):
                for ch, signal in enumerate((2, 3, 4, 0, 5, 6)):
                    source = block.pcm[signal::9]
                    error = max(abs(y-x-(block.pcm[n*9+1] if ch == 2 else 0)-
                                    (point.planes[ch][n] if i >= 2 else 0))
                                for n, (x, y) in enumerate(zip(source, out.planes[ch], strict=True)))
                    self.assertLess(error, 2e-8)

    def test_main_channel_and_object_beds_in_playback(self):
        from fixtures.ac4_direct import DYNAMIC_LFE, bed_code
        from fixtures.ac4_main import channels, direct, unit

        # Both programmes bind two L/R beds and an object-coded LFE.
        # Only the group order differs, so adjacent interval blocks
        # require distinct source masks despite identical slot identities.
        units = [unit(i, (channels(i, 1), direct(i, (2,), (bed_code(0),)),
                          direct(i, (1,), (DYNAMIC_LFE,))), other_refs=(1, 0, 2),
                      config=5, classifiers=(1, 1, 4)) for i in range(3)]
        options = dict(ajoc='main', bind_slots=True, grouped_channels=True)
        with library.ac4_playback({7: options, 8: options}) as playback:
            intervals = list(playback.decode(units))
        self.assertEqual(len(intervals), 3)
        for interval in intervals:
            a, = interval.programs[7]
            b, = interval.programs[8]
            self.assertEqual(a.slots, b.slots)
            self.assertEqual((a.channel_signal_mask, b.channel_signal_mask), (0b000110, 0b011000))
            self.assertEqual((a.object_signal_count, b.object_signal_count), (4, 4))
            self.assertNotEqual(a.object_updates, b.object_updates)
            for i, j in enumerate((0, 3, 4, 1, 2, 5)):
                self.assertEqual(a.pcm[i::6], b.pcm[j::6])

    def test_regrouped_main_playback(self):
        from fixtures.ac4_main import regrouped

        options = dict(ajoc='main', grouped_channels=True, bind_slots=True, hfr=True)
        for fraction, lengths in ((1, [400, 400, 401]), (2, [800, 801, 801]), (4, [1601, 1602, 1601])):
            units = regrouped(11, fraction)
            stream = b''.join(units)
            with library.ac4_playback({7: options, 8: options}) as playback:
                intervals = []
                for item in playback.decode(stream[i:i+3] for i in range(0, len(stream), 3)):
                    intervals.append(item)
                    playback.select(8 if len(intervals) == 1 else 7)
                self.assertEqual([x.selected_id for x in intervals], [7, 8, 7])
                self.assertEqual([x.frames for x in intervals], lengths)
                playback.reset(epoch=0)
                self.assertEqual([x.programs for x in playback.decode(units)], [x.programs for x in intervals])
            for identifier, masks in ((7, (12, 12, 24)), (8, (24, 24, 12))):
                with library.ac4_reader(presentation_id=identifier, **options) as reader:
                    first = list(reader.decode(regrouped(11, fraction, (1, 1, 1))))
                    reader.reset()
                    last = list(reader.decode(regrouped(11, fraction, (2, 2, 2)), preroll=2))
                for i, ref in enumerate(first[:2] + last):
                    b, = intervals[i].programs[identifier]
                    self.assertEqual((b.pcm, b.slots, b.object_updates), (ref.pcm, ref.slots, ref.object_updates))
                    self.assertEqual((b.start_sample, b.access_unit, b.source_byte_offset, b.source_bytes),
                                     (sum(lengths[:i]), i*fraction, sum(map(len, units[:i*fraction])),
                                      sum(map(len, units[i*fraction:(i+1)*fraction]))))
                    self.assertEqual(b.channel_signal_mask, masks[i])
                    low, = (u for u in b.object_updates if not u.signal_index)
                    self.assertEqual((low.sample_offset, low.ramp_samples), (7 if i < 2 else 23, 512))
                    self.assertAlmostEqual(low.gain, 10**(-6/20))

    def test_main_rebuilds_groups_only_at_a_compatible_splice(self):
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE, assigned, bed_code
        from fixtures.ac4_main import channels, direct, elements, unit

        # Three pending QMF intervals at 120 fps. The two L/R beds
        # exchange sources, then an A-JOC group takes over all OAS.
        def groups(i):
            return (channels(i, 1, index=12), direct(i, (2,), (bed_code(0),), index=12),
                    direct(i, (1,), (DYNAMIC_LFE,), index=12))

        cas, bed, point = groups(0)
        a = b''.join(unit(i, groups(i), config=5, classifiers=(1, 1, 4),
                          gains=(12, 0, 24) if i == 0 else 'keep', index=12) for i in range(3))
        b = unit(0, (bed, cas, point), config=5, classifiers=(1, 1, 4), gains='keep', index=12)
        wet = elements(packet(2, True, 0, wet=True, index=12), index=12)
        c = unit(0, (wet, cas), index=12)
        single = assigned(0, (5,), (DYNAMIC_LFE,), index=12)
        with library.ac4_reader(direct_objects=True, direct_qmf=True, direct_lfe=True,
                                bind_oamd=True, bind_slots=True) as direct_reader:
            solo, = direct_reader.decode([single])
        options = dict(ajoc='main', grouped_channels=True, bind_slots=True, hfr=True)
        with library.ac4_reader(**options) as r:
            chunks = (a, b, c, single, b)
            blocks = list(r.decode(chunks))
            self.assertEqual([x.start_sample for x in blocks], list(range(0, 2800, 400)))
            self.assertEqual([x.channel_signal_mask for x in blocks], [6, 6, 6, 24, 48, 0, 24])
            self.assertEqual(blocks[2].slots, blocks[3].slots)
            self.assertEqual((blocks[5].pcm, blocks[5].object_updates), (solo.pcm, solo.object_updates))
            independent = []
            for chunk in chunks:
                r.reset()
                independent.extend(r.decode([chunk]))
            for block, fresh in zip(blocks, independent, strict=True):
                self.assertEqual((block.pcm, block.slots, block.object_updates),
                                 (fresh.pcm, fresh.slots, fresh.object_updates))
            # Preserve the bus width, low-frequency convention and clock.
            # A new configuration also needs an actual splice marker.
            plain = direct(0, (2,), (DYNAMIC,), index=12)
            pair = elements(packet(2, True, 0, wet=True, index=9), index=9), channels(0, 1, index=9)
            for other in (unit(0, (cas, point), index=12),
                          unit(0, (cas, bed, plain), config=5, classifiers=(1, 1, 4), index=12),
                          unit(0, pair, index=12, fraction=2),
                          unit(3, (wet, cas), index=12)):
                r.reset()
                with self.assertRaises(ooa.Error) as error:
                    list(r.decode([a, other]))
                self.assertEqual((error.exception.status_name, error.exception.diagnostic['access_unit']),
                                 ('unsupported', 3))

    def test_main_group_boundaries_and_fragments(self):
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE, bed_code
        from fixtures.ac4_main import channels, direct, elements, fragments, unit

        options = dict(ajoc='main', bind_slots=True)
        channel = channels(0, 4)
        point = direct(0, (1,), (DYNAMIC,))
        pair = direct(0, (2,), (DYNAMIC,))
        ajoc = elements(packet(1, False, 0))
        with library.ac4_reader(**options) as old:
            for groups in ((channel, ajoc), (point, pair)):
                old.reset()
                with self.assertRaises(ooa.Error) as error:
                    old.push(unit(0, groups))
                self.assertEqual(error.exception.status_name, 'unsupported')
        with library.ac4_reader(grouped_channels=True, allow_distributed_beds=True, **options) as r:
            for data, status in (
                    (unit(0, (channel, pair), compat=1), 'corrupt'),
                    (unit(0, (channel, direct(0, (1,), (DYNAMIC_LFE,)))), 'unsupported'),
                    (unit(0, (channel, direct(0, (2,), (bed_code(0),), distribute=True))), 'unsupported'),
                    (unit(0, (channels(0, 2), point)), 'unsupported'),
                    (unit(0, (channel, channels(0, 0))), 'unsupported'),
                    (unit(0, (channel, elements(routed_packet(1, False, 0, (0,)*13)))), 'unsupported'),
                    (unit(0, (channel, point)) + unit(1, (channels(1, 4), direct(1, (1,), (DYNAMIC,))),
                                                     reverse=True), 'unsupported')):
                r.reset()
                with self.assertRaises(ooa.Error) as error:
                    list(r.decode([data]))
                self.assertEqual(error.exception.status_name, status)
            r.reset()
            block, = r.decode([unit(0, (channel, point), compat=1)])
            self.assertEqual((block.channels, block.frames), (7, 2048))
        parts = [u for seq in range(3)
                 for u in fragments(seq, [channels(seq, 6, index=3),
                                          elements(packet(2, False, seq, wet=True, index=3), index=3)],
                                    index=11, fraction=4, compat=3)]
        with library.ac4_reader(grouped_channels=True, hfr=True, presentation_id=7, **options) as r:
            with self.assertRaises(ooa.Error) as error:
                list(r.decode(parts[:-1]))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['access_unit']), ('truncated', 8))
            r.reset()
            source = b''.join(parts)
            blocks = list(r.decode(source[i:i+3] for i in range(0, len(source), 3)))
        with library.ac4_reader(input_mode='access_unit', grouped_channels=True, hfr=True, **options) as r:
            samples = list(r.decode(p[4:] for p in parts))
        self.assertEqual([b.frames for b in blocks], [1601, 1602, 1601])
        for i, (b, sample) in enumerate(zip(blocks, samples, strict=True)):
            self.assertEqual((b.access_unit, b.source_bytes, b.channels, b.lookahead_access_units),
                             (4*i, sum(map(len, parts[4*i:4*i+4])), 11, 7))
            self.assertEqual((b.pcm, b.slots, b.object_updates), (sample.pcm, sample.slots, sample.object_updates))

    def test_main_direct_bed_and_ajoc_timing(self):
        from dataclasses import replace
        from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC, assigned, bed_mask
        from fixtures.ac4_main import direct, elements, fragments
        from fixtures.ac4_adaptive import assigned_full

        self.assertTrue(library.feature_support('ac4_ajoc_main'))
        with self.assertRaises(ValueError):
            library.ac4_reader(ajoc='main')

        counts = (3, 2, 1)
        roles = (bed_mask(15), BED_CONTINUE, DYNAMIC)
        # LFE belongs to the second bed. The first group has two A-JOC
        # matrices with a shared schedule and an individual schedule.
        from fixtures.ac4_group_timing import group, packet as shared
        from ac4_group_timing import CORE, DOWN, UP, properties
        ajoc, bed, mixed = [], [], []
        for i in range(3):
            a = shared(i, [(0, 2)] + (properties(UP) if not i else [(6, 4)]*3),
                       dmx=[(0, 1)] + (properties(DOWN) if not i else [(6, 4)]*2),
                       oamd=group(CORE), index=3)
            b = assigned_full(3, False, i, bed_code(0), 2, index=3, wet=True)
            ajoc.append(combine(i, [a, b], index=3, assignments=((1, 1), (1, 6))))
            bed.append(assigned(i, counts, roles, index=3, bed_lfe_lane=0))
            first = elements(a, index=3)
            first.lanes.extend(elements(b, index=3, umx_assignment_bits=6).lanes)
            second = direct(i, counts, roles, index=3, bed_lfe_lane=0)
            mixed.append(fragments(i, [second, first], refs=(1, 0), reverse=True, index=11, fraction=4))
        with library.ac4_reader(ajoc='adaptive', bind_slots=True) as r:
            left = list(r.decode(ajoc))
        with library.ac4_reader(direct_objects=True, direct_qmf=True, direct_lfe=True,
                                bind_oamd=True, bind_slots=True) as r:
            right = list(r.decode(bed))
        with library.ac4_reader(ajoc='main', hfr=True, presentation_id=7, bind_slots=True) as r:
            raw = b''.join(part for group in mixed for part in group)
            blocks = list(r.decode(raw[i:i+5] for i in range(0, len(raw), 5)))
            r.reset()
            with self.assertRaises(ooa.Error) as error:
                list(r.decode(mixed[0] + mixed[1][:-1]))
            diag = error.exception.diagnostic
            self.assertEqual((error.exception.status_name, diag['access_unit'], diag['byte']),
                             ('truncated', 4, sum(map(len, mixed[0]))))
        self.assertEqual(len(blocks), 3)
        for i, (block, a, b) in enumerate(zip(blocks, left, right)):
            self.assertEqual((block.access_unit, block.source_bytes, block.presentation_id,
                              block.start_sample, block.frames, block.lookahead_access_units),
                             (4*i, sum(map(len, mixed[i])), 7, a.start_sample, a.frames, 4*a.lookahead_access_units+3))
            self.assertEqual(block.channels, 13)
            self.assertEqual(block.slots[0].bed_instance, 1)
            self.assertEqual([s.bed_role for s in block.slots if s.kind == 2], [3, 0, 1, 0, 1, 2, 4, 5])
            self.assertEqual([s.dynamic_ordinal for s in block.slots if s.kind == 4], list(range(5)))
            # Compare every plane and every property, including a direct
            # -4 dB LFE in table position 3 and its inherited gain.
            self.assertEqual([block.pcm[j::13] for j in range(13)],
                             [b.pcm[::7]] + [a.pcm[j::6] for j in range(6)] + [b.pcm[j::7] for j in range(1, 7)])
            expected = [replace(u, signal_index=u.signal_index+1) for u in a.object_updates]
            expected += [replace(u, signal_index=u.signal_index+6 if u.signal_index else 0) for u in b.object_updates]
            self.assertEqual(list(block.object_updates), sorted(expected, key=lambda u: (u.sample_offset, u.signal_index)))
        if library.can_render_adm_allocentric() and library.capabilities()['oamd_render']:
            from ooa.ac4_scene import render_objects
            def speakers(source):
                return list(render_objects(library, source, layout='5.1.4'))
            for block, a, b in zip(speakers(blocks), speakers(left), speakers(right)):
                for actual, x, y in zip(block.planes, a.planes, b.planes):
                    self.assertLess(max(abs(z-u-v) for z, u, v in zip(actual, x, y)), 2e-8)

    def test_main_shared_oamd_and_role_order(self):
        from ac4_group_timing import CORE, DOWN, UP, properties
        from fixtures.ac4_group_timing import group, packet as shared
        from fixtures.ac4_main import elements, unit, presentation

        shared_md = group(CORE)
        a = shared(0, [(0, 2)] + properties(UP), oamd=shared_md)
        b = shared(0, [(0, 2)] + properties(DOWN + (14,), True), lfe=True, oamd=shared_md)
        pair = [elements(a), elements(b)]
        # Both static: the presentation carries 5.1 Core corrections.
        raw = unit(0, pair, shared_oamd=True, pres=presentation(static_core=True, corrections=True))
        with library.ac4_reader(ajoc='main', bind_slots=True) as r:
            block, = r.decode([raw])
        self.assertEqual([(u.signal_index, u.sample_offset, round(u.x*62)) for u in block.object_updates[1:]],
                         [(k+1, 49, x) for k, x in enumerate((*UP, *DOWN, 14))])
        # Every physical source is independent. Clearing the global bit
        # conflicts even though two groups reference the same OAMD index.
        changed = raw[:6] + bytes([raw[6] & ~0x20]) + raw[7:]
        with library.ac4_reader(ajoc='main', bind_slots=True, presentation_id=7) as r:
            with self.assertRaises(ooa.Error) as error:
                r.push(changed)
            self.assertEqual(error.exception.status_name, 'corrupt')
        # Adaptive Full disables the virtual static core of the presentation.
        # A static 5.1 group comes first. Group 2 is the main programme.
        triple = [*pair, elements(packet(1, False, 0))]
        stream = unit(0, triple, refs=(1, 2, 0), config=5, classifiers=(4, 4, 1),
                      pres=presentation((63, 0, 0), corrections=True), reverse=True)
        with library.ac4_reader(ajoc='main', bind_slots=True) as r:
            joined, = r.decode([stream])
        self.assertEqual((joined.channels, joined.lfe_first), (9, True))
        self.assertEqual([any(joined.pcm[ch::9]) for ch in range(9)], [False]*4 + [True]*5)
        self.assertEqual([joined.pcm[ch::9] for ch in range(6, 9)], [block.pcm[ch::7] for ch in range(1, 4)])

    def test_main_controls_and_delayed_splice(self):
        from fixtures.ac4_adaptive import assigned_full, common_trim
        from fixtures.ac4_direct import DYNAMIC, bed_code as direct_bed
        from fixtures.ac4_main import direct, elements, unit

        # Three blocks of lookahead. A fresh splice keeps the timebase
        # but resets both OAMD and the presentation's b_keep memory.
        common = common_trim(height=8)
        a = elements(packet(1, False, 0, index=12, common=common), index=12,
                     common_bits=sum(n for _, n in common))
        b = direct(0, (1,), (DYNAMIC,), index=12)
        with library.ac4_reader(ajoc='main', bind_slots=True) as r:
            muted, resumed = r.decode([unit(0, (a, b), index=12, gains=(0, 63)),
                                       unit(0, (a, b), index=12, gains='keep')])
        self.assertEqual((muted.start_sample, resumed.start_sample), (0, 400))
        self.assertEqual(muted.object_updates, resumed.object_updates)
        self.assertFalse(any(muted.pcm[2::3]))
        self.assertTrue(any(resumed.pcm[2::3]))
        for ch in range(2):
            self.assertEqual(muted.pcm[ch::3], resumed.pcm[ch::3])
        for u in muted.object_updates:
            self.assertAlmostEqual(u.gain, 10**(-1.2/20) if u.signal_index < 2 else 1.)

        direct_group = direct(0, (2,), (direct_bed(0),), distribute=True)
        with library.ac4_reader(ajoc='main', bind_slots=True, allow_distributed_beds=True) as r:
            for flag in (False, True):
                first = assigned_full(3, False, 0, bed_code(0), 2, common=[(1, 1), (flag, 1), (0, 1)])
                data = unit(0, [elements(first, umx_assignment_bits=6), direct_group])
                if flag:
                    block, = r.decode([data])
                    self.assertTrue(block.distribute_bed_channels)
                else:
                    with self.assertRaises(ooa.Error) as error:
                        r.push(data)
                    self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']),
                                     ('unsupported', 'oamd'))
                    r.reset()

    def test_main_limits_and_reset(self):
        from fixtures.ac4_main import direct, elements, presentation, unit
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE
        a = elements(packet(2, True, 0))
        b = direct(0, (5,), (DYNAMIC,))
        pair = (a, b)
        valid = unit(0, pair, compat=2)
        with library.ac4_reader(ajoc='main', bind_slots=True) as r:
            for data, status in (
                (unit(0, pair, compat=1), 'corrupt'),
                (unit(0, (elements(routed_packet(2, False, 0, (1,)*13)), a), compat=1), 'corrupt'),
                (unit(0, (a, direct(0, (1,), (DYNAMIC_LFE,)))), 'unsupported'),
                (unit(0, (b, b)), 'unsupported'),
                (unit(0, pair, config=2), 'unsupported'),
                (unit(0, pair, pres=presentation(associated=True)), 'unsupported'),
                (unit(0, pair, config=5), 'unsupported'),
                (unit(0, pair, config=5, classifiers=(1, 5)), 'unsupported'),
                (unit(0, pair, config=5, classifiers=(4, 4)), 'unsupported'),
                (unit(0, (elements(routed_packet(2, False, 0, (0,)*15)), a)), 'unsupported'),
                (valid + unit(1, [elements(packet(2, True, 1)), direct(1, (5,), (DYNAMIC,))],
                              reverse=True), 'unsupported')):
                r.reset()
                with self.assertRaises(ooa.Error) as error:
                    list(r.decode([data]))
                self.assertEqual(error.exception.status_name, status)
            r.reset()
            out, = r.decode([valid])
            self.assertEqual((out.channels, out.frames), (9, 2048))

        def wide(rows):
            return unit(0, [elements(routed_packet(2, False, 0, (0,)*rows)), b])
        with library.ac4_reader(ajoc='main', bind_slots=True, wide_objects=True) as r:
            block, = r.decode([wide(25)])
            self.assertEqual(block.channels, 30)
            self.assertTrue(all(any(block.pcm[i::30]) for i in range(30)))
            r.reset()
            with self.assertRaises(ooa.Error) as error:
                r.push(wide(26))
            self.assertEqual(error.exception.status_name, 'unsupported')
        with library.ac4_reader(ajoc='adaptive', bind_slots=True) as r:
            with self.assertRaises(ooa.Error) as error:
                r.push(valid)
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_independent_matrix_updates_and_lfe(self):
        # First lane has a dry object at top front left, -6 dB over
        # 512 samples. Second lane has a wet-only object at rear right
        # and a -3 dB LFE. The next two AUs update one lane each.
        left = timing(21, (1, 1)) + [(0, 4), (20, 6), (0, 12), (31, 5), (3, 2), (0, 1), (2, 2)]
        right = timing(7, (0, 0)) + [(0, 4), (17, 6), (0, 1)] + [(2, 2)]*2
        right += [(1, 2), (62, 6), (62, 6), (0, 5), (3, 2), (0, 1)]
        first = [left, timing(0), timing(3, (0, 0)) + [(6, 4), (2, 2)]]
        second = [right, timing(1, (0, 0)) + [(2, 4), (2, 2), (2, 2), (6, 4)], timing(0)]
        units = [combine(i, [packet(1, False, i, umx=first[i], index=11),
                             packet(2, True, i, umx=second[i], index=11, wet=True)], index=11) for i in range(3)]
        # Dedicated LFE is identified by the block mode. Binding static
        # slots would additionally require the OAMD renderer at playback.
        with library.ac4_reader(ajoc='adaptive') as reader:
            raw = b''.join(units)
            blocks = list(reader.decode(raw[i:i+5] for i in range(0, len(raw), 5)))
            reader.reset()
            plain = list(reader.decode(combine(i, [packet(1, False, i, index=11),
                                                   packet(2, True, i, index=11, wet=True)], index=11) for i in range(3)))
        self.assertEqual([b.pcm for b in blocks], [b.pcm for b in plain])
        self.assertEqual([(b.start_sample, b.frames, b.channels, b.lookahead_access_units) for b in blocks],
                         [(0, 400, 6, 3), (400, 400, 6, 3), (800, 401, 6, 3)])
        self.assertEqual([[(u.signal_index, u.sample_offset) for u in b.object_updates] for b in blocks],
                         [[(0, 7), (3, 7), (4, 7), (5, 7), (1, 53), (2, 53)],
                          [(0, 1), (3, 1), (4, 1), (5, 1)], [(1, 3), (2, 3)]])
        self.assertAlmostEqual(blocks[0].object_updates[0].gain, 10**(-3/20))
        self.assertAlmostEqual(blocks[2].object_updates[0].gain, 10**(-6/20))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            for b, out in zip(blocks, render_objects(library, blocks, layout='5.1.4')):
                for ch, plane in enumerate(out.planes):
                    if ch not in (3, 5, 6):
                        self.assertFalse(any(plane))
                        continue
                    slot = {3: 0, 5: 5, 6: 1}[ch]
                    self.assertTrue(any(plane))
                    for i, sample in enumerate(plane):
                        t = b.start_sample+i
                        gain = {3: (10**(-3/20) if t < 401 else 1.) * (t >= 7), 5: float(t >= 7),
                                6: 10**(-6/20) * min(1, max(0, (t-52)/513))}[ch]
                        self.assertAlmostEqual(sample, gain*b.pcm[6*i+slot], delta=2e-8)

    def test_multi_substream_group_timing_and_splice(self):
        from ac4_group_timing import CORE, DOWN, UP, properties
        from fixtures.ac4_group_timing import group, packet as shared

        # One group schedule supplies the first downmix and second upmix.
        # A four-way fragmented transmission uses four different cuts.
        a = shared(0, [(1, 2)] + properties(UP), dmx=[(0, 1)] + properties(DOWN),
                   oamd=group(CORE), index=4)
        b = shared(0, [(0, 2)] + properties(UP, True), lfe=True,
                   dmx=timing(3, (0, 0)) + properties(DOWN, True), oamd=group(CORE), index=4)
        fragmented = combine(0, [a, b], index=12, fraction=4, slots=(3, 2))
        regular = combine(0, [a, b], index=4)
        for mode, width in (('adaptive', 7), ('adaptive_core', 5)):
            with library.ac4_reader(ajoc=mode, hfr=True, qin_order=mode == "adaptive_core") as reader:
                block, = reader.decode([fragmented])
                reader.reset()
                whole, = reader.decode([regular])
                self.assertEqual((block.pcm, block.object_updates), (whole.pcm, whole.object_updates))
                self.assertEqual((block.source_bytes, block.rate_fraction, block.frames, block.channels),
                                 (len(fragmented), 4, 1600, width))
                offsets = [(0, 3), (3, 3), (4, 3), (1, 49), (2, 49)]
                self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                                 offsets if mode == 'adaptive_core' else [(k, 49) for k in range(7)])
                # Drain the old bank before changing to one element with
                # the same output contract. The new LFE has a different lane.
                single = routed_packet(4, True, 0, (0, 1, 2, 3, 0, 1), index=4)
                reader.reset()
                alone, = reader.decode([single])
                reader.reset()
                stream = list(reader.decode([regular, single, regular]))
                self.assertEqual([(b.start_sample, b.pcm, b.object_updates) for b in stream],
                                 [(i*1600, b.pcm, b.object_updates) for i, b in enumerate([whole, alone, whole])])

    def test_group_widths_and_bed_permissions(self):
        from fixtures.ac4_adaptive import assigned_full

        # Hold 16 coded inputs while changing the two matrix heights.
        # Level 7 permits 30 reconstructed rows with an explicit wide output.
        def unit(first_rows, second_rows, counter=0):
            return combine(counter, [routed_packet(8, low, 0, tuple(i % 8 for i in range(n)),
                                                   compat=7, counter=counter)
                                     for low, n in ((False, first_rows), (True, second_rows))])

        with library.ac4_reader(ajoc='adaptive', bind_slots=True, wide_objects=True) as reader:
            full = unit(14, 16)
            block, = reader.decode([full])
            self.assertEqual((block.channels, block.lfe_count, len(block.slots)), (31, 1, 31))
            self.assertTrue(all(any(block.pcm[i::31]) for i in range(31)))
            for invalid in ([unit(15, 16)], [full, unit(15, 15, 1)]):
                reader.reset()
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode(invalid))
                self.assertEqual(error.exception.status_name, 'unsupported')

        def beds(flags):
            units = [assigned_full(4, False, 0, bed_code(0), 2, common=[(1, 1), (flag, 1), (0, 1)])
                     for flag in flags]
            return combine(0, units, assignments=[(1, 6)]*2)

        with library.ac4_reader(ajoc='adaptive', bind_slots=True, allow_distributed_beds=True) as reader:
            block, = reader.decode([beds((1, 1))])
            self.assertTrue(block.distribute_bed_channels)
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                reader.push(beds((0, 1)))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']),
                             ('unsupported', 'oamd'))

    def test_group_limits_and_pending_error(self):
        def pair(a, b, **options):
            return combine(0, [packet(a, False, 0), packet(b, True, 0)], **options)

        valid = pair(2, 3)
        with library.ac4_reader(ajoc='adaptive') as reader:
            expected, = reader.decode([valid])
            cases = [
                # Table 55 on combined track and row counts.
                (pair(3, 4, compat=1), 'corrupt'),
                (combine(0, [routed_packet(1, False, 0, (0,)*8)]*2, compat=2), 'corrupt'),
                (pair(8, 8), 'unsupported'),
                (combine(0, [packet(2, True, 0), packet(3, True, 0)]), 'unsupported'),
                (combine(0, [packet(2, False, 0), frame(3, 0)]), 'unsupported'),
            ]
            for invalid, status in cases:
                reader.reset()
                with self.assertRaises(ooa.Error) as error:
                    reader.push(invalid)
                self.assertEqual(error.exception.status_name, status)
            for bad, stage in (
                    (combine(1, [packet(2, False, 1), packet(3, True, 1)], slots=(2, 1)), 'base'),
                    (combine(1, [packet(2, False, 1), packet(3, True, 1, umx=timing(0, (6, 0)))]), 'oamd')):
                reader.reset()
                self.assertEqual(reader.push(valid), (len(valid), None))
                with self.assertRaises(ooa.Error) as error:
                    reader.push(bad)
                self.assertEqual((error.exception.diagnostic['stage'], error.exception.diagnostic['byte']),
                                 (stage, len(valid)))
                reader.reset()
                recovered, = reader.decode([valid])
                self.assertEqual((recovered.pcm, recovered.object_updates), (expected.pcm, expected.object_updates))

    def test_spliced_input_width_keeps_the_pending_assignment(self):
        # Full has five outputs plus LFE for all three downmix widths.
        # The 2nd segment has an L/R bed, the final one a four-row ISF.
        segments = []
        for inputs, assignment, fixed in ((1, [(1, 1)], 0), (4, bed_code(0), 2), (2, ISF_4, 4)):
            columns = tuple(row % inputs for row in range(5))
            units = [routed_packet(inputs, True, i, columns, assignment=assignment, fixed=fixed, index=4)
                     for i in (0, 1)]
            segments.append([p for i, unit in enumerate(units)
                             for p in fragment(unit, 12, 4, i*4, umx_assignment_bits=sum(w for _, w in assignment))])
        with library.ac4_reader(ajoc='adaptive', bind_slots=True, hfr=True) as reader:
            stream = [p for segment in segments for p in segment]
            blocks = list(reader.decode(stream))
            self.assertEqual(len(blocks), 6)
            offset = 0
            for i, segment in enumerate(segments):
                reader.reset()
                alone = list(reader.decode(segment))
                for j, reference in enumerate(alone):
                    block = blocks[2*i+j]
                    self.assertEqual((block.start_sample, block.access_unit, block.source_byte_offset),
                                     (1600*(2*i+j), 4*(2*i+j), offset))
                    self.assertEqual((block.slots, block.object_updates, block.pcm),
                                     (reference.slots, reference.object_updates, reference.pcm))
                    self.assertEqual(block.slots[1].kind, (4, 2, 3)[i])
                    offset += sum(map(len, segment[4*j:4*j+4]))

    def test_input_width_requires_a_splice(self):
        # Neither an ordinary I-frame nor the 1020 -> 1 wrap resets the
        # old bank. A dependent zero cannot begin an independent segment.
        for previous, seq, counter, status in ((0, 0, 1, 'unsupported'), (1020, 0, 1, 'unsupported'),
                                               (12, 1, 0, 'corrupt')):
            a = routed_packet(1, False, 0, (0, 0, 0), counter=previous)
            b = routed_packet(2, False, seq, (0, 1, 0), counter=counter)
            with self.subTest(previous=previous), library.ac4_reader(ajoc='adaptive') as reader:
                self.assertEqual(reader.push(a), (len(a), None))
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(b)
                self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['byte']),
                                 (status, len(a)))

    def test_wrap_keeps_the_qmf_history(self):
        # Repeated independent spectra at phase 0, then phase 1. The
        # wrapped pair must retain exactly the normal QMF/IMDCT history.
        with library.ac4_reader(ajoc='adaptive') as reader:
            def decode(counters):
                reader.reset()
                units = [routed_packet(2, False, 0, (1, 0), counter=c, index=11) for c in counters]
                return [b.pcm for b in reader.decode(units)]

            wrapped = decode((1020, 1))
            self.assertEqual(wrapped, decode((5, 6)))
            self.assertNotEqual(wrapped, decode((5, 0)))

    def test_spliced_input_width_preserves_the_lfe_contract(self):
        # Both sources have three outputs. One replaces a full-band
        # output with an LFE, which would change the host channel mode.
        a = routed_packet(1, False, 0, (0, 0, 0))
        b = routed_packet(2, True, 0, (0, 1))
        with library.ac4_reader(ajoc='adaptive') as reader:
            reader.push(a)
            with self.assertRaises(ooa.Error) as failure:
                reader.push(b)
            self.assertEqual(failure.exception.status_name, 'unsupported')

    def test_downmix_bed_info(self):
        # §6.2.3.4. The extension sits between Core OAMD and the matrix.
        # Cover both ajoc_bed_info forms and take a second length digit.
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires A-JOC assignments')
        for count, extensions in ((5, (b'\x7f', b'', b'\x00')),
                                  (6, (b'\xd5', b'\xdf' * 9, b''))):
            def encode(seq, extra=b''):
                return assigned_packet(count, True, seq, BED_50, 5, index=3, wet=True, extension=extra)

            plain = [encode(i) for i in range(3)]
            parts = [part for i, extra in enumerate(extensions)
                     for part in fragment(encode(i, extra), 11, 4, 4*i, dmx_assignment_bits=6)]
            for mode in ('adaptive_core', 'adaptive'):
                core = mode == 'adaptive_core'
                with self.subTest(mode=mode, count=count), library.ac4_reader(
                        ajoc=mode, qin_order=core, bind_slots=True, hfr=True) as reader:
                    reference = list(reader.decode(plain))
                    reader.reset()
                    decoded = list(reader.decode(parts))
                    self.assertEqual(len(decoded), 3)
                    for expected, block in zip(reference, decoded):
                        self.assertEqual((block.slots, block.object_updates, block.start_sample, block.pcm),
                                         (expected.slots, expected.object_updates, expected.start_sample, expected.pcm))
                    self.assertTrue(all(any(decoded[0].pcm[i::decoded[0].channels])
                                        for i in range(decoded[0].channels)))

    def test_distinct_downmix_and_upmix_slots(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires A-JOC assignments')
        from fixtures.ac4_adaptive import assigned_full, metadata

        # The same units carry four ISF inputs and a 5.0 output bed.
        # LFE bypasses both matrices. AU 1 shares only timing.
        units = [assigned_full(6, True, i, BED_50, 5, index=3, wet=True,
                               dmx_assignment=ISF_4, dmx=metadata(5, True, i, True, fixed=4))
                 for i in range(3)]
        with library.ac4_reader(ajoc='adaptive_core', qin_order=True, bind_slots=True) as reader:
            core = list(reader.decode(units))
        parts = [part for i, unit in enumerate(units)
                 for part in fragment(unit, 11, 4, 4*i, dmx_assignment_bits=5, umx_assignment_bits=6)]
        with library.ac4_reader(ajoc='adaptive', bind_slots=True, hfr=True) as reader:
            full = list(reader.decode(units))
            reader.reset()
            split = list(reader.decode(parts))
        self.assertEqual((len(core), len(full), len(split)), (3, 3, 3))
        for i, (before, after, joined) in enumerate(zip(core, full, split)):
            self.assertEqual([s.kind for s in before.slots], [2, 3, 3, 3, 3, 4])
            self.assertEqual([s.bed_role for s in after.slots[:-1]], [3, 0, 1, 2, 4, 5])
            self.assertEqual((after.slots[-1].kind, after.slots[-1].dynamic_ordinal), (4, 0))
            self.assertEqual([(u.signal_index, u.sample_offset) for u in after.object_updates],
                             [(row, (53, 39, 117)[i]) for row in range(7)])
            self.assertEqual((joined.pcm, joined.slots, joined.object_updates),
                             (after.pcm, after.slots, after.object_updates))

    def test_core_assignment_and_dynamic_history(self):
        # The group supplies five full-band inputs in both cases. Moving
        # the static boundary changes only the Core OAMD syntax.
        plain = program(5, True, index=3, wet=True)
        with library.ac4_reader(ajoc='adaptive') as reader:
            reference = list(reader.decode(plain))
        for assignment, fixed in ((BED_50, 5), (ISF_4, 4)):
            units = [assigned_packet(5, True, seq, assignment, fixed, index=3, wet=True)
                     for seq in range(3)]
            with self.subTest(fixed=fixed), library.ac4_reader(ajoc='adaptive', hfr=True) as reader:
                blocks = list(reader.decode(units))
                self.assertEqual([b.object_updates for b in blocks], [b.object_updates for b in reference])
                self.assertEqual([b.pcm.tobytes() for b in blocks], [b.pcm.tobytes() for b in reference])
                self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples)
                                  for u in blocks[1].object_updates], [(i, 39, 512) for i in range(7)])
                self.assertEqual([u.x for u in blocks[1].object_updates[1:]], [(62-i)/62 for i in range(6)])
                self.assertTrue(all(any(blocks[0].pcm[i::7]) for i in range(7)))
                # HFR uses the clock of the first transmission in each unit.
                parts = [part for seq, unit in enumerate(units)
                         for part in fragment(unit, 11, 4, 4*seq,
                                              dmx_assignment_bits=sum(width for _, width in assignment))]
                reader.reset()
                split = list(reader.decode(parts))
                self.assertEqual([b.object_updates for b in split], [b.object_updates for b in blocks])
                self.assertEqual([b.pcm.tobytes() for b in split], [b.pcm.tobytes() for b in blocks])
            with library.ac4_reader(ajoc='adaptive_core', qin_order=True) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(units[0])
                self.assertEqual(failure.exception.status_name, 'unsupported')

    def test_core_assignment_change_requires_independent_audio(self):
        start = assigned_packet(5, False, 0, BED_50, 5)
        changed = assigned_packet(5, False, 1, ISF_4, 4)
        with library.ac4_reader(ajoc='adaptive') as reader:
            self.assertEqual(reader.push(start), (len(start), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(changed)
            self.assertEqual(failure.exception.status_name, 'unsupported')
            self.assertEqual(failure.exception.diagnostic['byte'], len(start))
            reader.reset()
            block, = reader.decode([assigned_packet(5, False, 0, ISF_4, 4)])
            self.assertEqual((block.channels, block.frames), (6, 2048))

        # Even the unfragmented width and the physical slot agree here.
        # A different number of static inputs changes the audio syntax.
        def parts(assignment, fixed):
            unit = assigned_packet(5, False, 0, assignment, fixed, index=3)
            return fragment(unit, 11, 4, 0, dmx_assignment_bits=sum(n for _, n in assignment))
        first = parts(BED_50, 5)[0]
        second = parts(ISF_4, 4)[1]
        with library.ac4_reader(ajoc='adaptive', hfr=True) as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(second)
            self.assertEqual(failure.exception.status_name, 'corrupt')
            self.assertEqual(failure.exception.diagnostic['byte'], 0)

    def test_core_slots_across_same_width_changes(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires adaptive Core assignments')
        # Table 63 codes 3 and 5 differ only in the last pair. A new
        # independent payload at counter 1 still shares the QMF history.
        def unit(seq, code, **kwargs):
            return assigned_packet(7, False, seq, bed_code(code), 7, index=11, **kwargs)

        first = unit(0, 3)
        with library.ac4_reader(ajoc='adaptive_core', bind_slots=True, qin_order=True) as reader:
            for independent in (False, True):
                changed = unit(0 if independent else 1, 5, counter=1)
                self.assertEqual(reader.push(first), (len(first), None))
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(changed)
                self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['byte']),
                                 ('unsupported', len(first)))
                reader.reset()

            # Both pairs have delayed PCM pending at this counter-zero splice.
            blocks = list(reader.decode([first, unit(1, 3), unit(0, 5), unit(1, 5)]))
            self.assertEqual([tuple(s.bed_role for s in b.slots[-2:]) for b in blocks],
                             [(10, 11), (10, 11), (6, 7), (6, 7)])
            reader.reset()
            same = list(reader.decode([first, unit(1, 3)] * 2))
            self.assertEqual([b.pcm for b in blocks], [b.pcm for b in same])

    def test_core_assignment_boundaries(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires adaptive Core assignments')
        # A descending or repeated list has a static count that Full can
        # parse, but cannot identify a distinct table-ordered Core bed.
        def pair(assignment):
            return assigned_packet(2, True, 0, assignment, 2)

        ambiguous = [pair(bed_list(2, 1, 0)), pair(bed_list(2, 1, 1))]
        with library.ac4_reader(ajoc='adaptive') as reader:
            baseline, = reader.decode([pair(bed_code(0))])
            for unit in ambiguous:
                reader.reset()
                full, = reader.decode([unit])
                self.assertEqual(full.pcm, baseline.pcm)
        empty = assigned_packet(2, True, 0, bed_mask(0x204), 0)  # Only the two ignored LFE flags.
        invalid = [pair(bed_list(2, 0, 3)), pair(isf_config(5)),
                   assigned_packet(3, True, 0, bed_list(3, 0, 1, 2, 4), 3)]
        for status, units in (('unsupported', [*ambiguous, empty]), ('corrupt', invalid)):
            for unit in units:
                with library.ac4_reader(ajoc='adaptive_core', bind_slots=True) as reader:
                    with self.assertRaises(ooa.Error) as failure:
                        reader.push(unit)
                    self.assertEqual(failure.exception.status_name, status)

    def test_bound_outputs_and_clock(self):
        for index in range(14):
            with self.subTest(index=index), library.ac4_reader(ajoc='adaptive') as reader:
                packets = program(16, True, wet=True, index=index)
                blocks = list(reader.decode(packets))
                self.assertEqual(len(blocks), 3)
                ticks = 10240 if index == 13 else TICKS[index]
                for i, block in enumerate(blocks):
                    start = i*ticks//5
                    self.assertEqual((block.access_unit, block.start_sample, block.frames),
                                     (i, start, (i+1)*ticks//5-start))
                    self.assertEqual((block.object_count, block.lfe_first, block.speakers), (18, True, ()))
                    self.assertTrue(block.oamd_bound)
                    self.assertTrue(all(u.active and u.gain == 1 for u in block.object_updates))
                    offset, ramp = ((53, 1536), (39, 512), (117, 1536))[i]
                    self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for u in block.object_updates],
                                     [(j, offset, ramp) for j in range(18)])
                    self.assertEqual([(u.x, u.y, u.z) for u in block.object_updates[1:]],
                                     [((62-j)/62, 34/62, .2) for j in range(17)])

    def test_render_reconstructed_rows(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('Requires the allocentric renderer')
        from ooa.ac4_scene import render_objects

        # Inherit the downmix clock only. Keep LFE, one dry+wet row
        # at front top left and the wet-only row at rear right.
        fields = [(1, 2), (2, 3)]
        fields += [(1, 2), (0, 6), (0, 6), (1, 1), (15, 4), (3, 2), (0, 1)]
        fields += [(2, 2)] * 15 + [(1, 2), (62, 6), (62, 6), (0, 5), (3, 2), (0, 1)]
        packets = [packet(16, True, 0, wet=True, umx=fields)]
        packets += [packet(16, True, seq, wet=True, umx=timing(0)) for seq in (1, 2)]
        with library.ac4_reader(ajoc='adaptive') as reader:
            blocks = list(reader.decode(packets))
        outputs = list(render_objects(library, blocks, layout='5.1.4'))
        self.assertEqual(len(outputs), 3)
        for b, out in zip(blocks, outputs):
            self.assertEqual((out.start_sample, out.sample_count), (b.start_sample, b.frames))
            for ch, plane in enumerate(out.planes):
                if ch not in (3, 5, 6):
                    self.assertFalse(any(plane))
                    continue
                source = {3: 0, 5: 17, 6: 1}[ch]
                self.assertTrue(any(plane))
                for i, value in enumerate(plane):
                    gain = min(1, max(0, (b.start_sample+i-7+1)/513))
                    self.assertAlmostEqual(value, gain*b.pcm[18*i+source], delta=2e-8)

    def test_separate_position_histories(self):
        def move(dx):
            return [(1, 2), (1, 2), (1, 3), (1, 1), (dx % 8, 3), (0, 6), (0, 1)]

        # First send different schedules and positions. Then inherit two
        # update times, with an independent delta on each reconstructed row.
        one = timing(9, (0, 1))
        two = timing(9, (0, 1), (3, 2))
        packets = [
            packet(2, False, 0, dmx=two + position(10) + move(2) + position(31) + move(-3),
                   umx=one + position(50) + position(34) + position(16)),
            packet(2, False, 1, dmx=two + move(-2) + move(1)*3,
                   umx=[(1, 2)] + move(1)*2 + move(-2) + move(1) + move(2)*2),
            packet(2, False, 2, dmx=timing(0), umx=one + [(6, 4)]*3),
        ]
        with library.ac4_reader(ajoc='adaptive', input_mode='access_unit') as reader:
            blocks = list(reader.decode(p[4:] for p in packets))
            reader.reset()
            neutral = list(reader.decode(p[4:] for p in program(2, False)))
        self.assertEqual([b.pcm for b in blocks], [b.pcm for b in neutral])
        actual = [[(u.sample_offset, u.ramp_samples, u.signal_index, round(u.x*62))
                   for u in b.object_updates] for b in blocks]
        expected = [[(9, 512, [50, 34, 16])], [(9, 512, [51, 32, 18]), (105, 1536, [52, 33, 20])],
                    [(9, 512, [52, 33, 20])]]
        self.assertEqual(actual, [[(t, r, i, x) for t, r, xs in group for i, x in enumerate(xs)]
                                  for group in expected])

    def test_inherit_first_and_empty_schedule(self):
        inherit = [(1, 2)]
        packets = [packet(2, False, 0, umx=inherit + position(56) + position(17) + position(11)),
                   packet(2, False, 1, dmx=timing(0), umx=inherit), packet(2, False, 2)]
        with library.ac4_reader(ajoc='adaptive') as reader:
            first, empty, last = reader.decode(packets)
        self.assertEqual([(u.sample_offset, u.ramp_samples) for u in first.object_updates], [(7, 512)]*3)
        self.assertEqual(empty.object_updates, ())
        self.assertEqual([u.x for u in last.object_updates], [56/62, 17/62, 11/62])

    def test_error_discards_pending_au(self):
        # AU 1 has 400 samples. Its last valid downmix offset is 399.
        first = packet(2, False, 0, index=11)
        invalid = packet(2, False, 1, index=11, dmx=timing(16, (12, 1)) + [(6, 4)]*2)
        valid = packet(2, False, 1, index=11, dmx=timing(15, (12, 1)) + [(6, 4)]*2)
        with library.ac4_reader(ajoc='adaptive') as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as error:
                reader.push(invalid)
            self.assertEqual(error.exception.status_name, 'corrupt')
            diag = error.exception.diagnostic
            self.assertEqual((diag['stage'], diag['access_unit'], diag['byte']), ('oamd', 1, len(first)))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, diag)
            reader.reset()
            recovered, tail = reader.decode([first, valid])
            self.assertEqual([u.sample_offset for u in tail.object_updates], [399]*3)
            self.assertEqual((recovered.epoch, recovered.access_unit, recovered.start_sample), (1, 0, 0))


if __name__ == '__main__':
    _, mode, binary, resource = sys.argv
    if mode == 'cli':
        AjocFile.tool = binary
        qmf.QWIN, qmf.COEFFS = qmf.tables(resource)
        unittest.main(argv=sys.argv[:1], defaultTest='AdaptiveCli')
    elif mode == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(binary)
        sys.path.insert(0, resource)
        import ooa
        library = ooa.Library(binary)
        unittest.main(argv=sys.argv[:1], defaultTest='AdaptiveHost')
    else:
        sys.exit('Expected cli STREAMS AJOC_HEADER or host LIBRARY PYTHON_DIR')
