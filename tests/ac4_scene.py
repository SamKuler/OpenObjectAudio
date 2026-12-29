# SPDX-License-Identifier: Apache-2.0
"""Self-authored AC-4 sync frames to loudspeaker and headphone PCM via the installed Python API."""
from array import array
import math
import sys
import unittest

from ac4_mp4 import bits
from ac4_objects_cli import check_pcm, frame


# Room grid coordinates. A fourth field selects an explicit gain code.
LEFT = (0, 0, -15)
REAR_RIGHT = (62, 62, 0)
UP_LEFT = (0, 0, 15)
UP_REAR_RIGHT = (62, 62, 15)
CENTRE = (31, 0, 0, 20)  # -6 dB
SIDE = (0, 31, 0, 12)  # +3 dB


def metadata(*events, independent=True):
    """Explicit timing, followed by full positions in object-major order."""
    if not events:
        return bits([(0b010000, 6)])
    offset = events[0][0] % 32
    fields = [(0b0111, 4), (offset, 5), (len(events), 3)]
    for sample, duration, _ in events:
        fields += [(sample // 32, 6), (3, 2)]
        fields += [(31, 5)] if duration == 2048 else [(0, 1), (duration, 11)]
    for i in range(len(events[0][2])):
        for b, (_, _, points) in enumerate(events):
            point = points[i]
            if point is None:
                fields += [(0b10, 2)]  # Inactive.
                continue
            initial = independent and b == 0
            fields += [(0, 1 if initial else 2)]
            fields += [(1, 1)] if len(point) == 3 else [(0, 3), (point[3], 6)]
            if not initial:
                fields += [(0, 3)]  # New rendering data, absolute position.
            x, y, z = point[:3]
            fields += [(x, 6), (y, 6), (int(z > 0), 1), (abs(z), 4), (0b110, 3)]
    return bits(fields)


def decode(*packets):
    stream = b"".join(packets)
    with library.ac4_reader(direct_objects=True, bind_oamd=True, epoch=9) as reader:
        return list(reader.decode(stream[i:i+7] for i in range(0, len(stream), 7)))


class Ac4Scene(unittest.TestCase):
    def test_object_assignment_and_levels(self):
        packet = frame(5, 0, oamd=metadata((0, 0, (LEFT, REAR_RIGHT, UP_LEFT, CENTRE, SIDE))))
        block, = decode(packet)
        check_pcm(self, 5, 13, block.pcm)
        # Derive corner routes and equal-power midpoints directly in bus order.
        half = math.sqrt(.5)
        for layout, width, rear, top, side in (
                ("2.0", 2, 1, 0, {0: 1}),
                ("5.1", 6, 5, 0, {0: half, 4: half}),
                ("5.1.2", 8, 5, 6, {0: half, 4: half}),
                ("5.1.2-top-front", 8, 5, 6, {0: half, 4: half}),
                ("5.1.4", 10, 5, 6, {0: half, 4: half}),
                ("5.1.6", 12, 5, 6, {0: half, 4: half}),
                ("7.1", 8, 7, 0, {4: 1}),
                ("7.1.2", 10, 7, 8, {4: 1}),
                ("7.1.4", 12, 7, 8, {4: 1}),
                ("7.1.6", 14, 7, 8, {4: 1}),
                ("9.1", 10, 7, 0, {4: 1}),
                ("9.1.2", 12, 7, 10, {4: 1}),
                ("9.1.4", 14, 7, 10, {4: 1}),
                ("9.1.6", 16, 7, 10, {4: 1})):
            with self.subTest(layout=layout):
                rendered, = render_objects(library, [block], layout=layout)
                self.assertEqual((rendered.start_sample, rendered.sample_count, len(rendered.planes)),
                                 (0, block.frames, width))
                self.assertIsNone(rendered.native_profile)
                centre = {0: half, 1: half} if width == 2 else {2: 1}
                routes = ({0: 1}, {rear: 1}, {top: 1}, centre, side)
                levels = (1, 1, 1, 10**(-6/20), 10**(3/20))
                for channel, plane in enumerate(rendered.planes):
                    sends = [(j, r[channel]*levels[j]) for j, r in enumerate(routes) if channel in r]
                    for i, sample in enumerate(plane):
                        expected = sum(block.pcm[5*i+j]*scale for j, scale in sends)
                        self.assertAlmostEqual(sample, expected, delta=1e-8)

    def test_fractional_clock_and_interrupted_ramps(self):
        # The second AU's final sample starts a ramp that crosses the entire
        # third AU. Two successive changes interrupt it in the fourth AU.
        def dependent(*events):
            return metadata(*events, independent=False)

        updates = (metadata((95, 64, [LEFT])), dependent((1601, 2048, [UP_REAR_RIGHT])),
                   dependent(), dependent((64, 512, [CENTRE]), (256, 128, [REAR_RIGHT])),
                   dependent(), dependent((33, 32, [None])))
        blocks = decode(*(frame(1, i, index=3, independent=i == 0, oamd=md) for i, md in enumerate(updates)))
        outputs = list(render_objects(library, blocks, layout="5.1.4"))
        self.assertEqual([o.start_sample for o in outputs], [0, 1601, 3203, 4804, 6406, 8008])

        def transition(at, duration, sample):
            return min(1, max(0, (sample - at + 1) / (duration + 1)))

        for block, output in zip(blocks, outputs):
            self.assertEqual((block.frames, output.delay_samples, output.filter_tail),
                             (output.sample_count, 0, False))
            for i, source in enumerate(block.pcm):
                t = block.start_sample + i
                a = transition(95, 64, t)
                b = transition(3202, 2048, min(t, 4867))
                c = transition(4868, 512, min(t, 5059))
                d = transition(5060, 128, t)
                mute = transition(8041, 32, t)
                gains = {0: a*(1-b)*(1-c)*(1-d), 9: b*(1-c)*(1-d),
                         2: 10**(-6/20)*c*(1-d), 5: d*(1-mute)}
                for ch, plane in enumerate(output.planes):
                    self.assertAlmostEqual(plane[i], source*gains.get(ch, 0), delta=2e-9,
                                           msg=f"sample {t}, channel {ch}")

        # Entering midstream without the earlier OAMD cannot infer a position.
        gap, resumed = render_objects(library, blocks[2:4], layout="5.1.4")
        self.assertTrue(all(not any(p) for p in gap.planes))
        self.assertTrue(all(not any(p[:64]) for p in resumed.planes))
        self.assertTrue(any(resumed.planes[2][64:]))

    def test_continuous_interruptions(self):
        # 120 fps, 400 samples per AU. Each maximum-length ramp is cut
        # short by the next of 280 distinct positions, seven per AU.
        packets, vectors = [], {}
        for seq in range(40):
            events = []
            for j in range(7):
                k = 7*seq + j
                x, y, z = (17*k) % 63, (5*k) % 61, (7*k) % 16
                events.append((32*j, 2048, [(x, y, z)]))
                # Independent equal-power splits for the rows of 5.1.4.
                lr = math.pi * x / 124
                left, right = math.cos(lr), math.sin(lr)
                front, rear = math.cos(math.pi*y/124), math.sin(math.pi*y/124)
                low, high = math.cos(math.pi*z/30), math.sin(math.pi*z/30)
                side = math.sin(math.pi * abs(x-31) / 62)
                centre = math.cos(math.pi * abs(x-31) / 62)
                vectors[400*seq + 32*j] = (
                    low*front*side if x < 31 else 0, low*front*side if x > 31 else 0,
                    low*front*centre, 0, low*rear*left, low*rear*right,
                    high*front*left, high*front*right, high*rear*left, high*rear*right)
            packets.append(frame(1, seq, index=12, oamd=metadata(*events)))
        blocks = decode(*packets)
        outputs = list(render_objects(library, blocks, layout="5.1.4"))
        self.assertEqual(sum(o.sample_count for o in outputs), 16000)
        gains = [0.] * 10
        for block, output in zip(blocks, outputs):
            for i, sample in enumerate(block.pcm):
                t = block.start_sample + i
                if t in vectors:
                    target, end = vectors[t], t + 2048
                for ch, final in enumerate(target):
                    gains[ch] += (final - gains[ch]) / (end - t + 1)
                    self.assertAlmostEqual(output.planes[ch][i], gains[ch]*sample, delta=3e-9)

    def test_splice_and_wrap(self):
        first = frame(1, 1020, rate=44100, oamd=metadata((0, 0, [LEFT])))
        current = metadata((128, 0, [REAR_RIGHT]))
        blocks = decode(first, frame(1, 1, rate=44100, oamd=current), frame(1, 0, rate=44100, oamd=current))
        _, wrap, splice = render_objects(library, blocks, layout="2.0")
        self.assertEqual(wrap.planes[0][:128], blocks[1].pcm[:128])
        self.assertTrue(all(not any(p[:128]) for p in splice.planes))
        for block, output in zip(blocks[1:], (wrap, splice)):
            self.assertFalse(any(output.planes[0][128:]))
            self.assertEqual(output.planes[1][128:], block.pcm[128:])

    def test_adaptive_ajoc_half_frame_advance(self):
        if not library.capabilities().get("ac4_ajoc_adaptive"):
            self.skipTest("requires adaptive A-JOC")
        from fixtures.ac4_adaptive import packet, timing

        # Pan the first reconstructed row hard left or right. The second
        # is inactive. Each sequence zero starts a fresh 1536-sample ramp.
        def unit(seq, offset, x):
            fields = timing(offset % 32, (offset // 32, 0 if seq else 2))
            fields += [(0, 2), (1, 1), (0, 3)] if seq else [(1, 2)]
            fields += [(x, 6), (0, 6), (0, 5), (3, 2), (0, 1), (2, 2)]
            return packet(1, False, seq, index=13, umx=fields)

        packets = [unit(0, 0, 0), unit(1, 0, 62), unit(2, 1023, 0),
                   unit(3, 1024, 62), unit(4, 2047, 0), unit(0, 0, 62)]
        with library.ac4_reader(ajoc="adaptive") as reader:
            blocks = list(reader.decode(packets))
        sources = [b.pcm[:] for b in blocks]
        self.assertTrue(all(any(pcm[::2]) for pcm in sources))
        for advance in (0, 1024):
            options = {"oamd_advance_samples": advance} if advance else {}
            outputs = list(render_objects(library, iter(blocks), layout="2.0", **options))
            self.assertEqual([(o.start_sample, o.sample_count) for o in outputs],
                             [(i * 2048, 2048) for i in range(6)])
            for i, (source, out) in enumerate(zip(sources, outputs)):
                for j, value in enumerate(source[::2]):
                    # Evaluate the authored trajectory at the advanced time
                    # within this segment, keeping the original PCM sample.
                    t = (0 if i == 5 else i * 2048) + j + advance
                    side = int(i == 5 or 2048 <= t < 5119 or 7168 <= t < 10239)
                    self.assertAlmostEqual(out.planes[side][j], value * min(1, (t + 1) / 1537), delta=1e-9)
                    self.assertEqual(out.planes[1 - side][j], 0)
        self.assertEqual([b.pcm for b in blocks], sources)

    def test_single_program_id_after_splice(self):
        before = [frame(1, seq, presentation_id=0, independent=seq == 100) for seq in (100, 101)]
        after = [frame(1, seq, presentation_id=1, independent=seq == 0) for seq in (0, 1)]
        original = list(render_objects(library, decode(*after), layout="2.0"))
        spliced = list(render_objects(library, decode(*before, *after), layout="2.0"))
        self.assertEqual([b.start_sample for b in spliced], [0, 2048, 4096, 6144])
        self.assertEqual([b.planes for b in spliced[2:]], [b.planes for b in original])

    def test_assigned_bed_and_points(self):
        caps = library.capabilities()
        if not (caps.get('ac4_ajoc_slots') and caps['oamd_render']):
            self.skipTest('requires adaptive Core assignments and native bed rendering')
        from fixtures.ac4_adaptive import assigned_packet, bed_code, timing

        # LFE, L (-6 dB), R (inactive), C, Ls, Rs, Tsl, Tsr and a point
        # in the right front corner. The side pair matches only U±090.
        fields = timing(9, (0, 1)) + [(2, 3), (0, 4), (20, 6), (0, 1), (2, 2)] + [(2, 3)]*5
        fields += [(1, 2), (62, 6), (0, 6), (0, 5), (3, 2), (0, 1)]
        units = [assigned_packet(8, True, i, bed_code(3), 7, dmx=md)
                 for i, md in enumerate((fields, timing(0)))]
        with library.ac4_reader(ajoc='adaptive_core', qin_order=True, bind_slots=True) as reader:
            blocks = list(reader.decode(units))
        for layout, height in (('5.1.2', 1), ('5.1.2-top-front', math.sqrt(.5))):
            outputs = list(render_objects(library, blocks, layout=layout))
            self.assertEqual(len(outputs), 2)
            for b, out in zip(blocks, outputs):
                for ch, source in enumerate((1, 8, 3, 0, 4, 5, 6, 7)):
                    level = {0: 10**(-6/20), 6: height, 7: height}.get(ch, 1)
                    for i, value in enumerate(b.pcm[source::9]):
                        phase = min(1, max(0, (b.start_sample+i-8)/513))
                        self.assertAlmostEqual(out.planes[ch][i], level * value * phase, delta=2e-8)

    def test_assigned_splice_during_lookahead(self):
        caps = library.capabilities()
        if not (caps.get('ac4_ajoc_slots') and caps['oamd_render']):
            self.skipTest('requires adaptive Core assignments and native bed rendering')
        from fixtures.ac4_adaptive import assigned_packet, bed_list, timing

        # The three-AU QMF queue still holds both L/R blocks when R/C
        # arrives. The old gain ramps must end at the splice.
        units = [assigned_packet(2, False, i, bed_list(2, *roles), 2, index=12,
                                 dmx=timing(23, (0, 1)) + [(2, 3)]*2 if i == 0 else timing(0))
                 for roles in ((0, 1), (1, 2)) for i in range(2)]
        with library.ac4_reader(ajoc='adaptive_core', bind_slots=True) as reader:
            blocks = list(reader.decode(units))
        self.assertEqual([[s.bed_role for s in b.slots] for b in blocks], [[0, 1]]*2 + [[1, 2]]*2)
        outputs = list(render_objects(library, blocks, layout='5.1', oamd_advance_samples=17))
        self.assertEqual(len(outputs), 4)
        for i, (block, out) in enumerate(zip(blocks, outputs)):
            self.assertEqual(out.start_sample, 400*i)
            for ch, plane in enumerate(out.planes):
                source = ch - i//2
                if source not in (0, 1):
                    self.assertFalse(any(plane))
                    continue
                for t, sample in enumerate(block.pcm[source::2]):
                    phase = min(1, max(0, (400*(i%2)+t-5)/513))
                    self.assertAlmostEqual(plane[t], sample*phase, delta=2e-8)

    def test_full_bed_and_wet_row_at_splice(self):
        caps = library.capabilities()
        if not (caps.get('ac4_ajoc_slots') and caps['oamd_render']):
            self.skipTest('requires A-JOC assignments and native bed rendering')
        from fixtures.ac4_adaptive import assigned_full, bed_list, timing

        # Maximum Full width. Route the dedicated LFE, the second bed row
        # at -6 dB and the final wet-only row at the top front left.
        fields = timing(13, (1, 1)) + [(2, 3), (2, 2), (0, 4), (20, 6), (0, 1)] + [(2, 2)]*14
        fields += [(1, 2), (0, 6), (0, 6), (31, 5), (3, 2), (0, 1)]
        units = [assigned_full(17, True, i, bed_list(17, 0, role), 2, wet=True,
                               umx=fields if i == 0 else timing(0))
                 for role in (2, 4) for i in range(2)]
        with library.ac4_reader(ajoc='adaptive', bind_slots=True) as reader:
            blocks = list(reader.decode(units))
        outputs = list(render_objects(library, blocks, layout='5.1.4'))
        self.assertEqual(len(outputs), 4)
        for i, (b, out) in enumerate(zip(blocks, outputs)):
            routes = {3: (0, 1), (2 if i < 2 else 4): (2, 10**(-6/20)), 6: (17, 1)}
            for ch, plane in enumerate(out.planes):
                if ch not in routes:
                    self.assertFalse(any(plane))
                    continue
                source, gain = routes[ch]
                self.assertTrue(any(plane))
                for t, x in enumerate(b.pcm[source::18]):
                    phase = min(1, max(0, (2048*(i%2)+t-44)/513))
                    self.assertAlmostEqual(plane[t], gain*x*phase, delta=2e-8)

    def test_wide_isf_zenith_render(self):
        caps = library.capability_report()
        if not (caps.get("ac4_ajoc_wide_objects") and caps["features"]["isf"]):
            self.skipTest("requires wide A-JOC and ISF matrices")
        from fixtures.ac4_wide import full

        # Only Z1 and the dedicated LFE are active. TS 103 190-2 A.2.1
        # sends Z1 equally to the four upper speakers in a 5.1.4 room.
        units = [full(i, mode="wet", index=12, zenith_only=True) for i in range(3)]
        with library.ac4_reader(ajoc="wet", bind_slots=True, wide_objects=True) as reader:
            blocks = list(reader.decode(units))
        outputs = list(render_objects(library, blocks, layout="5.1.4"))
        self.assertEqual(len(outputs), 3)
        for b, out in zip(blocks, outputs):
            self.assertEqual((b.channels, b.frames, out.start_sample), (31, 400, b.start_sample))
            self.assertTrue(any(out.planes[3]) and any(out.planes[6]))
            for t, (lfe, zenith) in enumerate(zip(b.pcm[::31], b.pcm[30::31])):
                phase = min(1, max(0, (b.start_sample+t-6)/513))
                expected = (0, 0, 0, lfe, 0, 0) + (.375159*zenith,) * 4
                for plane, gain in zip(out.planes, expected):
                    self.assertAlmostEqual(plane[t], phase*gain, delta=2e-8)

    def test_signed_isf_and_points(self):
        caps = library.capabilities()
        if not caps.get('ac4_ajoc_slots'):
            self.skipTest('requires A-JOC assignments')
        from fixtures.ac4_adaptive import assigned_full, assigned_packet, isf_config, timing

        # SR3100, dedicated LFE and a dynamic front-right signal.
        fields = timing(7, (0, 1)) + [(2, 3)]*5
        fields += [(1, 2), (62, 6), (0, 6), (0, 5), (3, 2), (0, 1)]
        for mode in ('adaptive_core', 'wet', 'adaptive'):
            core = mode == 'adaptive_core'
            unit = (assigned_packet(5, True, 0, isf_config(0), 4, dmx=fields) if core else
                    assigned_full(5, True, 0, isf_config(0), 4, mode=mode, umx=fields))
            with self.subTest(mode=mode):
                with library.ac4_reader(ajoc=mode, bind_slots=True, qin_order=core) as reader:
                    block, = reader.decode([unit])
                self.check_signed_rows(block, caps['isf'])

    def test_split_direct_isf(self):
        caps = library.capabilities()
        if not caps.get('ac4_direct_slots'):
            self.skipTest('requires direct assignments')
        from fixtures.ac4_adaptive import timing
        from fixtures.ac4_direct import DYNAMIC_LFE, ISF_CONTINUE, assigned, isf_config

        # M1 M2 | M3 U1 | LFE point. Move LFE ahead of both ISF fragments.
        fields = [(0b1100, 4)] + timing(7, (0, 1)) + [(2, 3)]*5
        fields += [(1, 2), (62, 6), (0, 6), (0, 5), (3, 2), (0, 1)]
        unit = assigned(0, (2, 2, 1), (isf_config(0), ISF_CONTINUE, DYNAMIC_LFE), oamd=bits(fields))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True) as reader:
            block, = reader.decode([unit])
        self.check_signed_rows(block, caps['isf'])

    def test_direct_dual_lfe_projection(self):
        if not (hasattr(library, 'can_decode_ac4_direct_dual_lfe') and library.can_decode_ac4_direct_dual_lfe()
                and library.feature_support('oamd_render')):
            self.skipTest('requires dual-LFE direct beds and native routing')
        from fixtures.ac4_direct import dual_bed

        # The single low-frequency bus receives the two bed signals with
        # their own gains. The other 17 signals contribute only to speakers.
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True,
                                direct_lfe=True, direct_dual_lfe=True) as reader:
            block, = reader.decode([dual_bed(0, extra=(5, 5, 2))])
        output, = render_objects(library, [block], layout='5.1')
        low = output.planes[3]
        self.assertTrue(any(low))
        for i, (a, b) in enumerate(zip(block.pcm[::19], block.pcm[1::19])):
            phase = min(1, max(0, (i-6)/513))
            self.assertAlmostEqual(low[i], phase * (a * 10**(-4/20) + b * 10**(-7/20)), delta=2e-8)

    def test_direct_points_around_bed(self):
        caps = library.capabilities()
        if not (caps.get('ac4_direct_slots') and caps['oamd_render']):
            self.skipTest('requires direct assignments and native bed rendering')
        from fixtures.ac4_adaptive import timing
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE, assigned, bed_code

        # OAMD order is rear-right point, L (-6 dB), R, LFE, upper-left
        # point. The second AU carries no update for any of the signals.
        fields = timing(9, (0, 1)) + [(1, 2), (62, 6), (62, 6), (0, 5), (3, 2), (0, 1)]
        fields += [(0, 4), (20, 6), (0, 1), (2, 3), (2, 3)]
        fields += [(1, 2), (0, 6), (0, 6), (31, 5), (3, 2), (0, 1)]
        units = [assigned(i, (1, 2, 1), (DYNAMIC, bed_code(0), DYNAMIC_LFE), slots=(4, 2, 3),
                          oamd=bits([(0b1100, 4)] + md)) for i, md in enumerate((fields, timing(0)))]
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True,
                                direct_qmf=caps['ac4_direct_qmf']) as reader:
            blocks = list(reader.decode(units))
        outputs = list(render_objects(library, blocks, layout='5.1.4'))
        self.assertEqual(len(outputs), 2)
        for b, out in zip(blocks, outputs):
            for ch, plane in enumerate(out.planes):
                source = {0: 2, 1: 3, 3: 0, 5: 1, 6: 4}.get(ch)
                if source is None:
                    self.assertFalse(any(plane))
                    continue
                level = 10**(-6/20) if ch == 0 else 1
                self.assertTrue(any(plane))
                for t, x in enumerate(b.pcm[source::5]):
                    phase = min(1, max(0, (b.start_sample+t-8)/513))
                    self.assertAlmostEqual(plane[t], level*x*phase, delta=2e-8)

    def test_balance_keeps_bed_isf_and_lfe_stationary(self):
        caps = library.capabilities()
        if not (caps.get('ac4_direct_slots') and caps['oamd_render'] and caps['isf']):
            self.skipTest('requires assigned direct objects and ISF')
        from ac4_precision import point
        from fixtures.ac4_adaptive import layout_trim, timing
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE, ISF_CONTINUE, assigned, bed_code, isf_config

        # The two points bracket L/R and a split SR3100. The first
        # substream also carries a dedicated low-frequency signal.
        roles = (DYNAMIC_LFE, bed_code(0), isf_config(0), ISF_CONTINUE, DYNAMIC)
        fields = timing(0, (0, 0)) + [(2, 3)] + point(0, 0, 0) + [(2, 3)]*6 + point(62, 62, 15)
        controls = [(1, 1)] + layout_trim([(None, 8, 14, -16, 16)]*9)
        outputs = []
        for header in ([(0, 1)], controls):
            unit = assigned(0, (1, 2, 2, 2, 1), roles, oamd=bits(header + fields))
            with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True) as reader:
                block, = reader.decode([unit])
            audio, = render_objects(library, [block], layout='5.1.4')
            outputs.append((block, audio))
        (plain, before), (moved, after) = outputs
        self.assertEqual((moved.pcm, moved.slots), (plain.pcm, plain.slots))
        self.assertTrue(all(any(plain.pcm[i::9]) for i in range(9)))
        for t, (left, right) in enumerate(zip(plain.pcm[1::9], plain.pcm[8::9])):
            delta = {0: -left, 4: left*10**(-6/20), 7: right*10**(-15/20), 9: -right}
            for ch in range(10):
                self.assertAlmostEqual(after.planes[ch][t] - before.planes[ch][t], delta.get(ch, 0), delta=2e-8)

    def test_distributed_bed_presets(self):
        caps = library.capabilities()
        if not (caps.get('ac4_distributed_beds') and caps['oamd_render']):
            self.skipTest('requires distributed beds and native bed rendering')
        from ac4_precision import point
        from fixtures.ac4_adaptive import assigned_full, bed_list, timing
        from fixtures.ac4_direct import DYNAMIC, assigned, bed_mask

        # C (-6 dB), LFE and Tsl in direct bed order. A-JOC puts its
        # separate LFE first and uses a wet-only row for the point at R.
        def unit(seq, distribute, direct):
            common = [(1, 1), (distribute, 1), (0, 1)]
            centre, lfe = [(0, 4), (20, 6), (0, 1)], [(2, 3)]
            signals = (centre + lfe if direct else lfe + centre) + [(2, 3)] + point(62, 0, 0)
            fields = timing(9, (0, 1)) + signals if not seq else timing(0)
            if direct:
                lanes = (bed_mask(0x40c, standard=False), DYNAMIC)
                return assigned(seq, (2, 1), lanes, oamd=bits([(1, 1)] + common + fields),
                                bed_lfe_lane=0, slots=(3, 2), index=12)
            return assigned_full(3, True, seq, bed_list(3, 2, 10), wet=True, umx=fields, common=common, index=12)

        # Alternate flags through lookahead and drain, including AUs
        # without updates. The original 512-sample ramp crosses AU 1.
        flags = (True, False, True, False, True)
        for direct, feature in ((True, 'ac4_direct_slots'), (False, 'ac4_ajoc_slots')):
            if not caps.get(feature):
                continue
            options = (dict(direct_objects=True, bind_oamd=True, direct_lfe=True) if direct else dict(ajoc='adaptive'))
            units = [unit(i, flag, direct) for i, flag in enumerate(flags)]
            with library.ac4_reader(**options, bind_slots=True) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(units[0])
                self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['stage']),
                                 ('unsupported', 'oamd'))
                reader.reset()
                plain = list(reader.decode(unit(i, False, direct) for i in range(len(flags))))
            with library.ac4_reader(**options, bind_slots=True, allow_distributed_beds=True) as reader:
                blocks = list(reader.decode(units))
            self.assertEqual([(b.start_sample, b.frames, b.distribute_bed_channels) for b in blocks],
                             [(400*i, 400, flag) for i, flag in enumerate(flags)])
            self.assertEqual([s.bed_role for s in blocks[0].slots[:3]], [3, 2, 10])
            self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for b in blocks for u in b.object_updates],
                             [(i, 9, 512) for i in range(4)])
            self.assertEqual(len(plain), len(blocks))
            for b, ref in zip(blocks, plain):
                self.assertEqual((b.slots, b.object_updates, b.pcm.tobytes()),
                                 (ref.slots, ref.object_updates, ref.pcm.tobytes()))
                self.assertTrue(all(any(b.pcm[ch::4]) for ch in range(4)))

            # S448 table 6, configurations 0 and 5. Each speaker label
            # has a single member. C folds to L/R and Tsl to Tfl/Tbl.
            m, g = math.sqrt(.5), 10**(-6/20)
            for layout in ('2.0', '5.1.4'):
                out = list(render_objects(library, blocks, layout=layout))
                self.assertEqual(out, list(render_objects(library, plain, layout=layout)))
                self.assertEqual(len(out), len(blocks))
                for b, rendered in zip(blocks, out):
                    self.assertEqual((rendered.start_sample, rendered.sample_count, len(rendered.planes)),
                                     (b.start_sample, b.frames, 2 if layout == '2.0' else 10))
                    for i, (lfe, c, top, right) in enumerate(zip(*(b.pcm[ch::4] for ch in range(4)))):
                        phase = min(1, max(0, (b.start_sample+i-8)/513))
                        row = ((g*m*c + .5*top, g*m*c + right) if layout == '2.0' else
                               (0, right, g*c, lfe, 0, 0, m*top, 0, m*top, 0))
                        for plane, value in zip(rendered.planes, row):
                            self.assertAlmostEqual(plane[i], phase*value, delta=2e-8)

                self.check_bed_arrays(blocks, layout)

    def check_bed_arrays(self, blocks, layout):
        # Register in reverse order. Each role's members must remain in
        # preset order across flag changes and the decoder's final drain.
        stereo = layout == '2.0'
        names = (('front_left', 'front_right') if stereo else
                 ('front_left', 'front_right', 'centre', 'lfe', 'surround_left', 'surround_right',
                  'top_front_left', 'top_front_right', 'top_rear_left', 'top_rear_right'))
        a, b = ('front_left', 'front_right') if stereo else ('centre', 'top_front_left')
        calibration = {b: (.8, .6), a: (2/3, 1/3, 2/3)}
        members = tuple((name, 0) for name in names) + ((a, 1), (a, 2), (b, 1))
        options = dict(layout=layout, oamd_advance_samples=17)
        baseline = list(render_objects(library, blocks, **options))
        outputs = list(render_objects(library, blocks, bed_arrays=calibration, **options))
        self.assertEqual(len(outputs), len(blocks))
        for source, plain, out in zip(blocks, baseline, outputs):
            self.assertEqual((out.start_sample, out.sample_count, out.members, len(out.planes)),
                             (source.start_sample, source.frames, members, len(members)))
            if not source.distribute_bed_channels:
                self.assertEqual(out.planes[:len(names)], plain.planes)
                self.assertFalse(any(any(p) for p in out.planes[len(names):]))
                continue
            # Stereo R also carries a dynamic point. In 5.1.4 only the
            # front of Tsl's two equal-power destinations has an array.
            for ch, name in enumerate(names):
                if name not in calibration:
                    self.assertEqual(out.planes[ch], plain.planes[ch])
            for i, (lfe, centre, top, right) in enumerate(zip(*(source.pcm[ch::4] for ch in range(4)))):
                phase = min(1, (source.start_sample + i + 17 - 8) / 513)
                c = centre * 10**(-6/20)
                if stereo:
                    left, folded = c*math.sqrt(.5) + .5*top, c*math.sqrt(.5)
                    row = (left*2/3, .8*folded + right, left/3, left*2/3, .6*folded)
                else:
                    upper = math.sqrt(.5)*top
                    row = (0, right, c*2/3, lfe, 0, 0, .8*upper, 0, upper, 0, c/3, c*2/3, .6*upper)
                for plane, value in zip(out.planes, row):
                    self.assertAlmostEqual(plane[i], phase*value, delta=2e-8)

    def test_bed_arrays_keep_signed_isf_on_primary(self):
        caps = library.capabilities()
        if not (caps.get('ac4_distributed_beds') and caps['oamd_render'] and caps['isf']):
            self.skipTest('requires distributed beds and ISF')
        from dataclasses import replace
        from fixtures.ac4_direct import ISF_CONTINUE, assigned, bed_code, isf_config, updates

        # Two bed channels, then an SR3100 assignment split across two lanes.
        counts, roles = (2, 2, 2), (bed_code(0), isf_config(0), ISF_CONTINUE)
        unit = assigned(0, counts, roles, oamd=updates(counts, roles, True, distribute=True))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True,
                                allow_distributed_beds=True) as reader:
            block, = reader.decode([unit])
        isolated = block.pcm[:]
        for i in range(block.frames):
            isolated[6*i] = isolated[6*i+1] = 0
        isf, = render_objects(library, [replace(block, pcm=isolated)], layout='2.0')
        arrays = {'front_left': (0, 1), 'front_right': (0, 1)}
        out, = render_objects(library, [block], layout='2.0', bed_arrays=arrays)
        self.assertEqual(out.planes[:2], isf.planes)
        self.assertTrue(all(any(plane) for plane in out.planes))
        for ch, level in enumerate((10**(-6/20), 1)):
            for t, x in enumerate(block.pcm[ch::6]):
                phase = min(1, max(0, (t-6)/513))
                self.assertAlmostEqual(out.planes[2+ch][t], x*level*phase, delta=2e-8)

    def test_bed_array_configuration(self):
        block, = decode(frame(1, 0, oamd=metadata((0, 0, [LEFT]))))
        for name, weights in (('lfe', (.8, .6)), ('rear_left', (.8, .6)), ('front_left', (1,)),
                              ('front_left', (1, 1)), ('front_left', (-.8, .6)), ('front_left', (math.nan, 1))):
            with self.subTest(name=name, weights=weights), self.assertRaises(ValueError):
                next(render_objects(library, [block], layout='5.1', bed_arrays={name: weights}))

    def test_bed_array_float32_limits(self):
        caps = library.capabilities()
        if not (caps.get('ac4_distributed_beds') and caps.get('ac4_direct_slots') and caps['oamd_render']):
            self.skipTest('requires distributed direct beds and native routing')
        from ac4_precision import point
        from fixtures.ac4_adaptive import timing
        from fixtures.ac4_direct import DYNAMIC, assigned, bed_code

        # Distributed L/R at unity and a point on R. Edit the owned PCM
        # after the ramp so each native bus is finite before array mixing.
        md = [(0b1110, 4)] + timing(7, (0, 1)) + [(2, 3)]*2 + point(62, 0, 0)
        unit = assigned(0, (2, 1), (bed_code(0), DYNAMIC), oamd=bits(md))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True,
                                allow_distributed_beds=True) as reader:
            block, = reader.decode([unit])

        def mix(bed, dynamic, weights):
            block.pcm[-2], block.pcm[-1] = bed, dynamic
            out, = render_objects(library, [block], layout='2.0', bed_arrays={'front_right': weights})
            return out

        # Opposite signs cancel without clipping either input.
        result = mix(2e38, -2e38, (.8, .6))
        self.assertAlmostEqual(result.planes[1][-1] / 2e38, -.2)
        self.assertAlmostEqual(result.planes[2][-1] / 2e38, .6)
        with self.assertRaises(OverflowError):
            mix(2e38, 2e38, (.8, .6))
        # The calibration tolerance admits a gain just above one.
        with self.assertRaises(OverflowError):
            mix(float.fromhex('0x1.fffffep127'), 0, (0, 1.0000005))

    def test_direct_fold_uses_same_bed_only(self):
        caps = library.capabilities()
        if not (caps.get('ac4_direct_slots') and caps['oamd_render']):
            self.skipTest('requires direct assignments and native bed rendering')
        from fixtures.ac4_direct import BED_CONTINUE, assigned, bed_mask

        # A rear pair only attenuates the matching bed's surround pair.
        together = assigned(0, (2, 2), (bed_mask(0x18), BED_CONTINUE))
        separate = assigned(0, (2, 2), (bed_mask(8), bed_mask(16)))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True) as reader:
            blocks = list(reader.decode([together, separate]))
        outputs = list(render_objects(library, blocks, layout='5.1'))
        self.assertEqual(len(outputs), 2)
        half = math.sqrt(.5)
        for i, (b, out) in enumerate(zip(blocks, outputs)):
            self.assertEqual([s.bed_instance for s in b.slots], [0, 0, i, i])
            self.assertFalse(any(any(p) for p in out.planes[:4]))
            for side, plane in enumerate(out.planes[4:]):
                level = (half if i == 0 else 1) * (10**(-6/20) if side == 0 else 1)
                for t, (surround, rear) in enumerate(zip(b.pcm[side::4], b.pcm[side+2::4])):
                    phase = min(1, max(0, (t-6)/513))
                    self.assertAlmostEqual(plane[t], (level*surround + half*rear)*phase, delta=2e-8)

    def check_signed_rows(self, block, has_isf):
        from array import array
        # A missing matrix must fail before delivering the dynamic signal.
        with self.assertRaises(ooa.Error) as failure:
            next(render_objects(library, [block], layout='9.1.6' if has_isf else '2.0'))
        self.assertEqual(failure.exception.status_name, 'unsupported')
        if not has_isf:
            return
        # Measure the static rows at full gain, then null the two
        # mirrored M2/M3 rows against twice the centre M1 row.
        probes = [float(i == j) for i in range(6) for j in range(6)] + [0, -2, 1, 1, 0, 0]
        block.pcm[600*6:607*6] = array('f', probes)
        out, = render_objects(library, [block], layout='2.0')
        left, right = (p[600:606] for p in out.planes)
        self.assertEqual((left[0], right[0], left[5], right[5]), (0, 0, 0, 1))
        self.assertGreater(left[2], 1)
        self.assertLess(left[3], 0)
        self.assertEqual(left[1:5], array('f', (right[1], right[3], right[2], right[4])))
        self.assertGreater(left[4], 0)
        for plane, row in zip(out.planes, (left, right)):
            self.assertAlmostEqual(plane[606], 0, delta=2e-7)
            for i, sample in enumerate(plane):
                expected = sum(g*x for g, x in zip(row, block.pcm[6*i:6*i+6]))
                self.assertAlmostEqual(sample, expected * min(1, max(0, (i-6)/513)), delta=2e-7)

    def test_live_program_buses(self):
        if not library.capabilities().get("ac4_playback"):
            self.skipTest("requires ABI 1.86 playback")
        from fixtures.ac4_presentations import objects
        from ooa.ac4_scene import render_playback

        direct = dict(direct_objects=True, bind_oamd=True)
        packets = [objects(i, independent=i == 0, order=(i % 2, 1-i % 2)) for i in range(6)]
        modes = {0: direct, 7: direct}
        selections = [0, 7, 7, 0, 7, 0]
        with library.ac4_playback(modes) as playback:
            intervals = []
            for packet, wanted in zip(packets, selections):
                playback.select(wanted)
                _, interval = playback.push(packet)
                intervals.append(interval)
        # Mixing before panning would carry the previous ID's gain ramps.
        with self.assertRaises(ValueError):
            list(render_objects(library, (i.selected[0] for i in intervals), layout="2.0"))
        for layout in ("2.0", "5.1", "5.1.2", "5.1.4"):
            decoded = {}
            for program in modes:
                with library.ac4_reader(presentation_id=program, **direct) as reader:
                    decoded[program] = list(render_objects(library, reader.decode(packets), layout=layout))
            self.assertNotEqual(decoded[0][1].planes, decoded[7][1].planes)
            wanted = [decoded[program][i] for i, program in enumerate(selections)]
            self.assertEqual(list(render_playback(library, intervals, layout=layout)), wanted)

    def test_advance_on_mixed_program_clocks(self):
        caps = library.capabilities()
        if not (caps.get('ac4_playback') and caps.get('ac4_ajoc_adaptive') and caps.get('ac4_hfr')):
            self.skipTest('requires fragmented adaptive A-JOC playback')
        from fixtures.ac4_adaptive import timing
        from fixtures.ac4_group_timing import group, packet
        from fixtures.ac4_presentation_hfr import IDS, INDEX, packets
        from ooa.ac4_scene import render_playback

        # ID 33 reconstructs one active row from a four-part A-JOC
        # frame. ID 1 carries four separate direct frames per interval.
        # Each entry is (offset, duration, side). Test each side of the
        # cut and restart both programs at a fractional-clock splice.
        segments = (((0, 1536, 0), (1023, 0, 1), (1024, 512, 0)),
                    ((0, 1536, 1), (1600, 0, 0)))
        advances = {33: 1024, 1: 97}
        units = []
        gains = {33: [], 1: []}
        phase = 0
        for section in segments:
            full, direct = [], []
            edges = [0]
            for seq in range(4 * len(section)):
                if seq:
                    phase = seq % 5
                edges.append(edges[-1] + (phase+1)*2002//5 - phase*2002//5)
                phase = (phase+1) % 5
            for seq, (offset, duration, side) in enumerate(section):
                schedule = timing(offset % 32, (offset // 32, (0, 512, 1536).index(duration)))
                basic = [(0, 2), (1, 1), (0, 3)] if seq else [(1, 2)]
                row = basic + [(side*62, 6), (0, 6), (0, 5), (6, 3)]
                full.append(packet(seq, [(1, 2)] + row + [(2, 2)]*2, dmx=[(0, 1)] + [(2, 2)]*2,
                                   index=3, oamd=group(schedule)))
            short = [(0, 1536, 1), (97, 512, 0), (399, 512, 1), (96, 0, 0)] * len(section)
            for seq, (offset, duration, side) in enumerate(short):
                md = metadata((offset, duration, [REAR_RIGHT if side else LEFT]), independent=not seq)
                direct.append(frame(1, seq, index=INDEX, independent=not seq, oamd=md))
            units += packets((full, direct), (4, 1))

            # Independently step the authored gains on the output
            # clock. Read the gain A samples ahead, keeping PCM at t.
            for identifier, stride, events in ((33, 4, section), (1, 1, short)):
                schedule = {edges[i*stride]+t: (d, s) for i, (t, d, s) in enumerate(events)}
                level = [0., 0.]
                remaining = 0
                for t in range(edges[-1] + advances[identifier]):
                    if t in schedule:
                        duration, target = schedule[t]
                        remaining = duration + 1
                    if remaining:
                        for i in range(2):
                            level[i] += ((target == i) - level[i]) / remaining
                        remaining -= 1
                    if t >= advances[identifier]:
                        gains[identifier].append(tuple(level))

        modes = {IDS[0]: dict(ajoc='adaptive', hfr=True), IDS[1]: dict(direct_objects=True, bind_oamd=True, hfr=True)}
        raw = b''.join(units)
        for choices in ((33, 1, 33, 33, 1), (1, 33, 1, 1, 33)):
            with library.ac4_playback(modes) as playback:
                decoded = playback.decode(raw[i:i+7] for i in range(0, len(raw), 7))
                intervals = []
                for wanted in choices:
                    playback.select(wanted)
                    intervals.append(next(decoded))
                self.assertIsNone(next(decoded, None))
            rendered = list(render_playback(library, intervals, layout='2.0', oamd_advance_samples=advances))
            selected = [b for interval in intervals for b in interval.selected]
            self.assertEqual(len(rendered), len(selected))
            self.assertEqual(sum(out.sample_count for out in rendered), len(gains[33]))
            for block, out in zip(selected, rendered):
                self.assertEqual((out.start_sample, out.sample_count), (block.start_sample, block.frames))
                values = block.pcm[::block.channels]
                self.assertTrue(any(values))
                for i, x in enumerate(values):
                    for ch, g in enumerate(gains[block.presentation_id][block.start_sample+i]):
                        self.assertAlmostEqual(out.planes[ch][i], x*g, delta=2e-8)

    def test_advance_and_live_selection(self):
        if not library.capabilities().get('ac4_playback'):
            self.skipTest('requires playback')
        from fixtures.ac4_presentation_hfr import IDS, INDEX, packets
        from ooa.ac4_scene import render_playback

        # Opposite hard pans change 80 samples into each 400/401-sample
        # frame. An 80-sample advance puts each change on the first sample.
        def units(right):
            for i in range(5):
                point = REAR_RIGHT if (i+right) % 2 else LEFT
                yield frame(1, i, index=INDEX, independent=i == 0,
                            oamd=metadata((80, 0, [point]), independent=i == 0))

        raw = b''.join(packets((units(0), units(1)), (1, 1)))
        modes = {key: dict(direct_objects=True, bind_oamd=True) for key in IDS}
        for setting, ahead in ((0, 0), ({1: 0}, 0), (80, 1), ({1: 80}, 1)):
            with self.subTest(advance=setting), library.ac4_playback(modes) as playback:
                seen = []

                def stream():
                    for interval in playback.decode([raw]):
                        seen.append(interval)
                        yield interval

                rendered = render_playback(library, stream(), layout='2.0', oamd_advance_samples=setting)
                for i in range(5):
                    out = next(rendered)
                    if i == 0:
                        playback.select(1)
                    self.assertEqual(len(seen), min(5, i+1+ahead))
                    program = 33 if i <= ahead else 1
                    self.assertEqual(seen[i].selected_id, program)
                    source, = seen[i].selected
                    advance = setting.get(program, 0) if isinstance(setting, dict) else setting
                    for j, x in enumerate(source.pcm):
                        k = i - (j < 80-advance)
                        right = (k + (program == 1)) % 2
                        for ch, plane in enumerate(out.planes):
                            self.assertEqual(plane[j], x if k >= 0 and ch == right else 0)
                self.assertIsNone(next(rendered, None))

        # End of input must release an isolated interval. Validate the
        # unselected program's bound against its own audio frames too.
        only, = render_playback(library, seen[:1], layout='2.0', oamd_advance_samples=400)
        self.assertEqual(only.planes[0], seen[0].selected[0].pcm)
        for bad, error in (({1: 401}, ValueError), ({33: -1}, ValueError), ({34: 10}, ValueError),
                           ({True: 0}, TypeError), ({1: 0.5}, TypeError), (True, TypeError)):
            with self.subTest(advance=bad), self.assertRaises(error):
                next(render_playback(library, seen, layout='2.0', oamd_advance_samples=bad))

    def test_select_while_rendering_the_final_interval(self):
        caps = library.capabilities()
        if not (caps.get('ac4_playback') and caps.get('ac4_ajoc_adaptive') and caps.get('ac4_hfr')):
            self.skipTest('requires fragmented adaptive A-JOC playback')
        from fixtures.ac4_presentation_hfr import packets, programs
        from ooa.ac4_scene import render_playback

        # A single common interval contains one A-JOC frame and four
        # direct frames. Even an advance on just the unselected bus
        # makes the reader reach END before the first output block.
        fractions = (4, 1)
        units = packets(programs(fractions), fractions)[:4]
        modes = {33: dict(ajoc='adaptive', hfr=True),
                 1: dict(direct_objects=True, bind_oamd=True, hfr=True)}
        with library.ac4_reader(presentation_id=1, **modes[1]) as reader:
            blocks = list(reader.decode(units))
        self.assertEqual([b.frames for b in blocks], [400, 400, 401, 400])
        for ajoc_advance, direct_advance in ((0, 0), (1601, 0), (0, 400)):
            advances = {33: ajoc_advance, 1: direct_advance}
            expected = list(render_objects(library, blocks, layout='2.0', oamd_advance_samples=direct_advance))
            with self.subTest(advances=advances), library.ac4_playback(modes) as playback:
                playback.select(1)
                audio = render_playback(library, playback.decode(units), layout='2.0', oamd_advance_samples=advances)
                first = next(audio)
                if ajoc_advance or direct_advance:
                    with self.assertRaises(ooa.Error) as failed:
                        playback.select(33)
                    self.assertEqual(failed.exception.status_name, 'invalid_state')
                else:
                    playback.select(33)
                self.assertEqual([first, *audio], expected)
                self.assertIs(playback.finish(), ooa.END)

    def test_advance_keeps_bed_distribution_on_the_pcm_clock(self):
        if not (library.capabilities().get('ac4_distributed_beds') and library.feature_support('oamd_render')
                and library.can_decode_ac4_direct_dual_lfe()):
            self.skipTest('requires distributed beds and dual LFE')
        from ac4_direct_substreams import group_and_pair
        from fixtures import ac4_direct as d
        from fixtures.ac4_adaptive import timing
        from ooa.ac4_scene import render_playback

        # Every bed member changes gain 16 samples into each AU.
        # Advancing by 48 moves the gain into the previous AU's last
        # 32 samples. The array enable flag stays on the PCM boundary.
        lanes = [(d.audio(1, 3, 13, True), 3, True), (d.audio(4, 2, 13, True, lfe2=True), 2, True)]
        roles = (d.bed_mask(0x20f), d.BED_CONTINUE)
        direct = dict(direct_objects=True, bind_oamd=True)
        bed = dict(direct, bind_slots=True, direct_lfe=True, direct_dual_lfe=True, allow_distributed_beds=True)
        intervals = []
        with library.ac4_playback({1: bed, 2: direct}) as playback:
            for i, selected in enumerate((1, 2, 1, 1)):
                playback.select(selected)
                fields = [(3, 2), (i % 2 == 0, 1), (0, 1)] + timing(16, (0, 0))
                for role in range(7):
                    fields += [(0, 4), (15+role+i, 6), (0, 1)]
                _, interval = playback.push(group_and_pair(i, True, (1, 2), lanes, bits(fields), roles))
                intervals.append(interval)
        output = list(render_playback(library, intervals, layout='5.1', bed_arrays={'front_left': (.8, .6)},
                                      oamd_advance_samples={1: 48}))
        self.assertEqual(len(output), 4)
        for i in (0, 2, 3):
            block, = intervals[i].selected
            main, extra = (.8, .6) if i % 2 == 0 else (1, 0)
            for t, (a, b, left) in enumerate(zip(block.pcm[::7], block.pcm[1::7], block.pcm[2::7])):
                level = 10**(-(1+min(i+(t >= 2016), 3))/20)
                self.assertAlmostEqual(output[i].planes[0][t], main * level * left, delta=2e-8)
                self.assertAlmostEqual(output[i].planes[6][t], extra * level * left, delta=2e-8)
                low = level * (a * 10**(-3/20) + b * 10**(-6/20))
                self.assertAlmostEqual(output[i].planes[3][t], low, delta=2e-8)

    def test_bed_arrays_across_fragmented_program_switches(self):
        caps = library.capabilities()
        if not (caps.get('ac4_distributed_beds') and caps['oamd_render'] and caps.get('ac4_playback')
                and caps.get('ac4_ajoc_slots') and caps.get('ac4_hfr')):
            self.skipTest('requires fragmented A-JOC playback with bed assignments')
        from ac4_group_timing import DMX_GROUP, UMX_DMX, UP, properties
        from fixtures.ac4_adaptive import bed_code, timing
        from fixtures.ac4_group_timing import packet
        from fixtures.ac4_hfr import _source
        from fixtures.ac4_presentations import multiplex
        from ooa.ac4_scene import render_playback

        # Shared Core audio. ID 0 starts a 1536-sample fade while ID 7
        # plays at full level. Reverse directory order between the two
        # slices of each AU, splitting both OAMD and the audio size field.
        def slices(seq, marked):
            schedule = timing(17, (1, 2)) if marked else timing(13, (0, 0))
            md = bits([(0, 1)] + (schedule if not seq else timing(0)))
            dmx = DMX_GROUP + ([(2, 3)]*2 if not seq else [])
            up = UMX_DMX + (properties(UP) if not seq else [])
            unit = packet(seq, up, dmx=dmx, dmx_assignment=bed_code(0), oamd=md, index=9, toc_distribute=marked)
            sync, compat, pres, meta, desc, audio, (p, m, a) = _source(unit, 9, dmx_assignment_bits=6)
            yield sync, compat, pres, meta, desc, audio, (p, m[:1], a[:1])
            yield 0, compat, 0, 0, desc, 0, (b'', m[1:], a[1:])

        chosen = (7, 0, 7, 0, 7)
        units = []
        for n in range(len(chosen)):
            for i, parts in enumerate(zip(slices(n, True), slices(n, False))):
                units.append(multiplex(2*n+i, 12, parts, fractions=(2, 2), order=(i, 1-i), shared_audio=True))
        raw = b''.join(units)
        mode = dict(ajoc='adaptive_core', hfr=True, bind_slots=True, allow_distributed_beds=True)
        with library.ac4_reader(presentation_id=0, **mode) as reader:
            sources = list(reader.decode([raw]))
        self.assertEqual(len(sources), len(chosen))
        weights = {'front_left': [.8, .6]}
        with library.ac4_playback({0: mode, 7: mode}) as playback:
            intervals = playback.decode(raw[i:i+7] for i in range(0, len(raw), 7))
            streamed = render_playback(library, intervals, layout='2.0', bed_arrays=weights)
            for program, source in zip(chosen, sources):
                playback.select(program)
                out = next(streamed)
                weights['front_left'][0] = 0  # The playing layout retains its initial calibration.
                self.assertEqual(out.members, (('front_left', 0), ('front_right', 0), ('front_left', 1)))
                self.assertEqual((out.start_sample, out.sample_count), (source.start_sample, 800))
                self.assertEqual(any(out.planes[2]), program == 0)
                for i, (left, right) in enumerate(zip(source.pcm[::2], source.pcm[1::2])):
                    t = source.start_sample + i
                    phase = min(1, max(0, (t-48)/1537)) if program == 0 else float(t >= 13)
                    row = (.8*left, right, .6*left) if program == 0 else (left, right, 0)
                    for plane, value in zip(out.planes, row):
                        self.assertAlmostEqual(plane[i], phase*value, delta=2e-8)
            self.assertIsNone(next(streamed, None))

    def test_live_mixed_clocks(self):
        caps = library.capabilities()
        if not caps.get("ac4_playback") or not caps.get("ac4_ajoc_adaptive"):
            self.skipTest("requires AC-4 playback with adaptive A-JOC")
        from fixtures.ac4_presentation_hfr import IDS, packets, programs
        from ooa.ac4_scene import render_playback
        modes = {IDS[0]: dict(ajoc="adaptive", hfr=True),
                 IDS[1]: dict(direct_objects=True, bind_oamd=True, hfr=True)}
        fractions = (4, 1)
        units = packets(programs(fractions), fractions)
        layout = "5.1.4"
        buses = {}
        for program, mode in modes.items():
            with library.ac4_reader(presentation_id=program, **mode) as reader:
                buses[program] = list(render_objects(library, reader.decode(units), layout=layout))

        with library.ac4_playback(modes) as playback:
            streamed = render_playback(library, playback.decode([b"".join(units)]), layout=layout)
            for i, expected in enumerate(buses[IDS[0]]):
                # Select the other bus immediately after receiving the first
                # block. The rest of this interval must stay on the same ID.
                reference = [expected] if i % 2 == 0 else buses[IDS[1]][4*i:4*i+4]
                self.assertEqual(next(streamed), reference[0])
                playback.select(IDS[1-i%2])
                for block in reference[1:]:
                    self.assertEqual(next(streamed), block)
            self.assertIsNone(next(streamed, None))

    def test_unbound_and_discontinuous_input(self):
        with library.ac4_reader(direct_objects=True) as reader:
            with self.assertRaises(ValueError):
                list(render_objects(library, reader.decode([frame(1, 0)]), layout="2.0"))
        blocks = decode(frame(1, 0), frame(1, 1), frame(1, 2))
        with self.assertRaises(ValueError):
            list(render_objects(library, blocks[::2], layout="2.0"))
        if not library.feature_support("scene_binaural"):
            with self.assertRaises(ooa.CapabilityError):
                next(render_objects(library, blocks, layout="binaural"))


class Ac4Headphones(unittest.TestCase):
    def setUp(self):
        if not library.capabilities()['scene_binaural']:
            self.skipTest("requires scene binaural rendering")

    def check_ears(self, blocks, feeds, *, filters="oar-direct", **options):
        # A single uninterrupted bed, routed by role instead of ADM
        # labels. Use a different partition from the AC-4 renderer.
        from ooa.scene import Element, SceneFrame
        with library.renderer("7.1.4", sample_rate=48000) as room:
            speakers = tuple(room.speakers[i] for i in feeds)
        ids = tuple(range(1, len(feeds) + 1))
        length = sum(b.frames for b in blocks)
        bed = Element(1, "direct_speakers", ids, speakers)
        scene = SceneFrame(0, 48000, 0, length, (0, length), ids, tuple(feeds.values()), (bed,))
        with library.renderer("binaural", sample_rate=48000, binaural_filters=filters,
                              binaural_block_samples=128) as reference:
            result, tail = reference.process(scene), reference.drain()
            expected = [(a+b)[127:127+length] for a, b in zip(result.planes, tail.planes)]
        output = list(render_objects(library, blocks, layout="binaural", binaural_filters=filters, **options))
        self.assertEqual([(b.start_sample, b.sample_count, b.codec_valid, b.delay_samples, b.filter_tail,
                           len(b.planes)) for b in output],
                         [(b.start_sample, b.frames, (0, b.frames), 0, False, 2) for b in blocks])
        for ch, target in enumerate(expected):
            actual = [s for b in output for s in b.planes[ch]]
            peak = max(map(abs, target))
            self.assertGreater(peak, 0)
            self.assertEqual(len(actual), len(target))
            self.assertLess(max(abs(a-b) for a, b in zip(actual, target)), 1e-5 * peak)

    def test_point_motion_and_delay(self):
        # Advance the second AU's move into the first. The ramp crosses
        # two boundaries on the non-integer 120000/1001 Hz clock.
        blocks = decode(frame(1, 0, index=11, oamd=metadata((0, 0, [LEFT]))),
                        frame(1, 1, index=11, oamd=metadata((23, 512, [UP_REAR_RIGHT]))),
                        frame(1, 2, index=11, independent=False, oamd=metadata()))
        self.assertEqual([b.frames for b in blocks], [400, 400, 401])
        left, top = array('f'), array('f')
        for b in blocks:
            for i, sample in enumerate(b.pcm):
                phase = min(1, max(0, (b.start_sample + i - (400+23-97) + 1) / 513))
                left.append((1-phase)*sample)
                top.append(phase*sample)
        for filters, size in (("oar-direct", 64), ("oar-ambient", 256), ("oar-reverberant", 401)):
            with self.subTest(filters=filters):
                self.check_ears(blocks, {0: left, 11: top}, filters=filters, binaural_block_samples=size,
                                oamd_advance_samples=97)

    def test_wrap_and_splice(self):
        blocks = decode(*(frame(1, i, oamd=metadata((0, 0, [LEFT]))) for i in (1020, 1, 0)))
        for b in blocks:
            b.pcm[:] = array('f', [0]) * b.frames
        # Only the wrap preserves the preceding pulse. At +30 degrees
        # the two oar-direct responses peak at taps 104 and 103. The
        # impulse lies one sample before the start of the next AU.
        blocks[0].pcm[-1] = blocks[1].pcm[-1] = 1
        _, wrapped, spliced = render_objects(library, blocks, layout="binaural", binaural_filters="oar-direct")
        left, right = (list(map(abs, p)) for p in wrapped.planes)
        self.assertGreater(max(right), 0)
        self.assertGreater(max(left), max(right))
        self.assertEqual((left.index(max(left)), right.index(max(right))), (103, 102))
        self.assertTrue(all(not any(p) for p in spliced.planes))

    def test_isf_and_low_frequency(self):
        if not (library.capability_report().get("ac4_ajoc_wide_objects") and library.capabilities()['isf']):
            self.skipTest("requires wide A-JOC and ISF matrices")
        from fixtures.ac4_wide import full
        units = [full(i, mode="wet", index=12, zenith_only=True) for i in range(3)]
        with library.ac4_reader(ajoc="wet", bind_slots=True, wide_objects=True, trim_layout="7.1.4") as reader:
            blocks = list(reader.decode(units))
        # The Z1 row in SR15951 to 7.0.4 has four equal coefficients.
        low, top = array('f'), array('f')
        for b in blocks:
            for t, (lfe, zenith) in enumerate(zip(b.pcm[::31], b.pcm[30::31])):
                phase = min(1, max(0, (b.start_sample+t-6)/513))
                low.append(phase*lfe)
                top.append(phase*.375159*zenith)
        self.assertTrue(any(low) and any(top))
        self.check_ears(blocks, {3: low, 8: top, 9: top, 10: top, 11: top})

    def test_independent_playback_histories(self):
        caps = library.capabilities()
        if not (caps.get("ac4_playback") and caps.get("ac4_ajoc_adaptive") and caps.get("ac4_hfr")):
            self.skipTest("requires fragmented adaptive A-JOC playback")
        from fixtures.ac4_presentation_hfr import packets, programs
        from ooa.ac4_scene import render_playback
        units = packets(programs((4, 1)), (4, 1))
        modes = {33: dict(ajoc="adaptive", hfr=True), 1: dict(direct_objects=True, bind_oamd=True, hfr=True)}

        def stream(playback, seen):
            for i, unit in enumerate(playback.decode(units)):
                seen.append(unit.selected_id)
                playback.select(1 if i % 2 == 0 else 33)
                yield unit

        for advances, filters in (({33: 0, 1: 0}, None), ({33: 1024, 1: 97}, "oar-reverberant")):
            options = dict(layout="binaural", binaural_filters=filters, binaural_block_samples=173)
            buses = {}
            for program, mode in modes.items():
                with library.ac4_reader(presentation_id=program, **mode) as reader:
                    buses[program] = list(render_objects(library, reader.decode(units), **options,
                                                         oamd_advance_samples=advances[program]))
            with library.ac4_playback(modes) as playback:
                seen = []
                output = render_playback(library, stream(playback, seen), **options,
                                         oamd_advance_samples=advances)
                first = next(output)
                self.assertEqual(seen, [33, 1, 33] if advances[33] else [33, 1])
                self.assertEqual([first, *output], [buses[33][0], *buses[1][4:8], buses[33][2], *buses[1][12:16]])

    def test_layout_and_clock_limits(self):
        blocks = decode(frame(1, 0, index=12))
        for opts in (dict(binaural_block_samples=402), dict(bed_arrays={"front_left": (.6, .8)})):
            with self.assertRaises(ValueError):
                next(render_objects(library, blocks, layout="binaural", **opts))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, trim_layout="2.0") as reader:
            with self.assertRaises(ValueError):
                next(render_objects(library, reader.decode([frame(1, 0)]), layout="binaural"))
        with self.assertRaises(ooa.Error) as caught:
            next(render_objects(library, decode(frame(1, 0, rate=44100)), layout="binaural"))
        self.assertEqual((caught.exception.operation, caught.exception.status_name),
                         ("renderer_create", "unsupported"))


if __name__ == "__main__":
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    from ooa.ac4_scene import render_objects
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])
