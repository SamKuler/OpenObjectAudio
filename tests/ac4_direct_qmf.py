# SPDX-License-Identifier: Apache-2.0
"""Direct SIMPLE objects on the same QMF timeline as adaptive A-JOC Core."""
import struct
import sys
import unittest

from ac4_adaptive_core import check_pcm, plane
from ac4_ajoc_cli import AjocFile, transform_length
import ac4_ajoc_wet_cli as qmf
from ac4_mp4 import bits, dsi_v1, movie
from ac4_objects_cli import dual_bed_reference, frame
from ac4_rate_cli import TICKS
from fixtures.ac4_adaptive import metadata, packet, position, timing


def tracks(count):
    # Part 2 pseudocode 14a. Five adaptive inputs put the final triple first.
    # In direct audio the five-channel element already carries that order.
    return (3, 4, 5, 1, 2) if count == 5 else range(1, count + 1)


def audio(count, seq, index):
    # Code the same spectra as the adaptive fixture using SIMPLE mono,
    # stereo, 3.0 and 5.0, with no stereo or multichannel coupling.
    n = transform_length(index)
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    header = {1: [(0, 2)], 2: [(0, 2), (1, 1)], 3: [(0, 1), (1, 1)], 5: [(0, 3), (3, 2)]}
    fields = header[count] + [transform, (2, 6)]
    if count == 2:
        fields += [(0, 2)]
    elif count >= 3:
        fields += [(9, 4), (0, 4 if count == 3 else 10)]
    for k in tracks(count):
        words = [(1, 1), (1, 1)]
        words[k//4] = ((14, 10, 12, 8, 14)[k-1], 5)
        scale = (112, 108, 116, 104, 100)[k-1] - 4*seq
        fields += [(1, 4), (1, 3 if n <= 512 else 5)] + words + [(scale, 8), (0, 1)]
    return bits(fields)


def direct(count, seq, index, rate=48000, properties=None):
    if properties is None:
        properties = metadata(count, False, seq, True)
    return frame(count, seq, index=index, rate=rate, independent=not seq,
                 audio=audio(count, seq, index), dialnorm=100,
                 oamd=bits([(1, 1), (1, 1), (0, 2)] + properties))


class DirectQmfCli(AjocFile):
    kind = 'ac4-objects-qmf'

    def test_distributed_dual_lfe_drain(self):
        from fixtures.ac4_direct import dual_bed

        flags = (False, True, False, True)
        raw = b''.join(dual_bed(i, index=12, distribute=flag) for i, flag in enumerate(flags))
        self.run_file(raw, '--assignment', 'declared', reject=True)
        report, pcm = self.run_file(raw, '--assignment', 'distributed', '--preroll', '1')
        self.assertEqual((report['lfe_signal_index'], report['lfe2_signal_index']), (0, 1))
        slots = [dict(kind='bed', speaker=r) for r in ('LFE', 'LFE2', 'L', 'R', 'C', 'Ls', 'Rs')]
        self.assertEqual(report['slot_ranges'], [
            dict(first_frame=400*i, frames=400, slots=slots, distribute_bed_channels=flag)
            for i, flag in enumerate(flags[1:])])
        self.assertEqual(pcm, dual_bed_reference(self.run_file, len(flags), 12)[400*28:])

    def test_declared_slots_across_delayed_splice(self):
        from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC, ISF_CONTINUE, assigned, bed_mask, isf_config

        # At 120 fps the prior two AUs are pending at the splice.
        groups = ((isf_config(0), ISF_CONTINUE), (bed_mask(9), BED_CONTINUE))
        raw = b''.join(assigned(i, (2, 2), g, index=12) for g in groups for i in range(2))
        dynamic = b''.join(assigned(i, (2, 2), (DYNAMIC, DYNAMIC), index=12) for i in range(2))
        self.run_file(raw, reject=True)
        report, pcm = self.run_file(raw, '--assignment', 'declared', '--preroll', '1')
        self.assertEqual(pcm, (self.run_file(dynamic)[1]*2)[400*16:])
        ring = [dict(kind='isf', format=0, ring=r, number=n)
                for r, n in (('M', 1), ('M', 2), ('M', 3), ('U', 1))]
        bed = [dict(kind='bed', speaker=s) for s in ('L', 'R', 'Ls', 'Rs')]
        self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=400, slots=ring),
                                                dict(first_frame=400, frames=800, slots=bed)])

    def test_distribution_through_lookahead_and_drain(self):
        from fixtures.ac4_direct import DYNAMIC_LFE, assigned, bed_code, updates

        # A 400-frame output block can remain pending for several input AUs.
        # Adjacent blocks in the final drain carry different flags.
        roles = (bed_code(0),)
        flags = (True, False, True, False)
        data = b''.join(assigned(i, (2,), roles, index=12,
                                 oamd=updates((2,), roles, i == 0, distribute=flag))
                        for i, flag in enumerate(flags))
        baseline = b''.join(assigned(i, (2,), roles, index=12) for i in range(len(flags)))
        _, expected = self.run_file(baseline, '--assignment', 'declared')
        report, pcm = self.run_file(data, '--assignment', 'distributed', '--preroll', '1')
        self.assertEqual(pcm, expected[400*8:])
        slots = [dict(kind='bed', speaker=s) for s in ('L', 'R')]
        self.assertEqual(report['slot_ranges'], [
            dict(first_frame=400*i, frames=400, slots=slots, distribute_bed_channels=flag)
            for i, flag in enumerate(flags[1:])])

        # An independent LFE precedes the dynamic signals but carries no distribution.
        dynamic = (DYNAMIC_LFE,)
        oamd = updates((2,), dynamic, True, distribute=True)
        report, _ = self.run_file(assigned(0, (2,), dynamic, oamd=oamd), '--assignment', 'distributed')
        self.assertEqual(report['lfe_signal_index'], 0)
        self.assertIs(report['slot_ranges'][0]['distribute_bed_channels'], False)

    def test_synthesis(self):
        for count, index in ((1, 13), (5, 11)):
            units = [direct(count, i, index) for i in range(3)]
            report, pcm = self.run_file(b''.join(units))
            stage = 'direct_qmf' if index == 13 else 'resampled_direct_qmf'
            self.assertEqual((report['profile'], report['stage'], report['objects'], report['channels']),
                             ('ac4_direct_objects_qmf', stage, count, count))
            expected = [plane(k, index, (0, 1, 2)) for k in tracks(count)]
            self.assertEqual(report['frames'], len(expected[0]))
            check_pcm(self, struct.unpack(f'<{len(pcm)//4}f', pcm), expected)

    def test_movie_across_last_au(self):
        units = [direct(5, i, 3) for i in range(5)]
        _, pcm = self.run_file(b''.join(units))
        self.assertEqual(self.run_file(b''.join(units), '--preroll', '2')[1], pcm[3203*20:])
        body = bits([(31, 5), (1, 3), (0, 23), (4, 3), (1, 8), (0, 4), (4, 4), (0, 5)])
        dsi = dsi_v1(3, presentations=[bytes([1, len(body)]) + body])
        start = 2**35
        data, _ = movie([p[4:] for p in units], [8008]*5, start=start, dsi=dsi,
                        edits=[(200, start+6390*5)], movie_scale=240000, edit_version=1,
                        sync=[True, False, False, False, False])
        _, cut = self.run_file(data, '--coded-stream', '1', '--timeline', 'movie')
        self.assertEqual(cut, pcm[6390*20:6430*20])


