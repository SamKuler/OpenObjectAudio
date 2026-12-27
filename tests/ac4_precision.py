# SPDX-License-Identifier: Apache-2.0
"""AC-4 room coordinates on fifth-grid steps. TS 103 190-2 §§6.2.8, 6.3.9."""
import math
import sys
import unittest

from ac4_ajoc_cli import AjocFile, frame
from ac4_direct_qmf import direct
from ac4_mp4 import bits
from fixtures.ac4_adaptive import packet, timing


def extension(codes):
    # §3.4, Tables 122–125. The array sends presence for Z, Y, X.
    # The subsequent raw two-bit words follow X, Y, Z order.
    if not codes:
        return [(0, 1)]
    mask = sum(bit for bit, value in zip((1, 2, 4), codes) if value is not None)
    values = [(v, 2) for v in codes if v is not None]
    # Trim enabled, precision present, no headphone setting. Pad inside
    # the byte-counted table, even if its first bit is mid-byte.
    table = [(1, 2), (mask, 3)] + values + [(0, 1)]
    size = sum(width for _, width in table)
    return [(1, 1), ((size-1)//8, 4)] + table + [(0, 1)] * (-size % 8)


def neutral_table(present):
    # §§6.2.8.5, 6.2.8.10. No trim override or headphones. Only active
    # points signal b_ext_prec_pos. Pad the remaining 5 or 6 bits with zero.
    return [(1, 1), (0, 4), (0, 8)] if present else [(0, 1)]


def point(x, y, z, codes=None):
    return [(1, 2), (x, 6), (y, 6), (int(z >= 0), 1), (abs(z), 4), (3, 2)] + extension(codes)


def move(dx, dy, dz, codes=None):
    # Reuse basic properties and replace only the position by differences.
    return [(0b01010011, 8)] + [(v % 8, 3) for v in (dx, dy, dz)] + extension(codes)


def decode(units, **options):
    data = b''.join(units)
    with library.ac4_reader(**options) as reader:
        return list(reader.decode(data[i:i+7] for i in range(0, len(data), 7)))


class Precision(AjocFile):
    def check_points(self, block, expected):
        self.assertTrue(block.oamd_bound)
        updates = block.object_updates
        if block.lfe_first:
            lfe, *updates = updates
            self.assertEqual((lfe.signal_index, lfe.sample_offset, lfe.ramp_samples, lfe.active, lfe.gain),
                             (0, *expected[0][1:3], True, 1.))
        self.assertEqual(len(updates), len(expected))
        for u, (signal, offset, ramp, x, y, z) in zip(updates, expected):
            self.assertEqual((u.signal_index, u.sample_offset, u.ramp_samples), (signal, offset, ramp))
            self.assertEqual((u.active, u.gain, u.priority), (True, 1., 1.))
            # Hand-computed numerators in 1/310 (horizontal) and 1/75 (vertical).
            for actual, target in zip((u.x, u.y, u.z), (x/310, y/310, z/75)):
                self.assertAlmostEqual(actual, target, delta=1e-14, msg=str(u))

    def check_neutral(self, plain, padded, **options):
        reference = decode(plain, bind_slots=True, **options)
        actual = decode(padded, bind_slots=True, **options)
        self.assertEqual(len(actual), len(plain))
        self.assertEqual(len(reference), len(actual))
        for a, b in zip(reference, actual):
            self.assertTrue(b.oamd_bound)
            self.assertEqual((b.start_sample, b.frames, b.slots), (a.start_sample, a.frames, a.slots))
            self.assertEqual(b.object_updates, a.object_updates)
            self.assertEqual(b.pcm.tobytes(), a.pcm.tobytes())
            self.assertTrue(all(any(b.pcm[i::b.channels]) for i in range(b.channels)))
        return actual

    def test_neutral_direct(self):
        if not library.capabilities().get('ac4_direct_slots'):
            self.skipTest('Requires direct assignments')
        from fixtures.ac4_direct import DYNAMIC, assigned, bed_code

        def stream(where=None):
            # A -6 dB left speaker, right speaker and three points. The
            # final point keeps its fifth-grid refinement across the AU.
            first = timing(31, (63, 0)) + [(0, 4), (20, 6)] + neutral_table(where == 'bed') + [(2, 3)]
            first += [(1, 1)] + neutral_table(where == 'inactive')
            first += point(10, 14, 6)[:-1] + neutral_table(where == 'point')
            first += point(21, 17, -6, (2, 1, 0))
            second = timing(0, (0, 0)) + [(2, 3)] * 2 + [(2, 2)] + move(1, -1, 2)
            second += [(3, 3)] + neutral_table(where == 'reuse')
            return [assigned(i, (2, 3), (bed_code(0), DYNAMIC), slots=(3, 2),
                             oamd=bits([(12, 4)] + md)) for i, md in enumerate((first, second))]

        for where in ('bed', 'inactive', 'point', 'reuse'):
            with self.subTest(table=where):
                a, b = self.check_neutral(stream(), stream(where), direct_objects=True, bind_oamd=True)
                self.assertEqual([s.kind for s in a.slots], [2, 2, 4, 4, 4])
                self.assertEqual([u.active for u in a.object_updates], [True, True, False, True, True])
                self.assertAlmostEqual(b.object_updates[0].gain, 10**(-6/20))
                self.assertEqual([x.object_updates[-1].sample_offset for x in (a, b)], [2047, 0])
                self.assertAlmostEqual(b.object_updates[3].x, 11/62)
                self.assertAlmostEqual(b.object_updates[4].x, 104/310)

    def test_neutral_adaptive(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('Requires A-JOC assignments')

        def unit(down=False, up=False):
            # The downmix point ends immediately before the matrix syntax.
            # The upmix inherits its schedule, with a table on its LFE only.
            dmx = timing(7, (0, 1)) + [(2, 3)] + point(5, 3, 0)[:-1] + neutral_table(down)
            umx = [(1, 2), (1, 2)] + neutral_table(up)
            umx += point(25, 7, -4, (2, None, 0)) + point(14, 31, 8, (None, None, 3))
            return packet(1, True, 0, wet=True, dmx=dmx, umx=umx)

        for mode, down, up in (('adaptive_core', True, False), ('adaptive', True, False), ('adaptive', False, True)):
            with self.subTest(ajoc=mode, downmix=down):
                b, = self.check_neutral([unit()], [unit(down, up)], ajoc=mode)
                expected = ([(1, 7, 512, 25, 15, 0)] if mode == 'adaptive_core' else
                            [(1, 7, 512, 124, 35, -19), (2, 7, 512, 70, 155, 38)])
                self.assertTrue(b.lfe_first)
                self.assertEqual([s.kind for s in b.slots], [2] + [4] * len(expected))
                self.check_points(b, expected)

    def test_direct_history(self):
        self.assertTrue(library.capabilities()['ac4_oamd_precision'])

        def stream(fine):
            first = timing(5, (0, 0), (3, 1), (6, 2), (9, 0))
            first += point(10, 51, -9, fine and (1, 3, 0))
            first += [(0b010101010, 9), (0b0110, 4)]  # Zone only, then full reuse.
            first += move(1, 3, -4, fine and (2, 0, 1))
            # The next position lands on the final sample of the third AU.
            last = timing(16, (12, 1)) + move(-4, 1, 3, fine and (3, None, None))
            reset = timing(0, (0, 0)) + move(2, -3, 0)
            return [direct(1, seq, 11, properties=md)
                    for seq, md in enumerate((first, timing(0), last, reset))]

        expected = [[(0, 5, 0, 52, 253, -44), (0, 101, 512, 52, 253, -44),
                     (0, 197, 1536, 52, 253, -44), (0, 293, 0, 54, 271, -63)],
                    [], [(0, 400, 512, 33, 275, -50)], [(0, 0, 0, 45, 260, -50)]]
        modes = (False, True) if library.capabilities()['ac4_direct_qmf'] else (False,)
        for qmf in modes:
            with self.subTest(direct_qmf=qmf):
                opts = dict(direct_objects=True, bind_oamd=True, direct_qmf=qmf)
                coarse = decode(stream(False), **opts)
                fine = decode(stream(True), **opts)
                self.assertEqual([(b.start_sample, b.frames) for b in fine],
                                 [(0, 400), (400, 400), (800, 401), (1201, 400)])
                self.assertEqual([b.pcm for b in fine], [b.pcm for b in coarse])
                self.assertTrue(any(fine[0].pcm))
                for block, updates in zip(fine, expected):
                    self.check_points(block, updates)

    def test_clipping(self):
        # Clamp an absolute code of 63 before refinement. For a differential
        # position, clamp the sum of predictor, step and refinement only once.
        info = timing(0, (0, 0), (1, 1), (2, 0))
        info += point(63, 0, 15, (3, 2, 1)) + move(1, -1, 1, (3, 1, 3)) + move(-1, 1, -1)
        info += point(0, 63, -15, (0, 3, 2)) + move(0, 0, 0, (None, 2, 0)) + [(6, 4)]
        unit = direct(2, 0, 13, properties=info)
        block, = decode([unit], direct_objects=True, bind_oamd=True)
        self.check_points(block, [(0, 0, 0, 308, 0, 75), (1, 0, 0, 1, 308, -75),
                                  (0, 32, 512, 310, 0, 75), (1, 32, 512, 0, 309, -74),
                                  (0, 64, 0, 305, 5, 70), (1, 64, 0, 0, 309, -74)])

    def test_short_table_before_next_object(self):
        # A one-byte table cannot hold three refinements. A second object
        # follows immediately and must keep its own bits.
        first = direct(2, 0, 11)
        fields = timing(0, (0, 0)) + move(1, 0, -1)[:-1]
        bad = direct(2, 1, 11, properties=fields + [(1, 1), (0, 4), (0b01111001, 8), (6, 4)])
        valid = direct(2, 1, 11, properties=fields + extension((0, 3, 1)) + [(6, 4)])
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as error:
                reader.push(bad)
            self.assertEqual(error.exception.status_name, 'corrupt')
            diag = error.exception.diagnostic
            self.assertEqual((diag['stage'], diag['access_unit'], diag['byte']), ('oamd', 1, len(first)))
            reader.reset()
            _, recovered = reader.decode([first, valid])
        self.check_points(recovered, [(0, 0, 0, 16, 58, 12), (1, 0, 0, 15, 60, 15)])

    def test_adaptive_schedules(self):
        if not library.capabilities()['ac4_ajoc_adaptive']:
            self.skipTest('Requires A-JOC tables')

        def stream(fine):
            # Both schedules start with LFE. Only timing is inherited from
            # the downmix. Full reconstructs one dry+wet and one wet-only row.
            lfe = [(0b010, 3)]
            down = timing(7, (0, 1)) + lfe + point(5, 3, 0, fine and (None, 3, None))
            up = [(1, 2)] + lfe + point(25, 7, -4, fine and (2, None, 0))
            up += point(14, 31, 8, fine and (None, None, 3))
            next_down = timing(3, (1, 2)) + lfe + move(2, 0, -2, fine and (3, 0, 1))
            next_up = [(1, 2)] + lfe + move(-1, -1, 2, fine and (1, None, None)) + [(6, 4)]
            return [packet(1, True, i, wet=True, dmx=d, umx=u)
                    for i, (d, u) in enumerate(((down, up), (next_down, next_up)))]

        for mode, expected in (
                ('adaptive_core', [[(1, 7, 512, 25, 13, 0)], [(1, 35, 1536, 33, 16, -8)]]),
                ('adaptive', [[(1, 7, 512, 124, 35, -19), (2, 7, 512, 70, 155, 38)],
                              [(1, 35, 1536, 122, 30, -10), (2, 35, 1536, 70, 155, 38)]])):
            with self.subTest(ajoc=mode):
                coarse = decode(stream(False), ajoc=mode)
                fine = decode(stream(True), ajoc=mode)
                self.assertEqual([b.pcm for b in fine], [b.pcm for b in coarse])
                self.assertEqual(len(fine), 2)
                for b, updates in zip(fine, expected):
                    self.assertTrue(b.lfe_first)
                    self.assertEqual(b.channels, len(updates)+1)
                    self.assertTrue(any(b.pcm[-1::b.channels]))
                    self.check_points(b, updates)
                if self.tool:
                    kind = 'ac4-ajoc-' + mode.replace('_', '-')
                    self.assertEqual(self.run_file(b''.join(stream(True)), kind=kind),
                                     self.run_file(b''.join(stream(False)), kind=kind))

    def test_static_upmix(self):
        if not library.capabilities()['ac4_ajoc_objects']:
            self.skipTest('Requires A-JOC tables')
        fields = timing(31, (63, 0)) + point(21, 17, -6, (2, 1, 0))
        unit = frame(3, 0, objects=1, update_fields=fields)
        coarse = frame(3, 0, objects=1, update_fields=timing(31, (63, 0)) + point(21, 17, -6))
        for mode in ('objects', 'wet'):
            block, = decode([unit], ajoc=mode)
            reference, = decode([coarse], ajoc=mode)
            self.assertEqual(block.pcm, reference.pcm)
            self.check_points(block, [(0, 2047, 0, 104, 87, -29)])

    def test_loudspeaker_warp(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('Requires the allocentric renderer')
        from fixtures.ac4_direct import DYNAMIC, assigned
        from ooa.ac4_scene import render_objects
        caps = library.capabilities()

        # Trim disabled, optional manual headphone settings. The point
        # selects MID with tracking disabled. Warp moves it from half
        # depth to the rear wall. In 5.1.4 it feeds only the left surround.
        def inputs(warp, headphone):
            header = [(0b101, 3), (headphone, 1)]
            table = [(1, 1), (warp, 2), (0, 2), (1, 2), (0, 1)]
            update = timing(0, (0, 0)) + point(0, 31, 0)
            if headphone:
                header += [(0, 3)]
                table += [(0xb0, 8)]
                update = update[:-1] + [(1, 1), (0, 4), (0x3c, 8)]
            common = header + table
            direct_unit = assigned(0, (1,), (DYNAMIC,), oamd=bits([(1, 1)] + common + update))
            yield dict(direct_objects=True, bind_oamd=True), direct_unit
            if caps['ac4_ajoc_objects']:
                yield dict(ajoc='objects'), frame(3, 0, objects=1, common=common, update_fields=update)
            if caps['ac4_ajoc_adaptive']:
                unit = packet(1, False, 0, wet=True, common=common, dmx=update, umx=update + [(2, 2)])
                for mode in ('adaptive_core', 'adaptive'):
                    yield dict(ajoc=mode), unit

        def speakers(block):
            output, = render_objects(library, [block], layout='5.1.4')
            return output.planes

        for plain, moved, manual in zip(inputs(0, False), inputs(1, False), inputs(1, True)):
            options = plain[0]
            with self.subTest(**options):
                original, warped, headphones = (decode([unit], **options)[0] for _, unit in (plain, moved, manual))
                self.assertEqual((original.object_updates[0].y, warped.object_updates[0].y), (.5, 1))
                self.assertEqual(original.pcm, warped.pcm)
                self.assertEqual(headphones.pcm, warped.pcm)
                self.assertEqual(warped.object_updates, headphones.object_updates)
                before, after, manual_out = map(speakers, (original, warped, headphones))
                self.assertTrue(any(before[0]))
                self.assertEqual(after, manual_out)
                self.assertEqual(after[4], original.pcm[::original.channels])
                self.assertTrue(all(not any(plane) for i, plane in enumerate(after) if i != 4))

    def test_render_room_point(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('Requires the allocentric renderer')
        from ooa.ac4_scene import render_objects

        info = timing(7, (0, 1)) + point(10, 14, 6, (1, 2, 0))
        unit = direct(1, 0, 13, properties=info)
        block, = decode([unit], direct_objects=True, bind_oamd=True)
        output, = render_objects(library, [block], layout='5.1.4')
        self.assertEqual((output.start_sample, output.sample_count, len(output.planes)), (0, 2048, 10))
        # Independent equal-power splits on the refined room coordinates.
        x, y, z = (math.pi*t/2 for t in (52/310, 69/310, 31/75))
        left, right = math.cos(x), math.sin(x)
        front, rear = math.cos(y), math.sin(y)
        low, high = math.cos(z), math.sin(z)
        targets = (low*front*math.cos(2*x), 0, low*front*math.sin(2*x), 0,
                   low*rear*left, low*rear*right, high*front*left, high*front*right,
                   high*rear*left, high*rear*right)
        for ch, target in enumerate(targets):
            for i, sample in enumerate(block.pcm):
                level = min(1, max(0, (i-7+1)/513))
                self.assertAlmostEqual(output.planes[ch][i], sample*level*target, delta=2e-9)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    Precision.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
