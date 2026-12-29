# SPDX-License-Identifier: Apache-2.0
"""The installed Python IAMF/OAR wrapper against the installed C11 IAMF player.

--library and --python-dir name the installed SDK, --c-player the
ooa_c_iamf_player built against it, and --full and --seek the streams
ooa_iamf_c_api_fixture writes. Python's rendered PCM, valid samples and
drained tail must equal the C consumer's, byte for byte.
"""
import argparse
import array
import dataclasses
import gc
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

block = 480

# Output order from liboar's loudspeaker layouts. Equal channel counts
# do not imply the same speaker sequence.
extended_channels = {
    "1.0": "M+000",
    "3.1.2": "M+030 M-030 M+000 LFE1 U+045 U-045",
    "5.1.2": "M+030 M-030 M+000 LFE1 M+110 M-110 U+030 U-030",
    "7.1.2": "M+030 M-030 M+000 LFE1 M+090 M-090 M+135 M-135 U+045 U-045",
    "7.1.5.4": ("M+030 M-030 M+000 LFE1 M+090 M-090 M+135 M-135 U+045 U-045 T+000 U+135 U-135 "
                "B+045 B-045 B+135 B-135"),
    "10.2.9.3": ("M+060 M-060 M+000 LFE1 M+135 M-135 M+030 M-030 M+180 LFE2 M+090 M-090 U+045 U-045 "
                 "U+000 T+000 U+135 U-135 U+090 U-090 U+180 B+000 B+045 B-045"),
    "system-e": "M+030 M-030 M+000 LFE1 M+110 M-110 U+030 U-030 U+110 U-110 B+000",
    "system-f": "M+000 M+030 M-030 U+045 U-045 M+090 M-090 M+135 M-135 U+180 LFE1 LFE2",
    "system-g": "M+030 M-030 M+000 LFE1 M+090 M-090 M+135 M-135 U+045 U-045 U+135 U-135 M+025 M-025",
}


def interleave(planes):
    out = array.array("f", bytes(4 * len(planes) * (len(planes[0]) if planes else 0)))
    for c, plane in enumerate(planes):
        out[c::len(planes)] = plane
    return out


