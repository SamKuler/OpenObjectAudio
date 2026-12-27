# SPDX-License-Identifier: Apache-2.0
"""MPEG-H MAE object motion and downmix-specific preset conditions."""
from dataclasses import replace
import sys
import unittest

from fixtures import mpegh_bed as bed, mpegh_mae as mae, mpegh_mae_position as vectors
from fixtures import mpegh_oam as oam, mpegh_spread as spread
from fixtures.mpegh_fd import N, align
from mpegh_fd_cli import TRACK, history_with_extension
from mpegh_mae import mhas, scaled
from mpegh_mp4 import packet, wrap
from mpegh_oam import ObjectFile


IDENTITY = (0., 0., 1.)
AUTHORED = (15., -6., 2.)
USER = (-15., 6., .5)


def position_reader(**options):
    return library.mpegh_reader(mae=True, objects=True, positions=True, **options)


def coords(point):
    return point.azimuth, point.elevation, point.radius


class PositionHost(unittest.TestCase):
    def require_oam_reuse(self):
        if library.abi < (1, 112):
            self.skipTest('dependent OAM reuse requires ABI 1.112')
        self.assertTrue(oam.can_reuse_oam(library))

    def test_opt_in(self):
        for feature in ('mpegh_fd_mae_position', 'mpegh_fd_mae_downmix'):
            self.assertTrue(library.capabilities()[feature])
        for opts in (dict(objects=True, positions=True), dict(bed=True, mae=True, positions=True),
                     dict(bed=True, downmix_id=0), dict(objects=True, mae=True, downmix_id=128),
                     dict(objects=True, mae=True, downmix_id=-1)):
            with self.subTest(opts=opts), self.assertRaises(ValueError):
                library.mpegh_reader(**opts)
        for opts in (dict(positions=1), dict(downmix_id=False)):
            with self.assertRaises(TypeError):
                library.mpegh_reader(mae=True, objects=True, **opts)
        with library.mpegh_reader(mae=True, objects=True) as reader:
            reader.push(packet(1, oam.config(True)))
            reader.push(packet(3, mae.scene([mae.BED, vectors.OBJECTS], maximum=3)))
            state = reader.interaction()
            self.assertIsNone(state.downmix_id)
            obj = state.groups[1]
            self.assertEqual((obj.allow_position, obj.position, obj.min_position, obj.max_position),
                             (False, None, None, None))
            with self.assertRaises(ooa.Error) as err:
                reader.select(controls=[Control(77, position=USER)])
            self.assertEqual(err.exception.status_name, 'unsupported')
        for scene in (vectors.SCENE, vectors.alternatives(True)):
            with library.mpegh_reader(mae=True, objects=True) as reader, self.assertRaises(ooa.Error) as err:
                reader.push(packet(1, oam.config(True)))
                reader.push(packet(3, scene))
            self.assertEqual(err.exception.status_name, 'unsupported')

    def test_permissions_and_atomic_selection(self):
        locked = vectors.position_preset(9, (132, 30, 12), locked=True)
        scene = mae.scene([mae.BED, vectors.OBJECTS], [locked, vectors.PRESET], maximum=3)
        with position_reader() as reader:
            reader.push(packet(1, oam.config(True)))
            reader.push(packet(3, scene))
            initial = reader.interaction()
            direct, obj = initial.groups
            self.assertEqual((direct.allow_position, direct.position, direct.min_position, direct.max_position),
                             (False, IDENTITY, IDENTITY, IDENTITY))
            self.assertEqual((initial.preset_id, obj.allow_position, obj.position, obj.min_position, obj.max_position),
                             (4, True, AUTHORED, (-15, -15, .5), (18, 18, 2)))
            reader.select(preset_id=9)
            locked = reader.interaction().groups[1]
            self.assertEqual((locked.allow_position, locked.position), (False, (6, -6, 1)))
            reader.select(preset_id=4, controls=[Control(77, position=USER)])
            chosen = reader.interaction()
            self.assertEqual(chosen.groups[1].position, USER)
            for bad in ((-15.1, 0, 1), (18.1, 0, 1), (0, -15.1, 1), (0, 18.1, 1), (0, 0, .49), (0, 0, 2.01)):
                with self.subTest(bad=bad), self.assertRaises(ooa.Error) as err:
                    reader.select(controls=[Control(48, on=False), Control(77, position=bad)])
                self.assertEqual(err.exception.status_name, 'invalid_argument')
                self.assertEqual(reader.interaction(), chosen)
            for preset, target in ((9, 77), (4, 48)):
                with self.assertRaises(ooa.Error) as err:
                    reader.select(preset_id=preset, controls=[Control(target, position=IDENTITY)])
                self.assertEqual(err.exception.status_name, 'invalid_argument')
                self.assertEqual(reader.interaction(), chosen)
            for bad, error in (((1, 2), ValueError), ((False, 0, 1), TypeError), ((0, float('nan'), 1), ValueError)):
                with self.assertRaises(error):
                    reader.select(controls=[Control(77, position=bad)])
            block = reader.push(packet(2, oam.frames(True)[0]))[1]
            self.assertEqual(coords(block.object_updates[0].first), (15, 36, .5))
            reader.select()
            self.assertEqual(reader.interaction().groups[1].position, IDENTITY)
        self.assertEqual(initial.groups[1].position, AUTHORED)

    def test_differential_and_spread_history(self):
        # Split X and Y, and reverse their directory order relative to PCM.
        scene = mae.scene([mae.group(24, (3,), position=True), mae.BED, mae.group(77, (2,), position=True)],
                          [vectors.PRESET], maximum=3)
        for widths, (cfg, first, second) in (
                (False, (oam.config(True, step=256), *oam.frames(True, step=256))), (True, spread.pair())):
            with library.mpegh_reader(objects=True, spread=widths, input_mode='access_unit', raw_config=cfg) as ref:
                dry = list(ref.decode([first, second]))
            with self.subTest(spread=widths), position_reader(spread=widths) as reader:
                output = reader.decode([mhas(cfg, scene, first, second)])
                a = next(output)
                # Control offsets are indexed by control row, including ordinary gains.
                reader.select(preset_id=4, controls=[Control(48, gain_db=0), Control(77, position=USER),
                                                     Control(24, position=(4.25, -2.5, 1.25))])
                b, = output
                history = {}
                for block, raw, offsets in ((a, dry[0], (AUTHORED, IDENTITY)),
                                            (b, dry[1], (USER, (4.25, -2.5, 1.25)))):
                    self.assertEqual(block.pcm, raw.pcm)
                    expected = []
                    for update in raw.object_updates:
                        slot, point = update.signal_index, update.last
                        az, el, factor = offsets[slot-2]
                        target = replace(point, azimuth=point.azimuth+az, elevation=point.elevation+el,
                                         radius=point.radius*factor)
                        expected.append(replace(update, first=history.get(slot, target), last=target))
                        history[slot] = target
                    self.assertEqual(block.object_updates, tuple(expected))

    def test_groups_keep_global_signal_offsets_through_trim(self):
        cfg, first, second = oam.grouped(bed=True)
        # The MAE directory lists the singleton first. Its signal ID
        # follows the two bed channels and the two other objects.
        scene = mae.scene([mae.group(24, (4,), position=True), mae.BED,
                           mae.group(77, (2, 3), position=True)], maximum=4)
        with position_reader() as reader:
            reader.push(packet(1, cfg))
            reader.push(packet(3, scene))
            reader.select(controls=[Control(24, position=USER), Control(77, position=AUTHORED)])
            reader.push(packet(17, b'\xa4\0'))
            hidden = reader.push(packet(2, first))[1]
            self.assertEqual(hidden.frames, 0)
            reader.select(controls=[Control(77, on=False)])
            kept = reader.push(packet(2, second))[1]
        self.assertEqual((kept.start_sample, kept.frames), (0, N))
        self.assertEqual([i for i in range(5) if any(kept.pcm[i::5])], [0, 1, 4])
        self.assertEqual([coords(u.first) for u in kept.object_updates[:3]],
                         [(-15, -6, 2), (45, -6, 2), (-45, 6, .5)])
        self.assertEqual([coords(u.last) for u in kept.object_updates[:3]],
                         [(30, 0, 1), (-30, 0, 1), (30, 0, 1)])

    def test_pole_reflection_and_wrap(self):
        # ±168° ±15° crosses the azimuth seam. ±84° ±15° crosses each pole.
        groups = [mae.group(77, (0,), position=True), mae.group(24, (1,), position=True)]
        with position_reader() as reader:
            reader.push(packet(1, oam.config(step=N)))
            reader.push(packet(3, mae.scene(groups)))
            reader.select(controls=[Control(77, position=(15, 15, 2)), Control(24, position=(-15, -15, .5))])
            for k, el, azimuth, elevation in ((0, 28, 3, 81), (1, 0, -177, 15)):
                payload = align(oam.intra(((112, el, 3, 32), (-112, -el, 3, 32))))
                x, y = reader.push(packet(2, oam.au(k, payload)))[1].object_updates
                self.assertEqual(coords(x.last), (azimuth, elevation, 2))
                self.assertEqual(coords(y.last), (-azimuth, -elevation, .5))

    def test_preset_code_extremes(self):
        group = mae.group(77, (0, 1), position=True)
        presets = [vectors.position_preset(0, (0, 0, 0), locked=True),
                   vectors.position_preset(1, (255, 63, 15), locked=True)]
        with position_reader() as reader:
            reader.push(packet(1, oam.config(step=N)))
            reader.push(packet(3, mae.scene([group], presets)))
            for k, offset, target in ((0, (-180, -90, .00025), (-150, -60)), (1, (180, 90, 8), (30, 60))):
                reader.select(preset_id=k)
                position = reader.interaction().groups[0].position
                self.assertEqual(position[:2], offset[:2])
                self.assertAlmostEqual(position[2], offset[2], delta=1e-10)
                block = reader.push(packet(2, oam.au(k, align(oam.intra(oam.START)))))[1]
                point = block.object_updates[0].last
                self.assertEqual(coords(point)[:2], target)
                self.assertAlmostEqual(point.radius, offset[2], delta=1e-10)

    def test_switch_member_controls(self):
        scene = mae.scene([mae.group(48, (0, 1), position=True), vectors.OBJECTS],
                          maximum=3, switches=[mae.SWITCH])
        with position_reader() as reader:
            output = reader.decode([mhas(oam.config(True), scene, *oam.frames(True))])
            a = next(output)
            self.assertFalse(any(a.pcm[2::4]))
            self.assertFalse(reader.interaction().groups[0].allow_position)
            with self.assertRaises(ooa.Error) as err:
                reader.select(controls=[Control(7, switch_group=True, position=USER)])
            self.assertEqual(err.exception.status_name, 'invalid_argument')
            reader.select(controls=[Control(7, switch_group=True, member=77, position=USER)])
            b, = output
            self.assertFalse(any(b.pcm[0::4]))
            self.assertTrue(any(b.pcm[2::4]))
            self.assertEqual(b.object_updates[0].first, a.object_updates[-2].last)
            self.assertEqual(coords(b.object_updates[0].last), (-7.5, 15, .5))

    def test_position_and_downmix(self):
        # Downmix 2 mutes the bed, replacing the object preset entirely.
        extension = '01' '00001' '0000010' '0000' '0' '0110000' '0'
        scene = mae.scene([mae.BED, vectors.OBJECTS], [vectors.PRESET], maximum=3, extension=extension)
        cfg = oam.config(True)
        frames = oam.frames(True)
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as ref:
            dry = list(ref.decode(frames))
        for identifier, position in ((2, IDENTITY), (127, AUTHORED)):
            with self.subTest(downmix=identifier), position_reader(downmix_id=identifier) as reader:
                a, b = reader.decode([mhas(cfg, scene, *frames)])
                state = reader.interaction()
                self.assertEqual((state.downmix_id, state.preset_id, state.groups[1].position), (identifier, 4, position))
                self.assertEqual(coords(a.object_updates[0].first),
                                 (30+position[0], 30+position[1], position[2]))
                for raw, block in zip(dry, (a, b)):
                    expected = raw.pcm[:]
                    if identifier == 2:
                        for i in range(0, len(expected), 4):
                            expected[i] = expected[i+1] = 0
                    self.assertEqual(block.pcm, expected)

    def test_motion_preroll_and_trims(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        # A reaches L/R and B reaches the exchanged front or height pair.
        # A fully discarded AU still supplies B as the next starting point.
        dry = oam.reference(True, preroll=True)
        for layout, channels, height, pair in (('2.0', 2, 0, 0), ('5.1', 6, 0, 0), ('5.1.4', 10, 10, 6)):
            cfg, first, second = vectors.motion(height)
            for trims in ((96, -73), (N, 121)):
                head = mhas(cfg, vectors.SCENE)
                frames = []
                for trim, frame in zip(trims, (first, second)):
                    value = (0xa000 if trim > 0 else 0x8000) + abs(trim)
                    frames.append(packet(17, value.to_bytes(2, 'big')) + packet(2, frame))
                with position_reader() as reader:
                    output = reader.decode([head, *frames])
                    a = next(output)
                    reader.select(preset_id=4, controls=[Control(77, position=USER)])
                    b, = output
                # The in-band request arrives before the second trim.
                # Azimuth and distance saturate at the group minimum.
                status = mae.interaction(mae.status(77, position=(90, 34, 9)), mae.status(48), preset=4)
                with position_reader() as reader:
                    via_packet = list(reader.decode([head, frames[0], packet(12, status), frames[1]]))
                    self.assertEqual(reader.interaction().groups[1].position, USER)
                    self.assertEqual([(u.pcm, u.object_updates) for u in via_packet],
                                     [(u.pcm, u.object_updates) for u in (a, b)])
                self.assertEqual((a.preroll_count, b.preroll_count), (1, 0))
                self.assertEqual(coords(a.object_updates[0].first), (-30, 3*height, 2))
                self.assertEqual(coords(a.object_updates[-2].last), (-30, 3*height, 4))
                self.assertEqual(coords(b.object_updates[-2].last), (-30, 3*height, 1))
                for i in (0, 1):
                    self.assertEqual(b.object_updates[i].first, a.object_updates[i+2].last)
                with self.subTest(layout=layout, trims=trims), library.renderer(layout, sample_rate=48000) as renderer:
                    clock = 0
                    for k, block in enumerate((a, b)):
                        head, tail = max(0, trims[k]), max(0, -trims[k])
                        self.assertEqual((block.start_sample, block.trim_start, block.trim_end, block.frames),
                                         (clock, head, tail, N-head-tail))
                        if not block.frames:
                            self.assertIsNone(block.scene())
                            continue
                        out = renderer.process(block.scene())
                        self.assertEqual((out.start_sample, out.sample_count, out.delay_samples, len(out.planes)),
                                         (clock, block.frames, 0, channels))
                        for n in range(head, N-tail):
                            left, right, x, y = dry[k*N+n]
                            # B→A→B with two 512-sample linear speaker-gain ramps.
                            t = abs((n+1)/512 - 1)
                            gain = 1 if k == 0 and n < 512 else 10**(-12/20)
                            target = [left+(1-t)*x, right+(1-t)*y*10**(-6/20)] + [0.]*(channels-2)
                            target[pair] += t*y
                            target[pair+1] += t*x*gain
                            for ch, sample in enumerate(target):
                                self.assertAlmostEqual(out.planes[ch][n-head], sample, delta=1e-7,
                                                       msg=f'AU {k}, sample {n}, channel {ch}')
                        clock += block.frames
                    self.assertIsNone(renderer.drain())

    def test_repeated_motion_after_preroll_and_full_trim(self):
        self.require_oam_reuse()
        # A cold reader uses the embedded AU. A running reader instead
        # starts the same independent frame at the previous real target.
        cfg, first, _ = vectors.motion(10)
        previous = oam.au(0, oam.metadata()[0], True, roll='0')
        trimmed = packet(17, (0xa000 + N).to_bytes(2, 'big')) + packet(2, first)
        expected = scaled(oam.reference(True, preroll=True)[N+121:], 0, 0, -6, -6)
        for warm in (False, True):
            prefix = mhas(cfg, vectors.SCENE) + (packet(2, previous) if warm else b'')
            for payload in (None, b''):
                with self.subTest(warm=warm, payload=payload), position_reader() as reader:
                    current = oam.au(1, payload, True, roll='0')
                    data = prefix + trimmed + packet(17, b'\xa0\x79') + packet(2, current)
                    blocks = reader.decode([data])
                    if warm:
                        lead = next(blocks)
                    hidden = next(blocks)
                    self.assertEqual((hidden.frames, hidden.trim_start, hidden.preroll_count), (0, N, 1))
                    self.assertIsNone(hidden.scene())
                    start = hidden.object_updates[0].first
                    self.assertEqual(coords(start), (30, -6, 2) if warm else (-30, 30, 2))
                    if warm:
                        self.assertEqual(start, lead.object_updates[-2].last)

                    # The new MAE gain scales only the object PCM. The two
                    # authored OAM gain ramps retain their AU-relative times.
                    reader.select(preset_id=4, controls=[Control(77, position=USER, gain_db=-6)])
                    block, = blocks
                    self.assertEqual((block.start_sample, block.frames, block.trim_start, block.preroll_count),
                                     (N if warm else 0, N-121, 121, 0))
                    self.assertEqual(len(block.pcm), 4 * len(expected))
                    self.assertLess(max(abs(x-y) for i, row in enumerate(expected)
                                        for x, y in zip(block.pcm[4*i:4*i+4], row)), 1e-7)
                    updates = block.object_updates
                    self.assertEqual([(u.signal_index, u.begin_sample, u.end_sample) for u in updates],
                                     [(2, 0, 512), (3, 0, 512), (2, 512, N), (3, 512, N)])
                    targets = ((0, 12, .5, 0), (-60, 12, .25, -6), (-60, 42, 1, -12), (0, 42, .5, 0))
                    starts = hidden.object_updates[-2:] + updates[:2]
                    for update, prior, (az, el, radius, db) in zip(updates, starts, targets):
                        self.assertEqual(update.first, prior.last)
                        self.assertEqual(coords(update.last), (az, el, radius))
                        self.assertAlmostEqual(update.last.gain, 10**(db/20), delta=1e-12)

    def test_position_changes_during_fragmented_spread(self):
        if library.abi < (1, 123) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
            self.skipTest('completion-AU timing requires ABI 1.123')
        from fixtures.mpegh_segments import unit
        cfg = oam.config(sequence='P', fragmented=True, default=1, oam=align('10' '000011' '000'))
        scene = mae.scene([mae.group(77, (0, 1), position=True)])
        first = align('1' + spread.FIRST + '01' + spread.SWAP + '0')
        change = align('1' + spread.DELTA + '01' + spread.ABSOLUTE + '0')
        # Repeat the configuration mid-block. The host changes its offset
        # at both fragment boundaries. Only the last AU gets the new extent.
        with position_reader(spread=True, metadata_at_end=True) as reader:
            reader.push(packet(1, cfg))
            reader.push(packet(3, scene))
            seed = reader.push(packet(2, unit(0, first, '11')))[1]
            reader.select(controls=[Control(77, position=USER)])
            waiting = reader.push(packet(2, unit(1, change[:1], '10')))[1]
            reader.push(packet(1, cfg))
            reader.push(packet(3, scene))
            reader.select(controls=[Control(77, position=AUTHORED)])
            stop = reader.push(packet(2, unit(2, change[1:], '01')))[1]
            self.assertIs(reader.finish(), ooa.END)
        self.assertEqual(waiting.object_updates[0].first, seed.object_updates[-2].last)
        self.assertEqual(stop.object_updates[0].first, waiting.object_updates[-2].last)
        self.assertEqual(coords(waiting.object_updates[0].last), (15, 6, 1))
        self.assertEqual(coords(stop.object_updates[0].last), (45, -6, 4))
        self.assertEqual([u.last.spread for u in waiting.object_updates], [u.last.spread for u in seed.object_updates])
        self.assertEqual(stop.object_updates[-1].last.spread, (60, 60, 1.5))

    def test_hidden_repeat_and_subsequent_position_changes(self):
        self.require_oam_reuse()
        cfg = oam.config(step=256, sequence='P')
        scene = mae.scene([mae.group(77, (0, 1), position=True)], [vectors.PRESET])
        first = oam.metadata(256)[0]

        def read(payloads):
            data = mhas(cfg, scene)
            for i, payload in enumerate(payloads):
                if i == 1:
                    data += packet(17, (0x8000 + N).to_bytes(2, 'big'))
                data += packet(2, history_with_extension(i, oam.extension(payload)))
            with position_reader() as reader:
                blocks = reader.decode([data])
                next(blocks)
                reader.select(controls=[Control(77, position=USER)])
                hidden, same = next(blocks), next(blocks)
                reader.select()
                restored, = blocks
                return hidden, same, restored

        # A fully discarded repeat still adjusts the endpoint for the
        # following AU. Applying the same offset twice would move it again.
        reference = read([first] * 4)
        actual = read([first, None, b'', None])
        self.assertEqual([b.frames for b in actual], [0, N, N])
        self.assertEqual([b.start_sample for b in actual], [N, N, 2*N])
        for block, explicit in zip(actual, reference):
            self.assertEqual(block.object_updates, explicit.object_updates)
            self.assertEqual(block.pcm, explicit.pcm)
        hidden, same, restored = actual
        self.assertEqual(same.object_updates[0].first, hidden.object_updates[-2].last)
        self.assertEqual(coords(same.object_updates[0].last), (15, 36, .5))
        self.assertEqual(coords(restored.object_updates[0].last), (30, 30, 1))

    def test_motion_reused_from_embedded_preroll(self):
        if library.abi < (1, 125):
            self.skipTest('preroll OAM reuse requires ABI 1.125')
        cfg = oam.config(True, preroll=True)
        previous = oam.au(0, oam.metadata()[0], True, roll='0')
        for payload in (None, b''):
            for warm in (False, True):
                with self.subTest(payload=payload, warm=warm), position_reader() as reader:
                    reader.push(packet(1, cfg))
                    reader.push(packet(3, vectors.SCENE))
                    if warm:
                        reader.push(packet(2, previous))
                    reader.select(controls=[Control(77, position=USER)])
                    entry = oam.au(0, payload, True, roll=oam.roll(previous))
                    reader.push(packet(17, (0xa000 + N).to_bytes(2, 'big')))
                    hidden = reader.push(packet(2, entry))[1]
                    self.assertEqual((hidden.independent, hidden.preroll_count, hidden.frames), (True, 1, 0))
                    x, _, later, _ = hidden.object_updates
                    # The current offset applies once to each unadjusted
                    # endpoint. A live entry retains the prior MAE position.
                    self.assertEqual(coords(x.first), (30, -6, 2) if warm else (0, 6, .5))
                    self.assertEqual(coords(x.last), (15, 36, .5))
                    self.assertEqual(coords(later.last), (0, 6, .5))
                    reader.select()
                    next_au = oam.au(1, oam.metadata()[1], True, roll='0')
                    next_block = reader.push(packet(2, next_au))[1]
                    self.assertEqual(next_block.start_sample, N if warm else 0)
                    self.assertEqual(next_block.object_updates[0].first, later.last)
                    self.assertEqual(coords(next_block.object_updates[0].last), (7.5, 9, 1))
                    reader.reset()
                    with self.assertRaises(ooa.Error) as error:
                        list(reader.decode([mhas(cfg, vectors.SCENE, oam.au(1, payload, True, roll='0'))]))
                    self.assertEqual(error.exception.status_name, 'unsupported')


class DownmixCli(ObjectFile):
    def test_downmix_over_mhas_and_track(self):
        cfg = oam.config(True)
        first, second = oam.frames(True)
        head = mhas(cfg, vectors.alternatives(True), first)
        tail = packet(2, second)
        movie, _ = wrap(head, tail, sync=[True, False])
        dry = oam.reference(True)
        profile = 'mpegh-oam-mae'
        self.decode(head + tail, profile=profile, reject=True)
        for data, options in ((head + tail, ()), (movie, TRACK)):
            for identifier, gains in ((0, (0, 0, -3, -3)), (2, (0, 0, None, None)), (127, (6, 6, 0, 0))):
                with self.subTest(track=options, downmix=identifier):
                    report, pcm = self.decode(data, *options, '--downmix-id', str(identifier), profile=profile)
                    self.assertEqual((report['mae_preset_id'], report['mae_downmix_id'], report['channels'],
                                      report['frames']), (7, identifier, 4, 2*N))
                    bed.compare('MAE', pcm, scaled(dry, *gains), speakers=['L', 'R', 'X', 'Y'])

    def test_bed_and_invalid_options(self):
        cfg, frames = bed.config(2), bed.frames(2)
        data = mhas(cfg, vectors.alternatives(False), *frames)
        profile = 'mpegh-mae'
        base, _ = self.decode(mhas(cfg, mae.STEREO, *frames), profile=profile)
        self.assertNotIn('mae_downmix_id', base)
        for identifier, gain in ((0, -3), (2, None), (1, 6)):
            report, pcm = self.decode(data, '--downmix-id', str(identifier), profile=profile)
            self.assertEqual(report['mae_downmix_id'], identifier)
            bed.compare(2, pcm, scaled(bed.reference(2), gain, gain))
        for options in (('128',), ('-1',), ('2x',), ('0', '--downmix-id', '2')):
            self.decode(data, '--downmix-id', *options, profile=profile, reject=2)
        self.decode(data, '--downmix-id', '2', profile='mpegh-fd', reject=2)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    from ooa.mpegh import MpeghControl as Control
    library = ooa.Library(sys.argv[1])
    suites = ['PositionHost']
    if len(sys.argv) == 4:
        ObjectFile.tool = sys.argv[3]
        suites.append('DownmixCli')
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
