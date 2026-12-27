# SPDX-License-Identifier: Apache-2.0
"""Check MPEG-H mixed beds and point objects against direct cosine synthesis.

Run with the libooa path and the directory containing the ooa Python package.
"""
import sys
import unittest

from fixtures import mpegh_bed as bed, mpegh_oam as oam
from fixtures.mpegh_explicit import flexible
from fixtures.mpegh_fd import N, align
from mpegh_mp4 import SYNC, packet


# CICP 19 carries the rear pair before the side pair. The renderer puts sides first.
LAYOUTS = ((2, '2.0', range(2)), (6, '5.1', range(6)), (12, '7.1', range(8)),
           (16, '5.1.4', range(10)), (19, '7.1.4', (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11)))


def decode(cicp, count, **config_options):
    # The first AU holds X at L, Y at R. The second exchanges them
    # over 1024 samples while changing both gains and coded radii.
    targets = (((20, 0, 6, 32), (-20, 0, 0, 20)), ((-20, 0, 0, 8), (20, 0, 6, 32)))
    options = dict(bed_cicp=cicp, sequence='S' * count)
    config = oam.config(step=N, **options, **config_options)
    raw = [oam.au(i, align(oam.intra(points[:count])), **options) for i, points in enumerate(targets)]
    with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=config) as reader:
        first, second = reader.decode(raw)
    return first, second


def reference(dry, count, slots):
    for k, sample in enumerate(dry):
        x, y = sample[-2:]
        t = max(0, k + 1 - N) / N
        row = [sample[s] for s in slots]
        row[0] += (1-t)*x
        row[1] += t*x*10**(-12/20)
        if count == 2:
            row[0] += t*y
            row[1] += (1-t)*y*10**(-6/20)
        yield row