class DirectQmfHost(unittest.TestCase):
    def test_core_equivalence(self):
        for index, rate in [(13, 44100)] + [(i, 48000) for i in range(14)]:
            for count in (1, 2, 3, 5):
                with self.subTest(index=index, rate=rate, count=count):
                    self.compare_core(count, index, rate, range(5))

    def compare_core(self, count, index, rate, counters):
        units = [direct(count, i, index, rate) for i in counters]
        core = [packet(count, False, i, index=index, rate=rate) for i in counters]
        with library.ac4_reader(ajoc='adaptive_core', qin_order=count > 3) as reader:
            expected = list(reader.decode(core))
        with library.ac4_reader(direct_objects=True, direct_qmf=True, bind_oamd=True) as reader:
            raw = b''.join(units)
            blocks = list(reader.decode(raw[i:i+11] for i in range(0, len(raw), 11)))
        with library.ac4_reader(direct_objects=True, direct_qmf=True, input_mode='access_unit') as reader:
            unbound = list(reader.decode(p[4:] for p in units))
        self.assertEqual((len(expected), len(blocks), len(unbound)), (len(units),)*3)
        offset = 0
        for i, (ref, block, plain) in enumerate(zip(expected, blocks, unbound)):
            self.assertEqual((block.access_unit, block.source_byte_offset, block.source_bytes),
                             (i, offset, len(units[i])))
            offset += len(units[i])
            self.assertEqual((block.start_sample, block.frames, block.lookahead_access_units),
                             (ref.start_sample, ref.frames, ref.lookahead_access_units))
            self.assertEqual((block.object_count, block.lfe_first, block.speakers), (count, False, ()))
            self.assertTrue(block.oamd_bound)
            self.assertEqual(block.object_updates, ref.object_updates)
            self.assertEqual((plain.oamd_bound, plain.object_updates), (False, ()))
            self.assertEqual(block.pcm, ref.pcm)
            self.assertEqual(plain.pcm, ref.pcm)
        return blocks

    def test_fractional_splice(self):
        for index in (3, 8, 11):
            # The first two isolated AUs end before the three-AU preview at index 11.
            phases = (0, 1, 2, 1, 2)
            blocks = self.compare_core(5, index, 48000, (0, 0, 0, 1, 2))
            ticks = TICKS[index]
            self.assertEqual([b.frames for b in blocks], [(p+1)*ticks//5-p*ticks//5 for p in phases])

    def test_delayed_updates(self):
        # At sample 101 replace the gain and increment x by two grid steps.
        change = [(0, 5), (20, 6), (1, 2), (1, 3), (1, 1), (2, 3), (0, 6), (0, 1)]
        two = timing(5, (0, 0), (3, 1)) + position(10) + change
        units = [direct(1, i, 11, properties=md) for i, md in
                 enumerate((two, timing(0), timing(15, (12, 2)) + [(6, 4)]))]
        with library.ac4_reader(direct_objects=True, direct_qmf=True, bind_oamd=True) as reader:
            for unit in units:
                self.assertEqual(reader.push(unit), (len(unit), None))
            blocks = [reader.finish() for _ in units]
            self.assertIs(reader.finish(), ooa.END)
            reader.reset()
            flat = list(reader.decode(direct(1, i, 11) for i in range(3)))
        self.assertEqual([b.pcm for b in blocks], [b.pcm for b in flat])
        changes = [[(u.sample_offset, u.ramp_samples, round(u.x*62))
                    for u in b.object_updates] for b in blocks]
        self.assertEqual(changes, [[(5, 0, 10), (101, 512, 12)], [], [(399, 1536, 12)]])
        self.assertEqual(blocks[0].object_updates[0].gain, 1.)
        for block in (blocks[0], blocks[2]):
            self.assertAlmostEqual(block.object_updates[-1].gain, 10**(-6/20))


if __name__ == '__main__':
    if sys.argv[1] == 'cli':
        AjocFile.tool = sys.argv[2]
        qmf.QWIN, qmf.COEFFS = qmf.tables(sys.argv[3])
        unittest.main(argv=sys.argv[:1], defaultTest='DirectQmfCli')
    elif sys.argv[1] == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[2])
        sys.path.insert(0, sys.argv[3])
        import ooa
        library = ooa.Library(sys.argv[2])
        unittest.main(argv=sys.argv[:1], defaultTest='DirectQmfHost')
    else:
        sys.exit('Expected cli STREAMS AJOC_HEADER or host LIBRARY PYTHON_DIR')
