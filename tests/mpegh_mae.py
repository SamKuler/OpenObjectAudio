# SPDX-License-Identifier: Apache-2.0
"""MPEG-H MAE group, switch and preset controls over authored FD signals."""
from math import log10
import sys
import unittest

from fixtures import mpegh_bed as bed, mpegh_mae as mae, mpegh_oam as oam, mpegh_spread as spread
from fixtures import mpegh_downmix as dmx, mpegh_hoa as hoa, mpegh_mixed as mixed
from fixtures.mpegh_fd import N, align, bits
from fixtures.mpegh_mae import interaction, status
from mpegh_downmix import ASYMMETRIC, ASYMMETRIC_CODING, FIVE_ONE, mix
from mpegh_fd_cli import MOVIE, TRACK
from mpegh_mp4 import SYNC, TRIM, box, packet, wrap
from mpegh_oam import ObjectFile


def mhas(config, scene, *frames):
    return SYNC + packet(1, config) + packet(3, scene) + b''.join(packet(2, f) for f in frames)


def scaled(reference, *decibels):
    gains = [0. if db is None else 10 ** (db / 20) for db in decibels]
    return [tuple(x * g for x, g in zip(row, gains)) for row in reference]


def raw(config):
    return library.mpegh_reader(mae=True, bed=True, input_mode='access_unit', raw_config=config)


def interactive_matrix(*, duplicate=False, embedded=True):
    direct = dmx.matrix(FIVE_ONE, ASYMMETRIC, **ASYMMETRIC_CODING)
    targets = [(9, 1, 2, [([0], direct)])]
    if duplicate:
        front = dmx.matrix(FIVE_ONE, {(0, 0): 0, (1, 1): 0})
        targets.append((4, 1, 2, [([0], front)]))
    ext = [(3, bits(mae.SURROUND))] if embedded else []
    return bed.config(6, extensions=dmx.extensions(*ext, (1, dmx.downmix_config(targets))))


def filtered_matrix():
    # The outer stereo groups stay muted. The 5.1 group primes the
    # filter at -6 dB, then changes to +4 dB for AU 1 and its tail.
    cfg, frames = dmx.grouped_eq(preroll=True)
    scene = mae.scene([mae.group(77, range(2, 8)), mae.group(48, (0, 1, 8, 9), on=False)],
                      [mae.preset(7, 77, gain=179)], maximum=9)
    source = bed.synthesize(6, (0, 0, 1, None))[:3*N + 256]
    gained = scaled(source[:2*N], *[-6]*6) + scaled(source[2*N:], *[4]*6)
    filtered = [dmx.filter_input(x, bands) for x, bands in zip(zip(*gained), dmx.frequency_bands())]
    expected = mix(zip(*filtered), dmx.frequency_matrix())
    return cfg, frames, scene, expected[N:2*N], expected[2*N+96:]


