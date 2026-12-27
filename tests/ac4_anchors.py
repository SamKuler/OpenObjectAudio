# SPDX-License-Identifier: Apache-2.0
"""AC-4 screen coordinates, transmitted distance and loudspeaker PCM."""
import argparse
from dataclasses import replace
import math
import sys
import unittest

from ac4_ajoc_cli import frame
from ac4_direct_qmf import direct
from ac4_divergence import point
from ac4_mp4 import bits
from ac4_objects_cli import check_pcm, frame as direct_frame
from ac4_precision import move
from ac4_zones import point as zone_point
from fixtures.ac4_adaptive import common_trim, layout_trim, packet, timing
from fixtures.ac4_anchors import anchor_frame, anchors
from fixtures.ac4_hfr import RATES
from fixtures.ac4_presentation_hfr import IDS, INDEX, packets
from fixtures.ac4_width import OTHER_ONLY, XYZ


DIRECT = dict(direct_objects=True, bind_oamd=True)
DISTANCES = (1.1, 1.3, 1.6, 2, 2.5, 3.2, 4, 5, 6.3, 7.9, 10, 12.6, 15.8, 20, 25.1, 50.1)
# EAR reference for the two virtual sources in ac4_width.py, screen zone only.
FRONT = (.647769434076, .276528504401, .709877980029)


def decode(*units, **options):
    if 'ajoc' not in options:
        options.update(DIRECT)
    raw = b''.join(units)
    with library.ac4_reader(bind_anchors=True, **options) as reader:
        return list(reader.decode(raw[i:i+7] for i in range(0, len(raw), 7)))


def values(u):
    return u.screen_factor, u.depth_exponent, u.distance_factor


def pair(x):
    return math.cos(math.pi*x/2), math.sin(math.pi*x/2)


def routes(x, y, z):
    """Equal-power 5.1.4 splits. Only the lower front row has a centre."""
    left, right = pair(x)
    front, rear = pair(y)
    low, high = pair(max(0, z))
    centre, side = pair(abs(2*x-1))
    return (low*front*side if x < .5 else 0, low*front*side if x > .5 else 0,
            low*front*centre, 0, low*rear*left, low*rear*right,
            high*front*left, high*front*right, high*rear*left, high*rear*right)