class IamfTests(unittest.TestCase):
    def setUp(self):
        self.library = ooa.Library(library_path)
        if not self.library.capabilities()["iamf_decode"]:
            self.skipTest("this SDK has no IAMF reader")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)

    def decode(self, data, **options):
        with self.library.iamf_reader(**options) as reader:
            return list(reader.decode(data[i:i + 4096] for i in range(0, len(data), 4096)))

    def test_catalogue_lists_presentations_before_decoding(self):
        data = full.read_bytes()
        catalogue = ooa.iamf.catalogue(self.library, data)
        self.assertEqual([(p.id, p.labels, p.supported) for p in catalogue.presentations],
                         [(0, (("en-us", "Moving object"),), True), (200, (("en-us", "Stereo bed"),), True)])
        self.assertEqual([(c.codec, c.decoded, c.sample_rate) for c in catalogue.codecs], [("ipcm", True, 48000)])
        self.assertEqual([(e.id, e.type, e.channels) for e in catalogue.elements], [(0, "object", 1), (20, "channel", 2)])
        mix, = catalogue.presentations[0].sub_mixes
        self.assertEqual(([e.element_id for e in mix.elements], mix.output_mix_gain_parameter_id), ([0], 31))
        self.assertEqual(data[catalogue.descriptor_bytes] >> 3, 4)  # A temporal delimiter follows.
        self.assertIsNone(ooa.iamf.catalogue(self.library, data[:9], at_end=False))
        with self.assertRaises(ooa.Error) as raised:
            ooa.iamf.catalogue(self.library, data[:9])
        self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]), ("corrupt", "iamf_obu"))

    def test_frames_carry_trims_signals_and_parameters(self):
        frames = self.decode(full.read_bytes())
        infos = [f.info() for f in frames]
        self.assertEqual([i.start_sample for i in infos], [0, block, 2 * block, 3 * block])
        self.assertEqual(frames[0].copy().codec_valid[0], 17)
        self.assertEqual(frames[-1].copy().codec_valid[1], block - 23)
        native = frames[1].native()
        self.assertEqual((native.presentation_id, [e.element_id for e in native.elements]), (0, [0]))
        gain, = native.element_gains
        self.assertEqual((gain.id, gain.type, gain.subblocks[0].animation), (30, "mix_gain", "linear"))
        self.assertEqual((gain.subblocks[0].values[0][0].start, gain.subblocks[0].values[0][0].end), (0, -6))
        position, = native.positions
        self.assertEqual((position.id, position.type), (0, "polar"))
        self.assertEqual([g.id for g in native.output_gains], [31])
        scene = frames[1].scene()
        self.assertEqual((scene.start_sample, scene.sample_count, len(scene.planes)), (block, block, 1))
        bed = self.decode(full.read_bytes(), presentation=200)
        self.assertEqual([e.element_id for e in bed[0].native().elements], [20])
        self.assertNotEqual(bed[0].copy().signal_ids, frames[0].copy().signal_ids)

    def test_scene_copies_carry_paths_and_gains(self):
        frames = self.decode(full.read_bytes())
        scenes = [f.scene() for f in frames]
        self.assertEqual([len(s.elements[0].iamf_gains) for s in scenes], [0, 1, 1, 2])
        # Unit 1: the element gain falls linearly from 0 to -6 dB over the unit.
        (subblock,), = scenes[1].elements[0].iamf_gains
        self.assertEqual((subblock.begin_sample, subblock.end_sample, subblock.gain_db.shape, subblock.gain_db.start,
                          subblock.gain_db.end), (block, 2 * block, "linear", 0, -6))
        # Unit 2: the position steps to +30 degrees, then moves along the great circle to -30.
        held, moving = [u for u in scenes[2].updates if u.element_id == scenes[2].elements[0].id]
        self.assertEqual((held.kind, held.iamf_position.coordinates, held.iamf_position.values[0].shape),
                         ("iamf_motion", "polar", "step"))
        self.assertEqual((moving.begin_sample, moving.end_sample, moving.iamf_position.values[0].shape,
                          moving.first.position, moving.last.position), (2 * block + 1, 3 * block, "linear",
                                                                         (30, 0, 1), (-30, 0, 1)))
        # Unit 3: the output mix gain enters as a track of its own.
        self.assertEqual([t[0].gain_db.start for t in scenes[3].elements[0].iamf_gains], [-6, -6])
        if not self.library.capabilities()["scene_render"]:
            return
        # The copies, recreated through frame_create, render with their gains: at +30 degrees in unit 1
        # the left speaker carries the signal falling linearly in dB, at -30 degrees in unit 3 the right
        # speaker carries it 12 dB down.
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            out = [renderer.process(scene) for scene in scenes]
        for n in range(0, block, 37):
            x1, x3 = scenes[1].planes[0][n], scenes[3].planes[0][n]
            self.assertAlmostEqual(out[1].planes[0][n], x1 * 10 ** (-6 * n / block / 20), delta=1e-6)
            self.assertAlmostEqual(out[3].planes[1][n], x3 * 10 ** (-12 / 20), delta=1e-6)
            self.assertEqual((out[1].planes[1][n], out[3].planes[0][n]), (0, 0))
        # A bed copied with a gain track of its own renders each channel through that gain.
        bed = self.decode(full.read_bytes(), presentation=200)[0].scene()
        track = (ooa.scene.IamfGainSubblock(0, block, ooa.scene.IamfCurve("linear", 0, -12)),)
        gained = dataclasses.replace(bed, elements=(dataclasses.replace(bed.elements[0], iamf_gains=(track,)),))
        with self.library.renderer("2.0", sample_rate=48000) as renderer:
            stereo = renderer.process(gained)
        for n in range(0, block, 37):
            for c in range(2):
                self.assertAlmostEqual(stereo.planes[c][n], bed.planes[c][n] * 10 ** (-12 * n / block / 20), delta=1e-6)

    def test_rendering_matches_the_c_consumer(self):
        cases = [(full, p, t, 4 * block - 17 - 23) for p, t in ((0, "5.1"), (0, "binaural"), (200, "5.1"))]
        if args.host_fixtures:
            source = Path(args.host_fixtures) / "headphone-layers.iamf"
            cases.extend((source, p, "binaural", 480) for p in (100, 101, 102))
        for source, presentation, target, expected in cases:
            with self.subTest(presentation=presentation, target=target):
                frames = self.decode(source.read_bytes(), presentation=presentation, target=target)
                pcm = array.array("f")
                raw = valid = drained = 0
                with ooa.iamf.OarRenderer(self.library, frames[0], target) as renderer:
                    for frame in frames:
                        rendered = renderer.process(frame)
                        raw += rendered.sample_count
                        valid += len(rendered.valid()[0])
                        pcm.extend(interleave(rendered.planes))
                    while True:
                        tail = renderer.drain()
                        if tail is None:
                            break
                        drained += tail.sample_count
                        pcm.extend(interleave(tail.planes))
                    channels = len(renderer.channels)
                    delay = renderer.delay_samples
                out = self.work / f"c-{presentation}-{target}.f32"
                call = subprocess.run([c_player, source, target, str(presentation), out], capture_output=True, text=True,
                                      check=True)
                summary = dict(item.split("=") for item in call.stdout.splitlines()[-1].split())
                self.assertEqual((int(summary["raw_frames"]), int(summary["valid_frames"]),
                                  int(summary["drained_frames"]), int(summary["delay"])), (raw, valid, drained, delay))
                self.assertEqual(valid, expected)
                self.assertEqual(len(pcm), (raw + drained) * channels)
                self.assertEqual(pcm.tobytes(), out.read_bytes())
                if presentation == 100:
                    # The authored stereo layer passes through directly in mode 0.
                    self.assertEqual((delay, drained), (0, 0))
                    self.assertEqual([(i, x) for i, x in enumerate(pcm) if x], [(34, 0.25), (59, -0.125)])
                elif target == "binaural":
                    self.assertGreater(drained, 0)

    def test_scalable_layer_selection_on_creation_and_reset(self):
        if not args.host_fixtures:
            self.skipTest("needs the scalable IAMF fixtures")
        folder = Path(args.host_fixtures)
        data = (folder / "headphone-layers.iamf").read_bytes()
        with self.library.iamf_reader(presentation=100, target="binaural") as reader:
            for index, (mode, target, channels) in enumerate((
                (0, "binaural", 2), (1, "binaural", 6), (2, "binaural", 6),
                (2, "2.0", 2), (0, None, 6), (0, "5.1", 6),
            )):
                if index:
                    reader.reset(presentation=100 + mode, target=target)
                frame, = reader.decode([data[:5], data[5:]])
                self.assertEqual(frame.native().elements[0].signal_count, channels)
                pcm = frame.scene().planes
                self.assertEqual((pcm[0][17], pcm[1][29]), (0.25, -0.125) if channels == 2 else (0, 0))
                frame.release()
        with patch.object(self.library, "abi", (1, 129)):
            with self.assertRaises(ooa.CapabilityError) as refused:
                self.library.iamf_reader(target="binaural")
            self.assertFalse(refused.exception.recognized)

    def test_oar_targets_require_the_negotiated_extension(self):
        frame = self.decode(full.read_bytes())[0]
        # A scene renderer can support 5.1.2 on a library whose OAR does not.
        with patch.object(self.library, "abi", min(self.library.abi, (1, 118))):
            self.assertFalse(self.library.can_render_oar_extended_targets())
            for target in extended_channels:
                with self.assertRaises(ooa.CapabilityError) as refused:
                    ooa.iamf.OarRenderer(self.library, frame, target)
                self.assertEqual(refused.exception.feature, "oar_extended_targets")
                self.assertFalse(refused.exception.recognized)
            with ooa.iamf.OarRenderer(self.library, frame, "5.1") as renderer:
                self.assertTrue(any(renderer.process(frame).valid()[0]))

    def test_oar_extended_speakers_and_stereo_routing(self):
        if not self.library.can_render_oar_extended_targets():
            self.skipTest("requires extended OAR targets")
        # The two independently authored LPCM tracks distinguish permutations
        # even when different layouts use the same number of outputs.
        frames = self.decode(full.read_bytes(), presentation=200)
        special = {"M+025": ("front_left_of_centre", 0), "M-025": ("front_right_of_centre", 0),
                   "B+135": ("custom", 0x4274424C), "B-135": ("custom", 0x42744252),
                   "U+180": ("top_rear_centre", 0), "LFE1": ("lfe", 0), "LFE2": ("lfe2", 0)}
        for target, order in extended_channels.items():
            with self.subTest(target=target), ooa.iamf.OarRenderer(self.library, frames[0], target) as renderer:
                self.assertEqual([c.name for c in renderer.channels], order.split())
                for channel in renderer.channels:
                    name, speaker = channel.name, channel.speaker
                    if name in special:
                        self.assertEqual((speaker.name, speaker.custom_id), special[name])
                    if name.startswith("LFE"):
                        self.assertIsNone(speaker.position)
                    else:
                        elevation = {"M": 0, "U": 30, "T": 90, "B": -30}[name[0]]
                        if target == "system-f" and name == "U+180":
                            elevation = 45
                        self.assertEqual(speaker.position, (int(name[1:]), elevation, 1))
                for frame in frames:
                    source = frame.scene()
                    out = renderer.process(frame)
                    self.assertEqual((out.start_sample, out.codec_valid), (source.start_sample, source.codec_valid))
                    valid = slice(*source.codec_valid)
                    left, right = (p[valid] for p in source.planes)
                    self.assertNotEqual(left, right)
                    planes = out.valid()
                    for index, channel in enumerate(renderer.channels):
                        plane = planes[index]
                        if target == "1.0":
                            self.assertEqual(list(plane), [(a + b) / 2 for a, b in zip(left, right)])
                        elif channel.name in ("M+030", "M-030"):
                            self.assertEqual(plane, left if channel.name == "M+030" else right)
                        else:
                            self.assertFalse(any(plane), channel.name)
                self.assertIsNone(renderer.drain())

    def test_speaker_switch_needs_version_and_complete_table_entry(self):
        frames = self.decode(full.read_bytes())
        slot = ooa.Table.oar_set_speaker_target
        short = ooa.Table.from_buffer_copy(self.library._table)
        short.written_size = min(short.written_size, slot.offset + slot.size - 1)
        with ooa.iamf.OarRenderer(self.library, frames[0], "5.1") as renderer:
            renderer.process(frames[0])
            # Even a callable pointer is outside the negotiated API in either case.
            for field, value in (("abi", min(self.library.abi, (1, 118))), ("_table", short)):
                with self.subTest(field=field), patch.object(self.library, field, value):
                    with self.assertRaises(ooa.Error) as refused:
                        renderer.set_speaker_target("7.1", frames[0])
                    self.assertEqual(refused.exception.status_name, "abi_mismatch")
            self.assertEqual((renderer.target, renderer.process(frames[1]).start_sample), ("5.1", block))

    def require_speaker_switch(self):
        slot = ooa.Table.oar_set_speaker_target
        if self.library.abi < (1, 119) or self.library._table.written_size < slot.offset + slot.size:
            self.skipTest("requires the OAR speaker switch entry")

    def test_speaker_switch_preserves_position_and_clock(self):
        self.require_speaker_switch()
        frames = self.decode(full.read_bytes(), epoch=4, start_sample=-123)
        targets = ("5.1", "3.1.2", "1.0", "10.2.9.3")
        # Each reference has been running on the destination layout since the first frame.
        expected = []
        for i, target in enumerate(targets):
            with ooa.iamf.OarRenderer(self.library, frames[0], target, position_unit_samples=37) as reference:
                for frame in frames[:i + 1]:
                    output = reference.process(frame)
                expected.append((reference.channels, output))
        # Starting cold after the moving frame misses the position transition.
        with ooa.iamf.OarRenderer(self.library, frames[-1], targets[-1], position_unit_samples=37) as cold:
            self.assertNotEqual(cold.process(frames[-1]).planes, expected[-1][1].planes)
        with ooa.iamf.OarRenderer(self.library, frames[0], targets[0], position_unit_samples=37) as renderer:
            for i, target in enumerate(targets):
                if i:
                    renderer.set_speaker_target(target, frames[i - 1])
                    frames[i - 1].release()
                self.assertEqual((renderer.target, renderer.position_update_samples), (target, 37))
                self.assertEqual((renderer.channels, renderer.process(frames[i])), expected[i])
            self.assertIsNone(renderer.drain())

    def test_refused_speaker_switch_preserves_output(self):
        self.require_speaker_switch()
        frames = self.decode(full.read_bytes())
        other = self.decode(full.read_bytes())  # Same epoch and timestamps from another reader.
        with ooa.iamf.OarRenderer(self.library, frames[0], "5.1") as reference:
            expected = [reference.process(frame) for frame in frames]
        with ooa.iamf.OarRenderer(self.library, frames[0], "5.1") as renderer:
            def reject(target, previous, status):
                with self.assertRaises(ooa.Error) as raised:
                    renderer.set_speaker_target(target, previous)
                self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]),
                                 (status, "oar_render"))
                self.assertEqual((renderer.target, renderer.channels), ("5.1", reference.channels))

            reject("7.1", frames[0], "invalid_state")
            renderer.process(frames[0])
            renderer.process(frames[1])
            reject("7.1", frames[0], "invalid_argument")
            reject("7.1", other[1], "invalid_argument")
            reject("binaural", frames[1], "unsupported")
            self.assertEqual(renderer.process(frames[2]), expected[2])
            frames[2].release()
            with self.assertRaises(ooa.ClosedError):
                renderer.set_speaker_target("7.1", frames[2])
            self.assertEqual(renderer.process(frames[3]), expected[3])
            self.assertIsNone(renderer.drain())
            reject("7.1", frames[3], "invalid_state")

    def test_binaural_filters_and_head_pose(self):
        frames = self.decode(full.read_bytes())
        energies = {}
        for label, options in (("own", {}), ("direct", {"binaural_filters": "oar-direct"}), ("turned", {})):
            with ooa.iamf.OarRenderer(self.library, frames[0], "binaural", **options) as renderer:
                if label == "turned":
                    renderer.add_head_pose(frames[0].info().start_sample, (0, 0, 0, 1))  # Facing backwards.
                energies[label] = [sum(v * v for v in p) for p in renderer.process(frames[0]).planes]
                self.assertEqual(renderer.tail_samples, 255 if label == "direct" else 8191)
        for label, swapped in (("own", False), ("direct", False), ("turned", True)):
            left, right = energies[label]
            self.assertEqual(left < right, swapped, label)
        for name in ("none", ""):
            with self.assertRaises(ValueError):
                ooa.iamf.OarRenderer(self.library, frames[0], "binaural", binaural_filters=name)
        with ooa.iamf.OarRenderer(self.library, frames[0], "binaural") as renderer:
            def closing_pose():
                renderer.close()
                yield from (1, 0, 0, 0)

            with self.assertRaises(ooa.ClosedError):
                renderer.add_head_pose(0, closing_pose())
        with ooa.iamf.OarRenderer(self.library, frames[0], "5.1") as renderer, self.assertRaises(ooa.Error) as refused:
            renderer.add_head_pose(0, (1, 0, 0, 0))
        self.assertEqual(refused.exception.status_name, "unsupported")

    def test_external_filters(self):
        frame = self.decode(full.read_bytes())[0]
        left = [0.0] * (16 * 37)
        right = [0.0] * len(left)
        left[0], right[0] = 1.0, -0.25

        def create(filters, **options):
            return ooa.iamf.OarRenderer(self.library, frame, "binaural", external_filters=filters, **options)

        if self.library.abi < (1, 131):
            with self.assertRaises(ooa.CapabilityError):
                create((left, right))
            return
        with self.assertRaises(ValueError):
            create((left, right[:-1]))
        with self.assertRaises(ValueError):
            create((left, right), binaural_filters="oar-direct")
        with self.assertRaises(ooa.Error) as error:
            create((left, [float("nan"), *right[1:]]))
        self.assertEqual(error.exception.status_name, "invalid_argument")
        with create((left, right)) as renderer:
            left[0] = right[0] = 0.0
            self.assertEqual(renderer.tail_samples, 36)
            l, r = renderer.process(frame).planes
            self.assertGreater(max(map(abs, l)), 1e-4)
            self.assertLess(max(abs(a * 0.25 + b) for a, b in zip(l, r)), 1e-6)
            renderer.reset(frame.info().epoch)
            self.assertEqual(renderer.process(frame).planes, (l, r))

    def test_query_oar_uses_selected_native_presentation(self):
        if self.library.abi < (1, 135):
            self.skipTest("requires frame render queries")
        frame = self.decode(full.read_bytes(), presentation=200, epoch=14)[0]
        with frame, ooa.iamf.OarRenderer(self.library, frame, "7.1", position_unit_samples=37) as renderer:
            scene = frame.scene()
            options = dict(profile="oar", position_unit_samples=37)
            report = self.library.query_frame_render(frame, "7.1", **options)
            self.assertEqual(self.library.query_frame_render(scene, "7.1", **options).support, "no")
            output = renderer.process(frame)
            self.assertEqual((report.support, report.channel_count, report.delay_samples, report.native_profile),
                             ("yes", len(output.planes), output.delay_samples, None))
            self.assertEqual(frame.info().presentation_id, 200)
            self.assertEqual(output.valid()[:2], tuple(p[slice(*scene.codec_valid)] for p in scene.planes))

    def test_refused_block_and_renderer_recovery(self):
        frames = self.decode(seek.read_bytes(), start_sample=-block - 12, epoch=4)
        self.assertEqual([f.info().start_sample for f in frames], [-block - 12, -12])
        gain = frames[0].native().element_gains[0].subblocks[0]
        self.assertEqual((gain.animation, gain.values[0][0].start, gain.end_sample - gain.begin_sample),
                         ("step", -6, block // 2))
        self.assertEqual(gain.values[0][0].control_sample, gain.begin_sample)
        with ooa.iamf.OarRenderer(self.library, frames[1], "5.1") as renderer:
            with self.assertRaises(ooa.Error) as raised:
                renderer.process(frames[0])
            self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]),
                             ("unsupported", "oar_render"))
            if self.library.abi >= (1, 135):
                refused = self.library.query_frame_render(frames[0], "5.1", profile="oar")
                self.assertEqual((refused.support, refused.status, refused.stage, refused.element_index),
                                 ("no", raised.exception.status, "oar_render", 0))
            first = renderer.process(frames[1])
            renderer.reset(4)
            self.assertEqual(renderer.process(frames[1]).planes, first.planes)

    def test_presentation_errors_and_frame_lifetime(self):
        with self.assertRaises(ooa.Error) as raised:
            self.decode(full.read_bytes(), presentation=999)
        self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]), ("not_found", "iamf_obu"))
        reader = self.library.iamf_reader()
        data = full.read_bytes()
        frames = list(reader.decode([data]))
        reader.close()
        with self.assertRaises(ooa.ClosedError):
            reader.push(b"")
        copy = frames[2].copy()
        del reader
        gc.collect()
        self.assertEqual(frames[2].copy().planes, copy.planes)  # Frames hold their own references.
        frames[2].release()
        frames[2].release()
        with self.assertRaises(ooa.ClosedError):
            frames[2].copy()
        self.assertEqual(copy.sample_count, block)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--python-dir", type=Path, required=True)
    parser.add_argument("--c-player", type=Path, required=True)
    parser.add_argument("--host-fixtures")
    parser.add_argument("--full", type=Path, required=True)
    parser.add_argument("--seek", type=Path, required=True)
    args, rest = parser.parse_known_args()
    # A sanitizer-instrumented libooa needs its runtime loaded first, as the wrapper tests do it.
    from python_wrapper_tests import preload_sanitizer  # noqa: E402
    preload_sanitizer(str(args.library))
    library_path, c_player, full, seek = args.library, args.c_player, args.full, args.seek
    sys.path.insert(0, str(args.python_dir))
    import ooa  # noqa: E402  (the installed copy)
    import ooa.iamf  # noqa: E402
    unittest.main(argv=[sys.argv[0], *rest])
