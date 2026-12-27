# SPDX-License-Identifier: Apache-2.0
"""Dry MPEG-H spread decoding, independent OAM targets and projected loudspeaker PCM."""
import math
import sys
import unittest

from fixtures import mpegh_oam as oam, mpegh_spread as spread
from fixtures.mpegh_bed import compare
from fixtures.mpegh_fd import N, align
from mpegh_oam import ObjectFile
from mpegh_bed import mhas
from mpegh_fd_cli import history_with_extension
from mpegh_mp4 import SYNC, packet


PROFILE = 'mpegh-oam-spread'
ZERO, MAX = (0., 0., 0.), (180., 90., 15.5)
PARTIAL = (25.5, 9., (2**(1/3) - 1)/2)
MEDIUM = (60., 60., 1.5)
# Paired targets before the first sample and after samples 255, 767 and 1023.
START, SWAP, END = (ZERO, MAX), (MAX, ZERO), (PARTIAL, MEDIUM)
STATES = ((START, START, SWAP, SWAP), (SWAP, START, END, END))
EDGES = (0, 256, 768, N)


class SpreadCli(ObjectFile):
    def test_dry_signals(self):
        cases = ((spread.single(120), True, [(x,) for x, _ in oam.reference()[:N]], ['X']),
                 (spread.priority_pair(), False, oam.reference(), ['X', 'Y']),
                 (spread.pair(), False, oam.reference(True), ['L', 'R', 'X', 'Y']))
        for vector, uniform, expected, signals in cases:
            with self.subTest(uniform=uniform, signals=signals):
                data = mhas(*vector)
                report, pcm = self.decode(data, profile=PROFILE)
                self.assertIs(report['uniform_spread'], uniform)
                self.assertEqual(report['profile'], 'mpegh_oam_fd')
                self.assertEqual((report['channels'], report['frames']), (len(signals), len(expected)))
                bed = signals.index('X')
                self.assertEqual((report['bed_channels'], report['object_count']), (bed, len(signals)-bed))
                compare('spread', pcm, expected, speakers=signals)
                self.decode(data, reject=True)

    def test_mixed_spread_modes(self):
        # A front bed precedes two objects on a short clock and one on
        # the AU clock. JSON reports object order, independent of the bed.
        for pair in (True, False):
            with self.subTest(pair=pair):
                data = oam.grouped(bed=True, nonuniform=not pair, z_nonuniform=pair, uniform_width=18)
                report, pcm = self.decode(mhas(*data), profile=PROFILE)
                self.assertIsNone(report['uniform_spread'])
                self.assertEqual(report['object_uniform_spreads'], [pair, pair, not pair])
                compare('mixed', pcm, oam.grouped_reference(True), speakers=['L', 'R', 'X', 'Y', 'Z'])

    def test_point_compatibility_and_late_error(self):
        data = mhas(*spread.single(0))
        old, pcm = self.decode(data)
        new, current = self.decode(data, profile=PROFILE)
        self.assertIs(new.pop('uniform_spread'), True)
        self.assertEqual((new, current), (old, pcm))
        cfg, first, _ = spread.pair()
        payload = align('1' + spread.DELTA + '01' + spread.ABSOLUTE + '0')
        bad = oam.au(1, payload[:-1], True)
        self.decode(mhas(cfg, first, bad), profile=PROFILE, reject=True)


def decode(config, *aus, enabled=True):
    with library.mpegh_reader(objects=True, spread=enabled, input_mode='access_unit', raw_config=config) as reader:
        return list(reader.decode(aus))