class MixedObjects(unittest.TestCase):
    def test_baseline_level_limits(self):
        from fixtures.mpegh_downmix import extensions
        from fixtures.mpegh_fd import bits
        # At each decoder limit, alternate speakers and move only the
        # first object across the second AU. Check every dry signal as
        # well as the combined samples, so a dropped pair cannot cancel.
        for profile, count in ((0x10, 5), (0x11, 9), (0x12, 16), (0x12, 24), (0x13, 28), (0x0e, 17)):
            ext = extensions((7, bits(b'\x00\x12'))) if profile == 0x0e else ''
            cfg = oam.config(sequence='S' * count, level=profile, step=N,
                             reference=13 if count == 24 else 2, extensions=ext)
            dry = oam.sce_reference(count)
            with self.subTest(profile=profile, count=count), \
                    library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader, \
                    library.renderer('2.0', sample_rate=48000) as renderer:
                a, b = reader.decode(oam.sce_objects(count))
                for i, block in enumerate((a, b)):
                    self.assertEqual((block.frames, block.object_count, block.start_sample), (N, count, i*N))
                    self.assertEqual([u.signal_index for u in block.object_updates], list(range(count)))
                    planes = renderer.process(block.scene()).planes
                    for n, row in enumerate(dry[i*N:(i+1)*N]):
                        for ch, value in enumerate(row):
                            self.assertAlmostEqual(block.pcm[n*count+ch], value, delta=2e-8)
                        moved = i * (n+1) * row[0] / N
                        self.assertAlmostEqual(planes[0][n], sum(row[::2]) - moved, delta=5e-8)
                        self.assertAlmostEqual(planes[1][n], sum(row[1::2]) + moved, delta=5e-8)

    def test_baseline_restrictions(self):
        from fixtures import mpegh_hoa
        from fixtures.mpegh_downmix import extensions
        from fixtures.mpegh_fd import bits
        # Either more than 16 signals or more than 16 reference speakers
        # triggers the object-only SCE restriction for Baseline Level 3.
        invalid = [oam.config(level=p, sequence='S' * n)
                   for p, n in ((0x10, 6), (0x11, 10), (0x12, 25), (0x13, 29), (0x0d, 17))]
        invalid += [oam.config(level=0x10, reference=6), oam.config(level=0x11, reference=16),
                    oam.config(level=0x12, sequence='P' + 'S' * 15),
                    oam.config(level=0x12, reference=13, sequence='P'),
                    oam.config(level=0x12, bed=True, sequence='S' * 15)]
        # LC Level 4 can signal compatibility with Level 3 Baseline.
        # A lower listed level wins in either order. A higher level
        # cannot extend the primary LC Level 3 limit.
        for primary, count, levels in ((0x0e, 25, b'\x12'), (0x0e, 6, b'\x10\x12'),
                                       (0x0e, 6, b'\x12\x10'), (0x0d, 17, b'\x12')):
            ext = extensions((7, f'{len(levels)-1:04b}0000' + bits(levels)))
            invalid.append(oam.config(level=primary, sequence='S' * count, extensions=ext))
        for cfg in invalid:
            with self.subTest(cfg=cfg), self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg)
            self.assertEqual(error.exception.status_name, 'unsupported')
        with self.assertRaises(ooa.Error):
            library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=mpegh_hoa.config(level=0x11))
        cfg = oam.config(level=0x12, sequence='S' * 17, step=N)
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader:
            first, second = oam.sce_objects(17, fdp=True)
            self.assertEqual(reader.push(first)[1].object_count, 17)
            with self.assertRaises(ooa.Error) as error:
                reader.push(second)
            self.assertEqual(error.exception.status_name, 'corrupt')

    def check_output(self, out, block, slots, expected):
        self.assertEqual((out.start_sample, out.sample_count, out.delay_samples, len(out.planes)),
                         (block.start_sample, N, 0, len(slots)))
        # Only L/R receive objects. All other feeds, including LFE
        # and every height, retain their samples after reordering.
        for ch in range(2, len(slots)):
            self.assertEqual(out.planes[ch], block.pcm[slots[ch]::block.channels])
        peak = 0
        for n in range(N):
            for ch, value in enumerate(next(expected)):
                error = abs(out.planes[ch][n] - value)
                self.assertLess(error, 5e-8, f'sample {block.start_sample+n}, channel {ch}')
                peak = max(peak, error)
        return peak

    def test_completion_au_pan(self):
        if library.abi < (1, 123) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
            self.skipTest('completion-AU timing requires ABI 1.123')
        from fixtures.mpegh_fd import reference as cosine
        from fixtures.mpegh_history import HISTORY
        from fixtures.mpegh_segments import unit
        config = oam.config(sequence='P', step=N, fragmented=True, default=1)
        left, right = (20, 0, 3, 32), (-20, 0, 3, 32)
        seed = align(oam.intra((left, right)))
        swap = align(oam.intra((right, left)))
        raw = [unit(0, seed, '11'), unit(1, swap[:1], '10'), unit(2, swap[1:], '01'), unit(3, None, '')]
        dry = cosine([pair for _, pair in HISTORY[:4]])
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=config,
                                  metadata_at_end=True) as reader, \
                library.renderer('2.0', sample_rate=48000) as renderer:
            blocks = list(reader.decode(raw))
            self.assertEqual(len(blocks), 4)
            # Both objects exchange speakers during AU 2, then stay put.
            for i, block in enumerate(blocks):
                planes = renderer.process(block.scene()).planes
                for n in range(N):
                    x, y = dry[i*N+n]
                    t = min(1., max(0., (i*N+n+1-2*N)/N))
                    self.assertAlmostEqual(planes[0][n], (1-t)*x+t*y, delta=1e-7)
                    self.assertAlmostEqual(planes[1][n], t*x+(1-t)*y, delta=1e-7)

    def test_preroll_replays_the_sparse_trajectory(self):
        if library.abi < (1, 125):
            self.skipTest('preroll OAM reuse requires ABI 1.125')
        cfg = oam.config(step=256, preroll=True)
        left, right = (20, 0, 3, 32), (-20, 0, 3, 32)
        sweep = align('1' + oam.intra((left, right)) + '01' + oam.intra((right, left)) + '0')
        prior = oam.au(0, sweep, roll='0')
        dry = oam.reference(preroll=True)
        for warm in (False, True):
            for missing in (None, b''):
                entry = oam.au(0, missing, roll=oam.roll(prior))
                follow = oam.au(1, None, roll='0')
                stream = SYNC + packet(1, cfg) + (packet(2, prior) if warm else b'')
                stream += packet(17, b'\xa0\x73') + packet(2, entry) + packet(2, follow)
                with self.subTest(warm=warm, missing=missing), library.mpegh_reader(objects=True) as reader, \
                        library.renderer('2.0', sample_rate=48000) as renderer:
                    blocks = list(reader.decode(stream[i:i+3] for i in range(0, len(stream), 3)))
                    if warm:
                        renderer.process(blocks.pop(0).scene())
                    self.assertEqual([b.frames for b in blocks], [N-115, N])
                    for i, block in enumerate(blocks):
                        out = renderer.process(block.scene())
                        self.assertEqual((out.start_sample, out.sample_count), ((i + warm)*N - i*115, block.frames))
                        for j, (l, r) in enumerate(zip(*out.planes)):
                            n = block.trim_start + j
                            x, y = dry[i*N + n]
                            # Start with X on R. Reach L at 255 and R at
                            # 767, then hold through the trailing empty slot.
                            t = (n+1)/256 if n < 256 else max(0., (767-n)/512)
                            self.assertAlmostEqual(l, t*x+(1-t)*y, delta=1e-7)
                            self.assertAlmostEqual(r, (1-t)*x+t*y, delta=1e-7)

    def test_group_clocks_and_rendered_samples(self):
        # The pair reaches one endpoint at sample 255 and trades sides
        # by 767. Z holds on R, then traverses the full second AU to L.
        cases = [(False, False, (), '2.0'), (True, True, (), '2.0')]
        if library.abi >= (1, 129):
            cases.append((False, True, oam.SPLIT_BED, '5.1'))
        for direct, preroll, groups, layout in cases:
            cfg, a, b = oam.grouped(bed=direct, channel_groups=groups, preroll=preroll, lengths=preroll)
            dry = oam.split_reference(preroll) if groups else oam.grouped_reference(direct, preroll)
            lead, tail = 319, 281
            stream = (SYNC + packet(1, cfg) + packet(17, (0xa000 + lead).to_bytes(2, 'big')) + packet(2, a)
                      + packet(17, (0x8000 + tail).to_bytes(2, 'big')) + packet(2, b))
            with library.mpegh_reader(objects=True) as reader:
                blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
            self.assertEqual([block.frames for block in blocks], [N-lead, N-tail])
            first = len(dry[0])-3
            schedule = [(0, 0, 256), (1, 0, 256), (2, 0, N),
                        (0, 256, 768), (1, 256, 768), (0, 768, N), (1, 768, N)]
            with library.renderer(layout, sample_rate=48000) as renderer:
                for i, block in enumerate(blocks):
                    self.assertEqual([(u.signal_index-first, u.begin_sample, u.end_sample)
                                      for u in block.object_updates], schedule)
                    rendered = renderer.process(block.scene())
                    self.assertEqual(rendered.start_sample, 0 if not i else N-lead)
                    self.assertEqual(len(rendered.planes), 6 if groups else 2)
                    for j, (left, right, *other) in enumerate(zip(*rendered.planes)):
                        n = block.trim_start + j
                        source = dry[i*N + n]
                        x, y, z = source[-3:]
                        y *= 10**(-6/20)
                        t = min(1., max(0., (n+1-256)/512))
                        if n < 256 and (i or preroll):
                            t = 1 - (n+1)/256
                        u = (n+1)/N if i else 0
                        if groups:
                            c, lfe, rs, ls, l, r = source[:6]
                            for actual, wanted in zip(other, (c, lfe, ls, rs)):
                                self.assertAlmostEqual(actual, wanted, delta=2e-8)
                        else:
                            l, r = source[:2] if direct else (0., 0.)
                        self.assertAlmostEqual(left, l + x*(1-t) + y*t + z*u, delta=1e-7)
                        self.assertAlmostEqual(right, r + y*(1-t) + x*t + z*(1-u), delta=1e-7)

    def test_elevated_group_and_stereo_fold(self):
        # Z alone is 30 degrees above the horizontal pair. In 5.1.4 it
        # travels between the two upper fronts. The stereo scene renderer
        # folds those endpoints to the horizontal speakers at equal azimuth.
        cfg, a, b = oam.grouped(z_elevation_code=10)
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader:
            blocks = list(reader.decode((a, b)))
        dry = oam.grouped_reference()
        with library.renderer('5.1.4', sample_rate=48000) as height, \
                library.renderer('2.0', sample_rate=48000) as stereo:
            for i, block in enumerate(blocks):
                scene = block.scene()
                speakers = height.process(scene).planes
                fold = stereo.process(scene).planes
                for n in range(N):
                    z = dry[i*N+n][-1]
                    left = (n+1)/N if i else 0.
                    for ch, gain in enumerate((left, 1-left)):
                        upper = z * gain
                        self.assertAlmostEqual(speakers[6+ch][n], upper, delta=1e-7)
                        self.assertAlmostEqual(fold[ch][n], speakers[ch][n] + upper, delta=1e-7)

    def test_flexible_bed_and_objects(self):
        # The programme reference layout is stereo. The 12 bed signals have
        # their own geometry with right-before-left and rear-before-side pairs.
        layout = flexible((1, True), (2, False), (3, False), ((135, 0), True), (14, True),
                          ((-30, 35), True), (20, True))
        ids = (1, 0, 2, 3, 8, 9, 14, 13, 18, 17, 20, 21)
        slots = (1, 0, 2, 3, 7, 6, 4, 5, 9, 8, 10, 11)
        expected = reference(oam.reference(bed_cicp=19), 2, slots)
        peak = samples = 0
        with library.renderer('7.1.4', sample_rate=48000) as renderer:
            for i, block in enumerate(decode(19, 2, reference=2, bed_layout=layout)):
                self.assertEqual(block.start_sample, i*N)
                self.assertEqual((block.cicp_layout, block.cicp_speakers), (0, ids))
                self.assertEqual([u.signal_index for u in block.object_updates], [12, 13])
                scene = block.scene()
                self.assertEqual(scene.elements[0].speakers[8].position, (-30, 35, 1.))
                peak = max(peak, self.check_output(renderer.process(scene), block, slots, expected))
                samples += N * len(slots)
        print(f'Flexible bed with objects: {samples} samples, max absolute error {peak:.9g}')

    def test_separate_beds(self):
        if library.abi < (1, 129):
            self.skipTest("multiple independent beds require ABI 1.129")
        for code, target, count in ((102, '5.1', 6), (103, '2.0', 2)):
            for preroll in (False, True):
                cfg, units, dry = bed.separate_groups(code, preroll=preroll)
                with library.mpegh_reader(input_mode='access_unit', raw_config=cfg, bed=True,
                                          separate_beds=True) as reader:
                    frames = list(reader.decode(units))
                self.assertEqual([b.bed_group_starts for b in frames], [(0, count)] * 2)
                with library.renderer(target, sample_rate=48000) as renderer:
                    for block in frames:
                        scene = block.scene()
                        left, right = scene.elements
                        self.assertEqual([len(left.signal_ids), len(right.signal_ids)], [count, 2])
                        self.assertTrue(set(left.signal_ids).isdisjoint(right.signal_ids))
                        out = renderer.process(scene)
                        self.assertEqual(len(out.planes), count)
                        self.assertEqual(out.sample_count, N)
                        expected = dry[block.start_sample:block.start_sample + N]
                        for i, plane in enumerate(out.planes):
                            # Both source beds feed the same L/R ports at unity.
                            error = max(abs(v - row[i] - (row[count+i] if i < 2 else 0.))
                                        for v, row in zip(plane, expected))
                            self.assertLess(error, 1e-6, (code, preroll, block.start_sample, i))

    def test_surround_reference_across_groups(self):
        if library.abi < (1, 129):
            self.skipTest("multiple independent beds require ABI 1.129")
        # The ±110° pair and the rear pair can occupy different groups.
        # Reversing the rear pair on the wire must still feed the right ports.
        rear = (flexible((9, True)), (('P', (13, 12)),))
        groups = (*oam.SPLIT_BED, rear)
        cfg, *units = oam.grouped(channel_groups=groups, lengths=True)
        cfg = bytes([0x0d]) + cfg[1:]  # LC Level 3 for eleven source signals.

        def rendered(separate):
            with library.mpegh_reader(input_mode='access_unit', raw_config=cfg, objects=True,
                                      separate_beds=separate) as reader:
                frames = [b.scene() for b in reader.decode(units)]
            self.assertEqual(len(frames), 2)
            with library.renderer('7.1', sample_rate=48000) as renderer:
                return [renderer.process(scene).planes for scene in frames]

        self.assertEqual(rendered(True), rendered(False))

    def test_separate_beds_before_objects(self):
        if library.abi < (1, 129):
            self.skipTest("multiple independent beds require ABI 1.129")
        groups = (('', (('P', (4, 5)),)), ('', (('P', (10, 11)),)))
        def render(beds):
            config, *units = oam.grouped(channel_groups=beds, lengths=True)
            with library.mpegh_reader(input_mode='access_unit', raw_config=config,
                                      objects=True, separate_beds=bool(beds)) as reader:
                blocks = list(reader.decode(units))
            with library.renderer('2.0', sample_rate=48000) as renderer:
                return [(b, renderer.process(b.scene())) for b in blocks]

        # Removing the beds leaves both object trajectories and all three
        # object stems unchanged. Their rendered contribution must survive
        # the two identical speaker pairs in front of the object slots.
        objects = render(())
        mixed = render(groups)
        self.assertEqual(len(objects), 2)
        self.assertEqual(len(mixed), 2)
        for (dry, solo), (block, total) in zip(objects, mixed):
            self.assertEqual(block.bed_group_starts, (0, 2))
            self.assertEqual((dry.channels, block.channels), (3, 7))
            self.assertEqual((total.sample_count, solo.sample_count), (N, N))
            for side in range(2):
                error = max(abs(v - w - block.pcm[7*i+side] - block.pcm[7*i+2+side])
                            for i, (v, w) in enumerate(zip(total.planes[side], solo.planes[side])))
                self.assertLess(error, 1e-6)

    def test_speaker_feeds(self):
        peak = samples = 0
        for cicp, layout, slots in LAYOUTS:
            dry = oam.reference(bed_cicp=cicp)
            for count in (1, 2):
                with self.subTest(layout=layout, objects=count), \
                        library.renderer(layout, sample_rate=48000) as renderer:
                    expected = reference(dry, count, slots)
                    for i, block in enumerate(decode(cicp, count)):
                        self.assertEqual((block.speakers, block.object_count), (bed.LAYOUTS[cicp], count))
                        self.assertEqual(block.start_sample, i*N)
                        out = renderer.process(block.scene())
                        peak = max(peak, self.check_output(out, block, slots, expected))
                        samples += N * len(slots)
        print(f'{samples} samples, max absolute error {peak:.9g}')


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])
