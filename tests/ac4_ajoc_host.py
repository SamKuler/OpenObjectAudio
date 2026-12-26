# SPDX-License-Identifier: Apache-2.0
"""A-JOC downmix and reconstructed signals through the versioned AC-4 reader."""
import argparse
from array import array
from dataclasses import replace
import sys
import unittest

from ac4_ajoc_cli import check_pcm, dry_matrix, frame, program, updates
from ac4_mp4 import bits
from ac4_host import protected
from ac4_objects_cli import frame as direct_frame
from ac4_rate_cli import TICKS
from ac4_surround_cli import SPEAKERS, frame as channel_frame
from fixtures.ac4_wet import matrix, wet_program


class AjocCore(unittest.TestCase):
    def test_distinct_presentations(self):
        packet = frame(3, 0)
        for options in ({}, {'seven_channels': True}, {'direct_objects': True, 'bind_oamd': True}):
            with self.subTest(options=options), library.ac4_reader(**options) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(packet)
                self.assertEqual(failure.exception.status_name, 'unsupported')
        with library.ac4_reader(ajoc='core') as reader:
            for other in (channel_frame(3, 0), direct_frame(5, 0)):
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(other)
                self.assertEqual(failure.exception.status_name, 'unsupported')
                reader.reset()
            used, block = reader.push(packet)
            self.assertEqual((used, block.epoch, block.speakers), (len(packet), 2, SPEAKERS[3]))
            self.assertIs(reader.finish(), ooa.END)

    def test_downmix_clock_and_interleaving(self):
        # The 5.1 stream carries raw AUs at 30000/1001 fps. Its final
        # interval and LFE samples are delivered by finish.
        for mode, index, input_mode in ((3, 13, 'byte_stream'), (4, 3, 'access_unit')):
            with self.subTest(mode=mode):
                packets = program(mode, index)
                if input_mode == 'access_unit':
                    packets = [packet[4:] for packet in packets]
                    edges = (0, 1601, 3203, 4804, 6406, 8008)
                else:
                    packets = [protected(packet) for packet in packets]
                    edges = range(0, 6 * 2048, 2048)
                with library.ac4_reader(ajoc='core', input_mode=input_mode) as reader:
                    blocks = list(reader.decode(packets))
                    reader.reset(epoch=0)
                    chunks = packets
                    if input_mode == 'byte_stream':
                        stream = b''.join(packets)
                        chunks = (stream[i:i+7] for i in range(0, len(stream), 7))
                    self.assertEqual(list(reader.decode(chunks, preroll=2)), blocks[2:])
                self.assertEqual(len(blocks), len(packets))
                offset = 0
                for i, block in enumerate(blocks):
                    self.assertEqual((block.access_unit, block.sequence_counter, block.lookahead_access_units),
                                     (i, i, int(index != 13)))
                    self.assertEqual((block.source_byte_offset, block.source_bytes), (offset, len(packets[i])))
                    self.assertEqual((block.start_sample, block.frames), (edges[i], edges[i+1] - edges[i]))
                    self.assertEqual((block.channel_mode, block.speakers), (mode, SPEAKERS[mode]))
                    self.assertEqual((block.channels, block.object_count), (len(SPEAKERS[mode]), 0))
                    self.assertFalse(block.oamd_bound)
                    self.assertEqual(block.object_updates, ())
                    offset += block.source_bytes
                check_pcm(self, mode, index, [sample for block in blocks for sample in block.pcm])


