# SPDX-License-Identifier: Apache-2.0
"""Switch live AC-4 presentations and compare every program with continuous decoding."""
import argparse
from dataclasses import replace
import sys
import unittest

from ac4_divergence import divergence, point
from ac4_host import protected
from ac4_mono_cli import N
from ac4_mp4 import bits
from ac4_objects_cli import frame
from ac4_rate_cli import TICKS
from fixtures.ac4_adaptive import timing
from fixtures.ac4_hfr import RATES
from fixtures.ac4_presentation_hfr import IDS, INDEX, packets, programs
from fixtures.ac4_presentations import channels, objects


DIRECT = dict(direct_objects=True, bind_oamd=True)


def direct_pair(fraction):
    # Several distinct OAMD updates wait while the signal-only pair assembles.
    modes = {IDS[0]: dict(**DIRECT, bind_divergence=True), IDS[1]: dict(direct_objects=True, hfr=True)}
    mono = []
    for i in range(16):
        fields = timing(i, (0, 1)) + point(divergence(0, i % 4), mask=1+i % 6)
        mono.append(frame(1, i, index=INDEX, independent=i == 0, oamd_independent=True,
                          oamd=bits([(0b1100, 4)] + fields)))
    pair = [frame(2, i, index=RATES[INDEX, fraction], independent=i == 0, dialnorm=100+i)
            for i in range(len(mono)//fraction)]
    return modes, packets((mono, pair), (1, fraction))


def switched(playback, chunks, selections):
    out = []
    for interval in playback.decode(chunks):
        out.append(interval)
        if len(out) < len(selections):
            playback.select(selections[len(out)])
    return out


class Playback(unittest.TestCase):
    def compare(self, intervals, selections, modes, units, *, span=None, **options):
        self.assertEqual([x.selected_id for x in intervals], list(selections))
        # HFR transmission frames last 2002/5 samples. Round at each
        # common boundary, preserving the fractional phase across switches.
        if span is None:
            span, ticks = 1, 5*N
        else:
            ticks = TICKS[INDEX]*span
        self.assertEqual(len(intervals)*span, len(units))
        for i, interval in enumerate(intervals):
            start, end = i*ticks//5, (i+1)*ticks//5
            self.assertEqual((interval.start_sample, interval.frames), (start, end-start))
            self.assertEqual(tuple(interval.programs), tuple(modes))
            self.assertEqual(interval.selected, interval.programs[selections[i]])

        lookahead = [0]*len(intervals)
        for identifier, mode in modes.items():
            with library.ac4_reader(presentation_id=identifier, **mode, **options) as reader:
                reference = list(reader.decode(units))
            cursor = 0
            for i, interval in enumerate(intervals):
                sample = interval.start_sample
                for block in interval.programs[identifier]:
                    self.assertEqual((block.start_sample, block.sample_rate), (sample, interval.sample_rate))
                    expected = reference[cursor]
                    self.assertEqual(replace(block, pcm=None), replace(expected, pcm=None))
                    self.assertEqual(block.pcm.tobytes(), expected.pcm.tobytes(), (identifier, cursor))
                    ready = expected.access_unit + expected.lookahead_access_units
                    lookahead[i] = max(lookahead[i], ready - i*span)
                    sample += block.frames
                    cursor += 1
                self.assertEqual(sample, interval.start_sample + interval.frames)
            self.assertEqual(cursor, len(reference))
        self.assertEqual([x.lookahead_access_units for x in intervals], lookahead)

    def test_dependent_channels_across_wrap(self):
        # Both programs need the overlap from 1020 at counter 1. ID 7 is
        # registered first even though the first TOC lists ID 0 first.
        modes = {7: {}, 0: {}}
        wanted = (7, 0, 0, 7, 0)
        for stereo in (False, True):
            units = [channels(i, independent=i == 1018, order=(i % 2, 1-i % 2), stereo=stereo)
                     for i in (1018, 1019, 1020, 1, 2)]
            units[2] = protected(units[2])
            with self.subTest(stereo=stereo):
                with library.ac4_playback(modes) as playback:
                    out = switched(playback, [b''.join(units)], wanted)
                self.compare(out, wanted, modes, units)

    def test_registered_ids(self):
        # ID 7 occurs in the first TOC, then disappears. Its loss matters
        # whenever it has a decoder, even if ID 0 stays selected.
        units = [channels(17), channels(18, ids=(0, 8), independent=False)]
        modes = {0: {}}
        with library.ac4_playback(modes) as playback:
            pending = playback.decode(units)
            first = next(pending)
            with self.assertRaises(ooa.Error) as missing:
                playback.select(7)
            self.assertEqual(missing.exception.status_name, 'not_found')
            out = [first, *pending]
        self.compare(out, (0, 0), modes, units)
        with library.ac4_playback({0: {}, 7: {}}) as playback:
            self.assertEqual(playback.push(units[0])[1].selected_id, 0)
            with self.assertRaises(ooa.Error) as failed:
                playback.push(units[1])
            d = failed.exception.diagnostic
            self.assertEqual((failed.exception.status_name, d['stage'], d['access_unit'], d['byte']),
                             ('unsupported', 'base', 1, len(units[0])))
            self.assertEqual((d['element'], d['presentation_id']), (1, 7))

    def test_shared_framing_error(self):
        first, second = channels(17), protected(channels(18))
        bad_crc = second[:-1] + bytes([second[-1] ^ 1])
        for suffix, status in ((second[:2], 'truncated'), (bad_crc, 'corrupt')):
            with self.subTest(status=status), library.ac4_playback({7: {}, 0: {}}) as playback:
                with self.assertRaises(ooa.Error) as failed:
                    list(playback.decode([first + suffix]))
                d = failed.exception.diagnostic
                self.assertEqual((failed.exception.status_name, d['stage'], d['access_unit'], d['byte']),
                                 (status, 'framing', 1, len(first)))
                self.assertNotIn('element', d)
                self.assertNotIn('presentation_id', d)

    def test_shared_objects_and_reset_during_decode(self):
        # Shared audio and OAMD still have separate dialnorm and DRC histories.
        modes = {0: DIRECT, 7: DIRECT}
        wanted = (7, 0, 7, 7)
        for shared in (False, True):
            units = [objects(i, independent=i == 0, order=(i % 2, 1-i % 2), shared=shared)
                     for i in range(4)]
            stream = b''.join(units)
            with self.subTest(shared=shared):
                with library.ac4_playback(modes, epoch=11) as playback:
                    pending = playback.decode([stream])
                    prior = next(pending)
                    playback.select(7)
                    playback.reset()
                    self.assertEqual(list(pending), [])
                    chunks = (stream[i:i+3] for i in range(0, len(stream), 3))
                    out = switched(playback, chunks, wanted)
                self.compare([prior], [0], modes, units[:1], epoch=11)
                self.compare(out, wanted, modes, units, epoch=12)

    def test_shared_audio_with_separate_trim_layouts(self):
        # Both IDs point to the same audio and OAMD, Y=.5, Z=0.
        # A directory reorder must preserve each decoder's layout.
        modes = {0: dict(**DIRECT, trim_layout='5.1'), 7: dict(**DIRECT, trim_layout='2.0')}
        units = [objects(i, independent=i == 0, order=(i, 1-i), shared=True) for i in range(2)]
        with library.ac4_playback(modes) as playback:
            intervals = switched(playback, units, (0, 7))
        for interval, layout, db in zip(intervals, ('5.1', '2.0'), (-2.5, -3.75)):
            self.assertEqual(interval.programs[0][0].pcm, interval.programs[7][0].pcm)
            block, = interval.selected
            self.assertEqual(block.trim_layout, layout)
            for update in block.object_updates:
                self.assertAlmostEqual(update.gain, 10**(db/20), delta=1e-15)

    def test_switch_during_fragments_and_drain(self):
        for fraction in (2, 4):
            modes, units = direct_pair(fraction)
            units = [p[4:] for p in units]
            options = dict(input_mode='access_unit', epoch=29)
            with self.subTest(fraction=fraction), library.ac4_playback(modes, **options) as playback:
                self.assertEqual(playback.push(units[0]), (len(units[0]), None))
                playback.select(IDS[1])
                out = []
                for au, unit in enumerate(units[1:], 1):
                    used, interval = playback.push(unit)
                    self.assertEqual(used, len(unit))
                    if interval is not None:
                        # The first /4 interval is ready on AU 7. Its four
                        # single-AU frames still report one AU of lookahead each.
                        self.assertEqual(au - len(out)*fraction, 2*fraction-1)
                        self.assertEqual(interval.lookahead_access_units, 2*fraction-1)
                        self.assertEqual([b.lookahead_access_units for b in interval.programs[IDS[0]]],
                                         [1]*fraction)
                        out.append(interval)
                # The slow program still needs lookahead for its final block.
                playback.select(IDS[0])
                tail = playback.finish()
                self.assertIsNot(tail, ooa.END)
                self.assertIs(playback.finish(), ooa.END)
                self.assertIs(playback.finish(), ooa.END)
                self.compare(out + [tail], [IDS[1]]*len(out) + [IDS[0]], modes, units, span=fraction, **options)

    def test_switch_between_drained_intervals(self):
        if not args.objects:
            self.skipTest('requires direct QMF')
        modes, units = direct_pair(2)
        modes[IDS[0]]['direct_qmf'] = True
        deliveries = {}
        with library.ac4_playback(modes) as playback:
            for au, unit in enumerate(units):
                used, interval = playback.push(unit)
                self.assertEqual(used, len(unit))
                if interval is not None:
                    deliveries[au] = interval
            self.assertEqual(list(deliveries), [4, 6, 8, 10, 12, 14])
            first = playback.finish()
            playback.select(IDS[1])
            last = playback.finish()
            self.assertIs(playback.finish(), ooa.END)
        self.assertEqual((first.start_sample, last.start_sample), (4804, 5605))
        out = [*deliveries.values(), first, last]
        # Both decoders require three AUs. The second QMF block begins one
        # AU later, so its own lookahead extends the common wait to four.
        for interval in out:
            self.assertEqual(interval.lookahead_access_units, 4)
            for blocks in interval.programs.values():
                self.assertTrue(all(b.lookahead_access_units == 3 for b in blocks))
        self.compare(out, [IDS[0]]*7 + [IDS[1]], modes, units, span=2)

    def test_incomplete_inactive_program(self):
        modes, units = direct_pair(4)
        modes = dict(reversed(modes.items()))
        with library.ac4_playback(modes, epoch=3) as playback:
            # Mono ends cleanly. The final pair has only two of its four slices.
            playback.select(IDS[0])
            with self.assertRaises(ooa.Error) as failed:
                list(playback.decode(units[:-2]))
            self.assertEqual(failed.exception.status_name, 'truncated')
            d = failed.exception.diagnostic
            self.assertEqual((d['stage'], d['epoch'], d['access_unit'], d['byte']),
                             ('framing', 3, 12, sum(map(len, units[:12]))))
            self.assertEqual((d['element'], d['presentation_id']), (0, IDS[1]))
            with self.assertRaises(ooa.Error) as sticky:
                playback.finish()
            self.assertEqual(sticky.exception.diagnostic, d)
            playback.reset(epoch=17)
            out = list(playback.decode(units))
        self.compare(out, [IDS[0]]*4, modes, units, span=4, epoch=17)

    def test_adaptive_and_direct(self):
        if not args.objects:
            self.skipTest('requires adaptive A-JOC')
        for fractions in ((4, 1), (4, 2), (2, 4), (1, 2), (1, 1)):
            frames = packets(programs(fractions), fractions)
            wanted = [IDS[i % 2] for i in range(len(frames)//max(fractions))]
            for mode in ('adaptive', 'adaptive_core'):
                modes = {IDS[0]: dict(ajoc=mode, hfr=fractions[0] > 1),
                         IDS[1]: dict(**DIRECT, hfr=fractions[1] > 1)}
                for raw in (False, True):
                    if raw:
                        units = chunks = [p[4:] for p in frames]
                    else:
                        units = [protected(p) if i % 2 else p for i, p in enumerate(frames)]
                        stream = b''.join(units)
                        chunks = (stream[i:i+7] for i in range(0, len(stream), 7))
                    options = dict(input_mode='access_unit' if raw else 'byte_stream')
                    with self.subTest(fractions=fractions, mode=mode, raw=raw):
                        with library.ac4_playback(modes, **options) as playback:
                            out = switched(playback, chunks, wanted)
                        self.compare(out, wanted, modes, units, span=max(fractions), **options)

    def test_independent_assignments(self):
        caps = library.capabilities()
        if not caps.get('ac4_ajoc_slots'):
            self.skipTest('requires A-JOC assignments')
        from fixtures.ac4_adaptive import assigned_full, bed_code, bed_list, isf_config, metadata
        from fixtures.ac4_hfr import _source
        from fixtures.ac4_presentations import multiplex
        wanted = (7, 0, 7, 0)
        # Both programs carry the same common data. Only the selected
        # bed receives its flag, including when the ISF has a leading LFE.
        distribute = caps.get('ac4_distributed_beds', False)
        common = [(1, 1), (distribute, 1), (0, 1)]
        units = []
        for seq in range(len(wanted)):
            bed = assigned_full(5, True, seq, isf_config(0), 4, dmx_assignment=bed_list(4, 0, 2),
                                dmx=metadata(4, True, seq, True, fixed=2), common=common)
            isf = assigned_full(5, False, seq, bed_code(1), 3, dmx_assignment=isf_config(0),
                                dmx=metadata(4, False, seq, True, fixed=4), common=common)
            sources = (_source(bed, 13, 14, 5), _source(isf, 13, 5, 6))
            units.append(multiplex(seq, 13, sources, order=(seq%2, 1-seq%2)))
        core = dict(ajoc='adaptive_core', qin_order=True, bind_slots=True)
        full = dict(ajoc='adaptive', bind_slots=True)
        if distribute:
            core['allow_distributed_beds'] = full['allow_distributed_beds'] = True
        for modes, first, second in (({7: core, 0: core}, [2, 2, 2, 4, 4], [3]*4),
                                     ({7: full, 0: full}, [2, 3, 3, 3, 3, 4], [2, 2, 2, 4, 4])):
            with self.subTest(mode=modes[0]['ajoc']):
                with library.ac4_playback(modes) as playback:
                    intervals = switched(playback, units, wanted)
                    playback.reset()
                self.compare(intervals, wanted, modes, units)
                for interval in intervals:
                    self.assertEqual([s.kind for s in interval.programs[0][0].slots], first)
                    self.assertEqual([s.kind for s in interval.programs[7][0].slots], second)
                    if distribute:
                        self.assertIs(interval.programs[0][0].distribute_bed_channels, modes[0]['ajoc'] == 'adaptive_core')
                        self.assertIs(interval.programs[7][0].distribute_bed_channels, modes[7]['ajoc'] == 'adaptive')

    def test_declared_and_legacy_direct_programs(self):
        caps = library.capabilities()
        if not caps.get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_direct import DYNAMIC, assigned, bed_code
        from fixtures.ac4_hfr import _source
        from fixtures.ac4_presentations import multiplex

        # Equal widths and identical source samples. Only ID 0 is a bed,
        # and only that program requests slot identities.
        modes = {7: DIRECT, 0: dict(**DIRECT, bind_slots=True, direct_qmf=caps['ac4_direct_qmf'])}
        wanted = (7, 0, 0, 7, 0)
        units = []
        for seq in range(len(wanted)):
            bed = assigned(seq, (2,), (bed_code(0),))
            pair = assigned(seq, (2,), (DYNAMIC,))
            sources = (_source(bed, 13, direct_assignment_bits=7), _source(pair, 13))
            units.append(multiplex(seq, 13, sources, order=(seq%2, 1-seq%2)))
        with library.ac4_playback(modes) as playback:
            intervals = switched(playback, units, wanted)
        self.compare(intervals, wanted, modes, units)
        for interval in intervals:
            self.assertEqual([s.bed_role for s in interval.programs[0][0].slots], [0, 1])
            self.assertEqual(interval.programs[7][0].slots, ())

    def test_shared_audio_with_different_lfe_update_order(self):
        caps = library.capabilities()
        if not caps.get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_direct import DYNAMIC_LFE, assigned, bed_code
        from fixtures.ac4_hfr import _source
        from fixtures.ac4_presentations import multiplex

        # Same mono_data(1) and 5.0 payload. The bed's LFE is update 3,
        # while the dynamic presentation encodes it at update 0.
        wanted = (7, 0, 7, 0)
        units = []
        for seq in range(len(wanted)):
            bed = assigned(seq, (5,), (bed_code(2),), bed_lfe_lane=0)
            points = assigned(seq, (5,), (DYNAMIC_LFE,))
            sources = (_source(bed, 13, direct_assignment_bits=7), _source(points, 13))
            units.append(multiplex(seq, 13, sources, shared_audio=True, order=(seq%2, 1-seq%2)))
        mode = dict(**DIRECT, direct_lfe=True, direct_qmf=caps['ac4_direct_qmf'])
        modes = {7: mode, 0: dict(**mode, bind_slots=True)}
        with library.ac4_playback(modes) as playback:
            intervals = switched(playback, units, wanted)
        self.compare(intervals, wanted, modes, units)
        for interval in intervals:
            bed, = interval.programs[0]
            points, = interval.programs[7]
            self.assertTrue(bed.lfe_first and points.lfe_first)
            self.assertEqual(bed.pcm, points.pcm)
            self.assertEqual([s.bed_role for s in bed.slots], [3, 0, 1, 2, 4, 5])
            self.assertAlmostEqual(bed.object_updates[0].gain, 10**(-4/20))
            self.assertAlmostEqual(points.object_updates[0].gain, 10**(-6/20))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library')
    parser.add_argument('python_dir')
    parser.add_argument('--objects', action='store_true')
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa
    library = ooa.Library(args.library)
    unittest.main(argv=sys.argv[:1])
