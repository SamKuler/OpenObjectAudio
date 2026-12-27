# SPDX-License-Identifier: Apache-2.0
"""A-JOC through the high frame rate FIFO. TS 103 190-2 §§5.1.3, 5.11."""
import argparse
from dataclasses import replace
from itertools import product
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile, frame, program
import ac4_ajoc_wet_cli as qmf
from ac4_direct_qmf import direct
from ac4_group_timing import CORE, DMX_GROUP, DOWN, FULL, GROUP, UMX_DMX, UMX_GROUP, UP, properties
from ac4_host import protected
from ac4_precision import move
from ac4_rate_cli import LENGTHS, TICKS, filtered_at
from ac4_surround_cli import SPEAKERS
from fixtures.ac4_adaptive import (assigned_packet, bed_mask, program as adaptive_program, quantizer_program,
                                   switching_wet_program, timing, variable_wet_program)
from fixtures.ac4_group_timing import group, packet
from fixtures.ac4_hfr import RATES, fragment
from fixtures.ac4_wet import matrix, wet_program


def grouped(index, at):
    # Two updates, an empty schedule, then a delta against the second
    # position. Finally only the audio is independent, with new positions
    # and distinct Core (group) and Full (inline) schedules.
    lfe = [(2, 3)]
    return [
        packet(0, UMX_DMX + properties(UP, True, twice=True), dmx=DMX_GROUP + properties(DOWN, True, twice=True),
               oamd=group(GROUP, common=True), lfe=True, index=index),
        packet(1, UMX_DMX, dmx=DMX_GROUP, oamd=group(timing(0)), lfe=True, index=index),
        packet(2, UMX_GROUP + lfe + move(-2, 0, 0)*3, dmx=DMX_GROUP + lfe + move(2, 0, 0)*2,
               oamd=group(timing(at % 32, (at // 32, 1))), lfe=True, index=index),
        packet(3, FULL + properties(UP, True), dmx=DMX_GROUP + properties(DOWN, True),
               oamd=group(CORE), lfe=True, index=index, audio_independent=True, oamd_independent=False),
    ]


def wet_intervals(index, fraction):
    # One transform and QMF history cover all pieces. Project the first,
    # middle and final samples of each interval onto that shared input.
    planes = list(qmf.synthesized_pcm(RATES[index, fraction], 1))
    n, ticks = LENGTHS[index], TICKS[index]
    ratio = 5*n / ticks
    intervals = {}
    for part, phase in product(range(fraction), range(5)):
        first = phase*ticks//5
        count = (phase+1)*ticks//5 - first
        probes = []
        for sample in (0, 1, count//2, count-2, count-1):
            t = (part-phase)*n + (first+sample)*ratio
            for ch, plane in enumerate(planes):
                probes.append((sample*4+ch, filtered_at(plane, t, 48000*ratio)))
        intervals[part, phase] = count, probes
    return intervals


class HighRateAjoc(AjocFile):
    def compare(self, mode, units, index, fraction, *, order=None, raw=False, qin=False,
                phases=None, deliveries=None):
        audio_index = RATES[index, fraction]
        options = dict(ajoc=mode, qin_order=qin, epoch=19)
        with library.ac4_reader(**options) as reader:
            reference = list(reader.decode(units))
        self.assertEqual(len(reference), len(units))
        # The static bed has only SRC lookahead. A-JOC QMF adds a
        # second audio frame on the 50, 59.94 and 60 Hz audio clocks.
        delay = 1 if mode == 'core' or audio_index <= 4 else 2
        if deliveries is None:
            deliveries = [None]*delay + list(range(len(units)-delay))
        counters = [((b.sequence_counter*fraction-1) % 1020 + 1) if b.sequence_counter else 0 for b in reference]
        groups = []
        for i, (unit, seq) in enumerate(zip(units, counters)):
            # Preserve the inherited phase across each splice for comparison
            # with an ordinary frame that has one SRC phase throughout.
            second = 1 + phases[i]*fraction if phases and not seq else None
            parts = fragment(unit, index, fraction, seq, order=order, next_seq=second)
            if raw:
                groups.append([p[4:] for p in parts])
            else:
                groups.append([protected(p) if j % 2 else p for j, p in enumerate(parts)])

        blocks = []
        with library.ac4_reader(hfr=True, input_mode='access_unit' if raw else 'byte_stream', **options) as reader:
            for parts, delivery in zip(groups, deliveries):
                for part in parts[:-1]:
                    self.assertEqual(reader.push(part), (len(part), None))
                used, block = reader.push(parts[-1])
                self.assertEqual(used, len(parts[-1]))
                if delivery is None:
                    self.assertIsNone(block)
                else:
                    self.assertEqual(block.access_unit, delivery*fraction)
                    blocks.append(block)
            while len(blocks) < len(units):
                block = reader.finish()
                self.assertIsNot(block, ooa.END)
                blocks.append(block)
            self.assertIs(reader.finish(), ooa.END)
            if phases:
                reader.reset(epoch=19)
                stream = b''.join(p for group in groups for p in group)
                chunks = (stream[i:i+7] for i in range(0, len(stream), 7))
                self.assertEqual(list(reader.decode(chunks, preroll=2)), blocks[2:])

        offset = 0
        for i, (block, ref) in enumerate(zip(blocks, reference)):
            size = sum(map(len, groups[i]))
            expected = replace(ref, pcm=None, access_unit=i*fraction, sequence_counter=counters[i],
                               source_byte_offset=offset, source_bytes=size, frame_rate_index=index,
                               audio_frame_rate_index=audio_index, rate_fraction=fraction,
                               lookahead_access_units=fraction-1 + fraction*delay)
            self.assertEqual(replace(block, pcm=None), expected)
            for ch in range(block.channels):
                actual = block.pcm[ch::block.channels]
                self.assertTrue(any(actual), (i, ch))
                self.assertEqual(actual.tobytes(), ref.pcm[ch::ref.channels].tobytes(), (i, ch))
            offset += size
        return blocks

    def test_static_wrap_and_last_sample(self):
        # The second group spans 1020 -> 1. Start at audio phase 4
        # and put every object update on the last legal output sample.
        counters = (1019, 1020, 1, 2, 3)
        for (index, fraction), audio_index in RATES.items():
            ticks = TICKS[index]*fraction
            edges = [i*ticks//5 - 4*ticks//5 for i in range(4, 10)]
            offsets = [b-a-1 for a, b in zip(edges, edges[1:])]
            options = dict(index=audio_index, counters=counters, offsets=offsets)
            for mode, units in (('core', program(4, **options)), ('objects', program(3, **options)),
                                ('wet', wet_program(True, **options))):
                with self.subTest(index=index, fraction=fraction, mode=mode):
                    blocks = self.compare(mode, units, index, fraction, raw=mode == 'wet')
                    for i, block in enumerate(blocks):
                        self.assertEqual((block.start_sample, block.frames), (edges[i], offsets[i]+1))
                        if mode == 'core':
                            self.assertEqual((block.speakers, block.object_updates), (SPEAKERS[4], ()))
                        else:
                            self.assertEqual(block.lfe_first, mode == 'wet')
                            self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                                             [(j, offsets[i]) for j in range(4 if mode == 'wet' else 6)])

    def test_adaptive_qin_and_inline_timing(self):
        for fraction in (2, 4):
            index = RATES[11, fraction]
            units = adaptive_program(5, True, wet=True, triple=True, index=index)
            # Five full-band signals rotate by three places in Qin.
            # Both reconstructions bypass the matrix on signal zero.
            core = self.compare('adaptive_core', units, 11, fraction, qin=True, order=(1, 0))
            full = self.compare('adaptive', units, 11, fraction, order=(1, 0))
            with library.ac4_reader(direct_objects=True, direct_qmf=True) as reader:
                rotated = list(reader.decode(direct(5, i, index) for i in range(len(units))))
            for i, (down, up) in enumerate(zip(core, full)):
                self.assertEqual((down.channels, up.channels, down.lfe_first, up.lfe_first), (6, 7, True, True))
                self.assertEqual(down.pcm[::6], up.pcm[::7])
                for ch in range(5):
                    self.assertEqual(down.pcm[ch+1::6], rotated[i].pcm[ch::5])
                self.assertEqual([u.sample_offset for u in down.object_updates], [7+32*i]*6)
                self.assertEqual([u.sample_offset for u in up.object_updates], [(53, 39, 117)[i]]*7)

    def test_fragmented_wet_switches(self):
        if library.abi < (1, 113) or not library.capabilities().get('ac4_ajoc_wet'):
            self.skipTest('per-frame decorrelator masks require A-JOC wet in ABI 1.113')
        for fraction in (2, 4):
            for mode in ('wet', 'adaptive'):
                for generate in (switching_wet_program, quantizer_program, variable_wet_program):
                    with self.subTest(fraction=fraction, mode=mode, source=generate.__name__):
                        units = generate(RATES[11, fraction], mode == 'adaptive')
                        self.compare(mode, units, 11, fraction, order=(1, 0))

    def test_fragmented_group_timing(self):
        for fraction, last in ((2, 800), (4, 1600)):
            units = grouped(RATES[11, fraction], last)
            for mode, xs, shift, final in (('adaptive', UP, -1, 261), ('adaptive_core', DOWN, 3, 49)):
                with self.subTest(fraction=fraction, mode=mode):
                    blocks = self.compare(mode, units, 11, fraction, order=(2, 0, 1), raw=True)
                    self.assertEqual(blocks[1].object_updates, ())
                    updates = blocks[2].object_updates
                    self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for u in updates],
                                     [(j, last, 512) for j in range(len(xs)+1)])
                    self.assertEqual([u.x for u in updates[1:]], [(x+shift)/62 for x in xs])
                    self.assertEqual([u.sample_offset for u in blocks[3].object_updates], [final]*(len(xs)+1))

    def test_assignment_inside_audio_frame(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires adaptive Core assignments')
        # A replacement fragment signals Ls/Rs instead of L/R while
        # preserving the number of static signals, LFE and payload cuts.
        def parts(seq, mask):
            assignment = bed_mask(mask)
            unit = assigned_packet(2, True, seq, assignment, 2, index=3)
            return fragment(unit, 11, 4, 4*seq, dmx_assignment_bits=sum(n for _, n in assignment))

        first, second, surround = parts(0, 1), parts(1, 1), parts(1, 8)
        with library.ac4_reader(ajoc='adaptive_core', bind_slots=True, hfr=True) as reader:
            for part in first + second[:2]:
                self.assertEqual(reader.push(part), (len(part), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(surround[2])
            d = failure.exception.diagnostic
            self.assertEqual((failure.exception.status_name, d['access_unit'], d['byte']),
                             ('corrupt', 4, sum(map(len, first))))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, d)
            reader.reset()
            blocks = list(reader.decode(first + second))
            self.assertEqual([b.frames for b in blocks], [1601, 1602])
            for b in blocks:
                self.assertEqual([s.bed_role for s in b.slots], [3, 0, 1])
                self.assertTrue(all(any(b.pcm[i::3]) for i in range(3)))

    def test_splice_with_pending_wet_output(self):
        # Repeated splices close segments while old QMF output is still queued.
        counters = (4, 0, 1, 2, 0, 0, 5, 6)
        phases = (4, 0, 1, 2, 3, 4, 0, 1)
        for fraction in (2, 4):
            index = RATES[11, fraction]
            sizes = [(p+1)*TICKS[index]//5 - p*TICKS[index]//5 for p in phases]
            units = [frame(4, seq, index=index, objects=3, matrix=matrix(0), sample_offset=sizes[i]-1,
                           dialnorm=92+i) for i, seq in enumerate(counters)]
            deliveries = (None, 0, None, 1, 2, 3, 4, 5) if fraction == 2 else None
            blocks = self.compare('wet', units, 11, fraction, phases=phases, deliveries=deliveries)
            for i, block in enumerate(blocks):
                self.assertEqual((block.start_sample, block.frames), (sum(sizes[:i]), sizes[i]))
                self.assertEqual(block.input_dialnorm_dbfs, -(92+i)/4)

    def test_splice_relocks_inside_audio_frame(self):
        # In both cases the splice inherits transmission phase 2 (401
        # samples). Its successor also uses phase 2. Take the suffix from
        # a fresh decode beginning at transmission phase 1 (400 samples).
        for fraction, first, second, length in ((2, 1, 3, 802), (4, 3, 4, 1603)):
            def unit(seq, offset=0):
                return frame(4, seq, index=RATES[11, fraction], objects=3, matrix=matrix(0), sample_offset=offset)

            with library.ac4_reader(ajoc='wet') as plain:
                head, = plain.decode([unit(first)])
                plain.reset()
                tail, = plain.decode([unit(second)])
            previous = fragment(unit(first-1), 11, fraction, (first-1)*fraction)
            splice = fragment(unit(0, length-1), 11, fraction, 0, next_seq=second*fraction+1)
            with library.ac4_reader(ajoc='wet', hfr=True) as reader:
                old, block = reader.decode(previous + splice)
            self.assertEqual((block.start_sample, block.frames, block.sequence_counter), (old.frames, length, 0))
            self.assertEqual([u.sample_offset for u in block.object_updates], [length-1]*4)
            for ch in range(4):
                expected = head.pcm[ch::4][:401] + tail.pcm[ch::4][400:]
                self.assertEqual(block.pcm[ch::4].tobytes(), expected.tobytes(), ch)

    def test_wet_phase_pairs(self):
        if not args.ajoc_header:
            self.skipTest('Requires the A-JOC reference tables')
        qmf.QWIN, qmf.COEFFS = qmf.tables(args.ajoc_header)
        for index, fraction in ((8, 2), (11, 2), (11, 4)):
            intervals = wet_intervals(index, fraction)
            unit = wet_program(True, index=RATES[index, fraction])[0]
            # A zero inherits the next phase of the old source. Its
            # successor can resume at any of the five transport phases.
            for a, b in product(range(5), repeat=2):
                prior, successor = a*fraction, b*fraction+1
                previous = fragment(unit, index, fraction, prior)
                splice = fragment(unit, index, fraction, 0, next_seq=successor)
                with self.subTest(index=index, fraction=fraction, prior=prior, successor=successor):
                    with library.ac4_reader(ajoc='wet', hfr=True) as reader:
                        _, block = reader.decode(previous + splice)
                    start = 0
                    for j, counter in enumerate((prior+fraction, *range(successor, successor+fraction-1))):
                        count, probes = intervals[j, counter % 5]
                        for k, value in probes:
                            self.assertAlmostEqual(block.pcm[start*4+k], value, delta=1e-8, msg=(j, k))
                        start += count
                    self.assertEqual(block.frames, start)

    def test_bad_group_timing_discards_delayed_audio(self):
        # Sample 801 is just beyond the third complete audio interval.
        units = grouped(8, 801)
        parts = [p[4:] for i, unit in enumerate(units[:3]) for p in fragment(unit, 11, 2, 2*i)]
        with library.ac4_reader(ajoc='adaptive', hfr=True, input_mode='access_unit') as reader:
            for part in parts[:-1]:
                self.assertEqual(reader.push(part), (len(part), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(parts[-1])
            d = failure.exception.diagnostic
            self.assertEqual((failure.exception.status_name, d['stage'], d['access_unit'], d['byte']),
                             ('corrupt', 'oamd', 4, sum(map(len, parts[:4]))))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, d)
            reader.reset()
            recovered, = reader.decode(parts[:2])
            self.assertEqual((recovered.epoch, recovered.access_unit, recovered.start_sample), (1, 0, 0))

    def test_cli_preroll(self):
        if not self.tool:
            self.skipTest('Requires ooa_streams')
        for mode, fraction, units in (
                ('core', 2, program(4, 8)),
                ('objects', 4, program(3, 3)),
                ('wet', 2, wet_program(True, index=8)),
                ('adaptive', 4, grouped(3, 1600)),
                ('adaptive_core', 2, grouped(8, 800))):
            with self.subTest(mode=mode):
                with library.ac4_reader(ajoc=mode) as reader:
                    expected = list(reader.decode(units))[2:]
                stream = b''.join(p for i, unit in enumerate(units) for p in fragment(unit, 11, fraction, i*fraction))
                kind = 'ac4-ajoc-' + mode.replace('_', '-')
                summary, pcm = self.run_file(stream, '--preroll', '2', kind=kind)
                self.assertEqual((summary['preroll'], summary['access_units'], summary['frames']),
                                 (2, len(expected), sum(b.frames for b in expected)))
                self.assertEqual((summary['frame_rate_index'], summary['rate_fraction'],
                                  summary['transmission_frames'], summary['audio_frame_rate_index']),
                                 (11, fraction, len(units)*fraction, RATES[11, fraction]))
                self.assertEqual(pcm, b''.join(struct.pack(f'<{len(b.pcm)}f', *b.pcm) for b in expected))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library')
    parser.add_argument('python_dir')
    parser.add_argument('tool', nargs='*', help='ooa_streams or ooa streams')
    parser.add_argument('--ajoc-header')
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa
    library = ooa.Library(args.library)
    HighRateAjoc.tool = args.tool
    unittest.main(argv=sys.argv[:1])