class AjocObjects(unittest.TestCase):
    def test_full_wide_isf(self):
        if not library.capability_report().get('ac4_ajoc_wide_objects'):
            self.skipTest('requires wide A-JOC reconstruction')
        from fixtures.ac4_hfr import fragment
        from fixtures.ac4_wide import full, isf_slots

        for mode in ('objects', 'wet', 'adaptive'):
            opts = dict(ajoc=mode, bind_slots=True)
            low = int(mode != 'objects')
            units = [full(i, mode=mode, index=3) for i in range(3)]
            with self.subTest(mode=mode), library.ac4_reader(**opts) as reader:
                with self.assertRaises(ooa.Error) as old:
                    reader.push(units[0])
                self.assertEqual(old.exception.status_name, 'unsupported')
            with library.ac4_reader(**opts, wide_objects=True) as reader:
                for invalid, expected in ((full(0, mode=mode, extra=True), 'unsupported'),
                                          (full(0, mode=mode, compat=3), 'corrupt')):
                    with self.assertRaises(ooa.Error) as failed:
                        reader.push(invalid)
                    self.assertEqual(failed.exception.status_name, expected)
                    reader.reset()
                regular = list(reader.decode(units))
            packets = [p for i, unit in enumerate(units) for p in fragment(unit, 11, 4, 4*i, umx_assignment_bits=5)]
            with library.ac4_reader(**opts, wide_objects=True, hfr=True) as reader:
                split = list(reader.decode(packets))
            self.assertEqual((len(regular), len(split)), (3, 3))
            for i, (block, ref) in enumerate(zip(split, regular)):
                self.assertEqual((block.channels, block.lfe_count, block.start_sample, block.frames),
                                 (30+low, low, ref.start_sample, ref.frames))
                self.assertEqual([(s.kind, s.isf_format, s.isf_ring, s.isf_number) for s in block.slots[low:]],
                                 [(3, 5, ring, k) for ring, k in isf_slots()])
                self.assertEqual([u.signal_index for u in block.object_updates],
                                 list(range(30+low)) if not i else [])
                self.assertEqual((block.pcm, block.object_updates, block.slots), (ref.pcm, ref.object_updates, ref.slots))
                self.assertTrue(all(any(block.pcm[ch::block.channels]) for ch in range(block.channels)))

    def test_full_assignment_selection(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires A-JOC assignments')
        from fixtures.ac4_adaptive import assigned_full, bed_code
        for mode in ('objects', 'wet', 'adaptive'):
            lfe = mode != 'objects'
            units = [assigned_full(5, lfe, i, bed_code(1), 3, mode=mode, index=11) for i in range(3)]
            dynamic = [assigned_full(5, lfe, i, [(1, 1)], mode=mode, index=11) for i in range(3)]
            with self.subTest(mode=mode):
                with library.ac4_reader(ajoc=mode) as reader:
                    with self.assertRaises(ooa.Error) as failed:
                        reader.push(units[0])
                    self.assertEqual(failed.exception.status_name, 'unsupported')
                    reader.reset(epoch=0)
                    original = list(reader.decode(dynamic))
                with library.ac4_reader(ajoc=mode, bind_slots=True) as reader:
                    # Reset while all three QMF blocks are pending.
                    for unit in dynamic:
                        self.assertEqual(reader.push(unit), (len(unit), None))
                    reader.reset(epoch=0)
                    blocks = list(reader.decode(units))
                    reader.reset(epoch=0)
                    restored = list(reader.decode(dynamic))
                self.assertEqual([replace(b, slots=()) for b in restored], original)
                self.assertEqual([b.pcm for b in blocks], [b.pcm for b in original])
                self.assertEqual(len(blocks), 3)
                for b in blocks:
                    self.assertEqual([s.bed_role for s in b.slots if s.kind == 2], [3]*lfe + [0, 1, 2])
                    self.assertEqual([s.dynamic_ordinal for s in b.slots if s.kind == 4], [0, 1])
                    self.assertEqual([u.gain for u in b.object_updates], [1]*lfe + [0, 1, 1, 1, 1])

    def test_wet_selection_and_history(self):
        packets = wet_program()
        with library.ac4_reader(ajoc='objects') as reader:
            with self.assertRaises(ooa.Error) as failure:
                reader.push(packets[0])
            self.assertEqual(failure.exception.status_name, 'unsupported')
            reader.reset(epoch=9)
            dry = list(reader.decode(program(3)))

        if library.abi < (1, 66):
            return
        with library.ac4_reader(ajoc='wet', epoch=9) as reader:
            stream = b''.join(packets)
            blocks = list(reader.decode(stream[i:i+7] for i in range(0, len(stream), 7)))
            reader.reset(epoch=9)
            self.assertEqual(list(reader.decode(packets, preroll=2)), blocks[2:])
            reader.reset(epoch=9)
            self.assertEqual(list(reader.decode(program(3))), dry)

        self.assertEqual(len(blocks), len(packets))
        for i, block in enumerate(blocks):
            self.assertEqual((block.epoch, block.access_unit, block.sequence_counter), (9, i, i))
            self.assertEqual((block.source_byte_offset, block.source_bytes),
                             (sum(map(len, packets[:i])), len(packets[i])))
            self.assertEqual((block.start_sample, block.frames, block.sample_rate), (2048*i, 2048, 48000))
            self.assertEqual((block.independent, block.lookahead_access_units), (i % 2 == 0, 1))
            self.assertEqual((block.object_count, block.channels, block.speakers, len(block.pcm)), (3, 3, (), 6144))
            self.assertFalse(block.lfe_first)
            self.assertTrue(block.oamd_bound)
            self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                             [(j, 33*i) for j in range(3)])
        # Object 2 has no dry path. Seven QMF delay slots less the 289-sample
        # crop and the zero first synthesis tap put its onset at sample 160.
        wet = blocks[0].pcm[2::3]
        self.assertEqual(next(i for i, sample in enumerate(wet) if sample), 160)
        self.assertGreater(max(map(abs, wet)), 1e-5)

    def test_wet_gain_through_empty_update_and_drain(self):
        if library.abi < (1, 66):
            self.skipTest('wet reconstruction requires ABI 1.66')
        # Activate the pure wet row at top front left with -6 dB gain.
        fields = [(1, 1), (0, 1), (1, 3), (0, 6), (0, 2), (0b10, 2), (0b10, 2)]
        fields += [(0, 1), (0, 3), (20, 6), (0, 6), (0, 6), (1, 1), (15, 4), (3, 2), (0, 1)]
        first = frame(3, 0, objects=3, matrix=matrix(0), update_fields=fields)[4:]
        second = frame(3, 1, objects=3, matrix=matrix(1), independent=False,
                       update_fields=[(1, 1), (0, 1), (0, 3)])[4:]
        with library.ac4_reader(ajoc='wet', input_mode='access_unit') as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            used, head = reader.push(second)
            self.assertEqual(used, len(second))
            tail = reader.finish()
            self.assertIs(reader.finish(), ooa.END)
        self.assertEqual([u.signal_index for u in head.object_updates if u.active], [2])
        self.assertEqual((tail.start_sample, tail.oamd_bound, tail.object_updates), (2048, True, ()))
        self.assertTrue(any(head.pcm[2::3]) and any(tail.pcm[2::3]))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            outputs = list(render_objects(library, [head, tail], layout='5.1.4'))
            self.assertEqual(len(outputs), 2)
            for block, output in zip((head, tail), outputs):
                self.assertEqual((output.start_sample, output.sample_count, len(output.planes)),
                                 (block.start_sample, 2048, 10))
                for ch, plane in enumerate(output.planes):
                    if ch == 6:
                        for actual, wet in zip(plane, block.pcm[2::3]):
                            self.assertAlmostEqual(actual, wet * 10**(-6/20), delta=2e-8)
                    else:
                        self.assertFalse(any(plane))

    def test_wet_lfe_identity_and_routing(self):
        if library.abi < (1, 66):
            self.skipTest('A-JOC LFE reconstruction requires ABI 1.66')
        with library.ac4_reader(ajoc='wet') as reader:
            blocks = list(reader.decode(wet_program(lfe=True)))
            reader.reset()
            plain = list(reader.decode(wet_program()))
        self.assertEqual((len(blocks), len(plain)), (5, 5))
        for i, (block, points) in enumerate(zip(blocks, plain)):
            self.assertEqual((block.channel_mode, block.lfe_first, block.speakers), (0xfffffffe, True, ()))
            self.assertEqual((block.object_count, block.channels, block.start_sample), (4, 4, i*2048))
            self.assertTrue(any(block.pcm[::4]))
            self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                             [(j, i*33) for j in range(4)])
            for ch in range(3):
                self.assertEqual(block.pcm[ch+1::4], points.pcm[ch::3])
                self.assertEqual(block.object_updates[ch+1], replace(points.object_updates[ch], signal_index=ch+1))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            for layout, width in (('2.0', 2), ('5.1', 6), ('7.1', 8), ('5.1.4', 10)):
                with self.subTest(layout=layout):
                    outputs = list(render_objects(library, blocks, layout=layout))
                    reference = list(render_objects(library, plain, layout=layout))
                    self.assertEqual((len(outputs), len(reference)), (5, 5))
                    for block, out, ref in zip(blocks, outputs, reference):
                        self.assertEqual(len(out.planes), width)
                        for ch, plane in enumerate(out.planes):
                            self.assertEqual(plane, block.pcm[::4] if ch == 3 else ref.planes[ch])
            # Same width and epoch, but signal 0 changes from LFE to a point.
            with library.ac4_reader(ajoc='objects') as reader:
                four_points = list(reader.decode(program(3, objects=4)))
            with self.assertRaises(ValueError):
                list(render_objects(library, [blocks[0], four_points[1]], layout='5.1'))

    def test_lfe_ramp_interruption(self):
        if library.abi < (1, 66):
            self.skipTest('A-JOC LFE reconstruction requires ABI 1.66')
        # LFE rises to -6 dB over 512 samples starting at 2016. The next AU
        # interrupts the rise at sample 2080. All full-band points stay off.
        rise = [(1, 1), (0, 1), (1, 3), (63, 6), (1, 2), (0, 4), (20, 6), (0, 1)] + [(2, 2)]*3
        fall = [(1, 1), (0, 1), (1, 3), (1, 6), (1, 2)] + [(2, 2)]*4
        with library.ac4_reader(ajoc='wet') as reader:
            head, tail = reader.decode([frame(4, 0, objects=3, update_fields=rise),
                                        frame(4, 1, objects=3, independent=False, update_fields=fall)])
        self.assertEqual([u.signal_index for u in head.object_updates if u.active], [0])
        self.assertAlmostEqual(head.object_updates[0].gain, 10**(-6/20))
        self.assertFalse(tail.object_updates[0].active)
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            # Probe both sides of every edge with signed impulses.
            probes = array('f', [0]) * (4096*4)
            for edge in (2016, 2048, 2080, 2592):
                probes[4*(edge-1)], probes[4*edge] = 1, -1
            blocks = [replace(head, pcm=probes[:8192]), replace(tail, pcm=probes[8192:])]
            for layout, width in (('2.0', 2), ('5.1.2', 8), ('7.1.4', 12)):
                with self.subTest(layout=layout):
                    output = list(render_objects(library, blocks, layout=layout))
                    self.assertEqual(len(output), 2)
                    for block in output:
                        self.assertEqual((len(block.planes), block.sample_count), (width, 2048))
                        for ch, plane in enumerate(block.planes):
                            if ch != 3:
                                self.assertFalse(any(plane))
                                continue
                            for n, value in enumerate(plane, block.start_sample):
                                a = max(0, min(64, n-2016+1)) / 513
                                b = max(0, min(513, n-2080+1)) / 513
                                self.assertAlmostEqual(value, probes[4*n] * 10**(-6/20) * a * (1-b), delta=1e-8)

    def test_dry_only_profile_limits(self):
        # A supported static downmix must never substitute for objects.
        rejected = [frame(4, 0)]
        if library.abi < (1, 68):
            rejected.append(frame(3, 0, index=3))
        with library.ac4_reader(ajoc='objects') as reader:
            for packet in rejected:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(packet)
                self.assertEqual(failure.exception.status_name, 'unsupported')
                reader.reset()

    def test_update_clock_and_drain(self):
        # Distinct presentation levels, byte ranges and event times identify
        # each queued AU, including the last one after QMF synthesis.
        times = (0, 33, None, 2047)
        packets = [frame(3, i, sample_offset=t, dialnorm=92+i) if t is not None else
                   frame(3, i, independent=False, dialnorm=92+i, update_fields=[(1, 1), (0, 1), (0, 3)])
                   for i, t in enumerate(times)]
        packets[1] = protected(packets[1])
        with library.ac4_reader(ajoc='objects', epoch=7) as reader:
            stream = b''.join(packets)
            self.assertEqual(reader.push(stream), (len(packets[0]), None))
            blocks = []
            for packet in packets[1:]:
                used, block = reader.push(packet)
                self.assertEqual(used, len(packet))
                blocks.append(block)
            blocks.append(reader.finish())
            self.assertIs(reader.finish(), ooa.END)
            reader.reset(epoch=7)
            chunks = (stream[i:i+3] for i in range(0, len(stream), 3))
            self.assertEqual(list(reader.decode(chunks)), blocks)

        offset = 0
        for i, block in enumerate(blocks):
            self.assertEqual((block.epoch, block.access_unit, block.sequence_counter), (7, i, i))
            self.assertEqual(block.independent, times[i] is not None)
            self.assertEqual((block.source_byte_offset, block.source_bytes), (offset, len(packets[i])))
            self.assertEqual((block.sample_rate, block.frame_rate_index, block.lookahead_access_units), (48000, 13, 1))
            self.assertEqual((block.start_sample, block.frames, block.input_dialnorm_dbfs), (2048*i, 2048, -(92+i)/4))
            self.assertEqual((block.channel_mode, block.speakers, block.channels, block.object_count),
                             (0xffffffff, (), 6, 6))
            self.assertEqual(len(block.pcm), block.frames * block.channels)
            # Matrix row 5 subtracts R from L before the synthesis bank.
            # The identity holds over AU boundaries and the drained tail.
            self.assertTrue(any(block.pcm[5::6]))
            for left, right, difference in zip(block.pcm[::6], block.pcm[1::6], block.pcm[5::6]):
                self.assertAlmostEqual(difference, left - right, delta=2e-8)
            self.assertTrue(block.oamd_bound)
            indices = [] if times[i] is None else list(range(6))
            self.assertEqual([u.signal_index for u in block.object_updates], indices)
            for u in block.object_updates:
                self.assertEqual((u.sample_offset, u.ramp_samples, u.active), (times[i], 0, True))
                self.assertEqual((u.gain, u.priority, u.x, u.y, u.z), (1., 1., 3*u.signal_index/62, .5, 0.))
            offset += block.source_bytes

    def test_bound_signals_are_pre_gain(self):
        # Object 0 at front top left (-6 dB), 1–15 inactive, 16 at rear
        # right (unity). The dry signals stay intact through the C ABI.
        fields = [(1, 1), (0, 1), (1, 3), (0, 6), (0, 2)]
        fields += [(0, 1), (0, 3), (20, 6), (0, 6), (0, 6), (1, 1), (15, 4), (3, 2), (0, 1)]
        fields += [(0b10, 2)] * 15 + [(0b01, 2), (62, 6), (62, 6), (0, 5), (3, 2), (0, 1)]
        with library.ac4_reader(ajoc='objects') as reader:
            block, = reader.decode([frame(3, 0, objects=17, compat=3, update_fields=fields)])
            reader.reset()
            reference, = reader.decode([frame(3, 0, objects=17, compat=3)])
        self.assertEqual(block.object_count, 17)
        self.assertEqual(block.pcm, reference.pcm)
        self.assertTrue(any(block.pcm[::17]) and any(block.pcm[16::17]))
        self.assertEqual([u.signal_index for u in block.object_updates if u.active], [0, 16])
        self.assertAlmostEqual(block.object_updates[0].gain, 10**(-6/20))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            rendered, = render_objects(library, [block], layout='5.1.4')
            self.assertEqual((rendered.sample_count, len(rendered.planes)), (2048, 10))
            for ch, plane in enumerate(rendered.planes):
                if ch == 6:
                    for actual, dry in zip(plane, block.pcm[::17]):
                        self.assertAlmostEqual(actual, dry * 10**(-6/20), delta=2e-8)
                elif ch == 5:
                    self.assertEqual(plane, block.pcm[16::17])
                else:
                    self.assertFalse(any(plane))

    def test_pending_error_and_reset(self):
        first = frame(3, 0)[4:]
        truncated = frame(3, 1, update_fields=[(1, 1), (0, 1), (1, 3)])[4:]
        with library.ac4_reader(ajoc='objects', input_mode='access_unit', epoch=42) as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(truncated)
            self.assertEqual(failure.exception.status_name, 'corrupt')
            d = failure.exception.diagnostic
            self.assertEqual((d['stage'], d['byte'], d['access_unit'], d['epoch']), ('oamd', len(first), 1, 42))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, d)
            reader.reset()
            recovered, = reader.decode([first])
        with library.ac4_reader(ajoc='objects', input_mode='access_unit', epoch=43) as clean:
            expected, = clean.decode([first])
        self.assertEqual(recovered, expected)


