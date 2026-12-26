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
from fixtures.ac4_adaptive import matrix, packet, position, program, timing
from fixtures.ac4_hfr import fragment


BED_50 = [(0, 2), (1, 1), (2, 3)]  # Table 63, L R C Ls Rs.
ISF_4 = [(0, 1), (1, 1), (0, 3)]  # Table 61, M1 M2 M3 U1.


def assigned_packet(m, lfe, seq, assignment, fixed, **options):
    # §6.2.8.3. Only the dynamic suffix carries rendering fields. Mute
    # the first bed/ISF object in Core metadata, then reuse its gain.
    # Full must still feed its unscaled signal to the upmix matrix.
    dmx = timing(7, (seq, 1)) + [(2, 3)] * lfe
    dmx += [(2, 3)] * fixed if seq else [(4, 6)] + [(2, 3)] * (fixed-1)
    for i in range(fixed, m):
        dmx += [(6, 4)] if seq else position(i+2, 12)
    return packet(m, lfe, seq, dmx_assignment=assignment, dmx=dmx, **options)


@lru_cache(None)
def source(track, n):
    # Hand-derived spectra in transmission order, before Part 2 pseudocode 14a.
    level = (32, 8, -4, 16, -2, 1, -.25, .125, 4, -2, 8, -1, .5, -.125, .0625, 2, -1)[track]
    line = 1 + (track-1) % 7 if track else 0
    dry = 1025/1024 if track else 1
    bands = qmf.analyze(n, (line,), (level, level/2, level/4))
    slots = [[dry*x for x in row] for row in bands]
    return slots, qmf.synthesize(slots, n, 3)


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


class AdaptiveCli(AjocFile):
    kind = 'ac4-ajoc-adaptive'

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
        standard = [(0, 3), (2, 2), (0b1000001111, 10)]
        nonstandard = [(0, 3), (3, 2), (0x1003f, 17)]
        explicit = [(0, 4), (2, 3), (0, 4), (1, 4), (2, 4)]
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
                    packet(2, False, 0, spx=True), packet(2, False, 0, extension=True),
                    packet(2, False, 0, dmx=[(0, 1)]), packet(2, False, 0, dmx=timing(0)),
                    packet(2, False, 0, umx=timing(0)), packet(2, False, 0, umx=[(0, 2)])):
            self.run_file(bad, reject=True)


class AdaptiveHost(unittest.TestCase):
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
