# SPDX-License-Identifier: Apache-2.0
"""Tests the installed Python wrapper against the installed libooa and CLI.

--library and --python-dir name the installed SDK. With --fixture (the build
tree's ooa_cli_fixture) the tests also generate multi-programme and 16-signal
inputs. PCM references come from the installed `ooa` CLI when the SDK has one.
"""
import argparse
import array
import ctypes
from dataclasses import replace
from fractions import Fraction
import gc
import io
import json
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import weakref

TESTS = Path(__file__).resolve().parent


def preload_sanitizer(library):
    """A sanitizer-instrumented libooa needs its runtime loaded before Python's allocator."""
    if os.environ.get("OOA_PY_ASAN_LOADED"):
        return
    if platform.system() == "Darwin":
        deps = subprocess.check_output(["otool", "-L", library], text=True)
        names = [Path(line.split()[0]).name for line in deps.splitlines() if "libclang_rt.asan_" in line]
        if not names:
            return
        resource = subprocess.check_output(["clang", "-print-resource-dir"], text=True).strip()
        env = dict(os.environ, OOA_PY_ASAN_LOADED="1")
        env["DYLD_INSERT_LIBRARIES"] = str(Path(resource, "lib", "darwin", names[0]))
        env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        os.execve(sys.executable, [sys.executable, *sys.argv], env)
    if platform.system() != "Linux":
        return
    deps = subprocess.check_output(["ldd", library], text=True)
    resolved = {line.split("=>")[0].strip(): line.split("=>")[-1].split()[0]
                for line in deps.splitlines() if "=>" in line}
    runtime = [path for name, path in resolved.items() if name.startswith("libasan.")]
    if not runtime:
        return
    # libstdc++ loads with the runtime so ASan can resolve its C++ exception
    # interceptors; libooa throws and catches internally on some paths.
    preload = runtime + [path for name, path in resolved.items() if name.startswith("libstdc++.")]
    env = dict(os.environ, OOA_PY_ASAN_LOADED="1")
    env["LD_PRELOAD"] = ":".join(preload + ([env["LD_PRELOAD"]] if env.get("LD_PRELOAD") else []))
    env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=0"  # The interpreter's own allocations.
    os.execve(sys.executable, [sys.executable, *sys.argv], env)


def wav_planes(path):
    """Float32 WAVE written by the CLI, as one array per channel."""
    content = Path(path).read_bytes()
    offset, channels, payload = 12, None, None
    while offset + 8 <= len(content):
        tag, size = struct.unpack_from("<4sI", content, offset)
        offset += 8
        if tag == b"fmt ":
            channels = struct.unpack_from("<H", content, offset + 2)[0]
        elif tag == b"data":
            payload = content[offset:offset + size]
        offset += size + size % 2
    values = array.array("f")
    values.frombytes(payload)
    if sys.byteorder != "little":
        values.byteswap()
    return [values[c::channels] for c in range(channels)]


def concatenate(frames):
    planes = None
    for frame in frames:
        if planes is None:
            planes = [array.array("f") for _ in frame.planes]
        for target, plane in zip(planes, frame.planes):
            target.extend(plane)
    return planes or []


class WrapperTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.library = ooa.Library(library_path)

    def decode(self, path, *, programme=0, chunk=1 << 16, epoch=1):
        with self.library.decoder(programme=programme, epoch=epoch) as decoder:
            events = list(decoder.decode(ooa.read_chunks(path, chunk)))
        configs = [e for e in events if isinstance(e, ooa.StreamConfig)]
        frames = [e for e in events if isinstance(e, ooa.Frame)]
        return configs, frames

    def cli_decode(self, path, *args):
        if cli is None:
            self.skipTest("the SDK has no ooa CLI")
        out = self.work / f"cli-{len(list(self.work.iterdir()))}.wav"
        subprocess.run([cli, "decode", path, *map(str, args), "--base", "-o", out], check=True, capture_output=True)
        rows = [json.loads(line) for line in Path(str(out) + ".jsonl").read_text().splitlines()]
        segments = [row for row in rows if row["type"] == "segment"]
        return [wav_planes(self.work / segment["file"]) for segment in segments], segments

    def generated(self, mode):
        if fixture is None:
            self.skipTest("generated inputs need --fixture")
        path = self.work / f"{mode}.ec3"
        subprocess.run([fixture, mode, path], check=True)
        return path

    def assert_matches_cli(self, path, *, programme=0):
        configs, frames = self.decode(path, programme=programme)
        (reference,), (segment,) = self.cli_decode(path, "--programme", programme)
        planes = concatenate(frames)
        self.assertEqual(len(planes), len(reference))
        for actual, expected in zip(planes, reference):
            self.assertEqual(actual.tobytes(), expected.tobytes())
        config, = configs
        self.assertEqual([s.name for s in config.speakers], [s["name"] for s in segment["speakers"]])
        self.assertEqual(config.sample_rate, segment["rate"])
        self.assertEqual(set(frame.signal_ids for frame in frames), {tuple(segment["signal_ids"])})
        return config, frames

    def test_function_table_and_capabilities(self):
        # The installed header states the ABI and the order of the capability features.
        header = (python_dir.parents[2] / "include" / "ooa" / "ooa.h").read_text()
        abi = tuple(int(re.search(rf"#define OOA_ABI_{part} (\d+)u", header).group(1)) for part in ("MAJOR", "MINOR"))
        self.assertEqual(self.library.abi, abi)
        names = re.search(r"enum \{ (OOA_CAP_DECODE[^}]*)\}", header).group(1)
        self.assertEqual(ooa.FEATURES, [n.strip()[len("OOA_CAP_"):].lower() for n in names.split(",")])
        with self.assertRaises(ooa.Error) as raised:
            self.library._query(len(ooa.FEATURES))  # No feature follows the last one the wrapper reports.
        self.assertEqual(raised.exception.status_name, "unsupported")
        self.assertEqual(self.library.version, "0.2.0")
        features = self.library.capabilities()
        self.assertEqual(list(features), ooa.FEATURES)
        self.assertFalse(features["realtime"])
        self.assertEqual(features["iamf_decode"], features["oar_render"])
        if expected_features is not None:
            self.assertEqual({name for name, supported in features.items() if supported}, expected_features)
        report = self.library.capability_report()
        self.assertEqual(report["features"], features)
        self.assertEqual((report["abi_major"], report["abi_minor"]), abi)
        native = features["oamd_render"]
        self.assertEqual(report["native_render_profile"], 1 if native else None)
        self.assertEqual(report["native_render_profiles"],
                         {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3} if native else {})
        if cli is not None:
            reported = json.loads(subprocess.check_output([cli, "capabilities"]).splitlines()[0])
            self.assertEqual({key: reported[key] for key in report}, report)
            self.assertEqual(reported["iamf"] is not None, features["iamf_decode"])
        if not features["adm_read"]:
            with self.assertRaises(ooa.CapabilityError) as raised:
                self.library.adm_reader(b"RIFF")
            self.assertEqual(raised.exception.feature, "adm_read")
        if not features["decode"]:
            with self.assertRaises(ooa.CapabilityError) as raised:
                self.library.decoder()
            self.assertEqual(raised.exception.feature, "decode")

    def test_star_import_exposes_the_documented_names(self):
        namespace = {}
        exec("from ooa import *", namespace)
        for name in ("Library", "Decoder", "Error", "CapabilityError", "ClosedError", "END", "read_chunks"):
            self.assertIs(namespace[name], getattr(ooa, name))

    def require_decode(self):
        if not self.library.capabilities()["decode"]:
            self.skipTest("this SDK has no decoder backend")

    def test_base_pcm_matches_cli_and_chunking(self):
        self.require_decode()
        mono = TESTS / "c_api_mono.ac3"
        config, frames = self.assert_matches_cli(mono)
        self.assertEqual((config.programme, config.presentation_id, config.epoch), (0, 1, 1))
        self.assertEqual([s.name for s in config.speakers], ["centre"])
        whole = concatenate(frames)
        self.assertTrue(min(whole[0]) < 0 < max(whole[0]))
        coupled = TESTS / "fixtures/ffmpeg/coupled_core.ac3"
        config, _ = self.assert_matches_cli(coupled)
        self.assertEqual([s.name for s in config.speakers], ["front_left", "front_right", "lfe"])
        for size in (1, 7, 4096):
            with self.subTest(chunk=size):
                _, chunked = self.decode(mono, chunk=size)
                self.assertEqual([p.tobytes() for p in concatenate(chunked)], [p.tobytes() for p in whole])
                self.assertEqual([(f.start_sample, f.sample_count) for f in chunked],
                                 [(f.start_sample, f.sample_count) for f in frames])

    def test_programme_selection_and_sixteen_named_signals(self):
        self.require_decode()
        path = self.generated("programmes")
        selected = {}
        for programme in (0, 1, 7):
            config, frames = self.assert_matches_cli(path, programme=programme)
            self.assertEqual((config.programme, config.presentation_id), (programme, programme + 1))
            selected[programme] = concatenate(frames)[0]
        self.assertNotEqual(selected[0].tobytes(), selected[1].tobytes())
        self.assertNotEqual(selected[1].tobytes(), selected[7].tobytes())

        multi = self.generated("multi-dependent")
        config, frames = self.assert_matches_cli(multi, programme=1)
        self.assertEqual(len(config.speakers), 16)
        self.assertEqual(len(set(frames[0].signal_ids)), 16)
        self.assertEqual(config.speakers[11].name, "top_centre")
        planes = concatenate(frames)
        self.assertEqual(len({p.tobytes() for p in planes}), 16)

        with self.assertRaises(ooa.Error) as raised:
            self.decode(multi, programme=3)
        self.assertEqual(raised.exception.status_name, "unsupported")
        self.assertEqual(raised.exception.diagnostic["stage"], "base")
        with self.assertRaises(ooa.Error) as raised:
            self.library.decoder(programme=8)
        self.assertEqual((raised.exception.operation, raised.exception.status_name), ("decoder_create", "unsupported"))

    def test_configuration_change_epochs_and_end_of_input(self):
        self.require_decode()
        core, raw = self.generated("ac3"), self.generated("complete")
        joined = self.work / "changed.ec3"
        joined.write_bytes(core.read_bytes() + raw.read_bytes())
        configs, frames = self.decode(joined)
        self.assertEqual([c.epoch for c in configs], [1, 2])
        self.assertNotEqual(configs[0].config_id, configs[1].config_id)
        for frame in frames:
            self.assertEqual(frame.epoch, frame.config.epoch)
        counts = [sum(f.sample_count for f in frames if f.config is c) for c in configs]
        references, _ = self.cli_decode(joined)
        self.assertEqual(counts, [len(planes[0]) for planes in references])
        for config, planes in zip(configs, references):
            actual = concatenate(f for f in frames if f.config is config)
            self.assertEqual([p.tobytes() for p in actual], [p.tobytes() for p in planes])

        # Manual steps: END repeats after the drain; reset replays with a new epoch.
        with self.library.decoder() as decoder:
            data = raw.read_bytes()
            offset = 0
            first = []
            while offset < len(data):
                offset += decoder.push(data[offset:])
                while (event := decoder.receive()) is not None:
                    first.append(decoder.accept_config(event) if isinstance(event, ooa.StreamConfig) else event)
            decoder.finish()
            while (event := decoder.receive()) is not ooa.END:
                self.assertIsNotNone(event)
                first.append(decoder.accept_config(event) if isinstance(event, ooa.StreamConfig) else event)
            self.assertIs(decoder.receive(), ooa.END)
            decoder.reset(9)
            again = list(decoder.decode([data]))
        self.assertEqual(again[0].epoch, 9)
        self.assertEqual([f.planes for f in first[1:]], [f.planes for f in again[1:]])

    def test_reset_and_configuration_changes_release_earlier_configurations(self):
        self.require_decode()
        data = (TESTS / "c_api_mono.ac3").read_bytes()

        def decode_once(decoder):
            """Decodes, drops every output, and returns weak references to its configurations."""
            return [weakref.ref(e) for e in decoder.decode([data]) if isinstance(e, ooa.StreamConfig)]

        refs = []
        with self.library.decoder() as decoder:
            for cycle in range(200):
                refs += decode_once(decoder)
                decoder.reset(cycle + 2)
            gc.collect()
            self.assertEqual(len(refs), 200)
            self.assertEqual(sum(ref() is not None for ref in refs), 0)
        if fixture is not None:
            joined = self.work / "changed.ec3"
            joined.write_bytes(self.generated("ac3").read_bytes() + self.generated("complete").read_bytes())
            with self.library.decoder() as decoder:
                events = list(decoder.decode(ooa.read_chunks(joined)))
                first, second = (e for e in events if isinstance(e, ooa.StreamConfig))
                old = weakref.ref(first)
                del events, first
                gc.collect()
                self.assertIsNone(old())

    def test_integers_outside_their_c_types_are_rejected(self):
        for value, error in ((2 ** 32, ValueError), (-(2 ** 32), ValueError), (-1, ValueError),
                             (True, TypeError), (1.0, TypeError)):
            with self.subTest(programme=value), self.assertRaises(error):
                self.library.decoder(programme=value)
        for value in (2 ** 64, -1):
            with self.subTest(epoch=value), self.assertRaises(ValueError):
                self.library.decoder(epoch=value)
        self.require_decode()
        with self.library.decoder() as decoder:
            with self.assertRaises(ValueError):
                decoder.reset(2 ** 64)
            with self.assertRaises(ValueError):
                decoder.push(b"\x0b\x77", source_byte_offset=2 ** 64)

    def test_automatic_epochs_wrap_like_the_native_counter(self):
        self.require_decode()
        joined = self.work / "changed.ec3"
        joined.write_bytes(self.generated("ac3").read_bytes() + self.generated("complete").read_bytes())
        last = 2 ** 64 - 1
        configs, frames = self.decode(joined, epoch=last)
        self.assertEqual([c.epoch for c in configs], [last, 0])
        self.assertTrue(frames)
        for frame in frames:
            self.assertEqual(frame.epoch, frame.config.epoch)

    def test_close_keeps_delivered_frames_and_rejects_further_use(self):
        self.require_decode()
        decoder = self.library.decoder()
        events = list(decoder.decode(ooa.read_chunks(TESTS / "c_api_mono.ac3")))
        frames = [e for e in events if isinstance(e, ooa.Frame)]
        copies = [bytes(p) for f in frames for p in f.planes]
        decoder.close()
        decoder.close()
        self.assertTrue(decoder.closed)
        with self.assertRaises(ooa.ClosedError):
            decoder.push(b"\x0b\x77")
        with self.assertRaises(ooa.ClosedError):
            decoder.receive()
        self.assertEqual([bytes(p) for f in frames for p in f.planes], copies)

        with self.assertRaises(KeyError):
            with self.library.decoder() as failing:
                raise KeyError("host failure")
        self.assertTrue(failing.closed)

        truncated = self.work / "truncated.ac3"
        truncated.write_bytes((TESTS / "c_api_mono.ac3").read_bytes()[:-1])
        with self.assertRaises(ooa.Error) as raised:
            self.decode(truncated)
        self.assertEqual(raised.exception.status_name, "truncated")

    def test_example_writes_the_decoded_programme(self):
        self.require_decode()
        out = self.work / "example.wav"
        call = subprocess.run([sys.executable, "-B", TESTS.parent / "examples/python_decode.py",
                               "--library", library_path, TESTS / "c_api_mono.ac3", out],
                              capture_output=True, text=True, env=dict(os.environ, PYTHONPATH=str(python_dir)))
        self.assertEqual(call.returncode, 0, call.stderr)
        _, frames = self.decode(TESTS / "c_api_mono.ac3")
        self.assertEqual([p.tobytes() for p in wav_planes(out)], [p.tobytes() for p in concatenate(frames)])
        self.assertIn("centre", call.stdout)


