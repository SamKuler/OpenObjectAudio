# SPDX-License-Identifier: Apache-2.0
"""Direct AC-4 object signals through the Python host ABI."""
import sys
import unittest

from ac4_host import protected
from ac4_mp4 import bits
from ac4_objects_cli import audio_data, check_pcm, frame
from ac4_surround_cli import frame as channel_frame


class DirectObjectsHost(unittest.TestCase):
    def test_wide_direct_isf_and_dual_lfe(self):
        if not library.capability_report().get('ac4_direct_wide_objects'):
            self.skipTest('requires wide direct groups')
        from ac4_switch_cli import reference
        from fixtures.ac4_direct import dual_bed
        from fixtures.ac4_wide import direct, isf_slots

        base = dict(direct_objects=True, bind_oamd=True, bind_slots=True)
        with library.ac4_reader(**base) as reader:
            with self.assertRaises(ooa.Error) as old:
                reader.push(direct(0))
            self.assertEqual(old.exception.status_name, 'unsupported')
        with library.ac4_reader(**base, wide_objects=True) as reader:
            for invalid, expected in ((direct(0, extra=True), 'unsupported'), (direct(0, compat=3), 'corrupt')):
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(invalid)
                self.assertEqual(failed.exception.status_name, expected)
                reader.reset()
            raw = b''.join(direct(i) for i in range(3))
            blocks = list(reader.decode(raw[i:i+7] for i in range(0, len(raw), 7)))
        self.assertEqual(len(blocks), 3)
        # Six independent five-channel elements. Repeat the signed
        # spectral bins at half amplitude every seven tracks.
        for n, block in enumerate(blocks):
            self.assertEqual((block.channels, block.frames, block.start_sample), (30, 2048, n*2048))
            self.assertEqual([(s.kind, s.isf_format, s.isf_ring, s.isf_number) for s in block.slots],
                             [(3, 5, ring, k) for ring, k in isf_slots()])
            self.assertEqual([u.signal_index for u in block.object_updates], list(range(30)))
        for ch in range(30):
            level = (8, -4, 16, -2, 1, -.25, .125)[ch % 7] / 2**(ch // 7)
            expected = reference([(2048, [(ch % 7 + 1, level)])] * 3)
            actual = [v for block in blocks for v in block.pcm[ch::30]]
            self.assertLess(max(abs(x-y) for x, y in zip(expected, actual)), 2e-9)

        # 30 full-band signals plus two LFEs. The upper bound includes
        # the two separate low-frequency lanes, resampling and final drain.
        options = dict(**base, direct_lfe=True, direct_dual_lfe=True, allow_distributed_beds=True)
        for qmf in ((False, True) if library.feature_support('ac4_direct_qmf') else (False,)):
            with library.ac4_reader(**options, direct_qmf=qmf) as reader:
                narrow = list(reader.decode(dual_bed(i, index=3) for i in range(3)))
            with library.ac4_reader(**options, direct_qmf=qmf, wide_objects=True, hfr=True) as reader:
                packets = [p for i in range(3) for p in dual_bed(i, index=11, fraction=4, extra=(5,)*5,
                                                                   distribute=i != 1)]
                wide = list(reader.decode(packets))
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(packets, preroll=1)), wide[1:])
            self.assertEqual(len(wide), 3)
            for i, (block, ref) in enumerate(zip(wide, narrow)):
                self.assertEqual((block.start_sample, block.frames, block.channels, block.distribute_bed_channels),
                                 (ref.start_sample, ref.frames, 32, i != 1))
                self.assertEqual([s.bed_role for s in block.slots[:2]], [3, 16])
                self.assertEqual([s.dynamic_ordinal for s in block.slots[7:]], list(range(25)))
                self.assertTrue(all(any(block.pcm[ch::32]) for ch in range(32)))
                for ch in range(7):
                    self.assertEqual(block.pcm[ch::32], ref.pcm[ch::7])

    def test_direct_assignments_and_lfe(self):
        caps = library.capabilities()
        if not caps.get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from dataclasses import replace
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE, assigned, bed_code, bed_mask

        # Physical payload order differs from the group declarations.
        # Move the final lane's LFE to 0, preserving both dynamic ordinals.
        counts = (1, 2, 1)

        def units(middle):
            return [assigned(i, counts, (DYNAMIC, middle, DYNAMIC_LFE), slots=(4, 2, 3)) for i in range(3)]

        bed, dynamic = units(bed_code(0)), units(DYNAMIC)
        direct = dict(direct_objects=True, bind_oamd=True)
        for options in (dict(direct_lfe=True), dict(bind_slots=True)):
            with library.ac4_reader(**direct, **options) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(bed[0])
                self.assertEqual(failure.exception.status_name, 'unsupported')
        for qmf in ((False, True) if caps['ac4_direct_qmf'] else (False,)):
            options = dict(**direct, direct_lfe=True, direct_qmf=qmf)
            with library.ac4_reader(**options) as reader:
                original = list(reader.decode(dynamic))
            with library.ac4_reader(**options, bind_slots=True) as reader:
                raw = b''.join(bed)
                blocks = list(reader.decode(raw[i:i+7] for i in range(0, len(raw), 7)))
                reader.reset(epoch=0)
                restored = list(reader.decode(dynamic))
            self.assertEqual([replace(b, slots=()) for b in restored], original)
            self.assertEqual([b.pcm for b in blocks], [b.pcm for b in original])
            self.assertEqual(len(blocks), 3)
            for block in blocks:
                self.assertEqual([s.kind for s in block.slots], [2, 4, 2, 2, 4])
                self.assertEqual([s.bed_role for s in block.slots if s.kind == 2], [3, 0, 1])
                self.assertEqual([s.dynamic_ordinal for s in block.slots if s.kind == 4], [0, 1])
                self.assertEqual([(u.signal_index, round(u.x*62)) for u in block.object_updates
                                  if u.signal_index in (1, 4)], [(1, 45), (4, 44)])
                quiet = 10**(-6/20)
                self.assertEqual([u.gain for u in block.object_updates], [quiet, 1, quiet, 1, 1])
        # A lone full-band mono element carries no separate LFE audio.
        for role in (3, 16):
            unit = assigned(0, (1,), (bed_mask(1 << role, standard=False),))
            with library.ac4_reader(**direct, direct_lfe=True, bind_slots=True) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(unit)
                self.assertEqual(failure.exception.status_name, 'unsupported')

    def test_static_lfe_in_bed_order(self):
        caps = library.capabilities()
        if not caps.get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC, DYNAMIC_LFE, assigned, bed_code, bed_mask

        # Tables 62, 64, 65. Each list gives the expected *output* order:
        # (bed instance, speaker, attenuation in dB) or a dynamic ordinal.
        # The fourth bed update describes the leading LFE audio signal.
        five = [(0, 3, 4), (0, 0, 1), (0, 1, 2), (0, 2, 3), (0, 4, 5), (0, 5, 6)]
        seven = five + [(0, 6, 7), (0, 7, 8)]
        cases = [((5,), (a,), 0, five, 1) for a in (bed_code(2), bed_mask(15), bed_mask(63, standard=False))]
        cases += [
            ((3, 2), (bed_code(2), BED_CONTINUE), 0, five, 4),
            ((5, 2), (bed_code(5), BED_CONTINUE), 0, seven, 2),
            ((1, 3, 2, 1), (DYNAMIC, bed_code(2), BED_CONTINUE, DYNAMIC), 1,
             [five[0], 0, *five[1:], 1], 4),
            # An independent 5.1 bed starts after the first stereo bed.
            ((2, 5), (bed_code(0), bed_code(2)), 1,
             [(1, 3, 6), (0, 0, 1), (0, 1, 2), (1, 0, 3), (1, 1, 4), (1, 2, 5), (1, 4, 7), (1, 5, 8)], 1),
            ((2, 1), (bed_mask(5), DYNAMIC), 0, [(0, 3, 3), (0, 0, 1), (0, 1, 2), 0], 1),
            ((1,), (bed_mask(12, standard=False),), 0, [(0, 3, 2), (0, 2, 1)], 1),
            ((1, 0), (DYNAMIC, bed_mask(8, standard=False)), 1, [(0, 3, 1), 0], 1),
        ]
        options = dict(direct_objects=True, bind_oamd=True, direct_lfe=True)
        for counts, assignments, lane, expected, fraction in cases:
            # Keep the same spectrally distinct full-band and LFE payloads.
            # The reference has a dynamic assignment and explicit b_lfe.
            dynamic = tuple(DYNAMIC_LFE if k == lane else DYNAMIC for k in range(len(counts)))
            index = 13 if fraction == 1 else 11
            clock = {1: 13, 2: 8, 4: 3}[fraction]
            slots = tuple(range(len(counts)+1, 1, -1))
            units = [assigned(i, counts, assignments, slots=slots, bed_lfe_lane=lane,
                              index=index, fraction=fraction) for i in range(3)]
            packets = units if fraction == 1 else [p for group in units for p in group]
            plain = [assigned(i, counts, dynamic, index=clock) for i in range(3)]
            for qmf in ((False, True) if caps['ac4_direct_qmf'] else (False,)):
                with self.subTest(counts=counts, assignment=assignments, qmf=qmf):
                    with library.ac4_reader(**options, direct_qmf=qmf) as reader:
                        reference = list(reader.decode(plain))
                    with library.ac4_reader(**options, bind_slots=True, direct_qmf=qmf, hfr=fraction > 1) as reader:
                        blocks = list(reader.decode(packets))
                    self.assertEqual((len(blocks), len(reference)), (3, 3))
                    for i, (b, ref) in enumerate(zip(blocks, reference)):
                        self.assertTrue(b.lfe_first)
                        self.assertEqual((b.access_unit, b.start_sample, b.frames, b.channels),
                                         (i*fraction, ref.start_sample, ref.frames, len(expected)))
                        self.assertEqual(b.pcm.tobytes(), ref.pcm.tobytes())
                        self.assertTrue(all(any(b.pcm[k::b.channels]) for k in range(b.channels)))
                        self.assertEqual((len(b.slots), len(b.object_updates)), (b.channels, b.channels))
                        for k, (s, u, row) in enumerate(zip(b.slots, b.object_updates, expected)):
                            self.assertEqual((u.signal_index, u.sample_offset, u.active), (k, 7, True))
                            if isinstance(row, int):
                                self.assertEqual((s.kind, s.dynamic_ordinal, u.x, u.gain), (4, row, (45-row)/62, 1))
                            else:
                                instance, role, db = row
                                self.assertEqual((s.kind, s.bed_instance, s.bed_role), (2, instance, role))
                                self.assertAlmostEqual(u.gain, 10**(-db/20), delta=1e-14)

    def test_dual_lfe_bed(self):
        if not hasattr(library, 'can_decode_ac4_direct_dual_lfe') or not library.can_decode_ac4_direct_dual_lfe():
            self.skipTest('requires direct bed LFE and LFE2')
        from fixtures.ac4_direct import dual_bed

        options = dict(direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True)
        with library.ac4_reader(**options) as reader:
            with self.assertRaises(ooa.Error) as legacy:
                reader.push(dual_bed(0))
            self.assertEqual(legacy.exception.status_name, 'unsupported')
        # Reverse the physical payloads. The second case also splits each
        # lane into four transmissions and fills all 17 full-band positions.
        for index, fraction, audio, extra in ((13, 1, 13, ()), (11, 4, 3, (5, 5, 2))):
            slots = tuple(range(3 + len(extra), 1, -1))
            packets = [dual_bed(i, index=index, fraction=fraction, standard=not extra, slots=slots, extra=extra)
                       for i in range(3)]
            groups = [b''.join(p) for p in packets] if fraction > 1 else packets
            raw = b''.join(groups)
            for qmf in ((False, True) if library.capabilities()['ac4_direct_qmf'] else (False,)):
                with self.subTest(fraction=fraction, qmf=qmf):
                    # Two conventional single-LFE groups encode the same
                    # full-band columns and distinct low-frequency spectra.
                    refs = []
                    for low in (0, 1):
                        with library.ac4_reader(**options, direct_qmf=qmf) as reader:
                            refs.append(list(reader.decode(dual_bed(i, index=audio, only_lfe=low, extra=extra)
                                                           for i in range(3))))
                    with library.ac4_reader(**options, direct_dual_lfe=True, direct_qmf=qmf,
                                            hfr=fraction > 1) as reader:
                        with self.assertRaises(ooa.Error) as damaged:
                            list(reader.decode([raw[:-1]]))
                        self.assertEqual(damaged.exception.status_name, 'truncated')
                        reader.reset(epoch=9)
                        blocks = list(reader.decode(raw[i:i+7] for i in range(0, len(raw), 7)))
                    self.assertEqual([len(x) for x in (blocks, *refs)], [3, 3, 3])
                    width = 7 + sum(extra)
                    for i, (b, first, second) in enumerate(zip(blocks, *refs)):
                        self.assertEqual((b.epoch, b.access_unit, b.rate_fraction, b.start_sample, b.frames),
                                         (9, i*fraction, fraction, first.start_sample, first.frames))
                        self.assertEqual((b.source_byte_offset, b.source_bytes),
                                         (sum(map(len, groups[:i])), len(groups[i])))
                        self.assertEqual((b.channel_mode, b.channels, b.object_count, b.speakers),
                                         (0xfffffffd, width, width, ()))
                        self.assertEqual((b.lfe_first, b.lfe_count, first.lfe_count), (True, 2, 1))
                        left = first.pcm[::first.channels]
                        right = second.pcm[::second.channels]
                        self.assertNotEqual(left, right)
                        self.assertEqual((b.pcm[::width], b.pcm[1::width]), (left, right))
                        for col in range(2, width):
                            self.assertEqual(b.pcm[col::width], first.pcm[col-1::first.channels])
                        self.assertEqual([(s.kind, s.bed_instance, s.bed_role) for s in b.slots[:7]],
                                         [(2, 0, role) for role in (3, 16, 0, 1, 2, 4, 5)])
                        self.assertEqual([(s.kind, s.dynamic_ordinal) for s in b.slots[7:]],
                                         [(4, n) for n in range(sum(extra))])
                        self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for u in b.object_updates],
                                         [(n, 7, 512) for n in range(width)])
                        for u, db in zip(b.object_updates, (4, 7, 1, 2, 3, 5, 6)):
                            self.assertAlmostEqual(u.gain, 10**(-db/20), delta=1e-14)

    def test_shared_oamd_with_separate_audio(self):
        if not library.capabilities().get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_direct import shared_metadata

        def decode(unit, identifier):
            with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True,
                                    direct_lfe=True, presentation_id=identifier) as reader:
                block, = reader.decode([unit])
                return block

        for inactive in (False, True):
            # C LFE | point and LFE | C | point carry the same static,
            # static, dynamic syntax. LFE-first PCM matches but gain order differs.
            good = shared_metadata(inactive=inactive)
            first, second = (decode(good, n) for n in (0, 7))
            self.assertEqual(first.pcm, second.pcm)
            self.assertEqual(any(first.pcm), not inactive)
            for block in (first, second):
                self.assertEqual([u.active for u in block.object_updates], [not inactive] * 3)
            if not inactive:
                self.assertAlmostEqual(first.object_updates[0].gain, 10**(-2/20))
                self.assertAlmostEqual(second.object_updates[0].gain, 10**(-1/20))

            # Swap C and the point in just one group. A muted update has no
            # render fields, so only the directory can reveal this mismatch.
            bad = shared_metadata(conflict=True, inactive=inactive)
            for identifier in (0, 7):
                with self.subTest(inactive=inactive, identifier=identifier):
                    with self.assertRaises(ooa.Error) as failed:
                        decode(bad, identifier)
                    self.assertEqual(failed.exception.status_name, 'corrupt')
                    self.assertEqual(failed.exception.diagnostic['stage'], 'framing')

    def test_static_lfe_selection_and_boundaries(self):
        if not library.capabilities().get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC, DYNAMIC_LFE, assigned, bed_code, bed_mask, updates

        valid = assigned(0, (5,), (bed_code(2),), bed_lfe_lane=0)
        for flags in (dict(direct_lfe=True), dict(bind_slots=True)):
            with library.ac4_reader(direct_objects=True, bind_oamd=True, **flags) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(valid)
                self.assertEqual(failure.exception.status_name, 'unsupported')
        # §6.3.2.10.6. The first substream of a 5.1 bed must contain
        # its LFE. With just L/R plus one slot, LFE falls beyond it.
        low_bed = (bed_mask(4), DYNAMIC)
        distributed = assigned(0, (0, 1), low_bed, bed_lfe_lane=0,
                               oamd=updates((0, 1), low_bed, True, distribute=True, bed_lfe_lane=0))
        invalid = [
            assigned(0, (2, 3), (bed_code(2), BED_CONTINUE), bed_lfe_lane=0),
            # The bed distribution flag still applies to a bed of just LFE.
            distributed,
            assigned(0, (5, 1), (bed_code(2), DYNAMIC_LFE), bed_lfe_lane=0),
            assigned(0, (2,), (bed_mask(0x10003, standard=False),), bed_lfe_lane=0),
            assigned(0, (0,), (bed_mask(4),), bed_lfe_lane=0),
        ]
        # A dynamic group's separate LFE has the same slot kind but no bed assignment.
        dynamic = (DYNAMIC_LFE, DYNAMIC)
        control = assigned(0, (0, 1), dynamic, oamd=updates((0, 1), dynamic, True, distribute=True))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, direct_lfe=True, bind_slots=True) as reader:
            block, = reader.decode([control])
            self.assertTrue(block.lfe_first)
        for unit in invalid:
            with library.ac4_reader(direct_objects=True, bind_oamd=True, direct_lfe=True, bind_slots=True) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(unit)
                self.assertEqual(failure.exception.status_name, 'unsupported')

        if library.capabilities().get('ac4_distributed_beds'):
            options = dict(direct_objects=True, bind_oamd=True, direct_lfe=True)
            with library.ac4_reader(**options, bind_slots=True, allow_distributed_beds=True) as reader:
                bed, = reader.decode([distributed])
                reader.reset()
                point, = reader.decode([control])
            self.assertTrue(bed.distribute_bed_channels)
            self.assertFalse(point.distribute_bed_channels)
            self.assertEqual((bed.slots, bed.pcm), (point.slots, point.pcm))
            self.assertTrue(any(bed.pcm[::2]))

    def test_split_direct_assignment_and_splice(self):
        if not library.capabilities().get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_direct import BED_CONTINUE, ISF_CONTINUE, assigned, bed_mask, isf_config
        # The same four PCM signals change labels at a counter-zero splice.
        # Each assignment spans two substreams, each audio frame four AUs.
        groups = ((bed_mask(9), BED_CONTINUE), (isf_config(0), ISF_CONTINUE))
        whole = [assigned(i, (2, 2), group, index=4) for group in groups for i in range(2)]
        parts = [p for group in groups for i in range(2)
                 for p in assigned(i, (2, 2), group, slots=(3, 2), index=12, fraction=4)]
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True, hfr=True) as reader:
            reference = list(reader.decode(whole))
            reader.reset()
            split = list(reader.decode(parts))
        self.assertEqual((len(reference), len(split)), (4, 4))
        self.assertEqual([s.bed_role for s in split[1].slots], [0, 1, 4, 5])
        self.assertEqual([(s.isf_ring, s.isf_number) for s in split[2].slots],
                         [(0, 1), (0, 2), (0, 3), (1, 1)])
        for a, b in zip(reference, split):
            self.assertEqual((a.slots, a.pcm, a.object_updates), (b.slots, b.pcm, b.object_updates))

    def test_regroup_direct_objects_and_move_the_lfe_at_a_splice(self):
        from fixtures.ac4_direct import DYNAMIC_LFE, ISF_CONTINUE, assigned, bed_code, isf_config
        # The same five spectral probes and one LFE use two, one and
        # three separate elements. LFE moves from the last to the first
        # element. The middle bed uses table order for its six gains.
        groups = (((2, 3), (bed_code(0), DYNAMIC_LFE), None),
                  ((5,), (bed_code(2),), 0),
                  ((1, 3, 1), (DYNAMIC_LFE, isf_config(0), ISF_CONTINUE), None))
        for index, fraction in ((11, 1), (11, 4)):
            def unit(i, counts, roles, low):
                data = assigned(i, counts, roles, bed_lfe_lane=low, index=index, fraction=fraction)
                return data if fraction == 1 else b''.join(data)

            units = [unit(i, *group) for group in groups for i in range(2)]
            reference = [unit(i, (5,), (DYNAMIC_LFE,), None) for i in range(2)]*3
            for qmf in ((False, True) if library.capabilities()['ac4_direct_qmf'] else (False,)):
                with self.subTest(fraction=fraction, qmf=qmf), library.ac4_reader(
                        direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True,
                        hfr=True, direct_qmf=qmf) as reader:
                    blocks = list(reader.decode(units))
                    reader.reset()
                    stable = list(reader.decode(reference))
                    self.assertEqual((len(blocks), len(stable)), (6, 6))
                    for block, plain in zip(blocks, stable):
                        self.assertEqual((block.pcm, block.start_sample), (plain.pcm, plain.start_sample))
                        self.assertEqual(block.slots[0].bed_role, 3)
                        self.assertEqual([u.signal_index for u in block.object_updates], list(range(6)))
                    self.assertEqual([s.kind for s in blocks[1].slots], [2, 2, 2, 4, 4, 4])
                    self.assertEqual([s.bed_role for s in blocks[2].slots], [3, 0, 1, 2, 4, 5])
                    for u, db in zip(blocks[3].object_updates, (-4, -1, -2, -3, -5, -6)):
                        self.assertAlmostEqual(u.gain, 10**(db/20), delta=1e-15)
                    self.assertEqual([s.kind for s in blocks[4].slots], [2, 4, 3, 3, 3, 3])

    def test_regroup_requires_the_splice_marker(self):
        from fixtures.ac4_direct import DYNAMIC, assigned
        first = assigned(1020, (1, 2), (DYNAMIC, DYNAMIC), independent=True)
        changed = assigned(1, (3,), (DYNAMIC,), independent=True)
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            reader.push(first)
            with self.assertRaises(ooa.Error) as failure:
                reader.push(changed)
            self.assertEqual(failure.exception.status_name, 'unsupported')

    def test_exclusive_opt_in(self):
        with self.assertRaises(TypeError):
            library.ac4_reader(direct_objects=1)
        with self.assertRaises(TypeError):
            library.ac4_reader(direct_objects=True, bind_oamd=1)
        with self.assertRaises(ValueError):
            library.ac4_reader(bind_oamd=True)
        if 'ac4_direct_slots' in ooa.FEATURES:
            with self.assertRaises(ValueError):
                library.ac4_reader(direct_objects=True, bind_slots=True)
            if not library.capabilities()['ac4_direct_slots']:
                with self.assertRaises(ooa.CapabilityError) as failure:
                    library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True)
                self.assertEqual(failure.exception.feature, 'ac4_direct_slots')
        for option in ('multichannel', 'seven_channels'):
            with self.assertRaises(ValueError):
                library.ac4_reader(direct_objects=True, **{option: True})

        # Five interleaved signals can be 5.0 or five objects. The
        # presentation and the reader option must agree on their identity.
        for options in ({}, {'multichannel': True}, {'seven_channels': True}):
            with library.ac4_reader(**options) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(frame(5, 0))
                self.assertEqual(failed.exception.status_name, 'unsupported')
        bed = channel_frame(3, 0)
        with library.ac4_reader(multichannel=True) as reader:
            block, = reader.decode([bed])
            self.assertEqual((block.channels, block.object_count, len(block.speakers)), (5, 0, 5))
            self.assertFalse(block.oamd_bound)
            self.assertEqual(block.object_updates, ())
        with library.ac4_reader(direct_objects=True) as reader:
            with self.assertRaises(ooa.Error) as failed:
                reader.push(bed)
            self.assertEqual(failed.exception.status_name, 'unsupported')

    def test_signal_order_and_reset(self):
        blocks = []
        with library.ac4_reader(direct_objects=True) as reader:
            for count in (1, 2, 3, 5):
                reader.reset(epoch=count)
                packet = protected(frame(count, 0))
                chunks = (packet[i:i+3] for i in range(0, len(packet), 3))
                block, = reader.decode(chunks)
                self.assertEqual((block.epoch, block.access_unit, block.start_sample), (count, 0, 0))
                self.assertEqual((block.channels, block.object_count, block.speakers), (count, count, ()))
                self.assertEqual((block.channel_mode, block.frames, block.lookahead_access_units), (0xffffffff, 2048, 0))
                self.assertFalse(block.oamd_bound)
                self.assertEqual(block.object_updates, ())
                blocks.append(block)
        for block in blocks:
            check_pcm(self, block.object_count, 13, block.pcm)

    def test_splice_resets_object_history_and_keeps_pcm_pre_gain(self):
        # The first signal carries -6 dB and explicit priority, the second
        # is inactive. A splice reinitializes both to the default gain.
        metadata = bits([(1, 1), (1, 1), (0, 2), (1, 1), (0, 1), (1, 3), (0, 8),
                         (0, 1), (0, 1), (2, 2), (0, 1), (20, 6), (17, 5),
                         (53, 6), (17, 6), (5, 5), (3, 2), (0, 1), (1, 1), (0, 1)])
        packets = [frame(2, 5, oamd=metadata), frame(2, 0), frame(2, 1, independent=False)]
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            first, splice, reused = reader.decode(packets)
            reader.reset()
            clean, = reader.decode([packets[1]])
        active, inactive = first.object_updates
        self.assertAlmostEqual(active.gain, 10**(-6/20))
        self.assertEqual((active.priority, active.x, active.y, active.z), (17/31, 53/62, 17/62, -5/15))
        self.assertFalse(inactive.active)
        self.assertEqual(splice.object_updates, clean.object_updates)
        self.assertEqual(reused.object_updates, clean.object_updates)
        self.assertEqual([(u.active, u.gain) for u in clean.object_updates], [(True, 1.), (True, 1.)])
        self.assertEqual(first.pcm, splice.pcm)
        self.assertEqual(splice.pcm, clean.pcm)
        check_pcm(self, 2, 13, first.pcm)

    def test_splice_and_reset_require_independent_oamd(self):
        # The audio and presentation can restart, but this OAMD substream
        # requests reuse from the previous segment.
        previous = frame(2, 5, index=3)
        splice = frame(2, 0, index=3, oamd_independent=False)
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            self.assertEqual(reader.push(previous), (len(previous), None))
            for epoch, au, offset in ((0, 1, len(previous)), (1, 0, 0)):
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(splice)
                self.assertEqual(failed.exception.status_name, 'corrupt')
                d = failed.exception.diagnostic
                self.assertEqual((d['stage'], d['epoch'], d['access_unit'], d['byte']), ('oamd', epoch, au, offset))
                reader.reset()

    def test_presentation_and_update_clocks(self):
        # Reuse all three objects at explicit instants (one sample plus
        # a multiple of 32). AU 1 has a sample 1601, unlike AU 0.
        def reuse(*instants):
            fields = [(1, 1), (1, 1), (0, 2), (1, 1), (3, 2), (1, 5), (len(instants), 3)]
            for factor, ramp in instants:
                fields += [(factor, 6), (ramp, 2)]
            return bits(fields + [(0b0110, 4)] * (3 * len(instants)))

        metadata = (None, reuse((1, 1), (50, 0)), reuse(), reuse((5, 2)), reuse((2, 0), (6, 1)))
        units = [frame(3, i, index=3, independent=i == 0, dialnorm=92+i, oamd=md)[4:]
                 for i, md in enumerate(metadata)]
        with library.ac4_reader(direct_objects=True, bind_oamd=True, input_mode='access_unit') as reader:
            self.assertEqual(reader.push(units[0]), (len(units[0]), None))
            blocks = []
            for unit in units[1:]:
                used, block = reader.push(unit)
                self.assertEqual(used, len(unit))
                blocks.append(block)
            blocks.append(reader.finish())
            self.assertIs(reader.finish(), ooa.END)
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(units, preroll=2)), blocks[2:])

        edges = (0, 1601, 3203, 4804, 6406, 8008)
        times = (((0, 0),), ((33, 512), (1601, 0)), (), ((161, 1536),), ((65, 0), (193, 512)))
        for i, block in enumerate(blocks):
            self.assertEqual((block.access_unit, block.sequence_counter, block.independent), (i, i, i == 0))
            self.assertEqual((block.source_byte_offset, block.source_bytes), (sum(map(len, units[:i])), len(units[i])))
            self.assertEqual((block.input_dialnorm_dbfs, block.lookahead_access_units), (-(92 + i) / 4, 1))
            self.assertEqual((block.start_sample, block.frames), (edges[i], edges[i+1] - edges[i]))
            self.assertEqual((block.object_count, block.speakers), (3, ()))
            self.assertTrue(block.oamd_bound)
            self.assertEqual([(u.sample_offset, u.ramp_samples, u.signal_index) for u in block.object_updates],
                             [(offset, ramp, signal) for offset, ramp in times[i] for signal in range(3)])
            for u in block.object_updates:
                self.assertEqual((u.active, u.gain, u.priority), (True, 1., 1.))
                self.assertEqual((u.x, u.y, u.z), (7*u.signal_index / 62, .5, 0.))
        check_pcm(self, 3, 3, [x for block in blocks for x in block.pcm], units=len(units))

    def test_error_discards_pending_interval(self):
        first = frame(3, 0, index=3)
        short = frame(3, 1, index=3, audio=audio_data(3, 3)[:-1])
        changed = frame(2, 1, index=3)
        truncated = frame(3, 1, index=3, oamd=b'\xc8')
        with library.ac4_reader(direct_objects=True) as reader:
            # The OAMD payload is opaque when only PCM is requested.
            self.assertEqual([b.object_count for b in reader.decode([first + truncated])], [3, 3])
        errors = ((short, 'corrupt', 'base'), (changed, 'unsupported', 'base'), (truncated, 'corrupt', 'oamd'))
        for packet, status, stage in errors:
            with self.subTest(stage=stage, status=status), library.ac4_reader(
                    direct_objects=True, bind_oamd=True, epoch=42) as reader:
                self.assertEqual(reader.push(first), (len(first), None))
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(packet)
                self.assertEqual(failed.exception.status_name, status)
                d = failed.exception.diagnostic
                self.assertEqual((d['stage'], d['epoch'], d['access_unit'], d['byte']), (stage, 42, 1, len(first)))
                with self.assertRaises(ooa.Error) as retry:
                    reader.finish()
                self.assertEqual(retry.exception.diagnostic, d)
                reader.reset()
                recovered, = reader.decode([changed])
                self.assertEqual((recovered.epoch, recovered.start_sample, recovered.object_count), (43, 0, 2))
                self.assertEqual([u.signal_index for u in recovered.object_updates], [0, 1])


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])
