# SPDX-License-Identifier: Apache-2.0
"""Tests the installed Python wrapper against the installed libooa and CLI.

--library and --python-dir name the installed SDK. With --fixture (the build
tree's ooa_cli_fixture) the tests also generate multi-programme and 16-signal
inputs. PCM references come from the installed `ooa` CLI when the SDK has one.
"""
import argparse
import array
import gc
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True, help="installed libooa")
    parser.add_argument("--python-dir", type=Path, required=True, help="installed Python package directory")
    parser.add_argument("--fixture", type=Path, help="build-tree ooa_cli_fixture for generated inputs")
    parser.add_argument("--expect-features", help="comma-separated capabilities the library must report, or none")
    args, rest = parser.parse_known_args()
    preload_sanitizer(str(args.library))
    library_path, python_dir, fixture = args.library, args.python_dir, args.fixture
    expected_features = None
    if args.expect_features is not None:
        expected_features = set() if args.expect_features == "none" else set(args.expect_features.split(","))
    sys.path.insert(0, str(python_dir))
    import ooa  # noqa: E402  (the installed copy)
    installed_cli = python_dir.parents[2] / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")
    cli = installed_cli if installed_cli.is_file() else None
    unittest.main(argv=[sys.argv[0], *rest])