class AdmReaderTests(unittest.TestCase):
    """ADM/BW64 through ooa.adm.AdmReader, on the files ooa_adm_c_api_fixture writes."""

    @classmethod
    def setUpClass(cls):
        if adm_fixtures is None:
            raise unittest.SkipTest("ADM files need --adm-fixtures")
        if not ooa.Library(library_path).capabilities()["adm_read"]:
            raise unittest.SkipTest("this SDK has no ADM reader")

    def setUp(self):
        self.library = ooa.Library(library_path)

    def reader(self, name, **options):
        return self.library.adm_reader(adm_fixtures / name, **options)

    def test_metadata_lists_programmes_lengths_and_track_identities(self):
        with self.reader("programmes.wav") as reader:
            m = reader.metadata
        self.assertEqual((m.profile, m.sample_rate, m.channels, m.bits_per_sample, m.adm_version),
                         ("adm_direct_polar_v1", 48000, 2, 16, 2))
        self.assertEqual([(p.id, p.name) for p in m.programmes], [("APR_1002", "Bed"), ("APR_1001", "Point")])
        self.assertEqual(m.selected_programme, "APR_1001")
        self.assertEqual((m.source_frames, m.declared_programme_frames, m.readable_frames), (4, 8, 4))
        # Two occurrences of one object share physical track 2 and CHNA row 0.
        self.assertEqual([(b.track_uid, b.physical_track, b.chna_row, b.object_path, b.pack_path, b.content_id)
                          for b in m.bindings],
                         [("ATU_00000002", 2, 0, (("AO_1001", i),), ("AP_00031001",), "ACO_1001") for i in range(2)])
        self.assertTrue(m.axml.lstrip().startswith(b"<audioFormatExtended"))
        with self.reader("programmes.wav", programme="APR_1002") as bed:
            m = bed.metadata
        self.assertEqual((m.selected_programme, m.declared_programme_frames, m.readable_frames), ("APR_1002", 2, 2))
        self.assertEqual([(b.slot, b.track_uid, b.physical_track, b.chna_row) for b in m.bindings],
                         [(0, "ATU_00000001", 1, 2), (1, None, None, None)])

    def test_frames_carry_pcm_identities_and_exact_motion_times(self):
        with self.reader("common-stereo.wav") as reader:
            frame, = list(reader)
        self.assertEqual((frame.start_sample, frame.sample_count, frame.sample_rate), (0, 4, 48000))
        self.assertEqual(list(frame.plane(1)), [0.25, 0.125, -0.25, -0.125])
        self.assertEqual(list(frame.plane(2)), [-0.5, -0.25, 0.5, 0.25])
        self.assertEqual([e.kind for e in frame.elements], ["adm_direct_speaker"] * 2)
        self.assertEqual([e.adm_direct_speaker.common_pack_id for e in frame.elements], ["AP_00010002"] * 2)
        with self.reader("programmes.wav", programme="APR_1002") as bed:
            frames = list(bed)
        left = next(e for f in frames for e in f.elements if e.adm_direct_speaker.labels[1:2] == ("M+030",))
        direct = left.adm_direct_speaker
        self.assertEqual(direct.labels, ("private:unmapped", "M+030", "private:unmapped"))
        self.assertEqual((direct.azimuth, direct.azimuth_range, direct.high_pass, direct.low_pass), (30, (15, 45), 160, None))
        # The point moves from +30 to -30 degrees between source samples 1.25 and 3.75.
        with self.reader("programmes.wav") as point:
            frames = list(point)
        self.assertEqual(sum(f.sample_count for f in frames), 4)
        moving = [u for f in frames for u in f.updates if u.begin_sample == 2 and u.end_sample == 4]
        self.assertEqual(len(moving), 2)
        for update in moving:
            self.assertEqual((update.kind, update.begin_time, update.end_time),
                             ("adm_polar", Fraction(5, 4), Fraction(15, 4)))
            self.assertEqual((update.first.position, update.last.position), ((30, 0, 1), (-30, 0, 1)))

    def test_cartesian_coordinates_are_kept_as_authored(self):
        with self.reader("cartesian.wav") as reader:
            frame, = list(reader)
        update, = frame.updates
        self.assertEqual((update.kind, update.begin_time, update.end_time), ("adm_cartesian", 0, 4))
        self.assertEqual((update.first.position, update.last.position), ((-1, 1, 0), (1, 1, 0)))
        speakers = sorted((e.adm_direct_speaker for e in frame.elements if e.kind == "adm_direct_speaker"),
                          key=lambda d: d.labels)
        self.assertEqual([(d.labels, d.cartesian, d.azimuth_range) for d in speakers],
                         [((), (-1, -1, 0), (None, None)), (("M+030",), (-1, 1, 0), (None, None))])

    def test_object_sizes_are_kept_as_authored(self):
        with self.reader("extent.wav") as reader:
            frame, = list(reader)
        update, = frame.updates
        self.assertEqual((update.kind, update.first.position, update.last.position),
                         ("adm_polar", (30, 0, 1), (30, 0, 1)))
        self.assertEqual((update.first.extent, update.last.extent), ((0, 0, 0), (60, 20, 0.25)))

    def test_channel_lock_is_kept_as_authored(self):
        with self.reader("channel-lock.wav", epoch=3) as reader:
            frame, = list(reader)
        update, = frame.updates
        self.assertIsNone(update.first.channel_lock.max_distance)
        self.assertAlmostEqual(update.last.channel_lock.max_distance, 0.1, places=6)
        self.assertEqual((update.first.divergence, update.last.divergence), ((0.0, 0.0), (0.0, 0.0)))
        self.assertEqual((update.first.zone_exclusion, update.last.zone_exclusion), ((), ()))
        for endpoint in (update.first, update.last):
            self.assertEqual((endpoint.screen_ref, endpoint.screen_edge_lock), (None, (None, None)))
        if not self.library.capabilities()["scene_render"]:
            return
        # The copy is rebuilt with its lock and renders as the native frame does.
        with self.reader("channel-lock.wav", epoch=3) as natives,                 self.library.renderer("5.1", sample_rate=48000, epoch=3) as from_copy,                 self.library.renderer("5.1", sample_rate=48000, epoch=3) as from_native:
            with natives.read_native() as native:
                a, b = from_copy.process(frame), from_native.process(native)
        self.assertEqual([p.tobytes() for p in a.planes], [p.tobytes() for p in b.planes])
        self.assertEqual((a.planes[2][0], a.planes[0][0]), (0.25, 0.0))

    def test_divergence_is_kept_as_authored(self):
        with self.reader("divergence.wav") as reader:
            frame, = list(reader)
        update, = frame.updates
        self.assertEqual((update.first.divergence, update.last.divergence), ((1, 30), (1, 30)))
        if not self.library.capabilities()["scene_render"]:
            return
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            block = renderer.process(frame)
        self.assertEqual([round(p[0], 6) for p in block.planes], [0.176777, 0.176777, 0, 0, 0, 0])

    def test_zones_are_kept_as_authored(self):
        with self.reader("zones.wav") as reader:
            frame, = list(reader)
        update, = frame.updates
        self.assertEqual(update.last.zone_exclusion,
                         (ooa.scene.PolarZone(-10, 10, 20, 40), ooa.scene.CartesianZone(-1, 1, -1, -0.5, -1, 1)))
        if not self.library.capabilities()["scene_render"]:
            return
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            block = renderer.process(frame)
        self.assertEqual([p[0] for p in block.planes], [0, 0, 0.25, 0, 0, 0])

    def test_screen_reference_and_edge_locks_are_kept(self):
        with self.reader("screen.wav") as reader:
            frame, = list(reader)
        on_screen, right = frame.updates[:2]
        self.assertEqual(on_screen.last.screen_ref, ooa.scene.PolarScreen(1.33, 0, 0, 1, 40))
        self.assertEqual((on_screen.last.screen_edge_lock, right.last.screen_ref, right.last.screen_edge_lock),
                         ((None, None), None, ("right", None)))
        self.assertEqual(frame.elements[2].adm_direct_speaker.screen_edge_lock, ("left", None))
        if not self.library.capabilities()["scene_render"]:
            return
        # The default screen puts both left-edge sources at +29 and the locked one at -29 degrees.
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            block = renderer.process(frame)
        self.assertGreater(block.planes[1][0], 0.1)
        self.assertAlmostEqual(block.planes[0][0], block.planes[1][0], places=6)
        with self.library.renderer("5.1", sample_rate=48000, screen=None) as renderer:
            self.assertEqual(renderer.process(frame).planes[1][0], 0)
        wide = ooa.scene.PolarScreen(width_azimuth=90)
        with self.library.renderer("5.1", sample_rate=48000, screen=wide) as renderer:
            widened = renderer.process(frame)
        self.assertNotEqual(widened.planes, block.planes)
        with self.assertRaises(ooa.Error):
            self.library.renderer("5.1", sample_rate=48000, screen=ooa.scene.PolarScreen(azimuth=180))

    def test_diffuse_needs_and_gets_decorrelation(self):
        with self.reader("diffuse.wav") as reader:
            meta = reader.metadata
            frame, = list(reader)
        update, = frame.updates
        self.assertEqual((meta.diffuse, update.first.diffuse, update.last.diffuse), (True, 0.5, 0.5))
        with self.reader("zones.wav") as reader:
            self.assertFalse(reader.metadata.diffuse)
        if not self.library.capabilities()["scene_render"]:
            return
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            with self.assertRaises(ooa.Error) as refused:
                renderer.process(frame)
        self.assertEqual(refused.exception.status_name, "unsupported")
        with self.library.renderer("5.1", sample_rate=48000, decorrelate=True) as renderer:
            self.assertEqual((renderer.delay_samples, renderer.tail_samples), (255, 511))
            head = renderer.process(frame)
            tail = renderer.drain()
            self.assertIsNone(renderer.drain())
        self.assertEqual((tail.start_sample, len(tail.planes[0])), (4, 511))
        self.assertTrue(all(v == 0 for plane in tail.planes[1:] for v in plane))
        # The direct part, 0.25 * sqrt(0.5) on the front left loudspeaker, alone carries 0.125 of energy.
        energy = sum(v * v for v in head.planes[0]) + sum(v * v for v in tail.planes[0])
        self.assertGreater(energy, 0.125)

    def test_complementary_choice_and_alternative_values(self):
        with self.reader("selection.wav") as reader:
            meta = reader.metadata
        self.assertEqual(meta.complementary_groups,
                         (ooa.adm.AdmComplementaryGroup(("AO_1001", "AO_1002"), "AO_1001"),))
        self.assertEqual([(b.object_path[0][0], b.alternative_value_sets) for b in meta.bindings],
                         [("AO_1001", (None,)), ("AO_1003", ("AVS_1003_0001",))])
        with self.reader("selection.wav", complementary_objects=("AO_1002",)) as reader:
            chosen = reader.metadata
            frame, = list(reader)
        self.assertEqual((chosen.complementary_groups[0].selected, chosen.bindings[0].object_path[0][0]),
                         ("AO_1002", "AO_1002"))
        for refused in (("AO_1003",), ("AO_1001", "AO_1002")):
            with self.assertRaises(ooa.Error) as failure:
                self.reader("selection.wav", complementary_objects=refused)
            self.assertEqual(failure.exception.status_name, "invalid_argument")
        if not self.library.capabilities()["scene_render"]:
            return
        # French dialogue (0.125) and the music (-0.125) at its alternative half gain on the centre.
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            self.assertAlmostEqual(renderer.process(frame).planes[2][0], 0.0625, places=6)

    def test_complementary_selection_requires_negotiated_entry(self):
        self.library._calls.pop("adm_complementary_group")
        with self.reader("common-stereo.wav") as reader:
            self.assertEqual(reader.read().sample_count, 4)
        source = io.BytesIO((adm_fixtures / "selection.wav").read_bytes())
        with patch.object(source, "read", wraps=source.read) as read, self.assertRaises(ooa.Error) as failure:
            self.library.adm_reader(source, complementary_objects=("AO_1002",))
        read.assert_not_called()
        self.assertEqual((failure.exception.operation, failure.exception.status_name),
                         ("adm_complementary_group", "abi_mismatch"))

    def test_float_and_narrow_integer_pcm(self):
        with self.reader("float32.wav") as reader:
            meta = reader.metadata
            frame, = list(reader)
        self.assertEqual((meta.sample_format, meta.bits_per_sample, meta.valid_bits_per_sample), ("float", 32, 32))
        self.assertEqual(list(frame.plane(1)), [0.5, 1.5, array.array("f", [1e-30])[0], -2.0])
        with self.reader("pcm20in24.wav") as reader:
            meta = reader.metadata
            frame, = list(reader)
        self.assertEqual((meta.sample_format, meta.bits_per_sample, meta.valid_bits_per_sample), ("integer", 24, 20))
        self.assertEqual(list(frame.plane(2)), [-1.0, -0.5, -16 / 2 ** 23, -16 / 2 ** 23])
        with self.reader("float-nan.wav") as reader:
            reader.read(2)
            with self.assertRaises(ooa.Error) as failure:
                reader.read(2)
            self.assertEqual((failure.exception.status_name, reader.position), ("corrupt", 2))

    def test_parent_gain_and_mute_reach_the_child_once(self):
        with self.reader("parents.wav") as reader:
            meta = reader.metadata
            frame, = list(reader)
        paths = {b.element_id: b.object_path[0][0] for b in meta.bindings}
        gains = {paths[u.element_id]: u.last.gain for u in frame.updates}
        self.assertEqual(gains, {"AO_1001": 0.5, "AO_1002": 0.0})

    def test_direct_speaker_gain_ramp(self):
        with self.reader("ds-gain.wav", epoch=4) as reader:
            frames = list(reader)
        ramp = frames[1].elements[0].adm_direct_speaker.gain_ramp
        self.assertEqual(ramp, ooa.scene.GainRamp(1, 4, 1, 4, 1.0))
        if not self.library.capabilities()["scene_render"]:
            return
        # The copy is rebuilt with its ramp and renders as the native frame does.
        with self.reader("ds-gain.wav", epoch=4) as natives, \
                self.library.renderer("5.1", sample_rate=48000, epoch=4) as from_copy, \
                self.library.renderer("5.1", sample_rate=48000, epoch=4) as from_native:
            for frame in frames:
                with natives.read_native() as native:
                    a, b = from_copy.process(frame), from_native.process(native)
                self.assertEqual([p.tobytes() for p in a.planes], [p.tobytes() for p in b.planes])
            self.assertEqual(list(a.planes[2]), [0.25, 0.1875, 0.125])

    def test_seek_position_and_lifetime(self):
        reader = self.reader("common-stereo.wav", epoch=3)
        whole, = list(reader)
        self.assertEqual((whole.epoch, reader.position), (3, 4))
        reader.seek(2, epoch=9)
        self.assertEqual(reader.position, 2)
        tail, = list(reader)
        self.assertEqual((tail.epoch, tail.start_sample), (9, 2))
        self.assertEqual([list(p) for p in tail.planes], [list(p)[2:] for p in whole.planes])
        with self.assertRaises(ooa.Error) as raised:
            reader.seek(5)
        self.assertEqual((raised.exception.status_name, reader.epoch, reader.position), ("invalid_argument", 9, 4))
        metadata = reader.metadata
        reader.close()
        reader.close()
        self.assertTrue(reader.closed)
        with self.assertRaises(ooa.ClosedError):
            reader.read()
        # Python owns what the reader delivered.
        del reader
        gc.collect()
        self.assertEqual(list(whole.plane(1)), [0.25, 0.125, -0.25, -0.125])
        self.assertEqual(metadata.readable_frames, 4)

    def test_paths_bytes_and_files_read_alike(self):
        path = adm_fixtures / "programmes.wav"
        data = path.read_bytes()

        def frames(source):
            with self.library.adm_reader(source) as reader:
                return [(f.start_sample, f.signal_ids, [p.tobytes() for p in f.planes], f.updates) for f in reader]

        expected = frames(path)
        self.assertEqual(frames(str(path)), expected)
        self.assertEqual(frames(data), expected)
        self.assertEqual(frames(memoryview(data)), expected)
        stream = io.BytesIO(data)
        self.assertEqual(frames(stream), expected)
        self.assertFalse(stream.closed)  # The caller keeps its file.

    def test_failures_carry_the_reader_diagnostic(self):
        with self.assertRaises(ooa.Error) as raised:
            self.reader("programmes.wav", programme="APR_10AA")
        self.assertEqual((raised.exception.status_name, raised.exception.diagnostic["stage"]), ("not_found", "binding"))
        content = bytearray((adm_fixtures / "programmes.wav").read_bytes())
        at = content.index(b'azimuth">30') + len(b'azimuth">')
        content[at:at + 2] = b"xx"
        with self.assertRaises(ooa.Error) as raised:
            self.library.adm_reader(bytes(content))
        diagnostic = raised.exception.diagnostic
        self.assertEqual((raised.exception.status_name, diagnostic["stage"]), ("corrupt", "xml"))
        self.assertGreater(diagnostic["xml_line"], 1)

        class Failing(io.BytesIO):
            def read(self, size=-1):
                raise OSError("disk gone")

        with self.assertRaises(ooa.Error) as raised:
            self.library.adm_reader(Failing(bytes(content)))
        self.assertEqual(raised.exception.status_name, "io_error")
        self.assertIsInstance(raised.exception.__cause__, OSError)
        with self.assertRaises(TypeError):
            self.library.adm_reader(42)
        with self.assertRaises(TypeError):
            self.library.adm_reader(adm_fixtures / "programmes.wav", programme=1001)


