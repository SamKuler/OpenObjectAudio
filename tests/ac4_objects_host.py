# SPDX-License-Identifier: Apache-2.0
"""Direct AC-4 object signals through the Python host ABI."""
import sys
import unittest

from ac4_host import protected
from ac4_mp4 import bits
from ac4_objects_cli import audio_data, check_pcm, frame
from ac4_surround_cli import frame as channel_frame


class DirectObjectsHost(unittest.TestCase):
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
        # Static LFE and LFE2 bits cannot be substituted for b_lfe.
        for role in (3, 16):
            unit = assigned(0, (1,), (bed_mask(1 << role, standard=False),))
            with library.ac4_reader(**direct, direct_lfe=True, bind_slots=True) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(unit)
                self.assertEqual(failure.exception.status_name, 'unsupported')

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