class Anchors(unittest.TestCase):
    def check_mix(self, block, output, *vectors, start=0, end=None):
        self.assertEqual((output.start_sample, output.sample_count, len(output.planes)),
                         (block.start_sample, block.frames, len(vectors[0])))
        self.assertEqual(block.channels, len(vectors))
        for j in range(block.channels):
            self.assertTrue(any(block.pcm[j::block.channels]))
        for ch, plane in enumerate(output.planes):
            samples = plane[start:end]
            sends = [(j, v[ch]) for j, v in enumerate(vectors) if v[ch]]
            if not sends:
                self.assertFalse(any(samples), ch)
                continue
            for i, sample in enumerate(samples, start):
                terms = [gain*block.pcm[i*block.channels+j] for j, gain in sends]
                self.assertAlmostEqual(sample, sum(terms), delta=3e-7*sum(map(abs, terms)) + 1e-12)

    def render(self, block, *vectors, layout='5.1.4', screen=None):
        if library.can_render_adm_allocentric():
            output, = render_objects(library, [block], layout=layout, screen=screen)
            self.check_mix(block, output, *vectors)

    def test_opt_in(self):
        for mode in ({}, dict(direct_objects=True), dict(ajoc='core')):
            with self.assertRaises(ValueError):
                library.ac4_reader(**mode, bind_anchors=True)
        with self.assertRaises(TypeError):
            library.ac4_reader(**DIRECT, bind_anchors=1)
        for missing in (dict(bind_anchors=True), dict(trim_layout='5.1')):
            with self.assertRaises(ValueError):
                library.ac4_reader(**DIRECT, trim_screen=Ac4Screen(), **missing)
        with self.assertRaises(TypeError):
            library.ac4_reader(**DIRECT, bind_anchors=True, trim_layout='5.1', trim_screen=(.5, 0, 1, 1))
        for data in (anchors((0, 0)), anchors(distance=0)):
            unit = direct(1, 0, 13, properties=timing(0, (0, 0)) + point(data))
            with library.ac4_reader(**DIRECT, bind_width=True) as reader:
                with self.assertRaises(ooa.Error) as error:
                    reader.push(unit)
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']),
                             ('unsupported', 'oamd'))

    def test_screen_geometry(self):
        for params in ((.5, 0, 0, 1), (.5, 0, 1, 0), (.5, 0, -.1, 1), (.5, 0, 1, -.1),
                       (.25, 0, .501, 1), (.75, 0, .501, 1), (.5, -.25, 1, .751), (.5, .25, 1, .751),
                       (math.nan, 0, 1, 1), (.5, math.inf, 1, 1), (.5, 0, math.nan, 1), (.5, 0, 1, math.nan)):
            with self.subTest(params=params), self.assertRaises(ValueError):
                Ac4Screen(*params)

    def test_screen_scale(self):
        # The screen touches the right wall and the ceiling. Its bottom
        # edge lies above the main plane, so signed heights matter before panning.
        screen = Ac4Screen(.75, .625, .5, .375)
        for code in range(8):
            depth = code % 4
            exponent = (.25, .5, 1, 2)[depth]
            for y in (0, 17, 62):
                with self.subTest(code=code, y=y):
                    fields = timing(0, (0, 0)) + zone_point(13, y, -4, 0, snap=True)[:-1]
                    block, = decode(direct(1, 0, 13, properties=fields + anchors((code, depth))))
                    u, = block.object_updates
                    x, d, z = 13/62, y/62, -4/15
                    factor = (code+1)/8
                    self.assertEqual((u.x, u.y, u.z, u.snap), (x, d, z, True))
                    self.assertEqual(values(u), (factor, exponent, 0))
                    # TS 103 448 §5.1.2.3. Project toward the screen by a
                    # fraction of the remaining displacement on each axis.
                    weight = factor*(1-d**exponent)
                    sx = x + weight*.5*(1-x)
                    sz = z + weight*.625*(1-z)
                    self.render(block, routes(sx, d, sz), screen=screen)
                    self.render(block, routes(sx, d, 0)[:6], layout='5.1', screen=screen)

    def test_warp_precedes_screen_scale(self):
        # Table 113 changes the depth used by the screen blend. The
        # off-centre screen also moves the object across the main plane.
        point_data = zone_point(13, 17, -4, 0, snap=True)[:-1] + anchors((7, 2))
        fields = [(0b11010, 5), (0xa2, 8)] + timing(0, (0, 0)) + point_data
        block, = decode(direct_frame(1, 0, oamd=bits(fields)))
        x, y, z = 13/62, 34/62, -4/15
        u, = block.object_updates
        self.assertEqual((u.x, u.y, u.z, u.snap), (x, y, z, True))
        sx = x + (1-y)*.5*(1-x)
        sz = z + (1-y)*.625*(1-z)
        self.render(block, routes(sx, y, sz), screen=Ac4Screen(.75, .625, .5, .375))

    def test_custom_trim_before_speaker_mix(self):
        # Gain -6 dB. Warp doubles Y before the -6 dB surround and
        # -15 dB height terms of TS 103 448 pseudocode 17.
        update = timing(0, (0, 0)) + point([(2, 2)], x=0, y=7, z=6, gain=20)
        common = common_trim(surround=8, height=14, warp=True)
        unit = direct_frame(1, 0, oamd=bits([(1, 1)] + common + update))
        block, = decode(unit)
        original, = decode(direct_frame(1, 0, oamd=bits([(0, 1)] + update)))
        self.assertEqual(block.pcm, original.pcm)
        gain = 10**((-6 - 6*28/62 - 15*6/15)/20)
        self.assertAlmostEqual(block.object_updates[0].gain, gain, delta=1e-15)
        self.render(block, tuple(gain*s for s in routes(0, 14/62, 6/15)))
        self.render(block, (gain, 0), layout='2.0')

    def test_balance_layers(self):
        # From half depth, equal but opposite full-scale controls move
        # the listener to the rear wall and both outer layers to the front.
        heights = (0, 15, -15, 5, -5)
        fields = timing(0, (0, 0))
        for z in heights:
            fields += zone_point(0, 31, z, 0)
        plain, = decode(direct_frame(5, 0, oamd=bits([(0, 1)] + fields)))
        check_pcm(self, 5, 13, plain.pcm)
        for outer, listener, depths in (
                (-16, 16, (1, 0, 0, 2/3, 2/3)),
                (1, None, (.5, 17/32, 17/32, 49/96, 49/96)),
                (None, -1, (15/32, .5, .5, 23/48, 23/48))):
            table = layout_trim([(None, None, None, outer, listener)]*9)
            block, = decode(direct_frame(5, 0, oamd=bits([(1, 1)] + table + fields)))
            self.assertEqual(block.pcm, plain.pcm)
            self.assertEqual(len(block.object_updates), len(depths))
            for u, y in zip(block.object_updates, depths):
                self.assertAlmostEqual(u.y, y, delta=1e-15)
            self.render(block, *(routes(0, y, z/15) for y, z in zip(depths, heights)))

        # A pull to the front cannot repair a warp outside the room.
        table = layout_trim([(None, None, None, None, -16)]*9, warp=True)
        moved = timing(0, (0, 0)) + zone_point(0, 32, 0, 0)
        with self.assertRaises(ooa.Error) as outside:
            decode(direct_frame(1, 0, oamd=bits([(1, 1)] + table + moved)))
        self.assertEqual(outside.exception.status_name, 'unsupported')

    def test_balance_before_screen_and_trim(self):
        # The source is at listener height. Its screen projection changes
        # height, but the opposite top-plane balance has no influence.
        screen = Ac4Screen(.6, .625, .5, .375)
        update = timing(0, (0, 0)) + point(anchors((7, 2)), mask=0, snap=True)

        def signal(listener):
            table = layout_trim([(0, 8, 14, -16, listener)]*9)
            return direct_frame(1, 0, oamd=bits([(1, 1)] + table + update))

        y = 1/16
        x, z = .5 + .1*(1-y), .625*(1-y)
        stereo_gain = 10**((6*.5625 - 6/8)/20)
        upper_gain = 10**((-15*z - 6/8)/20)
        for layout, gain, vector in (('2.0', stereo_gain, pair(x)), ('5.1.4', upper_gain, routes(x, y, z))):
            with self.assertRaises(ooa.Error) as missing:
                decode(signal(1), trim_layout=layout)
            self.assertEqual(missing.exception.status_name, 'unsupported')
            block, = decode(signal(1), trim_layout=layout, trim_screen=screen)
            self.assertEqual(block.object_updates[0].y, y)
            self.assertAlmostEqual(block.object_updates[0].gain, gain, delta=1e-15)
            self.render(block, tuple(gain*v for v in vector), layout=layout, screen=screen)
            # At the rear wall the blend is zero for any playback screen.
            rear, = decode(signal(16), trim_layout=layout)
            self.assertEqual(rear.object_updates[0].y, 1)
            self.assertAlmostEqual(rear.object_updates[0].gain, 10**(-6/20), delta=1e-15)

    def test_balance_history_and_ramp(self):
        table = layout_trim([(None, 8, None, None, 4)]*9, warp=True)
        start = point([(2, 2)], x=0, y=7, gain=20)
        exempt = [(3, 3), (1, 1), (0, 4), (0x80, 8)]
        reuse = [(6, 4)]
        changes = (start, None, move(0, 1, 0, (None, 1, None)), exempt, reuse, reuse)
        units = []
        for i, data in enumerate(changes):
            header = [(1, 1)] + table if i < 5 else [(0, 1)]
            updates = timing(0) if data is None else timing(0, (0, int(i == 0))) + data
            units.append(direct_frame(1, i, index=INDEX, independent=i == 0, oamd=bits(header + updates)))

        # First target reaches full gain in the second AU. The delta
        # refines Y to (8+2/5)/62. One exemption leaves only global warp.
        y0, y2 = 26/62, 281/620
        depths = (y0, y0, y2, 84/310, y2, 42/310)
        levels = [10**((-6 - (12*y if i in (0, 1, 2, 4) else 0))/20) for i, y in enumerate(depths)]
        for qmf in ((False, True) if args.objects else (False,)):
            blocks = decode(*units, direct_qmf=qmf)
            self.assertEqual(len(blocks), 6)
            self.assertFalse(blocks[1].object_updates)
            for i, block in enumerate(blocks):
                if i == 1:
                    continue
                u, = block.object_updates
                self.assertAlmostEqual(u.y, depths[i], delta=1e-15)
                self.assertAlmostEqual(u.gain, levels[i], delta=1e-15)
            if library.can_render_adm_allocentric():
                mixes = list(render_objects(library, blocks, layout='5.1'))
                self.assertEqual(len(mixes), len(blocks))
                for block, mix, y, level in zip(blocks, mixes, depths, levels):
                    self.assertEqual((len(mix.planes), mix.sample_count), (6, block.frames))
                    for ch, (plane, weight) in enumerate(zip(mix.planes, routes(0, y, 0))):
                        for n, (sample, raw) in enumerate(zip(plane, block.pcm)):
                            ramp = min(1, (block.start_sample+n+1)/513)
                            self.assertAlmostEqual(sample, raw*level*weight*ramp, delta=2e-8, msg=ch)

    def test_trim_for_named_layouts(self):
        # Each surround code is unique. Y=1, Z=0 reaches both the
        # default ceiling and the entire custom surround attenuation.
        fields = timing(0, (0, 0)) + zone_point(0, 62, 0, 0)
        plain = direct_frame(1, 0, oamd=bits([(0, 1)] + fields))
        table = layout_trim([(None, code, None) for code in range(4, 13)])
        custom = direct_frame(1, 0, oamd=bits([(1, 1)] + table + fields))
        reference, = decode(plain)
        check_pcm(self, 1, 13, reference.pcm)
        with self.assertRaises(ooa.Error) as failure:
            decode(custom)
        self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['stage']),
                         ('unsupported', 'oamd'))
        for layout, width, left, default_db, custom_db in (
                ('2.0', 2, 0, -4.5, -.75), ('5.1', 6, 4, -3, -1.5),
                ('7.1', 8, 6, -1.5, -3), ('9.1', 10, 6, -1.5, -3),
                ('5.1.2', 8, 4, -2.25, -6), ('5.1.2-top-front', 8, 4, -2.25, -6),
                ('7.1.2', 10, 6, -.75, -7.5), ('9.1.2', 12, 6, -.75, -7.5),
                ('5.1.4', 10, 4, -1.5, -10.5), ('5.1.6', 12, 4, -1.5, -10.5),
                ('7.1.4', 12, 6, 0, -12), ('7.1.6', 14, 6, 0, -12),
                ('9.1.4', 14, 6, 0, -12), ('9.1.6', 16, 6, 0, -12)):
            for signal, db in ((plain, default_db), (custom, custom_db)):
                with self.subTest(layout=layout, db=db):
                    block, = decode(signal, trim_layout=layout)
                    self.assertEqual((block.trim_layout, block.pcm), (layout, reference.pcm))
                    self.assertAlmostEqual(block.object_updates[0].gain, 10**(db/20), delta=1e-15)
                    self.render(block, tuple(10**(db/20) if ch == left else 0 for ch in range(width)), layout=layout)

    def test_stereo_centre_trim(self):
        # The second point is in the transition region, with Z=1/15
        # dominating Y. Only stereo gets the +6 dB centre term.
        common = layout_trim([(0, 8, 14)]*9)
        fields = timing(0, (0, 0)) + point([(2, 2)], gain=20)
        fields += point([(2, 2)], y=3, z=1) + point([(2, 2)], y=31)
        unit = direct_frame(3, 0, oamd=bits([(1, 1)] + common + fields))
        for layout, boost in (('2.0', 6), ('5.1.4', 0)):
            block, = decode(unit, trim_layout=layout)
            dbs = (-6 + boost, boost*5/6 - 6*6/62 - 1, -6)
            sends = []
            for u, db in zip(block.object_updates, dbs):
                self.assertAlmostEqual(u.gain, 10**(db/20), delta=1e-15)
                weights = pair(.5) if boost else routes(.5, u.y, u.z)
                sends.append(tuple(w*10**(db/20) for w in weights))
            self.render(block, *sends, layout=layout)

    def test_layout_trim_geometry_and_target(self):
        # On a layout with upper speakers an elevation ban resets Z
        # before trim. Horizontal layouts retain the coded height.
        fields = timing(0, (0, 0)) + zone_point(0, 0, -9, 0, height=False)
        unit = direct_frame(1, 0, oamd=bits([(0b11010, 5), (0x80, 8)] + fields))
        for layout, db in (('5.1.4', 0), ('5.1', -1.5)):
            block, = decode(unit, trim_layout=layout)
            self.assertAlmostEqual(block.object_updates[0].gain, 10**(db/20), delta=1e-15)
            with self.assertRaises(ValueError):
                next(render_objects(library, [block], layout='2.0'))
        for options in ({}, dict(direct_objects=True), dict(ajoc='core')):
            with self.assertRaises(ValueError):
                library.ac4_reader(trim_layout='5.1', **options)
        for invalid in ('binaural', 'unknown'):
            with self.assertRaises(ValueError):
                library.ac4_reader(trim_layout=invalid, **DIRECT)
        # Screen anchoring cancels snap. Stereo centre trim still needs
        # the host's screen, while the 5.1 configuration disables trim.
        table = layout_trim([(0, None, None)] + ['off']*8)
        data = point(anchors((7, 2)), mask=0, snap=True)
        signal = direct_frame(1, 0, oamd=bits([(1, 1)] + table + timing(0, (0, 0)) + data))
        with self.assertRaises(ooa.Error) as failure:
            decode(signal, trim_layout='2.0')
        self.assertEqual(failure.exception.status_name, 'unsupported')
        block, = decode(signal, trim_layout='5.1')
        self.assertEqual(block.object_updates[0].gain, 1)
        # Stereo retains Z=0 even when the screen is elevated.
        # The +6 dB centre term falls to half at X=.6, then to zero.
        for x, db in ((.5, 6), (.6, 3), (.75, 0)):
            screen = Ac4Screen(x, .625, .5, .375)
            stereo, = decode(signal, trim_layout='2.0', trim_screen=screen)
            self.assertEqual((stereo.trim_screen, stereo.pcm), (screen, block.pcm))
            self.assertAlmostEqual(stereo.object_updates[0].gain, 10**(db/20), delta=1e-15)
            self.render(stereo, tuple(s*10**(db/20) for s in pair(x)), layout='2.0')

    def test_screen_trim_after_warp_and_prediction(self):
        # Reuse the coded position and -6 dB gain, including a delta
        # and a one-update trim exemption. Screen scaling follows warp.
        screen = Ac4Screen(.75, .625, .5, .375)
        common = common_trim(surround=8, height=14, warp=True)
        start = point(anchors((3, 1)), x=0, y=7, z=6, gain=20, mask=0, snap=True)
        controls = (start, move(2, 1, 1), [(3, 3), (1, 1), (0, 4), (0x80, 8)], [(6, 4)])

        def units(prefix):
            return [direct_frame(1, i, index=INDEX, independent=i == 0,
                                 oamd=bits(prefix + timing(0, (0, 0)) + fields))
                    for i, fields in enumerate(controls)]

        encoded = units([(1, 1)] + common)
        for qmf in ((False, True) if args.objects else (False,)):
            plain = decode(*units([(0, 1)]), direct_qmf=qmf)
            with library.ac4_reader(**DIRECT, direct_qmf=qmf, bind_anchors=True,
                                    trim_layout='5.1.4', trim_screen=screen) as reader:
                blocks = list(reader.decode(encoded))
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(encoded)), blocks)
            self.assertEqual(len(blocks), 4)
            vectors = []
            for i, block in enumerate(blocks):
                self.assertEqual(block.pcm, plain[i].pcm)
                u, = block.object_updates
                x, y, z = (2/62, 16/62, 7/15) if i else (0, 14/62, 6/15)
                self.assertEqual((u.x, u.y, u.z, u.snap), (x, y, z, True))
                t = .5*(1-math.sqrt(y))
                sx, sz = x + .5*t*(1-x), z + .625*t*(1-z)
                db = -6 if i == 2 else -6 - 12*y - 15*sz
                gain = 10**(db/20)
                self.assertAlmostEqual(u.gain, gain, delta=1e-15)
                vectors.append(tuple(gain*s for s in routes(sx, y, sz)))
            if library.can_render_adm_allocentric():
                outputs = list(render_objects(library, blocks, layout='5.1.4', screen=screen,
                                              oamd_advance_samples=17))
                self.assertEqual(len(outputs), 4)
                for i, (block, output) in enumerate(zip(blocks, outputs)):
                    self.check_mix(block, output, vectors[i], end=-17)
                    self.check_mix(block, output, vectors[min(i+1, 3)], start=block.frames-17)

    def test_screen_trim_playback(self):
        # The two programs transmit the same point and use different
        # playback screens. With no explicit table, trim uses |Z|.
        data = point(anchors((7, 2)), x=0, mask=0, snap=True)
        units = [direct(1, i, INDEX, properties=timing(0, (0, 0)) + ([(6, 4)] if i else data))
                 for i in range(3)]
        a, b = Ac4Screen(.75, .625, .5, .375), Ac4Screen(.25, -.5, .5, .5)
        modes = {key: dict(**DIRECT, bind_anchors=True, trim_layout='5.1.4', trim_screen=screen)
                 for key, screen in zip(IDS, (a, b))}
        with library.ac4_playback(modes) as playback:
            stream = playback.decode(packets((units, units), (1, 1)))
            intervals = []
            for key in (*IDS, IDS[0]):
                playback.select(key)
                intervals.append(next(stream))
            self.assertEqual(list(stream), [])
        for interval in intervals:
            for key, z in zip(IDS, (.625, -.5)):
                block, = interval.programs[key]
                self.assertEqual(block.trim_screen, modes[key]['trim_screen'])
                self.assertAlmostEqual(block.object_updates[0].gain,
                                       10**(-1.5*(abs(z)-.2)/.8/20), delta=1e-15)
        if library.can_render_adm_allocentric():
            out = list(render_playback(library, intervals, layout='5.1.4', oamd_advance_samples={IDS[0]: 17}))
            self.assertEqual(len(out), 3)
            for interval, output, (x, z) in zip(intervals, out, ((.5, .625), (0, -.5), (.5, .625))):
                gain = 10**(-1.5*(abs(z)-.2)/.8/20)
                self.check_mix(interval.selected[0], output, tuple(gain*s for s in routes(x, 0, z)))
            # An unselected program and a pending update from the next
            # audio frame are both checked before the first audible sample.
            with self.assertRaises(ValueError):
                next(render_playback(library, intervals, layout='5.1.4', screen=a))
            future = replace(intervals[1].programs[IDS[0]][0], trim_screen=b)
            with self.assertRaises(ValueError):
                next(render_objects(library, [intervals[0].selected[0], future],
                                    layout='5.1.4', oamd_advance_samples=17))

    def test_trim_uses_the_snapped_speaker(self):
        # Centre +6, surround -6, height -15 dB. The first tie is
        # between stereo speakers and the next between L and Ls.
        for layout, channels, x, y, z, mask, elevation, warp, dest, db in (
                ('2.0', 2, 31, 0, 0, 5, True, False, 0, 0),
                ('5.1.4', 10, 0, 31, 7, 0, True, False, 0, 0),
                ('5.1.4', 10, 0, 31, 8, 0, True, False, 6, -15),
                ('5.1.4', 10, 0, 21, 8, 0, True, True, 8, -21),
                ('5.1.4', 10, 0, 21, 8, 0, False, True, 4, -6),
                ('5.1.4', 10, 0, 21, 8, 4, True, True, 0, 0),
                ('7.1', 8, 35, 27, 0, 0, True, False, 2, 0),
                ('7.1', 8, 35, 28, 0, 0, True, False, 5, -6),
                ('9.1.6', 16, 0, 35, 0, 6, True, False, 8, -6*(1-.414214))):
            with self.subTest(layout=layout, destination=dest):
                table = layout_trim([(0, 8, 14)]*9, warp=warp)
                fields = timing(0, (0, 0)) + zone_point(x, y, z, mask, elevation, snap=True)
                unit = direct_frame(1, 0, oamd=bits([(1, 1)] + table + fields))
                with library.ac4_reader(**DIRECT, bind_zones=True, trim_layout=layout) as reader:
                    block, = reader.decode([unit])
                u, = block.object_updates
                # The host panner receives position after warp, before snap.
                self.assertEqual((u.x, u.y, u.z, u.snap), (x/62, (1+warp)*y/62, z/15, True))
                gain = 10**(db/20)
                self.assertAlmostEqual(u.gain, gain, delta=1e-15)
                self.render(block, tuple(gain if i == dest else 0 for i in range(channels)), layout=layout)

    def test_snap_trim_prediction_and_reset(self):
        # A one-step Y delta crosses the boundary from L to Ls.
        # Applying the delta to snapped coordinates would keep L active.
        data = (zone_point(0, 31, 0, 0, snap=True), move(0, 1, 0),
                [(3, 3), (1, 1), (0, 4), (0x80, 8)], [(6, 4)])
        units = [direct(1, i, INDEX, properties=timing(0, (0, 0)) + fields)
                 for i, fields in enumerate(data)]
        for qmf in ((False, True) if args.objects else (False,)):
            with library.ac4_reader(**DIRECT, bind_zones=True, direct_qmf=qmf, trim_layout='5.1.4') as reader:
                blocks = list(reader.decode(units))
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(units)), blocks)
            self.assertEqual(len(blocks), 4)
            rear = 10**(-1.5/20)
            for i, (block, gain) in enumerate(zip(blocks, (1, rear, 1, rear))):
                u, = block.object_updates
                self.assertEqual(u.y, (31 if i == 0 else 32)/62)
                self.assertAlmostEqual(u.gain, gain, delta=1e-15)
            if library.can_render_adm_allocentric():
                outputs = list(render_objects(library, blocks, layout='5.1.4'))
                self.assertEqual(len(outputs), 4)
                for i, (block, out, gain) in enumerate(zip(blocks, outputs, (1, rear, 1, rear))):
                    self.check_mix(block, out, tuple(gain if ch == (4 if i else 0) else 0 for ch in range(10)))

    def test_trim_needs_playback_coordinates(self):
        def signal(data, **controls):
            header = [(1, 1)] + common_trim(**controls)
            return direct_frame(1, 0, oamd=bits(header + timing(0, (0, 0)) + data))

        # Leave b_add_table_data for each case to choose. zone_point
        # packs it together with the default-other-properties flag.
        anchored = point(anchors((7, 2))[:-1], x=13, y=17, z=4, mask=0, snap=True)
        snapped = zone_point(13, 17, 4, 0, snap=True)[:-1] + [(1, 1)]
        flat = zone_point(13, 17, 4, 0, height=False)[:-1] + [(1, 1)]
        for data in (anchored, snapped, flat):
            with self.assertRaises(ooa.Error) as error:
                decode(signal(data + [(0, 1)], height=8))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']), ('unsupported', 'oamd'))
            exempt = data + [(1, 1), (0, 4), (0x80, 8)]
            block, = decode(signal(exempt, height=8))
            self.assertEqual(block.object_updates[0].gain, 1)
        # A muted point needs no target to compute its zero amplitude.
        muted = [(0b00010, 5)] + snapped[1:] + [(0, 1)]
        block, = decode(signal(muted, height=8))
        self.assertEqual((block.object_updates[0].gain, block.object_updates[0].snap), (0, True))
        # Screen anchoring cancels snap and preserves Y. With a surround
        # coefficient alone, no speaker geometry enters the gain.
        block, = decode(signal(anchored + [(0, 1)], surround=8))
        self.assertAlmostEqual(block.object_updates[0].gain, 10**(-6*34/62/20), delta=1e-15)

    def test_default_trim_uses_selected_objects(self):
        if not args.objects:
            self.skipTest('requires A-JOC tables')
        # Core snaps to Ls. Full uses its own two points.
        # The first reaches the limit before its screen can affect Z.
        # The second adds a partial height term to the Y contribution.
        down = timing(0, (0, 0)) + zone_point(0, 32, 0, 0, snap=True)
        up = [(1, 2)] + point(anchors((7, 2)), x=62, y=42) + zone_point(0, 10, -6, 0)
        unit = packet(1, False, 0, wet=True, dmx=down, umx=up)
        core, = decode(unit, ajoc='adaptive_core', trim_layout='5.1.4')
        self.assertAlmostEqual(core.object_updates[0].gain, 10**(-1.5/20), delta=1e-15)
        self.render(core, (0, 0, 0, 0, 10**(-1.5/20), 0, 0, 0, 0, 0))
        block, = decode(unit, ajoc='adaptive', trim_layout='5.1.4')
        expected = (10**(-1.5/20), 10**(-1.5*(10/62/.6 + .25)/20))
        for update, gain in zip(block.object_updates, expected):
            self.assertAlmostEqual(update.gain, gain, delta=1e-15)
        self.render(block, *(tuple(gain*v for v in row) for gain, row in
                             zip(expected, (routes(1, 42/62, 0), routes(0, 10/62, 0)))))

    def test_fragmented_snap_trim_on_the_selected_ajoc_stage(self):
        if not args.objects:
            self.skipTest('requires A-JOC tables')
        from fixtures.ac4_hfr import fragment

        low = [(2, 3)]  # LFE basic properties only.
        down = timing(0, (0, 0)) + low + zone_point(0, 20, 0, 0, snap=True)
        up = [(1, 2)] + low + zone_point(0, 8, 11, 0, snap=True) + zone_point(62, 21, 13, 0, snap=True)

        def encode(common):
            unit = packet(1, True, 0, index=3, wet=True, common=common, dmx=down, umx=up)
            return fragment(unit, INDEX, 4, 0, common_bits=sum(width for _, width in common))

        # The third fragment supplies the warp and the trim. Downmix
        # snaps to Ls. Full snaps to Tfl and Trr with LFE bypassed.
        plain = encode([(4, 3)])
        parts = list(plain)
        parts[2] = encode(common_trim(surround=8, height=14, warp=True))[2]
        for mode, sends in (('adaptive_core', ((3, 0), (4, -6))), ('adaptive', ((3, 0), (6, -15), (9, -21)))):
            with self.subTest(mode=mode):
                original, = decode(*plain, ajoc=mode, hfr=True)
                block, = decode(*parts, ajoc=mode, hfr=True, trim_layout='5.1.4')
                self.assertEqual((block.frames, block.pcm), (1601, original.pcm))
                self.assertEqual(len(block.object_updates), len(sends))
                vectors = []
                for u, (channel, db) in zip(block.object_updates, sends):
                    gain = 10**(db/20)
                    self.assertAlmostEqual(u.gain, gain, delta=1e-15)
                    vectors.append(tuple(gain if ch == channel else 0 for ch in range(10)))
                self.render(block, *vectors)

    def test_fragmented_balance_on_the_selected_ajoc_stage(self):
        if not args.objects:
            self.skipTest('requires A-JOC tables')
        from fixtures.ac4_hfr import fragment

        low = [(2, 3)]
        down = timing(0, (0, 0)) + low + zone_point(0, 0, 0, 0, snap=True)
        up = [(1, 2)] + low + zone_point(0, 62, 15, 0, snap=True)
        up += zone_point(62, 62, 15, 0, height=False, snap=True)

        def encode(common):
            unit = packet(1, True, 0, index=3, wet=True, common=common, dmx=down, umx=up)
            return fragment(unit, INDEX, 4, 0, common_bits=sum(width for _, width in common))

        # Only row 7 is active. The downmix point moves to Ls. Both
        # upper points move forward before the second forbids elevation.
        rows = ['off']*7 + [(None, 8, 14, -16, 16), 'off']
        plain = encode([(4, 3)])
        parts = list(plain)
        parts[2] = encode(layout_trim(rows))[2]
        for mode, sends in (('adaptive_core', ((3, 0), (4, -6))), ('adaptive', ((3, 0), (6, -15), (1, 0)))):
            original, = decode(*plain, ajoc=mode, hfr=True)
            block, = decode(*parts, ajoc=mode, hfr=True, trim_layout='5.1.4')
            self.assertEqual((block.frames, block.pcm), (1601, original.pcm))
            self.assertEqual(block.object_updates[0], original.object_updates[0])
            self.assertEqual([u.y for u in block.object_updates[1:]], [1] if mode == 'adaptive_core' else [0, 0])
            self.render(block, *(tuple(10**(db/20) if ch == dest else 0 for ch in range(10))
                                 for dest, db in sends))

        with self.assertRaises(ooa.Error) as unbound:
            decode(*parts, ajoc='adaptive', hfr=True)
        self.assertEqual(unbound.exception.status_name, 'unsupported')
        # A difference in listener direction matters even if the output
        # row has no adjustment for the currently selected layout.
        rows[7] = (None, 8, 14, -16, -16)
        parts[3] = encode(layout_trim(rows))[3]
        with self.assertRaises(ooa.Error) as conflict:
            decode(*parts, ajoc='adaptive', hfr=True, trim_layout='5.1')
        self.assertEqual(conflict.exception.status_name, 'corrupt')

    def test_fragmented_screen_trim_and_height_ban(self):
        if not args.objects:
            self.skipTest('requires A-JOC tables')
        from fixtures.ac4_hfr import fragment

        # Half-strength downmix anchor. Both Full points use the full
        # screen factor, but the second forbids elevation after scaling.
        low = [(2, 3)]
        down = timing(0, (0, 0)) + low + point(anchors((3, 2)), x=0)
        right = zone_point(62, 0, 9, 0, height=False, snap=True)[:-1] + anchors((7, 2))
        up = [(1, 2)] + low + point(anchors((7, 2)), x=0) + right
        common = common_trim(height=8)
        unit = packet(1, True, 0, index=3, wet=True, common=common, dmx=down, umx=up)
        parts = fragment(unit, INDEX, 4, 0, common_bits=sum(width for _, width in common))
        screen = Ac4Screen(.5, .5, .5, .5)
        for mode, points in (('adaptive_core', ((.125, .25),)), ('adaptive', ((.25, .5), (.75, 0)))):
            with self.assertRaises(ooa.Error) as missing:
                decode(*parts, ajoc=mode, hfr=True, trim_layout='5.1.4')
            self.assertEqual(missing.exception.status_name, 'unsupported')
            block, = decode(*parts, ajoc=mode, hfr=True, trim_layout='5.1.4', trim_screen=screen)
            self.assertEqual((block.frames, block.rate_fraction, block.object_updates[0].gain), (1601, 4, 1))
            vectors = [(0, 0, 0, 1, 0, 0, 0, 0, 0, 0)]
            for u, (x, z) in zip(block.object_updates[1:], points):
                gain = 10**(-6*z/20)
                self.assertAlmostEqual(u.gain, gain, delta=1e-15)
                vectors.append(tuple(gain*s for s in routes(x, 0, z)))
            self.render(block, *vectors)

    def test_distance_and_snap(self):
        # A distance by itself preserves snap even with custom geometry.
        screen = Ac4Screen(.25, -.5, .5, .5)
        reference, = decode(direct(1, 0, 13))
        for code, distance in [*enumerate(DISTANCES), (math.inf, math.inf)]:
            fields = timing(0, (0, 0)) + point(anchors(distance=code), x=19, mask=0, snap=True)
            block, = decode(direct(1, 0, 13, properties=fields))
            self.assertEqual(values(block.object_updates[0]), (0, 0, distance))
            self.assertEqual(block.pcm, reference.pcm)
            self.render(block, (0, 0, 1, 0, 0, 0), layout='5.1', screen=screen)
        # Even an implicit room-sized screen cancels snap. Distance has
        # no contribution to gain, including at infinity.
        for distance in (None, 0, math.inf):
            data = anchors((0, 0), distance)
            fields = timing(0, (0, 0)) + point(data, x=19, mask=0, snap=True)
            block, = decode(direct(1, 0, 13, properties=fields))
            self.render(block, routes(19/62, 0, 0))

    def test_screen_before_extent(self):
        # With y=12/62 the factor is 50/62. A centred screen of width
        # .256 maps x=1/62 to 19/62, the EAR reference in ac4_width.py.
        data = anchors((7, 2), math.inf, width=XYZ, divergence=1)
        fields = timing(0, (0, 0)) + point(data, x=1, y=12, z=7, mask=4, snap=True, gain=20)
        block, = decode(direct(1, 0, 13, properties=fields))
        u, = block.object_updates
        self.assertEqual((u.width, u.divergence, u.zone_mask, u.snap),
                         (tuple(v/31 for v in XYZ), .608529, 4, True))
        self.assertEqual(values(u), (1, 1, math.inf))
        vector = tuple(v*10**(-6/20) for v in FRONT) + (0,)*7
        self.render(block, vector, screen=Ac4Screen(.5, 0, .256, 1))
        # Map Z from 0 to the same 7/15 before trim and extent. The
        # screen-only zone restricts the panner to L/R/C, and trim
        # uses the full 5.1.4 layout's default limit.
        screen = Ac4Screen(.5, 7/15*62/50, .256, .375)
        fields = timing(0, (0, 0)) + point(data, x=1, y=12, z=0, mask=4, snap=True, gain=20)
        linked, = decode(direct(1, 0, 13, properties=fields), trim_layout='5.1.4', trim_screen=screen)
        db = -1.5*(12/62/.6 + (7/15-.2)/.8)
        self.render(linked, tuple(v*10**(db/20) for v in vector))

    def test_disabled_elevation_flattens_the_extent_after_screen_mapping(self):
        if not library.can_render_adm_allocentric():
            self.skipTest("requires speaker rendering")
        # Filtered top channels alone do not remove the Z contribution to
        # the panner's extent weights. Compare to the same source at Z=0.
        def source(z, anchor):
            group = zone_point(11, 12, z, 0, height=False)[:-1]
            group += anchors(anchor, width=(11, 5, 5))
            block, = decode(direct(1, 0, 13, properties=timing(0, (0, 0)) + group))
            self.assertEqual(block.object_updates[0].z, z / 15)
            return block

        flat, elevated, screen_linked = source(0, None), source(12, None), source(0, (7, 2))
        screen = Ac4Screen(.5, .5, 1, .5)
        for layout in ('5.1.2-top-front', '5.1.2', '5.1.4', '5.1.6', '7.1.2', '7.1.4',
                       '7.1.6', '9.1.2', '9.1.4', '9.1.6'):
            with self.subTest(layout=layout):
                ref, = render_objects(library, [flat], layout=layout)
                self.assertTrue(any(ref.planes[0]))
                for block in (elevated, screen_linked):
                    out, = render_objects(library, [block], layout=layout, screen=screen)
                    self.assertTrue(out.planes == ref.planes)

    def test_two_signals_and_group_reset(self):
        block, = decode(anchor_frame())
        check_pcm(self, 2, 3, block.pcm)
        self.assertEqual([(u.signal_index, u.sample_offset, values(u)) for u in block.object_updates],
                         [(0, 0, (.625, .5, 10)), (1, 0, (.5, 2, math.inf)),
                          (0, 32, (0, 0, 0)), (1, 32, (.5, 2, math.inf))])
        if library.can_render_adm_allocentric():
            # Only signal 0 restores snap. Signal 1 splits between L
            # and Tfl at one third of the height throughout the block.
            output, = render_objects(library, [block], layout='5.1.2-top-front')
            steady = (math.sqrt(.75), 0, 0, 0, 0, 0, .5, 0)
            self.check_mix(block, output, FRONT + (0,)*5, steady, end=32)
            self.check_mix(block, output, (0, 0, 1, 0, 0, 0, 0, 0), steady, start=32)

    def test_reuse_and_interrupted_ramp(self):
        # A position-only update carries anchors. A later distance-only
        # group clears screen and restores snap before the ramp ends.
        start = timing(15, (0, 0), (12, 1))
        start += point(anchors((7, 2), 0), x=0, mask=0, snap=True) + move(2, 0, 0, (0, None, None))
        end = timing(0, (0, 0), (8, 0)) + OTHER_ONLY + anchors(distance=15) + [(2, 2)]  # Inactive.
        units = [direct(1, n, INDEX, properties=p) for n, p in enumerate((start, timing(0), end))]
        for qmf in ((False, True) if library.capabilities()['ac4_direct_qmf'] else (False,)):
            blocks = decode(*units, direct_qmf=qmf)
            self.assertEqual([(b.start_sample+u.sample_offset, u.ramp_samples, u.x, values(u))
                              for b in blocks for u in b.object_updates],
                             [(15, 0, 0, (1, 1, 1.1)), (399, 512, 11/310, (1, 1, 1.1)),
                              (800, 0, 11/310, (0, 0, 50.1)), (1056, 0, .5, (0, 0, 0))])
            if not library.can_render_adm_allocentric():
                continue
            screen = Ac4Screen(.5, 0, .5, 1)
            outputs = list(render_objects(library, blocks, layout='2.0', screen=screen))
            self.assertEqual([o.sample_count for o in outputs], [400, 400, 401])
            for block, out in zip(blocks, outputs):
                for ch, (a, b) in enumerate(zip(pair(.25), pair(.25+11/620))):
                    for i, source in enumerate(block.pcm):
                        t = block.start_sample+i
                        gain = a + (b-a)*max(0, t-398)/513
                        if t >= 800:
                            gain = float(ch == 0)
                        if t < 15 or t >= 1056:
                            gain = 0
                        self.assertAlmostEqual(out.planes[ch][i], source*gain, delta=2e-9)

    def test_truncated_fields_and_recovery(self):
        first = direct(1, 0, INDEX, properties=timing(0, (0, 0)) + point(anchors((0, 0), math.inf)))
        with library.ac4_reader(**DIRECT, bind_anchors=True) as reader:
            for mask in (2, 4):
                # Zero-offset timing leaves three bits after the mask. The
                # depth or finite distance would run into the audio payload.
                fields = [(0b10, 2), (1, 3), (0, 8)] + OTHER_ONLY + [(0, 1), (mask, 4)]
                self.assertEqual(reader.push(first), (len(first), None))
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(direct(1, 1, INDEX, properties=fields))
                diag = failure.exception.diagnostic
                self.assertEqual((failure.exception.status_name, diag['stage'], diag['byte'], diag['access_unit']),
                                 ('corrupt', 'oamd', len(first), 1))
                reader.reset(epoch=9)
            fresh = direct(1, 0, INDEX, properties=timing(0, (0, 0)) + point(anchors((7, 3))))
            block, = reader.decode([fresh[:2], fresh[2:]])
            self.assertIs(reader.finish(), ooa.END)
        self.assertEqual((block.epoch, block.access_unit, block.start_sample, values(block.object_updates[0])),
                         (9, 0, 0, (1, 2, 0)))

    def test_fragmented_playback(self):
        # ID 33 changes anchors on every AU. ID 1 assembles four fragments
        # per AU and sets its sole target while that bus is unselected.
        short, long = [], []
        for i in range(12):
            data = anchors((i % 7, 2), i)
            fields = point(data, x=0) if i == 0 else OTHER_ONLY + data
            short.append(direct(1, i, INDEX, properties=timing(0, (0, 0)) + fields))
        for i in range(3):
            fields = timing(0) if i else timing(0, (0, 0)) + point(anchors((7, 1), math.inf), x=62)
            long.append(direct(1, i, RATES[INDEX, 4], properties=fields))
        modes = {key: dict(**DIRECT, hfr=True, bind_anchors=True) for key in IDS}
        with library.ac4_playback(modes) as playback:
            stream = playback.decode(packets((short, long), (1, 4)))
            intervals = []
            for key in (IDS[0], IDS[1], IDS[0]):
                playback.select(key)
                intervals.append(next(stream))
            self.assertEqual(list(stream), [])
        self.assertEqual([len(i.selected) for i in intervals], [4, 1, 4])
        queued = [block for i in intervals for block in i.programs[IDS[0]]]
        self.assertEqual([values(b.object_updates[0]) for b in queued],
                         [((i % 7 + 1)/8, 1, DISTANCES[i]) for i in range(12)])
        delayed = [i.programs[IDS[1]][0] for i in intervals]
        self.assertEqual([(b.access_unit, b.rate_fraction, len(b.object_updates)) for b in delayed],
                         [(0, 4, 1), (4, 4, 0), (8, 4, 0)])
        self.assertEqual(values(delayed[0].object_updates[0]), (1, .5, math.inf))
        if library.can_render_adm_allocentric():
            screen = Ac4Screen(.375, 0, .5, 1)
            audio = list(render_playback(library, intervals, layout='2.0', screen=screen))
            self.assertEqual(len(audio), 9)
            selected = [b for i in intervals for b in i.selected]
            for block, output in zip(selected, audio):
                x = .625 if block.rate_fraction == 4 else (block.access_unit % 7 + 1)/64
                self.check_mix(block, output, pair(x))

    def test_ajoc(self):
        if not args.objects:
            self.skipTest('requires A-JOC tables')
        # Two schedules share timing. Each schedule has its own first
        # dynamic object, and both keep the LFE out of screen scaling.
        lfe = [(2, 3)]
        left = point(anchors((3, 2), 4), x=0)
        down = timing(0, (0, 0)) + lfe + left
        up = [(1, 2)] + lfe + point(anchors((7, 1)), x=62) + point(anchors(distance=math.inf), x=0)
        unit = packet(1, True, 0, wet=True, dmx=down, umx=up)
        hold = packet(1, True, 1, wet=True, dmx=timing(0, (0, 0)) + lfe + [(6, 4)],
                      umx=[(1, 2)] + lfe + [(6, 4)]*2)
        screen = Ac4Screen(.5, .5, .5, .5)
        direct_lfe = (0, 0, 0, 1, 0, 0, 0, 0, 0, 0)
        for mode, expected, vectors in (
                ('adaptive_core', [(.5, 1, 2.5)], [routes(.125, 0, .25)]),
                ('adaptive', [(1, .5, 0), (0, 0, math.inf)], [routes(.75, 0, .5), routes(0, 0, 0)])):
            blocks = decode(unit, hold, ajoc=mode)
            self.assertEqual(len(blocks), 2)
            for block in blocks:
                self.assertTrue(block.lfe_first)
                self.assertEqual(list(map(values, block.object_updates)), [(0, 0, 0), *expected])
            if library.can_render_adm_allocentric():
                out = list(render_objects(library, blocks, layout='5.1.4', screen=screen))
                self.assertEqual(len(out), 2)
                for block, output in zip(blocks, out):
                    self.check_mix(block, output, direct_lfe, *vectors)
        static = frame(3, 0, objects=1, update_fields=timing(0, (0, 0)) + left)
        for mode in ('objects', 'wet'):
            block, = decode(static, ajoc=mode)
            self.assertEqual(values(block.object_updates[0]), (.5, 1, 2.5))
            self.render(block, routes(.125, 0, .25), screen=screen)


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
    from ooa.ac4_scene import Ac4Screen, render_objects, render_playback
    library = ooa.Library(args.library)
    unittest.main(argv=sys.argv[:1])