class SceneTests(unittest.TestCase):
    """Complete-scene decoding, scene inspection and rendering through ooa.render."""

    def setUp(self):
        self.library = ooa.Library(library_path)
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.room = TESTS / "c_api_room.ec3"

    def require(self, *features):
        available = self.library.capabilities()
        missing = [f for f in features if not available[f]]
        if missing:
            self.skipTest(f"this SDK lacks {', '.join(missing)}")

    def test_borrowed_object_params_use_only_complete_fields(self):
        scene = ooa.scene
        endpoint = scene.EndpointStruct(scene.Vec3(15, 0, 1), 0.5)
        # Back every case with the full current struct, including non-neutral values past shorter sizes.
        zone = scene.ZoneStruct(ctypes.sizeof(scene.ZoneStruct), 0, -10., 10., 20., 40.)
        zones = scene.Array(ctypes.addressof(zone), 1, ctypes.sizeof(zone))
        params = scene.ObjectParamsStruct(channel_lock=1, max_distance_known=1, max_distance=0.25,
                                          divergence=0.75, azimuth_range=30.0, zones=zones)
        zones_end = scene.ObjectParamsStruct.zones.offset + ctypes.sizeof(zones)
        borrowed = ctypes.pointer(params)
        for size, lock, divergence in (
            (7, None, (0.0, 0.0)),
            (8, scene.ChannelLock(), (0.0, 0.0)),
            (23, scene.ChannelLock(), (0.0, 0.0)),
            (24, scene.ChannelLock(0.25), (0.0, 0.0)),  # ABI 1.5 with channel lock only.
            (31, scene.ChannelLock(0.25), (0.0, 0.0)),
            (32, scene.ChannelLock(0.25), (0.75, 0.0)),
            (39, scene.ChannelLock(0.25), (0.75, 0.0)),
            (40, scene.ChannelLock(0.25), (0.75, 30.0)),
            (zones_end - 1, scene.ChannelLock(0.25), (0.75, 30.0)),
            (zones_end, scene.ChannelLock(0.25), (0.75, 30.0)),
        ):
            with self.subTest(struct_size=size):
                params.struct_size = size
                copied = scene._endpoint(endpoint, params=borrowed)
                self.assertEqual((copied.channel_lock, copied.divergence), (lock, divergence))
                self.assertEqual(copied.zone_exclusion, (scene.PolarZone(-10, 10, 20, 40),) if size == zones_end else ())

    def test_borrowed_screen_fields_use_only_complete_fields(self):
        scene = ooa.scene
        endpoint = scene.EndpointStruct(scene.Vec3(15, 0, 1), 0.5)
        screen = scene.PolarScreen(width_azimuth=40)
        storage = scene.screen_struct(screen)
        # A complete allocation with a valid pointer lets shorter declared sizes exercise field boundaries.
        params = scene.ObjectParamsStruct(screen_ref=1, reference_screen=ctypes.pointer(storage),
                                          screen_edge_horizontal=1, screen_edge_vertical=3)
        borrowed = ctypes.pointer(params)
        default = scene.PolarScreen()
        for field, complete, reference, edges in (
            ("screen_ref", False, None, (None, None)),
            ("screen_ref", True, default, (None, None)),
            ("screen_edge_horizontal", False, default, (None, None)),
            ("screen_edge_horizontal", True, default, ("left", None)),
            ("screen_edge_vertical", False, default, ("left", None)),
            ("screen_edge_vertical", True, default, ("left", "top")),
            ("reference_screen", False, default, ("left", "top")),
            ("reference_screen", True, screen, ("left", "top")),
        ):
            member = getattr(scene.ObjectParamsStruct, field)
            end = member.offset + member.size
            params.struct_size = end if complete else end - 1
            with self.subTest(field=field, complete=complete):
                copied = scene._endpoint(endpoint, params=borrowed)
                self.assertEqual((copied.screen_ref, copied.screen_edge_lock), (reference, edges))

        params.reference_screen = None
        self.assertEqual(scene._endpoint(endpoint, params=borrowed).screen_ref, default)
        params.screen_ref = 0
        self.assertIsNone(scene._endpoint(endpoint, params=borrowed).screen_ref)

    def test_hoa_elements_survive_frame_create(self):
        # An HOA element of a Python frame goes through frame_create and reads back with its
        # components, normalisation and IAMF gain.
        S = ooa.scene
        gain = (S.IamfGainSubblock(0, 4, S.IamfCurve("step", -6.0, -6.0, 0.0, 0)),)
        element = S.Element(7, "hoa", (11, 12, 13), (), iamf_gains=(gain,),
                            hoa_components=(S.HoaComponent(0, 0), S.HoaComponent(1, -1), S.HoaComponent(1, 1)),
                            hoa_normalization="n3d")
        frame = S.SceneFrame(5, 48000, 0, 4, (None, None), (11, 12, 13),
                             tuple(array.array("f", [v] * 4) for v in (0.5, -0.25, 0.125)), (element,))
        with ooa.render.create_native(self.library, frame) as native:
            copy = native.copy()
        got, = copy.elements
        self.assertEqual((got.kind, got.signal_ids, got.hoa_normalization), ("hoa", (11, 12, 13), "n3d"))
        self.assertEqual([(c.order, c.degree, c.acn) for c in got.hoa_components], [(0, 0, 0), (1, -1, 1), (1, 1, 3)])
        self.assertEqual(got.iamf_gains, (gain,))
        # A degree beyond its order is refused by frame_create.
        bad = replace(element, hoa_components=(S.HoaComponent(0, 0), S.HoaComponent(1, -2), S.HoaComponent(1, 1)))
        with self.assertRaises(ooa.Error):
            ooa.render.create_native(self.library, replace(frame, elements=(bad,)))

    def test_python_pcm_rejects_invalid_planes_before_frame_create(self):
        frame = ooa.scene.SceneFrame(5, 48000, 0, 4, (None, None), (11, 12),
                                     (array.array("f", [0.5] * 4), array.array("f", [-0.25] * 4)))
        # A copied SceneFrame is frozen, but callers can still resize its PCM.
        short = replace(frame, planes=(frame.plane(11), frame.plane(12)[:]))
        short.plane(12).pop()
        cases = (
            ("short plane", short, ValueError),
            ("missing signal ID", replace(frame, signal_ids=(11,)), ValueError),
            ("missing plane", replace(frame, planes=(frame.plane(11),)), ValueError),
            ("integer PCM", replace(frame, planes=(array.array("I", [0] * 4), frame.plane(12))), TypeError),
            ("double PCM", replace(frame, planes=(array.array("d", [0] * 4), frame.plane(12))), TypeError),
            ("sample count overflow", replace(frame, sample_count=2 ** 32 + 4), ValueError),
            ("signal ID overflow", replace(frame, signal_ids=(2 ** 64 + 11, 12)), ValueError),
        )
        for label, bad_frame, error in cases:
            with self.subTest(label=label):
                with patch.object(self.library, "call_typed", side_effect=AssertionError("called into libooa")) as call:
                    with self.assertRaises(error):
                        ooa.render.create_native(self.library, bad_frame)
                    call.assert_not_called()

    def test_python_pcm_round_trips_and_renders(self):
        left = array.array("f", [0.5, -0.25, 0.125, 0.0])
        right = array.array("f", [0.0, 0.25, -0.5, 0.125])
        bed = ooa.scene.Element(19, "direct_speakers", (11, 12),
                                (ooa.Speaker(0, "front_left", 0, None),
                                 ooa.Speaker(1, "front_right", 0, None)))
        frame = ooa.scene.SceneFrame(5, 48000, 12, 4, (1, 3), (11, 12), (left, right), (bed,))
        gap = replace(frame, start_sample=16, codec_valid=(None, None), signal_ids=(), planes=(), elements=())
        expected = tuple(plane.tobytes() for plane in frame.planes)
        with ooa.render.create_native(self.library, frame) as native:
            left[0] = 1.0
            copy = native.copy()
        left[0] = 0.5
        self.assertEqual((copy.epoch, copy.sample_rate, copy.start_sample, copy.sample_count, copy.codec_valid),
                         (5, 48000, 12, 4, (1, 3)))
        self.assertEqual(copy.signal_ids, frame.signal_ids)
        self.assertEqual(tuple(plane.tobytes() for plane in copy.planes), expected)
        with ooa.render.create_native(self.library, gap) as native:
            self.assertEqual(native.copy(), gap)
        if self.library.capabilities()["scene_render"]:
            left.append(-0.75)  # The frame declares only the first four samples.
            with self.library.renderer("2.0", sample_rate=48000, epoch=5) as renderer:
                block = renderer.process(frame)
                silent = renderer.process(gap)
            self.assertEqual((block.start_sample, block.codec_valid), (12, (1, 3)))
            self.assertEqual(tuple(plane.tobytes() for plane in block.planes), expected)
            self.assertEqual((silent.start_sample, silent.sample_count), (16, 4))
            self.assertEqual(silent.planes, (array.array("f", [0] * 4),) * 2)

    def test_inspect_lists_objects_beds_motions_and_sources_as_the_cli_does(self):
        self.require("decode", "joc")
        if cli is None:
            self.skipTest("the SDK has no ooa CLI")
        with self.library.decoder(intent="inspect") as decoder:
            frames = [e for e in decoder.decode(ooa.read_chunks(self.room)) if isinstance(e, ooa.scene.SceneFrame)]
        rows = [json.loads(line) for line in subprocess.check_output([cli, "inspect", self.room]).splitlines()]
        rows = [r for r in rows if r["type"] == "frame"]
        self.assertEqual(len(frames), len(rows))
        for frame, row in zip(frames, rows):
            self.assertEqual(frame.start_sample, row["start_sample"])
            self.assertEqual([(e.id, ooa.scene.ELEMENT_KINDS.index(e.kind), list(e.signal_ids)) for e in frame.elements],
                             [(e["id"], e["kind"], e["signals"]) for e in row["elements"]])
            self.assertEqual([(u.element_id, ooa.scene.UPDATE_KINDS.index(u.kind), u.begin_sample) for u in frame.updates],
                             [(u["element_id"], u["kind"], u["begin_sample"]) for u in row["updates"]])
            self.assertEqual([(s.access_unit, s.source_byte_offset, s.object_count) for s in frame.sources],
                             [(s["au"], s["source_byte"], s["object_count"]) for s in row["sources"]])
        # Native slots belong to the OAMD element kinds alone, ramps to OAMD updates.
        self.assertTrue(all((e.native_slot is not None) == e.kind.startswith("oamd_")
                            for f in frames for e in f.elements))
        self.assertTrue(all((u.ramp_samples is not None) == (u.kind == "oamd_native")
                            for f in frames for u in f.updates))

    def test_native_rendering_matches_the_cli(self):
        self.require("decode", "joc", "oamd_render")
        if cli is None:
            self.skipTest("the SDK has no ooa CLI")
        for native_profile in (None, "ooa-room-v1"):
            with self.subTest(native_profile=native_profile):
                planes, renderer = None, None
                with self.library.decoder(intent="scene", native=True) as decoder:
                    for event in decoder.decode(ooa.read_chunks(self.room)):
                        if isinstance(event, ooa.StreamConfig):
                            self.assertEqual(event.profile, 1)
                            self.assertIsNone(renderer)  # One configuration in this stream.
                            renderer = self.library.renderer("5.1.4", sample_rate=event.sample_rate,
                                                             epoch=event.epoch, profile="oamd",
                                                             native_profile=native_profile)
                            continue
                        with event:
                            block = renderer.process(event)
                        planes = planes or [array.array("f") for _ in block.planes]
                        for target, plane in zip(planes, block.planes):
                            target.extend(plane)
                        self.assertEqual(block.native_profile, 2 if native_profile else 1)
                self.assertIsNone(renderer.drain())
                speakers = [s.name for s in renderer.speakers]
                renderer.close()
                out = self.work / f"room-{native_profile}.wav"
                args = ["--native-profile", native_profile] if native_profile else []
                subprocess.run([cli, "render", self.room, "--target", "5.1.4", *args, "-o", out], check=True,
                               capture_output=True)
                rows = [json.loads(line) for line in Path(str(out) + ".jsonl").read_text().splitlines()]
                segment, = [r for r in rows if r["type"] == "segment"]
                self.assertEqual(speakers, [s["name"] for s in segment["speakers"]])
                self.assertEqual([p.tobytes() for p in planes], [p.tobytes() for p in wav_planes(out)])

    def test_scene_rendering_of_copies_and_native_frames(self):
        self.require("scene_render", "adm_read")
        if adm_fixtures is None:
            self.skipTest("ADM files need --adm-fixtures")
        # A Python-owned copy is recreated through frame_create; it renders as the native frame does.
        with self.library.adm_reader(adm_fixtures / "programmes.wav", epoch=5) as copies, \
                self.library.adm_reader(adm_fixtures / "programmes.wav", epoch=5) as natives, \
                self.library.renderer("2.0", sample_rate=48000, epoch=5) as from_copy, \
                self.library.renderer("2.0", sample_rate=48000, epoch=5) as from_native:
            count = 0
            for frame in copies:
                with natives.read_native() as native:
                    a, b = from_copy.process(frame), from_native.process(native)
                self.assertEqual((a.start_sample, [p.tobytes() for p in a.planes]),
                                 (b.start_sample, [p.tobytes() for p in b.planes]))
                count += 1
            self.assertIsNone(natives.read_native())
            self.assertGreater(count, 1)
            self.assertEqual([s.name for s in from_copy.speakers], ["front_left", "front_right"])
        # Cartesian coordinates survive the copy. Corner to corner, the object pans from the
        # left to the right speaker; the labelled channel is left, the rear corner left surround.
        with self.library.adm_reader(adm_fixtures / "cartesian.wav", epoch=4) as copies,                 self.library.adm_reader(adm_fixtures / "cartesian.wav", epoch=4) as natives,                 self.library.renderer("5.1", sample_rate=48000, epoch=4) as from_copy,                 self.library.renderer("5.1", sample_rate=48000, epoch=4) as from_native:
            frame, = list(copies)
            with natives.read_native() as native:
                a, b = from_copy.process(frame), from_native.process(native)
            self.assertEqual([p.tobytes() for p in a.planes], [p.tobytes() for p in b.planes])
            expected = {"front_left": [.25 * (1 - n / 4) + .125 for n in range(4)],
                        "front_right": [.25 * n / 4 for n in range(4)], "surround_left": [-.125] * 4}
            for speaker, plane in zip(from_copy.speakers, a.planes):
                for got, want in zip(plane, expected.get(speaker.name, [0] * 4)):
                    self.assertAlmostEqual(got, want, delta=1e-6)
        # Sizes survive the copy: the growing source renders alike from both frames.
        with self.library.adm_reader(adm_fixtures / "extent.wav", epoch=6) as copies,                 self.library.adm_reader(adm_fixtures / "extent.wav", epoch=6) as natives,                 self.library.renderer("7.1.4", sample_rate=48000, epoch=6) as from_copy,                 self.library.renderer("7.1.4", sample_rate=48000, epoch=6) as from_native:
            frame, = list(copies)
            with natives.read_native() as native:
                a, b = from_copy.process(frame), from_native.process(native)
            self.assertEqual([p.tobytes() for p in a.planes], [p.tobytes() for p in b.planes])
            self.assertGreater(sum(1 for p in a.planes if abs(p[3]) > 1e-3), 3)
        # Each labelled loudspeaker of the height bed plays on its own output channel.
        with self.library.adm_reader(adm_fixtures / "height-bed.wav", epoch=2) as reader:
            frame, = list(reader)
        with self.library.renderer("7.1.2", sample_rate=48000, epoch=2) as renderer:
            block = renderer.process(frame)
            self.assertEqual([list(p) for p in block.planes], [[(c + 1) / 32, -(c + 1) / 32] for c in range(10)])
            with self.assertRaises(ooa.Error):  # The renderer's epoch differs from the frame's.
                renderer.reset(3)
                renderer.process(frame)
            renderer.reset(2)
            self.assertEqual(renderer.process(frame).planes, block.planes)
        self.assertEqual([list(p) for p in frame.planes][0], [1024 / 32768, -1024 / 32768])  # The copy is intact.
        with self.assertRaises(ValueError):
            self.library.renderer("3.0", sample_rate=48000)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True, help="installed libooa")
    parser.add_argument("--python-dir", type=Path, required=True, help="installed Python package directory")
    parser.add_argument("--fixture", type=Path, help="build-tree ooa_cli_fixture for generated inputs")
    parser.add_argument("--expect-features", help="comma-separated capabilities the library must report, or none")
    parser.add_argument("--adm-fixtures", type=Path, help="directory written by ooa_adm_c_api_fixture")
    args, rest = parser.parse_known_args()
    preload_sanitizer(str(args.library))
    library_path, python_dir, fixture, adm_fixtures = args.library, args.python_dir, args.fixture, args.adm_fixtures
    expected_features = None
    if args.expect_features is not None:
        expected_features = set() if args.expect_features == "none" else set(args.expect_features.split(","))
    sys.path.insert(0, str(python_dir))
    import ooa  # noqa: E402  (the installed copy)
    import ooa.render  # noqa: E402
    import ooa.scene  # noqa: E402
    installed_cli = python_dir.parents[2] / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")
    cli = installed_cli if installed_cli.is_file() else None
    unittest.main(argv=[sys.argv[0], *rest])