class SpreadHost(unittest.TestCase):
    def test_opt_in(self):
        self.assertTrue(library.capabilities()['mpegh_fd_spread'])
        with self.assertRaises(TypeError):
            library.mpegh_reader(objects=True, spread=1)
        with self.assertRaises(ValueError):
            library.mpegh_reader(spread=True)
        for fields in ((1,), (0, 0, 0)):
            with self.assertRaises(ooa.Error) as failed:
                decode(*spread.single(*fields), enabled=False)
            self.assertEqual(failed.exception.status_name, 'unsupported')
        old, = decode(*spread.single(0), enabled=False)
        current, = decode(*spread.single(0))
        self.assertIsNone(old.uniform_spread)
        self.assertIs(current.uniform_spread, True)
        self.assertEqual(old.scene(), current.scene())

    def test_projection(self):
        for codes, raw, extent in (
                ((40,), (60., 0., 0.), (120., 120., 0.)),
                ((40, 0, 0), (60., 0., 0.), (120., 0., 0.)),
                ((0, 20, 0), (0., 60., 0.), (0., 120., 0.)),
                ((0, 0, 6), (0., 0., 1.5), (0., 0., 1.5)),
                ((120, 30, 15), MAX, (360., 180., 15.5)),
                ((120,), (180., 0., 0.), (360., 360., 0.))):
            with self.subTest(codes=codes):
                block, = decode(*spread.single(*codes))
                self.assertIs(block.uniform_spread, len(codes) == 1)
                update, = block.object_updates
                self.assertEqual((update.first.spread, update.last.spread), (raw, raw))
                self.assertEqual(update.first.radius, 2.)
                motion, = block.scene().updates
                self.assertEqual(motion.first.position, (30., 0., 1.))
                self.assertEqual((motion.first.extent, motion.last.extent), (extent, extent))

    def test_uniform_512(self):
        cfg = oam.config(sequence='S', step=512)
        point = '1' + spread.POSITION
        first = oam.au(0, align('1' + point + '0000000' + '1' + point + '1111000'), sequence='S')
        # A 9-bit change is capped at 8 bits for width. A fresh absolute
        # width follows immediately, without height or depth flags.
        delta = '00' '1' '111' '0000' '1' '10001000'
        absolute = '01' '1' + spread.POSITION + '0010001'
        second = oam.au(1, align('1' + delta + '1' + absolute), sequence='S')
        a, b = decode(cfg, first, second)
        for block, widths in ((a, (0., 0., 180.)), (b, (180., 0., 25.5))):
            self.assertIs(block.uniform_spread, True)
            self.assertEqual(len(block.object_updates), 2)
            for i, update in enumerate(block.object_updates):
                self.assertEqual((update.begin_sample, update.end_sample), (i*512, (i+1)*512))
                self.assertEqual(update.first.spread, (widths[i], 0., 0.))
                self.assertEqual(update.last.spread, (widths[i+1], 0., 0.))

    def test_object_order_and_subframes(self):
        cfg, first, second = spread.pair()
        with library.mpegh_reader(objects=True, spread=True, input_mode='access_unit', raw_config=cfg) as reader:
            a, b, restart = reader.decode((first, second, first))
            reader.reset()
            fresh, = reader.decode([first])
        # An independent AU supplies new targets. During continuous playback it
        # still ramps from the previous endpoint. A seek clears that history.
        self.assertEqual(fresh.object_updates, a.object_updates)
        self.assertNotEqual(restart.object_updates, a.object_updates)
        for block, states in zip((a, b, restart), (*STATES, (END, START, SWAP, SWAP))):
            self.assertIs(block.uniform_spread, False)
            self.assertEqual((block.speakers, block.object_count), (('L', 'R'), 2))
            self.assertEqual(len(block.object_updates), 6)
            for n, u in enumerate(block.object_updates):
                i, obj = divmod(n, 2)
                self.assertEqual((u.signal_index, u.begin_sample, u.end_sample), (obj+2, EDGES[i], EDGES[i+1]))
                for point, target in ((u.first, states[i][obj]), (u.last, states[i+1][obj])):
                    self.assertEqual(point.spread[:2], target[:2])
                    self.assertAlmostEqual(point.spread[2], target[2], places=12)

    def test_distinct_group_histories(self):
        cfg, a, b = oam.grouped(nonuniform=True, repeat_pair=False)
        with library.mpegh_reader(objects=True, spread=True, input_mode='access_unit', raw_config=cfg) as reader:
            first, second = reader.decode((a, b))
            reader.reset()
            fresh, = reader.decode([a])
        self.assertEqual(first.object_updates, fresh.object_updates)
        self.assertEqual(first.pcm, fresh.pcm)
        self.assertFalse(second.uniform_spread)
        # X and Y share a fixed spread. X changes position and gain while
        # the single object silently repeats its own nonuniform extent.
        x, y, z = second.object_updates
        self.assertEqual((x.signal_index, y.signal_index, z.signal_index), (0, 1, 2))
        self.assertEqual((x.first.azimuth, x.last.azimuth, x.last.elevation), (-30, -37.5, 9))
        self.assertAlmostEqual(x.last.gain, 10**(-2/20))
        self.assertEqual((x.last.spread, y.last.spread), (PARTIAL, PARTIAL))
        self.assertEqual((z.first.spread, z.last.spread), ((0., 60., 1.5),) * 2)

    def test_access_point_checks_only_reused_groups(self):
        if library.abi < (1, 125):
            self.skipTest('preroll OAM reuse requires ABI 1.125')
        # The prior and live singleton Z differ in elevation. Its new
        # intra update is explicit. Only XY uses the embedded schedule.
        opts = dict(bed=True, preroll=True, lengths=True, z_nonuniform=True)
        cfg, live, _ = oam.grouped(**opts, uniform_width=18, z_elevation_code=10)
        _, entry, after = oam.grouped(**opts, uniform_width=18, reuse_preroll_pair=True)
        _, complete, _ = oam.grouped(**opts, uniform_width=18)
        _, a, b = decode(cfg, live, entry, after)
        _, explicit, next_explicit = decode(cfg, live, complete, after)
        self.assertEqual((a.pcm, b.pcm), (explicit.pcm, next_explicit.pcm))
        self.assertEqual((a.object_updates, b.object_updates),
                         (explicit.object_updates, next_explicit.object_updates))
        z = a.object_updates[2]
        self.assertEqual((z.signal_index, z.first.elevation, z.last.elevation), (4, 30, 0))
        # A width change on the reused pair would alter a seek's gains.
        _, changed, _ = oam.grouped(**opts, uniform_width=19)
        with self.assertRaises(ooa.Error) as failed:
            decode(cfg, changed, entry)
        self.assertEqual(failed.exception.status_name, 'unsupported')

    def test_absolute_spread_with_priority(self):
        if not hasattr(library, 'can_decode_mpegh_spread_priority') or not library.can_decode_mpegh_spread_priority():
            self.skipTest('absolute three-axis spread with priority requires ABI 1.121')
        # Encode the same positions and extents entirely as intra targets,
        # without priority. The last update on Y is implicit in both priority streams.
        partial = '0010001' '00011' '0001'
        medium = '0101000' '10100' '0110'
        header = '1' + spread.PAIR + '00'
        expected = decode(oam.config(oam=align('10' '000111' '000')),
                          oam.au(0, align('1' + spread.FIRST + '1' + spread.SWAP)),
                          oam.au(1, align(header + partial + medium + header + spread.ZERO + medium)))
        for fixed in (False, True):
            with self.subTest(fixed=fixed):
                cfg, first, second = spread.priority_pair(fixed=fixed)
                actual = decode(cfg, first, second)
                self.assertEqual([b.pcm for b in actual], [b.pcm for b in expected])
                self.assertEqual([b.object_updates for b in actual], [b.object_updates for b in expected])
                updates = actual[1].object_updates
                self.assertEqual([u.end_sample for u in updates], [512, 512, N, N])
                self.assertEqual([u.last.spread for u in updates], [PARTIAL, MEDIUM, ZERO, MEDIUM])

    def test_mixed_modes_follow_dry_signals(self):
        # A 1.5-degree width code can be wider than the nonuniform height
        # range. Keep the authored W,H,D tuple until projecting the scene.
        for pair, bed in ((True, False), (False, True)):
            with self.subTest(pair=pair, bed=bed):
                cfg, a, b = oam.grouped(bed=bed, nonuniform=not pair, z_nonuniform=pair, uniform_width=81)
                if not library.can_decode_mpegh_group_spread():
                    with self.assertRaises(ooa.Error) as failed:
                        decode(cfg, a, b)
                    self.assertEqual(failed.exception.status_name, 'unsupported')
                    continue
                # Trim into a subframe. The two short-clock objects reuse
                # their schedule across B, while Z uses a differential update.
                stream = SYNC + packet(1, cfg) + packet(17, (0xa000 + 307).to_bytes(2, 'big'))
                stream += packet(2, a) + packet(2, b)
                with library.mpegh_reader(objects=True, spread=True) as reader:
                    blocks = list(reader.decode(stream[i:i+3] for i in range(0, len(stream), 3)))
                self.assertEqual([u.frames for u in blocks], [N-307, N])
                modes = (pair, pair, not pair)
                raw = tuple((121.5, 0., 0.) if u else PARTIAL if i < 2 else (0., 60., 1.5)
                            for i, u in enumerate(modes))
                for block in blocks:
                    self.assertIsNone(block.uniform_spread)
                    self.assertEqual(block.object_uniform_spreads, modes)
                    for update in block.object_updates:
                        i = update.signal_index - block.bed_channels
                        self.assertEqual((update.first.spread, update.last.spread), (raw[i], raw[i]))
                    scene = block.scene()
                    objects = {e.id: i for i, e in enumerate(scene.elements[-3:])}
                    self.assertEqual({u.element_id for u in scene.updates}, set(objects))
                    for u in scene.updates:
                        i = objects[u.element_id]
                        w, h, d = raw[i]
                        target = (2*w, 2*(w if modes[i] else h), d)
                        self.assertEqual((u.first.extent, u.last.extent), (target, target))

    def test_common_and_fixed(self):
        cfg = oam.config(oam=b'\xc0')
        common = oam.au(0, align(spread.PAIR + '01' + spread.MAX))
        # Object 0 omitted, object 1 subtracts three height codes only.
        delta = oam.au(1, align('00' '0' '1' '001' '0000' '0' '1' '101' '0'))
        _, block = decode(cfg, common, delta)
        self.assertEqual([u.last.spread for u in block.object_updates], [MAX, (180., 81., 15.5)])

        fixed = oam.au(0, align(spread.PAIR + '1' + '0000000' '00000' '0110'))
        # A fixed tuple takes no differential flags, even with depth alone.
        turn = oam.au(1, align('00' '1' '000' '101000' '1' '000' '0000'))
        _, block = decode(cfg, fixed, turn)
        self.assertEqual([u.last.azimuth for u in block.object_updates], [31.5, 30.])
        self.assertEqual([u.last.spread for u in block.object_updates], [(0., 0., 1.5)] * 2)

    def require_fixed_refresh(self):
        if (not hasattr(library, 'can_decode_mpegh_fixed_spread_refresh')
                or not library.can_decode_mpegh_fixed_spread_refresh()):
            self.skipTest('fixed spread refresh requires ABI 1.122')

    def test_fixed_spread_refresh(self):
        self.require_fixed_refresh()
        # The common priority can change. It follows gain immediately in
        # both update modes because the fixed W/H/D tuple occupies no bits.
        cfg = oam.config(sequence='P', oam=align('11' '010'))
        first = align(spread.PAIR + '1' '0101000' '10100' '0110' '01' '101')
        x = align('01' '1' + spread.POSITION + '010' '0')
        # Gain and priority each change by +1 on X and -1 on Y.
        delta = align('00' '1' '000' '000' '101' '101' '1' '000' '000' '111' '111')
        y = align('01' '0' '1' + spread.POSITION + '110')
        payloads = (first, x, None, b'', delta, y, first)
        units = [history_with_extension(i, oam.extension(md))
                 for i, md in zip((0, 1, 9, 9, 9, 9, 0), payloads)]
        # The refreshed width stays at zero through missing and empty OAM,
        # differential changes and the other object's absolute update.
        narrow = (0., 60., 1.5)
        wide, split = (MEDIUM, MEDIUM), (narrow, MEDIUM)
        targets = (wide, split, split, split, split, (narrow, narrow), wide)
        blocks = decode(cfg, *units)
        self.assertEqual(len(blocks), len(targets))
        for i, block in enumerate(blocks):
            self.assertEqual(tuple(u.first.spread for u in block.object_updates), targets[max(0, i-1)])
            self.assertEqual(tuple(u.last.spread for u in block.object_updates), targets[i])
        for update, change in zip(blocks[4].object_updates, (1, -1)):
            self.assertAlmostEqual(update.last.gain, 10**(change/40))

    def test_fixed_refresh_group_binding(self):
        self.require_fixed_refresh()
        # Refresh only Y after a stereo bed. Z repeats its uniform width.
        _, block = decode(*oam.grouped(bed=True, nonuniform=True, z_nonuniform=False, uniform_width=81,
                                       repeat_pair=False, pair_update=oam.ABSOLUTE))
        x, y, z = block.object_updates
        self.assertEqual((x.signal_index, y.signal_index, z.signal_index), (2, 3, 4))
        self.assertEqual((x.last.spread, y.first.spread), (PARTIAL, PARTIAL))
        self.assertEqual(y.last.spread, (0., *PARTIAL[1:]))
        self.assertEqual(y.last.azimuth, -60.)
        self.assertEqual(z.last.spread, (121.5, 0., 0.))

    def test_fixed_width_pcm(self):
        self.require_fixed_refresh()
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        first = oam.au(0, align(spread.PAIR + '1' '1111000'))
        second = oam.au(1, align('01' '1' + spread.POSITION + '0'))
        blocks = decode(oam.config(step=N), first, second)
        # X fades from full uniform spread to the left speaker at +30°.
        # Y keeps equal-power stereo. The two dry spectra are distinct.
        dry = oam.reference()
        with library.renderer('2.0', sample_rate=48000) as renderer:
            for i, block in enumerate(blocks):
                left, right = renderer.process(block.scene()).planes
                for n in range(N):
                    x, y = dry[i*N+n]
                    t = (n+1)/N if i else 0.
                    common = ((1-t)*x + y) / math.sqrt(2)
                    self.assertAlmostEqual(left[n], common + t*x, delta=1e-7)
                    self.assertAlmostEqual(right[n], common, delta=1e-7)

    def test_bad_values_and_payloads(self):
        for fields in ((121,), (0, 31, 0)):
            with self.assertRaises(ooa.Error) as failed:
                decode(*spread.single(*fields))
            self.assertEqual(failed.exception.status_name, 'unsupported')
        for seed, changes in (((0, 0, 0), ('11100', '01110', '00111')),
                              ((120, 30, 15), ('10100', '01010', '00101'))):
            for change in changes:
                # A two-bit difference crosses the lower or upper bound of one axis.
                delta = oam.au(1, align('00' '1' '000' '0000' + change), sequence='S')
                with self.subTest(seed=seed, change=change):
                    with self.assertRaises(ooa.Error) as failed:
                        decode(*spread.single(*seed), delta)
                    self.assertEqual(failed.exception.status_name, 'unsupported')

        cfg, valid = spread.single(0, 0)
        full = '1' + spread.POSITION + spread.MAX
        for bits in (full[:-2], full + '1'):
            with self.assertRaises(ooa.Error) as failed:
                decode(cfg, valid, oam.au(1, align(bits), sequence='S'))
            self.assertEqual(failed.exception.status_name, 'corrupt')
            self.assertEqual(failed.exception.diagnostic['access_unit'], 1)
        # An intra in the first slot cannot authorize a delta later in this independent AU.
        cfg, first, _ = spread.pair()
        mixed = oam.au(0, align('1' + spread.FIRST + '01' + spread.DELTA + '0'), True)
        with self.assertRaises(ooa.Error) as failed:
            decode(cfg, first, mixed)
        self.assertEqual(failed.exception.status_name, 'corrupt')

    def test_axis_pcm(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        dry = [x for x, _ in oam.reference()[:N]]
        for layout, channels in (('2.0', 2), ('5.1', 6), ('7.1', 8), ('5.1.4', 10), ('7.1.4', 12)):
            for codes in ((40, 0, 0), (0, 20, 0), (0, 0, 6), (120,)):
                with self.subTest(layout=layout, codes=codes), library.renderer(layout, sample_rate=48000) as renderer:
                    block, = decode(*spread.single(*codes))
                    out = renderer.process(block.scene())
                    self.assertEqual((len(out.planes), out.sample_count, out.delay_samples), (channels, N, 0))
                    # The co-located point at +30° goes entirely to L. Each
                    # isolated dimension must send signal to another speaker.
                    self.assertGreater(max(abs(x) for plane in out.planes[1:] for x in plane), 1e-3)
                    if channels > 2:
                        self.assertFalse(any(out.planes[3]))
                    for n, x in enumerate(dry):
                        power = sum(plane[n]**2 for plane in out.planes)
                        self.assertAlmostEqual(power, x*x, delta=1e-9)
                        if channels == 2 and codes == (120,):
                            for plane in out.planes:
                                self.assertAlmostEqual(plane[n], x / math.sqrt(2), delta=1e-7)

    def test_trimmed_pair_pcm(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        # Direct libear 0.9.0 GainCalculatorObjects, BS.2051 4+5+0,
        # U±110 at (±135°, 30°) for the 5.1.4 target. Object
        # (az, el, r) = (30, 0, 1), extent = (2W, 2H, D).
        gains = {
            ZERO: (1, 0, 0, 0, 0, 0, 0, 0, 0, 0),
            MAX: (.661515096, .194199189, .290304689, 0, .394662256, .379299176,
                  .213595854, .162426018, .185713696, .185166300),
            PARTIAL: (.897564190, .001351105, .372127829, 0, .154660202, 0,
                      .177755446, .006344477, .018456692, 0),
            MEDIUM: (.609812463, .236571846, .329224026, 0, .391266085, .289054365,
                     .338518227, .200798293, .209802698, .167930860),
        }
        cfg, first, second = spread.pair()
        dry = oam.reference(True)
        for trims in ((379, -73), (-N, 97)):
            stream = SYNC + packet(1, cfg)
            for cut, au in zip(trims, (first, second)):
                value = (0xa000 if cut > 0 else 0x8000) + abs(cut)
                stream += packet(17, value.to_bytes(2, 'big')) + packet(2, au)
            with library.mpegh_reader(objects=True, spread=True) as reader:
                blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
            self.assertEqual(len(blocks), 2)
            clock = 0
            with self.subTest(trims=trims), library.renderer('5.1.4', sample_rate=48000) as renderer:
                for i, (cut, block) in enumerate(zip(trims, blocks)):
                    head, tail = max(0, cut), max(0, -cut)
                    self.assertEqual((block.trim_start, block.trim_end, block.frames), (head, tail, N-head-tail))
                    if not block.frames:
                        self.assertIsNone(block.scene())
                        self.assertEqual(block.object_updates[-2].last.spread, MAX)
                        continue
                    out = renderer.process(block.scene())
                    self.assertEqual((out.start_sample, out.sample_count, out.delay_samples, len(out.planes)),
                                     (clock, block.frames, 0, 10))
                    clock += block.frames
                    for n in range(head, N-tail):
                        slot = 0 if n < 256 else 1 if n < 768 else 2
                        t = (n - EDGES[slot] + 1) / (EDGES[slot+1] - EDGES[slot])
                        left, right, x, y = dry[i*N+n]
                        row = [left, right] + [0.] * 8
                        for obj, sample in enumerate((x, y)):
                            start = gains[STATES[i][slot][obj]]
                            end = gains[STATES[i][slot+1][obj]]
                            for ch in range(10):
                                row[ch] += sample * ((1-t)*start[ch] + t*end[ch])
                        for ch, value in enumerate(row):
                            self.assertAlmostEqual(out.planes[ch][n-head], value, delta=5e-7,
                                                   msg=f'AU {i}, sample {n}, channel {ch}')


if __name__ == '__main__':
    if sys.argv[1] == 'cli':
        ObjectFile.tool = sys.argv[2]
        unittest.main(argv=sys.argv[:1], defaultTest='SpreadCli')
    elif sys.argv[1] == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[2])
        sys.path.insert(0, sys.argv[3])
        import ooa
        library = ooa.Library(sys.argv[2])
        unittest.main(argv=sys.argv[:1], defaultTest='SpreadHost')
    else:
        sys.exit('Expected cli STREAMS or host LIBRARY PYTHON_DIR')