class AjocRates(unittest.TestCase):
    def setUp(self):
        if library.abi < (1, 68):
            self.skipTest('A-JOC resampling requires ABI 1.68')

    def test_terminal_overlap_diagnostic(self):
        # Eight separate 96-sample windows. Increasing noise-fill gains
        # put the overflow in the right half of the last IMDCT window.
        quiet = [(0, 4), (0, 5), (100, 8), (0, 1)]
        info = [(3, 2), (1, 6)]
        sections = [(1, 4), (0, 3), (0, 4), (7, 3), (0, 3)] + [(0, 4), (7, 3), (1, 3)]*7
        rising = sections + [(12, 5), (112, 8), (1, 1)] + [(7, 6)]*70 + [(3, 4)]
        data = [(0, 3), (0, 4), (0, 2), (9, 4), (0, 7)] + info + rising + quiet + [(0, 1)]
        data += info*2 + quiet*2 + [(0, 1)] + info + quiet
        data += dry_matrix(1) + [(0, 2)] + updates(1, True)
        first = frame(3, 1, index=9, objects=1)
        last = frame(3, 2, index=9, objects=1, audio=bits(data))
        for splice in (False, True):
            with self.subTest(splice=splice), library.ac4_reader(ajoc='objects') as reader:
                self.assertEqual(reader.push(first), (len(first), None))
                self.assertEqual(reader.push(last), (len(last), None))
                with self.assertRaises(ooa.Error) as failure:
                    if splice:
                        reader.push(frame(3, 0, index=9, objects=1))
                    else:
                        reader.finish()
                diag = failure.exception.diagnostic
                self.assertEqual((diag['stage'], diag['access_unit'], diag['byte']), ('base', 1, len(first)))

    def push_and_drain(self, reader, units, deliveries, *, raw=False):
        # A byte-stream push sees the whole suffix. A raw push sees
        # exactly one MP4 sample. Both deliver at most one AU per call.
        stream = None if raw else memoryview(b''.join(units))
        position = 0
        blocks = []
        for i, unit in enumerate(units):
            used, block = reader.push(unit if raw else stream[position:])
            self.assertEqual(used, len(unit))
            position += used
            if deliveries[i] is None:
                self.assertIsNone(block)
            else:
                self.assertEqual(block.access_unit, deliveries[i])
                blocks.append(block)
        while len(blocks) < len(units):
            block = reader.finish()
            self.assertIsNot(block, ooa.END)
            self.assertEqual(block.access_unit, len(blocks))
            blocks.append(block)
        self.assertIs(reader.finish(), ooa.END)
        return blocks

    def test_short_wet_switches(self):
        from fixtures.ac4_adaptive import switching_wet_program
        if library.abi < (1, 113) or not library.capabilities().get('ac4_ajoc_wet'):
            self.skipTest('per-frame decorrelator masks require A-JOC wet in ABI 1.113')
        for mode in ('wet', 'adaptive'):
            adaptive = mode == 'adaptive'
            units = switching_wet_program(11, adaptive)
            with self.subTest(mode=mode), library.ac4_reader(ajoc=mode) as reader:
                # The 9-slot QMF preview reaches into the next 6-slot
                # frame. The final three blocks come from finish().
                blocks = self.push_and_drain(reader, units, (None, None, None, 0, 1))
                reader.reset()
                dense = list(reader.decode(switching_wet_program(11, adaptive, explicit=True)))
                self.assertEqual([b.frames for b in blocks], [400, 400, 401, 400, 401])
                self.assertEqual([b.pcm for b in blocks], [b.pcm for b in dense])
                reader.reset()
                self.assertEqual([b.pcm for b in reader.decode(units, preroll=3)], [b.pcm for b in dense[3:]])

    def test_wrapped_clocks_and_drain(self):
        # Table 47. Start at phase 4, then cross 1020 -> 1 with both
        # independent and dependent frames. Use the last legal update.
        counters = (1019, 1020, 1, 2, 3)
        for index, ticks in enumerate(TICKS):
            edges = [(4+i)*ticks//5 - 4*ticks//5 for i in range(6)]
            offsets = [b-a-1 for a, b in zip(edges, edges[1:])]
            delay = 1 if index < 5 else 2 if index < 11 else 3
            deliveries = [None] * delay + list(range(5-delay))
            for mode, width in (('objects', 6), ('wet', 4)):
                with self.subTest(index=index, mode=mode):
                    wet = mode == 'wet'
                    if wet:
                        packets = wet_program(lfe=True, index=index, counters=counters, offsets=offsets)
                        units = [p[4:] for p in packets]
                    else:
                        units = program(3, index, counters=counters, offsets=offsets)
                        units[1] = protected(units[1])
                    with library.ac4_reader(ajoc=mode, epoch=17,
                                            input_mode='access_unit' if wet else 'byte_stream') as reader:
                        blocks = self.push_and_drain(reader, units, deliveries, raw=wet)
                        reader.reset(epoch=17)
                        chunks = units
                        if not wet:
                            stream = b''.join(units)
                            chunks = (stream[i:i+7] for i in range(0, len(stream), 7))
                        self.assertEqual(list(reader.decode(chunks, preroll=3)), blocks[3:])
                    for i, block in enumerate(blocks):
                        self.assertEqual((block.epoch, block.sequence_counter, block.independent),
                                         (17, counters[i], i % 2 == 0))
                        self.assertEqual((block.source_byte_offset, block.source_bytes),
                                         (sum(map(len, units[:i])), len(units[i])))
                        self.assertEqual((block.sample_rate, block.frame_rate_index, block.lookahead_access_units),
                                         (48000, index, delay))
                        self.assertEqual((block.start_sample, block.frames), (edges[i], edges[i+1]-edges[i]))
                        self.assertEqual((block.object_count, block.channels, block.lfe_first, block.speakers),
                                         (width, width, wet, ()))
                        self.assertEqual(len(block.pcm), width * block.frames)
                        self.assertTrue(block.oamd_bound)
                        self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                                         [(j, offsets[i]) for j in range(width)])
                        for ch in range(width):
                            self.assertTrue(any(block.pcm[ch::width]))

    def test_splice_phase_and_scene(self):
        # 119.88 Hz. Splice after one and three pending AUs, then
        # splice again while two AUs of the earlier segment await delivery.
        counters = (15, 0, 17, 18, 0, 0, 1, 2)
        sizes = (400, 400, 401, 400, 401, 400, 400, 401)
        deliveries = (None, 0, None, None, 1, 2, 3, 4)

        def packet(i, seq):
            return frame(4, seq, index=11, objects=3, matrix=matrix(0), sample_offset=sizes[i]-1,
                         dialnorm=92+i)

        units = [packet(i, seq) for i, seq in enumerate(counters)]
        with library.ac4_reader(ajoc='wet') as reader:
            blocks = self.push_and_drain(reader, units, deliveries)
            # Stop iteration with unconsumed sync frames in Python and
            # delayed output in C. finish() must exhaust both in order.
            reader.reset(epoch=0)
            pending = reader.decode([b''.join(units)])
            self.assertEqual(next(pending), blocks[0])
            pending.close()
            self.assertEqual([reader.finish() for _ in units[1:]], blocks[1:])
            self.assertIs(reader.finish(), ooa.END)
            # Each zero continues the phase. Decode the four segments
            # independently with matching phases and fresh filter history.
            expected = []
            for start, segment in ((0, (15,)), (1, (16, 17, 18)), (4, (19,)), (5, (0, 1, 2))):
                reader.reset()
                expected.extend(reader.decode(packet(i, seq) for i, seq in enumerate(segment, start)))
        self.assertEqual(len(blocks), len(expected))
        for i, (block, clean) in enumerate(zip(blocks, expected)):
            self.assertEqual((block.sequence_counter, block.input_dialnorm_dbfs), (counters[i], -(92+i)/4))
            self.assertEqual((block.start_sample, block.frames), (sum(sizes[:i]), sizes[i]))
            self.assertEqual((block.pcm, block.object_updates), (clean.pcm, clean.object_updates))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            rendered = list(render_objects(library, blocks, layout='5.1.4'))
            self.assertEqual(len(rendered), len(blocks))
            for i, (out, block) in enumerate(zip(rendered, blocks)):
                self.assertEqual((out.start_sample, out.sample_count, len(out.planes)),
                                 (block.start_sample, block.frames, 10))
                lfe = block.pcm[::4]
                if i == 0 or counters[i] == 0:
                    self.assertFalse(any(any(p[:-1]) for p in out.planes))
                    self.assertNotEqual(lfe[-1], 0)
                    self.assertEqual(out.planes[3][-1], lfe[-1])
                else:
                    self.assertEqual(out.planes[3], lfe)

    def test_maximum_width_and_reset_while_delayed(self):
        with library.ac4_reader(ajoc='wet') as reader:
            packets = wet_program(lfe=True, index=11, objects=17)
            for unit in packets[:3]:
                self.assertEqual(reader.push(unit), (len(unit), None))
            reader.reset()
            blocks = list(reader.decode(packets))
        with library.ac4_reader(ajoc='wet') as reader:
            plain = list(reader.decode(wet_program(index=11, objects=17)))
        self.assertEqual((len(blocks), len(plain)), (5, 5))
        for i, (block, points) in enumerate(zip(blocks, plain)):
            self.assertEqual((block.epoch, block.access_unit, block.start_sample), (1, i, points.start_sample))
            self.assertEqual((block.lfe_first, block.object_count, block.channels), (True, 18, 18))
            self.assertEqual([u.signal_index for u in block.object_updates], list(range(18)))
            self.assertTrue(any(block.pcm[::18]))
            for j in range(17):
                self.assertTrue(any(points.pcm[j::17]))
                self.assertEqual(block.pcm[j+1::18], points.pcm[j::17])

    def test_bad_input_discards_delayed_objects(self):
        prefix = program(3, 11)[:3]
        # Slot 6 is outside a 384-sample transform. Sample 400 is
        # legal in AU 2 but outside AU 3 on the output clock.
        bad = dry_matrix(6)
        bad[3] = (6*64, 11)
        errors = ((frame(3, 3, index=11, matrix=bad), 'corrupt', 'base'),
                  (frame(3, 3, index=11, sample_offset=400), 'corrupt', 'oamd'),
                  (protected(frame(3, 3, index=11))[:-1], 'truncated', 'framing'))
        for packet, status, stage in errors:
            with self.subTest(stage=stage), library.ac4_reader(ajoc='objects', epoch=9) as reader:
                for unit in prefix:
                    self.assertEqual(reader.push(unit), (len(unit), None))
                with self.assertRaises(ooa.Error) as failure:
                    if status == 'truncated':
                        self.assertEqual(reader.push(packet), (len(packet), None))
                        reader.finish()
                    else:
                        reader.push(packet)
                self.assertEqual(failure.exception.status_name, status)
                d = failure.exception.diagnostic
                self.assertEqual((d['stage'], d['access_unit'], d['byte'], d['epoch']),
                                 (stage, 3, sum(map(len, prefix)), 9))
                with self.assertRaises(ooa.Error) as retry:
                    reader.finish()
                self.assertEqual(retry.exception.diagnostic, d)
                reader.reset()
                recovered, = reader.decode(prefix[:1])
                self.assertEqual((recovered.epoch, recovered.access_unit, recovered.start_sample), (10, 0, 0))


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
    unittest.main(argv=sys.argv[:1], defaultTest=None if args.objects else 'AjocCore')
