# SPDX-License-Identifier: Apache-2.0
"""Adaptive A-JOC Core signals, QMF clock and downmix OAMD."""
from array import array
from functools import lru_cache
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile, dry_matrix, frame, mp4, transform_length, updates
import ac4_ajoc_wet_cli as qmf
from ac4_host import protected
from ac4_mp4 import bits
from ac4_rate_cli import TICKS
from fixtures.ac4_adaptive import metadata, packet, position, program, signals, timing


@lru_cache(None)
def plane(track, index, phases):
    # Book 1 tones in transmission order, with track zero reserved for LFE.
    # Each AU halves the amplitude. End with the last right half-window.
    n = transform_length(index)
    line = 1 + (track - 1) % 7 if track else 0
    level = (8, -4, 16, -2, 1, -.25, .125)[line-1] / 2**((track-1)//7) if track else 32
    slots = qmf.analyze(n, (line,), (level / 2**i for i in range(len(phases))))
    pcm = qmf.synthesize(slots, n, len(phases))
    return qmf.resample(array('f', pcm), index, phases)


def order(m, lfe):
    # Qin convention for multiple groups. Rotate full-band signals only.
    tracks = list(range(1, m+1))
    k = 2 + m % 2
    return ([0] if lfe else []) + tracks[-k:] + tracks[:-k]


def check_pcm(case, actual, planes):
    width = len(planes)
    for ch, expected in enumerate(planes):
        row = actual[ch::width]
        case.assertEqual(len(row), len(expected))
        error, i = max((abs(x-y), i) for i, (x, y) in enumerate(zip(row, expected)))
        case.assertLess(error, max(4e-9, max(map(abs, expected))*2**-23), f'signal {ch}, sample {i}')


class AdaptiveCoreCli(AjocFile):
    kind = 'ac4-ajoc-adaptive-core'
    qin = kind + '-qin'

    def check(self, m, lfe, index=13, rate=48000, *, triple=False):
        units = program(m, lfe, index=index, rate=rate, wet=True, triple=triple)
        report, pcm = self.run_file(b''.join(units), kind=self.qin if m > 3 else self.kind)
        width = m + lfe
        frames = 6144 if index == 13 else 3*TICKS[index]//5
        stage = 'ajoc_core_qmf' if index == 13 else 'resampled_ajoc_core_qmf'
        expected = dict(profile='ac4_ajoc_adaptive_core', stage=stage, objects=width, downmix_order='qin',
                        object_count=width+1, channels=width, ajoc_downmix_count=width,
                        frames=frames, access_units=3, sample_rate=rate, frame_rate_index=index)
        self.assertEqual({k: report[k] for k in expected}, expected)
        self.assertNotIn('speakers', report)
        self.assertNotIn('max_decorrelators', report)
        self.assertEqual(report.get('lfe_signal_index'), 0 if lfe else None)
        check_pcm(self, struct.unpack(f'<{width*frames}f', pcm),
                  [plane(t, index, (0, 1, 2)) for t in order(m, lfe)])

    def test_signal_identity(self):
        for m in range(1, 17):
            for lfe in (False, True):
                with self.subTest(m=m, lfe=lfe):
                    self.check(m, lfe, triple=lfe and m >= 3 and m % 2 == 1)

    def test_output_clock(self):
        self.check(3, True, rate=44100)
        for index in range(13):
            with self.subTest(index=index):
                self.check(5 if index == 11 else 1, True, index=index)

    def test_fractional_splices(self):
        # A zero counter continues the output phase while clearing the
        # IMDCT, QMF and FIR histories. The next nonzero counter sets its phase.
        units = program(2, False, index=11)
        raw = units[0]*2 + b''.join(units)
        report, pcm = self.run_file(raw)
        phases = ((0,), (1,), (2, 1, 2))
        expected = [[x for group in phases for x in plane(t, 11, group)] for t in (1, 2)]
        self.assertEqual(report['frames'], 2002)
        check_pcm(self, struct.unpack('<4004f', pcm), expected)
        self.assertEqual(self.run_file(raw, '--preroll', '3')[1], pcm[1201*8:])

    def test_movie_cuts(self):
        for index in (3, 11, 13):
            units = program(4, True, index=index)
            report, pcm = self.run_file(b''.join(units), kind=self.qin)
            stride = 5*4
            scale = 1 if index == 13 else 5
            begin = (4096 if index == 13 else 2*TICKS[index]//5) - 11
            excerpt = pcm[begin*stride:(begin+43)*stride]
            for start in (None, 2**35 + 7):
                with self.subTest(index=index, start=start):
                    origin = start or 0
                    cut = (43, origin + begin*scale)
                    data = mp4(units, mode=4, index=index, start=start, objects=5, adaptive_inputs=4,
                               edits=[cut, (7, -1), (9, origin), cut])
                    args = ('--coded-stream', '1')
                    self.assertEqual(self.run_file(data, *args, kind=self.qin), (report, pcm))
                    summary, actual = self.run_file(data, *args, '--timeline', 'movie', kind=self.qin)
                    self.assertEqual(actual, excerpt + bytes(7*stride) + pcm[:9*stride] + excerpt)
                    self.assertEqual((summary['decoded_access_units'], summary['empty_edit_frames']), (3, 7))

    def test_declared_slot_ranges(self):
        from fixtures.ac4_adaptive import assigned_packet, bed_code, isf_config

        bed = [assigned_packet(4, True, seq, bed_code(1), 3) for seq in (0, 1)]
        field = [assigned_packet(4, True, seq, isf_config(0), 4) for seq in (0, 1)]
        lfe = {'kind': 'bed', 'speaker': 'LFE'}
        front = [lfe, *({'kind': 'bed', 'speaker': name} for name in ('L', 'R', 'C')),
                 {'kind': 'dynamic', 'ordinal': 0}]
        ring = [lfe, *({'kind': 'isf', 'format': 0, 'ring': name, 'number': number}
                       for name, number in (('M', 1), ('M', 2), ('M', 3), ('U', 1)))]
        args = ('--assignment', 'declared')
        raw = b''.join(bed + field)
        report, pcm = self.run_file(raw, *args, kind=self.qin)
        self.assertEqual(report['slot_ranges'], [
            dict(first_frame=0, frames=4096, slots=front), dict(first_frame=4096, frames=4096, slots=ring)])
        self.assertEqual(len(pcm), 8192 * 20)
        self.assertTrue(any(pcm))
        skip, selected = self.run_file(raw, *args, '--preroll', '2', kind=self.qin)
        self.assertEqual(selected, pcm[4096*20:])
        self.assertEqual(skip['slot_ranges'], [dict(first_frame=0, frames=4096, slots=ring)])

        # Keep a backward edit, a gap and a cut across the splice in output order.
        movie = mp4(bed + field, mode=4, index=13, objects=5, adaptive_inputs=4,
                    edits=[(15, 4200), (7, -1), (12, 4091), (4, 0)])
        edited, audio = self.run_file(movie, *args, '--coded-stream', '1', '--timeline', 'movie', kind=self.qin)
        self.assertEqual(audio, pcm[4200*20:4215*20] + bytes(7*20) + pcm[4091*20:4103*20] + pcm[:80])
        self.assertEqual(edited['slot_ranges'], [
            dict(first_frame=0, frames=15, slots=ring), dict(first_frame=22, frames=5, slots=front),
            dict(first_frame=27, frames=7, slots=ring), dict(first_frame=34, frames=4, slots=front)])

        # Later input may fill a hole *before* a previously written interval.
        for start in (None, 2**34 + 7):
            origin = start or 0
            movie = mp4(bed, mode=4, index=13, start=start, objects=5, adaptive_inputs=4,
                        edits=[(10, origin + 2050), (12, origin + 32)])
            joined, audio = self.run_file(movie, *args, '--coded-stream', '1', '--timeline', 'movie', kind=self.qin)
            self.assertEqual(audio, pcm[2050*20:2060*20] + pcm[32*20:44*20])
            self.assertEqual(joined['slot_ranges'], [dict(first_frame=0, frames=22, slots=front)])

    def test_upmix_limit(self):
        # Level 7 permits more rows than the Full decoder can synthesize.
        # Only the five downmix signals contribute to the Core output.
        fields = signals(5, False, 0, 2048, False, False, False)
        fields += metadata(5, False, 0, True) + [(0, 1)]
        fields += dry_matrix(18) + [(0, 2)] + updates(18, True)
        pres = bits([(0, 1), (100, 7), (0, 1), (1, 5), (0, 4)])
        raw = frame(3, 0, objects=18, compat=7, adaptive=True, dmx_count=5, presentation=pres, audio=bits(fields))
        report, pcm = self.run_file(raw, kind=self.qin)
        self.assertEqual((report['object_count'], report['objects'], report['channels']), (18, 5, 5))
        self.assertEqual(pcm, self.run_file(packet(5, False, 0), kind=self.qin)[1])
        self.run_file(raw, kind='ac4-ajoc-adaptive', reject=True)

    def test_core_boundaries(self):
        self.run_file(packet(4, False, 0), reject=True)
        bed = [(0, 2), (1, 1), (2, 3)]
        for bad in (frame(3, 0), packet(5, False, 0, dmx_assignment=bed),
                    packet(7, True, 0, compat=1), packet(9, False, 0, compat=2), packet(11, True, 0, compat=3),
                    packet(2, False, 0, spx=True), packet(2, False, 0, extension=b'\xf0'),
                    packet(2, False, 0, dmx=timing(0)), packet(2, False, 0, dmx=[(0, 1)]),
                    packet(2, False, 0, control=[(0, 3), (7, 3), (3, 2)]),
                    packet(2, False, 0, control=[(0, 3), (7, 3), (2, 2)], umx=[]),
                    packet(2, False, 0) + packet(1, True, 1)):
            self.run_file(bad, kind=self.qin, reject=True)

        # Upmix OAMD with no I-frame update is unusable for Full. Core
        # decodes only the first schedule and skips the rest via audio_size.
        bad_upmix = packet(2, False, 0, umx=timing(0))
        self.assertEqual(self.run_file(bad_upmix), self.run_file(packet(2, False, 0)))


class AdaptiveCoreHost(unittest.TestCase):
    def test_selection(self):
        with self.assertRaises(TypeError):
            library.ac4_reader(ajoc='adaptive_core', qin_order='yes')
        with self.assertRaises(ValueError):
            library.ac4_reader(ajoc='core', qin_order=True)
        with library.ac4_reader(ajoc='adaptive_core') as reader:
            with self.assertRaises(ooa.Error) as failure:
                reader.push(packet(4, True, 0))
            self.assertEqual(failure.exception.status_name, 'unsupported')

    def test_delayed_blocks(self):
        for index in range(14):
            units = [packet(16, True, seq, index=index) for seq in range(5)]
            delay = 1 if index < 5 or index == 13 else 2 if index < 11 else 3
            units[1] = protected(units[1])
            with self.subTest(index=index), library.ac4_reader(ajoc='adaptive_core', qin_order=True) as reader:
                for unit in units[:delay]:
                    self.assertEqual(reader.push(unit), (len(unit), None))
                blocks = []
                for unit in units[delay:]:
                    used, block = reader.push(unit)
                    self.assertEqual(used, len(unit))
                    self.assertIsNotNone(block)
                    blocks.append(block)
                blocks.extend(reader.finish() for _ in range(delay))
                self.assertIs(reader.finish(), ooa.END)
                reader.reset(epoch=0)
                raw = b''.join(units)
                chunks = (raw[i:i+7] for i in range(0, len(raw), 7))
                self.assertEqual(list(reader.decode(chunks, preroll=1)), blocks[1:])
                ticks = 10240 if index == 13 else TICKS[index]
                for i, block in enumerate(blocks):
                    start = i*ticks//5
                    self.assertEqual((block.access_unit, block.sequence_counter, block.lookahead_access_units),
                                     (i, i, delay))
                    self.assertEqual((block.source_byte_offset, block.source_bytes),
                                     (sum(map(len, units[:i])), len(units[i])))
                    self.assertEqual((block.start_sample, block.frames), (start, (i+1)*ticks//5-start))
                    self.assertEqual((block.channels, block.object_count, block.lfe_first, block.speakers),
                                     (17, 17, True, ()))
                    self.assertEqual(len(block.pcm), block.frames*17)
                    self.assertTrue(block.oamd_bound)
                    self.assertTrue(all(u.active and u.gain == 1 for u in block.object_updates))
                    self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for u in block.object_updates],
                                     [(j, 7+32*i, 512) for j in range(17)])
                    self.assertEqual([(u.x, u.y, u.z) for u in block.object_updates[1:]],
                                     [((2+j)/62, 12/62, .2) for j in range(16)])

    def test_assignment_selection(self):
        if 'ac4_ajoc_slots' not in ooa.FEATURES:
            self.skipTest('requires the ABI 1.109 binding')
        from fixtures.ac4_adaptive import assigned_packet, bed_code
        with self.assertRaises(TypeError):
            library.ac4_reader(ajoc='adaptive_core', bind_slots=1)
        for mode in (None, 'core'):
            with self.assertRaises(ValueError):
                library.ac4_reader(ajoc=mode, bind_slots=True)
        for mode in ('objects', 'wet', 'adaptive'):
            with self.assertRaises(ValueError):
                library.ac4_reader(ajoc=mode, bind_slots=True, qin_order=True)
        if not library.capabilities()['ac4_ajoc_slots']:
            for mode in ('objects', 'wet', 'adaptive', 'adaptive_core'):
                with self.assertRaises(ooa.CapabilityError) as failed:
                    library.ac4_reader(ajoc=mode, bind_slots=True)
                self.assertEqual(failed.exception.feature, 'ac4_ajoc_slots')
            return
        static = assigned_packet(4, False, 0, bed_code(0), 2)
        for option in (dict(qin_order=True), dict(bind_slots=True)):
            with library.ac4_reader(ajoc='adaptive_core', **option) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    list(reader.decode([static]))
                self.assertEqual(failed.exception.status_name, 'unsupported')
        # Existing all-dynamic streams only acquire the slot identities.
        from dataclasses import replace
        unit = packet(2, True, 0)
        with library.ac4_reader(ajoc='adaptive_core') as reader:
            old, = reader.decode([unit])
        with library.ac4_reader(ajoc='adaptive_core', bind_slots=True) as reader:
            new, = reader.decode([unit])
        self.assertEqual(replace(new, slots=()), old)
        self.assertEqual([s.kind for s in new.slots], [2, 4, 4])
        self.assertEqual([s.dynamic_ordinal for s in new.slots[1:]], [0, 1])

    def test_core_assignments(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires adaptive Core assignments')
        from fixtures.ac4_adaptive import assigned_packet, bed_code, bed_list, bed_mask, isf_config
        from ooa.scene import SignalSlot

        def bed(*roles):
            return [SignalSlot(2, 0, role, 0, 0, 0, 0) for role in roles]

        five = (0, 1, 2, 4, 5)
        seven = five + (6, 7)
        heights = (8, 9, 12, 13)
        beds = [(0, 1), (0, 1, 2), five, five+(10, 11), five+heights, seven, seven+(10, 11), seven+heights]
        # Low bits first. Both LFE mask positions are ignored for A-JOC.
        cases = [(bed_code(i), bed(*roles), 2) for i, roles in enumerate(beds)]
        cases += [(bed_mask(0x305), bed(0, 1, 14, 15), 1),
                  (bed_mask(0x1800a, standard=False), bed(1, 15), 1),
                  (bed_list(1, 2), bed(2), 0)]
        for fmt, rings in enumerate(((3, 1), (5, 3), (7, 3), (9, 5), (7, 5, 3))):
            rows = [SignalSlot(3, 0, 0, fmt, ring, j+1, 0) for ring, count in enumerate(rings)
                    for j in range(count)]
            cases.append((isf_config(fmt), rows, 1))
        for assignment, prefix, dynamic in cases:
            m = len(prefix) + dynamic
            expected = bed(3) + prefix + [SignalSlot(4, 0, 0, 0, 0, 0, i) for i in range(dynamic)]
            with self.subTest(assignment=assignment):
                units = [assigned_packet(m, True, i, assignment, len(prefix)) for i in range(2)]
                with library.ac4_reader(ajoc='adaptive_core', qin_order=True, bind_slots=True) as reader:
                    blocks = list(reader.decode(units))
                # The same coded tracks, all dynamic, keep the same Qin order.
                with library.ac4_reader(ajoc='adaptive_core', qin_order=True) as reader:
                    reference = list(reader.decode([packet(m, True, i) for i in range(2)]))
                self.assertEqual(len(blocks), 2)
                for block, raw in zip(blocks, reference):
                    self.assertEqual(raw.slots, ())
                    self.assertEqual(block.slots, tuple(expected))
                    self.assertEqual(block.pcm, raw.pcm)
                    self.assertEqual([(u.signal_index, u.gain) for u in block.object_updates],
                                     [(i, float(i != 1)) for i in range(m+1)])
                    self.assertEqual(block.object_updates[len(prefix)+1:], raw.object_updates[len(prefix)+1:])

    def test_fragmented_assignment(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires adaptive Core assignments')
        from fixtures.ac4_adaptive import assigned_packet, bed_list
        from fixtures.ac4_hfr import fragment
        assignment = bed_list(4, 0, 2)
        units = [assigned_packet(4, True, i, assignment, 2, index=3) for i in range(3)]
        parts = [f for i, u in enumerate(units)
                 for f in fragment(u, 11, 4, 4*i, dmx_assignment_bits=sum(w for _, w in assignment))]
        mode = dict(ajoc='adaptive_core', bind_slots=True, qin_order=True)
        with library.ac4_reader(**mode) as reader:
            whole = list(reader.decode(units))
        with library.ac4_reader(**mode, hfr=True) as reader:
            fragmented = list(reader.decode(parts))
        self.assertEqual(len(fragmented), 3)
        for a, b in zip(whole, fragmented):
            self.assertEqual((a.slots, a.pcm, a.object_updates), (b.slots, b.pcm, b.object_updates))

    def test_downmix_history_and_splice(self):
        # Two updates in the first AU, none in the second. Predict the
        # third from the most recent position on each downmix signal.
        def move(dx):
            return [(1, 2), (1, 2), (1, 3), (1, 1), (dx % 8, 3), (0, 6), (0, 1)]

        first = timing(9, (0, 1), (3, 2)) + position(10) + move(2) + position(31) + move(-3)
        last = timing(11, (2, 0)) + move(1) + move(-2)
        units = [packet(2, False, i, dmx=fields, index=11)
                 for i, fields in enumerate((first, timing(0), last))]
        with library.ac4_reader(ajoc='adaptive_core') as reader:
            blocks = list(reader.decode(units + units))
        expected = [[(9, 512, 0, 10), (9, 512, 1, 31), (105, 1536, 0, 12), (105, 1536, 1, 28)],
                    [], [(75, 0, 0, 13), (75, 0, 1, 26)]]
        self.assertEqual([[(u.sample_offset, u.ramp_samples, u.signal_index, round(u.x*62))
                           for u in b.object_updates] for b in blocks], expected*2)

    def test_render_qin(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('Requires the allocentric renderer')
        from ooa.ac4_scene import render_objects

        # Five full-band signals arrive as 3,4,5,1,2. Select the first
        # and last via downmix OAMD. Attenuate the first by 6 dB.
        dmx = timing(7, (0, 1)) + [(2, 3)]
        dmx += [(0, 4), (20, 6), (0, 6), (0, 6), (31, 5), (3, 2), (0, 1)]
        dmx += [(2, 2)]*3 + [(1, 2), (62, 6), (62, 6), (0, 5), (3, 2), (0, 1)]
        units = [packet(5, True, 0, dmx=dmx, triple=True), packet(5, True, 1, dmx=timing(0))]
        with library.ac4_reader(ajoc='adaptive_core', qin_order=True) as reader:
            blocks = list(reader.decode(units))
        self.assertEqual(blocks[1].object_updates, ())
        rendered = list(render_objects(library, blocks, layout='5.1.4'))
        self.assertEqual(len(rendered), 2)
        for block, output in zip(blocks, rendered):
            self.assertEqual((output.start_sample, output.sample_count), (block.start_sample, block.frames))
            for ch, actual in enumerate(output.planes):
                source = {3: 0, 5: 5, 6: 1}.get(ch)
                if source is None:
                    self.assertFalse(any(actual))
                    continue
                start = output.start_sample
                expected = block.pcm[source::6]
                self.assertTrue(any(expected))
                gain = 10**(-6/20) if ch == 6 else 1
                for i, (x, y) in enumerate(zip(actual, expected), start):
                    self.assertAlmostEqual(x, y*gain*min(1, max(0, (i-7+1)/513)), delta=2e-8)

    def test_pending_error_and_reset(self):
        first = packet(2, False, 0, index=11)[4:]
        valid = packet(2, False, 1, index=11, dmx=timing(15, (12, 1)) + [(6, 4)]*2)[4:]
        invalid = packet(2, False, 1, index=11, dmx=timing(16, (12, 1)) + [(6, 4)]*2)[4:]
        with library.ac4_reader(ajoc='adaptive_core', input_mode='access_unit', epoch=7) as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(invalid)
            self.assertEqual(failure.exception.status_name, 'corrupt')
            diagnostic = failure.exception.diagnostic
            self.assertEqual((diagnostic['stage'], diagnostic['access_unit'], diagnostic['byte']),
                             ('oamd', 1, len(first)))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, diagnostic)
            reader.reset()
            self.assertEqual(reader.push(first), (len(first), None))
            reader.reset()
            blocks = list(reader.decode([first, valid]))
        with library.ac4_reader(ajoc='adaptive_core', epoch=9, input_mode='access_unit') as clean:
            self.assertEqual(blocks, list(clean.decode([first, valid])))
        self.assertEqual([u.sample_offset for u in blocks[1].object_updates], [399, 399])


if __name__ == '__main__':
    if sys.argv[1] == 'cli':
        AjocFile.tool = sys.argv[2]
        qmf.QWIN, qmf.COEFFS = qmf.tables(sys.argv[3])
        unittest.main(argv=sys.argv[:1], defaultTest='AdaptiveCoreCli')
    elif sys.argv[1] == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[2])
        sys.path.insert(0, sys.argv[3])
        import ooa
        library = ooa.Library(sys.argv[2])
        unittest.main(argv=sys.argv[:1], defaultTest='AdaptiveCoreHost')
    else:
        sys.exit('Expected cli STREAMS AJOC_HEADER or host LIBRARY PYTHON_DIR')
