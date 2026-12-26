# SPDX-License-Identifier: Apache-2.0
"""Check MPEG-H mixed beds and point objects against direct cosine synthesis.

Run with the libooa path and the directory containing the ooa Python package.
"""
import sys
import unittest

from fixtures import mpegh_bed as bed, mpegh_oam as oam
from fixtures.mpegh_explicit import flexible
from fixtures.mpegh_fd import N, align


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