class MaeHost(unittest.TestCase):
    def test_user_packet_and_host_order(self):
        # All groups are present, with the switch members in reverse order.
        # Preset 7 lets the user replace its -3 dB gain. Preset 9 forces
        # member 77 on at +6 dB even if the packet requests member 48.
        head = mhas(oam.config(True), mae.MIXED)
        first, second = (packet(2, f) for f in oam.frames(True))
        user = packet(12, interaction(status(77, gain=68), status(48, on=False), preset=7, signature=b'MAE'))
        locked = packet(12, interaction(status(48, gain=55), status(77, on=False), preset=9))
        dry = oam.reference(True)
        with library.mpegh_reader(objects=True, mae=True) as reader:
            data = head + user + first + locked + second
            output = reader.decode(data[i:i+1] for i in range(len(data)))
            a = next(output)
            self.check_pcm(a, scaled(dry[:N], None, None, 4, 4))
            reader.select(preset_id=7)
            b, = output
            self.assertEqual((reader.interaction().preset_id, b.access_unit, b.source_byte_offset),
                             (9, 1, len(data)-len(second)))
            self.check_pcm(b, scaled(dry[N:], None, None, 6, 6))
            # A later host request takes precedence until the next packet.
            reader.reset()
            for part in (packet(1, oam.config(True)), packet(3, mae.MIXED), user):
                self.assertEqual(reader.push(part), (len(part), None))
            reader.select(preset_id=7)
            a, b = reader.decode([first+second])
            self.check_pcm(a, scaled(dry[:N], -3, -3, None, None))
            self.check_pcm(b, scaled(dry[N:], -3, -3, None, None))

    def test_user_packet_limits_and_mute(self):
        scene = mae.scene([mae.group(4, (0,), minimum=0), mae.group(9, (1,))])
        first, second = bed.frames(2)
        # The external writer sends both fields even for fixed positions.
        left = status(4, gain=0, position=(128, 32, 12))
        right = status(9, gain=0, position=(128, 32, 12))
        head = mhas(bed.config(2), scene) + packet(12, interaction(left, right))
        change = packet(12, interaction(status(9, gain=127), status(4, gain=1)))
        with library.mpegh_reader(bed=True, mae=True) as reader:
            output = reader.decode([head, packet(2, first), change, packet(2, second)])
            a = next(output)
            self.assertEqual([(g.on, g.selected) for g in reader.interaction().groups], [(False, True), (True, True)])
            self.assertFalse(any(a.pcm[::2]))
            b, = output
            self.assertEqual([g.gain_db for g in reader.interaction().groups], [-63, 8])
        dry = bed.reference(2)
        self.check_pcm(a, scaled(dry[:N], None, -10))
        self.check_pcm(b, scaled(dry[N:], -63, 8))

    def test_user_packet_rejections_and_reset(self):
        cfg = packet(1, bed.config(2))
        head = cfg + packet(3, mae.STEREO)
        valid = interaction(status(48), preset=7)
        invalid = [interaction(status(48)), interaction(status(48), preset=8), interaction(preset=7),
                   interaction(status(47), preset=7), interaction(status(48, gain=None), preset=7),
                   valid+b'\0', valid[:-1]+bytes([valid[-1]|1]), *[valid[:i] for i in range(len(valid))]]
        unsupported = [interaction(status(48, wire=3), preset=7), interaction(status(48), preset=7, zoom=True)]
        for payload in invalid + unsupported:
            with self.subTest(payload=payload.hex()), library.mpegh_reader(bed=True, mae=True) as reader:
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode([head + packet(12, payload)]))
                self.assertEqual(error.exception.status_name, 'unsupported' if payload in unsupported else 'corrupt')
                reader.reset()
                block, = reader.decode([head + packet(12, valid) + packet(2, bed.frames(2)[0])])
                self.check_pcm(block, scaled(bed.reference(2)[:N], 6, 6))
        for data in (head+packet(12, valid, label=2), head+cfg+packet(12, valid)):
            with library.mpegh_reader(bed=True, mae=True) as reader, self.assertRaises(ooa.Error):
                list(reader.decode([data]))
        for second in (77, 48):
            ui = interaction(status(48), status(second), preset=7)
            with library.mpegh_reader(objects=True, mae=True) as reader, self.assertRaises(ooa.Error):
                list(reader.decode([mhas(oam.config(True), mae.MIXED)+packet(12, ui)]))

    def test_user_packet_with_drc_interface(self):
        # A neutral request from a UI manager accompanies the initial
        # group settings. An explicit effect or loudness target needs DRC.
        scene = mae.scene([mae.group(48, (0,)), mae.group(77, (1,))])
        head = mhas(bed.config(2), scene)
        controls = interaction(status(48, gain=58, position=(128, 32, 12)),
                               status(77, gain=67, position=(128, 32, 12)))
        head += packet(12, controls)
        frame = packet(2, bed.frames(2)[0])
        dry = scaled(bed.reference(2)[:N], -6, 3)
        empty = '0000' '11' '001' '00' '0000' '0001' '00'
        disabled = '00' '10' '0' '10' '00'
        for drc in (empty, disabled):
            with library.mpegh_reader(bed=True, mae=True) as reader:
                block, = reader.decode([head+packet(13, align(drc))+frame])
                self.check_pcm(block, dry)
        for drc in ('0000' '11' '001' '00' '0001' '0001' '0010' '00', '00' '11' '001100000000' '0000'):
            with library.mpegh_reader(bed=True, mae=True) as reader, self.assertRaises(ooa.Error) as error:
                list(reader.decode([head+packet(13, align(drc))+frame]))
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_bed_user_position_requires_a_mapping(self):
        head = mhas(bed.config(2), mae.scene([mae.group(48, (0, 1), position=True)]))
        frame = packet(2, bed.frames(2)[0])
        neutral = interaction(status(48, position=(128, 32, 12)))
        shifted = interaction(status(48, position=(138, 32, 12)))
        with library.mpegh_reader(bed=True, mae=True) as reader:
            output = reader.decode([head, packet(12, neutral), frame, packet(12, shifted), frame])
            self.check_pcm(next(output), bed.reference(2)[:N])
            with self.assertRaises(ooa.Error) as error:
                next(output)
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_mixed_group_offsets_and_compensation(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        # L shares its gain with object X. All other speakers and object
        # Y form a second group with a 1 dB lower signalled loudness.
        groups = [mae.group(48, (6, 0), position=True), mae.group(77, (1, 2, 3, 4, 5, 7), position=True)]
        scene = mae.scene(groups, maximum=7, loudness=mae.compensation((100, 96)))
        md = align(oam.intra(((10, 0, 3, 32), (-10, 0, 3, 32))))
        data = mhas(oam.config(bed_cicp=6, step=N), scene)
        data += packet(12, interaction(status(77, gain=58, position=(118, 32, 12)),
                                       status(48, gain=70, position=(138, 32, 12))))
        data += b''.join(packet(2, oam.au(i, md, bed_cicp=6)) for i in (0, 1))
        with library.mpegh_reader(mae=True, objects=True, positions=True) as reader:
            blocks = reader.decode([data])
            first = next(blocks)
            self.assertEqual([g.gain_db for g in reader.interaction().groups], [6, -6])
            reader.select(controls=[Control(48, position=(-15, 0, 1)), Control(77, position=(15, 0, 1))])
            second, = blocks

        dry = oam.reference(bed_cicp=6)
        correction = 10*log10((1 + 10**-.1) / (10**.6 + 10**-.7))
        gained = scaled(dry[:N], *(g + correction for g in (6, -6, -6, -6, -6, -6, 6, -6)))
        self.check_pcm(first, gained)
        self.check_pcm(second, dry[N:])
        # Only X and Y move from L and R to C over the second AU.
        with library.renderer('5.1', sample_rate=48000) as renderer:
            for i, block in enumerate((first, second)):
                out = renderer.process(block.scene())
                for n, row in enumerate(gained if not i else dry[N:]):
                    t = i*(n+1)/N
                    left, right, centre, *others, x, y = row
                    expected = (left+(1-t)*x, right+(1-t)*y, centre+t*(x+y), *others)
                    for ch, sample in enumerate(expected):
                        self.assertAlmostEqual(out.planes[ch][n], sample, delta=1e-7)

    def test_preset_loudness_parameters(self):
        # The second preset meters L only. Its 6 dB boost cap also
        # affects R. Preset 9 omits parameters and uses equal weights.
        levels = mae.compensation((), ('11', (0, 0)), None, ('01', (1, 2)))
        scene = mae.scene([mae.group(77, (1,)), mae.group(48, (0,))],
                          [mae.preset(9, 77, gain=184), mae.preset(7, 48, gain=203)], loudness=levels)
        a, b = bed.frames(2, sequence='P')
        dry = bed.reference(2)
        with raw(mae.embedded(scene)) as reader:
            reader.select(preset_id=7, controls=[Control(48, gain_db=-10)])
            self.check_pcm(reader.push(a)[1], scaled(dry[:N], -4, 6))
            reader.select(preset_id=9, controls=[Control(77, gain_db=3.5)])
            # 1 + 10^(-3.5/10) divided by 1 + 10^(3.5/10).
            self.check_pcm(reader.push(b)[1], scaled(dry[N:], -3.5, 0))
            reader.reset()
            reader.select(controls=[Control(77, gain_db=3.5)])
            self.check_pcm(reader.push(a)[1], scaled(dry[:N], 0, 3.5))

    def test_compensation_limits_and_mute(self):
        levels = mae.compensation((), ('10', (1, 2)))
        scene = mae.scene([mae.group(48, (0,), minimum=0), mae.group(77, (1,))], loudness=levels)
        a, b = bed.frames(2)
        data = mhas(bed.config(2), scene)
        # A 7 dB boost hits the cut limit. The next packet mutes the
        # sole metered group, leaving the excluded group uncompensated.
        for frame, code in ((a, 71), (b, 0)):
            data += packet(12, interaction(status(48, gain=code), status(77))) + packet(2, frame)
        with library.mpegh_reader(mae=True, bed=True) as reader:
            first, second = reader.decode([data])
            # A finite cut is distinct from the packet mute, even when
            # its linear amplitude is too small for a float sample.
            reader.reset()
            reader.push(packet(1, bed.config(2)))
            reader.push(packet(3, scene))
            reader.select(controls=[Control(48, gain_db=-4096)])
            quiet = reader.push(packet(2, a))[1]
        dry = bed.reference(2)
        self.check_pcm(first, scaled(dry[:N], 4, -3))
        self.check_pcm(second, scaled(dry[N:], None, 0))
        self.check_pcm(quiet, scaled(dry[:N], None, 6))

    def test_locked_preset_keeps_half_db(self):
        presets = [mae.preset(7, 48, gain=184, locked=True), mae.preset(9, 48, gain=198, locked=True)]
        scene = mae.scene([mae.BED], presets, loudness=mae.compensation((), None, None, None))
        dry = bed.reference(2)
        with raw(mae.embedded(scene)) as reader:
            a, b = bed.frames(2, sequence='P')
            self.check_pcm(reader.push(a)[1], scaled(dry[:N], -3.5, -3.5))
            reader.select(preset_id=9)
            self.check_pcm(reader.push(b)[1], scaled(dry[N:], 3.5, 3.5))

    def test_compensation_payload_bounds(self):
        levels = mae.compensation((96,), None, ('1', (1, 2)))
        # The following metadata ID and scene padding cannot complete
        # a short dataset, even when the outer packet has enough bits.
        for payload in (b'', levels[:1], levels[:-1], levels + b'\0'):
            scene = mae.scene([mae.BED], [mae.preset(7, 48)], loudness=payload)
            with self.subTest(payload=payload), library.mpegh_reader(mae=True, bed=True) as reader:
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode([mhas(bed.config(2), scene, bed.frames(2)[0])]))
                self.assertEqual(error.exception.status_name, 'corrupt')

    def check_pcm(self, block, expected):
        channels = len(expected[0])
        self.assertEqual((block.channels, block.frames, block.sample_rate), (channels, len(expected), 48000))
        self.assertEqual(len(block.pcm), channels * len(expected))
        for i, row in enumerate(expected):
            for ch, x in enumerate(row):
                self.assertAlmostEqual(block.pcm[i*channels + ch], x, delta=1e-7,
                                       msg=f'AU {block.access_unit}, signal {ch}, sample {i}')

    def test_opt_in(self):
        self.assertTrue(library.capabilities()['mpegh_fd_mae'])
        with self.assertRaises(TypeError):
            library.mpegh_reader(mae=1, bed=True)
        with self.assertRaises(ValueError):
            library.mpegh_reader(mae=True)
        with library.mpegh_reader(mae=True, bed=True) as reader:
            self.assertIsNone(reader.interaction())
            with self.assertRaises(ooa.Error):
                reader.select(preset_id=7)
            self.assertIsNone(reader.push(packet(1, bed.config(2)))[1])
            self.assertIsNone(reader.interaction())
            with self.assertRaises(ooa.Error):
                reader.push(packet(2, bed.frames(2)[0]))
        with library.mpegh_reader(bed=True) as reader, self.assertRaises(ooa.Error):
            list(reader.decode([mhas(bed.config(2), mae.STEREO, *bed.frames(2))]))

    def test_repeated_configuration_requires_a_current_scene(self):
        cfg = packet(1, bed.config(2))
        scene = packet(3, mae.STEREO)
        first, second = bed.frames(2)
        with library.mpegh_reader(mae=True, bed=True) as reader:
            reader.push(cfg)
            reader.push(scene)
            reader.select(preset_id=9)
            reader.push(packet(2, first))
            reader.push(cfg)
            self.assertIsNone(reader.interaction())
            with self.assertRaises(ooa.Error):
                reader.select(preset_id=7)
            reader.push(scene)
            self.assertEqual(reader.interaction().preset_id, 9)
            self.assertFalse(any(reader.push(packet(2, second))[1].pcm))

    def test_embedded_scene_and_defaults(self):
        first, second = bed.frames(2, sequence='P')
        dry = bed.reference(2)
        with raw(mae.embedded()) as reader:
            initial = reader.interaction()
            self.assertEqual((initial.scene_id, initial.preset_id), (13, 7))
            self.assertCountEqual(initial.preset_ids, (9, 7))
            group, = initial.groups
            self.assertEqual((group.id, group.signal_indices, group.switch_id), (48, (0, 1), None))
            self.assertEqual((group.on, group.gain_db, group.allow_on_off, group.allow_gain), (True, 6, False, False))
            self.check_pcm(reader.push(first)[1], scaled(dry[:N], 6, 6))
            reader.select(preset_id=9)
            self.assertFalse(reader.interaction().groups[0].on)
            self.assertFalse(any(reader.push(second)[1].pcm))

            reader.reset()
            self.assertEqual(reader.interaction().preset_id, 9)
            reader.select()
            defaults = reader.interaction()
            self.assertIsNone(defaults.preset_id)
            group, = defaults.groups
            self.assertEqual((group.on, group.gain_db, group.allow_on_off, group.allow_gain), (True, 0, True, True))
            self.assertEqual((group.min_gain_db, group.max_gain_db), (-10, 8))
            self.check_pcm(reader.push(first)[1], dry[:N])
        self.assertEqual(initial.groups[0].gain_db, 6)

    def test_switch_and_dry_history(self):
        data = mhas(oam.config(True), mae.MIXED, *oam.frames(True))
        dry = oam.reference(True)
        with library.mpegh_reader(mae=True, objects=True) as reader:
            # Both AUs are in the same input chunk. The new selection must
            # affect the second, including the overlap from the muted objects.
            output = reader.decode([data])
            first = next(output)
            initial = reader.interaction()
            self.assertEqual(initial.preset_id, 7)
            self.assertEqual([(g.id, g.signal_indices, g.switch_id, g.selected, g.on) for g in initial.groups],
                             [(48, (0, 1), 7, True, True), (77, (2, 3), 7, False, False)])
            self.check_pcm(first, scaled(dry[:N], -3, -3, None, None))
            reader.select(preset_id=7, controls=(Control(7, switch_group=True, member=77, gain_db=4),))
            objects = reader.interaction().groups[1]
            self.assertEqual((objects.on, objects.allow_on_off, objects.allow_member, objects.allow_gain,
                              objects.gain_db), (True, False, True, True, 4))
            second, = output
            self.assertEqual((second.access_unit, second.start_sample, second.independent), (1, N, False))
            self.check_pcm(second, scaled(dry[N:], None, None, 4, 4))
            # MAE changes the PCM. OAM endpoints, including their own gains,
            # must follow the metadata history even for muted objects.
            with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=oam.config(True)) as dry_reader:
                a, b = dry_reader.decode(oam.frames(True))
            self.assertEqual((first.object_updates, second.object_updates), (a.object_updates, b.object_updates))
            reader.reset()
            self.assertIsNone(reader.interaction())
            a, b = reader.decode(data[i:i+1] for i in range(len(data)))
            self.assertEqual(a.pcm, first.pcm)
            self.check_pcm(b, scaled(dry[N:], -3, -3, None, None))

    def test_baseline_switch_lengths(self):
        from fixtures.mpegh_downmix import extensions
        from mpegh_lengths import element, lengths
        # Two complete signal groups switch on AU 1. The object's coded
        # history remains live while the default selection mutes its PCM.
        frames = []
        for i, md in enumerate(oam.metadata()):
            front = bed.audio_bits(2, i, sequence='P')
            pair = bed.audio_bits(2, i, sequence='P', frequencies=(6, 7))
            frames.append(packet(2, align(str(1-i) + element(front) + oam.extension(md) + element(pair))))
        dry = oam.reference(True)
        for profile, embedded in ((0x10, False), (0x10, True), (0x0b, False), (0x0b, True)):
            entries = [(3, bits(mae.MIXED))] if embedded else []
            if profile == 0x0b:
                entries.append((7, bits(b'\x00\x10')))
            ext = extensions(*entries) if entries else ''
            cfg = oam.config(True, level=profile, sequence='P', extensions=ext)
            scene = b'' if embedded else packet(3, mae.MIXED)
            with library.mpegh_reader(mae=True, objects=True) as reader:
                with self.assertRaises(ooa.Error) as error:
                    reader.push(packet(1, cfg))
                    if scene:
                        reader.push(scene)
                self.assertEqual(error.exception.status_name, 'corrupt')
                reader.reset()
                header = packet(1, lengths(cfg, objects=True)) + scene
                output = reader.decode([header, *frames])
                self.check_pcm(next(output), scaled(dry[:N], -3, -3, None, None))
                reader.select(controls=(Control(7, switch_group=True, member=77),))
                second, = output
                self.check_pcm(second, scaled(dry[N:], None, None, 0, 0))

    def test_switch_permissions_and_atomicity(self):
        first, second = oam.frames(True)
        with library.mpegh_reader(mae=True, objects=True) as reader:
            for p in (packet(1, oam.config(True)), packet(3, mae.MIXED)):
                self.assertEqual(reader.push(p), (len(p), None))
            reader.select(controls=(Control(7, switch_group=True, member=77, on=False),))
            self.assertEqual([(g.on, g.selected) for g in reader.interaction().groups], [(False, False), (False, True)])
            self.assertFalse(any(reader.push(packet(2, first))[1].pcm))

            reader.select(preset_id=9)
            locked = reader.interaction()
            member = locked.groups[1]
            self.assertEqual((member.on, member.allow_member, member.allow_gain, member.gain_db), (True, False, False, 6))
            for preset, control in ((9, Control(7, switch_group=True, member=48)),
                                    (9, Control(7, switch_group=True, gain_db=1)),
                                    (7, Control(7, switch_group=True, on=False)),
                                    (None, Control(7, switch_group=True, member=76)),
                                    (None, Control(77, gain_db=1))):
                with self.subTest(preset=preset, control=control), self.assertRaises(ooa.Error):
                    reader.select(preset_id=preset, controls=(control,))
                self.assertEqual(reader.interaction(), locked)
            # Repeated scene packets must preserve the current selection.
            reader.push(packet(3, mae.MIXED))
            self.check_pcm(reader.push(packet(2, second))[1], scaled(oam.reference(True)[N:], None, None, 6, 6))

    def test_independent_groups_and_spread(self):
        cfg, first, second = spread.pair()
        payload = mae.scene([mae.BED, mae.OBJECTS], scene_id=None, maximum=3)
        dry = oam.reference(True)
        with library.mpegh_reader(mae=True, objects=True, spread=True) as reader:
            output = reader.decode([mhas(cfg, payload, first, second)])
            a = next(output)
            self.check_pcm(a, dry[:N])
            self.assertFalse(a.uniform_spread)
            self.assertEqual(a.object_updates[0].last.spread, (0., 0., 0.))
            reader.select(controls=(Control(48, gain_db=-10), Control(77, gain_db=8)))
            selected = reader.interaction()
            self.assertEqual((selected.scene_id, selected.preset_id, selected.preset_ids), (None, None, ()))
            for bad in (Control(77, gain_db=8.01), Control(77, gain_db=-10.01), Control(48, gain_db=0)):
                with self.subTest(bad=bad), self.assertRaises(ooa.Error):
                    reader.select(controls=(Control(48, on=False), bad))
                self.assertEqual(reader.interaction(), selected)
            b, = output
            self.check_pcm(b, scaled(dry[N:], -10, -10, 8, 8))
            self.assertEqual(b.object_updates[-1].last.spread, (60., 60., 1.5))

    def test_logical_signal_order(self):
        # Coded order L, Ls, R, Rs, C, LFE. Group 77 selects the first
        # pair by logical slot, while group 31 contains just the LFE.
        cfg = bed.config(6, sequence='PPSF', shifts=(2, 1))
        frames = bed.frames(6, sequence='PPSF', frequencies=(4, 8, 5, 9, 6, 1))
        payload = mae.scene([mae.group(77, (4, 0), on=False), mae.group(31, (3,)),
                             mae.group(19, (1, 2, 5))], [mae.preset(0, 31, gain=203)], maximum=5)
        data = mhas(cfg, payload, *frames)
        dry = bed.reference(6)
        with library.mpegh_reader(mae=True, bed=True) as reader:
            output = reader.decode(data[i:i+1] for i in range(len(data)))
            self.check_pcm(next(output), scaled(dry[:N], None, 0, 0, 6, None, 0))
            self.assertEqual(reader.interaction().preset_id, 0)
            reader.select(controls=(Control(77, on=True),))
            self.check_pcm(next(output), dry[N:])

    def require_matrix(self):
        if library.abi < (1, 130) or not hasattr(library, 'can_decode_mpegh_mae_downmix_matrix'):
            self.skipTest('interactive bed matrices require ABI 1.130')

    def test_matrix_selects_source_conditions(self):
        self.require_matrix()
        options = dict(mae=True, bed=True, downmix_layout=2, input_mode='access_unit')
        dry = bed.reference(6)
        first, second = bed.frames(6)
        path = dmx.linear(ASYMMETRIC, FIVE_ONE)
        with library.mpegh_reader(raw_config=interactive_matrix(), **options) as reader:
            state = reader.interaction()
            self.assertEqual((state.preset_id, state.downmix_id), (7, 9))
            self.assertEqual([(g.signal_indices, g.gain_db) for g in state.groups],
                             [((2, 3, 4, 5), -3.5), ((0, 1), 0)])
            a = reader.push(first)[1]
            self.assertEqual((a.cicp_layout, a.cicp_speakers), (2, (0, 1)))
            self.check_pcm(a, mix(scaled(dry[:N], 0, 0, -3.5, -3.5, -3.5, -3.5), path))
            reader.select(controls=[Control(48, on=False), Control(77, gain_db=4)])
            b = reader.push(second)[1]
            self.check_pcm(b, mix(scaled(dry[N:], None, None, 4, 4, 4, 4), path))
            reader.reset()
            self.check_pcm(reader.push(first)[1], mix(scaled(dry[:N], None, None, 4, 4, 4, 4), path))

        # Two matrices share CICP 2. Only ID 9 has a preset extension.
        cfg = interactive_matrix(duplicate=True)
        for identifier in (None, 5):
            with self.assertRaises(ooa.Error) as err:
                library.mpegh_reader(downmix_id=identifier, raw_config=cfg, **options)
            self.assertEqual(err.exception.status_name, 'unsupported')
        with library.mpegh_reader(downmix_id=4, raw_config=cfg, **options) as reader:
            self.assertEqual(reader.interaction().downmix_id, 4)
            self.check_pcm(reader.push(first)[1], scaled(dry[:N], 6, 6))

    def test_matrix_switch_before_shared_routes(self):
        self.require_matrix()
        # Both pairs feed the same L/R outputs. The second pair uses
        # different frequencies and retains its overlap while muted.
        _, frames, dry = bed.separate_groups(103)
        matrix = dmx.matrix(dmx.STEREO, {(0, 0): -3, (1, 1): -3})
        cfg = dmx.grouped_config((2, 2), [([1, 0], matrix)])
        with library.mpegh_reader(mae=True, bed=True, downmix_layout=2) as reader:
            data = mhas(cfg, mae.MIXED, *frames)
            output = reader.decode(data[i:i+3] for i in range(0, len(data), 3))
            self.check_pcm(next(output), scaled(dry[:N], -6, -6))
            reader.select(controls=[Control(7, switch_group=True, member=77, gain_db=3)])
            b, = output
            self.check_pcm(b, [row[2:] for row in dry[N:]])
            reader.reset()
            # A scene sized to the two target channels misses two source slots.
            with self.assertRaises(ooa.Error) as err:
                list(reader.decode([mhas(cfg, mae.STEREO, *frames)]))
            self.assertEqual(err.exception.status_name, 'unsupported')

    def test_matrix_eq_and_final_overlap(self):
        self.require_matrix()
        # The final selection follows AU 1, so its tail still uses +4 dB.
        cfg, frames, scene, first, second = filtered_matrix()
        with library.mpegh_reader(mae=True, bed=True, downmix_layout=2, downmix_eq=True) as reader:
            reader.push(packet(1, cfg))
            reader.push(packet(3, scene))
            self.assertIsNone(reader.push(packet(2, frames[0]))[1])
            reader.select(controls=[Control(77, gain_db=4)])
            reader.push(TRIM)
            a = reader.push(packet(2, frames[1]))[1]
            reader.select(controls=[Control(77, on=False)])
            b = reader.finish()
            self.assertIs(reader.finish(), ooa.END)
        self.assertEqual((a.access_unit, a.preroll_count, b.access_unit, b.trim_start), (0, 1, 1, 96))
        self.check_pcm(a, first)
        self.check_pcm(b, second)

    def test_switch_after_multiple_channel_groups(self):
        if library.abi < (1, 129):
            self.skipTest('multiple channel groups before objects require ABI 1.129')
        # Group 48 owns the front pair. Switch 7 replaces it with
        # objects X and Y. C/LFE and Rs/Ls keep their physical outputs.
        cfg, a, b = oam.grouped(channel_groups=oam.SPLIT_BED, lengths=True)
        scene = mae.scene([mae.group(24, (8,)), mae.group(48, (5, 4), position=True),
                           mae.group(77, (6, 7), position=True), mae.group(19, (1, 3, 0, 2))],
                          maximum=8, switches=[mae.SWITCH])
        dry = oam.split_reference()
        with library.mpegh_reader(objects=True, mae=True, positions=True) as reader:
            data = mhas(cfg, scene, a, b)
            output = reader.decode(data[i:i+3] for i in range(0, len(data), 3))
            first = next(output)
            self.assertEqual((first.bed_channels, first.cicp_layout, first.cicp_speakers), (6, 0, (2, 3, 5, 4, 0, 1)))
            self.check_pcm(first, scaled(dry[:N], 0, 0, 0, 0, 0, 0, None, None, 0))
            reader.select(controls=[Control(7, switch_group=True, member=77, gain_db=-3, position=(15, 0, 2)),
                                    Control(24, on=False)])
            second, = output
            self.check_pcm(second, scaled(dry[N:], 0, 0, 0, 0, None, None, -3, -3, None))
            self.assertEqual([(u.signal_index, u.first.azimuth, u.last.azimuth, u.last.radius)
                              for u in second.object_updates[:3]],
                             [(6, -30, 45, 2), (7, 30, -15, 2), (8, -30, 30, 1)])
            reader.reset()
            self.assertEqual(next(reader.decode([data])).pcm, first.pcm)

    def test_zero_gain_code(self):
        # The preset's code zero is finite (-95.5 dB). The group's zero
        # lower-limit code instead permits finite gains below -63 dB.
        payload = mae.scene([mae.group(48, (0, 1), minimum=0)], [mae.preset(7, 48, gain=0)])
        with raw(mae.embedded(payload)) as reader:
            first, second = bed.frames(2, sequence='P')
            g, = reader.interaction().groups
            self.assertEqual((g.min_gain_db, g.gain_db), (-float('inf'), -95.5))
            dry = bed.reference(2)
            a = reader.push(first)[1]
            reader.select(preset_id=7, controls=(Control(48, gain_db=-74),))
            b = reader.push(second)[1]
            for block, level in ((a, -95.5), (b, -74)):
                peak = max(map(abs, block.pcm))
                target = max(abs(x) for row in dry[block.start_sample:block.start_sample+N] for x in row)
                self.assertAlmostEqual(peak / target, 10 ** (level / 20), delta=1e-10)

    def require_interactive_hoa(self):
        if library.abi < (1, 133) or not hasattr(library, 'can_decode_mpegh_mae_hoa'):
            self.skipTest('interactive HOA requires ABI 1.133')

    def test_whole_field_gain(self):
        self.require_interactive_hoa()
        # One metadata element, four transports. The first muted AU
        # still supplies the overlap and exponents for the next AU.
        scene = mae.scene([mae.group(77, (0,), on=False)], [mae.preset(2, 77, gain=179)], maximum=0)
        config, frames, field = hoa.config(), hoa.frames(), hoa.reference()
        data = mhas(config, scene, *frames)
        with library.mpegh_reader(mae=True, hoa=True) as reader:
            blocks = reader.decode(data[i:i+3] for i in range(0, len(data), 3))
            first = next(blocks)
            self.check_pcm(first, scaled(field[:N], *[-6]*4))
            reader.select()
            self.assertFalse(any(next(blocks).pcm))
            reader.reset()
            reader.push(packet(1, config))
            reader.push(packet(3, scene))
            reader.select()
            self.assertFalse(any(reader.push(packet(2, frames[0]))[1].pcm))
            reader.select(preset_id=2)
            self.check_pcm(reader.push(packet(2, frames[1]))[1], scaled(field[N:], *[-6]*4))

    def test_compensated_switch_to_objects_and_field(self):
        self.require_interactive_hoa()
        # The default bed is 6 dB quieter than the object + HOA group.
        # Preset 7 starts the switch at -3 dB and leaves position open.
        groups = [mae.group(77, (6, 7, 8), position=True), mae.group(48, range(6), position=True)]
        preset = mae.preset(7, 7, gain=185, lock_position=False)
        scene = mae.scene(groups, [preset], switches=[mae.SWITCH], maximum=8, extension='110',
                          loudness=mae.compensation((132, 108), None, None))
        cfg, units = mixed.m1(scene=scene, lengths=True)
        ref = mixed.m1_reference()
        with library.mpegh_reader(objects=True, hoa=True, mae=True, positions=True,
                                  input_mode='access_unit', raw_config=cfg) as reader:
            self.check_pcm(reader.push(units[0])[1], scaled(ref[:N], *([-3]*6 + [None]*11)))
            reader.select(preset_id=7, controls=[Control(7, switch_group=True, member=77,
                                                        gain_db=3, position=(15, 0, 1))])
            second = reader.push(units[1])[1]
            self.assertEqual([u.last.azimuth for u in second.object_updates], [-15, 45])
            self.check_pcm(second, scaled(ref[N:], *([None]*6 + [-9]*11)))

    def test_m1_object_field_switch(self):
        self.require_interactive_hoa()
        # Switch 7 defaults to objects 6,7. Its other member is the
        # complete eight-transport field, exposed under one metadata ID.
        groups = [mae.group(77, (8,), position=True), mae.group(25, range(6), contiguous=True),
                  mae.group(48, (6, 7), position=True)]
        scene = mae.scene(groups, switches=[mae.SWITCH], maximum=8)
        cfg, units = mixed.m1(scene=scene, lengths=True, preroll=True, position=0, inherit=True)
        ref = mixed.m1_reference(preroll=True)
        with library.mpegh_reader(objects=True, hoa=True, mae=True, positions=True,
                                  input_mode='access_unit', raw_config=cfg) as reader:
            reader.select(controls=[Control(7, switch_group=True, gain_db=-3, position=(15, 0, 1))])
            current = reader.interaction()
            self.assertEqual([(g.signal_indices, g.on, g.allow_position) for g in current.groups],
                             [((8,), False, False), (tuple(range(6)), True, False), ((6, 7), True, True)])
            with self.assertRaises(ooa.Error):
                reader.select(controls=[Control(7, switch_group=True, member=77, position=(15, 0, 1))])
            self.assertEqual(reader.interaction(), current)
            first = reader.push(units[0])[1]
            self.check_pcm(first, scaled(ref[:N], *([0]*6 + [-3]*2 + [None]*9)))
            reader.select(controls=[Control(7, switch_group=True, member=77, gain_db=4), Control(25, on=False)])
            second = reader.push(units[1])[1]
            selected = scaled(ref[N:], *([None]*8 + [4]*9))
            self.check_pcm(second, selected)
            self.assertEqual([(u.signal_index, u.first.azimuth, u.last.azimuth) for u in second.object_updates],
                             [(6, 45, -30), (7, -15, 30)])
            reader.reset()
            self.check_pcm(reader.push(units[0])[1], scaled(ref[:N], *([None]*8 + [4]*9)))
        if library.capabilities()['scene_render']:
            from mpegh_hoa import ear_projection
            matrix = ear_projection('five_one', 2)
            with library.renderer('5.1', sample_rate=48000) as renderer:
                renderer.process(first.scene())
                out = renderer.process(second.scene())
                self.assertEqual((out.start_sample, out.sample_count, out.delay_samples), (N, N, 0))
                for row, plane in zip(matrix, out.planes):
                    for pcm, value in zip(selected, plane):
                        self.assertAlmostEqual(value, sum(g*x for g, x in zip(row, pcm[8:])), delta=1e-6)

    def test_hoa_metadata_ids(self):
        self.require_interactive_hoa()
        # The last MAE ID can expand past bit 31 in interleaved PCM.
        cfg, units, expected = mixed.full_width()
        scene = mae.scene([mae.group(12, range(27), contiguous=True), mae.group(95, (27,))],
                          [mae.preset(2, 95, gain=179)], maximum=27)
        with library.mpegh_reader(objects=True, mae=True, hoa=True) as reader:
            block, = reader.decode([mhas(cfg, scene, *units)])
            self.assertEqual(reader.interaction().groups[1].signal_indices, (27,))
            self.check_pcm(block, scaled(expected, *([0]*27 + [-6]*16)))
        # M1 has nine MAE elements, sixteen transport signals and seventeen
        # output slots. A scene counting either of the latter two is ambiguous.
        for count in (8, 16, 17):
            bad = mae.scene([mae.group(12, range(count), contiguous=True)], maximum=count-1)
            with self.subTest(count=count), self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(objects=True, mae=True, hoa=True, input_mode='access_unit',
                                     raw_config=mixed.m1(scene=bad)[0])
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_group_gain_and_object_ramp(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        from mpegh_oam_render import LAYOUTS
        positions = (((20, 0, 6, 32), (-20, 0, 0, 20)), ((-20, 0, 0, 8), (20, 0, 6, 32)))
        for cicp, layout, slots in LAYOUTS:
            channels = len(slots)
            config = oam.config(bed_cicp=cicp, step=N)
            groups = [mae.group(48, tuple(reversed(range(channels)))),
                      mae.group(77, (channels, channels+1), contiguous=True)]
            scene = mae.scene(groups, [mae.preset(4, 77, gain=203, locked=True)], maximum=channels+1)
            frames = [oam.au(i, align(oam.intra(coords)), bed_cicp=cicp) for i, coords in enumerate(positions)]
            dry = oam.reference(bed_cicp=cicp)
            with library.mpegh_reader(mae=True, objects=True) as reader:
                blocks = reader.decode([mhas(config, scene, *frames)])
                first = next(blocks)
                reader.select(controls=(Control(48, gain_db=-10), Control(77, gain_db=8)))
                second, = blocks
            with self.subTest(layout=layout), library.renderer(layout, sample_rate=48000) as renderer:
                for k, block in enumerate((first, second)):
                    gains = (0, 6) if not k else (-10, 8)
                    expected = scaled(dry[k*N:(k+1)*N], *([gains[0]]*channels + [gains[1]]*2))
                    self.check_pcm(block, expected)
                    out = renderer.process(block.scene())
                    self.assertEqual((out.start_sample, out.sample_count, out.delay_samples), (k*N, N, 0))
                    for n, row in enumerate(expected):
                        # The two objects exchange the front speakers over AU 1.
                        t = (n+1)/N if k else 0.
                        x, y = row[-2:]
                        target = [row[ch] for ch in slots]
                        target[0] += (1-t)*x + t*y
                        target[1] += t*x*10**(-.6) + (1-t)*y*10**(-.3)
                        for ch, sample in enumerate(target):
                            self.assertAlmostEqual(out.planes[ch][n], sample, delta=1e-7)
                self.assertIsNone(renderer.drain())

    def test_unsupported_scenes(self):
        # Downmix ID 2 replaces the base ON condition by OFF.
        downmix = mae.scene([mae.BED], [mae.preset(7, 48)], extension='01' '00001' '0000010' '0000' '0' '0110000' '0')
        position = mae.scene([mae.group(48, (0, 1), position=True)], [mae.preset(7, 48, position=True)])
        for payload in (downmix, position, mae.scene([mae.BED], maximum=0)):
            with self.subTest(payload=payload.hex()), self.assertRaises(ooa.Error) as rejected:
                raw(mae.embedded(payload))
            self.assertEqual(rejected.exception.status_name, 'unsupported')
        with library.mpegh_reader(mae=True, bed=True) as reader:
            first, second = bed.frames(2)
            data = mhas(bed.config(2), mae.STEREO, first) + packet(3, mae.scene([mae.BED])) + packet(2, second)
            output = reader.decode([data])
            self.assertEqual(next(output).frames, N)
            with self.assertRaises(ooa.Error) as rejected:
                next(output)
            self.assertEqual(rejected.exception.status_name, 'unsupported')


class MaeCli(ObjectFile):
    def test_user_packet_switches_and_timeline(self):
        groups = [mae.group(77, (8,)), mae.group(25, range(6), contiguous=True), mae.group(48, (6, 7))]
        scene = mae.scene(groups, switches=[mae.SWITCH], maximum=8)
        cfg, (a, b) = mixed.m1(lengths=True, preroll=True, inherit=True)
        left = interaction(status(77, on=False), status(48, gain=68), status(25, gain=60))
        right = interaction(status(25), status(48, on=False), status(77, gain=61))
        first = mhas(cfg, scene) + packet(12, left) + TRIM + packet(2, a)
        second = packet(12, right) + packet(2, b)
        dry = mixed.m1_reference(preroll=True)
        expected = (scaled(dry[96:N], *([-4]*6+[4]*2+[None]*9)) +
                    scaled(dry[N:], *([0]*6+[None]*2+[-3]*9)))
        profile = 'mpegh-oam-hoa'
        report, pcm = self.decode(first+second, '--mae', 'stream', profile=profile)
        self.assertEqual((report['mae_user_packets'], report['embedded_preroll_units']), (2, 1))
        bed.compare('user interaction', pcm, expected, speakers=range(17))
        _, skipped = self.decode(first+second, '--mae', 'stream', '--preroll', '1', profile=profile)
        self.assertEqual(skipped, pcm[-N*17*4:])
        for start in (None, 2**35):
            cut = (130, (start or 0) + N-132)
            data, _ = wrap(first, second, ticks=[N-96, N], start=start, sync=[True, False],
                           edits=[cut, (21, -1), cut], edit_version=1)
            report, pcm = self.decode(data, *MOVIE, '--mae', 'stream', profile=profile)
            self.assertEqual((report['mae_user_packets'], report['decoded_access_units']), (2, 2))
            span = expected[N-132:N-2]
            bed.compare('user edit', pcm, span+[(0.,)*17]*21+span, speakers=range(17))

    def test_user_packet_and_command_precedence(self):
        a, b = bed.frames(2)
        mute = packet(12, interaction(status(48, on=False), preset=9))
        data = mhas(bed.config(2), mae.STEREO)+mute+packet(2, a)+mute+packet(2, b)
        info, pcm = self.decode(data, '--mae', 'initial', profile='mpegh-fd')
        self.assertEqual((info['mae_selections'][0]['preset_id'], info['mae_preset_id']), (7, 9))
        bed.compare(2, pcm, scaled(bed.reference(2)[:N], 6, 6)+[(0., 0.)]*N)
        info, pcm = self.decode(data, profile='mpegh-mae')
        self.assertEqual((info['mae_preset_id'], pcm), (9, bytes(2*N*8)))
        self.decode(data, profile='mpegh-fd', reject=True)
        self.decode(data + packet(12, b''), profile='mpegh-mae', reject=True)

    def test_spread_group_gains(self):
        cfg, first, second = spread.pair()
        scene = mae.scene([mae.BED, mae.OBJECTS], maximum=3)
        info, pcm = self.decode(mhas(cfg, scene, first, second), '--mae', 'default',
                                '--mae-group', '48,gain=-10', '--mae-group', '77,gain=+8',
                                profile='mpegh-oam-spread')
        self.assertEqual((info['uniform_spread'], info['object_count']), (False, 2))
        bed.compare('OAM', pcm, scaled(oam.reference(True), -10, -10, 8, 8), speakers=['L', 'R', 'X', 'Y'])

    def test_field_initial_and_directory_defaults(self):
        scene = mae.scene([mae.group(12, (0,), on=False)], [mae.preset(2, 12, gain=179)], maximum=0)
        data = mhas(hoa.config(), scene, *hoa.frames())
        field = hoa.reference()
        profile = 'mpegh-hoa'
        self.decode(data, profile=profile, reject=True)
        # The first explicit selection is at AU 1. The initial preset
        # remains active at AU 0 even though the group's default is off.
        info, pcm = self.decode(data, '--mae', '1:default', profile=profile)
        self.assertEqual([(s['access_unit'], s['preset_id']) for s in info['mae_selections']], [(0, 2), (1, None)])
        self.assertEqual(pcm[N*16:], bytes(N*16))
        bed.compare('HOA', pcm[:N*16], scaled(field[:N], *[-6]*4), speakers=range(4))
        info, pcm = self.decode(data, '--mae', 'default', '--mae-group', '12,on,gain=-2.5',
                                '--mae', '1:initial', profile=profile)
        self.assertEqual(info['mae_preset_id'], 2)
        expected = scaled(field[:N], *[-2.5]*4) + scaled(field[N:], *[-6]*4)
        bed.compare('HOA', pcm, expected, speakers=range(4))

    def test_bed_field_downmix_conditions(self):
        from mpegh_hoa import mixed_fixed
        cfg, units, speakers, field = mixed_fixed(5, 1, preroll=True, early=True)
        # ID 5 is the complete sound field. It shares a group with the
        # centre and surround pair. Downmix 9 changes only that group.
        data = mhas(cfg, mae.SURROUND, *units)
        for identifier, gains in ((9, [0, 0]+[-3.5]*7), (4, [6, 6]+[0]*7)):
            info, pcm = self.decode(data, '--downmix-id', str(identifier), '--mae', 'initial',
                                    profile='mpegh-bed-hoa')
            self.assertEqual((info['mae_downmix_id'], info['mae_preset_id'], info['bed_group_starts']),
                             (identifier, 7, [0]))
            rows = scaled((a+b for a, b in zip(speakers, field)), *gains)
            bed.compare('bed+HOA', pcm, rows, speakers=range(9))

    def test_m1_switch_across_edits(self):
        groups = [mae.group(77, (8,)), mae.group(25, range(6), contiguous=True), mae.group(48, (6, 7))]
        scene = mae.scene(groups, switches=[mae.SWITCH], maximum=8)
        profile = 'mpegh-oam-hoa'
        args = ('--mae', 'default', '--mae-group', '25,gain=-4.5', '--mae-switch', '7,gain=4',
                '--mae', '1:default', '--mae-switch', '7,member=77,gain=-3')
        raw = mixed.m1_reference(preroll=True)
        # The second selection restores the bed and switches to the
        # field, including its overlap from the preceding muted AU.
        first = scaled(raw[:N], *([-4.5]*6+[4]*2+[None]*9))
        second = scaled(raw[N:], *([0]*6+[None]*2+[-3]*9))
        for bare in (False, True):
            cfg, units = mixed.m1(scene=scene if bare else None, lengths=True, preroll=True,
                                  inherit=True, position=0)
            if bare:
                boxes = box(b'mhaC', bytes([1, cfg[0], 6, 0, len(cfg)]) + cfg)
                prefix = first
            else:
                boxes = b''
                units = [mhas(cfg, scene) + TRIM + packet(2, units[0]), packet(2, units[1])]
                prefix = first[96:]
                info, pcm = self.decode(b''.join(units), *args, '--preroll', '1', profile=profile)
                self.assertEqual((info['access_units'], info['embedded_preroll_units']), (1, 1))
                bed.compare('M1', pcm, second, speakers=range(17))
            for start in (None, 2**35):
                cut = (103, (start or 0) + len(prefix) - 41)
                movie, _ = wrap(*units, codec=b'mha1' if bare else b'mhm1', boxes=boxes, start=start,
                                ticks=[len(prefix), N], sync=[True, False], edit_version=1,
                                edits=[cut, (17, -1), cut])
                excerpt = prefix[-41:] + second[:62]
                edited = excerpt + [(0.,)*17]*17 + excerpt
                for clock, expected in ((TRACK, prefix+second), (MOVIE, edited)):
                    info, pcm = self.decode(movie, *args, *clock, profile=profile)
                    self.assertEqual((info['hoa_order'], info['channels'], info['object_count'],
                                      info['embedded_preroll_units'], info['frames']), (2, 17, 2, 1, len(expected)))
                    self.assertEqual([[g['id'] for g in s['groups'] if g['on']] for s in info['mae_selections']],
                                     [[25, 48], [77, 25]])
                    bed.compare('M1', pcm, expected, speakers=range(17))

    def test_switch_on_fully_trimmed_completion(self):
        cfg, units = mixed.segmented()
        scene = mae.scene([mae.group(48, (2, 3)), mae.group(77, (5,)), mae.group(10, (0, 1, 4))],
                          switches=[mae.SWITCH], maximum=5)
        # AU 2 completes the HOA update and enables the field. AU 3
        # completes the OAM update after a repeated scene announcement.
        data = (mhas(cfg, scene, *units[:2]) + packet(17, b'\xa4\0') + packet(2, units[2])
                + packet(1, cfg) + packet(3, scene) + packet(2, units[3]))
        info, pcm = self.decode(data, '--metadata-timing', 'ooa-end', '--mae', 'default',
                                '--mae-switch', '7,off,member=77', '--mae', '2:default',
                                '--mae-switch', '7,member=77,gain=-3', profile='mpegh-oam-hoa')
        self.assertEqual((info['bed_group_starts'], info['frames']), ([0, 1], 3*N))
        muted = info['mae_selections'][0]['groups'][1]
        self.assertEqual((muted['switch_id'], muted['selected'], muted['on']), (7, True, False))
        raw = mixed.segmented_reference()
        prefix = [0, 0, None, None, 0]
        expected = scaled(raw[:2*N], *prefix, *[None]*4) + scaled(raw[3*N:], *prefix, *[-3]*4)
        bed.compare('OAM+HOA', pcm, expected, speakers=range(9))
        # The fully discarded AU still occupies index 2. Enabling the
        # field at index 3 restores exactly the same last block.
        _, late = self.decode(data, '--metadata-timing', 'ooa-end', '--mae', '3:default',
                              '--mae-switch', '7,member=77,gain=-3', profile='mpegh-oam-hoa')
        self.assertEqual(late[-N*9*4:], pcm[-N*9*4:])

    def test_mae_invalid_selection_cleanup(self):
        data = mhas(oam.config(True), mae.MIXED, *oam.frames(True))
        for value, args in (('1:9', ('--mae-switch', '7,member=48')), ('2:default', ()), ('4', ()),
                            ('1:7', ('--mae-switch', '7,gain=8.1')), ('7', ('--mae-group', '48,on')),
                            ('7', ('--mae-switch', '7,member=77', '--mae-switch', '7,gain=1'))):
            with self.subTest(value=value, args=args):
                self.decode(data, '--mae', value, *args, profile='mpegh-oam-mae', reject=True)
        for args in (('--mae', '1:7', '--mae', '1:9'), ('--mae', '32'), ('--mae-switch', '7,on'),
                     ('--mae', '7', '--mae-group', '48,member=77'), ('--mae', '7', '--mae-switch', '7,on,off'),
                     ('--mae', '7', '--mae-switch', '7,gain=3dB'), ('--mae', '7', '--mae-group', '77,')):
            with self.subTest(args=args):
                self.decode(data, *args, profile='mpegh-oam-mae', reject=2)

    def test_delayed_matrix_switch(self):
        # The new choice applies to the second input AU while the
        # decoder emits the first one.
        cfg, units, scene, first, second = filtered_matrix()
        data = mhas(cfg, scene, units[0]) + TRIM + packet(2, units[1])
        info, pcm = self.decode(data, '--downmix-layout', '2', '--downmix-eq', '--mae', '7',
                                '--mae', '1:default', '--mae-group', '77,gain=4', profile='mpegh-fd')
        self.assertEqual((info['mae_preset_id'], info['frames']), (None, 2*N-96))
        bed.compare(2, pcm, first + second)
        change = interaction(status(48, on=False), status(77, gain=68), preset=7)
        data = mhas(cfg, scene, units[0]) + packet(12, change) + TRIM + packet(2, units[1])
        _, packet_pcm = self.decode(data, '--downmix-layout', '2', '--downmix-eq', profile='mpegh-mae')
        self.assertEqual(packet_pcm, pcm)

    def test_matrix_direct_and_selected_id(self):
        dry = bed.reference(6)
        first, second = bed.frames(6)
        options = ('--downmix-layout', '2')
        stream = mhas(interactive_matrix(embedded=False), mae.SURROUND, first, second)
        info, pcm = self.decode(stream, *options, profile='mpegh-mae')
        self.assertEqual((info['mae_downmix_id'], info['downmix_id'], info['mae_preset_id']), (9, 9, 7))
        source = scaled(dry, 0, 0, -3.5, -3.5, -3.5, -3.5)
        bed.compare(2, pcm, mix(source, dmx.linear(ASYMMETRIC, FIVE_ONE)))
        self.decode(stream, *options, '--downmix-id', '4', profile='mpegh-mae', reject=True)
        alternate = mhas(interactive_matrix(embedded=False, duplicate=True), mae.SURROUND, first, second)
        info, pcm = self.decode(alternate, *options, '--downmix-id', '4', profile='mpegh-mae')
        self.assertEqual((info['mae_downmix_id'], info['downmix_id']), (4, 4))
        bed.compare(2, pcm, scaled(dry, 6, 6))

    def test_compensation_follows_downmix_preset(self):
        # Only group 77 is metered, including when matrix 4 uses just
        # group 48. Matrix 9 replaces the base condition.
        scene = mae.surround(mae.compensation((), None, ('10', None)))
        data = mhas(interactive_matrix(embedded=False, duplicate=True), scene, *bed.frames(6))
        channels = bed.reference(6)
        for identifier in (4, 9):
            _, pcm = self.decode(data, '--downmix-layout', '2', '--downmix-id', str(identifier),
                                 '--mae', '7', '--mae-group', '77,gain=2.5', profile='mpegh-mae')
            if identifier == 4:
                bed.compare(2, pcm, scaled(channels, 3.5, 3.5))
            else:
                source = scaled(channels, -6, -6, -3.5, -3.5, -3.5, -3.5)
                bed.compare(2, pcm, mix(source, dmx.linear(ASYMMETRIC, FIVE_ONE)))

    def test_active_matrix_and_movie(self):
        # Two identical tones have the same EQ. After MAE and the matrix
        # the paths are 0 and +2 dB, so each band has constant power ratio.
        filters = [(0, [(200, 1, 6)])]
        matrix = dmx.matrix(dmx.STEREO, {(0, 0): 0, (1, 0): -4}, outputs=(2,), symmetric=[False],
                            equalizer=dmx.equalizers(filters, [0, 0]))
        target = dmx.downmix_config([(9, 1, 1, [([0], matrix)])], passive=False)
        scene = mae.scene([mae.group(48, (0,)), mae.group(77, (1,))], [mae.preset(7, 77, gain=203)])
        tones = [bed.audio_bits(2, i, sequence='S', frequencies=(4,)) * 2 for i in (0, 1)]
        first = align('1' + oam.roll(align('10' + tones[0])) + tones[0])
        second = align('00' + tones[1])
        dry = [x for x, _ in bed.synthesize(2, (0, 0, 1, None))[:3*N+256]]
        filtered = dmx.filter_input(dry, dmx.frequency_bands(filters, [0])[0])
        expected = [(x * (1 + 10**.2)**.5,) for x in filtered[N:]]
        for raw in (True, False):
            items = [(1, target), (3, bits(scene))] if raw else [(1, target)]
            cfg = bed.config(2, preroll=True, extensions=dmx.extensions(*items))
            units = [first, second] if raw else [mhas(cfg, scene, first), packet(2, second)]
            boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg) if raw else b''
            for start in (None, 2**35):
                base = (start or 0) + N-35
                movie, _ = wrap(*units, codec=b'mha1' if raw else b'mhm1', boxes=boxes, start=start,
                                sync=[True, False], edits=[(201, base)], edit_version=1)
                for clock, rows in ((TRACK, expected), (MOVIE, expected[N-35:N+166])):
                    info, pcm = self.decode(movie, *clock, '--downmix-layout', '1', '--active-downmix',
                                            '--downmix-eq', profile='mpegh-mae')
                    self.assertEqual((info['downmix_id'], info['mae_preset_id'], info['frames']), (9, 7, len(rows)))
                    bed.compare(1, pcm, rows)

    def test_mhas_and_mhm1(self):
        cfg = oam.config(True)
        first, second = oam.frames(True)
        head = mhas(cfg, mae.MIXED) + TRIM + packet(2, first)
        tail = packet(2, second)
        movie, _ = wrap(head, tail, ticks=[N-96, N], sync=[True, False])
        expected = scaled(oam.reference(True)[96:], -3, -3, None, None)
        for data, options in ((head + tail, ()), (movie, TRACK)):
            report, pcm = self.decode(data, *options, profile='mpegh-oam-mae')
            self.assertEqual((report['profile'], report['mae_preset_id'], report['frames']),
                             ('mpegh_oam_fd', 7, len(expected)))
            bed.compare('MAE', pcm, expected, speakers=['L', 'R', 'X', 'Y'])
        change = packet(3, mae.scene([mae.BED, mae.OBJECTS], maximum=3))
        self.decode(head + change + tail, profile='mpegh-oam-mae', reject=True)

    def test_mha1_preroll(self):
        front = bed.audio_bits(2, 0, sequence='P')
        first = align('1' + oam.roll(align('10' + front)) + front)
        second = align('00' + bed.audio_bits(2, 1, sequence='P'))
        for payload, chosen, level in ((mae.STEREO, 7, 6), (mae.scene([mae.BED]), None, 0)):
            cfg = mae.embedded(payload, preroll=True)
            boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
            data, _ = wrap(first, second, codec=b'mha1', boxes=boxes, sync=[True, False])
            report, pcm = self.decode(data, *TRACK, profile='mpegh-mae')
            self.assertEqual((report['profile'], report['mae_preset_id'], report['embedded_preroll_units']),
                             ('mpegh_stereo_fd', chosen, 1))
            bed.compare(2, pcm, scaled(bed.reference(2, preroll=True), level, level))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    from ooa.mpegh import MpeghControl as Control
    library = ooa.Library(sys.argv[1])
    suites = ['MaeHost']
    if len(sys.argv) == 4:
        ObjectFile.tool = sys.argv[3]
        suites.append('MaeCli')
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
