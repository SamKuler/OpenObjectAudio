# SPDX-License-Identifier: Apache-2.0
"""Self-authored AC-4 sync frames to loudspeaker PCM via the installed Python API."""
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
        with self.assertRaises(ValueError):
            list(render_objects(library, blocks, layout="binaural"))


if __name__ == "__main__":
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    from ooa.ac4_scene import render_objects
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])
