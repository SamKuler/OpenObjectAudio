# SPDX-License-Identifier: Apache-2.0
"""AC-4 zone groups from self-authored sync frames to individual output samples."""
import math
import sys
import unittest

from ac4_ajoc_cli import frame
from ac4_direct_qmf import direct
from fixtures.ac4_adaptive import packet, timing


def zone(mask, height=True, snap=False):
    # Table 103 transmits flags [0], [1], [2] in that order.
    return [(0, 1), (int(snap), 1), (int(not height), 1), (1, 1), (mask, 3)]


def point(x, y, z, mask, height=True, snap=False):
    return ([(1, 2), (x, 6), (y, 6), (int(z >= 0), 1), (abs(z), 4)]
            + zone(mask, height, snap) + [(2, 2)])


def decode(*packets, **options):
    data = b''.join(packets)
    if 'ajoc' not in options:
        options.update(direct_objects=True, bind_oamd=True)
    with library.ac4_reader(**options, bind_zones=True) as reader:
        return list(reader.decode(data[i:i+5] for i in range(0, len(data), 5)))


class Zones(unittest.TestCase):
    def test_modes(self):
        for opts in ({}, dict(direct_objects=True), dict(ajoc='core')):
            with self.assertRaises(ValueError):
                library.ac4_reader(**opts, bind_zones=True)
        with self.assertRaises(TypeError):
            library.ac4_reader(direct_objects=True, bind_oamd=True, bind_zones=1)

    def test_delayed_timing_and_reuse(self):
        # The first AU changes only its zone on the last sample. The
        # third interrupts that ramp using the position from AU 0.
        begin = timing(15, (0, 0), (12, 1)) + point(0, 62, 15, 4)
        begin += [(0b0101010, 7)] + zone(5, False, True) + [(0, 1)]
        interrupt = timing(0, (0, 0)) + [(0b0101010, 7), (1, 1), (0, 1)]
        units = [direct(1, i, 11, properties=p) for i, p in enumerate((begin, timing(0), interrupt))]
        for qmf in ((False, True) if capabilities['ac4_direct_qmf'] else (False,)):
            blocks = decode(*units, direct_qmf=qmf)
            self.assertEqual([(b.start_sample, b.frames) for b in blocks], [(0, 400), (400, 400), (800, 401)])
            self.assertEqual([len(b.object_updates) for b in blocks], [2, 0, 1])
            self.assertEqual([(u.sample_offset, u.zone_mask, u.elevation, u.snap)
                              for b in blocks for u in b.object_updates],
                             [(15, 4, True, False), (399, 5, False, True), (0, 0, True, False)])
            if not library.can_render_adm_allocentric():
                continue
            outputs = list(render_objects(library, blocks, layout='5.1.4'))
            self.assertEqual(len(outputs), len(blocks))
            for b, audio in zip(blocks, outputs):
                for i, sample in enumerate(b.pcm):
                    t = i + b.start_sample
                    f = max(0, t - 398) / 513
                    gains = {} if t < 15 else {0: 1-f, 4: f} if t < 800 else {8: 1}
                    for channel, plane in enumerate(audio.planes):
                        self.assertAlmostEqual(plane[i], sample*gains.get(channel, 0), delta=2e-8)

    def test_reconstruction_and_lfe(self):
        if not capabilities['ac4_ajoc_adaptive']:
            self.skipTest('requires A-JOC tables')
        lfe = [(2, 3)]
        down = timing(0, (0, 0)) + lfe + point(0, 62, 15, 5)
        up = [(1, 2)] + lfe + point(0, 62, 15, 4) + point(62, 0, 12, 5, False, True)
        unit = packet(1, True, 0, wet=True, dmx=down, umx=up)
        for mode, masks, feeds in (('adaptive_core', [0, 5], [3, 4]), ('adaptive', [0, 4, 5], [3, 0, 5])):
            block, = decode(unit, ajoc=mode)
            self.assertTrue(block.lfe_first)
            self.assertEqual([u.zone_mask for u in block.object_updates], masks)
            self.assertFalse(block.object_updates[0].elevation)
            if library.can_render_adm_allocentric():
                audio, = render_objects(library, [block], layout='5.1.4')
                for ch, plane in enumerate(audio.planes):
                    if ch in feeds:
                        self.assertTrue(any(plane))
                        self.assertEqual(plane, block.pcm[feeds.index(ch)::block.channels])
                    else:
                        self.assertFalse(any(plane))
        static = frame(3, 0, objects=1, update_fields=timing(0, (0, 0)) + point(62, 1, 12, 6))
        for mode in ('objects', 'wet'):
            block, = decode(static, ajoc=mode)
            self.assertEqual(block.object_updates[0].zone_mask, 6)

    def test_speaker_zones(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('requires scene renderer')
        half = math.sqrt(.5)
        # Table A.29 assigns the ±110 pair to Back. The middle row of
        # a seven-channel bed belongs to Side. The point panner must
        # span the remaining rows when removing an entire row.
        cases = [
            ('5.1', (62, 62, 0, 1), {1: 1}),
            ('5.1', (62, 62, 0, 2), {5: 1}),
            ('7.1', (31, 31, 0, 2), {2: half, 6: .5, 7: .5}),
            ('7.1', (0, 62, 0, 5), {6: 1}),
            # On the diagonal C and Rs are equidistant. C wins by
            # output order, even when the two squared sums round apart.
            ('7.1', (32, 30, 0, 0, True, True), {2: 1}),
            ('7.1', (35, 27, 0, 0, True, True), {2: 1}),
            ('7.1', (35, 28, 0, 0, True, True), {5: 1}),
            ('7.1.4', (0, 31, 0, 3), {2: half, 6: half}),
            ('7.1.4', (0, 62, 15, 6), {8: 1}),
            ('7.1.4', (0, 62, 15, 6, False), {0: 1}),
            ('7.1.4', (0, 62, 15, 4), {0: 1}),
            ('5.1.4', (0, 62, 15, 6), {0: 1}),
            ('5.1.2', (0, 31, 15, 0, False), {0: half, 4: half}),
            ('5.1.2-top-front', (0, 0, 15, 6), {0: 1}),
            ('7.1.2', (0, 31, 15, 0, True, True), {8: 1}),
            ('7.1.6', (0, 62, 15, 6), {8: 1}),
            ('7.1.6', (0, 31, 15, 0, True, True), {10: 1}),
            ('5.1.6', (0, 31, 15, 0, True, True), {8: 1}),
            ('9.1', (0, 35, 0, 6, True, True), {8: 1}),
            ('9.1.2', (0, 31, 15, 0, True, True), {10: 1}),
            ('9.1.4', (62, 0, 15, 6), {11: 1}),
            ('9.1.4', (0, 35, 0, 6, True, True), {8: 1}),
            ('9.1.6', (62, 0, 15, 6, True, True), {11: 1}),
            ('9.1.6', (0, 35, 0, 6, True, True), {8: 1})]
        for mask in range(7):
            cases.append(('2.0', (31, 0, 0, mask), {0: half, 1: half}))
            cases.append(('2.0', (31, 0, 0, mask, True, True), {0: 1}))
        for layout, fields, expected in cases:
            with self.subTest(layout=layout, fields=fields):
                unit = direct(1, 0, 13, properties=timing(0, (0, 0)) + point(*fields))
                block, = decode(unit)
                self.assertTrue(any(block.pcm))
                output, = render_objects(library, [block], layout=layout)
                for channel, plane in enumerate(output.planes):
                    if channel not in expected:
                        self.assertFalse(any(plane), channel)
                        continue
                    for i, sample in enumerate(block.pcm):
                        self.assertAlmostEqual(plane[i], sample*expected.get(channel, 0), delta=1e-8)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    from ooa.ac4_scene import render_objects
    library = ooa.Library(sys.argv[1])
    capabilities = library.capabilities()
    unittest.main(argv=sys.argv[:1])
