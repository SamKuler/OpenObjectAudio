# SPDX-License-Identifier: Apache-2.0
"""Tests the installed Python wrapper against the installed libooa and CLI.

--library and --python-dir name the installed SDK. With --fixture (the build
tree's ooa_cli_fixture) the tests also generate multi-programme and 16-signal
inputs. PCM references come from the installed `ooa` CLI when the SDK has one.
"""
import argparse
import array
import cmath
import ctypes
from dataclasses import replace
from fractions import Fraction
import gc
import inspect
import io
from itertools import chain
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import weakref

import dts_ace as ace
import dts_express as express
from dts_express_presentations import multiplex
from dts_hd_mp4_cli import hd
from fixtures import dts_embedded
from fixtures.dts_lbr_downmix import stereo_pairs
from fixtures.dts_mix import Direct, Matrix, delayed_mix, drc_mix, mix_au, stereo_mix, xll_parts
from fixtures.mix_resample import resample

TESTS = Path(__file__).resolve().parent
# The optional native DTS decoders an SDK was configured with, by capability report key.
NATIVE_DTS_OPTIONS = ("core", "vq", "x96", "xch", "hra", "express", "ace")
NATIVE_DTS = ("native_core_v1", "native_xll_core_v1", "native_hd_objects_v1", "native_fixed_heights_v1",
              "native_96_24_v1", "native_es_v1", "native_hra_v1", "native_express_v1")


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
        # Route Python buffers through the allocator ASan intercepts.
        # Honour an explicit allocator when testing a specific runtime.
        env.setdefault("PYTHONMALLOC", "malloc")
        env["DYLD_INSERT_LIBRARIES"] = str(Path(resource, "lib", "darwin", names[0]))
        # The example and the second-library test spawn Python processes
        # that also load the instrumented library through ctypes.
        env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=0:strip_env=0"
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


def run_native(command, **kwargs):
    # On macOS, let CPython use posix_spawn instead of forking an ASan-loaded
    # interpreter. Python-created files are already non-inheritable.
    spawn = sys.platform == "darwin" and "OOA_PY_ASAN_LOADED" in os.environ
    return subprocess.run(command, close_fds=not spawn, **kwargs)


def require_uhd_boundary(library):
    # The first Python wrapper for ABI 1.99 exposed only the raw search.
    if (not library.capabilities().get("dts_uhd_sync") or
            "expected_offset" not in inspect.signature(library.dts_uhd_find_sync).parameters):
        raise unittest.SkipTest("requires DTS-UHD boundary recovery in the Python package")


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


def polar_outputs(speaker):
    """A 64-output array with LFE2 first, LFE and the two front axes last."""
    ring = tuple(speaker(19, "custom", i + 1, (6 * i - 177, 15, 2.5)) for i in range(60))
    return (speaker(30, "lfe2", 0, (-60, -20, 2)), *ring, speaker(3, "lfe", 0, None),
            speaker(19, "custom", 0xfffffffe, (45, 0, 1.5)), speaker(19, "custom", 0xffffffff, (-45, 0, 1.5)))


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
        run_native([cli, "decode", path, *map(str, args), "--base", "-o", out], check=True, capture_output=True)
        if stream_cli:
            return [wav_planes(out)], []
        rows = [json.loads(line) for line in Path(str(out) + ".jsonl").read_text().splitlines()]
        segments = [row for row in rows if row["type"] == "segment"]
        return [wav_planes(self.work / segment["file"]) for segment in segments], segments

    def generated(self, mode):
        if fixture is None:
            self.skipTest("generated inputs need --fixture")
        path = self.work / f"{mode}.ec3"
        run_native([fixture, mode, path], check=True)
        return path

    def assert_matches_cli(self, path, *, programme=0):
        configs, frames = self.decode(path, programme=programme)
        (reference,), segments = self.cli_decode(path, "--programme", programme)
        planes = concatenate(frames)
        self.assertEqual(len(planes), len(reference))
        for actual, expected in zip(planes, reference):
            self.assertEqual(actual.tobytes(), expected.tobytes())
        config, = configs
        if not stream_cli:
            segment, = segments
            self.assertEqual([s.name for s in config.speakers], [s["name"] for s in segment["speakers"]])
            self.assertEqual(config.sample_rate, segment["rate"])
            self.assertEqual(set(frame.signal_ids for frame in frames), {tuple(segment["signal_ids"])})
        return config, frames

    def test_function_table_and_capabilities(self):
        # The installed header states the ABI and the order of the capability features.
        header = (python_dir.parents[2] / "include" / "ooa" / "ooa.h").read_text()
        abi = tuple(int(re.search(rf"#define OOA_ABI_{part} (\d+)u", header).group(1)) for part in ("MAJOR", "MINOR"))
        self.assertEqual(self.library.abi, abi)
        # A newer Python package can load a library whose table ends at an earlier ABI.
        last = next(getattr(ooa.Table, name) for name, _, minor in reversed(ooa.TABLE) if minor <= abi[1])
        self.assertEqual(self.library._table.required_size, last.offset + last.size)
        declarations = re.sub(r"/\*.*?\*/|//[^\n]*", "", header, flags=re.S)
        names = re.search(r"enum\s*\{\s*(OOA_CAP_DECODE[^}]*)\}", declarations).group(1)
        self.assertEqual(ooa.FEATURES, [n.lower() for n in re.findall(r"\bOOA_CAP_(\w+)", names)])
        with self.assertRaises(ooa.Error) as raised:
            self.library._query(len(ooa.FEATURES))  # No feature follows the last one the wrapper reports.
        self.assertEqual(raised.exception.status_name, "unsupported")
        self.assertEqual(self.library.version, (TESTS.parent / "VERSION").read_text().strip())
        features = self.library.capabilities()
        self.assertEqual(list(features), ooa.FEATURES)
        self.assertFalse(features["realtime"])
        self.assertEqual(features["iamf_decode"], features["oar_render"])
        if expected_features is not None:
            self.assertEqual({name for name, supported in features.items() if supported}, expected_features)
        report = self.library.capability_report()
        self.assertEqual(report["features"], features)
        if abi >= (1, 119):
            self.assertIs(report["oar_extended_targets"], features["oar_render"])
        self.assertEqual(report["unrecognized_features"], [])
        for name, enabled in features.items():
            self.assertIs(self.library.feature_support(name), enabled)
        self.assertEqual((report["abi_major"], report["abi_minor"]), abi)
        fd_queries = ("mpegh_fd_bed_22_2_indexed", "mpegh_fd_earcon") if abi >= (1, 113) else ()
        for key in fd_queries:
            self.assertIs(report[key], features["mpegh_fd"])
        phase_rates = ([32000, 44100, 48000] if abi >= (1, 116) else [48000]) if features["joc"] else []
        if features["joc"] and abi >= (1, 125):
            phase_rates = [16000, 22050, 24000, *phase_rates]
        if "joc_phase_rates" in report:
            self.assertEqual(report["joc_phase_rates"], phase_rates)
        controls = {"adm_object_controls": features["adm_read"], "mpegh_fd_oam_groups": features["mpegh_fd_objects"]}
        if abi >= (1, 117):
            for key, enabled in controls.items():
                self.assertIs(report[key], enabled)
        wide = {"ac4_direct_wide_objects": "ac4_direct_slots", "ac4_ajoc_wide_objects": "ac4_ajoc_slots"}
        if abi >= (1, 119):
            for key, feature in wide.items():
                self.assertIs(report[key], features[feature])
        if abi >= (1, 118):
            self.assertIs(report["mpegh_fd_group_spread"], features["mpegh_fd_spread"])
        if abi >= (1, 125):
            self.assertIs(report["ac4_oamd_layout_trim"], features["ac4_oamd"])
            self.assertIs(report["mpegh_fd_oam_preroll"], features["mpegh_fd_objects"])
        if abi >= (1, 134):
            self.assertIs(report["truehd_external_filters"], features["truehd_binaural"])
        if abi >= (1, 133):
            self.assertIs(report["mpegh_fd_mae_hoa"], features["mpegh_fd_hoa"])
            self.assertIs(features["ac4_main_groups"], features["ac4_ajoc_main"])
        if abi >= (1, 132):
            self.assertIs(report["mpegh_fd_object_hoa"], features["mpegh_fd_hoa"])
            self.assertIs(features["ac4_ajoc_main"], features["ac4_ajoc_substreams"])
        if abi >= (1, 131):
            self.assertIs(report["oar_external_filters"], features["oar_render"])
            self.assertIs(report["mpegh_fd_bed_hoa"], features["mpegh_fd_hoa"])
            self.assertIs(features["ac4_ajoc_substreams"], features["ac4_ajoc_group_timing"])
        if abi >= (1, 130):
            self.assertIs(report["iamf_headphone_layers"], features["iamf_decode"])
            self.assertIs(report["ac4_oamd_balance"], features["ac4_oamd"])
            self.assertIs(report["mpegh_fd_mae_downmix_matrix"], features["mpegh_fd_bed_downmix"])
        if abi >= (1, 129):
            self.assertIs(report["mpegh_fd_bed_groups"], features["mpegh_fd_bed"])
            self.assertIs(report["mpegh_fd_object_bed_groups"], features["mpegh_fd_objects"])
            self.assertIs(report["ac4_oamd_screen_trim"], features["ac4_oamd"])
        if abi >= (1, 128):
            self.assertIs(report["mpegh_fd_hoa_variable_at_end"], features["mpegh_fd_hoa_variable"])
        if abi >= (1, 127):
            self.assertIs(report["ac4_oamd_snap_trim"], features["ac4_oamd"])
            self.assertIs(report["mpegh_fd_group_downmix"], features["mpegh_fd_bed_downmix"])
        if abi >= (1, 126):
            self.assertIs(report["mpegh_fd_baseline"], features["mpegh_fd"])
        if abi >= (1, 124):
            self.assertIs(report["ac4_oamd_trim"], features["ac4_oamd"])
            self.assertIs(report["mpegh_fd_active_downmix"], features["mpegh_fd_bed_downmix"])
        if abi >= (1, 123):
            self.assertIs(report["ac4_oamd_warp"], features["ac4_oamd"])
            self.assertIs(report["mpegh_fd_oam_at_end"], features["mpegh_fd_objects"])
            self.assertIs(report["mpegh_fd_hoa_at_end"], features["mpegh_fd_hoa"])
        if abi >= (1, 122):
            self.assertIs(report["mpegh_fd_fixed_spread_refresh"], features["mpegh_fd_spread"])
        if abi >= (1, 121):
            self.assertIs(report["mpegh_fd_spread_priority"], features["mpegh_fd_spread"])
        if abi >= (1, 120):
            self.assertIs(report["mpegh_fd_downmix_eq"], features["mpegh_fd_bed_downmix"])
        extensions = ("ac4_direct_dual_lfe", "mpegh_fd_oam_priority")
        if abi >= (1, 115):
            self.assertIs(report["ac4_direct_dual_lfe"], features["ac4_direct_lfe"])
            self.assertIs(report["mpegh_fd_oam_priority"], features["mpegh_fd_objects"])
        if features["oamd_render"]:
            self.assertEqual(features["truehd_isf"], features["isf"])
        profiles = {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3, "ooa-isf-916-approx-v1": 4}
        if abi >= (1, 93):
            profiles["ooa-isf-overlap-v1"] = 5
        for prefix, enabled in (("native", features["oamd_render"]), ("truehd", features["truehd_render"])):
            self.assertEqual(report[f"{prefix}_render_profile"], 1 if enabled else None)
            expected = profiles.copy() if enabled else {}
            module = ooa.OAMD_RENDER if prefix == "native" else ooa.TRUEHD_RENDER
            if enabled and self.library._query(module, 6).supported:
                expected["ooa-polar-v1"] = 6
            self.assertEqual(report[f"{prefix}_render_profiles"], expected)
        if cli is not None:
            reported = json.loads(run_native([cli, "capabilities"], check=True, stdout=subprocess.PIPE).stdout.splitlines()[0])
            # The file reader belongs to the CLI. The shared library only
            # receives the fitted ACN coefficients.
            if reported.pop("cli_truehd_sofa", False):
                self.assertIs(report["truehd_external_filters"], True)
            if abi < (1, 134):
                self.assertIs(reported.pop("truehd_external_filters", False), False)
                self.assertIs(report.pop("truehd_external_filters", False), False)
            if abi < (1, 133):
                self.assertIs(reported.pop("mpegh_fd_mae_hoa", False), False)
                self.assertIs(report.pop("mpegh_fd_mae_hoa", False), False)
            if abi < (1, 132):
                self.assertIs(reported.pop("mpegh_fd_object_hoa", False), False)
                self.assertIs(report.pop("mpegh_fd_object_hoa", False), False)
            if abi < (1, 131):
                for field in ("mpegh_fd_bed_hoa", "oar_external_filters"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 130):
                for field in ("iamf_headphone_layers", "ac4_oamd_balance", "mpegh_fd_mae_downmix_matrix"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 129):
                for field in ("mpegh_fd_bed_groups", "mpegh_fd_object_bed_groups", "ac4_oamd_screen_trim"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 128):
                for field in ("dts_express_lfe_bits", "mpegh_fd_hoa_variable_at_end"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 127):
                for field in ("mpegh_fd_group_downmix", "ac4_oamd_snap_trim"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 126):
                self.assertIs(reported.pop("mpegh_fd_baseline", False), False)
                self.assertIs(report.pop("mpegh_fd_baseline", False), False)
            if abi < (1, 125):
                for field in ("ac4_oamd_layout_trim", "mpegh_fd_oam_preroll"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 124):
                for field in ("ac4_oamd_trim", "mpegh_fd_active_downmix"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 123):
                for field in ("ac4_oamd_warp", "mpegh_fd_oam_at_end", "mpegh_fd_hoa_at_end"):
                    self.assertIs(reported.pop(field, False), False)
                    self.assertIs(report.pop(field, False), False)
            if abi < (1, 122):
                self.assertIs(reported.pop("mpegh_fd_fixed_spread_refresh", False), False)
                self.assertIs(report.pop("mpegh_fd_fixed_spread_refresh", False), False)
            if abi < (1, 121):
                self.assertIs(reported.pop("mpegh_fd_spread_priority", False), False)
                self.assertIs(report.pop("mpegh_fd_spread_priority", False), False)
            if abi < (1, 120):
                self.assertIs(reported.pop("mpegh_fd_downmix_eq", False), False)
                self.assertIs(report.pop("mpegh_fd_downmix_eq", False), False)
            if abi < (1, 119):
                for key in ("oar_extended_targets", *wide):
                    self.assertIs(reported.pop(key, False), False)
                    self.assertIs(report.pop(key, False), False)
            if abi < (1, 118):
                self.assertIs(reported.pop("mpegh_fd_group_spread", False), False)
                self.assertIs(report.pop("mpegh_fd_group_spread", False), False)
            if abi < (1, 117):
                for key in controls:
                    self.assertIs(reported.pop(key, False), False)
                    self.assertIs(report.pop(key, False), False)
            if abi < (1, 116):
                self.assertEqual(reported.pop("joc_phase_rates", phase_rates), phase_rates)
                report.pop("joc_phase_rates", None)
            else:
                self.assertEqual(reported["joc_phase_rates"], phase_rates)
            if abi < (1, 115):
                # A newer client can load an older library. Legacy clients
                # omit these keys and newer clients must report them disabled.
                for key in extensions:
                    self.assertIs(reported.pop(key, False), False)
                    self.assertIs(report.pop(key, False), False)
            if stream_cli:
                fields = ("abi_major", "abi_minor", "library_version", "features", "dts_clone",
                          "dts_native_auto", "dts_native_auto_clone")
                if abi >= (1, 103):
                    fields += ("ac4_direct_object_substreams",)
                if abi >= (1, 109):
                    fields += ("truehd_binaural_head_poses", "unrecognized_features")
                elif abi >= (1, 106):
                    # The stream CLI reported the flag before the Python wrapper did.
                    self.assertIs(reported.pop("truehd_binaural_head_poses"), features["truehd_binaural"])
                if abi >= (1, 110):
                    fields += ("truehd_fourth_rates",)
                if abi >= (1, 111):
                    fields += ("truehd_speaker_rates", "mpegh_fd_bed_22_2")
                if abi >= (1, 112):
                    fields += ("mpegh_fd_oam_reuse",)
                fields += fd_queries
                if abi >= (1, 114):
                    fields += ("truehd_binaural_input_rates",)
                if abi >= (1, 115):
                    fields += extensions
                if abi >= (1, 116):
                    fields += ("joc_phase_rates",)
                if abi >= (1, 117):
                    fields += tuple(controls)
                if abi >= (1, 118):
                    fields += ("mpegh_fd_group_spread",)
                if abi >= (1, 119):
                    fields += ("oar_extended_targets", *wide)
                if abi >= (1, 120):
                    fields += ("mpegh_fd_downmix_eq",)
                if abi >= (1, 121):
                    fields += ("mpegh_fd_spread_priority",)
                if abi >= (1, 122):
                    fields += ("mpegh_fd_fixed_spread_refresh",)
                if abi >= (1, 123):
                    fields += ("ac4_oamd_warp", "mpegh_fd_oam_at_end", "mpegh_fd_hoa_at_end")
                if abi >= (1, 124):
                    fields += ("ac4_oamd_trim", "mpegh_fd_active_downmix")
                if abi >= (1, 125):
                    fields += ("ac4_oamd_layout_trim", "mpegh_fd_oam_preroll")
                if abi >= (1, 126):
                    fields += ("mpegh_fd_baseline",)
                if abi >= (1, 127):
                    fields += ("ac4_oamd_snap_trim", "mpegh_fd_group_downmix")
                if abi >= (1, 128):
                    fields += ("dts_express_lfe_bits", "mpegh_fd_hoa_variable_at_end")
                if abi >= (1, 129):
                    fields += ("mpegh_fd_bed_groups", "mpegh_fd_object_bed_groups", "ac4_oamd_screen_trim")
                if abi >= (1, 130):
                    fields += ("iamf_headphone_layers", "ac4_oamd_balance", "mpegh_fd_mae_downmix_matrix")
                if abi >= (1, 131):
                    fields += ("mpegh_fd_bed_hoa", "oar_external_filters")
                if abi >= (1, 132):
                    fields += ("mpegh_fd_object_hoa",)
                if abi >= (1, 133):
                    fields += ("mpegh_fd_mae_hoa",)
                if abi >= (1, 134):
                    fields += ("truehd_external_filters",)
                self.assertEqual(reported, {"type": "capabilities", **{key: report[key] for key in fields}})
            else:
                if abi < (1, 114):
                    report.pop("truehd_binaural_input_rates", None)
                self.assertEqual({key: reported[key] for key in report}, report)
                self.assertEqual(reported["iamf"] is not None, features["iamf_decode"])
                self.assertEqual(reported["binaural_filters"], [
                    {key: getattr(s, key) for key in ("name", "description", "source", "sha256", "sample_rate", "length",
                                                      "ambisonic_order")} for s in self.library.binaural_filters()]
                                 if features["oar_render"] else None)
        if not features["adm_read"]:
            with self.assertRaises(ooa.CapabilityError) as raised:
                self.library.adm_reader(b"RIFF")
            self.assertEqual(raised.exception.feature, "adm_read")
        if not features["decode"]:
            with self.assertRaises(ooa.CapabilityError) as raised:
                self.library.decoder()
            self.assertEqual(raised.exception.feature, "decode")

    def test_mpegh_separate_beds(self):
        lib = self.library
        if not hasattr(lib, "can_decode_mpegh_bed_groups"):
            self.skipTest("Python package predates grouped MPEG-H beds")
        for options in ({}, {"hoa": True}, {"bed": True, "downmix_layout": 2}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                lib.mpegh_reader(separate_beds=True, **options)
        for option, query in (("bed", lib.can_decode_mpegh_bed_groups),
                              ("objects", lib.can_decode_mpegh_object_bed_groups)):
            with self.subTest(option=option):
                if query():
                    with lib.mpegh_reader(separate_beds=True, **{option: True}) as reader:
                        reader.reset()
                with patch.object(lib, "abi", min(lib.abi, (1, 128))):
                    with self.assertRaises(ooa.CapabilityError):
                        lib.mpegh_reader(separate_beds=True, **{option: True})

    def test_mpegh_object_spread(self):
        lib = self.library
        if not hasattr(lib, "can_decode_mpegh_group_spread"):
            self.skipTest("Python package predates per-group MPEG-H spread")
        from ooa.mpegh import MpeghBlock, MpeghObjectPoint, MpeghObjectUpdate
        from fixtures import mpegh_spread

        # Older constructors supplied one positional flag for the block.
        # Equal raw widths can map to different vertical extents.
        point = MpeghObjectPoint(30., 0., 1., 1., (60., 0., 0.))
        updates = tuple(MpeghObjectUpdate(i, 0, 1, point, point) for i in (2, 3))
        block = MpeghBlock(0, 0, 0, 0, 48000, 1, 4, array.array("f", [0., 0., .25, -.5]), 0, 0, True, 0, 0, 0,
                           2, (0, 1), ("L", "R"), 2, updates, True)
        self.assertEqual(block.object_uniform_spreads, (True, True))
        self.assertEqual([m.last.extent for m in block.scene().updates], [(120., 120., 0.)] * 2)
        mixed = replace(block, object_uniform_spreads=(False, True))
        self.assertIsNone(mixed.uniform_spread)
        self.assertEqual([m.last.extent for m in mixed.scene().updates], [(120., 0., 0.), (120., 120., 0.)])
        with self.assertRaises(ValueError):
            replace(block, object_uniform_spreads=(True,))

        with patch.object(lib, "abi", min(lib.abi, (1, 117))):
            self.assertFalse(lib.can_decode_mpegh_group_spread())
            if not lib.feature_support("mpegh_fd_spread"):
                return
            for vector, enabled, modes in ((mpegh_spread.single(0), False, ()),
                                            (mpegh_spread.single(40), True, (True,)),
                                            (mpegh_spread.pair(), True, (False, False))):
                config, *aus = vector
                with lib.mpegh_reader(objects=True, spread=enabled, input_mode="access_unit", raw_config=config) as reader:
                    blocks = list(reader.decode(aus))
                self.assertEqual([b.object_uniform_spreads for b in blocks], [modes] * len(aus))
                self.assertTrue(all(b.uniform_spread is (modes[0] if modes else None) for b in blocks))

    def test_wide_ac4_negotiation(self):
        lib = self.library
        if not hasattr(lib, "can_decode_ac4_ajoc_wide_objects"):
            self.skipTest("Python package predates the wide AC-4 queries")
        for opts in (dict(ajoc="wet"), dict(ajoc="adaptive_core", bind_slots=True),
                     dict(direct_objects=True, bind_oamd=True)):
            with self.subTest(options=opts), self.assertRaises(ValueError):
                lib.ac4_reader(**opts, wide_objects=True)
        for family, opts in (("direct", dict(direct_objects=True, bind_oamd=True)), ("ajoc", dict(ajoc="wet"))):
            key = f"ac4_{family}_wide_objects"
            opts.update(bind_slots=True, wide_objects=True)
            with patch.object(lib, "abi", min(lib.abi, (1, 118))):
                with self.assertRaises(ooa.CapabilityError) as old:
                    lib.ac4_reader(**opts)
                self.assertEqual(old.exception.feature, key)
                self.assertFalse(old.exception.recognized)
            if lib.abi >= (1, 119) and not lib.feature_support(f"ac4_{family}_slots"):
                with self.assertRaises(ooa.CapabilityError) as disabled:
                    lib.ac4_reader(**opts)
                self.assertEqual(disabled.exception.feature, key)
                self.assertTrue(disabled.exception.recognized)

    def test_dual_lfe_and_priority_negotiation(self):
        lib = self.library
        if not hasattr(lib, "can_decode_ac4_direct_dual_lfe"):
            self.skipTest("Python package predates the AC-4 dual LFE query")
        options = dict(direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True, direct_dual_lfe=True)
        for key in ("direct_lfe", "bind_slots"):
            with self.subTest(missing=key), self.assertRaises(ValueError):
                lib.ac4_reader(**{**options, key: False})
        with self.assertRaises(TypeError):
            lib.ac4_reader(**{**options, "direct_dual_lfe": 1})
        with patch.object(lib, "abi", min(lib.abi, (1, 114))):
            self.assertFalse(lib.can_decode_ac4_direct_dual_lfe())
            self.assertFalse(lib.can_decode_mpegh_oam_priority())
            with self.assertRaises(ooa.CapabilityError) as old:
                lib.ac4_reader(**options)
            self.assertEqual(old.exception.feature, "ac4_direct_dual_lfe")
            self.assertFalse(old.exception.recognized)
        if lib.abi >= (1, 115) and not lib.feature_support("ac4_direct_lfe"):
            with self.assertRaises(ooa.CapabilityError) as disabled:
                lib.ac4_reader(**options)
            self.assertEqual(disabled.exception.feature, "ac4_direct_dual_lfe")
            self.assertTrue(disabled.exception.recognized)

    def test_unrecognized_feature(self):
        # Model a newer binding querying the next feature ID in the loaded C table.
        with patch.object(ooa, "FEATURES", [*ooa.FEATURES, "future_feature"]):
            report = self.library.capability_report()
            self.assertFalse(report["features"]["realtime"])
            self.assertFalse(report["features"]["future_feature"])
            self.assertEqual(report["unrecognized_features"], ["future_feature"])
            self.assertIs(self.library.feature_support("realtime"), False)
            self.assertIsNone(self.library.feature_support("future_feature"))
            self.assertEqual(self.library.capabilities(), report["features"])
            for name, recognized in (("realtime", True), ("future_feature", False)):
                with self.assertRaises(ooa.CapabilityError) as failure:
                    self.library.require(name)
                self.assertEqual(failure.exception.feature, name)
                self.assertIs(failure.exception.recognized, recognized)

    def test_serial_adm_capability_and_abi(self):
        enabled = self.library.abi >= (1, 50) and self.library.capabilities()["adm_read"]
        self.assertEqual(self.library.can_read_adm_serial(), enabled)
        self.assertEqual(self.library.capability_report()["adm_serial_read"], enabled)
        with patch.object(self.library, "abi", (1, 49) if enabled else self.library.abi):
            self.assertFalse(self.library.can_read_adm_serial())
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.adm_serial_reader(sample_rate=48000, channels=2)
            self.assertEqual(missing.exception.feature, "adm_serial_read")
        if enabled:
            self.library._calls.pop("adm_serial_chunk_element")
            self.assertFalse(self.library.can_read_adm_serial())
            with self.assertRaises(ooa.CapabilityError):
                self.library.adm_serial_reader(sample_rate=48000, channels=2)

    def short_table(self, last):
        """Negotiate a table ending one byte short of the requested entry."""
        entry = self.library._dll.ooa_get_api

        def prefix(major, minimum, capacity, out):
            return entry(major, minimum, min(capacity, last.offset + last.size - 1), out)

        with patch.object(ctypes, "CDLL") as load:
            load.return_value.ooa_get_api = prefix
            return ooa.Library(library_path)

    def test_adm_serial_fir_capability_and_legacy(self):
        enabled = self.library.abi >= (1, 60) and self.library.capabilities()["adm_read"]
        self.assertEqual(self.library.can_read_adm_serial_fir(), enabled)
        self.assertEqual(self.library.capability_report()["adm_serial_fir"], enabled)
        if not self.library.can_read_adm_serial():
            return
        with patch.object(self.library, "abi", min(self.library.abi, (1, 59))):
            self.assertFalse(self.library.can_read_adm_serial_fir())
            for layout in (dict(channels=2), dict(transports={"TP_0001": 1, "TP_0002": 1})):
                if "transports" in layout and not self.library.can_read_adm_multi_transport():
                    continue
                with self.assertRaises(ooa.CapabilityError) as missing:
                    self.library.adm_serial_reader(sample_rate=48000, matrix_fir=True, **layout)
                self.assertEqual(missing.exception.feature, "adm_serial_fir")
        if enabled:
            short = self.short_table(ooa.Table.adm_serial_finish)
            self.assertFalse(short.can_read_adm_serial_fir())
            self.assertTrue(short.can_read_adm_matrix_fir())
            with self.assertRaises(ooa.CapabilityError):
                short.adm_serial_reader(sample_rate=48000, channels=2, matrix_fir=True)

    def test_adm_matrix_timing_capability_and_static_gain(self):
        from xml.etree.ElementTree import SubElement
        from fixtures import adm_matrix as mx

        enabled = self.library.abi >= (1, 55) and self.library.capabilities()["adm_read"]
        self.assertEqual(self.library.can_read_adm_matrix_timing(), enabled)
        self.assertEqual(self.library.capability_report()["adm_matrix_timing"], enabled)
        if not self.library.can_read_adm_matrix():
            return
        with patch.object(self.library, "abi", (1, 54)):
            self.assertFalse(self.library.can_read_adm_matrix_timing())
            self.assertTrue(self.library.can_read_adm_matrix())

        # A zero row gain hides the individual signed coefficients in the ABI 1.54 product.
        xml = mx.document()
        left = xml.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']/audioBlockFormat")
        SubElement(left, "gain").text = "0"
        source = mx.wave(xml)
        with self.library.adm_reader(source) as reader:
            binding = reader.metadata.bindings[0]
            self.assertEqual(list(reader.read().plane(binding.signal_id)), [0] * len(mx.SAMPLES))
        self.assertEqual(binding.matrix_blocks, ())
        self.assertIsNone(binding.matrix_encode_pack_id)
        self.assertEqual(tuple(t.gain for t in binding.matrix_terms), (0, 0, 0))
        for term, gain in zip(binding.matrix_terms, (-.25, .5, 1)):
            self.assertIsNone(term.encoding)
            self.assertEqual((term.delay_samples, term.start_coefficient_gain, term.coefficient_gain),
                             (0, gain, gain) if enabled else (None, None, None))
        if enabled:
            # Ask the same reader for ABI 1.54 views. A missing coefficient must
            # remain distinguishable from an explicitly zero coefficient.
            def legacy_view(kind):
                view = ooa.sized(kind)
                if kind is ooa.adm.BindingView:
                    view.struct_size = kind.matrix_block_count.offset
                elif kind is ooa.adm.MatrixTermView:
                    view.struct_size = kind.delay_samples.offset
                return view

            with patch.object(ooa.adm, "sized", legacy_view), self.library.adm_reader(source) as reader:
                legacy = reader.metadata.bindings[0]
            terms = tuple(replace(t, delay_samples=None, start_coefficient_gain=None, coefficient_gain=None)
                          for t in binding.matrix_terms)
            self.assertEqual(legacy, replace(binding, matrix_terms=terms))

    def test_adm_matrix_chain_and_legacy_views(self):
        from fixtures import adm_matrix as mx
        from fixtures import adm_matrix_chain as chain

        enabled = self.library.abi >= (1, 56) and self.library.can_read_adm_matrix_timing()
        self.assertEqual(self.library.can_read_adm_matrix_chain(), enabled)
        self.assertEqual(self.library.capability_report()["adm_matrix_chain"], enabled)
        if not enabled:
            return
        with patch.object(self.library, "abi", (1, 55)):
            self.assertFalse(self.library.can_read_adm_matrix_chain())
            self.assertTrue(self.library.can_read_adm_matrix_timing())

        source = chain.wave()
        with self.library.adm_reader(source) as reader:
            binding = reader.metadata.bindings[0]
        self.assertEqual(binding.matrix_encode_pack_id, chain.ENCODE)
        self.assertEqual(binding.matrix_buses, ())
        self.assertTrue(all(t.bus_index is None for t in binding.matrix_terms))
        # Centre enters the left output twice, once through each intermediate channel.
        centre = [term for term in binding.matrix_terms if term.channel_id == mx.INPUTS[2]]
        self.assertEqual([term.encoding for term in centre], [
            ooa.adm.AdmMatrixEncoding(chain.BUSES[1], 0, -.25, 1.5, 6, .5, .5, 3),
            ooa.adm.AdmMatrixEncoding(chain.BUSES[0], 1, .5, .5, 1, 1, 1, 1),
        ])
        self.assertEqual([(t.delay_samples, t.gain) for t in centre], [(9, -.140625), (2, .1875)])

        # ABI 1.55 views retain the effective gains and delays for both paths.
        def legacy_view(kind):
            view = ooa.sized(kind)
            if kind is ooa.adm.BindingView:
                view.struct_size = kind.matrix_encode_pack_id.offset
                view.matrix_encode_pack_id = b"unwritten"
                view.matrix_bus_count = 1
            elif kind is ooa.adm.MatrixTermView:
                view.struct_size = kind.encoding.offset
                view.encoding.channel_id = b"unwritten"
                view.bus_index_known = 1
            return view

        with patch.object(ooa.adm, "sized", legacy_view), self.library.adm_reader(source) as reader:
            legacy = reader.metadata.bindings[0]
        terms = tuple(replace(t, encoding=None) for t in binding.matrix_terms)
        self.assertEqual(legacy, replace(binding, matrix_terms=terms, matrix_encode_pack_id=None))

    def test_adm_matrix_dynamic_snapshot(self):
        from fixtures import adm_matrix as mx, adm_matrix_chain as chain, adm_matrix_dynamic as dyn

        enabled = self.library.abi >= (1, 57) and self.library.can_read_adm_matrix_chain()
        self.assertEqual(self.library.can_read_adm_matrix_dynamic(), enabled)
        self.assertEqual(self.library.capability_report()["adm_matrix_dynamic"], enabled)
        if not enabled:
            return
        source = dyn.wave()
        with self.library.adm_reader(source) as reader:
            left = reader.metadata.bindings[0]
        # Follow a decoder tap through A to its delayed centre input after the reader closes.
        decoder = left.matrix_blocks[1]
        tap = left.matrix_terms[decoder.first_term]
        bus = left.matrix_buses[tap.bus_index]
        self.assertEqual((bus.channel_id, tap.delay_samples, tap.track_uid), (chain.BUSES[0], 3, None))
        encoder = bus.matrix_blocks[1]
        centre = bus.matrix_terms[encoder.first_term + 2]
        self.assertEqual((centre.track_uid, centre.delay_samples, centre.bus_index), (mx.UIDS[2], 6, None))
        short = self.short_table(ooa.Table.adm_matrix_bus_block)
        self.assertFalse(short.can_read_adm_matrix_dynamic())
        self.assertTrue(short.can_read_adm_matrix_chain())
        with self.assertRaises(ooa.Error) as error:
            short.adm_reader(source)
        self.assertEqual((error.exception.operation, error.exception.status_name),
                         ("adm_matrix_bus_block", "abi_mismatch"))

    def test_adm_matrix_controls_capability_and_legacy(self):
        from fixtures import adm_matrix as mx

        enabled = self.library.abi >= (1, 58) and self.library.can_read_adm_matrix_dynamic()
        self.assertEqual(self.library.can_read_adm_matrix_controls(), enabled)
        self.assertEqual(self.library.capability_report()["adm_matrix_controls"], enabled)
        if not self.library.can_read_adm_matrix_dynamic():
            return
        with patch.object(self.library, "abi", (1, 57)):
            with self.library.adm_reader(mx.wave(mx.document()), matrix_variables=None) as reader:
                self.assertEqual(reader.metadata.bindings[0].matrix_terms[1].gain, .5)
            readers = (
                lambda: self.library.adm_reader(b"", matrix_variables={}),
                lambda: self.library.adm_multi_reader({}, matrix_variables={"gain": 1}),
                lambda: self.library.adm_serial_reader(sample_rate=48000, channels=6, matrix_variables={}),
            )
            for open_reader in readers:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    open_reader()
                self.assertEqual(missing.exception.feature, "adm_matrix_controls")

    def test_adm_matrix_controls_across_readers(self):
        from adm_matrix_controls import coefficient
        from fixtures import adm_matrix as mx

        if not self.library.can_read_adm_matrix_controls():
            self.skipTest("ADM matrix controls require ABI 1.58")
        scene = mx.document()
        left, right = (coefficient(scene, channel, mx.INPUTS[2]) for channel in mx.MATRIX)
        left.set("phase", "180")
        source = mx.wave(scene)
        with self.assertRaises(ooa.Error) as error:
            self.library.adm_reader(source)
        self.assertEqual(error.exception.status_name, "unsupported")
        with self.library.adm_reader(source, matrix_variables={}) as reader:
            self.assertEqual(reader.metadata.bindings[0].matrix_terms[1].gain, -.5)
        with self.assertRaises(ooa.Error) as error:
            self.library.adm_reader(source, xml_carrier="sxml", matrix_variables={})
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), ("unsupported", "container"))

        left.attrib = dict(gainVar="G", phaseVar="turn", delayVar="dt")
        right.attrib = dict(gainVar="-g", delayVar="DT")
        # Both delays convert to the same binary64 value. Only DT is exactly 1.5 samples.
        values = {"G": .25, "g": .75, "turn": 180, "dt": "0.0312500000000000001", "DT": "0.03125"}

        def check(reader):
            terms = [b.matrix_terms[1] for b in reader.metadata.bindings]
            self.assertEqual([(t.coefficient_gain, t.delay_samples) for t in terms], [(-.25, 2), (-.75, 1)])

        with self.library.adm_reader(mx.wave(scene), xml_carrier="axml", matrix_variables=values) as reader:
            check(reader)
        with self.library.adm_multi_reader(mx.split_scenes(scene), matrix_variables=values) as reader:
            check(reader)
        for transports in ({"TP_0001": mx.TRACKS}, mx.TRANSPORTS):
            layout = {key: len(tracks) for key, tracks in transports.items()}
            options = dict(transports=layout) if len(layout) > 1 else dict(channels=6)
            bindings = values.copy()
            with self.library.adm_serial_reader(sample_rate=48000, matrix_variables=bindings, **options) as reader:
                bindings.clear()
                document = mx.serial(transports, scene=scene)
                reader.push(document)
                check(reader)
                reader.reset()
                reader.push(document)
                check(reader)

    def test_adm_matrix_controls_argument_errors(self):
        if not self.library.can_read_adm_matrix_controls():
            self.skipTest("ADM matrix controls require ABI 1.58")
        for kind, cases in ((TypeError, ([], {1: 2}, {"g": True}, {"g": 1j})),
                            (ValueError, ({"": 1}, {"+g": 1}, {"-g": 1}, {"g\0": 1}, {"g": "1\0"},
                                          {"g": math.nan}, {"g": math.inf}))):
            for variables in cases:
                with self.subTest(variables=variables), self.assertRaises(kind):
                    self.library.adm_serial_reader(sample_rate=48000, channels=6, matrix_variables=variables)
        # Python float() accepts underscores. The XML number grammar rejects them.
        with self.assertRaises(ooa.Error) as error:
            self.library.adm_serial_reader(sample_rate=48000, channels=6, matrix_variables={"g": "1_0"})
        self.assertEqual(error.exception.status_name, "invalid_argument")

    def test_adm_matrix_fir_capability_and_legacy(self):
        from adm_matrix_controls import coefficient
        from fixtures import adm_matrix as mx

        enabled = self.library.abi >= (1, 59) and self.library.can_read_adm_matrix_controls()
        self.assertEqual(self.library.can_read_adm_matrix_fir(), enabled)
        self.assertEqual(self.library.capability_report()["adm_matrix_fir"], enabled)
        if not self.library.can_read_adm_matrix():
            return
        with patch.object(self.library, "abi", min(self.library.abi, (1, 58))):
            self.assertFalse(self.library.can_read_adm_matrix_fir())
            for open_reader, source, variables in ((self.library.adm_reader, b"", None),
                                                    (self.library.adm_multi_reader, {}, {"angle": 45})):
                with self.assertRaises(ooa.CapabilityError) as missing:
                    open_reader(source, matrix_fir=True, matrix_variables=variables)
                self.assertEqual(missing.exception.feature, "adm_matrix_fir")
        if not self.library.can_read_adm_matrix_controls():
            return

        # ABI 1.58 readers write the signed gain and leave the residual phase unwritten.
        def legacy_view(kind):
            view = ooa.sized(kind)
            if kind is ooa.adm.MatrixTermView:
                view.struct_size = kind.phase_degrees.offset
                view.phase_degrees = 45
            return view

        scene = mx.document()
        centre = coefficient(scene, mx.MATRIX[0], mx.INPUTS[2])
        centre.set("phase", "180")
        with patch.object(ooa.adm, "sized", legacy_view):
            with self.library.adm_reader(mx.wave(scene), matrix_variables={}) as reader:
                term = reader.metadata.bindings[0].matrix_terms[1]
            self.assertEqual((term.gain, term.phase_degrees), (-.5, 0))
            if enabled:
                centre.set("phase", "45")
                with self.assertRaises(ooa.Error) as error:
                    self.library.adm_reader(mx.wave(scene), matrix_fir=True)
                self.assertEqual((error.exception.operation, error.exception.status_name),
                                 ("adm_matrix_term", "abi_mismatch"))

    def test_adm_matrix_fir_file_and_multi(self):
        from adm_matrix_controls import coefficient
        from fixtures import adm_matrix as mx

        if not self.library.can_read_adm_matrix_fir():
            self.skipTest("ADM Matrix FIR requires ABI 1.59")
        scene = mx.document()
        centre = coefficient(scene, mx.MATRIX[0], mx.INPUTS[2])
        centre.set("phase", "135")
        source = mx.wave(scene)
        with self.assertRaises(ooa.Error) as error:
            self.library.adm_reader(source, matrix_variables={})
        self.assertEqual(error.exception.status_name, "unsupported")
        with self.library.adm_reader(source, matrix_fir=True) as reader:
            left = reader.metadata.bindings[0]
            pcm = reader.read().plane(left.signal_id)
        term = left.matrix_terms[1]
        self.assertEqual((term.gain, term.coefficient_gain, term.phase_degrees), (-.5, -.5, -45))
        with self.library.adm_reader(source, xml_carrier="axml", matrix_fir=True, matrix_variables={}) as reader:
            self.assertEqual(reader.metadata.bindings[0], left)
            self.assertEqual(reader.read().plane(left.signal_id), pcm)

        centre.attrib = dict(phaseVar="angle", gainVar="fold")
        with self.library.adm_multi_reader(mx.split_scenes(scene), matrix_fir=True,
                                           matrix_variables={"angle": "135", "fold": .5}) as reader:
            binding = reader.metadata.bindings[0]
            tap = binding.matrix_terms[1]
            self.assertEqual((tap.transport_id, tap.gain, tap.phase_degrees), ("TP_0002", -.5, -45))
            self.assertEqual(reader.read().plane(binding.signal_id), pcm)

    def test_adm_serial_fir_pcm_and_native_ownership(self):
        from adm_matrix import interleaved
        from adm_matrix_controls import coefficient
        from fixtures import adm_matrix as mx

        if not self.library.can_read_adm_serial_fir():
            self.skipTest("buffered S-ADM requires ABI 1.60")
        scene = mx.document()
        coefficient(scene, mx.MATRIX[0], mx.INPUTS[2]).set("phase", "45")
        with self.library.adm_reader(mx.wave(scene), matrix_fir=True) as reference:
            expected = reference.read().plane(reference.metadata.bindings[0].signal_id)

        for single in (True, False):
            with self.subTest(single=single):
                tracks = {"TP_0001": mx.TRACKS} if single else mx.TRANSPORTS
                layout = dict(channels=6) if single else dict(transports={k: len(v) for k, v in tracks.items()})
                with self.library.adm_serial_reader(
                        sample_rate=48000, epoch=9, matrix_fir=True, **layout) as reader:
                    event = reader.push(mx.serial(tracks, scene=scene))
                    if single:
                        consumed = reader.write(memoryview(interleaved()).toreadonly())
                    else:
                        blocks = {}
                        for key, order in reversed(tracks.items()):
                            storage = bytearray(b"x" + interleaved(mx.SAMPLES, order).tobytes())
                            blocks[key] = memoryview(storage)[1:].cast("f")
                        consumed = reader.write_multi(blocks, start_sample=event.header.start_sample, epoch=event.epoch)
                    self.assertEqual((consumed, reader.remaining, reader.pull()), (len(mx.SAMPLES), 0, None))
                    reader.finish()
                    native, metadata = reader.pull_native(7)
                    tail, snapshot = reader.pull()
                    self.assertIsNone(reader.pull())
                    reader.reset()
                with native:
                    head = native.copy()
                self.assertEqual(metadata, snapshot)
                left = metadata.bindings[0]
                self.assertEqual(left.matrix_terms[1].phase_degrees, 45)
                self.assertEqual((head.epoch, head.start_sample, head.sample_count, tail.start_sample), (9, 0, 7, 7))
                self.assertEqual(head.plane(left.signal_id) + tail.plane(left.signal_id), expected)

    def test_truehd_table_matches_capabilities(self):
        # ABI 1.7 config through layout, fourth presentation. Check the raw
        # table entries without requiring a high-level TrueHD wrapper.
        config = ooa.U32 * 4
        features = self.library.capabilities()
        for feature, layout in (("truehd_decode", 0), ("truehd_render", ooa.render.LAYOUTS["2.0"][0]),
                                ("truehd_binaural", ooa.render.LAYOUTS["binaural"][0])):
            with self.subTest(feature=feature):
                cfg = config(ctypes.sizeof(config), 0, 3, layout)
                reader = ooa.P()
                status = self.library.call_typed("truehd_create", (ooa.I32, ooa.P, ooa.P),
                                                 ctypes.byref(cfg), ctypes.byref(reader))
                if reader:
                    self.library.call_typed("truehd_destroy", (None, ooa.P), reader)
                self.assertEqual(status, ooa.OK if features[feature] else -4)
                self.assertEqual(bool(reader), features[feature])

    def test_truehd_fourth_signal_rates(self):
        lib = self.library
        if lib.abi < (1, 110) and not hasattr(ooa, "TRUEHD_FOURTH_96K"):
            self.skipTest("Python package predates the fourth-presentation rate query")
        with patch.object(lib, "abi", (1, 6)):
            self.assertEqual(lib.capability_report()["truehd_fourth_rates"], [])
        with patch.object(lib, "abi", (1, 109)):
            self.assertEqual(lib.capability_report()["truehd_fourth_rates"], [48000])
            with self.assertRaises(ooa.CapabilityError) as old:
                lib.truehd_reader(presentation="fourth", native_rates=True)
            self.assertEqual(old.exception.feature, "truehd_fourth_96k")
            self.assertFalse(old.exception.recognized)
        if lib.abi < (1, 110):
            return

        from truehd_fourth import fourth, high_rate_vectors
        self.assertEqual(lib.capability_report()["truehd_fourth_rates"], [48000, 96000])
        with lib.truehd_reader(presentation="fourth") as reader:
            with self.assertRaises(ooa.Error) as rejected:
                list(reader.decode([fourth(rate=1)]))
            self.assertEqual(rejected.exception.status_name, "unsupported")

        with lib.truehd_reader(presentation="fourth", native_rates=True) as reader:
            for name, raw, expected in high_rate_vectors():
                with self.subTest(vector=name):
                    blocks = list(reader.decode(raw[i:i+17] for i in range(0, len(raw), 17)))
                    reader.reset()
                    start = 0
                    for block in blocks:
                        self.assertEqual((block.presentation, block.sample_rate, block.start_sample),
                                         ("fourth", 96000, start))
                        self.assertEqual(len(block.slots), block.channels)
                        start += block.frames
                    actual = [v * 2**23 for b in blocks for row in zip(*b.planes) for v in row]
                    self.assertEqual(actual, [int.from_bytes(expected[i:i+3], "little", signed=True)
                                              for i in range(0, len(expected), 3)])
            normal, = reader.decode([fourth()])
            self.assertEqual((normal.sample_rate, normal.frames), (48000, 40))

    def test_truehd_fourth_speaker_rates(self):
        lib = self.library
        if lib.abi < (1, 111) and not hasattr(ooa, "TRUEHD_RENDER_96K"):
            self.skipTest("Python package predates the fourth-presentation speaker rate query")
        if not lib.feature_support("truehd_render"):
            self.assertEqual(lib.capability_report()["truehd_speaker_rates"], [])
            with self.assertRaises(ooa.CapabilityError) as missing:
                lib.truehd_reader(layout="5.1", native_rates=True)
            self.assertEqual(missing.exception.feature, "truehd_render")
            return
        with patch.object(lib, "abi", min(lib.abi, (1, 110))):
            report = lib.capability_report()
            self.assertEqual(report["truehd_speaker_rates"], [48000])
            if lib.abi == (1, 110):
                self.assertEqual(report["truehd_fourth_rates"], [48000, 96000])
            with self.assertRaises(ooa.CapabilityError) as old:
                lib.truehd_reader(layout="5.1", native_rates=True)
            self.assertEqual(old.exception.feature, "truehd_render_96k")
            self.assertFalse(old.exception.recognized)
        if lib.abi < (1, 111):
            return

        from truehd_native_rate import speaker96, speaker96_rows
        from truehd_render import timeline
        self.assertEqual(lib.capability_report()["truehd_speaker_rates"], [48000, 96000])
        raw, rows = speaker96(), speaker96_rows()
        with lib.truehd_reader(layout="5.1") as reader:
            original = concatenate(reader.decode([timeline()]))
            reader.reset()
            with self.assertRaises(ooa.Error) as rejected:
                list(reader.decode([raw]))
            self.assertEqual(rejected.exception.status_name, "unsupported")

        # The custom array puts the LFE ahead of the two front axes.
        custom = polar_outputs(ooa.Speaker)[-3:]
        for layout, order in (("5.1", range(6)), (custom, (3, 0, 1))):
            with self.subTest(layout=layout), lib.truehd_reader(layout=layout, native_rates=True) as reader:
                blocks = list(reader.decode(raw[i:i+17] for i in range(0, len(raw), 17)))
                self.assertEqual([(b.sample_rate, b.frames, b.layout) for b in blocks],
                                 [(96000, count, layout) for count in (80, 80, 17)])
                self.assertEqual(list(zip(*concatenate(blocks))), [tuple(r[c] for c in order) for r in rows])
                if layout == "5.1":
                    reader.reset()
                    self.assertEqual(concatenate(reader.decode([timeline()])), original)

    def test_truehd_binaural_input_rates(self):
        lib = self.library
        if not hasattr(lib, "can_render_truehd_binaural_96k"):
            self.skipTest("Python package predates the binaural input rate query")
        key = "truehd_binaural_input_rates"
        if not lib.feature_support("truehd_binaural"):
            self.assertEqual(lib.capability_report()[key], [])
            self.assertFalse(lib.can_render_truehd_binaural_96k())
            with self.assertRaises(ooa.CapabilityError) as missing:
                lib.truehd_reader(layout="binaural", native_rates=True)
            self.assertEqual(missing.exception.feature, "truehd_binaural")
            return
        with patch.object(lib, "abi", min(lib.abi, (1, 113))):
            self.assertEqual(lib.capability_report()[key], [48000])
            self.assertFalse(lib.can_render_truehd_binaural_96k())
            with self.assertRaises(ooa.CapabilityError) as old:
                lib.truehd_reader(layout="binaural", native_rates=True)
            self.assertEqual(old.exception.feature, "truehd_binaural_96k")
            self.assertFalse(old.exception.recognized)

        from truehd_native_rate import motion96
        from truehd_render import timeline
        options = dict(layout="binaural", binaural_filters="oar-direct")
        with lib.truehd_reader(**options) as reader:
            normal = list(reader.decode([timeline()]))
            reader.reset()
            with self.assertRaises(ooa.Error) as unsupported:
                list(reader.decode([motion96()]))
            self.assertEqual(unsupported.exception.status_name, "unsupported")
        if lib.abi < (1, 114):
            for b in normal:
                self.assertEqual((b.source_sample_rate, b.source_frames, b.source_sample), (None, None, None))
            return

        self.assertEqual(lib.capability_report()[key], [48000, 96000])
        self.assertTrue(lib.can_render_truehd_binaural_96k())
        # An older table still has the reader entry points. Only pose
        # scheduling and trajectory snapshots need the later function.
        short = self.short_table(ooa.Table.truehd_add_head_pose)
        self.assertFalse(short.can_clone_truehd_head_poses())
        with self.assertRaises(ooa.CapabilityError) as unavailable:
            short.truehd_reader(**options, native_rates=True, clone_head_poses=True)
        self.assertFalse(unavailable.exception.recognized)
        with short.truehd_reader(**options, native_rates=True) as reader:
            with self.assertRaises(ooa.CapabilityError):
                reader.add_head_pose(0, (1, 0, 0, 0))
            self.assertEqual(list(reader.decode([timeline()])), normal)
        with lib.truehd_reader(**options, native_rates=True) as reader:
            self.assertEqual(list(reader.decode([timeline()])), normal)
            reader.reset()
            with self.assertRaises(ooa.Error) as ambiguous:
                list(reader.decode([motion96((1, 2))]))
            self.assertEqual(ambiguous.exception.status_name, "unsupported")
            self.assertEqual(ambiguous.exception.diagnostic["epoch"], 1)
        # An outer offset in metadata ticks applies at twice its value
        # on the source clock, before the bed is converted to 48 kHz.
        with lib.truehd_reader(**options, native_rates=True, evolution_clock="pcm") as reader:
            pcm = concatenate(reader.decode([motion96((2, 4))]))
            reader.reset()
            earlier = concatenate(reader.decode([motion96((1, 2))]))
        with lib.truehd_reader(**options, native_rates=True, evolution_clock="metadata-48k") as reader:
            metadata = concatenate(reader.decode([motion96((1, 2))]))
        self.assertEqual(metadata, pcm)
        self.assertNotEqual(metadata, earlier)

    def test_truehd_speaker_evolution_clock(self):
        lib = self.library
        if lib.abi < (1, 111) and not hasattr(ooa, "TRUEHD_EVOLUTION_PCM"):
            self.skipTest("Python package predates the Evolution clock option")
        for layout, native, clock in ((None, True, "pcm"), ("5.1", False, "pcm"),
                                      ("binaural", False, "pcm"), ("5.1", True, "auto")):
            with self.subTest(layout=layout, native=native, clock=clock), self.assertRaises(ValueError):
                lib.truehd_reader(layout=layout, native_rates=native, evolution_clock=clock)
        if not lib.feature_support("truehd_render") or lib.abi < (1, 111):
            with self.assertRaises(ooa.CapabilityError):
                lib.truehd_reader(layout="5.1", native_rates=True, evolution_clock="pcm")
            return

        from truehd_fourth import THREE, evolution, fourth
        from truehd_render import points, ramp
        # The outer interval lasts exactly to the AU boundary. Inside it,
        # the OAMD offset (16) and ramp (4) always use the 48 kHz clock.
        payload = points("L", snap=True, timing="0101" + ramp(4)[2:])
        for rate, clock, outer in ((1, "pcm", 1), (1, "metadata-48k", 2),
                                   (0, "pcm", 1), (0, "metadata-48k", 1)):
            inner = 1 << rate
            frames = 40 * inner
            extra = evolution(payload, 8, duration=frames // outer - 8)
            raw = fourth(THREE, 0, rate=rate, extra=extra, values=(0, 64, 0), steps=(14,) * 3)
            with self.subTest(clock=clock, rate=rate), lib.truehd_reader(
                    layout="5.1", native_rates=True, evolution_clock=clock) as reader:
                block, = reader.decode([raw])
                self.assertEqual((block.frames, block.sample_rate), (frames, 48000 * inner))
                start, duration = 8 * outer + 16 * inner, 4 * inner
                for i, value in enumerate(block.planes[0]):
                    fraction = min(1, max(0, (i - start + 1) / (duration + 1)))
                    self.assertAlmostEqual(value, fraction / 8, delta=1e-7)

    def test_truehd_file_options_on_older_file_abi(self):
        lib = self.library
        if "native_rates" not in inspect.signature(lib.open).parameters:
            self.skipTest("Python package predates the TrueHD file options")
        try:
            version = lib.io_abi
        except FileNotFoundError:
            self.skipTest("no file component installed")

        from truehd_render import timeline
        source, out = self.work / "scene.thd", self.work / "output.wav"
        source.write_bytes(timeline())
        if hasattr(ooa, "TRUEHD_BINAURAL_96K"):
            # Check both negotiated versions before looking up the source.
            missing = self.work / "missing.thd"
            for component, field, limit, stage in (
                    ("file", "abi", (1, 4), "ooa_io_get_api"),
                    ("core", "core_abi", (1, 113), "ooa_get_api")):
                if component == "core" and version < (1, 5):
                    continue
                with self.subTest(component=component), patch.object(lib._file_io, field, limit):
                    with self.assertRaises(ooa.Error) as opening:
                        lib.open(missing, layout="binaural", native_rates=True)
                    with self.assertRaises(ooa.Error) as exporting:
                        lib.render_file(missing, out, layout="binaural", native_rates=True, evolution_clock="pcm")
                    for error in (opening.exception, exporting.exception):
                        self.assertEqual((error.status, error.diagnostic["stage"]), (-10, stage))
                    self.assertFalse(out.exists())
        with self.assertRaises(ValueError):
            lib.render_file(source, out, layout="5.1", evolution_clock="pcm")
        # An older reader could otherwise ignore the appended fields and
        # successfully export this 48 kHz stream with a different policy.
        with patch.object(lib._file_io, "abi", min(version, (1, 3))):
            if lib.feature_support("truehd_render"):
                with lib.open(source, layout="5.1") as audio:
                    self.assertEqual((audio.sample_rate, audio.frame_count), (48000, 353))
            with self.assertRaises(ooa.Error) as opening:
                lib.open(source, layout="5.1", native_rates=True)
            with self.assertRaises(ooa.Error) as exporting:
                lib.render_file(source, out, layout="5.1", assume_au_offset=True)
            self.assertEqual((opening.exception.status, exporting.exception.status), (-10, -10))
            self.assertFalse(out.exists())

    def test_truehd_fourth_96k_segment_clock(self):
        if self.library.abi < (1, 110):
            self.skipTest("requires 96 kHz fourth-presentation signals")
        from truehd_containers import mp4
        from truehd_fourth import THREE, evolution, fourth, minor
        from truehd_fragmented import fragment, initialization
        from truehd_render import points

        # Each 80-sample AU spans 40 track ticks. The Evolution offset
        # belongs to the bitstream and is delivered unchanged.
        payload = points("L", "R", lfe=True)
        units = [fourth(THREE, 0, rate=1, extra=evolution(payload, 7)), minor(1, (-61, 22, 33), size=80)]
        init = initialization(mp4((units, 48000, None, 0), rate=96000))
        with self.library.truehd_feed(init) as feed, \
                self.library.truehd_reader(presentation="fourth", native_rates=True) as reader:
            feed.schedule(3)
            feed.finish()
            feed.deliver(feed.next_request().ticket, fragment(1, (1, 240, units), default_duration=40))
            a, b = reader.decode_feed(feed)
        self.assertEqual((a.start_sample, b.start_sample, b.frames), (0, 80, 80))
        self.assertEqual((a.origin.timescale, a.origin.decode_time, b.origin.decode_time), (48000, 240, 280))
        self.assertEqual((a.oamd, a.sample_offset), (payload, 7))

    def test_dts_uhd_sync_windows(self):
        if not hasattr(self.library, "dts_uhd_find_sync"):
            self.skipTest("Python package predates DTS-UHD sync search")
        find = self.library.dts_uhd_find_sync
        key = "dts_uhd_sync"
        enabled = self.library.abi >= (1, 99) and self.library.capabilities()["dts_uhd_objects"]
        self.assertEqual(self.library.capabilities()[key], enabled)
        with patch.object(self.library, "abi", (1, 98)):
            self.assertIsNone(self.library.feature_support(key))
            with self.assertRaises(ooa.CapabilityError) as old:
                find(b"")
            self.assertFalse(old.exception.recognized)
        if not enabled:
            with self.assertRaises(ooa.CapabilityError) as missing:
                find(b"")
            self.assertEqual(missing.exception.feature, key)
            self.assertEqual(missing.exception.recognized, self.library.abi >= (1, 99))
            return

        from ooa.dts import DtsUhdSync
        with self.assertRaises(TypeError):
            find(b"", at_end=2)
        self.assertEqual(find(b""), DtsUhdSync(ooa.NEED_INPUT, 0, 4, 0, 0, False, 0, 0))
        sync = ace.frame(ace.spectral(True, False), True, rate=44100)
        predictive = ace.frame(ace.spectral(True, True), True, sync=False)
        bad = bytearray(sync)
        bad[10] ^= 1  # FTOC CRC.
        prefix = b"\x00" + predictive + bad
        window = bytearray(prefix + sync)
        # Retain the candidate, including a partial sync word, and reoffer
        # it with the remaining bytes. Count required_bytes from the candidate.
        for cut in range(len(sync)):
            with self.subTest(cut=cut):
                part = memoryview(window)[:len(prefix) + cut]
                pending = find(part)
                self.assertEqual((pending.status, pending.offset), (ooa.NEED_INPUT, len(prefix)))
                self.assertGreater(pending.required_bytes, cut)
                self.assertLessEqual(pending.required_bytes, len(sync))
                if cut < 4:
                    self.assertEqual(pending.required_bytes, 4)
                if cut >= 11:
                    self.assertEqual(pending.required_bytes, len(sync))
                self.assertEqual(find(part, at_end=True), DtsUhdSync(ooa.END, len(part), 0, 0, 0, False, 0, 0))
                found = find(bytes(part[pending.offset:]) + sync[cut:] + predictive)
                self.assertEqual((found.status, found.offset, found.frame_bytes, found.ftoc_bytes),
                                 (ooa.OK, 0, len(sync), 11))
                self.assertEqual((found.full_channel, found.sample_rate, found.sample_count), (True, 44100, ace.N))

        found = find(window, at_end=True)
        self.assertEqual((found.status, found.offset), (ooa.OK, len(prefix)))
        if self.library.can_decode_dts_native_ace():
            with self.library.dts_reader(presentation="native_ace_v1", source_byte_offset=found.offset) as reader:
                unit = window[found.offset:found.offset + found.frame_bytes]
                frame, = reader.decode([unit])
                with frame:
                    self.assertEqual(frame.info().source_byte_offset, found.offset)
                    for ch, plane in enumerate(frame.copy().planes):
                        ace.compare(plane, ace.expected(True, 1)[ch], ch)

    def test_dts_uhd_sync_expected_boundary(self):
        require_uhd_boundary(self.library)
        find = self.library.dts_uhd_find_sync
        sync = ace.frame(ace.spectral(True, False), True)
        other = ace.frame(ace.spectral(True, False), True, rate=44100)
        outer = ace.wrap(b'prefix' + other + b'tail', b'layout')
        # Neither the last delivered AU nor a complete sync inside it is new.
        for suffix in (b'', b'gap'):
            wire = outer + suffix + sync
            result = find(wire, expected_offset=len(outer), at_end=True)
            self.assertEqual((result.status, result.offset, result.sample_rate),
                             (ooa.OK, len(outer) + len(suffix), 48000))
        self.assertEqual(find(outer, expected_offset=len(outer), at_end=True).status, ooa.END)
        # Both candidates cross the old boundary. Prefer the exact match.
        overlapping = ace.wrap(b'x' * 12, b'layout')[:-3]
        choice = find(overlapping + other, expected_offset=len(overlapping), at_end=True)
        self.assertEqual((choice.offset, choice.sample_rate), (len(overlapping), 44100))
        # A four-byte false sync at the old boundary requires another read.
        # Retain the earlier candidate until the preferred one fails its CRC.
        prior = ace.frame(ace.spectral(True, False), True, padding=3)
        fake = bytearray(sync[:11])
        fake[-1] ^= 1
        tail = ace.wrap(b'x' + fake, b'layout')
        boundary = len(prior) + len(tail) - len(fake)
        data = prior + tail
        pending = find(bytearray(data[:boundary + 4]), expected_offset=boundary)
        self.assertEqual((pending.status, pending.offset), (ooa.NEED_INPUT, 0))
        self.assertGreater(pending.required_bytes, boundary + 4)
        result = find(data, expected_offset=boundary, at_end=True)
        self.assertEqual((result.status, result.offset, result.frame_bytes), (ooa.OK, len(prior), len(tail)))
        words = memoryview(data + bytes(len(data) % 2)).cast("H")
        self.assertEqual(find(words, expected_offset=boundary, at_end=True), result)
        with self.assertRaises(TypeError):
            find(data, expected_offset=True)
        for invalid in (-1, len(outer) + 1):
            with self.assertRaises(ValueError):
                find(outer, expected_offset=invalid)

    def test_dts_uhd_sync_native_and_prefix_recovery(self):
        require_uhd_boundary(self.library)
        entry = "dts_uhd_recover_sync"
        if entry not in self.library._calls:
            self.skipTest("requires the ABI 1.100 recovery entry")
        find = self.library.dts_uhd_find_sync
        first = ace.frame(ace.spectral(True, False), True)
        next_sync = ace.frame(ace.spectral(True, False), True, rate=44100)
        data = first + next_sync
        # The old boundary falls three bytes into the next sync word.
        boundary = len(first) + 3
        native = Mock(wraps=self.library._calls[entry])
        with patch.dict(self.library._calls, {entry: native}):
            self.assertEqual(find(data).offset, 0)
            native.assert_not_called()
            recovered = find(data, expected_offset=boundary)
            self.assertEqual((recovered.status, recovered.offset, recovered.sample_rate), (ooa.OK, len(first), 44100))
            native.assert_called_once()
            del self.library._calls[entry]
            self.assertEqual(find(data, expected_offset=boundary), recovered)

    def test_dts_reader_capability(self):
        features = self.library.capabilities()
        report = self.library.capability_report()
        for presentation, minor, supported in (("hd_mode1_v1", 13, self.library.can_decode_dts_mode1()),
                                               ("hd_objects_v1", 14, self.library.can_decode_dts_hd_objects())):
            self.assertEqual(report[f"dts_{presentation}"], supported)
            self.assertEqual(supported, self.library.abi >= (1, minor) and features["dts_decode"])
            if not supported:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    self.library.dts_reader(presentation=presentation)
                self.assertEqual(missing.exception.feature, presentation)
        with patch.object(self.library, "abi", (1, 13)), self.assertRaises(ooa.CapabilityError):
            self.library.dts_reader(presentation="hd_objects_v1")
        expanded = self.library.can_decode_dts_hd_expanded_sources()
        self.assertEqual(report["dts_hd_expanded_sources"], expanded)
        self.assertEqual(expanded, self.library.abi >= (1, 15) and features["dts_decode"])
        if not features["dts_decode"]:
            self.assertFalse(features["dts_fixed_heights"])
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader()
            self.assertEqual(missing.exception.feature, "dts_decode")
        if not features["dts_uhd_objects"]:
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation="uhd_objects")
            self.assertEqual(missing.exception.feature, "dts_uhd_objects")
        if not (features["dts_decode"] or features["dts_uhd_objects"]):
            return
        presentation = "auto" if features["dts_decode"] else "uhd_objects"
        with self.library.dts_reader(presentation=presentation) as reader:
            self.assertIs(reader.finish(), ooa.END)
            for options, error in (({"epoch": -1}, ValueError), ({"start_sample": 1 << 63}, ValueError),
                                   ({"start_sample": True}, TypeError), ({"source_byte_offset": 1 << 64}, ValueError)):
                with self.subTest(options=options), self.assertRaises(error):
                    reader.reset(**options)
            self.assertEqual(reader.epoch, 0)
        for options in ({"input_mode": "packet"}, {"presentation": "objects"}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.library.dts_reader(**options)

    def test_dts_native_options_match_the_build(self):
        if expected_dts_native is None:
            self.skipTest("the SDK build did not state its native DTS options")
        report = self.library.capability_report()
        enabled = {name for name in NATIVE_DTS_OPTIONS if report[f"dts_native_{name}"]}
        self.assertEqual(enabled, expected_dts_native)

    def test_dts_native_core_capability(self):
        supported = self.library.can_decode_dts_native_core()
        report = self.library.capability_report()
        self.assertEqual(report["dts_native_core"], supported)
        if hasattr(self.library, "can_decode_dts_native_xll_core_double_rate"):
            available = self.library.can_decode_dts_native_xll_core_double_rate()
            self.assertEqual(report["dts_native_xll_core_double_rate"], available)
            with patch.object(self.library, "abi", (1, 95)):
                self.assertFalse(self.library.can_decode_dts_native_xll_core_double_rate())
        if hasattr(self.library, "can_decode_dts_exss_core_span"):
            self.assertEqual(report["dts_exss_core_span"], supported and self.library.abi >= (1, 46))
            with patch.object(self.library, "abi", (1, 45)):
                self.assertFalse(self.library.can_decode_dts_exss_core_span())
        if hasattr(self.library, "can_decode_dts_exss_core_alignment"):
            self.assertEqual(report["dts_exss_core_alignment"], supported and self.library.abi >= (1, 47))
            with patch.object(self.library, "abi", (1, 46)):
                self.assertFalse(self.library.can_decode_dts_exss_core_alignment())
        if hasattr(self.library, "can_decode_dts_exss_core_spatial"):
            self.assertEqual(report["dts_exss_core_spatial"], supported and self.library.abi >= (1, 48))
            with patch.object(self.library, "abi", (1, 47)):
                self.assertFalse(self.library.can_decode_dts_exss_core_spatial())
        if hasattr(self.library, "can_decode_dts_native_dual_mono"):
            available = supported and self.library.abi >= (1, 41)
            self.assertEqual(report["dts_native_dual_mono"], available)
            self.assertEqual(report["dts_native_core_termination"], available)
            with patch.object(self.library, "abi", (1, 40)):
                for mode in ("native_mono_a_v1", "native_mono_b_v1"):
                    with self.assertRaises(ooa.CapabilityError):
                        self.library.dts_reader(presentation=mode)
        self.assertEqual(report["dts_native_vq"], self.library.can_decode_dts_native_vq())
        self.assertEqual(report["dts_native_x96"], self.library.can_decode_dts_native_x96())
        self.assertEqual(report["dts_native_xch"], self.library.can_decode_dts_native_xch())
        self.assertEqual(report["dts_native_xch"], supported and self.library.abi >= (1, 19))
        self.assertEqual(report["dts_native_hra"], self.library.can_decode_dts_native_hra())
        self.assertEqual(report["dts_native_express"], self.library.can_decode_dts_native_express())
        self.assertEqual(report["dts_native_clone"], self.library.can_clone_dts_native_core())
        self.assertEqual(report["dts_native_clone"], supported and self.library.abi >= (1, 18))
        extensions = {"native_96_24_v1": report["dts_native_x96"], "native_es_v1": report["dts_native_xch"],
                      "native_hra_v1": report["dts_native_hra"], "native_express_v1": report["dts_native_express"]}
        for presentation in NATIVE_DTS:
            with self.subTest(presentation=presentation):
                if extensions.get(presentation, supported):
                    with self.library.dts_reader(presentation=presentation) as reader:
                        if not report["dts_native_clone"]:
                            with self.assertRaises(ooa.Error) as rejected:
                                reader.clone(1)
                            self.assertEqual(rejected.exception.status_name, "unsupported")
                        self.assertIs(reader.finish(), ooa.END)
                else:
                    with self.assertRaises(ooa.CapabilityError) as missing:
                        self.library.dts_reader(presentation=presentation)
                    self.assertEqual(missing.exception.feature, presentation)
        with patch.object(self.library, "abi", (1, 20)):
            self.assertFalse(self.library.can_decode_dts_native_express())
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation="native_express_v1")
        with patch.object(self.library, "abi", (1, 19)):
            self.assertFalse(self.library.can_decode_dts_native_hra())
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation="native_hra_v1")
        with patch.object(self.library, "abi", (1, 18)):
            self.assertFalse(self.library.can_decode_dts_native_x96())
            self.assertFalse(self.library.can_decode_dts_native_xch())
            for presentation in extensions:
                with self.assertRaises(ooa.CapabilityError):
                    self.library.dts_reader(presentation=presentation)
        with patch.object(self.library, "abi", (1, 17)):
            self.assertFalse(self.library.can_decode_dts_native_vq())
            self.assertFalse(self.library.can_clone_dts_native_core())
        with patch.object(self.library, "abi", (1, 16)):
            self.assertFalse(self.library.can_decode_dts_native_core())
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation="native_core_v1")

    def test_dts_native_auto_capability(self):
        if not hasattr(self.library, "can_decode_dts_native_auto"):
            self.skipTest("installed Python package predates native_auto_v1")
        report = self.library.capability_report()
        enabled = self.library.abi >= (1, 101) and self.library.can_decode_dts_native_core()
        self.assertEqual(report["dts_native_auto"], enabled)
        self.assertEqual(report["dts_native_auto_clone"], enabled)
        self.assertFalse(self.short_table(ooa.Table.dts_clone).can_clone_dts_native_auto())
        with patch.object(self.library, "abi", (1, 100) if enabled else self.library.abi):
            self.assertFalse(self.library.can_decode_dts_native_auto())
            self.assertFalse(self.library.can_clone_dts_native_auto())
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation="native_auto_v1")
            self.assertEqual(missing.exception.feature, "native_auto_v1")
        for options in ({"express_presentation": 0}, {"exss_mix_resample": True}, {"object_ids": [7]}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.library.dts_reader(presentation="native_auto_v1", **options)

    def test_dts_native_xll_capability(self):
        if self.library.abi < (1, 25) and not hasattr(self.library, "can_decode_dts_native_xll"):
            self.skipTest("installed Python package predates standalone XLL")
        report = self.library.capability_report()
        self.assertEqual(report["dts_native_xll"], self.library.can_decode_dts_native_xll())
        self.assertEqual(report["dts_native_xll_clone"], self.library.can_clone_dts_native_xll())
        if not report["dts_native_xll"]:
            self.assertFalse(report["dts_native_xll_clone"])
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation="native_xll_v1")
            self.assertEqual(missing.exception.feature, "native_xll_v1")
        with patch.object(self.library, "abi", (1, 24)):
            self.assertFalse(self.library.can_decode_dts_native_xll())
            self.assertFalse(self.library.can_clone_dts_native_xll())
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation="native_xll_v1")
        for options in ({"object_ids": [7]}, {"express_presentation": 0}, {"ace_prediction": "uniform11"}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.library.dts_reader(presentation="native_xll_v1", **options)

    def test_dts_exss_selection_capability_and_options(self):
        if self.library.abi < (1, 42) and not hasattr(self.library, "can_select_dts_exss_presentation"):
            self.skipTest("installed Python package predates ExSS selection")
        feature = "dts_exss_presentation_selection"
        selection = self.library.can_select_dts_exss_presentation()
        self.assertEqual(self.library.capability_report()[feature], selection)
        self.assertEqual(selection, self.library.abi >= (1, 42) and self.library.can_decode_dts_native_xll())
        for value, error in ((-1, ValueError), (8, ValueError), (False, TypeError), (0.0, TypeError), ("0", TypeError)):
            with self.subTest(value=value), self.assertRaises(error):
                self.library.dts_reader(presentation="native_xll_v1", exss_presentation=value)
        for other in ("auto", "compatibility_bed", "hd_objects_v1", "uhd_objects", "native_ace_v1"):
            with self.subTest(other=other), self.assertRaises(ValueError):
                self.library.dts_reader(presentation=other, exss_presentation=0)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_express_v1", express_presentation=0, exss_presentation=0)
        if self.library.can_decode_dts_native_xll():
            with patch.object(self.library, "abi", (1, 41)):
                self.assertFalse(self.library.can_select_dts_exss_presentation())
                with self.assertRaises(ooa.CapabilityError) as old:
                    self.library.dts_reader(presentation="native_xll_v1", exss_presentation=0)
                self.assertEqual(old.exception.feature, feature)
        if selection and not self.library.can_decode_dts_native_core():
            with self.assertRaises(ooa.CapabilityError) as unsupported:
                self.library.dts_reader(presentation="native_core_v1", exss_presentation=0)
            self.assertEqual(unsupported.exception.feature, "native_core_v1")

    def test_dts_exss_mix_capability_and_options(self):
        if self.library.abi < (1, 43) and not hasattr(self.library, "can_decode_dts_native_exss_mix"):
            self.skipTest("installed Python package predates ExSS mixing")
        mode = "native_exss_mix_v1"
        enabled = self.library.can_decode_dts_native_exss_mix()
        self.assertEqual(enabled, self.library.abi >= (1, 43) and self.library.can_decode_dts_native_core())
        self.assertEqual(self.library.capability_report()["dts_native_exss_mix"], enabled)
        for options in ({}, {"express_presentation": 0}, {"exss_presentation": 8},
                        {"exss_presentation": 0, "object_ids": [1]}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.library.dts_reader(presentation=mode, **options)
        if not enabled:
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation=mode, exss_presentation=0)
            self.assertEqual(missing.exception.feature, mode)
            return
        with self.library.dts_reader(presentation=mode, exss_presentation=7) as reader:
            self.assertIs(reader.finish(), ooa.END)
        with patch.object(self.library, "abi", (1, 42)):
            self.assertFalse(self.library.can_decode_dts_native_exss_mix())
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation=mode, exss_presentation=0)

    def test_dts_exss_mix_drc_capability_and_options(self):
        if self.library.abi < (1, 44) and not hasattr(self.library, "can_set_dts_exss_mix_drc"):
            self.skipTest("installed Python package predates ExSS pre-mix DRC")
        options = dict(presentation="native_exss_mix_v1", exss_presentation=0)
        enabled = self.library.can_set_dts_exss_mix_drc()
        self.assertEqual(enabled, self.library.abi >= (1, 44) and self.library.can_decode_dts_native_core())
        self.assertEqual(self.library.capability_report()["dts_exss_mix_drc"], enabled)
        for value, error in ((-1, ValueError), (101, ValueError), (1 << 32, ValueError),
                             (False, TypeError), (5.0, TypeError), ("100", TypeError)):
            with self.subTest(value=value), self.assertRaises(error):
                self.library.dts_reader(**options, exss_mix_drc_percent=value)
        for mode in ("auto", "uhd_objects", "native_core_v1", "native_express_v1"):
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                self.library.dts_reader(presentation=mode, exss_mix_drc_percent=0)
        if not self.library.can_decode_dts_native_exss_mix():
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(**options, exss_mix_drc_percent=50)
            return
        with patch.object(self.library, "abi", (1, 43)):
            self.assertFalse(self.library.can_set_dts_exss_mix_drc())
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(**options, exss_mix_drc_percent=0)
            self.assertEqual(missing.exception.feature, "dts_exss_mix_drc")
            with self.library.dts_reader(**options) as reader:
                self.assertIs(reader.finish(), ooa.END)

    def test_dts_exss_mix_xll_capability(self):
        if self.library.abi < (1, 45) and not hasattr(self.library, "can_decode_dts_exss_mix_xll"):
            self.skipTest("installed Python package predates ExSS mix XLL buffering")
        enabled = self.library.can_decode_dts_exss_mix_xll()
        self.assertEqual(enabled, self.library.abi >= (1, 45) and self.library.can_decode_dts_native_core())
        self.assertEqual(self.library.capability_report()["dts_exss_mix_xll"], enabled)
        with patch.object(self.library, "abi", (1, 44)):
            self.assertFalse(self.library.can_decode_dts_exss_mix_xll())

    def test_dts_exss_mix_resample_capability_and_options(self):
        if self.library.abi < (1, 49) and not hasattr(self.library, "can_decode_dts_exss_mix_resample"):
            self.skipTest("installed Python package predates mixed-rate ExSS")
        options = dict(presentation="native_exss_mix_v1", exss_presentation=0)
        enabled = self.library.can_decode_dts_exss_mix_resample()
        self.assertEqual(enabled, self.library.abi >= (1, 49) and self.library.can_decode_dts_native_core())
        self.assertEqual(self.library.capability_report()["dts_exss_mix_resample"], enabled)
        for value in (None, 0, 1, "false"):
            with self.subTest(value=value), self.assertRaises(TypeError):
                self.library.dts_reader(**options, exss_mix_resample=value)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_core_v1", exss_presentation=0, exss_mix_resample=True)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_exss_mix_v1", exss_mix_resample=True)
        with patch.object(self.library, "abi", (1, 48) if enabled else self.library.abi):
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(**options, exss_mix_resample=True)
            self.assertEqual(missing.exception.feature, "dts_exss_mix_resample")
            if self.library.can_decode_dts_native_exss_mix():
                with self.library.dts_reader(**options) as reader:
                    self.assertIs(reader.finish(), ooa.END)

    def test_dts_express_selection_capability_and_options(self):
        if self.library.abi < (1, 24) and not hasattr(self.library, "can_select_dts_express_presentation"):
            self.skipTest("installed Python package predates Express selection")
        mode = "native_express_v1"
        feature = "dts_express_presentation_selection"
        available = self.library.can_decode_dts_native_express()
        selection = self.library.can_select_dts_express_presentation()
        self.assertEqual(self.library.capability_report()[feature], selection)
        self.assertEqual(selection, available and self.library.abi >= (1, 24))
        for value, error in ((-1, ValueError), (8, ValueError), (True, TypeError), ("1", TypeError), (1.0, TypeError)):
            with self.subTest(value=value), self.assertRaises(error):
                self.library.dts_reader(presentation=mode, express_presentation=value)
        for other in ("auto", "native_core_v1", "native_ace_v1", "uhd_objects"):
            with self.subTest(other=other), self.assertRaises(ValueError):
                self.library.dts_reader(presentation=other, express_presentation=0)
        if not available:
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation=mode, express_presentation=0)
            self.assertEqual(missing.exception.feature, mode)
            return
        with patch.object(self.library, "abi", (1, 23)):
            self.assertFalse(self.library.can_select_dts_express_presentation())
            with self.assertRaises(ooa.CapabilityError) as old:
                self.library.dts_reader(presentation=mode, express_presentation=0)
            self.assertEqual(old.exception.feature, feature)
            with self.library.dts_reader(presentation=mode) as reader:
                frame, = reader.decode([express.access_unit()])
                with frame:
                    self.assertEqual(len(frame.copy().planes), 6)

    def test_dts_express_lfe_bits(self):
        if not hasattr(self.library, "can_override_dts_express_lfe_bits"):
            self.skipTest("Python package predates Express LFE precision selection")
        mode, feature = "native_express_v1", "dts_express_lfe_bits"
        available = self.library.abi >= (1, 128) and self.library.can_decode_dts_native_express()
        self.assertIs(self.library.capability_report()[feature], available)
        for value, error in ((True, TypeError), (16.0, TypeError), (20, ValueError)):
            with self.assertRaises(error):
                self.library.dts_reader(presentation=mode, express_lfe_bits=value)
        for other in ("native_express_stereo_v1", "native_auto_v1"):
            with self.assertRaises(ValueError):
                self.library.dts_reader(presentation=other, express_lfe_bits=16)
        with patch.object(self.library, "abi", (1, 127)):
            self.assertFalse(self.library.can_override_dts_express_lfe_bits())
            with self.assertRaises(ooa.CapabilityError) as old:
                self.library.dts_reader(presentation=mode, express_lfe_bits=16)
            self.assertEqual(old.exception.feature, feature)
        if not available:
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation=mode, express_lfe_bits=24)
            return

        # Same LFE and full-band data, with the opposite width in the LBR
        # initialization. ExSS permits both widths. The checksum starts later.
        narrow = bytes((10, 35, 0, 16, 52)) + bytes(32)
        for bits, bass in ((16, narrow), (24, express.subwoofer())):
            canonical = express.wrap(bass + express.tonal(5), depth=bits)
            changed = bytearray(express.wrap(bass + express.tonal(5)))
            if bits == 24:
                changed[36 + 10] &= ~1
            with self.library.dts_reader(presentation=mode) as reader:
                frame, = reader.decode([canonical])
                with frame:
                    reference = frame.copy()
                self.assertTrue(any(reference.planes[3]))
                reader.reset()
                with self.assertRaises(ooa.Error) as rejected:
                    next(reader.decode([changed]))
                self.assertEqual(rejected.exception.status_name, "corrupt")
            pair = multiplex((changed, express.wrap(express.tonal(2), groups=2)))
            for selector in ({}, {"express_presentation": 1}, {"exss_presentation": 1}):
                with self.library.dts_reader(presentation=mode, express_lfe_bits=bits, **selector) as reader:
                    frame, = reader.decode([pair if selector else changed])
                    with frame:
                        self.assertEqual(frame.copy(), reference)

    def test_dts_express_embedded_pair(self):
        if not hasattr(self.library, "can_decode_dts_native_express_stereo"):
            self.skipTest("Python package predates embedded stereo")
        mode = "native_express_stereo_v1"
        available = self.library.abi >= (1, 40) and self.library.can_decode_dts_native_express()
        self.assertEqual(self.library.capability_report()["dts_native_express_stereo"], available)
        with patch.object(self.library, "abi", (1, 39)):
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation=mode)
        if not available:
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation=mode)
            return
        coded = express.embedded_unit()
        stereo = express.wrap(express.tonal(2), groups=2)
        with self.library.dts_reader(presentation="native_express_v1", express_presentation=0) as direct:
            expected = DtsReaderTests.collect_dts(direct.decode([stereo * 3]))
        selector = {"exss_presentation": 0} if self.library.abi >= (1, 42) else {"express_presentation": 0}
        with self.library.dts_reader(presentation=mode, **selector, start_sample=4096,
                                     source_byte_offset=len(stereo)) as reader:
            reader.preroll(coded)
            self.assertEqual(reader.push(coded[:19]), (19, None))
            with reader.clone(0) as copy:
                reader.reset()
                got = DtsReaderTests.collect_dts(copy.decode([coded[19:] + coded]))
                self.assertEqual(got, expected[1:])
            with self.assertRaises(ooa.Error) as absent:
                next(reader.decode([stereo]))
            self.assertEqual(absent.exception.status_name, "unsupported")

    def test_dts_express_selection_pcm_and_checkpoint(self):
        if self.library.abi < (1, 24) or not self.library.can_select_dts_express_presentation():
            self.skipTest("requires DTS Express presentation selection")
        mode = "native_express_v1"
        # Programme 0 selects the 48 kHz surround asset 7 and programme 7
        # selects 24 kHz stereo asset 0. AU 2 reverses their physical slots.
        surround = express.access_unit()
        stereo = express.wrap(express.tonal(2), groups=2, sample_code=11)
        mono = express.wrap(express.tonal(1), groups=1)
        units = (stereo,) + (mono,) * 6 + (surround,)
        order = range(8)
        masks = tuple(1 << i for i in reversed(order))
        first = multiplex(units, masks=masks, order=order[::-1])
        second = multiplex(units, masks=masks, order=order)
        for index, packet in ((None, first), (1, units[0])):
            with self.library.dts_reader(presentation=mode, input_mode="access_unit",
                                         express_presentation=index) as reader:
                with self.assertRaises(ooa.Error) as rejected:
                    reader.push(packet)
                self.assertEqual(rejected.exception.status_name, "unsupported")

        for index, unit in ((0, surround), (7, stereo)):
            with self.library.dts_reader(presentation=mode) as direct:
                a, b = direct.decode([unit * 2])
                with a, b:
                    reference = a.copy(), b.copy()
                self.assertTrue(all(any(plane) for plane in reference[1].planes))
            with self.subTest(index=index), self.library.dts_reader(
                    presentation=mode, express_presentation=index) as reader:
                a, b = reader.decode([first + second])
                with a, b:
                    self.assertEqual((a.copy(), b.copy()), reference)
                    self.assertEqual(b.info().source_byte_offset, len(first))
                    self.assertEqual(b.dts_info().access_unit_bytes, len(second))
                    if self.library.abi >= (1, 42):
                        for meta in (a.dts_info(), b.dts_info()):
                            self.assertEqual((meta.exss_presentation, meta.exss_asset), (index, 7 - index))
                reader.reset(epoch=7, start_sample=reference[1].start_sample, source_byte_offset=len(first))
                reader.preroll(first)
                half = len(second) // 2
                self.assertEqual(reader.push(second[:half]), (half, None))
                with reader.clone(0) as branch:
                    reader.close()
                    frame, = branch.decode([second[half:]])
                    with frame:
                        self.assertEqual(frame.copy(), reference[1])
                        self.assertEqual(frame.info().access_unit, 0)
                        self.assertEqual(frame.info().source_byte_offset, len(first))
            if self.library.abi >= (1, 42):
                with self.library.dts_reader(presentation=mode, exss_presentation=index) as reader:
                    a, b = reader.decode([first + second])
                    with a, b:
                        self.assertEqual((a.copy(), b.copy()), reference)
                        self.assertEqual((b.dts_info().exss_presentation, b.dts_info().exss_asset), (index, 7 - index))

    def test_dts_object_selection_arguments(self):
        for presentation in ("auto", "compatibility_bed", "hd_mode1_v1", "hd_objects_v1", *NATIVE_DTS, "native_ace_v1"):
            with self.subTest(presentation=presentation), self.assertRaises(ValueError):
                self.library.dts_reader(presentation=presentation, object_ids=[7])
        for ids, error in (([], ValueError), ([7, 7], ValueError), (range(33), ValueError),
                           ([-1], ValueError), ([256], ValueError), ([True], TypeError), ([7.0], TypeError)):
            with self.subTest(ids=ids), self.assertRaises(error):
                self.library.dts_reader(presentation="uhd_objects", object_ids=ids)
        if self.library.abi < (1, 11) and self.library.capabilities()["dts_uhd_objects"]:
            with self.assertRaises(ooa.Error) as failure:
                self.library.dts_reader(presentation="uhd_objects", object_ids=[7])
            self.assertEqual(failure.exception.status_name, "unsupported")

    def test_uhd_bed_order_and_layout_mix_capabilities(self):
        if self.library.abi < (1, 31) and not hasattr(self.library, "can_select_dts_uhd_bed_mask_order"):
            self.skipTest("installed Python package predates UHD beds")
        report = self.library.capability_report()
        available = report["features"]["dts_uhd_objects"]
        supported = available and self.library.abi >= (1, 31)
        self.assertEqual(report["dts_uhd_bed_mask_order"], supported)
        self.assertEqual(self.library.can_select_dts_uhd_bed_mask_order(), supported)
        self.assertEqual(report["dts_uhd_rem"], supported)
        self.assertEqual(self.library.can_decode_dts_uhd_rem(), supported)
        for feature in ("scene_render", "scene_binaural"):
            self.assertEqual(self.library.can_render_layout_mixes(feature),
                             report["features"][feature] and self.library.abi >= (1, 31))
        with self.assertRaises(ValueError):
            self.library.can_render_layout_mixes("dts_uhd_objects")
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="uhd_objects", uhd_bed_order="auto")
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_xll_v1", uhd_bed_order="mask")
        with patch.object(self.library, "abi", (1, 30)):
            self.assertFalse(self.library.can_select_dts_uhd_bed_mask_order())
            self.assertFalse(self.library.can_decode_dts_uhd_rem())
            self.assertFalse(self.library.can_render_layout_mixes())
            with self.assertRaises(ooa.CapabilityError) as old:
                self.library.dts_reader(presentation="uhd_objects", uhd_bed_order="mask")
            self.assertEqual(old.exception.feature, "dts_uhd_bed_mask_order" if available else "dts_uhd_objects")

    def test_layout_mix_smoothing_capabilities(self):
        if self.library.abi < (1, 32) and not hasattr(self.library, "can_render_layout_mix_smoothing"):
            self.skipTest("installed Python package predates layout mix smoothing")
        report = self.library.capability_report()
        supported = report["features"]["dts_uhd_objects"] and self.library.abi >= (1, 32)
        self.assertEqual(report["dts_uhd_rem_smoothing"], supported)
        self.assertEqual(self.library.can_decode_dts_uhd_rem_smoothing(), supported)
        for feature in ("scene_render", "scene_binaural"):
            self.assertEqual(self.library.can_render_layout_mix_smoothing(feature),
                             report["features"][feature] and self.library.abi >= (1, 32))
        with self.assertRaises(ValueError):
            self.library.can_render_layout_mix_smoothing("dts_uhd_objects")
        with patch.object(self.library, "abi", (1, 31)):
            self.assertFalse(self.library.can_decode_dts_uhd_rem_smoothing())
            self.assertFalse(self.library.can_render_layout_mix_smoothing())

    def check_point_capability(self, minor, key, decode, render):
        report = self.library.capability_report()
        supported = self.library.abi >= (1, minor)
        expected = supported and report["features"]["dts_uhd_objects"]
        self.assertEqual(report[key], expected)
        self.assertEqual(decode(), expected)
        for feature in ("scene_render", "scene_binaural"):
            self.assertEqual(render(feature), supported and report["features"][feature])
        with self.assertRaises(ValueError):
            render("dts_uhd_objects")
        with patch.object(self.library, "abi", (1, minor - 1)):
            self.assertFalse(decode())
            self.assertFalse(render())

    def test_point_layout_mix_capabilities(self):
        if self.library.abi < (1, 33) and not hasattr(self.library, "can_render_point_layout_mixes"):
            self.skipTest("installed Python package predates point layout mixes")
        self.check_point_capability(33, "dts_uhd_point_rem", self.library.can_decode_dts_uhd_point_rem,
                                    self.library.can_render_point_layout_mixes)

    def test_point_control_capabilities(self):
        if self.library.abi < (1, 34) and not hasattr(self.library, "can_render_point_controls"):
            self.skipTest("installed Python package predates point controls")
        self.check_point_capability(34, "dts_uhd_point_controls", self.library.can_decode_dts_uhd_point_controls,
                                    self.library.can_render_point_controls)

    def test_point_geometry_capabilities(self):
        if self.library.abi < (1, 35) and not hasattr(self.library, "can_render_point_geometry"):
            self.skipTest("installed Python package predates point geometry")
        self.check_point_capability(35, "dts_uhd_point_geometry", self.library.can_decode_dts_uhd_point_geometry,
                                    self.library.can_render_point_geometry)

    def test_dts_uhd_playback_options(self):
        if self.library.abi < (1, 38) and not hasattr(self.library, "can_render_dts_uhd_playback"):
            self.skipTest("installed Python package predates DTS-UHD playback")
        report = self.library.capability_report()
        features = report["features"]
        for feature, key, target in (("scene_render", "dts_uhd_playback", "5.1"),
                                     ("scene_binaural", "dts_uhd_playback_binaural", "binaural")):
            expected = self.library.abi >= (1, 38) and features["dts_uhd_objects"] and features[feature]
            self.assertEqual(report[key], expected)
            self.assertEqual(self.library.can_render_dts_uhd_playback(feature), expected)
            with patch.object(self.library, "abi", (1, 37)):
                self.assertFalse(self.library.can_render_dts_uhd_playback(feature))
                with self.assertRaises(ooa.CapabilityError) as unavailable:
                    self.library.renderer(target, sample_rate=48000, dts_drc="low")
                self.assertEqual(unavailable.exception.feature, key)
        for value, error in ((-41, ValueError), (1, ValueError), (float("nan"), ValueError), (True, TypeError)):
            with self.subTest(value=value), self.assertRaises(error):
                self.library.renderer("5.1", sample_rate=48000, dts_target_loudness=value)
        with self.assertRaises(ValueError):
            self.library.renderer("5.1", sample_rate=48000, dts_drc="unknown")
        with self.assertRaises(ValueError):
            self.library.renderer("5.1", sample_rate=48000, profile="oamd", dts_target_loudness=-27)

    def test_uhd_pbr_capability(self):
        if self.library.abi < (1, 39) and not hasattr(self.library, "can_decode_dts_uhd_pbr"):
            self.skipTest("installed Python package predates UHD peak bit rate buffering")
        report = self.library.capability_report()
        expected = self.library.abi >= (1, 39) and report["features"]["dts_uhd_objects"]
        self.assertEqual(report["dts_uhd_pbr"], expected)
        self.assertEqual(self.library.can_decode_dts_uhd_pbr(), report["dts_uhd_pbr"])
        with patch.object(self.library, "abi", (1, 38)):
            self.assertFalse(self.library.can_decode_dts_uhd_pbr())

    def test_uhd_static_metadata_capability(self):
        if self.library.abi < (1, 37) and not hasattr(self.library, "can_decode_dts_uhd_static_metadata"):
            self.skipTest("installed Python package predates UHD static metadata")
        report = self.library.capability_report()
        expected = self.library.abi >= (1, 37) and report["features"]["dts_uhd_objects"]
        self.assertEqual(report["dts_uhd_static_metadata"], expected)
        self.assertEqual(self.library.can_decode_dts_uhd_static_metadata(), expected)
        with patch.object(self.library, "abi", (1, 36)):
            self.assertFalse(self.library.can_decode_dts_uhd_static_metadata())

    def test_uhd_adjustment_options(self):
        if self.library.abi < (1, 36) and not hasattr(self.library, "can_adjust_dts_uhd_objects"):
            self.skipTest("installed Python package predates UHD adjustments")
        from ooa.dts import UhdAdjustment
        report = self.library.capability_report()
        available = report["features"]["dts_uhd_objects"]
        for key, query in (("dts_uhd_object_metadata", self.library.can_decode_dts_uhd_object_metadata),
                           ("dts_uhd_adjustments", self.library.can_adjust_dts_uhd_objects)):
            self.assertEqual(report[key], available and self.library.abi >= (1, 36))
            self.assertEqual(query(), report[key])
        one = UhdAdjustment(7, gain_db=-3)
        for entries, error in (([], ValueError), ([one, one], ValueError), ([UhdAdjustment(224)], ValueError),
                               ([7], TypeError), ([UhdAdjustment(True)], TypeError),
                               ([UhdAdjustment(7, gain_db=float("nan"))], ValueError),
                               ([UhdAdjustment(7, azimuth_delta=181)], ValueError),
                               ([UhdAdjustment(7, elevation_delta=-181)], ValueError)):
            with self.subTest(entries=entries), self.assertRaises(error):
                self.library.dts_reader(presentation="uhd_objects", uhd_adjustments=entries)
        with self.assertRaises(ValueError):
            self.library.dts_reader(uhd_adjustments=[one])
        with patch.object(self.library, "abi", (1, 35)):
            self.assertFalse(self.library.can_adjust_dts_uhd_objects())
            self.assertFalse(self.library.can_decode_dts_uhd_object_metadata())
            with self.assertRaises(ooa.CapabilityError) as old:
                self.library.dts_reader(presentation="uhd_objects", uhd_adjustments=[one])
            self.assertEqual(old.exception.feature, "dts_uhd_adjustments" if available else "dts_uhd_objects")

    def test_uhd_hoa_capability(self):
        if self.library.abi < (1, 30) and not hasattr(self.library, "can_decode_dts_uhd_hoa"):
            self.skipTest("installed Python package predates UHD Ambisonics")
        report = self.library.capability_report()
        available = report["features"]["dts_uhd_objects"]
        self.assertEqual(report["dts_uhd_hoa"], available and self.library.abi >= (1, 30))
        self.assertEqual(self.library.can_decode_dts_uhd_hoa(), report["dts_uhd_hoa"])
        with patch.object(self.library, "abi", (1, 29)):
            self.assertFalse(self.library.can_decode_dts_uhd_hoa())
            if available:
                with self.library.dts_reader(presentation="uhd_objects") as reader:
                    self.assertIs(reader.finish(), ooa.END)

    def test_uhd_presentation_options(self):
        if self.library.abi < (1, 28) and not hasattr(self.library, "can_select_dts_uhd_presentation"):
            self.skipTest("installed Python package predates UHD presentation selection")
        report = self.library.capability_report()
        available = report["features"]["dts_uhd_objects"]
        feature = "dts_uhd_presentation_selection"
        self.assertEqual(report[feature], self.library.can_select_dts_uhd_presentation())
        self.assertEqual(report[feature], available and self.library.abi >= (1, 28))
        for value, error in ((-1, ValueError), (32, ValueError), (False, TypeError), (1.0, TypeError)):
            with self.subTest(value=value), self.assertRaises(error):
                self.library.dts_reader(presentation="uhd_objects", uhd_presentation=value)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_express_v1", uhd_presentation=0)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="uhd_objects", uhd_presentation=0, object_ids=[7])
        with patch.object(self.library, "abi", (1, 27)):
            self.assertFalse(self.library.can_select_dts_uhd_presentation())
            with self.assertRaises(ooa.CapabilityError) as old:
                self.library.dts_reader(presentation="uhd_objects", uhd_presentation=0)
            self.assertEqual(old.exception.feature, feature if available else "dts_uhd_objects")
            if available:
                with self.library.dts_reader(presentation="uhd_objects") as reader:
                    self.assertIs(reader.finish(), ooa.END)

    def test_uhd_source_index_options(self):
        if self.library.abi < (1, 26) and not hasattr(self.library, "can_select_dts_uhd_source_index"):
            self.skipTest("installed Python package predates UHD source index selection")
        report = self.library.capability_report()
        available = report["features"]["dts_uhd_objects"]
        supported = available and self.library.abi >= (1, 26)
        self.assertEqual(report["dts_uhd_source_index"], supported)
        self.assertEqual(self.library.can_select_dts_uhd_source_index(), supported)
        for mode in ("last_index", "count"):
            self.assertEqual(self.library.can_select_dts_uhd_source_index(mode), supported)
            with self.assertRaises(ValueError):
                self.library.dts_reader(presentation="native_ace_v1", uhd_source_index=mode)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="uhd_objects", uhd_source_index="unknown")
        with self.assertRaises(ValueError):
            self.library.can_select_dts_uhd_source_index("unknown")
        if not available:
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation="uhd_objects", uhd_source_index="count")
            self.assertEqual(missing.exception.feature, "dts_uhd_objects")
            return
        with patch.object(self.library, "abi", (1, 25)):
            self.assertFalse(self.library.can_select_dts_uhd_source_index())
            with self.library.dts_reader(presentation="uhd_objects", uhd_source_index="auto") as reader:
                self.assertIs(reader.finish(), ooa.END)
            with self.assertRaises(ooa.CapabilityError) as old:
                self.library.dts_reader(presentation="uhd_objects", uhd_source_index="last_index")
            self.assertEqual(old.exception.feature, "dts_uhd_source_index")

    def test_uhd_new_point_options(self):
        if self.library.abi < (1, 29) and not hasattr(self.library, "can_select_dts_uhd_new_points"):
            self.skipTest("installed Python package predates UHD point initialization")
        report = self.library.capability_report()
        available = report["features"]["dts_uhd_objects"]
        supported = available and self.library.abi >= (1, 29)
        self.assertEqual(report["dts_uhd_new_points"], supported)
        self.assertEqual(self.library.can_select_dts_uhd_new_points(), supported)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="uhd_objects", uhd_new_points="auto")
        with self.assertRaises(ValueError):
            self.library.can_select_dts_uhd_new_points("auto")
        for mode in ("object_defaults", "point_start"):
            self.assertEqual(self.library.can_select_dts_uhd_new_points(mode), supported)
            with self.assertRaises(ValueError):
                self.library.dts_reader(presentation="native_ace_v1", uhd_new_points=mode)
            with patch.object(self.library, "abi", (1, 28)):
                self.assertFalse(self.library.can_select_dts_uhd_new_points(mode))
                with self.assertRaises(ooa.CapabilityError) as old:
                    self.library.dts_reader(presentation="uhd_objects", uhd_new_points=mode)
                self.assertEqual(old.exception.feature, "dts_uhd_new_points" if available else "dts_uhd_objects")

    def test_uhd_scale_options_and_output_gain_capabilities(self):
        if self.library.abi < (1, 27) and not hasattr(self.library, "can_select_dts_uhd_presentation_scale"):
            self.skipTest("installed Python package predates UHD presentation scales")
        report = self.library.capability_report()
        current = self.library.abi >= (1, 27)
        supported = current and report["features"]["dts_uhd_objects"]
        self.assertEqual(report["dts_uhd_presentation_scale"], supported)
        self.assertEqual(self.library.can_select_dts_uhd_presentation_scale(), supported)
        for feature in ("scene_render", "scene_binaural"):
            self.assertEqual(self.library.can_render_output_gains(feature), current and report["features"][feature])
        for mode in ("table_25", "text_19"):
            self.assertEqual(self.library.can_select_dts_uhd_presentation_scale(mode), supported)
            with self.assertRaises(ValueError):
                self.library.dts_reader(presentation="native_ace_v1", uhd_scale=mode)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="uhd_objects", uhd_scale="unknown")
        with self.assertRaises(ValueError):
            self.library.can_select_dts_uhd_presentation_scale("unknown")
        with self.assertRaises(ValueError):
            self.library.can_render_output_gains("oamd_render")
        if report["features"]["dts_uhd_objects"]:
            with patch.object(self.library, "abi", (1, 26)):
                self.assertFalse(self.library.can_select_dts_uhd_presentation_scale())
                with self.assertRaises(ooa.CapabilityError) as missing:
                    self.library.dts_reader(presentation="uhd_objects", uhd_scale="table_25")
                self.assertEqual(missing.exception.feature, "dts_uhd_presentation_scale")

    def test_dts_native_ace_capability_and_options(self):
        report = self.library.capability_report()
        self.assertEqual(report["dts_native_ace"], self.library.can_decode_dts_native_ace())
        self.assertEqual(report["dts_native_ace_clone"], self.library.can_clone_dts_native_ace())
        if hasattr(self.library, "can_decode_dts_native_ace_rem"):
            self.assertEqual(report["dts_native_ace_rem"], report["dts_native_ace"] and self.library.abi >= (1, 67))
            with patch.object(self.library, "abi", (1, 66)), self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation="native_ace_v1", uhd_bed_order="mask")
        if not report["dts_native_ace"]:
            self.assertFalse(report["dts_native_ace_clone"])
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation="native_ace_v1")
            self.assertEqual(missing.exception.feature, "native_ace_v1")
        with patch.object(self.library, "abi", (1, 22)):
            self.assertFalse(self.library.can_decode_dts_native_ace())
            self.assertFalse(self.library.can_clone_dts_native_ace())
            with self.assertRaises(ooa.CapabilityError):
                self.library.dts_reader(presentation="native_ace_v1")
        for option in ({"ace_prediction": "uniform11"}, {"ace_source_order": [2]}):
            with self.subTest(option=option), self.assertRaises(ValueError):
                self.library.dts_reader(**option)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_ace_v1", ace_prediction="unknown")
        for order, error in (((), ValueError), (range(11), ValueError), ((-1,), ValueError),
                             ((1 << 32,), ValueError), ((True,), TypeError)):
            with self.subTest(order=order), self.assertRaises(error):
                self.library.dts_reader(presentation="native_ace_v1", ace_source_order=order)

    def test_dts_native_ace_spectral_profile_options(self):
        if not hasattr(self.library, "can_decode_dts_native_ace_envelope_v1"):
            self.skipTest("Python package predates ACE spectral profiles")
        key, mode = "dts_native_ace_envelope_v1", "native_ace_v1"
        enabled = self.library.abi >= (1, 98) and self.library.can_decode_dts_native_ace()
        self.assertEqual(self.library.can_decode_dts_native_ace_envelope_v1(), enabled)
        self.assertEqual(self.library.capability_report()[key], enabled)
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation=mode, ace_spectral_profile="unknown")
        with self.assertRaises(ValueError):
            self.library.dts_reader(presentation="native_core_v1", ace_spectral_profile="default")
        with patch.object(self.library, "abi", (1, 97) if enabled else self.library.abi):
            self.assertFalse(self.library.can_decode_dts_native_ace_envelope_v1())
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation=mode, ace_spectral_profile="envelope_v1")
            self.assertEqual(missing.exception.feature, key)
            if self.library.can_decode_dts_native_ace():
                original = ace.frame(ace.spectral(False, False), False)
                for profile in (None, "default"):
                    with self.library.dts_reader(presentation=mode, ace_spectral_profile=profile) as reader:
                        frame, = reader.decode([original])
                        with frame:
                            self.assertEqual(frame.ace_info().spectral_profile, "default")
                            ace.compare(frame.copy().planes[0], ace.expected(False, 1)[0], 0)

    def test_dts_native_ace_channel_mask_options(self):
        if not hasattr(self.library, "can_decode_dts_native_ace_channel_mask"):
            self.skipTest("Python package predates the ACE channel mask")
        feature, mode = "dts_native_ace_channel_mask", "native_ace_v1"
        enabled = self.library.abi >= (1, 81) and self.library.can_decode_dts_native_ace()
        self.assertEqual(self.library.can_decode_dts_native_ace_channel_mask(), enabled)
        self.assertEqual(self.library.capability_report()[feature], enabled)
        for mask, error in ((-1, ValueError), (0, ValueError), (1 << 32, ValueError),
                            (True, TypeError), (6.0, TypeError), ("6", TypeError)):
            with self.subTest(mask=mask), self.assertRaises(error):
                self.library.dts_reader(presentation=mode, ace_channel_mask=mask)
        for other in ("auto", "native_core_v1", "uhd_objects"):
            with self.subTest(other=other), self.assertRaises(ValueError):
                self.library.dts_reader(presentation=other, ace_channel_mask=6)
        with patch.object(self.library, "abi", (1, 80) if enabled else self.library.abi):
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.dts_reader(presentation=mode, ace_channel_mask=6)
            self.assertEqual(missing.exception.feature, feature)
            if self.library.can_decode_dts_native_ace():
                with self.library.dts_reader(presentation=mode, ace_channel_mask=None) as reader:
                    frame, = reader.decode([ace.frame(ace.spectral(True, False), True)])
                    with frame:
                        self.assertEqual(frame.ace_info().coded_roles, (0, 1))

    def test_binaural_pose_clone_capability(self):
        if not hasattr(self.library, "can_clone_head_poses"):
            self.skipTest("installed Python package predates head-pose snapshots")
        key = "scene_binaural_pose_clone"
        available = self.library.abi >= (1, 97) and self.library.capabilities()["scene_binaural"]
        self.assertEqual(self.library.can_clone_head_poses(), available)
        self.assertEqual(self.library.capability_report()[key], available)
        for layout, profile in (("5.1", "scene"), ("binaural", "oamd")):
            with self.subTest(layout=layout, profile=profile), self.assertRaises(ValueError):
                self.library.renderer(layout, sample_rate=48000, profile=profile, clone_head_poses=True)
        with patch.object(self.library, "abi", (1, 96) if available else self.library.abi):
            self.assertFalse(self.library.can_clone_head_poses())
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.renderer("binaural", sample_rate=48000, clone_head_poses=True)
            self.assertEqual(missing.exception.feature, key)
        with patch.dict(self.library._calls):
            self.library._calls.pop("renderer_clone", None)
            self.assertFalse(self.library.can_clone_head_poses())

    def test_clone_and_preroll_require_negotiated_entries(self):
        features = self.library.capabilities()
        for feature in ("dts_decode", "dts_uhd_objects", "scene_render", "scene_binaural"):
            self.assertEqual(self.library.can_clone(feature), features[feature])
        self.assertEqual(self.library.capability_report()["dts_clone"], features["dts_decode"])
        # Ask the real library for shorter prefixes. Even a complete pointer
        # must be ignored if the provider advertises the previous minor.
        entry = self.library._dll.ooa_get_api
        preroll = ooa.Table.dts_preroll
        end = preroll.offset + preroll.size
        for minor, size, dts, renderer in ((9, end, False, False),
                                           (10, ooa.Table.renderer_clone.offset - 1, False, False),
                                           (10, preroll.offset - 1, True, False),
                                           (11, end, True, True), (12, end - 1, True, True),
                                           (18, ooa.Table.dts_clone.offset, False, False)):
            def prefix(major, minimum, capacity, out):
                result = entry(major, minimum, min(capacity, size), out)
                ctypes.cast(out, ctypes.POINTER(ooa.Table)).contents.abi_minor = minor
                return result

            with self.subTest(minor=minor, size=size), patch.object(ctypes, "CDLL") as load:
                load.return_value.ooa_get_api = prefix
                short = ooa.Library(library_path)
                self.assertEqual(short.can_clone("scene_render"), renderer and features["scene_render"])
                self.assertEqual(short.can_clone("dts_uhd_objects"), dts and features["dts_uhd_objects"])
                self.assertEqual(short.can_clone("dts_decode"), dts and features["dts_decode"])
                self.assertFalse(short.can_clone_dts_native_core())
                if minor < 13:
                    with self.assertRaises(ooa.CapabilityError):
                        short.dts_reader(presentation="hd_mode1_v1")
                if features["dts_decode"]:
                    with short.dts_reader() as reader:
                        with self.assertRaises(ooa.Error) as failure:
                            reader.preroll(b"\x7f\xfe\x80\x01")
                        self.assertEqual(failure.exception.status_name, "abi_mismatch")
                        self.assertIs(reader.finish(), ooa.END)
                if features["dts_uhd_objects"] and not dts:
                    with short.dts_reader(presentation="uhd_objects") as reader:
                        with self.assertRaises(ooa.Error) as failure:
                            reader.clone(1)
                        self.assertEqual(failure.exception.status_name, "abi_mismatch")
                        self.assertIs(reader.finish(), ooa.END)

    def test_render_plan_table(self):
        plan = ctypes.c_void_p()
        if not self.library.capabilities()["oamd_prepare"]:
            with self.assertRaises(ooa.CapabilityError):
                self.library.require("oamd_prepare")
            if self.library.abi < (1, 6):
                with self.assertRaises(ooa.Error) as missing:
                    self.library.call("render_plan_create", ctypes.byref(plan))
                self.assertEqual(missing.exception.status_name, "abi_mismatch")
            return
        self.assertEqual(self.library.call("render_plan_create", ctypes.byref(plan)), ooa.OK)
        self.assertTrue(plan)
        self.library.call("render_plan_destroy", plan)

    def test_star_import_exposes_the_documented_names(self):
        namespace = {}
        exec("from ooa import *", namespace)
        for name in ("Library", "Decoder", "Error", "CapabilityError", "ClosedError", "END", "read_chunks"):
            self.assertIs(namespace[name], getattr(ooa, name))

    def require_decode(self):
        if not self.library.capabilities()["decode"]:
            self.skipTest("this SDK has no AC-3/E-AC-3 decoder")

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
        if stream_cli:
            # The stream CLI writes one WAVE per invocation and requires a fixed layout.
            references = [self.cli_decode(path)[0][0] for path in (core, raw)]
        else:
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


def uhd_drc_profiles():
    """The ACE inline and XLL distributed fixtures signal the same two sets of DRC profiles."""
    from ooa.dts import DtsUhdDrcProfile
    curve = DtsUhdDrcProfile(15, 11482, (10, 4, 8, 5, -5, 8, -25),
                             (5, 44, 20, 63, 33, 53), (1, 100, 100, 2000, 10, .01))
    presets = (DtsUhdDrcProfile(), DtsUhdDrcProfile(5), DtsUhdDrcProfile())
    custom = (curve, DtsUhdDrcProfile(0), DtsUhdDrcProfile())
    return presets, custom


class DtsAceTests(unittest.TestCase):
    """Full mixes with an analytic signal oracle independent of the decoder."""

    @classmethod
    def setUpClass(cls):
        cls.library = ooa.Library(library_path)
        if not cls.library.can_decode_dts_native_ace():
            raise unittest.SkipTest("this SDK has no DTS-UHD ACE decoder")

    def reader(self, **options):
        return self.library.dts_reader(presentation="native_ace_v1", **options)

    def require_rem(self):
        if self.library.abi < (1, 67) or not hasattr(self.library, "can_decode_dts_native_ace_rem"):
            self.skipTest("ACE rendering exceptions require ABI 1.67 and matching Python support")
        self.assertTrue(self.library.can_decode_dts_native_ace_rem())

    def require_channel_mask(self):
        if self.library.abi < (1, 81) or not hasattr(self.library, "can_decode_dts_native_ace_channel_mask"):
            self.skipTest("ACE channel masks require ABI 1.81 and matching Python support")

    def test_ace_rem_row_order_and_source_binding_are_independent(self):
        from fixtures import dts_ace_rem as rem
        self.require_rem()
        unit = rem.sync(gain=54)
        order = tuple(map(ooa.ROLES.index, rem.FRONTS_SPLIT))
        # Source evidence alone does not authorize a matrix row convention.
        with self.reader(ace_source_order=order) as strict:
            with self.assertRaises(ooa.Error) as unsupported:
                strict.push(unit)
            self.assertEqual((unsupported.exception.status_name, unsupported.exception.diagnostic["stage"]),
                             ("unsupported", "binding"))
        with self.reader(uhd_bed_order="mask", ace_source_order=order) as reader:
            with self.assertRaises(ooa.Error) as missing:
                reader.push(rem.sync(smoothing=None))
            self.assertEqual((missing.exception.status_name, missing.exception.diagnostic["stage"]),
                             ("unsupported", "carrier"))
        # Conversely, selecting mask rows cannot assign the three mono streams.
        with self.reader(uhd_bed_order="mask") as reader:
            frame, = reader.decode([unit])
            with frame:
                self.assertEqual(frame.ace_info().binding, "partial")
                self.assertTrue(frame.copy().binding_unresolved)
                if self.library.can_render_layout_mixes():
                    with self.library.renderer("2.0", sample_rate=48000) as renderer:
                        with self.assertRaises(ooa.Error) as unbound:
                            renderer.process(frame)
                        self.assertEqual(unbound.exception.status_name, "binding_unresolved")
                        if self.library.abi >= (1, 135):
                            report = self.library.query_frame_render(frame, "2.0")
                            self.assertEqual((report.support, report.status, report.stage, report.channel_count),
                                             ("unknown", unbound.exception.status, "binding", None))

    def test_ace_rem_prediction_and_reordered_signals(self):
        from fixtures import dts_ace_rem as rem
        self.require_rem()
        sync, prediction = rem.sync(gain=54), ace.split_pair(1, True)
        q = 23170 / 32768
        declared = ("centre", "front_left", "front_right", "surround_left", "surround_right", "lfe")
        with self.reader() as plain:
            coded = []
            for frame in plain.decode([ace.split_pair(1, False), prediction]):
                with frame:
                    coded.append(frame.copy().planes)
        # Both assignments have the same three mono streams and one stereo
        # stream. Only the producer's source record identifies the split pair.
        for names in (rem.FRONTS_SPLIT, rem.SURROUNDS_SPLIT):
            roles = tuple(map(ooa.ROLES.index, names))
            with self.subTest(order=names), self.reader(uhd_bed_order="mask", ace_source_order=roles) as reader:
                first, last = reader.decode([sync[:7], sync[7:] + prediction])
                with first, last:
                    copies = [first.copy(), last.copy()]
                for n, scene in enumerate(copies):
                    self.assertEqual(scene.planes, tuple(coded[n][names.index(name)] for name in declared))
                    self.assertEqual(scene.output_gains, ((0xFFFFFFFF, q),))
                    bed, = scene.elements
                    mix, = bed.layout_mixes
                    self.assertEqual((mix.begin, mix.end, mix.extend), (0, ace.N, False))
                    self.assertEqual(tuple(s.name for s in mix.speakers), ("front_left", "front_right"))
                    centre, left, right, ls, rs, _ = scene.signal_ids
                    self.assertCountEqual([(t.signal_id, t.output, t.gain) for t in mix.terms],
                                          [(centre, 0, q), (centre, 1, q), (left, 0, 1), (right, 1, 1),
                                           (ls, 0, -q), (rs, 1, q)])
                reader.reset(epoch=4)
                reader.preroll(sync)
                target, = reader.decode([prediction])
                with target:
                    self.assertEqual(target.copy(), replace(copies[1], epoch=4, start_sample=0))
                if self.library.can_render_layout_mixes():
                    with self.library.renderer("2.0", sample_rate=48000) as stereo:
                        for scene in copies:
                            left, right = stereo.process(scene).planes
                            for n, (fc, fl, fr, sl, sr) in enumerate(zip(*scene.planes[:5])):
                                self.assertAlmostEqual(left[n], q * (fl + q * (fc - sl)), delta=1e-7)
                                self.assertAlmostEqual(right[n], q * (fr + q * (fc + sr)), delta=1e-7)
                    # An exact stereo bus leaves the original 5.1 bed and LFE intact.
                    with self.library.renderer("5.1", sample_rate=48000) as surround:
                        for n, scene in enumerate(copies):
                            expected = tuple(array.array("f", (q * x for x in coded[n][names.index(s.name)]))
                                             for s in surround.speakers)
                            self.assertEqual(surround.process(scene).planes, expected)

    def test_ace_rem_single_full_band_input_excludes_lfe(self):
        from fixtures import dts_ace_rem as rem
        self.require_rem()
        with self.reader() as reader:
            frame, = reader.decode([rem.mono_lfe()])
        with frame:
            scene = frame.copy()
            _, centre = scene.signal_ids  # Coded LFE precedes the only REM input.
            mix, = scene.elements[0].layout_mixes
            self.assertEqual([term.signal_id for term in mix.terms], [centre, centre])
            if self.library.can_render_layout_mixes():
                with self.library.renderer("5.1", sample_rate=48000) as renderer:
                    left, right, mid, bass, ls, rs = renderer.process(frame).planes
                self.assertTrue(any(left) and any(bass))
                self.assertEqual((left, bass), (scene.planes[1], scene.planes[0]))
                self.assertEqual(right, array.array("f", (-23170 / 32768 * x for x in left)))
                self.assertFalse(any(mid) or any(ls) or any(rs))

    def test_ace_rem_interchangeable_rows_across_sync(self):
        from fixtures import dts_ace_rem as rem
        self.require_rem()
        if not self.library.can_render_layout_mix_smoothing():
            self.skipTest("requires layout mix smoothing")
        # The second candidate uses both omitted and transmitted zeros.
        first = rem.sync(((54, -54),) * 5, extend=True, centre=(None, 0, None, 0, None))
        second = rem.sync(((-54, 54),) * 5, extend=True, smoothing=31)
        predicted = ace.split_pair(1, True)
        units = (ace.split_pair(1, False), first, predicted, second, predicted)
        for names in (rem.FRONTS_SPLIT, rem.SURROUNDS_SPLIT):
            roles = tuple(map(ooa.ROLES.index, names))
            with self.subTest(names=names), self.reader(ace_source_order=roles) as reader, \
                    self.library.renderer("5.1", sample_rate=48000) as renderer:
                frames = list(reader.decode(units))
                self.assertEqual(len(frames), len(units))
                for au, frame in enumerate(frames):
                    with frame:
                        scene = frame.copy()
                        left, right, mid, bass, ls, rs = renderer.process(frame).planes
                    self.assertEqual(bass, scene.planes[-1])
                    if not au:
                        self.assertEqual((mid, left, right, ls, rs), scene.planes[:5])
                        continue
                    self.assertFalse(any(mid) or any(ls) or any(rs))
                    for n, samples in enumerate(zip(*scene.planes[:5])):
                        prior = 1 if au < 3 else .9999 ** ((au - 3) * ace.N + n + 1)
                        expected = (23170 / 32768) * (2 * prior - 1) * sum(samples)
                        self.assertAlmostEqual(left[n], expected, delta=1e-7)
                        self.assertAlmostEqual(right[n], -expected, delta=1e-7)

    def test_ace_rem_checks_every_candidate_on_every_sync(self):
        from fixtures import dts_ace_rem as rem
        self.require_rem()
        rows = ((54, -54),) * 5
        valid = rem.sync(rows)
        with self.reader() as partial:
            frame, = partial.decode([valid])
            with frame:
                self.assertEqual(frame.ace_info().binding, "partial")
                self.assertTrue(frame.copy().binding_unresolved)
        # A sign change, a missing send, or a different second matrix
        # introduces an unresolved permutation even with known source roles.
        roles = tuple(map(ooa.ROLES.index, rem.FRONTS_SPLIT))
        for changed in (rem.sync((*rows[:-1], (54, 54))), rem.sync((*rows[:-1], (54, 0))),
                        rem.sync(rows, centre=(0, 0, 0, 0, 1))):
            with self.reader(ace_source_order=roles) as reader:
                self.assertEqual(reader.push(valid), (len(valid), None))
                with self.assertRaises(ooa.Error) as refused:
                    reader.push(changed)
                d = refused.exception.diagnostic
                self.assertEqual((refused.exception.status_name, d["stage"], d["byte"], d["sample"]),
                                 ("unsupported", "binding", len(valid), ace.N))

    def test_ace_rem_smoothing_precedes_object_gain_across_sync(self):
        from fixtures import dts_ace_rem as rem
        self.require_rem()
        if not self.library.can_render_layout_mix_smoothing():
            self.skipTest("requires layout mix smoothing")
        prediction = ace.split_pair(1, True)
        # Transition A -> B while muted. Smoothing continues during the
        # silent AU, then the next sync restores a nonzero global gain.
        units = (rem.sync(extend=True), prediction, rem.sync(rem.SECOND, smoothing=31, gain=0, extend=True),
                 rem.sync(rem.SECOND, smoothing=31, gain=54, extend=True), prediction)
        roles = tuple(map(ooa.ROLES.index, rem.FRONTS_SPLIT))
        q = 23170 / 32768
        copies, blocks = [], []
        with self.reader(uhd_bed_order="mask", ace_source_order=roles, input_mode="access_unit") as reader, \
                self.library.renderer("5.1", sample_rate=48000) as renderer:
            for frame in reader.decode(units):
                with frame:
                    copies.append(frame.copy())
                    blocks.append(renderer.process(frame))
            self.assertEqual(len(blocks), len(units))
            self.assertIs(reader.finish(), ooa.END)
            renderer.reset(0)
            self.assertEqual([renderer.process(scene) for scene in copies], blocks)
        for au, (scene, block, level) in enumerate(zip(copies, blocks, (1, 1, 0, q, q))):
            self.assertEqual(block.start_sample, au * ace.N)
            self.assertEqual(scene.elements[0].gain_smoothing, 0 if au < 2 else .9999)
            left, right, centre, lfe, ls, rs = block.planes
            self.assertFalse(any(centre) or any(ls) or any(rs))
            self.assertEqual(lfe, array.array("f", (x * level for x in scene.planes[5])))
            # Closed form of the transition. Each input uses its current
            # sample even when only the previous matrix sent it to the bus.
            for n, (fc, fl, fr, sl, sr) in enumerate(zip(*scene.planes[:5])):
                prior = 1 if au < 2 else .9999 ** ((au - 2) * ace.N + n + 1)
                a = (fl + q * (fc - sl), fr + q * (fc + sr))
                b = (fr - sr - q * fc, q * fc - fl)
                for old, new, out in zip(a, b, (left, right)):
                    self.assertAlmostEqual(out[n], level * (new + prior * (old - new)), delta=1e-7)

    def test_ace_rem_stereo_and_virtual_speakers(self):
        self.require_rem()
        if not all(self.library.can_render_layout_mix_smoothing(feature)
                   for feature in ("scene_render", "scene_binaural")):
            self.skipTest("requires layout mix smoothing on speakers and headphones")

        # The exact L/R matrix and the extensible centre-only matrix compete
        # on stereo. Only the latter fits the 9.1.6 virtual loudspeakers.
        names = ("lfe", "centre", "surround_left", "surround_right", "front_left", "front_right")
        roles = tuple(map(ooa.ROLES.index, names))
        stereo, ears = [], []
        with self.reader(uhd_bed_order="mask", ace_source_order=roles) as reader, \
                self.library.renderer("2.0", sample_rate=48000) as speakers, \
                self.library.renderer("binaural", sample_rate=48000) as headphones:
            for frame in reader.decode(ace.rem_frames()[:2]):
                with frame:
                    stereo.append(speakers.process(frame))
                    ears.append(headphones.process(frame))
            self.assertIsNone(speakers.drain())
            self.assertEqual([(b.start_sample, b.sample_count, b.delay_samples) for b in ears],
                             [(0, ace.N, 255), (ace.N, ace.N, 255)])
            tail = headphones.drain()
            self.assertEqual((tail.start_sample, tail.sample_count, tail.filter_tail), (2 * ace.N, 8191 + 255, True))
            self.assertIsNone(headphones.drain())

        q = 23170 / 32768
        centre, = ace.expected(False, 2)
        gain = [q * (1 - .9978 ** (n + 1)) for n in range(2 * ace.N)]
        for sign, front, plane in zip((1, -1), ace.expected(True, 2, 1), concatenate(stereo)):
            expected = [g * (f + sign * q * c) for g, f, c in zip(gain, front, centre)]
            ace.compare(plane, expected, sign)

        # Same coded LFE in an independent 5.1.4 stream without REM, binding
        # or gain. Keep its interpolation at EOF and check the steady level.
        bass = array.array("f")
        with self.reader() as plain:
            for frame in plain.decode([ace.surround(4, False), ace.surround(4, True)]):
                with frame:
                    bass.extend(frame.copy().planes[0])
        self.assertAlmostEqual(sum(bass[:ace.N]) / ace.N, 4.48 / 128, delta=1e-7)
        # The matrix smooths C. The global gain alone applies to the LFE.
        feeds = (array.array("f", (g * c for g, c in zip(gain, centre))), array.array("f", (q * x for x in bass)))
        layout = tuple(ooa.Speaker(ooa.ROLES.index(name), name, 0, None) for name in ("centre", "lfe"))
        bed = ooa.scene.Element(1, "direct_speakers", (1, 2), layout)
        scene = ooa.scene.SceneFrame(0, 48000, 0, 2 * ace.N, (None, None), (1, 2), feeds, (bed,))
        with self.library.renderer("binaural", sample_rate=48000) as reference:
            expected = concatenate([reference.process(scene), reference.drain()])
        for out, target in zip(concatenate([*ears, tail]), expected):
            self.assertFalse(any(out[:255]))
            self.assertGreater(max(map(abs, out[2 * ace.N:])), 1e-5)
            ace.compare(out, target, "binaural")

    def test_inline_static_metadata_follows_delivered_au(self):
        if self.library.abi < (1, 37):
            self.skipTest("ACE inline static metadata requires ABI 1.37")
        from ooa.dts import DtsUhdMeasurement, DtsUhdStaticMetadata
        presets, custom = uhd_drc_profiles()
        first = DtsUhdStaticMetadata(0, 1, 0, 1, update=True, reused=False, complete=True, nominal=True,
                                     measurement_count=1, offline=None, profiles=presets,
                                     measurements=(DtsUhdMeasurement(28, 1, 3, -24),))
        second = replace(first, measurements=(DtsUhdMeasurement(41, 1, 1, -20.5),), profiles=custom)
        expected = [(first,), (first,), (second,), (second,), ()]

        def decode(units):
            metadata, pcm = [], []
            with self.reader(input_mode="access_unit") as reader:
                for frame in reader.decode(units):
                    with frame:
                        metadata.append(frame.dts_info().uhd_static_metadata)
                        pcm.append(frame.copy().planes)
            return metadata, pcm

        # The final sync has the same audio as the first two, without static fields.
        # Stop at AU 3 to drain inherited parameters, or at AU 4 to drain the cleared set.
        for compat, count in ((False, 5), (True, 4)):
            units = ace.static_frames(compat=compat)
            plain = (units[4], units[1], units[4], units[3], units[4])
            with self.subTest(compat=compat):
                metadata, pcm = decode(units[:count])
                self.assertEqual(metadata, expected[:count])
                self.assertEqual(pcm, decode(plain[:count])[1])
                with self.reader() as reader:
                    reader.preroll(units[2])
                    target, = reader.decode([units[3]])
                    with target:
                        self.assertEqual(target.dts_info().uhd_static_metadata, (second,))

    def test_ace_playback_tracks_output_after_lookahead(self):
        if self.library.abi < (1, 38) or not self.library.can_render_dts_uhd_playback():
            self.skipTest("requires DTS-UHD playback")
        expected = ((-24, "default"), (-24, "default"), (-20.5, "applied"), (-20.5, "applied"), (None, "missing"))
        with self.reader() as reader, self.library.renderer(
                "2.0", sample_rate=48000, dts_target_loudness=-27, dts_drc="low") as renderer:
            frames = list(reader.decode(ace.static_frames()))
            self.assertEqual(len(frames), len(expected))
            for frame, (loudness, status) in zip(frames, expected):
                with frame:
                    block = renderer.process(frame)
                    info = block.dts_playback
                    self.assertEqual((info.measured_loudness, info.drc_status), (loudness, status))
                    self.assertEqual(info.normalization_db, -27 - loudness if loudness is not None else 0)
                    if status != "applied":
                        gain = 10 ** (info.normalization_db / 20)
                        for raw, out in zip(frame.copy().planes, block.planes):
                            self.assertLess(max(abs(x * gain - y) for x, y in zip(raw, out)), 1e-6)
        with self.reader() as reader, self.library.renderer("5.1", sample_rate=48000, dts_drc="low") as renderer:
            with next(reader.decode([ace.surround(4, False), ace.surround(4, True)])) as partial:
                with self.assertRaises(ooa.Error) as unbound:
                    renderer.process(partial)
                self.assertEqual(unbound.exception.status_name, "binding_unresolved")

    def test_lookahead_and_drained_frame_match_the_coded_tones(self):
        for rate, prediction, delta in ((44100, None, "000"), (48000, "unary21", "001")):
            units = (ace.frame(ace.spectral(True, False), True, rate=rate),
                     ace.frame(ace.spectral(True, True, delta=delta), True, sync=False),
                     ace.frame(b"\x40", True, sync=False))
            with self.reader(input_mode="access_unit", ace_prediction=prediction, start_sample=-27,
                             epoch=6, source_byte_offset=2**36) as reader:
                self.assertEqual(reader.push(units[0]), (len(units[0]), None))
                used, first = reader.push(units[1])
                self.assertEqual(used, len(units[1]))
                second, last = reader.decode([units[2]])
                self.assertIs(reader.finish(), ooa.END)
            scenes = []
            for i, frame in enumerate((first, second, last)):
                with frame:
                    info, meta, scene = frame.info(), frame.ace_info(), frame.copy()
                    expected = ooa.dts.DtsInfo("uhd_ace", False, False, len(units[i]))
                    if self.library.abi >= (1, 122) and hasattr(ooa.dts, "DtsUhdClock"):
                        expected = replace(expected, uhd_clock=ooa.dts.DtsUhdClock(rate, ace.N, i == 0, None))
                    self.assertEqual(frame.dts_info(), expected)
                with self.assertRaises(ooa.ClosedError):
                    frame.ace_info()
                self.assertEqual((info.access_unit, info.source_byte_offset), (i, 2**36 + sum(map(len, units[:i]))))
                self.assertEqual((scene.epoch, scene.start_sample, scene.sample_count, scene.sample_rate),
                                 (6, -27 + ace.N * i, ace.N, rate))
                self.assertEqual((meta.prediction, meta.lookahead_samples, meta.sync_frame),
                                 (prediction or "uniform11", ace.N, i == 0))
                self.assertEqual(meta.allocation_models, (0, int(i < 2), 0, 0, 0, 0))
                self.assertEqual((meta.binding, meta.coded_known_mask, meta.coded_roles), ("unique", 3, (0, 1)))
                self.assertTrue(info.scene_bound)
                bed, = scene.elements
                self.assertEqual((bed.kind, bed.speakers), ("direct_speakers", meta.declared))
                scenes.append(scene)
            pcm = concatenate(scenes)
            for channel, values in enumerate(ace.expected(True, len(units))):
                ace.compare(pcm[channel], values, channel)

    def test_envelope_profile_pcm_and_checkpoint(self):
        if self.library.abi < (1, 98) or not hasattr(self.library, "can_decode_dts_native_ace_envelope_v1"):
            self.skipTest("requires ABI 1.98 ACE spectral profiles")
        flags = ooa.DTS_NATIVE_ACE | ooa.DTS_ACE_ENVELOPE_V1 | ooa.DTS_UHD_REM | ooa.SCENE_CLONEABLE
        self.assertTrue(self.library._dts_capability(98, flags))

        def collect(reader, chunks):
            outputs = []
            for frame in reader.decode(chunks):
                with frame:
                    metadata = frame.ace_info()
                    self.assertEqual((metadata.prediction, metadata.spectral_profile), ("unary21", "envelope_v1"))
                    outputs.append(frame.copy())
            return outputs

        expected = [ace.refinement_reference(ch) for ch in range(2)]
        for rate in (44100, 48000):
            start, follow, held = ace.refinement_units(rate=rate)
            with self.subTest(rate=rate), self.reader(ace_prediction="unary21", ace_spectral_profile="envelope_v1",
                                                       ace_channel_mask=6, uhd_bed_order="mask") as reader:
                # Snapshot the pending sync frame and an incomplete predictive frame.
                self.assertEqual(reader.push(start + follow[:3]), (len(start) + 3, None))
                with reader.clone(7) as branch:
                    reader.reset(epoch=7)
                    scenes = collect(reader, [start, follow, held])
                    self.assertEqual(collect(branch, [follow[3:] + held]), scenes)
                pcm = concatenate(scenes)
                for ch, values in enumerate(expected):
                    ace.compare(pcm[ch], values, ch)

        # Sync syntax is common to both predictors. The first half of its
        # inverse transform needs no samples from the following frame.
        with self.reader(ace_spectral_profile="envelope_v1") as reader:
            frame, = reader.decode([start])
            with frame:
                meta = frame.ace_info()
                self.assertEqual((meta.prediction, meta.spectral_profile), ("uniform11", "envelope_v1"))
                for ch, plane in enumerate(frame.copy().planes):
                    ace.compare(plane[:ace.N // 2], expected[ch][:ace.N // 2], ch)
                # Ignore a nonzero tail value outside either negotiated boundary.
                raw = ooa.dts._ace_frame_info(self.library, frame.handle())
                raw.written_size = ooa.dts.AceInfo.spectral_profile.offset + 3
                with patch.object(ooa.dts, "_ace_frame_info", return_value=raw):
                    self.assertEqual(frame.ace_info(), replace(meta, spectral_profile="default"))
                with patch.object(self.library, "abi", (1, 97)):
                    self.assertEqual(frame.ace_info(), replace(meta, spectral_profile="default"))

    def test_verified_roles_resolve_ace_header_before_binding(self):
        if self.library.abi < (1, 65):
            self.skipTest("ACE header disambiguation requires ABI 1.65")
        unit, planes, _ = next(ace.ambiguous_layouts())
        with self.reader() as unknown:
            with self.assertRaises(ooa.Error) as failure:
                unknown.push(unit)
            self.assertEqual(failure.exception.status_name, "unsupported")
        for name, has_loudness in (("centre", True), ("top_rear_centre", False)):
            roles = (ooa.ROLES.index(name),)
            with self.reader(ace_source_order=roles) as reader:
                for epoch in (1, 2):
                    reader.reset(epoch=epoch)
                    frame, = reader.decode([unit[:5], unit[5:]])
                    with frame:
                        self.assertEqual(frame.ace_info().coded_roles, roles)
                        self.assertEqual(bool(frame.dts_info().uhd_static_metadata), has_loudness)
                        ace.compare(frame.copy().planes[0], planes[0], name)

    def test_channel_mask_selects_metadata_independently_of_coded_order(self):
        self.require_channel_mask()
        for unit, planes, candidates in ace.ambiguous_layouts():
            for mask, declared, order, loudness, q15 in candidates:
                with self.subTest(mask=hex(mask)), self.reader(ace_channel_mask=mask) as reader:
                    frame, = reader.decode([unit[:5], unit[5:]])
                    with frame:
                        info, scene = frame.ace_info(), frame.copy()
                        codes = [m.measurements[0].loudness_code for m in frame.dts_info().uhd_static_metadata]
                    self.assertEqual(codes, [] if loudness is None else [loudness])
                    self.assertEqual(scene.output_gains, () if q15 == 32768 else ((0xFFFFFFFF, q15 / 32768),))
                    self.assertEqual(info.binding, "unique" if len(planes) == 1 else "partial")
                    self.assertEqual(scene.binding_unresolved, len(planes) > 1)
                    self.assertEqual(len(scene.planes), len(planes))
                    for role, actual, expected in zip(order, scene.planes, planes):
                        ace.compare(actual, expected, role)
                    roles = tuple(info.declared[declared.index(role)].role for role in order)
                    with self.reader(ace_channel_mask=mask, ace_source_order=roles) as mapped:
                        bound, = mapped.decode([unit])
                        with bound:
                            self.assertEqual(bound.ace_info().binding, "external")
                            self.assertEqual(bound.copy().planes, tuple(scene.planes[order.index(r)] for r in declared))

    def test_channel_mask_rechecks_elevation_at_each_sync(self):
        self.require_channel_mask()
        # Table B-5 bits 30 and 31 identify the 60-degree rear pair. Both
        # elevations use the same two OOA speaker roles.
        high, low = (ace.frame(ace.spectral(True, False), True, mask=m) for m in (0x80000, 0x8000))
        with self.reader(ace_channel_mask=0xC0000000, input_mode="access_unit") as reader:
            self.assertEqual(reader.push(high), (len(high), None))
            with self.assertRaises(ooa.Error) as conflict:
                reader.push(low)
            diag = conflict.exception.diagnostic
            self.assertEqual((conflict.exception.status_name, diag["stage"], diag["byte"]),
                             ("corrupt", "carrier", len(high)))

    def test_channel_mask_and_rem_row_order_are_separate(self):
        from fixtures import dts_ace_rem as rem
        self.require_channel_mask()
        unit = rem.sync()
        with self.reader(ace_channel_mask=0x3F) as strict:
            with self.assertRaises(ooa.Error) as missing:
                strict.push(unit)
            self.assertEqual((missing.exception.status_name, missing.exception.diagnostic["stage"]),
                             ("unsupported", "binding"))
        with self.reader(ace_channel_mask=0x1A7, uhd_bed_order="mask") as wrong:
            with self.assertRaises(ooa.Error) as conflict:
                wrong.push(unit)
            self.assertEqual((conflict.exception.status_name, conflict.exception.diagnostic["stage"]),
                             ("corrupt", "carrier"))
        roles = tuple(map(ooa.ROLES.index, rem.FRONTS_SPLIT))
        with self.reader(ace_channel_mask=0x3F, uhd_bed_order="mask", ace_source_order=roles) as reader:
            frame, = reader.decode([unit])
            with frame:
                bed, = frame.copy().elements
                self.assertEqual(len(bed.layout_mixes), 1)

    def test_partial_pcm_and_verified_source_permutation(self):
        units = (ace.surround(4, False), ace.surround(4, True))
        # The fixture encodes LFE and centre first, then four pairs in
        # reverse declaration order, with left before right in each pair.
        names = ("centre", "front_left", "front_right", "surround_left", "surround_right", "lfe",
                 "top_front_left", "top_front_right", "top_rear_left", "top_rear_right")
        declared = tuple(map(ooa.ROLES.index, names))
        order = tuple(declared[i] for i in (5, 0, 8, 9, 6, 7, 3, 4, 1, 2))
        with self.reader() as reader, self.reader(ace_source_order=iter(order)) as mapped:
            bare = list(reader.decode(units))
            bound = list(mapped.decode([b"".join(units)]))
        self.assertEqual((len(bare), len(bound)), (2, 2))
        for raw, full in zip(bare, bound):
            with raw, full:
                partial, external = raw.ace_info(), full.ace_info()
                self.assertEqual((raw.info().scene_bound, full.info().scene_bound), (0, 1))
                self.assertEqual((partial.binding, partial.channel_count, partial.coded_known_mask), ("partial", 10, 3))
                self.assertEqual(partial.coded_roles, order[:2] + (None,) * 8)
                self.assertEqual(tuple(s.name for s in partial.declared), names)
                self.assertIsNone(partial.declared[5].position)
                self.assertEqual(partial.declared[6].position, (45, 45, 1))
                self.assertEqual((external.binding, external.coded_roles, external.declared),
                                 ("external", order, partial.declared))
                pcm, scene = raw.copy(), full.copy()
                self.assertEqual((pcm.elements, pcm.signal_ids), ((), tuple(range(1, 11))))
                self.assertTrue(pcm.binding_unresolved)
                borrowed = ooa.scene.copy_frame(self.library, raw.handle())
                self.assertEqual(borrowed, pcm)
                with self.assertRaises(ooa.Error) as unbound:
                    ooa.render.create_native(self.library, borrowed)
                self.assertEqual(unbound.exception.status_name, "binding_unresolved")
                bed, = scene.elements
                self.assertEqual((bed.speakers, bed.signal_ids), (external.declared, scene.signal_ids))
                self.assertEqual(scene.planes, tuple(pcm.planes[order.index(role)] for role in declared))
                if self.library.capabilities()["scene_render"]:
                    for source, resolved in ((raw, full), (pcm, scene)):
                        with self.library.renderer("5.1.4", sample_rate=48000) as renderer:
                            with self.assertRaises(ooa.Error) as missing:
                                renderer.process(source)
                            self.assertEqual(missing.exception.status_name, "binding_unresolved")
                            if source is raw:
                                diagnostic = missing.exception.diagnostic
                                self.assertEqual((diagnostic["stage"], diagnostic["sample"]),
                                                 ("binding", pcm.start_sample))
                            expected = tuple(pcm.planes[order.index(s.role)] for s in renderer.speakers)
                            self.assertEqual(renderer.process(resolved).planes, expected)
        # A complete set of roles can still contradict the coded pair direction.
        with self.reader(ace_source_order=order[:-2] + order[-2:][::-1]) as wrong:
            with self.assertRaises(ooa.Error) as mismatch:
                wrong.push(units[0])
            self.assertEqual((mismatch.exception.status_name, mismatch.exception.diagnostic["stage"]),
                             ("binding_unresolved", "binding"))

    def test_ace_clock_follows_pcm_through_clone_and_drain(self):
        from ooa import dts
        if self.library.abi < (1, 122) or not hasattr(dts, "DtsUhdClock"):
            self.skipTest("DTS-UHD clocks require ABI 1.122 and matching bindings")
        for rate in (44100, 48000):
            frames = (ace.frame(ace.spectral(True, False), True, rate=rate, time_code=0),
                      ace.frame(ace.spectral(True, True), True, sync=False),
                      ace.frame(ace.spectral(True, False), True, rate=rate, time_code=(1 << 36) - 1))
            clocks = [dts.DtsUhdClock(rate, ace.N, True, 0), dts.DtsUhdClock(rate, ace.N, False, None),
                      dts.DtsUhdClock(rate, ace.N, True, (1 << 36) - 1)]
            stream = b"".join(frames)
            self.assertEqual(self.library.dts_uhd_find_sync(stream).uhd_clock, clocks[0])
            recovered = self.library.dts_uhd_find_sync(stream, expected_offset=len(frames[0]))
            self.assertEqual((recovered.offset, recovered.uhd_clock), (len(stream) - len(frames[2]), clocks[2]))
            with self.reader(start_sample=-87) as reader:
                self.assertEqual(reader.push(frames[0]), (len(frames[0]), None))
                with reader.clone(17) as second:
                    for branch in (second, reader):
                        observed = []
                        for block in branch.decode(frames[1:]):
                            with block:
                                observed.append((block.info().start_sample, block.dts_info().uhd_clock))
                        self.assertEqual(observed, [(i * ace.N - 87, clock) for i, clock in enumerate(clocks)])

    def test_ace_sync_loss_with_pending_lookahead(self):
        require_uhd_boundary(self.library)
        first = ace.frame(ace.spectral(True, False), True)
        pending = ace.frame(ace.spectral(True, False, pair=1), True, padding=3)
        sync = ace.frame(ace.spectral(True, False), True, rate=44100)
        prediction = ace.frame(ace.spectral(True, True), True, sync=False)
        # The pending 48 kHz AU counts the first three bytes of the 44.1 kHz
        # sync as its own padding. The next probe detects the loss.
        wire = first + pending[:-3] + sync + prediction
        origin, start = (1 << 36) + 7, -100
        with self.reader(epoch=5, source_byte_offset=origin, start_sample=start) as reader:
            used, emitted = reader.push(wire)
            self.assertEqual(used, len(first) + len(pending))
            with emitted:
                base = emitted.info().source_byte_offset + emitted.dts_info().access_unit_bytes
            with reader.clone(7) as branch:
                with self.assertRaises(ooa.Error) as failure:
                    branch.push(wire[used:])
                diag = failure.exception.diagnostic
                self.assertEqual((diag["stage"], diag["epoch"], diag["access_unit"], diag["sample"], diag["byte"]),
                                 ("framing", 7, 2, start + 2 * ace.N, origin + used))
                # The error in the clone leaves the original lookahead intact.
                with reader.finish() as last:
                    self.assertEqual((last.info().sample_rate, last.info().source_byte_offset), (48000, base))
                self.assertIs(reader.finish(), ooa.END)

                window = wire[base - origin:]
                self.assertEqual(self.library.dts_uhd_find_sync(window).offset, 0)
                found = self.library.dts_uhd_find_sync(window, expected_offset=diag["byte"] - base, at_end=True)
                self.assertEqual((found.status, found.offset, found.sample_rate), (ooa.OK, len(pending) - 3, 44100))
                branch.reset(epoch=8, start_sample=-123, source_byte_offset=base + found.offset)
                split = found.offset + found.frame_bytes
                self.assertEqual(branch.push(window[found.offset:split]), (len(sync), None))
                a, b = branch.decode([window[split:]])
                with a, b:
                    one, two = a.info(), b.info()
                    self.assertEqual((one.source_byte_offset, one.access_unit), (origin + used - 3, 0))
                    self.assertEqual((one.sample_rate, two.sample_rate), (44100, 44100))
                    self.assertEqual((one.start_sample, two.start_sample, two.epoch), (-123, -123 + ace.N, 8))
                    pcm = concatenate((a.copy(), b.copy()))
                for channel, values in enumerate(ace.expected(True, 2)):
                    ace.compare(pcm[channel], values, channel)

    def test_clone_pending_au_and_preroll_at_new_origin(self):
        if not self.library.can_clone_dts_native_ace():
            self.skipTest("this ACE reader cannot be cloned")
        start = ace.frame(ace.spectral(False, False) + bytes(40) + b"\x01", False)
        following = ace.frame(ace.spectral(False, True), False, sync=False)
        with self.reader() as reader:
            self.assertEqual(reader.push(start + following[:3]), (len(start) + 3, None))
            with reader.clone(7) as branch:
                reader.reset(epoch=8, start_sample=-123, source_byte_offset=999)
                reader.preroll(start)
                target, = reader.decode([following])
                first, second = branch.decode([following[3:]])
        with first, second, target:
            meta = first.ace_info()
            self.assertEqual((meta.streams_with_spare_bytes, meta.nonzero_spare_streams), (1, 1))
            self.assertGreater(meta.max_spare_bits, 32)
            self.assertEqual(second.ace_info().streams_with_spare_bytes, 0)
            self.assertEqual(first.info().epoch, 7)
            self.assertEqual(second.info().source_byte_offset, len(start))
            self.assertEqual(target.ace_info(), second.ace_info())
            self.assertEqual(target.copy(), replace(second.copy(), epoch=8, start_sample=-123))
            self.assertEqual((target.info().access_unit, target.info().source_byte_offset), (0, 999))


class DtsReaderTests(unittest.TestCase):
    """Synthetic fixed heights, DTS-HD scenes and DTS-UHD point sources and sound fields."""

    # ACN destination per original waveform. The custom matrix mixes both inputs.
    hoa_acns = {"hoa": (0, 1, 2, 3), "hoa-order2": tuple(range(9)), "hoa-matrix": (),
                "hoa-b-horizontal": (0, 3, 1), "hoa-b": (0, 3, 1, 2),
                "hoa-2h0v": (0, 1, 3, 4, 8), "hoa-2h1p": (0, 1, 2, 3, 4, 8),
                "hoa-2h1v": (0, 1, 2, 3, 4, 5, 7, 8)}
    spread_angles = ((0, 0), (18, 24), (18, 24), (90, 60), (360, 180), (0, 0))
    radius_pairs = ((0, 0), (0.5, 0.5), (0.5, 0.5), (1, 1), (2, 2), (0.5, 2), (5, 1), (1, 1))

    @classmethod
    def setUpClass(cls):
        if dts_fixture is None:
            raise unittest.SkipTest("DTS inputs need --dts-fixture")
        cls.library = ooa.Library(library_path)
        cls.features = cls.library.capabilities()
        cls.native_core = cls.library.can_decode_dts_native_core()
        cls.native_vq = cls.library.can_decode_dts_native_vq()
        cls.native_express = cls.library.can_decode_dts_native_express()
        cls.native_xll = cls.library.abi >= (1, 25) and cls.library.can_decode_dts_native_xll()
        with tempfile.TemporaryDirectory() as directory:
            run_native([dts_fixture, directory], check=True)
            if cls.native_vq:
                cls.adpcm = (Path(directory) / "adpcm.dts").read_bytes()
            if cls.library.can_decode_dts_native_x96():
                cls.x96 = (Path(directory) / "x96.dts").read_bytes()
            if cls.library.can_decode_dts_native_xch():
                cls.xch = (Path(directory) / "xch.dts").read_bytes()
            if cls.library.can_decode_dts_native_hra():
                cls.hra = (Path(directory) / "hra.dts").read_bytes()
                if cls.library.abi >= (1, 47):
                    cls.xxch = hd(Path(directory) / "xxch-5.dts", repeat=3).samples[:8]
            if cls.native_express:
                cls.express = (Path(directory) / "express.dts").read_bytes()
            if cls.native_xll:
                cls.xll = {name: (Path(directory) / f"xll-{name}.dts").read_bytes()
                           for name in ("stereo", "96", "delay", "switch", "residual")}
            if (cls.native_core or cls.native_express or cls.native_xll or
                    (cls.features["dts_decode"] and cls.library.abi >= (1, 12))):
                cls.core = (Path(directory) / "core-varying.dts").read_bytes()
            if cls.native_core and cls.library.abi >= (1, 41):
                cls.dual = (Path(directory) / "core-dual.dts").read_bytes()
            if cls.native_core and cls.library.abi >= (1, 45):
                cls.ma_stereo = hd(Path(directory) / "ma-stereo.dts").samples
            if cls.native_core and cls.library.abi >= (1, 50):
                cls.ma_88200 = hd(Path(directory) / "ma-88200.dts").samples
            if cls.native_core and cls.library.abi >= (1, 96):
                cls.ma_192000 = (Path(directory) / "ma-192000.dts").read_bytes()
            if cls.native_core and cls.library.abi >= (1, 46):
                cls.spans = {n: hd(Path(directory) / f"core-span-{512 * n}.dts").samples for n in (2, 4, 8)}
            if cls.native_core and cls.library.abi >= (1, 48):
                cls.d4_units = hd(Path(directory) / "d4-history.dts").samples
                cls.lcr_units = hd(Path(directory) / "d0-lcr.dts").samples
                cls.d1_units = hd(Path(directory) / "d1.dts").samples + hd(Path(directory) / "d1-position.dts").samples
            if cls.native_core or cls.features["dts_fixed_heights"]:
                cls.raw = (Path(directory) / "fixed.dts").read_bytes()
                cls.residual = (Path(directory) / "residual.dts").read_bytes()
                cls.size = len(cls.raw) // 3
            if cls.library.can_decode_dts_mode1():
                cls.mode1 = {d: (Path(directory) / f"d{d}.dts").read_bytes() for d in (3, 1, 0)}
            if cls.library.can_decode_dts_hd_objects():
                cls.hd_51 = (Path(directory) / "d0-51.dts").read_bytes()
                cls.hd_position = (Path(directory) / "d1-position.dts").read_bytes()
            if cls.native_core or cls.library.can_decode_dts_hd_expanded_sources():
                cls.hd_lcr = (Path(directory) / "d0-lcr.dts").read_bytes()
                cls.hd_mixed = (Path(directory) / "d4-mixed.dts").read_bytes()
                if cls.library.abi >= (1, 16):
                    cls.hd_history = (Path(directory) / "d4-history.dts").read_bytes()
            if cls.features["dts_uhd_objects"]:
                cls.objects = (Path(directory) / "objects.dtsuhd").read_bytes()
                cls.fourfold = {(rate, 2048): (Path(directory) / f"objects-{rate}.dtsuhd").read_bytes()
                                for rate in (128000, 176400, 192000)}
                cls.fourfold[192000, 16384] = (Path(directory) / "objects-192000-long.dtsuhd").read_bytes()
                cls.smooth = (Path(directory) / "smooth.dtsuhd").read_bytes()
                cls.multipoint = (Path(directory) / "multipoint.dtsuhd").read_bytes()
                cls.groups = (Path(directory) / "groups.dtsuhd").read_bytes()
                cls.point_activity = (Path(directory) / "point-activity.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 26):
                    cls.ambiguous = (Path(directory) / "index-ambiguous.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 27):
                    cls.scales = (Path(directory) / "scales.dtsuhd").read_bytes()
                    cls.smooth_scales = (Path(directory) / "scales-smooth.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 28):
                    cls.presentations = (Path(directory) / "presentations.dtsuhd").read_bytes()
                    cls.presentation_scales = (Path(directory) / "presentation-scales.dtsuhd").read_bytes()
                    cls.late = (Path(directory) / "late.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 29):
                    cls.new_points = {name: (Path(directory) / f"new-points-{name}.dtsuhd").read_bytes()
                                      for name in ("defaults", "start")}
                if cls.library.abi >= (1, 30):
                    cls.hoa = {name: (Path(directory) / f"{name}.dtsuhd").read_bytes() for name in cls.hoa_acns}
                    cls.hoa_mixed = (Path(directory) / "hoa-mixed.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 31):
                    cls.uhd_beds = {name: (Path(directory) / f"{name}.dtsuhd").read_bytes() for name in
                                    ("bed-10", "bed-20", "bed", "bed-71", "bed-mixed", "bed-rem", "hoa-rem")}
                if cls.library.abi >= (1, 32):
                    for name in ("bed-smooth", "hoa-smooth"):
                        cls.uhd_beds[name] = (Path(directory) / f"{name}.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 33):
                    cls.point_rem = (Path(directory) / "point-rem.dtsuhd").read_bytes()
                    cls.multipoint_rem = (Path(directory) / "multipoint-rem.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 34):
                    cls.enhanced = {name: (Path(directory) / f"enhanced-{name}.dtsuhd").read_bytes()
                                    for name in ("snap", "multi", "width", "arc", "rem")}
                if cls.library.abi >= (1, 35):
                    cls.geometry = {name: (Path(directory) / f"geometry-{name}.dtsuhd").read_bytes()
                                    for name in ("screen", "radial")}
                if cls.library.abi >= (1, 36):
                    cls.interaction = (Path(directory) / "interaction.dtsuhd").read_bytes()
                    cls.loudness = (Path(directory) / "loudness.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 37):
                    cls.static_metadata = (Path(directory) / "static.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 38):
                    cls.playback = (Path(directory) / "playback.dtsuhd").read_bytes()
                    cls.instant = (Path(directory) / "playback-instant.dtsuhd").read_bytes()
                    cls.dependent = (Path(directory) / "playback-aps.dtsuhd").read_bytes()
                if cls.library.abi >= (1, 39):
                    cls.uhd_pbr = {rate: tuple((Path(directory) / f"{prefix}-pbr{suffix}.dtsuhd").read_bytes()
                                               for suffix in ("", "-reference"))
                                   for rate, prefix in ((48000, "objects"), (192000, "objects-192000"))}

    def require(self, feature, *, minor=8):
        if not self.features[feature] or self.library.abi[1] < minor:
            self.skipTest(f"requires {feature} and ABI 1.{minor} or later")

    def test_stream_and_packets_preserve_frame_identity_and_pcm(self):
        self.require("dts_fixed_heights")
        epoch, start, base = (1 << 64) - 1, -512, (1 << 33) + 7
        with self.library.dts_reader(epoch=epoch, start_sample=start, source_byte_offset=base) as reader:
            self.assertEqual(reader.push(self.raw[:7]), (7, None))
            frames = list(reader.decode([self.raw[7:]]))
            self.assertIs(reader.finish(), ooa.END)
            reader.reset()
            self.assertEqual(reader.epoch, 0)
            chunks = (memoryview(self.raw)[i:i + 31] for i in range(0, len(self.raw), 31))
            replay = list(reader.decode(chunks))
        reader.close()
        with self.assertRaises(ooa.ClosedError):
            reader.finish()
        with self.library.dts_reader(input_mode="access_unit", epoch=epoch, start_sample=start,
                                     source_byte_offset=base) as packets:
            by_au = list(packets.decode(self.raw[i:i + self.size] for i in range(0, len(self.raw), self.size)))
        self.assertEqual((len(frames), len(replay), len(by_au)), (3, 3, 3))
        for index, (frame, repeated, packet) in enumerate(zip(frames, replay, by_au)):
            with frame, repeated, packet:
                info = frame.info()
                self.assertTrue(info.source_known)
                self.assertEqual((info.epoch, info.start_sample, info.sample_count, info.sample_rate),
                                 (epoch, start + index * 512, 512, 48000))
                self.assertEqual((info.access_unit, info.source_byte_offset), (index, base + index * self.size))
                meta, scene = frame.dts_info(), frame.copy()
                self.assertEqual(packet.dts_info(), meta)
                self.assertEqual(packet.copy(), scene)
                self.assertEqual(repeated.copy(), replace(scene, epoch=0, start_sample=index * 512))
                self.assertEqual(repeated.info().source_byte_offset, index * self.size)
            with self.assertRaises(ooa.ClosedError):
                frame.dts_info()
            self.assertEqual(meta, ooa.dts.DtsInfo("hd_ma_x", False, True, self.size))
            bed, = scene.elements
            self.assertEqual((bed.kind, bed.signal_ids), ("direct_speakers", scene.signal_ids))
            self.assertEqual(scene.signal_ids, tuple(s.role + 1 for s in bed.speakers))
            self.assertEqual([s.name for s in bed.speakers],
                             ["front_left", "front_right", "centre", "lfe", "side_left", "side_right",
                              "rear_left", "rear_right", "top_front_left", "top_front_right",
                              "top_rear_left", "top_rear_right"])
            for channel in range(8, 12):
                self.assertEqual(scene.planes[channel], self.coded_plane(channel))

    @staticmethod
    def coded_plane(channel):
        # The signed 24-bit ramp encoded by fixtures/dts_audio.hpp.
        return array.array("f", ((-1 if i % 2 else 1) * ((channel + 1) * 1301 + i) / (1 << 23) for i in range(512)))

    def test_compatibility_bed_and_scene_rendering(self):
        self.require("dts_fixed_heights")
        for presentation, target, heights in (("auto", "7.1.4", True), ("compatibility_bed", "7.1", False)):
            with self.subTest(presentation=presentation), self.library.dts_reader(
                    input_mode="access_unit", presentation=presentation) as reader:
                used, frame = reader.push(bytearray(self.raw[:self.size]))
                self.assertEqual(used, self.size)
                self.assertIs(reader.finish(), ooa.END)
                with frame:
                    self.assertEqual(frame.dts_info(), ooa.dts.DtsInfo("hd_ma_x", False, heights, self.size))
                    scene = frame.copy()
                    if not heights:
                        self.assertEqual(scene.planes, tuple(self.coded_plane(c) for c in (1, 2, 0, 3, 4, 5, 6, 7)))
                    if self.features["scene_render"]:
                        with self.library.renderer(target, sample_rate=scene.sample_rate) as renderer:
                            block = renderer.process(frame)
                            self.assertEqual(block.planes, scene.planes)

    def test_cold_and_warm_xll_residual(self):
        self.require("dts_fixed_heights")
        # The first XLL set adds a signed 24-bit ramp to the Core centre.
        # Decode just the Core bytes to isolate the synthesis filter history.
        core, _ = dts_embedded.split(self.residual)
        with self.library.dts_reader(input_mode="access_unit") as reader:
            bases = self.collect_dts(reader.decode([core, core]))
        self.assertNotEqual(bases[0][2].planes[2], bases[1][2].planes[2])
        for presentation, heights in (("auto", True), ("compatibility_bed", False)):
            with self.subTest(presentation=presentation), self.library.dts_reader(
                    input_mode="access_unit", presentation=presentation) as reader:
                actual = self.collect_dts(reader.decode([self.residual, self.residual]))
                self.assertEqual(len(actual), 2)
                for (_, meta, scene), (_, _, base) in zip(actual, bases):
                    self.assertEqual(meta, ooa.dts.DtsInfo("hd_ma_x", False, heights, len(self.residual)))
                    centre = array.array("f", (a + b for a, b in zip(base.planes[2], self.coded_plane(0))))
                    self.assertEqual(scene.planes[2], centre)
                    expected = tuple(self.coded_plane(c) for c in range(8, 12)) if heights else ()
                    self.assertEqual(scene.planes[8:], expected)

    def test_buffered_xll_respects_selected_presentation(self):
        self.require("dts_decode")
        units = self.d1_units[:2] * 2
        packets = dts_embedded.aligned_units(units, 1, buffered=True)
        for mode in ("auto", "compatibility_bed", "hd_mode1_v1", "hd_objects_v1"):
            with self.subTest(mode=mode), self.library.dts_reader(
                    presentation=mode, input_mode="access_unit") as reader:
                expected = self.collect_dts(reader.decode(units))
                reader.reset(epoch=0)
                if mode in ("auto", "compatibility_bed"):
                    _, first = reader.push(packets[0])
                    with first:
                        self.assertTrue(first.dts_info().compatibility_fallback)
                        self.assertEqual((first.dts_info().profile, first.info().signal_count), ("core", 6))
                    with self.assertRaises(ooa.Error) as incomplete:
                        reader.finish()
                    self.assertEqual(incomplete.exception.status_name, "truncated")
                else:
                    with self.assertRaises(ooa.Error) as missing:
                        reader.push(packets[0])
                    self.assertEqual((missing.exception.status_name, missing.exception.diagnostic["stage"]),
                                     ("unsupported", "reconstruction"))
                reader.reset(epoch=7, start_sample=512, source_byte_offset=len(packets[0]))
                reader.preroll(packets[0])
                with reader.clone(0) as branch:
                    reader.close()
                    actual = self.collect_dts(branch.decode(packets[1:]))
                self.assertEqual(len(actual), len(packets) - 1)
                position = len(packets[0])
                for (offset, meta, scene), (_, original, reference), packet in zip(actual, expected[1:], packets[1:]):
                    self.assertEqual(offset, position)
                    position += len(packet)
                    self.assertEqual((meta.profile, meta.compatibility_fallback), (original.profile, False))
                    self.assertEqual((meta.exss_core_aus, meta.access_unit_bytes), (1, len(packet)))
                    self.assertEqual(scene, reference)

    def test_preroll_recovers_residual_at_selected_origin(self):
        self.require("dts_fixed_heights", minor=12)
        fixed = self.raw[:self.size]
        for presentation, channels in (("auto", 12), ("compatibility_bed", 8)):
            with self.library.dts_reader(input_mode="access_unit", presentation=presentation) as sequential:
                first, second = sequential.decode([fixed, self.residual])
                with first, second:
                    expected = second.copy()
            for mode, prior in (("access_unit", self.residual), ("byte_stream", fixed)):
                with self.subTest(presentation=presentation, mode=mode), self.library.dts_reader(
                        input_mode=mode, presentation=presentation, epoch=6, start_sample=-128,
                        source_byte_offset=(1 << 34) + 7) as reader:
                    history = bytearray(prior)
                    self.assertIsNone(reader.preroll(history))
                    history[:] = bytes(len(history))
                    frame, = reader.decode([self.residual])
                    with frame:
                        info = frame.info()
                        self.assertEqual((info.epoch, info.start_sample, info.access_unit, info.source_byte_offset),
                                         (6, -128, 0, (1 << 34) + 7))
                        self.assertEqual(frame.dts_info(), ooa.dts.DtsInfo(
                            "hd_ma_x", False, channels == 12, len(self.residual)))
                        scene = frame.copy()
                        self.assertEqual(len(scene.signal_ids), channels)
                        self.assertEqual(scene.planes, expected.planes)

    def test_repeated_preroll_matches_continuous_core_decoding(self):
        self.require("dts_decode", minor=12)
        first, second, target = (memoryview(self.core)[i:i + 192] for i in range(0, len(self.core), 192))
        with self.library.dts_reader() as reader:
            a, b, c = reader.decode([self.core])
            with a, b, c:
                expected = c.copy().planes
            reader.reset(epoch=7, start_sample=1024, source_byte_offset=384)
            reader.preroll(first)
            reader.preroll(second)
            self.assertEqual(reader.push(target[:3]), (3, None))
            with self.assertRaises(ooa.Error) as late:
                reader.preroll(first)
            self.assertEqual(late.exception.status_name, "invalid_state")
            frame, = reader.decode([target[3:]])
            with frame:
                info = frame.info()
                self.assertEqual((info.epoch, info.start_sample, info.access_unit, info.source_byte_offset),
                                 (7, 1024, 0, 384))
                self.assertEqual(frame.copy().planes, expected)
            with self.assertRaises(ooa.Error) as ended:
                reader.preroll(first)
            self.assertEqual(ended.exception.status_name, "invalid_state")
            reader.reset()
            cold, = reader.decode([target])
            with cold:
                self.assertNotEqual(cold.copy().planes, expected)

    def test_preroll_framing_errors_have_no_output_position(self):
        self.require("dts_decode", minor=12)
        self.check_preroll_framing(self.core[:192], "auto")

    def test_uhd_preroll_framing_errors_have_no_output_position(self):
        self.require("dts_uhd_objects", minor=39)
        self.check_preroll_framing(self.objects[:len(self.objects) // 2], "uhd_objects")

    def check_preroll_framing(self, unit, presentation):
        with self.library.dts_reader(presentation=presentation) as reader:
            for data, status in ((unit[:-1], "truncated"), (unit * 2, "corrupt")):
                reader.reset(epoch=9, start_sample=150, source_byte_offset=90)
                with self.assertRaises(ooa.Error) as failed:
                    reader.preroll(data)
                self.assertEqual(failed.exception.status_name, status)
                d = failed.exception.diagnostic
                self.assertEqual((d["stage"], d["epoch"]), ("framing", 9))
                self.assertEqual((d["byte"], d["sample"], d["access_unit"]), (None, None, None))
                with self.assertRaises(ooa.Error) as locked:
                    reader.push(unit)
                self.assertEqual(locked.exception.status_name, "invalid_state")
                self.assertEqual(reader.diagnostic(), d)
            reader.reset()
            reader.preroll(unit)

    def test_uhd_preroll_at_a_new_origin(self):
        self.require("dts_uhd_objects", minor=12)
        size = len(self.objects) // 2
        with self.library.dts_reader(presentation="uhd_objects") as reader, reader.clone(4) as branch:
            if self.library.abi < (1, 39):
                with self.assertRaises(ooa.Error) as rejected:
                    branch.preroll(self.objects[:size])
                self.assertEqual(rejected.exception.status_name, "unsupported")
                with next(branch.decode([self.objects])) as frame:
                    self.assertEqual((frame.info().epoch, frame.info().access_unit), (4, 0))
                return
            reader.reset(epoch=4, start_sample=-1024)
            expected = self.collect_dts(reader.decode([self.objects]))[1]
            branch.preroll(self.objects[:size])
            self.assertEqual(branch.push(self.objects[size:size + 2]), (2, None))
            with self.assertRaises(ooa.Error) as late:
                branch.preroll(self.objects[:size])
            self.assertEqual(late.exception.status_name, "invalid_state")
            frame, = branch.decode([self.objects[size + 2:]])
            with frame:
                self.assertEqual((frame.info().access_unit, frame.info().source_byte_offset), (0, 0))
                self.assertEqual((frame.dts_info(), frame.copy()), expected[1:])

    def test_uhd_preroll_pbr_and_predictors(self):
        self.require("dts_uhd_objects", minor=39)
        for stream, _ in self.uhd_pbr.values():
            with self.library.dts_reader(presentation="uhd_objects") as reader:
                reference = self.collect_dts(reader.decode([stream]))
            units = [stream[pos:pos + info.access_unit_bytes] for pos, info, _ in reference]
            for n in (1, 2, 3, 5, 7):
                pos, _, scene = reference[n]
                with self.subTest(rate=scene.sample_rate, unit=n), self.library.dts_reader(
                        presentation="uhd_objects", input_mode="access_unit",
                        start_sample=scene.start_sample, source_byte_offset=pos) as reader:
                    for unit in units[:n]:
                        scratch = bytearray(unit)
                        reader.preroll(scratch)
                        scratch[:] = bytes(len(unit))
                    self.assertEqual(self.collect_dts(reader.decode(units[n:])), reference[n:])

    def test_truncated_stream_and_reset(self):
        self.require("dts_fixed_heights")
        with self.library.dts_reader(epoch=4, start_sample=-256, source_byte_offset=97) as reader:
            frames = reader.decode([self.raw[:2 * self.size - 1]])
            with next(frames) as first:
                self.assertEqual(first.info().start_sample, -256)
            with self.assertRaises(ooa.Error) as failed:
                next(frames)
            self.assertEqual(failed.exception.status_name, "truncated")
            diagnostic = failed.exception.diagnostic
            self.assertEqual((diagnostic["stage"], diagnostic["epoch"]), ("framing", 4))
            # The second AU's truncated extension follows its 192-byte Core.
            self.assertEqual((diagnostic["byte"], diagnostic["access_unit"], diagnostic["sample"]),
                             (97 + self.size + 192, 1, 256))
            with self.assertRaises(ooa.Error) as invalid:
                reader.push(self.raw)
            self.assertEqual(invalid.exception.status_name, "invalid_state")
            self.assertIsNone(invalid.exception.diagnostic)
            self.assertEqual(reader.diagnostic(), diagnostic)
            reader.reset(epoch=8, start_sample=100, source_byte_offset=17)
            frame, = reader.decode([self.raw[:self.size]])
            with frame:
                info = frame.info()
                self.assertEqual((info.epoch, info.start_sample, info.source_byte_offset), (8, 100, 17))

    def assert_hd_points(self, scene, au, ids, bits, directions):
        self.assertEqual([(e.id, e.kind, e.signal_ids) for e in scene.elements[1:]],
                         [(256 + i, "object", (256 + i,)) for i in ids])
        scale = 1 << (bits - 1)
        for i in ids:
            expected = array.array("f", ((-1 if t & (1 << i) else 1) *
                                         ((i + 1) * 701 + t + 187 * au) / scale for t in range(512)))
            self.assertEqual(scene.plane(256 + i), expected)
        for i, angles in enumerate(directions):
            point, = (u for u in scene.updates if u.element_id == 256 + i)
            self.assertEqual((point.kind, point.begin_sample, point.end_sample),
                             ("physical_linear", 512 * au, 512 * au))
            az, el = map(math.radians, angles)
            direction = math.sin(az) * math.cos(el), math.cos(az) * math.cos(el), math.sin(el)
            for actual, component in zip(point.first.position, direction):
                self.assertAlmostEqual(actual, component)

    def test_hd_mode1_binds_each_waveform_to_its_own_point(self):
        if not self.library.can_decode_dts_mode1():
            self.skipTest("requires DTS-HD mode 1")
        for d, raw in self.mode1.items():
            with self.library.dts_reader(presentation="hd_mode1_v1") as reader:
                chunks = (raw[i:i + 137] for i in range(0, len(raw), 137))
                first, second = reader.decode(chunks)
            ids = tuple(range(d + 1))
            offset = 0
            for au, frame in enumerate((first, second)):
                with self.subTest(variant=d, au=au), frame:
                    info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    self.assertEqual((info.access_unit, info.source_byte_offset, info.intent),
                                     (au, offset, ooa.INTENTS["scene"]))
                    self.assertEqual((scene.start_sample, scene.sample_count, scene.sample_rate),
                                     (512 * au, 512, 48000))
                    self.assertEqual(meta.profile, "hd_ma" if d == 3 else "hd_ma_x_imax")
                    self.assertEqual((meta.available_ids, meta.active_ids), (ids, ids))
                    self.assertEqual(meta.hd_fold, "explicit" if self.library.abi >= (1, 14) else None)
                    self.assertEqual((meta.hd_declarations, meta.hd_position_ids),
                                     (len(ids), ()) if self.library.abi >= (1, 15) else (None, None))
                    self.assertTrue(meta.standard_heights)
                    self.assertFalse(meta.compatibility_fallback)
                    offset += meta.access_unit_bytes
                    bed = scene.elements[0]
                    self.assertEqual((bed.id, bed.kind, len(bed.speakers)), (1, "direct_speakers", 12))
                    self.assertEqual(bed.signal_ids, tuple(s.role + 1 for s in bed.speakers))
                    self.assert_hd_points(scene, au, ids, 20 if d == 1 else 24, [(-110, 0) if au else (0, 25.5)])
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)
                        if self.features["scene_render"]:
                            with self.library.renderer("7.1.4", sample_rate=48000) as renderer:
                                output = renderer.process(frame)
                                renderer.reset(0)
                                self.assertEqual(renderer.process(rebuilt), output)
                                self.assertNotEqual(output.planes, tuple(scene.plane(i) for i in bed.signal_ids))
            self.assertEqual(offset, len(raw))

    def test_hd_objects_reports_bed_and_fold_per_au(self):
        if not self.library.can_decode_dts_hd_objects():
            self.skipTest("requires DTS-HD objects")
        for raw, channels, fold, bits, positions in (
                (self.mode1[0], 12, "explicit", 24, ([(0, 25.5)], [(-110, 0)])),
                (self.hd_51, 6, "explicit", 24, ([(0, 25.5)], [(-30, 0)])),
                (self.hd_position, 12, "position", 20, ([(-34.5, 12), (34.5, 12)], [(-30, 0), (30, 0)]))):
            with self.library.dts_reader(presentation="hd_objects_v1") as reader:
                frames = reader.decode([raw])
                first = next(frames)
                with reader.clone(0) as branch:
                    second, = frames
                    restored, = branch.decode([])
                    with restored:
                        self.assertEqual(restored.dts_info(), second.dts_info())
                        self.assertEqual(restored.copy(), second.copy())
            for au, frame in enumerate((first, second)):
                with self.subTest(channels=channels, fold=fold, au=au), frame:
                    meta, scene = frame.dts_info(), frame.copy()
                    ids = tuple(range(len(positions[au])))
                    self.assertEqual((meta.available_ids, meta.active_ids, meta.hd_fold), (ids, ids, fold))
                    if self.library.abi >= (1, 15):
                        self.assertEqual(meta.hd_declarations, len(ids))
                        self.assertEqual(meta.hd_position_ids, ids if fold == "position" else ())
                    self.assertEqual((scene.start_sample, scene.sample_count, scene.sample_rate),
                                     (512 * au, 512, 48000))
                    self.assertEqual(meta.standard_heights, channels == 12)
                    bed = scene.elements[0]
                    self.assertEqual((bed.id, bed.kind, len(bed.speakers)), (1, "direct_speakers", channels))
                    if channels == 6:
                        self.assertEqual([s.name for s in bed.speakers], [
                            "front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"])
                    self.assert_hd_points(scene, au, ids, bits, positions[au])

    def assert_hd_expanded_sources(self, presentation):
        lcr = [(0, 0), (-30, 0), (30, 0)]
        mixed = ([(0, 25.5), (-34.5, 12), (-30, 0), (-145.5, 28.5), (34.5, 12)],
                 [(-110, 0), (-30, 0), (30, 0), (145.5, 27), (30, 0)])
        for raw, fold, declarations, positional, angles in (
                (self.hd_lcr, "components", 1, (), (lcr, lcr)),
                (self.hd_mixed, "mixed", 5, (1, 4), mixed)):
            with self.library.dts_reader(presentation=presentation) as reader:
                first, second = reader.decode([raw])
            for au, frame in enumerate((first, second)):
                with self.subTest(fold=fold, au=au), frame:
                    meta, scene = frame.dts_info(), frame.copy()
                    ids = tuple(range(len(angles[au])))
                    self.assertEqual((meta.hd_fold, meta.hd_declarations, meta.hd_position_ids),
                                     (fold, declarations, positional))
                    self.assertEqual((meta.available_ids, meta.active_ids), (ids, ids))
                    self.assertEqual((meta.standard_heights, len(scene.elements[0].speakers)), (True, 12))
                    self.assert_hd_points(scene, au, ids, 24, angles[au])

    def test_hd_expanded_sources(self):
        if not self.library.can_decode_dts_hd_expanded_sources():
            self.skipTest("requires DTS-HD expanded sources")
        self.assert_hd_expanded_sources("hd_objects_v1")
        with patch.object(self.library, "abi", (1, 14)), self.library.dts_reader(
                presentation="hd_objects_v1") as old:
            self.assertFalse(self.library.can_decode_dts_hd_expanded_sources())
            with next(old.decode([self.hd_position])) as frame:
                self.assertEqual(frame.dts_info().hd_fold, "position")
            old.reset()
            with self.assertRaises(ooa.Error) as failure:
                next(old.decode([self.hd_lcr]))
            self.assertEqual(failure.exception.status_name, "unsupported")

    def test_hd_mixed_bed_adapts_from_native_and_owned_frames(self):
        self.require("scene_render", minor=22)
        if not (self.native_core or self.library.can_decode_dts_hd_expanded_sources()):
            self.skipTest("requires DTS-HD expanded sources")
        presentation = "native_hd_objects_v1" if self.native_core else "hd_objects_v1"
        with self.library.dts_reader(presentation=presentation) as reader, \
                self.library.renderer("5.1.2", sample_rate=48000, adapt_bed=True) as native, \
                self.library.renderer("5.1.2", sample_rate=48000, adapt_bed=True) as owned:
            first, second = reader.decode([self.hd_mixed])
            for frame in (first, second):
                with frame:
                    scene = frame.copy()
                    block = native.process(frame)
                self.assertEqual(owned.process(scene), block)
                self.assertEqual(block.planes[3], scene.planes[3])  # Only the LFE signal goes to LFE.
                self.assertEqual(len(block.planes), 8)
                self.assertTrue(all(any(p) for p in block.planes))

    @staticmethod
    def collect_dts(frames):
        result = []
        for frame in frames:
            with frame:
                result.append((frame.info().source_byte_offset, frame.dts_info(), frame.copy()))
        return result

    def check_d4_preroll(self, presentation):
        with self.library.dts_reader(presentation=presentation) as reader:
            reference = self.collect_dts(reader.decode([self.hd_history]))
        self.assertEqual(len(reference), 8)
        units = [self.hd_history[offset:offset + m.access_unit_bytes] for offset, m, _ in reference]
        with self.library.dts_reader(presentation=presentation, input_mode="access_unit",
                                     start_sample=1024, source_byte_offset=reference[2][0]) as reader:
            for unit in units[:2]:
                reader.preroll(unit)
            self.assertEqual(self.collect_dts(reader.decode(units[2:])), reference[2:])
        return reference

    def test_hd_history_flags_and_preroll(self):
        if self.library.abi < (1, 16) or not self.library.can_decode_dts_hd_expanded_sources():
            self.skipTest("requires ABI 1.16 DTS-HD expanded sources")
        reference = self.check_d4_preroll("hd_objects_v1")
        self.assertEqual([(m.hd_static_fields, m.hd_core_residual) for _, m, _ in reference[:3]],
                         [(True, False), (False, False), (True, True)])

    def test_native_core_and_xll_residual(self):
        if not self.native_core:
            self.skipTest("requires native DTS Core")
        core = self.check_d4_preroll("native_core_v1")
        xll = self.check_d4_preroll("native_xll_core_v1")
        coded = [self.coded_plane(c) for c in (1, 2, 0, 3, 4, 5, 6, 7)]
        for au, ((offset, base, pcm), (bed_offset, meta, bed)) in enumerate(zip(core, xll)):
            with self.subTest(au=au):
                self.assertEqual((offset, base.access_unit_bytes), (bed_offset, meta.access_unit_bytes))
                self.assertEqual((base.profile, meta.profile), ("core", "hd_ma"))
                self.assertEqual([s.name for s in pcm.elements[0].speakers],
                                 ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"])
                self.assertEqual([s.name for s in bed.elements[0].speakers],
                                 ["front_left", "front_right", "centre", "lfe", "side_left", "side_right",
                                  "rear_left", "rear_right"])
                expected = coded.copy()
                if au == 2:  # Only the centre in this AU carries a residual against the Core.
                    self.assertTrue(any(pcm.planes[2]))
                    expected[2] = array.array("f", (a + b for a, b in zip(coded[2], pcm.planes[2])))
                self.assertEqual(bed.planes, tuple(expected))

    def test_native_auto_beds_and_reset(self):
        if not self.library.capability_report().get("dts_native_auto"):
            self.skipTest("requires native automatic DTS channel decoding")
        cases = [("native_core_v1", self.core), ("native_xll_core_v1", self.hd_history),
                 ("native_xll_v1", self.xll["switch"]), ("native_es_v1", self.xch)]
        if self.library.can_decode_dts_native_x96():
            cases.append(("native_96_24_v1", self.x96))
        if self.library.can_decode_dts_native_hra():
            cases.append(("native_hra_v1", self.hra))
        if self.native_express:
            cases.append(("native_express_v1", self.express))
        selectors = ["native_auto_v1"]
        if self.features["dts_decode"]:
            selectors.extend(("auto", "compatibility_bed"))
        for selector in selectors:
            with self.library.dts_reader(presentation=selector) as reader:
                for mode, raw in cases:
                    with self.subTest(selector=selector, mode=mode), self.library.dts_reader(presentation=mode) as explicit:
                        expected = self.collect_dts(explicit.decode([raw]))
                        self.assertTrue(any(any(p) for _, _, scene in expected for p in scene.planes))
                        reader.reset(epoch=0)
                        chunks = (raw[i:i + 37] for i in range(0, len(raw), 37))
                        self.assertEqual(self.collect_dts(reader.decode(chunks)), expected)

    def test_native_auto_codec_change_requires_reset(self):
        if not self.library.capability_report().get("dts_native_auto"):
            self.skipTest("requires native automatic DTS channel decoding")
        core, xll = self.core[:192], self.xll["stereo"]
        with self.library.dts_reader(presentation="native_auto_v1", input_mode="access_unit") as reader:
            _, frame = reader.push(core)
            with frame:
                first = frame.copy()
            with self.assertRaises(ooa.Error) as changed:
                reader.push(xll)
            self.assertEqual(changed.exception.status_name, "unsupported")
            d = changed.exception.diagnostic
            self.assertEqual((d["access_unit"], d["byte"], d["sample"]), (1, len(core), first.sample_count))
            reader.reset()
            (_, meta, second), = self.collect_dts(reader.decode([xll]))
            self.assertEqual(meta.profile, "hd_ma")
            self.assertEqual((second.sample_rate, second.elements[0].speakers),
                             (first.sample_rate, first.elements[0].speakers))

    def test_native_auto_exss_preroll_and_clone(self):
        if not self.library.capability_report().get("dts_native_auto_clone"):
            self.skipTest("requires native automatic DTS snapshots")
        cores = self.core[:192], self.core[192:384]
        packets = [dts_embedded.packet(cores, order=order) for order in ((1, 0), (0, 1))]
        options = dict(input_mode="access_unit", exss_presentation=1)
        with self.library.dts_reader(presentation="native_core_v1", **options) as explicit:
            first, second = self.collect_dts(explicit.decode(packets))
        self.assertEqual(second[1].exss_asset, 1)
        with self.library.dts_reader(presentation="native_auto_v1", epoch=7, start_sample=first[2].sample_count,
                                     source_byte_offset=len(packets[0]), **options) as reader:
            reader.preroll(packets[0])
            with reader.clone(0) as branch:
                reader.close()
                self.assertEqual(self.collect_dts(branch.decode(packets[1:])), [second])

    def test_standalone_xll_pcm_and_transitions(self):
        if not self.native_xll:
            self.skipTest("requires standalone XLL")
        stereo = ["front_left", "front_right"]
        front = stereo + ["centre", "lfe"]
        layouts = {2: stereo, 6: front + ["surround_left", "surround_right"],
                   8: front + ["side_left", "side_right", "rear_left", "rear_right"]}
        # Signal order and signed ramps are defined by dts_xll_standalone.hpp.
        for name, rate, count, order, muted, faded in (
                ("stereo", 48000, 1, (0, 1), (), ()),
                ("96", 96000, 3, (0, 1), (), ()),
                ("delay", 48000, 3, (1, 2, 0, 5, 3, 4), (0,), ()),
                ("switch", 48000, 8, (1, 2, 0, 3, 6, 7, 4, 5), (1, 4, 5), (2, 6))):
            raw = self.xll[name]
            size = 512 * (rate // 48000)
            with self.subTest(name=name), self.library.dts_reader(presentation="native_xll_v1") as reader:
                chunks = (raw[i:i + 71] for i in range(0, len(raw), 71))
                frames = list(reader.decode(chunks))
                self.assertEqual(len(frames), count)
                offset = 0
                for au, frame in enumerate(frames):
                    with frame:
                        header, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    self.assertEqual((header.access_unit, header.source_byte_offset), (au, offset))
                    offset += meta.access_unit_bytes
                    self.assertEqual(meta, ooa.dts.DtsInfo("hd_ma", False, False, meta.access_unit_bytes,
                                                           xll_muted=au in muted, xll_fade_in=au in faded))
                    self.assertEqual(header.base_decoded, au not in muted)
                    self.assertEqual((scene.sample_rate, scene.sample_count, scene.start_sample), (rate, size, au * size))
                    bed, = scene.elements
                    self.assertEqual([s.name for s in bed.speakers], layouts[len(order)])
                    for channel, signal in zip(order, bed.signal_ids):
                        plane = scene.plane(signal)
                        if au in muted:
                            self.assertFalse(any(plane))
                            continue
                        start = (channel + 1) * 1301 + au * 10000
                        ramp = ((start + i) * (-1 if i % 2 else 1) for i in range(size))
                        if au in faded:
                            ramp = (value * i / (size - 1) for i, value in enumerate(ramp))
                        error = max(abs(x * (1 << 23) - target) for x, target in zip(plane, ramp))
                        self.assertLessEqual(error, 0.01 if au in faded else 0.)
                self.assertEqual(offset, len(raw))

    def test_standalone_xll_finish_and_reset(self):
        if not self.native_xll:
            self.skipTest("requires standalone XLL")
        with self.library.dts_reader(presentation="native_xll_v1", input_mode="access_unit") as reader:
            # The first AU holds a 40-byte ExSS header and eight XLL bytes.
            _, muted = reader.push(self.xll["delay"][:48])
            with muted:
                self.assertTrue(muted.dts_info().xll_muted)
            with self.assertRaises(ooa.Error) as incomplete:
                reader.finish()
            self.assertEqual(incomplete.exception.status_name, "truncated")
            reader.reset()
            with self.assertRaises(ooa.Error) as residual:
                reader.push(self.xll["residual"])
            self.assertEqual(residual.exception.status_name, "unsupported")
            reader.reset(epoch=5)
            frame, = reader.decode([self.xll["stereo"]])
            with frame:
                self.assertEqual(frame.info().epoch, 5)
                self.assertFalse(frame.dts_info().xll_muted)

    def test_standalone_xll_clone_pending_fade(self):
        if not self.native_xll or not self.library.can_clone_dts_native_xll():
            self.skipTest("requires standalone XLL snapshots")
        raw = self.xll["switch"]
        with self.library.dts_reader(presentation="native_xll_v1") as reader:
            reference = self.collect_dts(reader.decode([raw]))
            # AU 5 continues the common header after switching streams.
            split, meta, scene = reference[5]
            reader.reset(epoch=7, start_sample=scene.start_sample, source_byte_offset=split)
            for offset, previous, _ in reference[:5]:
                reader.preroll(raw[offset:offset + previous.access_unit_bytes])
            half = meta.access_unit_bytes // 2
            self.assertEqual(reader.push(raw[split:split + half]), (half, None))
            with reader.clone(0) as branch:
                reader.close()
                self.assertEqual(self.collect_dts(branch.decode([raw[split + half:]])), reference[5:])

    def test_native_fixed_heights_with_residual(self):
        if not self.native_core:
            self.skipTest("requires native DTS Core")
        with self.library.dts_reader(input_mode="access_unit", presentation="native_fixed_heights_v1") as reader:
            cold, warm = reader.decode([self.residual, self.residual])
        with cold, warm:
            for frame in (cold, warm):
                self.assertEqual(frame.dts_info(), ooa.dts.DtsInfo("hd_ma", False, True, len(self.residual)))
                self.assertEqual(frame.copy().planes[8:], tuple(self.coded_plane(ch) for ch in range(8, 12)))
            self.assertNotEqual(cold.copy().planes[2], warm.copy().planes[2])
            if self.features["dts_fixed_heights"]:
                with self.library.dts_reader(input_mode="access_unit") as automatic:
                    automatic.preroll(self.residual)
                    with next(automatic.decode([self.residual])) as reference:
                        self.assertEqual(warm.copy().planes, reference.copy().planes)

    def test_native_hd_objects(self):
        if not self.native_core:
            self.skipTest("requires native DTS Core")
        self.assert_hd_expanded_sources("native_hd_objects_v1")
        reference = self.check_d4_preroll("native_hd_objects_v1")
        _, meta, target = reference[2]
        self.assertEqual((meta.hd_core_residual, meta.hd_position_ids), (True, (1, 4)))
        self.assertEqual((target.start_sample, len(target.planes)), (1024, 17))

    def assert_native_extension(self, presentation, raw, profile, rate, samples, roles):
        with self.library.dts_reader(presentation=presentation, start_sample=-samples, source_byte_offset=73) as reader:
            chunks = (raw[i:i + 71] for i in range(0, len(raw), 71))
            frames = self.collect_dts(reader.decode(chunks))
            self.assertEqual(len(frames), 3)
            expected_offset = 73
            for au, (offset, meta, scene) in enumerate(frames):
                self.assertEqual(offset, expected_offset)
                expected_offset += meta.access_unit_bytes
                self.assertEqual(meta.profile, profile)
                self.assertFalse(meta.compatibility_fallback)
                self.assertEqual((scene.sample_rate, scene.start_sample, scene.sample_count),
                                 (rate, (au - 1) * samples, samples))
                bed, = scene.elements
                self.assertEqual([s.name for s in bed.speakers], roles)
                self.assertTrue(any(scene.plane(bed.signal_ids[-1])))
            self.assertEqual(expected_offset, 73 + len(raw))
            reader.reset()
            with self.assertRaises(ooa.Error) as rejected:
                next(reader.decode([self.core]))
            self.assertEqual(rejected.exception.status_name, "unsupported")
            return frames

    def test_native_xll_core_double_rate(self):
        if not hasattr(self, "ma_192000"):
            self.skipTest("requires the ABI 1.96 XLL Core reference query and native Core")
        mode = "native_xll_core_v1"
        if not self.library.can_decode_dts_native_xll_core_double_rate():
            # The independent first AU works even with pre-D.9 Core tables.
            with self.library.dts_reader(presentation=mode) as reader:
                frames = reader.decode([self.ma_192000])
                with next(frames) as first:
                    self.assertEqual(first.info().sample_rate, 192000)
                with self.assertRaises(ooa.Error) as unavailable:
                    next(frames)
                self.assertEqual(unavailable.exception.status_name, "unsupported")
            return
        frames = self.assert_native_extension(mode, self.ma_192000, "hd_ma", 192000, 2048,
                                              ["front_left", "front_right"])
        # FFmpeg +bitexact Q23 values from dts_xll_residual_tests.cpp.
        # Only the second AU's left low band uses the doubled Core reference.
        left, right = frames[1][2].planes
        self.assertEqual([left[i] * (1 << 23) for i in (0, 1023, 1024, 2047)],
                         [8148, 1000800, 990872, 999995])
        self.assertEqual(right, frames[0][2].planes[1])

    def test_native_96_24_clock_and_binding(self):
        if not self.library.can_decode_dts_native_x96():
            self.skipTest("requires native X96")
        self.assert_native_extension("native_96_24_v1", self.x96, "core_96_24", 96000, 1024, ["centre"])

    def test_native_es_clock_and_binding(self):
        if not self.library.can_decode_dts_native_xch():
            self.skipTest("requires native XCh")
        self.assert_native_extension("native_es_v1", self.xch, "es", 48000, 512, [
            "front_left", "front_right", "centre", "lfe", "surround_left", "surround_right", "back_centre"])

    def test_native_hra_xbr_bed(self):
        if not self.library.can_decode_dts_native_hra():
            self.skipTest("requires native DTS-HD HRA")
        frames = self.assert_native_extension("native_hra_v1", self.hra, "hd_hra", 48000, 512,
                                              ["front_left", "front_right"])
        # FFmpeg 9.1 -flags +bitexact, signed Q23. The XBR fixture corrects
        # different bands on L and R, changing samples on both sides of each AU boundary.
        expected = {255: (514241, 771838), 448: (760517, 1329568), 511: (888389, 1645367),
                    512: (816897, 1486757), 781: (-414289, -1194297), 1023: (842184, 1741625),
                    1024: (762827, 1569868), 1333: (1290548, 2191673), 1535: (839827, 1652756)}
        for n, pair in expected.items():
            au, sample = divmod(n, 512)
            scene = frames[au][2]
            self.assertEqual(tuple(scene.plane(signal)[sample] * (1 << 23)
                                   for signal in scene.elements[0].signal_ids), pair, n)

    def test_native_express_bed(self):
        if not self.native_express:
            self.skipTest("requires native DTS Express")
        frames = self.assert_native_extension("native_express_v1", self.express, "express", 48000, 4096,
                                              ["front_left", "front_right", "centre", "lfe",
                                               "surround_left", "surround_right"])
        units = [self.express[start:start + 4096] for start in range(0, len(self.express), 4096)]
        with self.library.dts_reader(presentation="native_express_v1", input_mode="access_unit",
                                     source_byte_offset=frames[1][0]) as reader:
            reader.preroll(units[0])
            self.assertEqual(self.collect_dts(reader.decode(units[1:])), frames[1:])
        # Each channel carries a distinct frequency. Check routing after synthesis warmup.
        _, _, scene = frames[-1]
        bins = (32, 64, 160, 4, 96, 128)
        for channel, signal in enumerate(scene.elements[0].signal_ids):
            plane = scene.plane(signal)
            levels = [abs(sum(x * cmath.exp(2j * math.pi * k * n / len(plane))
                              for n, x in enumerate(plane))) for k in bins]
            self.assertGreater(levels[channel], max(1., *levels[:channel], *levels[channel + 1:]), channel)

    def test_native_express_extended_checkpoint(self):
        if not self.native_express:
            self.skipTest("requires native DTS Express")
        coded, direct = stereo_pairs(15, 0x0c, express.wrap, express.subwoofer(96),
                                     joint=self.library.abi >= (1, 96))
        frames = self.assert_native_extension("native_express_v1", direct, "express", 48000, 6144,
                                              ["front_left", "front_right", "centre", "lfe",
                                               "surround_left", "surround_right"])
        with self.library.dts_reader(presentation="native_express_v1", epoch=5,
                                     start_sample=0, source_byte_offset=73 + 4096) as reader:
            reader.preroll(coded[:4096])
            self.assertEqual(reader.push(coded[4096:6144]), (2048, None))
            with reader.clone(frames[1][2].epoch) as resumed:
                reader.close()
                self.assertEqual(self.collect_dts(resumed.decode([coded[6144:]])), frames[1:])

    def test_exss_selection_standalone_xll(self):
        if not self.native_xll or self.library.abi < (1, 42):
            self.skipTest("requires standalone XLL with ExSS selection")
        mode = "native_xll_v1"
        with self.library.dts_reader(presentation=mode) as reader:
            (offset, meta, pcm), = self.collect_dts(reader.decode([self.xll["stereo"]]))
            self.assertEqual((meta.exss_presentation, meta.exss_asset), (None, None))
        # Programme 0 selects independent XLL (ID 1) even in builds without a Core decoder.
        _, xll = dts_embedded.split(self.xll["stereo"])
        assets = [dts_embedded.asset(self.core[:192]), dts_embedded.asset(b"", kind=17, extra=xll)]
        mixed = dts_embedded.multiplex(assets, order=(0, 1), masks=(2, 1), links=(None, 0))
        with self.library.dts_reader(presentation=mode, exss_presentation=0) as reader:
            selected, = self.collect_dts(reader.decode([mixed]))
            expected = replace(meta, access_unit_bytes=len(mixed), exss_presentation=0, exss_asset=1)
            self.assertEqual(selected, (offset, expected, pcm))

    def test_exss_selection_follows_core_asset_across_reordering(self):
        if not self.native_core or self.library.abi < (1, 42):
            self.skipTest("requires native Core with ExSS selection")
        mode = "native_core_v1"
        cores = self.core[:192], self.core[192:384]
        first = dts_embedded.packet(cores, order=(1, 0))
        next_au = dts_embedded.packet(cores, order=(0, 1))
        for index, core in enumerate(cores):
            with self.library.dts_reader(presentation=mode) as reader:
                ref = self.collect_dts(reader.decode([core * 2]))
            with self.subTest(index=index), self.library.dts_reader(
                    presentation=mode, exss_presentation=index) as reader:
                selected = self.collect_dts(reader.decode([first + next_au]))
                self.assertEqual([pcm for _, _, pcm in selected], [pcm for _, _, pcm in ref])
                self.assertEqual([pos for pos, _, _ in selected], [0, len(first)])
                for _, meta, _ in selected:
                    self.assertEqual((meta.exss_presentation, meta.exss_asset), (index, index))
                reader.reset(epoch=42, start_sample=512, source_byte_offset=len(first))
                reader.preroll(first)
                self.assertEqual(reader.push(next_au[:20]), (20, None))
                with reader.clone(0) as copy:
                    reader.close()
                    self.assertEqual(self.collect_dts(copy.decode([next_au[20:]])), selected[1:])

    def test_exss_core_span_timeline(self):
        if not self.native_core or self.library.abi < (1, 46):
            self.skipTest("requires split ExSS Core frames")
        # Alternate full and split frames to distinguish output sequence
        # numbers from physical AU positions, including short first fragments.
        cores = (self.core[:192], self.spans[4][0], self.spans[2][1], self.spans[8][2], self.core[192:384])
        groups = [dts_embedded.split_core(core, n, inherit=True, cuts=(4, 8, 12) if n == 4 else None)
                  for core, n in zip(cores, (1, 4, 2, 8, 1))]
        packets = [packet for group in groups for packet in group]
        stream = b"".join(packets)
        mode = "native_core_v1"
        origin = dict(epoch=21, start_sample=-9, source_byte_offset=(1 << 36) + 27)
        with self.library.dts_reader(presentation=mode, **origin) as reader:
            reference = self.collect_dts(reader.decode(cores))
            self.assertTrue(all(m.exss_core_aus == 0 and all(any(p) for p in s.planes)
                                for _, m, s in reference))
        for source, chunks in (("access_unit", packets), ("byte_stream", [stream]),
                               ("byte_stream", [stream[i:i + 41] for i in range(0, len(stream), 41)])):
            with self.subTest(source=source, chunks=len(chunks)), self.library.dts_reader(
                    presentation=mode, input_mode=source, exss_presentation=0, **origin) as reader:
                output = list(reader.decode(chunks))
                self.assertEqual(len(output), len(cores))
                unit, offset = 0, origin["source_byte_offset"]
                for i, frame in enumerate(output):
                    with frame:
                        info = frame.info()
                        size = sum(map(len, groups[i]))
                        self.assertEqual((info.sequence, info.access_unit, info.source_byte_offset),
                                         (i, unit, offset))
                        self.assertEqual(frame.copy(), reference[i][2])
                        self.assertEqual(frame.dts_info(), replace(reference[i][1], access_unit_bytes=size,
                                                                  exss_core_aus=len(groups[i]),
                                                                  exss_presentation=0, exss_asset=0))
                        unit += len(groups[i])
                        offset += size

    def test_exss_core_span_preroll_and_snapshot(self):
        if not self.native_core or self.library.abi < (1, 46):
            self.skipTest("requires split ExSS Core frames")
        self.check_core_span_preroll_and_snapshot("native_core_v1")
        if self.library.can_clone("dts_decode"):
            for mode in ("auto", "compatibility_bed"):
                with self.subTest(mode=mode):
                    self.check_core_span_preroll_and_snapshot(mode)

    def check_core_span_preroll_and_snapshot(self, mode):
        head, target, tail = [dts_embedded.split_core(c, 4) for c in self.spans[4]]
        with self.library.dts_reader(presentation=mode, input_mode="access_unit") as reader:
            reference = self.collect_dts(reader.decode(head + target + tail))
            reader.reset(epoch=51, start_sample=2048, source_byte_offset=reference[1][0])
            for part in head:
                history = bytearray(part)
                reader.preroll(history)
                history[:] = bytes(len(history))
            for part in target[:2]:
                self.assertEqual(reader.push(part), (len(part), None))
            with reader.clone(0) as branch:
                reader.reset(epoch=0)
                self.assertEqual(self.collect_dts(reader.decode(head)), reference[:1])
                self.assertEqual(self.collect_dts(branch.decode(target[2:] + tail)), reference[1:])
        with self.library.dts_reader(presentation=mode) as reader:
            # A fork owns both the collected fragments and the partial AU.
            prefix = target[0] + target[1][:7]
            for part in head:
                reader.preroll(part)
            self.assertEqual(reader.push(prefix), (len(prefix), None))
            with reader.clone(93) as branch:
                reader.close()
                frame, = branch.decode([target[1][7:] + b"".join(target[2:])])
                with frame:
                    self.assertEqual(frame.copy(), replace(reference[1][2], epoch=93, start_sample=0))
                    self.assertEqual(frame.info().source_byte_offset, 0)

    def test_exss_core_span_end_and_short_view(self):
        if not self.native_core or self.library.abi < (1, 46):
            self.skipTest("requires split ExSS Core frames")
        first, last = dts_embedded.split_core(self.spans[2][0], 2)
        with self.library.dts_reader(presentation="native_core_v1", input_mode="access_unit",
                                     start_sample=123, source_byte_offset=56) as reader:
            reader.push(first)
            with self.assertRaises(ooa.Error) as truncated:
                reader.finish()
            self.assertEqual(truncated.exception.status_name, "truncated")
            diagnostic = truncated.exception.diagnostic
            self.assertEqual((diagnostic["access_unit"], diagnostic["byte"], diagnostic["sample"]),
                             (1, 56 + len(first), 123))
            # A partial group in preroll precedes the caller's output origin.
            for submit in (reader.finish, lambda: reader.push(last)):
                reader.reset(start_sample=123, source_byte_offset=56)
                reader.preroll(first)
                with self.assertRaises(ooa.Error) as missing:
                    submit()
                self.assertEqual(missing.exception.status_name, "truncated")
                diagnostic = missing.exception.diagnostic
                self.assertEqual((diagnostic["access_unit"], diagnostic["byte"], diagnostic["sample"]),
                                 (None, None, None))
            reader.reset()
            frame, = reader.decode([first, last])
        with frame:
            complete = frame.dts_info()
            self.assertEqual(complete.exss_core_aus, 2)
            short = replace(complete, exss_core_aus=0)
            with patch.object(self.library, "abi", (1, 45)):
                self.assertEqual(frame.dts_info(), short)
            field = ooa.dts.Info.exss_core_aus
            prefix = ooa.dts.Info(struct_size=field.offset + field.size - 1, exss_core_aus=255)
            with patch.object(ooa.dts, "sized", return_value=prefix):
                self.assertEqual(frame.dts_info(), short)

    def test_exss_core_span_dual_mono(self):
        if not self.native_core or self.library.abi < (1, 46):
            self.skipTest("requires split ExSS Core frames")
        cores = self.spans[2]
        with self.library.dts_reader(presentation="native_core_v1") as reader:
            reference = self.collect_dts(reader.decode(cores))
        units = []
        for core in cores:
            # AMODE 1 uses the same two independent coded channels as this
            # stereo fixture. Leave the speaker map unspecified for A+B.
            dual = bytearray(core)
            dual[8] = (dual[8] & 0x3f) | 0x40
            units.extend(dts_embedded.split_core(dual, 2, speaker_mask=False))
        for ch, mode in enumerate(("native_mono_a_v1", "native_mono_b_v1")):
            with self.subTest(mode=mode), self.library.dts_reader(
                    presentation=mode, input_mode="access_unit") as reader:
                selected = self.collect_dts(reader.decode(units))
                self.assertEqual(len(selected), len(cores))
                for (_, metadata, frame), (_, _, stereo) in zip(selected, reference):
                    self.assertEqual(metadata.exss_core_aus, 2)
                    self.assertEqual(frame.elements[0].speakers[0].name, "centre")
                    self.assertEqual(frame.planes, (stereo.planes[ch],))

    def check_exss_aligned_history(self, mode, ordinary, packets):
        opts = dict(presentation=mode, start_sample=-32, source_byte_offset=91)
        if mode in ooa.dts.NATIVE_PRESENTATIONS:
            opts["exss_presentation"] = 0
        with self.library.dts_reader(**opts, input_mode="access_unit") as reader:
            reference = self.collect_dts(reader.decode(ordinary))
        # After preroll the initial Core contributes 4, 3 or 1 physical
        # intervals. Only its first interval uses compatible audio in the mix.
        for primed in (0, 1, 3):
            with self.subTest(primed=primed), self.library.dts_reader(**opts) as reader:
                for packet in packets[:primed]:
                    reader.preroll(packet)
                output = list(reader.decode([b"".join(packets[primed:])]))
                self.assertEqual(len(output), 2)
                for i, frame in enumerate(output):
                    with frame:
                        info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                        first, end = max(4 * i, primed), 4 * (i + 1)
                        offset = 91 + sum(map(len, packets[primed:first]))
                        self.assertEqual((info.sequence, info.access_unit, info.source_byte_offset),
                                         (i, first - primed, offset))
                        self.assertEqual((meta.exss_core_aus, meta.access_unit_bytes),
                                         (end - first, sum(map(len, packets[first:end]))))
                        self.assertEqual((scene.start_sample, scene.sample_count),
                                         ((first - primed) * 512 - 32, (end - first) * 512))
                        if mode == "native_exss_mix_v1":
                            self.assertEqual(meta.exss_xll, ooa.dts.DtsExssXll(3, int(first == 0), 0, 0))
                            self.assertEqual(meta.compatibility_fallback, first == 0)
                        if mode in ("native_fixed_heights_v1", "native_hd_objects_v1", "hd_mode1_v1", "hd_objects_v1"):
                            self.assertTrue(meta.standard_heights)
                            self.assertEqual(len(scene.elements[0].speakers), 12)
                        if mode in ("native_hd_objects_v1", "hd_mode1_v1", "hd_objects_v1"):
                            self.assertEqual(meta.hd_static_fields, first == 0)
                            self.assert_split_points(scene, meta, reference[first:end])
                        self.assert_split_pcm(scene, reference[first:end])
                if not primed:
                    self.check_exss_span_clone(reader, packets, offset, meta, scene)

    def assert_split_pcm(self, scene, intervals):
        for j, (_, _, expected) in enumerate(intervals):
            self.assertEqual(scene.elements, expected.elements)
            for signal in expected.signal_ids:
                self.assertEqual(scene.plane(signal)[512 * j:512 * (j + 1)], expected.plane(signal))

    def check_exss_span_clone(self, reader, packets, offset, meta, scene):
        reader.reset(epoch=51, start_sample=scene.start_sample, source_byte_offset=offset)
        for packet in packets[:4]:
            reader.preroll(packet)
        # At this checkpoint the mix's short Core is complete, the long
        # one is half received, and the next physical AU has just begun.
        prefix = bytearray(packets[4] + packets[5] + packets[6][:7])
        self.assertEqual(reader.push(prefix), (len(prefix), None))
        prefix[:] = bytes(len(prefix))
        with reader.clone(0) as branch:
            reader.close()
            self.assertEqual(self.collect_dts(branch.decode([packets[6][7:] + packets[7]])),
                             [(offset, meta, scene)])

    def assert_split_points(self, scene, meta, intervals):
        ids = intervals[0][1].active_ids
        self.assertEqual((meta.available_ids, meta.active_ids), (ids, ids))
        folds = {m.hd_fold for _, m, _ in intervals}
        self.assertEqual(meta.hd_fold, intervals[0][1].hd_fold if len(folds) == 1 else "mixed")
        self.assertEqual(meta.hd_declarations, intervals[0][1].hd_declarations)
        self.assertEqual(meta.hd_position_ids, tuple(sorted({i for _, m, _ in intervals for i in m.hd_position_ids})))
        self.assertEqual(meta.hd_core_residual, any(m.hd_core_residual for _, m, _ in intervals))
        # Each AU changes the targets. A partial preroll rebases the first
        # surviving targets onto the configured (possibly negative) origin.
        self.assertEqual(len(scene.updates), len(ids) * len(intervals))
        for i in ids:
            point = 256 + i
            changes = [u for u in scene.updates if u.element_id == point]
            self.assertEqual(len(changes), len(intervals))
            for j, (_, _, expected) in enumerate(intervals):
                original, = (u for u in expected.updates if u.element_id == point)
                time = scene.start_sample + 512 * j
                self.assertEqual(changes[j], replace(original, activation="update" if j else "initial",
                                                     begin_sample=time, end_sample=time,
                                                     begin_time=Fraction(time), end_time=Fraction(time)))

    def test_exss_spatial_span_history(self):
        if not self.native_core or self.library.abi < (1, 48):
            self.skipTest("requires spatial presentations with split Core frames")
        cases = [("native_hd_objects_v1", self.d4_units), ("native_hd_objects_v1", self.d1_units * 2),
                 ("native_fixed_heights_v1", (self.residual,) * 8)]
        if self.library.can_clone("dts_decode"):
            cases.extend([("hd_mode1_v1", self.d1_units[:2] * 4), ("hd_objects_v1", self.d4_units)])
        for mode, units in cases:
            with self.subTest(mode=mode, first_unit_bytes=len(units[0])):
                self.check_exss_aligned_history(mode, units, dts_embedded.aligned_units(units, 4))

    def test_exss_object_group_boundaries(self):
        if not self.native_core or self.library.abi < (1, 48):
            self.skipTest("requires spatial presentations with split Core frames")
        # A compatible bed followed by objects, or five points followed by
        # three, cannot share one frame's element list. Both tails are valid.
        for units, buffered, skip, counts in ((self.d4_units[:4], True, 1, [0, 5, 5, 5]),
                                              (self.d4_units[:2] + self.lcr_units, False, 2, [5, 5, 3, 3])):
            with self.subTest(buffered=buffered), self.library.dts_reader(
                    presentation="native_hd_objects_v1", input_mode="access_unit") as reader:
                ordinary = dts_embedded.aligned_units(units, 1, buffered=buffered)
                reference = self.collect_dts(reader.decode(ordinary))
                self.assertEqual([len(scene.elements) - 1 for _, _, scene in reference], counts)
                packets = dts_embedded.aligned_units(units, 4, buffered=buffered)
                reader.reset()
                for packet in packets[:-1]:
                    self.assertEqual(reader.push(packet), (len(packet), None))
                with self.assertRaises(ooa.Error) as changed:
                    reader.push(packets[-1])
                self.assertEqual(changed.exception.status_name, "unsupported")
                reader.reset(start_sample=skip * 512)
                for packet in packets[:skip]:
                    reader.preroll(packet)
                (_, meta, scene), = self.collect_dts(reader.decode(packets[skip:]))
                self.assertEqual(meta.exss_core_aus, 4 - skip)
                self.assertEqual(scene.start_sample, skip * 512)
                self.assertEqual(scene.sample_count, (4 - skip) * 512)
                self.assert_split_pcm(scene, reference[skip:])
                self.assert_split_points(scene, meta, reference[skip:])

    def test_exss_extension_span_history(self):
        if not self.native_core or self.library.abi < (1, 47):
            self.skipTest("requires aligned ExSS Core extensions")
        sources = [("native_xll_core_v1", self.ma_stereo * 2, 21, 2)]
        if self.library.can_decode_dts_native_hra():
            sources.append(("native_hra_v1", self.xxch, 20, 8))
        for mode, units, kind, channels in sources:
            with self.subTest(mode=mode):
                parts = dts_embedded.alignment_parts(units, 4, kind=kind, channels=channels)
                packets = [dts_embedded.multiplex([part], order=(0,), masks=(1,), links=(0,), static=i == 0)
                           for i, part in enumerate(parts)]
                self.check_exss_aligned_history(mode, units, packets)

    def test_exss_extension_span_interrupted(self):
        if not self.native_core or self.library.abi < (1, 47):
            self.skipTest("requires aligned ExSS Core extensions")
        # An AU with omitted static fields may carry a supplemental asset
        # alone. It cannot supply the pending fragment of primary asset 0.
        part = dts_embedded.alignment_parts(self.ma_stereo[:2], 2)[0]
        head = dts_embedded.multiplex([part], order=(0,), masks=(1,), links=(0,))
        _, xll = dts_embedded.split(self.ma_stereo[1])
        other = dts_embedded.asset(b"", kind=17, extra=xll, static=False)
        next_au = dts_embedded.multiplex([part, other], order=(1,), masks=(2,), links=(None,), static=False)
        with self.library.dts_reader(presentation="native_xll_core_v1", input_mode="access_unit") as reader:
            self.assertEqual(reader.push(head), (len(head), None))
            with self.assertRaises(ooa.Error) as interrupted:
                reader.push(next_au)
            self.assertEqual(interrupted.exception.status_name, "corrupt")
            self.assertEqual(interrupted.exception.diagnostic["byte"], len(head))

    def test_exss_mix_span_history(self):
        if not self.native_core or self.library.abi < (1, 47):
            self.skipTest("requires aligned ExSS mixed assets")
        units = self.ma_stereo * 2
        first = dts_embedded.alignment_parts(units, 2, mix=True, buffered=True)
        second = dts_embedded.alignment_parts(units, 4, mix=True)
        packets = [mix_au(pair, (None, Direct(61)), order=(i % 2, 1 - i % 2))
                   for i, pair in enumerate(zip(first, second))]
        self.check_exss_aligned_history("native_exss_mix_v1", delayed_mix(units), packets)
        for primed in (0, 1):
            with self.subTest(primed=primed), self.library.dts_reader(
                    presentation="native_exss_mix_v1", input_mode="access_unit",
                    exss_presentation=0, start_sample=73) as reader:
                for packet in packets[:primed]:
                    reader.preroll(packet)
                for packet in packets[primed:2]:
                    self.assertEqual(reader.push(packet), (len(packet), None))
                with self.assertRaises(ooa.Error) as truncated:
                    reader.finish()
                self.assertEqual(truncated.exception.status_name, "truncated")
                diagnostic = truncated.exception.diagnostic
                self.assertEqual((diagnostic["access_unit"], diagnostic["byte"], diagnostic["sample"]),
                                 (2 - primed, sum(map(len, packets[primed:2])), 73))

        # Control errors found on replay belong to the completed group.
        # The input cursor is already past its last packet.
        invalid = list(packets[:4])
        invalid[1] = mix_au((first[1], second[1]), (Direct(61), Direct(61)))
        with self.library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0,
                                     source_byte_offset=123) as reader:
            with self.assertRaises(ooa.Error) as caught:
                self.collect_dts(reader.decode(invalid))
            diagnostic = caught.exception.diagnostic
            self.assertEqual(caught.exception.status_name, "unsupported")
            self.assertEqual((diagnostic["access_unit"], diagnostic["byte"]), (0, 123))

    def mixed_rate_assets(self):
        if not self.native_core or self.library.abi < (1, 49):
            self.skipTest("requires mixed-rate ExSS")
        cores = [self.core[i:i + 192] for i in range(0, len(self.core), 192)]
        high = self.xll["96"]
        size = len(high) // 3
        return cores, xll_parts([high[i:i + size] for i in range(0, len(high), size)], kind=17, buffered=False)

    def test_exss_mix_44100_snapshot(self):
        if not self.native_core or self.library.abi < (1, 50):
            self.skipTest("requires 44.1/88.2 kHz ExSS")
        low = tuple(dts_embedded.split(au)[0] for au in self.ma_88200)
        # AU 1 alone requires a doubled Core reference. Exercise both
        # resampling directions with independent XLL on older tables.
        units = self.ma_88200
        if not self.library.capability_report().get("dts_native_xll_core_double_rate"):
            units = (units[0], units[2], units[0])
        high = xll_parts(units, buffered=False)
        options = dict(presentation="native_exss_mix_v1", exss_presentation=0, exss_mix_resample=True)
        for voices, rates, count, lead in (((low, high), (44100, 88200), 512, 72),
                                            ((high, low), (88200, 44100), 1024, 144)):
            packets = [mix_au(pair, (None, Direct(61)), clock=44100, rates=rates) for pair in zip(*voices)]
            with self.subTest(rate=rates[0]), self.library.dts_reader(**options) as reader:
                reference = self.collect_dts(reader.decode(packets))
                self.assertEqual(len(reference), len(packets))
                for i, (_, meta, scene) in enumerate(reference):
                    self.assertEqual(meta.exss_mix_lookahead_samples, lead)
                    self.assertEqual((scene.sample_rate, scene.start_sample, scene.sample_count),
                                     (rates[0], count * i, count))
                reader.reset()
                # Snapshot with one held interval and an incomplete next AU.
                first = packets[0] + packets[1][:31]
                self.assertEqual(reader.push(first), (len(first), None))
                with reader.clone(0) as branch:
                    reader.close()
                    self.assertEqual(self.collect_dts(branch.decode([packets[1][31:], *packets[2:]])), reference)

    def test_exss_mix_resampled_pcm_and_drain(self):
        cores, parts = self.mixed_rate_assets()
        with self.library.dts_reader(presentation="native_core_v1") as reader:
            low = concatenate(s for _, _, s in self.collect_dts(reader.decode([self.core])))
        with self.library.dts_reader(presentation="native_xll_v1") as reader:
            high = concatenate(s for _, _, s in self.collect_dts(reader.decode([self.xll["96"]])))
        options = dict(presentation="native_exss_mix_v1", exss_presentation=0, exss_mix_resample=True,
                       exss_mix_drc_percent=50, start_sample=-57, source_byte_offset=123)
        for rates, voices, main, extra, ticks, lead in (
                ((48000, 96000), (cores, parts), low, high, 512, 40),
                ((96000, 48000), (parts, cores), high, low, 1024, 80)):
            # Alternate wire order. Apply DRC to the primary, secondary and both in turn.
            packets = [mix_au(pair, (None, Matrix(61, ((61, 0), (0, 61)), mode=i, limit=7)),
                              rates=rates, drc=(103, 139), order=(1 - i % 2, i % 2))
                       for i, pair in enumerate(zip(*voices))]
            converted = resample(zip(*extra), rates[1], rates[0])
            with self.subTest(rate=rates[0]), self.library.dts_reader(**options, input_mode="access_unit") as reader:
                self.assertEqual(reader.push(packets[0]), (len(packets[0]), None))
                reference = []
                for i, packet in enumerate(packets):
                    if i + 1 < len(packets):
                        used, frame = reader.push(packets[i + 1])
                        self.assertEqual(used, len(packets[i + 1]))
                    else:
                        frame = reader.finish()
                    with frame:
                        info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    offset = 123 + sum(map(len, packets[:i]))
                    self.assertEqual((info.sequence, info.access_unit, info.source_byte_offset), (i, i, offset))
                    self.assertEqual((meta.access_unit_bytes, meta.exss_mix_lookahead_samples), (len(packet), lead))
                    self.assertEqual(meta.exss_drc, ooa.dts.DtsExssDrc(50, i + 1, 0, 0))
                    self.assertEqual((scene.sample_rate, scene.start_sample, scene.sample_count),
                                     (rates[0], i * ticks - 57, ticks))
                    a, b = (1.0 if i == 1 else 10 ** (-3 / 20)), (1.0 if i == 0 else 10 ** (1.5 / 20))
                    for c, plane in enumerate(scene.planes):
                        for n, sample in enumerate(plane, i * ticks):
                            self.assertAlmostEqual(sample, a * main[c][n] + b * converted[n][c], delta=2e-7)
                    reference.append((offset, meta, scene))
                self.assertIs(reader.finish(), ooa.END)
            raw = b"".join(packets)
            with self.library.dts_reader(**options) as reader:
                chunks = (raw[i:i + 37] for i in range(0, len(raw), 37))
                self.assertEqual(self.collect_dts(reader.decode(chunks)), reference)
                reader.reset(epoch=51, start_sample=ticks - 57, source_byte_offset=reference[1][0])
                reader.preroll(packets[0])
                prefix = packets[1] + packets[2][:17]
                self.assertEqual(reader.push(prefix), (len(prefix), None))
                with reader.clone(0) as branch:
                    reader.close()
                    self.assertEqual(self.collect_dts(branch.decode([packets[2][17:]])), reference[1:])

    def mixed_rate_groups(self, span):
        _, parts = self.mixed_rate_assets()
        primary = dts_embedded.alignment_parts(self.ma_stereo * 4, span, mix=True)
        return [mix_au((part, parts[i % len(parts)]), (None, Direct(61)), rates=(48000, 96000))
                for i, part in enumerate(primary)]

    def test_exss_mix_resampled_core_groups(self):
        options = dict(presentation="native_exss_mix_v1", exss_presentation=0, exss_mix_resample=True)
        ordinary = self.mixed_rate_groups(1)
        with self.library.dts_reader(**options) as reader:
            reference = self.collect_dts(reader.decode(ordinary))
        for span in (2, 4, 8):
            units = self.mixed_rate_groups(span)
            with self.subTest(span=span), self.library.dts_reader(
                    **options, input_mode="access_unit", start_sample=71, source_byte_offset=89) as reader:
                reader.preroll(units[0])
                for i, packet in enumerate(units[1:], 1):
                    used, frame = reader.push(packet)
                    self.assertEqual(used, len(packet))
                    if i + 1 < 2 * span or (i + 1) % span:
                        self.assertIsNone(frame)
                        continue
                    self.check_mixed_group(frame, units, reference, i + 1 - span, span)
                self.check_mixed_group(reader.finish(), units, reference, len(units), span)
                self.assertIs(reader.finish(), ooa.END)

    def check_mixed_group(self, frame, units, reference, end, span):
        first = max(1, end - span)
        with frame:
            info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
        self.assertEqual((info.sequence, info.access_unit), (end // span - 1, first - 1))
        self.assertEqual(info.source_byte_offset, 89 + sum(map(len, units[1:first])))
        self.assertEqual((meta.exss_core_aus, meta.access_unit_bytes, meta.exss_mix_lookahead_samples),
                         (end - first, sum(map(len, units[first:end])), 40))
        self.assertEqual((scene.start_sample, scene.sample_count), (71 + (first - 1) * 512, (end - first) * 512))
        self.assert_split_pcm(scene, reference[first:end])

    def test_exss_mix_resampled_diagnostics_and_reset(self):
        # After one preroll AU, the first group holds three regular AUs.
        # Fragments advance the byte and AU cursors within the next group.
        # Only a complete group advances its sample clock.
        warm, *packets = self.mixed_rate_groups(4)[:8]
        damaged = bytearray(packets[-1])
        damaged[16] ^= 1  # ExSS header CRC
        last_sample = (1 << 63) - 1 - 7 * 512
        last_byte = (1 << 64) - 1 - sum(map(len, packets))
        for mode in ("access_unit", "byte_stream"):
            with self.subTest(mode=mode), self.library.dts_reader(
                    presentation="native_exss_mix_v1", exss_presentation=0, exss_mix_resample=True,
                    input_mode=mode) as reader:
                for status, stage, sample, offset, feed, au in (
                        ("truncated", "framing", -73, 91, packets[:-1], 6),
                        ("corrupt", "framing", -73, 91, [*packets[:-1], damaged], 6),
                        ("limit_exceeded", "input", -73, last_byte + 1, packets, 6),
                        ("limit_exceeded", "timeline", last_sample + 1, 91, packets, 3)):
                    with self.subTest(stage=stage, status=status):
                        reader.reset(start_sample=sample, source_byte_offset=offset)
                        reader.preroll(warm)
                        with self.assertRaises(ooa.Error) as failed:
                            next(reader.decode(feed))
                        d = failed.exception.diagnostic
                        self.assertEqual((failed.exception.status_name, d["stage"]), (status, stage))
                        self.assertEqual((d["access_unit"], d["byte"], d["sample"]),
                                         (au, offset + sum(map(len, packets[:au])), sample + 3 * 512))
                reader.reset(start_sample=last_sample, source_byte_offset=last_byte)
                reader.preroll(warm)
                first, last = self.collect_dts(reader.decode(packets))
                self.assertEqual((first[0], first[2].start_sample), (last_byte, last_sample))
                self.assertEqual((last[0] + last[1].access_unit_bytes, last[2].start_sample + last[2].sample_count),
                                 ((1 << 64) - 1, (1 << 63) - 1))

    def test_exss_mix_resample_opt_in_and_short_view(self):
        cores, parts = self.mixed_rate_assets()
        mixed = mix_au((cores[0], parts[0]), (None, Direct(61)), rates=(48000, 96000))
        stereo = stereo_mix(self.core)[0]
        options = dict(presentation="native_exss_mix_v1", exss_presentation=0, input_mode="access_unit")
        with self.library.dts_reader(**options) as strict:
            with self.assertRaises(ooa.Error) as caught:
                strict.push(mixed)
            self.assertEqual(caught.exception.status_name, "unsupported")
            strict.reset(epoch=0)
            reference = self.collect_dts(strict.decode([stereo]))
        with self.library.dts_reader(**options, exss_mix_resample=True) as reader:
            self.assertEqual(reader.push(mixed), (len(mixed), None))
            with reader.finish() as frame:
                complete = frame.dts_info()
                self.assertEqual(complete.exss_mix_lookahead_samples, 40)
                old = replace(complete, exss_mix_lookahead_samples=0)
                with patch.object(self.library, "abi", (1, 48)):
                    self.assertEqual(frame.dts_info(), old)
                field = ooa.dts.Info.exss_mix_lookahead_samples
                prefix = ooa.dts.Info(struct_size=field.offset, exss_mix_lookahead_samples=255)
                with patch.object(ooa.dts, "sized", return_value=prefix):
                    self.assertEqual(frame.dts_info(), old)
            self.assertIs(reader.finish(), ooa.END)
            reader.reset()
            self.assertEqual(reader.push(mixed), (len(mixed), None))
            low, = xll_parts([self.xll["stereo"]], kind=17, buffered=False)
            with self.assertRaises(ooa.Error) as changed:
                reader.push(mix_au((cores[1], low), (None, Direct(61))))
            self.assertEqual(changed.exception.status_name, "unsupported")
            d = changed.exception.diagnostic
            self.assertEqual((d["access_unit"], d["byte"], d["sample"]), (1, len(mixed), 512))
            reader.reset(epoch=0)
            used, frame = reader.push(stereo)
            self.assertEqual(used, len(stereo))
            self.assertEqual(self.collect_dts([frame]), reference)
            self.assertEqual(reference[0][1].exss_mix_lookahead_samples, 0)
            self.assertIs(reader.finish(), ooa.END)

    def test_exss_mix_history(self):
        if not self.native_core or self.library.abi < (1, 43):
            self.skipTest("requires native ExSS mixing")
        units = stereo_mix(self.core)
        with self.library.dts_reader(presentation="native_core_v1", exss_presentation=0) as reader:
            with self.assertRaises(ooa.Error) as missing:
                self.collect_dts(reader.decode(units))
            self.assertEqual(missing.exception.status_name, "unsupported")
        # Separate streams preserve their own synthesis histories.
        with self.library.dts_reader(presentation="native_core_v1") as reader:
            primary = self.collect_dts(reader.decode([self.core]))
            reader.reset()
            secondary = self.collect_dts(reader.decode([self.core[192:] + self.core[:192]]))
        with self.library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0) as reader:
            frames = self.collect_dts(reader.decode([b"".join(units)]))
            self.assertEqual(len(frames), 3)
            for i, (offset, meta, scene) in enumerate(frames):
                self.assertEqual(offset, sum(map(len, units[:i])))
                self.assertEqual((meta.profile, meta.exss_presentation, meta.exss_asset, meta.exss_asset_mask),
                                 ("exss_mix", 0, 0, 3))
                if self.library.abi >= (1, 44):
                    self.assertEqual(meta.exss_drc, ooa.dts.DtsExssDrc(100, 0, 0, 0))
                if self.library.abi >= (1, 45):
                    self.assertEqual(meta.exss_xll, ooa.dts.DtsExssXll(0, 0, 0, 0))
                elif hasattr(meta, "exss_xll"):
                    self.assertIsNone(meta.exss_xll)
                self.assertEqual((scene.sample_rate, scene.start_sample, scene.sample_count), (48000, 512 * i, 512))
                bed, = scene.elements
                self.assertEqual([s.name for s in bed.speakers], ["front_left", "front_right"])
                for signal in bed.signal_ids:
                    main, extra = primary[i][2].plane(signal), secondary[i][2].plane(signal)
                    for n, sample in enumerate(scene.plane(signal)):
                        # AU 1 interpolates the primary gain from unity to silence.
                        gain = (1., 1. - n / 512, 0.)[i]
                        self.assertAlmostEqual(sample, gain * main[n] + extra[n], delta=2e-7)
            reader.reset(start_sample=512, source_byte_offset=len(units[0]))
            reader.preroll(units[0])
            self.assertEqual(reader.push(units[1][:20]), (20, None))
            with reader.clone(0) as resumed:
                reader.close()
                self.assertEqual(self.collect_dts(resumed.decode([units[1][20:], units[2]])), frames[1:])

    def test_exss_mix_sparse_mask_and_short_view(self):
        if not self.native_core or self.library.abi < (1, 43):
            self.skipTest("requires native ExSS mixing")
        a, b = self.core[:192], self.core[192:384]
        unit = mix_au((a, a, b, b), (None, None, None, Direct(61)), order=(3, 2, 0, 1), masks=(1, 10))
        with self.library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=1,
                                     input_mode="access_unit") as reader:
            first, = reader.decode([unit])
        with first:
            complete = first.dts_info()
            self.assertEqual((complete.exss_presentation, complete.exss_asset, complete.exss_asset_mask), (1, 1, 10))
            # ABI 1.42 may write tail padding at the new field's offset.
            without_mask = replace(complete, exss_asset_mask=None)
            if self.library.abi >= (1, 44):
                without_mask = replace(without_mask, exss_drc=None)
            if self.library.abi >= (1, 45):
                without_mask = replace(without_mask, exss_xll=None)
            with patch.object(self.library, "abi", (1, 42)):
                self.assertEqual(first.dts_info(), without_mask)
            prefix = ooa.dts.Info(struct_size=ooa.dts.Info.exss_asset_mask.offset, exss_asset_mask=255)
            with patch.object(ooa.dts, "sized", return_value=prefix):
                self.assertEqual(first.dts_info(), without_mask)

    def test_exss_pre_mix_drc_percentage_and_history(self):
        if not self.native_core or self.library.abi < (1, 44):
            self.skipTest("requires native ExSS pre-mix DRC")
        units = drc_mix(self.core)
        with self.library.dts_reader(presentation="native_core_v1") as reader:
            main = self.collect_dts(reader.decode([self.core]))
            self.assertIsNone(main[0][1].exss_drc)
            reader.reset()
            extra = self.collect_dts(reader.decode([self.core[192:] + self.core[:192]]))
        for percent in (None, 0, 35, 100):
            with self.subTest(percent=percent), self.library.dts_reader(
                    presentation="native_exss_mix_v1", exss_presentation=0,
                    exss_mix_drc_percent=percent) as reader:
                frames = self.collect_dts(reader.decode(units))
                self.assertEqual(len(frames), 3)
                requested = 100 if percent is None else percent
                # Apply the 60% ceiling in dB before conversion to linear gain.
                amount = min(requested, 60) / 100
                a, b = 10 ** (-6 * amount / 20), 10 ** (3 * amount / 20)
                for i, (_, meta, scene) in enumerate(frames):
                    self.assertEqual(meta.exss_drc, ooa.dts.DtsExssDrc(requested, 3 if requested else 0, 0, 0))
                    for signal in scene.elements[0].signal_ids:
                        primary, secondary = main[i][2].plane(signal), extra[i][2].plane(signal)
                        for n, sample in enumerate(scene.plane(signal)):
                            self.assertAlmostEqual(sample, primary[n] * a + secondary[n] * b, delta=2e-7)
                reader.reset(start_sample=512, source_byte_offset=len(units[0]))
                reader.preroll(units[0])
                with reader.clone(0) as resumed:
                    self.assertEqual(self.collect_dts(resumed.decode(units[1:])), frames[1:])

    def test_exss_drc_sources_and_short_view(self):
        if not self.native_core or self.library.abi < (1, 44):
            self.skipTest("requires native ExSS pre-mix DRC")
        a, b = self.core[:192], self.core[192:384]
        identity = ((61, 0), (0, 61))
        rev2 = mix_au((a, b), (None, Matrix(61, identity, limit=7)), drc=(151, 139), rev2=((103, 127), None))
        custom = mix_au((b, a), (None, Matrix(61, identity, mode=3, custom=103)), drc=(151, 139))
        with self.library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0,
                                     input_mode="access_unit") as reader:
            first, second = reader.decode([rev2, custom])
        with first, second:
            complete = first.dts_info()
            self.assertEqual(complete.exss_drc, ooa.dts.DtsExssDrc(100, 3, 1, 0))
            self.assertEqual(second.dts_info().exss_drc, ooa.dts.DtsExssDrc(100, 0, 0, 2))
            without_drc = replace(complete, exss_drc=None)
            if self.library.abi >= (1, 45):
                without_drc = replace(without_drc, exss_xll=None)
            with patch.object(self.library, "abi", (1, 43)):
                self.assertEqual(first.dts_info(), without_drc)
            field = ooa.dts.Info.exss_drc
            prefix = ooa.dts.Info(struct_size=field.offset + field.size - 1)
            with patch.object(ooa.dts, "sized", return_value=prefix):
                self.assertEqual(first.dts_info(), without_drc)

    def test_exss_delayed_xll_recovery_and_snapshot(self):
        if not self.native_core or self.library.abi < (1, 45):
            self.skipTest("requires XLL buffering in native ExSS mixes")
        units = delayed_mix(self.ma_stereo)
        with self.library.dts_reader(presentation="native_xll_core_v1") as reader:
            ref = self.collect_dts(reader.decode(self.ma_stereo))
            self.assertIsNone(ref[0][1].exss_xll)
        with self.library.dts_reader(presentation="native_core_v1") as reader:
            core, = self.collect_dts(reader.decode(self.ma_stereo[:1]))
        with self.library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0) as reader:
            mixed = self.collect_dts(reader.decode(units))
            self.assertEqual(len(mixed), len(ref))
            for i, (_, meta, scene) in enumerate(mixed):
                # The second bed always plays XLL. Only the first one starts on Core.
                self.assertEqual(meta.exss_xll, ooa.dts.DtsExssXll(3, int(i == 0), 0, 0))
                self.assertEqual(meta.compatibility_fallback, i == 0)
                primary = core[2] if i == 0 else ref[i][2]
                for signal in scene.elements[0].signal_ids:
                    summed = array.array("f", (a + b for a, b in zip(primary.plane(signal), ref[i][2].plane(signal))))
                    self.assertEqual(scene.plane(signal), summed)
            # A clone needs both the pending four-byte sync word and half of the next AU.
            reader.reset(epoch=19, start_sample=512, source_byte_offset=len(units[0]))
            reader.preroll(units[0])
            half = len(units[1]) // 2
            self.assertEqual(reader.push(units[1][:half]), (half, None))
            with reader.clone(0) as branch:
                reader.close()
                self.assertEqual(self.collect_dts(branch.decode([units[1][half:], *units[2:]])), mixed[1:])

    def test_exss_xll_incomplete_asset_and_short_view(self):
        if not self.native_core or self.library.abi < (1, 45):
            self.skipTest("requires XLL buffering in native ExSS mixes")
        units = delayed_mix(self.ma_stereo)
        with self.library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0,
                                     input_mode="access_unit") as reader:
            _, first = reader.push(units[0])
            # Asset 1 played losslessly, but asset 0 never got past its initial delay.
            with self.assertRaises(ooa.Error) as incomplete:
                reader.finish()
            self.assertEqual(incomplete.exception.status_name, "truncated")
            reader.reset()
            self.assertEqual(len(self.collect_dts(reader.decode(units))), len(units))
        with first:
            complete = first.dts_info()
            self.assertEqual(complete.exss_xll, ooa.dts.DtsExssXll(3, 1, 0, 0))
            old = replace(complete, exss_xll=None)
            with patch.object(self.library, "abi", (1, 44)):
                self.assertEqual(first.dts_info(), old)
            field = ooa.dts.Info.exss_xll
            prefix = ooa.dts.Info(struct_size=field.offset + field.size - 1)
            with patch.object(ooa.dts, "sized", return_value=prefix):
                self.assertEqual(first.dts_info(), old)

    def test_exss_xll_switch_scopes_mute_and_fade_to_assets(self):
        if not self.native_core or self.library.abi < (1, 45):
            self.skipTest("requires XLL buffering in native ExSS mixes")
        raw = self.xll["stereo"]
        voice = xll_parts((raw,), kind=17, buffered=False) + xll_parts(
            (raw, raw), kind=17, buffered=False, stream_id=1)
        cores = tuple(self.core[i:i + 192] for i in range(0, len(self.core), 192))
        with self.library.dts_reader(presentation="native_core_v1") as reader:
            primary = self.collect_dts(reader.decode(cores))
        for both in (False, True):
            # Only IDs 1 and 3 participate. Their wire order changes at the switch.
            units = [mix_au((cores[i], main, cores[i], extra), (None, None, None, Direct(61)),
                            masks=(10, 1), order=(3, 2, 1, 0) if i == 1 else (0, 1, 2, 3))
                     for i, (main, extra) in enumerate(zip(voice if both else cores, voice))]
            mask = 10 if both else 8
            with self.subTest(both=both), self.library.dts_reader(
                    presentation="native_exss_mix_v1", exss_presentation=0) as reader:
                frames = list(reader.decode(units))
                self.assertEqual(len(frames), 3)
                for i, frame in enumerate(frames):
                    with frame:
                        info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    self.assertEqual(meta.exss_xll, ooa.dts.DtsExssXll(
                        mask, 0, mask if i == 1 else 0, mask if i == 2 else 0))
                    self.assertFalse(meta.compatibility_fallback)
                    self.assertEqual((meta.xll_muted, meta.xll_fade_in), (both and i == 1, both and i == 2))
                    self.assertEqual(info.base_decoded, not (both and i == 1))
                    if i == 1:
                        if both:
                            self.assertFalse(any(any(p) for p in scene.planes))
                        else:
                            self.assertEqual(scene.planes, primary[i][2].planes)

    def test_native_dual_mono_preroll(self):
        if not self.native_core or self.library.abi < (1, 41):
            self.skipTest("requires native Core dual mono")
        size = len(self.dual) // 3
        with self.library.dts_reader(presentation="native_core_v1") as stereo:
            ref = self.collect_dts(stereo.decode([self.core]))
        for ch, name in enumerate(("native_mono_a_v1", "native_mono_b_v1")):
            with self.subTest(name=name), self.library.dts_reader(presentation=name) as reader:
                first, mid, end = self.collect_dts(reader.decode([self.dual]))
                self.assertEqual(first[2].planes, (ref[0][2].planes[ch],))
                self.assertEqual((mid[2].start_sample, mid[2].sample_count, mid[1].core_padding_samples),
                                 (512, 351, 31))
                self.assertEqual((end[2].start_sample, end[2].sample_count, end[1].core_padding_samples),
                                 (863, 193, 1))
                self.assertEqual(mid[2].planes[0][:320] + end[2].planes[0][:192], ref[1][2].planes[ch])
                reader.reset(start_sample=512, source_byte_offset=size)
                reader.preroll(self.dual[:size])
                self.assertEqual(reader.push(self.dual[size:size + 11]), (11, None))
                with reader.clone(first[2].epoch) as copy:
                    self.assertEqual(self.collect_dts(copy.decode([self.dual[size + 11:]])), [mid, end])

    def test_native_adpcm_preroll(self):
        if not self.native_vq:
            self.skipTest("requires native ADPCM")
        size = len(self.adpcm) // 3
        units = [self.adpcm[i:i + size] for i in range(0, len(self.adpcm), size)]
        with self.library.dts_reader(presentation="native_core_v1", input_mode="access_unit") as reader:
            first, second, third = self.collect_dts(reader.decode(units))
            for _, meta, scene in (first, second, third):
                self.assertEqual((meta.profile, scene.sample_count, len(scene.planes)), ("core", 512, 2))
                self.assertTrue(all(any(plane) for plane in scene.planes))
            reader.reset(epoch=9, start_sample=1024, source_byte_offset=2 * size)
            reader.preroll(units[0])
            with reader.clone(0) as branch:
                branch.preroll(units[1])
                self.assertEqual(self.collect_dts(branch.decode(units[2:])), [third])
            reader.reset()
            with next(reader.decode(units[1:])) as cold:
                self.assertNotEqual(cold.copy().planes, second[2].planes)

    def test_native_clone_after_preroll_and_partial_au(self):
        if not self.library.can_clone_dts_native_core():
            self.skipTest("requires native DTS snapshots")
        cases = [("native_core_v1", self.adpcm if self.native_vq else self.hd_history),
                 ("native_xll_core_v1", self.hd_history),
                 ("native_fixed_heights_v1", self.residual * 3),
                 ("native_hd_objects_v1", self.hd_history)]
        if hasattr(self, "ma_192000") and self.library.can_decode_dts_native_xll_core_double_rate():
            cases.append(("native_xll_core_v1", self.ma_192000))
        if self.library.can_decode_dts_native_x96():
            cases.append(("native_96_24_v1", self.x96))
        if self.library.can_decode_dts_native_xch():
            cases.append(("native_es_v1", self.xch))
        if self.library.can_decode_dts_native_hra():
            cases.append(("native_hra_v1", self.hra))
        if self.native_express:
            cases.append(("native_express_v1", self.express))
        for presentation, raw in cases:
            with self.subTest(presentation=presentation), self.library.dts_reader(
                    presentation=presentation, epoch=42) as reader:
                reference = self.collect_dts(reader.decode([raw]))
                split, meta, target = reference[1]
                half = meta.access_unit_bytes // 2
                reader.reset(epoch=3, start_sample=target.start_sample, source_byte_offset=split)
                reader.preroll(raw[:split])
                self.assertEqual(reader.push(raw[split:split + half]), (half, None))
                with reader.clone(42) as branch:
                    reader.close()
                    self.assertEqual(self.collect_dts(branch.decode([raw[split + half:]])), reference[1:])

    def test_native_hd_clone_keeps_pending_object_frames(self):
        if not self.library.can_clone_dts_native_core():
            self.skipTest("requires native DTS snapshots")
        with self.library.dts_reader(presentation="native_hd_objects_v1") as reader:
            frames = reader.decode([self.hd_history])
            with next(frames), next(frames):
                branch = reader.clone(37)
            with branch:
                reader.reset(epoch=37)
                expected = self.collect_dts(reader.decode([self.hd_history]))[2:]
                tail = branch.decode([])
                with next(tail) as target:
                    self.assertEqual((target.info().access_unit, target.dts_info().hd_position_ids), (2, (1, 4)))
                    self.assertEqual(target.copy(), expected[0][2])
                self.assertEqual(self.collect_dts(tail), expected[1:])

    def test_hd_mode1_preroll_and_presentation(self):
        if not self.library.can_decode_dts_mode1():
            self.skipTest("requires DTS-HD mode 1")
        raw = self.mode1[0]
        with self.library.dts_reader() as reader:
            with next(reader.decode([raw])) as bed:
                meta = bed.dts_info()
                self.assertIsNone(meta.available_ids)
                self.assertIsNone(meta.active_ids)
                self.assertEqual([(e.kind, len(e.speakers)) for e in bed.copy().elements], [("direct_speakers", 8)])
        split = meta.access_unit_bytes
        with self.library.dts_reader(presentation="hd_mode1_v1", input_mode="access_unit") as reader:
            first, second = reader.decode([raw[:split], raw[split:]])
            with first, second:
                full = first.dts_info()
                self.assertEqual(full.profile, meta.profile)
                self.assertEqual((full.hd_static_fields, full.hd_core_residual),
                                 (True, False) if self.library.abi >= (1, 16) else (None, None))
                # Limit writes to older prefixes, leaving stale values after each.
                v15 = replace(full, hd_static_fields=None, hd_core_residual=None)
                v14 = replace(v15, hd_declarations=None, hd_position_ids=None)
                for field, expected in ((ooa.dts.Info.hd_au_flags, v15), (ooa.dts.Info.hd_declarations, v14),
                                        (ooa.dts.Info.hd_fold, replace(v14, hd_fold=None))):
                    prefix = ooa.dts.Info(struct_size=field.offset, hd_fold=2, hd_declarations=5,
                                          hd_position_mask=18, hd_au_flags=3)
                    with patch.object(ooa.dts, "sized", return_value=prefix):
                        self.assertEqual(first.dts_info(), expected)
                reader.reset(epoch=0, start_sample=512, source_byte_offset=split)
                reader.preroll(raw[:split])
                with reader.clone(0) as branch:
                    reader.close()
                    target, = branch.decode([raw[split:]])
                with target:
                    info = target.info()
                    self.assertEqual((info.access_unit, info.source_byte_offset), (0, split))
                    self.assertEqual(target.copy(), second.copy())
                    self.assertEqual(target.dts_info(), second.dts_info())

    def test_uhd_bed_channel_mask_and_original_planes(self):
        self.require("dts_uhd_objects", minor=31)
        front = ("front_left", "front_right")
        five = ("centre", *front, "surround_left", "surround_right", "lfe")
        seven = ("centre", *front, "lfe", "rear_left", "rear_right", "side_left", "side_right")
        gains = (32768, 23170, 23170, 16423, 16423, 32768)
        for name, roles, mask in (("bed-10", ("centre",), 1), ("bed-20", front, 6), ("bed", five, 0x3f),
                                  ("bed-71", seven, 0x7a7), ("bed-mixed", five, 0)):
            raw = self.uhd_beds[name]
            if len(roles) > 1:
                with self.library.dts_reader(presentation="uhd_objects") as strict:
                    with self.assertRaises(ooa.Error) as rejected:
                        next(strict.decode([raw]))
                    self.assertEqual(rejected.exception.status_name, "unsupported")
            with self.subTest(name=name), self.library.dts_reader(
                    presentation="uhd_objects", uhd_presentation=0, uhd_scale="table_25",
                    uhd_bed_order="strict" if len(roles) == 1 else "mask") as reader:
                records = self.collect_dts(reader.decode([raw]))
                self.assertEqual(len(records), 3)
                for au, (_, meta, scene) in enumerate(records):
                    self.assertEqual((meta.uhd_default_representation, meta.uhd_default_channel_mask),
                                     (7 if name == "bed-mixed" else 0, mask))
                    self.assertEqual(meta.uhd_waveform_count, len(roles))
                    bed, = (e for e in scene.elements if e.kind == "direct_speakers")
                    self.assertEqual(bed.id, 1793)
                    self.assertEqual(tuple(s.name for s in bed.speakers), roles)
                    self.assertEqual(bed.signal_ids, tuple(65537 + 256 * 7 + i for i in range(len(roles))))
                    if name == "bed-mixed":
                        point, = (e for e in scene.elements if e.kind == "object")
                        self.assertEqual((point.id, point.signal_ids), (2817, (769,)))
                    for i, signal in enumerate(bed.signal_ids):
                        base = (3000, 9000)[i] if len(roles) == 2 else 1000 * (i + 1)
                        wave = array.array("f", ((-1 if (t >> i) & 1 else 1) * (base + t) / 32768
                                                 for t in range(au * 1024, (au + 1) * 1024)))
                        scaled = array.array("f", (x * gains[au * 2 + j // 512] / 32768 for j, x in enumerate(wave)))
                        self.assertEqual(scene.plane(769 + i), wave)
                        self.assertEqual(scene.plane(signal), scaled)
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)

        # A point sharing the first raw waveform needs no channel-order
        # assumption when the multichannel bed itself is inactive.
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[11]) as reader:
            points = self.collect_dts(reader.decode([self.uhd_beds["bed-mixed"]]))
            self.assertEqual(len(points), 3)
            for _, meta, scene in points:
                self.assertEqual((meta.active_ids, meta.uhd_default_channel_mask), ((11,), 0))
                self.assertEqual(scene.signal_ids, tuple(range(769, 775)))
                point, = scene.elements
                self.assertEqual((point.kind, point.signal_ids), ("object", (769,)))

    def test_uhd_rem_inherits_matrix_and_tracks_gain(self):
        self.require("dts_uhd_objects", minor=31)
        q, p = 23170 / 32768, 16423 / 32768
        gains = (1, q, q, p, p, 1)
        # Each key is (original XLL signal, stereo output). HOA uses the
        # two encoded signals, the bed omits the LFE from its downmix.
        for name, matrix in (
                ("hoa-rem", {(769, 0): 1, (769, 1): -p, (770, 0): q, (770, 1): 1}),
                ("bed-rem", {(769, 0): q, (769, 1): q, (770, 0): 1, (771, 1): 1,
                             (772, 0): p, (773, 1): -p})):
            raw = self.uhd_beds[name]
            with self.subTest(name=name), self.library.dts_reader(
                    presentation="uhd_objects", object_ids=[7], uhd_bed_order="mask") as reader:
                frames = self.collect_dts(reader.decode([raw]))
                self.assertEqual(len(frames), 3)
                for au, (_, meta, scene) in enumerate(frames):
                    self.assertEqual((meta.uhd_default_representation, meta.uhd_default_channel_mask), (0, 0))
                    element, = scene.elements
                    self.assertEqual(len(element.layout_mixes), 2)
                    for i, mix in enumerate(element.layout_mixes):
                        tick = au * 2 + i
                        self.assertEqual((mix.begin, mix.end, mix.extend, mix.fallback),
                                         (i * 512, (i + 1) * 512, False, False))
                        self.assertEqual([s.name for s in mix.speakers], ["front_left", "front_right"])
                        reverse = 1 <= tick <= 3
                        expected = [ooa.scene.MixTerm(signal, out ^ reverse, gain * gains[tick])
                                    for (signal, out), gain in matrix.items()]
                        self.assertCountEqual(mix.terms, expected)
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)
                reader.reset(epoch=8)
                with next(reader.decode([raw])), reader.clone(0) as branch:
                    reader.close()
                    self.assertEqual(self.collect_dts(branch.decode([])), frames[1:])

    def test_uhd_rem_render_uses_raw_waveforms_only_for_matching_layouts(self):
        self.require("dts_uhd_objects", minor=31)
        self.require("scene_render")
        q, p = 23170 / 32768, 16423 / 32768
        gains = (1, q, q, p, p, 1)
        for name in ("hoa-rem", "bed-rem"):
            options = {"uhd_bed_order": "mask"} if name == "bed-rem" else {}
            with self.subTest(name=name), self.library.dts_reader(presentation="uhd_objects", **options) as reader:
                a, b, c = reader.decode([self.uhd_beds[name]])
                with a, b, c, self.library.renderer("2.0", sample_rate=48000) as stereo:
                    direct = [stereo.process(frame) for frame in (a, b, c)]
                    copies = [frame.copy() for frame in (a, b, c)]
                    stereo.reset(0)
                    self.assertEqual([stereo.process(scene) for scene in copies], direct)
            for au, (scene, block) in enumerate(zip(copies, direct)):
                for i in range(1024):
                    tick = au * 2 + i // 512
                    if name == "hoa-rem":
                        x, y = scene.plane(769)[i], scene.plane(770)[i]
                        left, right = x + q * y, y - p * x
                    else:
                        centre, fl, fr, ls, rs = (scene.plane(769 + ch)[i] for ch in range(5))
                        left, right = fl + q * centre + p * ls, fr + q * centre - p * rs
                    if 1 <= tick <= 3:
                        left, right = right, left
                    self.assertAlmostEqual(block.planes[0][i], left * gains[tick], delta=1e-7)
                    self.assertAlmostEqual(block.planes[1][i], right * gains[tick], delta=1e-7)
            # The stereo exception must leave 5.1 and its original LFE intact.
            with self.library.renderer("5.1", sample_rate=48000) as surround:
                actual = [surround.process(scene) for scene in copies]
                surround.reset(0)
                original = self.uhd_beds["bed"] if name == "bed-rem" else self.hoa["hoa-matrix"]
                with self.library.dts_reader(presentation="uhd_objects", **options) as reader:
                    self.assertEqual([surround.process(s) for _, _, s in self.collect_dts(reader.decode([original]))],
                                     actual)

    def test_uhd_rem_smoothing_across_sparse_updates_and_clone(self):
        self.require("dts_uhd_objects", minor=32)
        q, p = 23170 / 32768, 16423 / 32768
        # A closed-form step response for three independent matrices:
        # stereo, swapped stereo, and just the first waveform on the left.
        targets = ((1, 0, 0), (0, q, 0), (0, q, 0), (0, 0, p), (p, 0, 0), (1, 0, 0))
        streams = {name: self.uhd_beds[name] for name in ("bed-smooth", "hoa-smooth")}
        if self.library.abi >= (1, 33):
            streams["point-rem"] = self.point_rem
        for name, data in streams.items():
            order = "mask" if name == "bed-smooth" else "strict"
            with self.subTest(name=name), self.library.dts_reader(
                    presentation="uhd_objects", uhd_bed_order=order) as reader:
                a, b, c = reader.decode([data])
                with a, b, c:
                    copies = [frame.copy() for frame in (a, b, c)]
                    for scene, weight in zip(copies, (0.9999, 0.9999, 0)):
                        self.assertEqual({e.gain_smoothing for e in scene.elements}, {weight})
                        if name == "point-rem":
                            self.assertEqual([(e.id, e.signal_ids) for e in scene.elements],
                                             [(1793, (769,)), (1794, (770,))])
                            for e in scene.elements:
                                self.assertEqual(len(e.layout_mixes), 2)
                                self.assertTrue(all(t.signal_id == e.signal_ids[0]
                                                    for m in e.layout_mixes for t in m.terms))
                        with ooa.render.create_native(self.library, scene) as rebuilt:
                            self.assertEqual(rebuilt.copy(), scene)
                    if not self.features["scene_render"]:
                        continue
                    with self.library.renderer("2.0", sample_rate=48000) as stereo:
                        blocks = [stereo.process(frame) for frame in (a, b, c)]
                        stereo.reset(0)
                        self.assertEqual(stereo.process(copies[0]), blocks[0])
                        with stereo.clone(5) as branch:
                            stereo.reset(0)
                            self.assertEqual([branch.process(replace(s, epoch=5)) for s in copies[1:]], blocks[1:])
                previous = (0, 0, 0)
                for tick, target in enumerate(targets):
                    weight = 0.9999 if tick < 4 else 0
                    for offset in range(512):
                        t = tick * 512 + offset
                        au, i = divmod(t, 1024)
                        decay = weight ** (offset + 1)
                        normal, swap, sparse = (g + (prev - g) * decay for g, prev in zip(target, previous))
                        if name in ("hoa-smooth", "point-rem"):
                            x, y = copies[au].plane(769)[i], copies[au].plane(770)[i]
                            left, right = x + q * y, y - p * x
                        else:
                            x, fl, fr, ls, rs = (copies[au].plane(769 + ch)[i] for ch in range(5))
                            left, right = fl + q * x + p * ls, fr + q * x - p * rs
                        expected = (normal * left + swap * right + sparse * x, normal * right + swap * left)
                        for plane, level in zip(blocks[au].planes, expected):
                            self.assertAlmostEqual(plane[i], level, delta=1e-7)
                    previous = normal, swap, sparse

    def test_uhd_multipoint_rem_routes_one_shared_waveform(self):
        self.require("dts_uhd_objects", minor=33)
        q, p = 23170 / 32768, 16423 / 32768
        gains = (1, q, q, p, p, 1)
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            a, b, c = reader.decode([self.multipoint_rem])
        with a, b, c:
            copies = [f.copy() for f in (a, b, c)]
            for au, scene in enumerate(copies):
                self.assertEqual([(e.id, e.signal_ids) for e in scene.elements],
                                 [(1793 + i, (769,)) for i in range(5)])
                first, *others = scene.elements
                self.assertEqual(len(first.layout_mixes), 2)
                # Slot zero carries the shared signal even when its physical
                # point is inactive. Every other slot suppresses its own pan.
                for i, mix in enumerate(first.layout_mixes):
                    tick = au * 2 + i
                    k = -q if tick in (1, 2) else q
                    targets = {"centre": -1} if tick == 3 else {"front_left": k, "front_right": -k}
                    self.assertEqual((mix.begin, mix.end), (512 * i, 512 * (i + 1)))
                    self.assertCountEqual([(t.signal_id, mix.speakers[t.output].name, t.gain) for t in mix.terms],
                                          [(769, speaker, level * gains[tick]) for speaker, level in targets.items()])
                empty = tuple(replace(m, terms=()) for m in first.layout_mixes)
                for point in others:
                    self.assertEqual(point.layout_mixes, empty)
                with ooa.render.create_native(self.library, scene) as rebuilt:
                    self.assertEqual(rebuilt.copy(), scene)
            if not self.features["scene_render"]:
                return
            for layout in ("2.0", "5.1"):
                with self.library.renderer(layout, sample_rate=48000) as renderer:
                    direct = concatenate(renderer.process(f) for f in (a, b, c))
                    renderer.reset(0)
                    self.assertEqual(concatenate(renderer.process(s) for s in copies), direct)
                for t in range(3072):
                    tick = t // 512
                    sample = (-1 if t & 1 else 1) * (1000 + t) * gains[tick] / 32768
                    if layout == "2.0":
                        k = -q if tick in (1, 2) else q
                        levels = (2, 1) if tick == 3 else (k, -k)
                    elif tick == 3:
                        levels = (0, 0, -1, 0, 0, 0)
                    else:
                        active = int(tick not in (1, 2))
                        levels = (1, 1, active, 0, 1, active)
                    for plane, level in zip(direct, levels):
                        self.assertAlmostEqual(plane[t], level * sample, delta=1e-7)

    def test_uhd_point_controls_copy_and_routing(self):
        self.require("dts_uhd_objects", minor=34)
        S = ooa.scene
        for name, payload in self.enhanced.items():
            with self.subTest(name=name), self.library.dts_reader(presentation="uhd_objects") as reader:
                a, b, c = reader.decode(payload[i:i + 17] for i in range(0, len(payload), 17))
                with a, b, c:
                    copies = [f.copy() for f in (a, b, c)]
                    if self.features["scene_render"]:
                        with self.library.renderer("5.1", sample_rate=48000) as native:
                            pcm = concatenate(native.process(f) for f in (a, b, c))
                reader.close()
                for au, scene in enumerate(copies):
                    self.assertEqual(len(scene.elements), 3 if name == "multi" else 1)
                    for point in scene.elements:
                        controls = point.point_controls
                        self.assertIsNotNone(controls)
                        if name in ("width", "arc"):
                            angles = self.spread_angles[au * 2:au * 2 + 2]
                            spans = tuple(S.PointSpread(i * 512, (i + 1) * 512, w, h)
                                          for i, (w, h) in enumerate(angles) if w or h)
                            self.assertEqual(controls, S.PointControls(arc_cap=name == "arc", spreads=spans))
                        else:
                            self.assertEqual((controls.arc_cap, controls.snap_angle, controls.spreads), (False, 72, ()))
                            self.assertEqual([s.name for s in controls.excluded], ["centre"])
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)
                if not self.features["scene_render"]:
                    continue
                with self.library.renderer("5.1", sample_rate=48000) as copied:
                    self.assertEqual(concatenate(copied.process(f) for f in copies), pcm)
                if name in ("width", "arc"):
                    continue
                # The excluded centre is closest for several ticks. In
                # the REM it gets an explicit send, which must also vanish.
                for t in range(3072):
                    tick = t // 512
                    wave = (-1 if t & 1 else 1) * (1000 + t) / 32768
                    if name == "snap":
                        targets = {int(tick >= 3): 1}
                    elif name == "multi":
                        targets = {0: 1, 1: 1, (4 if tick == 3 else 5): 1}
                    else:
                        targets = {0: -23170 / 32768}
                    for ch, plane in enumerate(pcm):
                        self.assertAlmostEqual(plane[t], targets.get(ch, 0) * wave, delta=1e-7)

    def check_polar_power(self, payload, ticks, screen="default"):
        # Each tick supplies independent ADM polar reference directions.
        # Average power per feed, then apply the fixture's signed Q15 ramp.
        S = ooa.scene
        steps, spans = [], []
        for endpoints in ticks:
            spans.append(range(len(steps), len(steps) + len(endpoints)))
            for end in endpoints:
                n = len(steps)
                steps.append(S.Update(7, "adm_polar", "update" if n else "initial", n, n, end, end, n, n))
        impulse = array.array("f", [1] * len(steps))
        scene = S.SceneFrame(0, 48000, 0, len(steps), (0, len(steps)), (3,), (impulse,),
                             (S.Element(7, "object", (3,), ()),), tuple(steps))
        with self.library.renderer("5.1.2", sample_rate=48000, screen=screen) as renderer:
            reference = renderer.process(scene).planes
            renderer.reset(0)
            with self.library.dts_reader(presentation="uhd_objects") as reader:
                records = self.collect_dts(reader.decode([payload]))
            pcm = concatenate(renderer.process(f) for _, _, f in records)
        for tick, indices in enumerate(spans):
            for ch, plane in enumerate(reference):
                gain = math.sqrt(sum(plane[i] ** 2 for i in indices) / len(indices))
                for t in range(512 * tick, 512 * (tick + 1)):
                    wave = (-1 if t & 1 else 1) * (1000 + t) / 32768
                    self.assertAlmostEqual(pcm[ch][t], wave * gain, delta=1e-7)

    def test_uhd_point_spread_against_polar_extents(self):
        self.require("dts_uhd_objects", minor=34)
        self.require("scene_render")
        for name in ("arc", "width"):
            ticks = []
            for first, second in self.spread_angles:
                count = max(1, math.ceil(first / 10)) if name == "arc" else 1
                extent = (second if name == "arc" else first, second, 0)
                midpoints = (first * ((i + 0.5) / count - 0.5) for i in range(count))
                ticks.append([ooa.scene.Endpoint((angle, 0, 1), 1, extent) for angle in midpoints])
            with self.subTest(name=name):
                self.check_polar_power(self.enhanced[name], ticks)

    def test_uhd_point_geometry_copy_and_rebuild(self):
        self.require("dts_uhd_objects", minor=35)
        S = ooa.scene
        for name, payload in self.geometry.items():
            with self.subTest(name=name), self.library.dts_reader(presentation="uhd_objects") as reader:
                frames = tuple(reader.decode(payload[i:i + 19] for i in range(0, len(payload), 19)))
                self.assertEqual(len(frames), 4)
                copies = [f.copy() for f in frames]
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=48000) as renderer:
                        native = concatenate(renderer.process(f) for f in frames)
                for f in frames:
                    f.release()
                reader.close()
                for au, scene in enumerate(copies):
                    element, = scene.elements
                    if name == "screen":
                        expected = S.PointGeometry(screen=S.PointScreen(80, 1.78))
                    else:
                        pairs = self.radius_pairs[au * 2:au * 2 + 2]
                        radii = tuple(S.PointRadius(i * 512, (i + 1) * 512, r, aux)
                                      for i, (r, aux) in enumerate(pairs) if (r, aux) != (1, 1))
                        expected = S.PointGeometry(radii=radii)
                        if au == 3:
                            self.assertEqual(element.point_controls.spreads, (S.PointSpread(0, 512, 60, 30),))
                    self.assertEqual(element.point_geometry, expected)
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=48000) as renderer:
                        self.assertEqual(concatenate(renderer.process(s) for s in copies), native)

    def test_uhd_point_geometry_against_polar_gains(self):
        self.require("dts_uhd_objects", minor=35)
        self.require("scene_render")
        S = ooa.scene
        radial = []
        for tick, pair in enumerate(self.radius_pairs):
            extent = (60, 30, 0) if tick == 6 else (0, 0, 0)
            radial.append([S.Endpoint((30, 0, min(d, 1)), 1 / max(d, 1), extent) for d in pair])
        self.check_polar_power(self.geometry["radial"], radial)

        # The reference screen subtends 80 degrees. Angles outside its
        # rectangle retain the authored direction, even with a wider screen.
        authored = ((30, 0), (-30, 0), (-30, 0), (-60, 0), (0, 30), (0, 12), (120, 0), (0, 0))
        screen = S.PolarScreen(width_azimuth=120, aspect_ratio=2)
        y_scale = math.atan(math.tan(math.radians(60)) / 2) / math.atan(math.tan(math.radians(40)) / 1.78)
        for target in (None, screen):
            ticks = []
            for i, (az, el) in enumerate(authored):
                if target is not None and i in (0, 1, 2, 5):
                    az, el = az * 1.5, el * y_scale
                ticks.append([S.Endpoint((az, el, 1), 1)])
            with self.subTest(screen=target):
                self.check_polar_power(self.geometry["screen"], ticks, target)

    @classmethod
    def hoa_reference(cls, name, start):
        # TS 103 491 Tables 5-1 and 7-31. Work from the fixture's signed
        # integer ramps and round to float32 only at the output planes.
        acns = cls.hoa_acns[name]
        count = 9 if len(acns) > 4 else 4
        bases = [1000 * (i + 1) for i in range(len(acns))] if acns else [3000, 9000]
        raw = tuple(array.array("f") for _ in bases)
        adapted = tuple(array.array("f") for _ in range(count))
        for t in range(start, start + 1024):
            wave = [(base + t) * (-1 if (t >> i) & 1 else 1) for i, base in enumerate(bases)]
            for plane, value in zip(raw, wave):
                plane.append(value / 32768)
            if name == "hoa-matrix":
                a, b = wave
                rows = [32846 * (a + b), 46340 * (a - b), 0, -32846 * b]
            else:
                rows = [0] * count
                for acn, value in zip(acns, wave):
                    rows[acn] = 32768 * value
                if name.startswith("hoa-b"):
                    rows[0] = 62725 * wave[0]
            gain = (32768, 23170, 23170, 16423, 16423, 32768)[t // 512]
            # Input sample, matrix coefficient and object gain are all Q15.
            for plane, value in zip(adapted, rows):
                plane.append(value * gain / (1 << 45))
        return raw, adapted

    def test_uhd_hoa_waveforms_and_acn_adaptation(self):
        self.require("dts_uhd_objects", minor=30)
        for name, payload in self.hoa.items():
            with self.subTest(name=name), self.library.dts_reader(presentation="uhd_objects") as reader:
                records = self.collect_dts(reader.decode([payload]))
                self.assertEqual(len(records), 3)
                for au, (_, meta, scene) in enumerate(records):
                    raw, adapted = self.hoa_reference(name, au * 1024)
                    self.assertEqual((meta.profile, meta.available_ids, meta.active_ids), ("uhd_xll", (7, 11), (7,)))
                    self.assertEqual(meta.uhd_waveform_count, len(raw))
                    self.assertEqual(meta.uhd_default_representation, 4)
                    self.assertEqual((scene.start_sample, scene.sample_count, scene.sample_rate),
                                     (1024 * au, 1024, 48000))
                    element, = scene.elements
                    self.assertEqual((element.id, element.kind, element.hoa_normalization), (1793, "hoa", "sn3d"))
                    components = tuple(ooa.scene.HoaComponent(n, m) for n in range(math.isqrt(len(adapted)))
                                       for m in range(-n, n + 1))
                    self.assertEqual(element.hoa_components, components)
                    self.assertEqual(element.signal_ids, tuple(65537 + 256 * 7 + c.acn for c in components))
                    self.assertEqual(scene.signal_ids, tuple(range(769, 769 + len(raw))) + element.signal_ids)
                    self.assertEqual(scene.planes[:len(raw)], raw)
                    for signal, expected in zip(element.signal_ids, adapted):
                        self.assertEqual(scene.plane(signal), expected)
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)

    def test_uhd_hoa_selection_and_predictive_clone(self):
        self.require("dts_uhd_objects", minor=30)
        payload = self.hoa["hoa-matrix"]
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[11]) as reader:
            points = self.collect_dts(reader.decode([payload]))
            self.assertEqual(len(points), 3)
            for _, meta, scene in points:
                self.assertEqual(meta.active_ids, (11,))
                self.assertEqual(meta.uhd_default_representation, 0)
                self.assertEqual(scene.signal_ids, (769, 770))
                element, = scene.elements
                self.assertEqual((element.kind, element.signal_ids), ("object", (769,)))
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[7, 11]) as reader:
            records = self.collect_dts(reader.decode([payload]))
            self.assertEqual(len(records), 3)
            for _, meta, scene in records:
                self.assertEqual(meta.active_ids, (7, 11))
                self.assertEqual(meta.uhd_default_representation, 0)
                self.assertCountEqual([e.kind for e in scene.elements], ("hoa", "object"))
            reader.reset(epoch=9)
            with next(reader.decode([payload])), reader.clone(0) as fork:
                reader.close()
                self.assertEqual(self.collect_dts(fork.decode([])), records[1:])

    def test_uhd_default_representation_tracks_the_original_mix(self):
        self.require("dts_uhd_objects", minor=30)
        for payload, options, expected in (
                (self.hoa_mixed, {}, 7),
                (self.hoa_mixed, {"uhd_presentation": 0}, 7),
                (self.hoa_mixed, {"object_ids": [7, 11]}, 0),
                (self.presentations, {"uhd_presentation": 0}, 6),
                (self.presentations, {"uhd_presentation": 1}, 0)):
            with self.subTest(selection=options), self.library.dts_reader(
                    presentation="uhd_objects", **options) as reader:
                records = self.collect_dts(reader.decode([payload]))
                self.assertTrue(records)
                for _, meta, _ in records:
                    self.assertEqual(meta.uhd_default_representation, expected)

    def test_uhd_hoa_render_uses_only_adapted_planes(self):
        self.require("dts_uhd_objects", minor=30)
        self.require("scene_render")

        def render(renderer, frames):
            blocks = [renderer.process(frame) for frame in frames]
            tail = renderer.drain()
            if tail is not None:
                blocks.append(tail)
            renderer.reset(0)
            return blocks

        # An independent first-order AmbiX frame contains just W, Y, Z, X.
        # It has no encoded planes and no object gain track.
        components = tuple(ooa.scene.HoaComponent(n, m) for n, m in ((0, 0), (1, -1), (1, 0), (1, 1)))
        field = ooa.scene.Element(1, "hoa", (1, 2, 3, 4), (), hoa_components=components, hoa_normalization="sn3d")
        reference = [ooa.scene.SceneFrame(0, 48000, start, 1024, (None, None), field.signal_ids,
                                          self.hoa_reference("hoa-matrix", start)[1], (field,))
                     for start in (0, 1024, 2048)]
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            a, b, c = reader.decode([self.hoa["hoa-matrix"]])
        with a, b, c:
            layouts = ["5.1.2", "binaural"] if self.features["scene_binaural"] else ["5.1.2"]
            for layout in layouts:
                with self.subTest(layout=layout), self.library.renderer(layout, sample_rate=48000) as renderer:
                    expected = render(renderer, reference)
                    self.assertTrue(any(any(plane) for block in expected for plane in block.planes))
                    self.assertEqual(render(renderer, (a, b, c)), expected)
                    self.assertEqual(render(renderer, (f.copy() for f in (a, b, c))), expected)

    def test_uhd_static_metadata_and_unprocessed_pcm(self):
        self.require("dts_uhd_objects", minor=37)
        from ooa.dts import DtsUhdMeasurement, DtsUhdStaticMetadata
        nominal = (DtsUhdMeasurement(28, 1, 3, -24), DtsUhdMeasurement(11, 2, 2, -29.5),
                   DtsUhdMeasurement(41, 3, 1, -20.5))
        extended = (DtsUhdMeasurement(32, 1, 4, -23), DtsUhdMeasurement(0, 10, 5, -40))
        presets, custom = uhd_drc_profiles()
        first = DtsUhdStaticMetadata(0, 2, 3, 1, update=True, reused=False, complete=False, nominal=True,
                                     measurement_count=3, offline=None, measurements=nominal[:1], profiles=())
        second = replace(first, packets_received=2, complete=True, measurements=nominal, profiles=presets)
        reused = replace(second, packets_received=1, update=False, reused=True)
        changed = replace(first, packet_bytes=7, nominal=False, measurement_count=2, measurements=extended[:1])
        final = replace(changed, packets_received=2, complete=True, offline=True,
                        measurements=extended, profiles=custom)
        expected = (first, second, reused, replace(reused, packets_received=2), changed, final, final)
        data = self.static_metadata
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            records = self.collect_dts(reader.decode(data[i:i + 17] for i in range(0, len(data), 17)))
        # Both measurements and nested DRC arrays must survive native frame release.
        self.assertEqual([meta.uhd_static_metadata for _, meta, _ in records], [(entry,) for entry in expected])
        wave = array.array("f", ((-1 if i & 1 else 1) * (1000 + i) / 32768 for i in range(7 * 1024)))
        self.assertEqual(concatenate(scene for _, _, scene in records), [wave])
        if self.features["scene_render"]:
            with self.library.renderer("5.1", sample_rate=48000) as renderer:
                output = concatenate(renderer.process(scene) for _, _, scene in records)
            self.assertEqual(len(output), 6)
            for ch, plane in enumerate(output):
                self.assertEqual(len(plane), len(wave))
                self.assertLess(max(abs(v - (x if ch == 2 else 0)) for v, x in zip(plane, wave)), 1e-6)
        # A clone continues the first packet. After reset the unflagged set needs reassembly.
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            with next(reader.decode([data])), reader.clone(0) as branch:
                reader.reset()
                self.assertEqual(self.collect_dts(branch.decode([])), records[1:])
                cold = self.collect_dts(reader.decode([data[records[2][0]:]]))
                self.assertEqual(cold[0][1].uhd_static_metadata, (replace(first, update=False),))
                self.assertEqual(cold[1][1].uhd_static_metadata, (replace(second, update=False),))

    def test_uhd_playback_preserves_source_and_applies_instant_curve(self):
        self.require("dts_uhd_objects", minor=38)
        self.require("scene_render")
        with self.library.dts_reader(presentation="uhd_objects") as reader, self.library.renderer(
                "5.1", sample_rate=48000, dts_target_loudness=-27, dts_drc="low") as playback, \
                self.library.renderer("5.1", sample_rate=48000) as raw:
            samples = 0
            for au, frame in enumerate(reader.decode([self.instant])):
                with frame:
                    block = playback.process(frame)
                    untouched = raw.process(frame)
                    wave, = frame.copy().planes
                self.assertIsNone(untouched.dts_playback)
                self.assertEqual(untouched.planes[2], wave)
                samples += len(wave)
                # Curve 11482 leaves levels from -5 to +10 dB unchanged.
                measured = -24 if au < 4 else -32
                gains = []
                for i, sample in enumerate(wave):
                    x = 20 * math.log10(abs(sample)) - measured
                    down = max(x - 10, 0)
                    drc = -.75 * min(down, 5) - .875 * max(0, down - 5) - .875 * max(-25, min(0, x + 5))
                    gains.append(drc)
                    expected = sample * 10 ** ((-27 - measured + drc) / 20)
                    self.assertAlmostEqual(block.planes[2][i], expected, delta=1e-6)
                report = block.dts_playback
                self.assertEqual((report.drc, report.drc_status, report.curve_index, report.custom_smoothing),
                                 ("low", "applied", 15, False))
                self.assertEqual((report.measured_loudness, report.normalization_db), (measured, -27 - measured))
                self.assertAlmostEqual(report.drc_min_db, min(gains), delta=1e-5)
                self.assertAlmostEqual(report.drc_max_db, max(gains), delta=1e-5)
            self.assertEqual(samples, 8192)

    def test_uhd_playback_precedes_decorrelator_delay(self):
        self.require("dts_uhd_objects", minor=38)
        self.require("scene_render")
        options = dict(sample_rate=48000, dts_target_loudness=-27, dts_drc="low")
        with self.library.dts_reader(presentation="uhd_objects") as reader, \
                self.library.renderer("5.1", **options) as direct, \
                self.library.renderer("5.1", decorrelate=True, **options) as delayed:
            reference, output = [], []
            for frame in reader.decode([self.instant]):
                with frame:
                    reference.append(direct.process(frame))
                    output.append(delayed.process(frame))
                self.assertEqual(output[-1].dts_playback, reference[-1].dts_playback)
            # AU 4 changes the reference while 255 samples from AU 3 are still in flight.
            self.assertEqual([b.dts_playback.normalization_db for b in reference], [-3] * 4 + [5] * 4)
            tail = delayed.drain()
            self.assertIsNone(tail.dts_playback)
            output.append(tail)
            self.assertIsNone(delayed.drain())
            self.assertEqual((delayed.delay_samples, tail.sample_count), (255, 511))
            prefix = array.array("f", [0]) * delayed.delay_samples
            suffix = array.array("f", [0]) * (tail.sample_count - delayed.delay_samples)
            for original, actual in zip(concatenate(reference), concatenate(output)):
                self.assertEqual(actual, prefix + original + suffix)

    def test_uhd_playback_uses_selected_presentation(self):
        self.require("dts_uhd_objects", minor=38)
        self.require("scene_render")
        from ooa.dts import UhdAdjustment
        from ooa.render import DtsPlaybackInfo
        with self.library.dts_reader(presentation="uhd_objects", uhd_presentation=1,
                                     uhd_adjustments=[UhdAdjustment(7, gain_db=-6)]) as reader, \
                self.library.renderer("5.1", sample_rate=48000, dts_target_loudness=-24) as renderer, \
                self.library.renderer("5.1", sample_rate=48000, dts_drc="low") as linked:
            blocks = []
            for frame in reader.decode([self.dependent]):
                with frame:
                    blocks.append(renderer.process(frame))
                    compressed = linked.process(frame)
                    # Object 7 is 6 dB below 11. A shared detector preserves their relative level.
                    left, _, centre = compressed.planes[:3]
                    self.assertLess(max(abs(front * 10 ** (-6 / 20) - mid)
                                        for front, mid in zip(left, centre)), 1e-6)
                    if not compressed.start_sample:
                        self.assertGreater(compressed.dts_playback.drc_max_db, 0)
            self.assertEqual(len(blocks), 8)
            for block in blocks:
                self.assertEqual(block.dts_playback, DtsPlaybackInfo(1, "off", "disabled", -18, -6, 0, 0))
                for ch, gain in ((0, -6), (2, -12)):
                    for i, v in enumerate(block.planes[ch], block.start_sample):
                        sample = (-1 if i & 1 else 1) * (1000 + i) / 32768
                        self.assertAlmostEqual(v, sample * 10 ** (gain / 20), delta=1e-6)

    def test_uhd_playback_rejects_missing_programme_identity(self):
        self.require("dts_uhd_objects", minor=38)
        self.require("scene_render")
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[7]) as reader, \
                self.library.dts_reader(presentation="uhd_objects") as selected, \
                self.library.renderer("5.1", sample_rate=48000, dts_drc="low") as renderer:
            with next(reader.decode([self.instant])) as subset, next(selected.decode([self.instant])) as whole:
                for frame in (subset, whole.copy()):
                    with self.assertRaises(ooa.Error) as missing:
                        renderer.process(frame)
                    self.assertEqual(missing.exception.status_name, "unsupported")
                if adm_fixtures is not None and self.features["adm_read"]:
                    with self.library.adm_reader(adm_fixtures / "cartesian.wav", epoch=0) as adm, \
                            adm.read_native() as native, self.assertRaises(ooa.Error) as wrong_codec:
                        renderer.process(native)
                    self.assertEqual(wrong_codec.exception.status_name, "unsupported")
                self.assertEqual(renderer.process(whole).dts_playback.drc_status, "applied")

    def test_uhd_playback_reports_and_history(self):
        self.require("dts_uhd_objects", minor=38)
        self.require("scene_render")
        from ooa.render import DtsPlaybackInfo
        with self.library.dts_reader(presentation="uhd_objects") as reader, \
                self.library.renderer("5.1", sample_rate=48000, dts_drc="medium") as renderer:
            reports = []
            for frame in reader.decode([self.static_metadata]):
                with frame:
                    reports.append(renderer.process(frame).dts_playback)
            pending = DtsPlaybackInfo(0, "medium", "pending", -24, 0, 0, 0)
            preset = replace(pending, drc_status="preset", curve_index=5)
            updated = replace(pending, measured_loudness=-23)
            none = replace(updated, drc_status="none", curve_index=0)
            self.assertEqual(reports, [pending, preset, preset, preset, updated, none, none])
        layouts = ["5.1", "binaural"] if self.features["scene_binaural"] else ["5.1"]
        for layout in layouts:
            with self.subTest(layout=layout), self.library.dts_reader(presentation="uhd_objects") as reader, \
                    self.library.renderer(layout, sample_rate=48000, cloneable=True, dts_drc="low") as renderer:
                frames = list(reader.decode([self.playback]))
                rendered = [renderer.process(f) for f in frames[:6]]
                with renderer.clone(0) as branch:
                    rendered.extend(renderer.process(f) for f in frames[6:])
                    self.assertEqual([branch.process(f) for f in frames[6:]], rendered[6:])
                    tail = renderer.drain()
                    self.assertEqual(branch.drain(), tail)
                    if layout == "binaural":
                        self.assertIsNone(tail.dts_playback)
                self.assertTrue(all(b.dts_playback.custom_smoothing for b in rendered))
                renderer.reset(0)
                for frame, expected in zip(frames, rendered):
                    with frame:
                        self.assertEqual(renderer.process(frame), expected)

    def test_uhd_object_metadata_and_adjustments(self):
        self.require("dts_uhd_objects", minor=36)
        from ooa.dts import DtsUhdObject, UhdAdjustment
        # Both streams carry identical XLL data and inherit the authored fields for two AUs.
        interactive = DtsUhdObject(7, 0, 6, 5, loudness_code=0, integrated_loudness=-61,
                                   match_replaced=True, match_similar=False, interactive=True, limits_present=True,
                                   max_boost_db=12, max_attenuation_db=200,
                                   max_azimuth_delta=45, max_elevation_delta=30)
        fixed = DtsUhdObject(7, 0, 6, 5, loudness_code=63, integrated_loudness=0,
                             match_replaced=False, match_similar=True)
        half = -20 * math.log10(2)
        original = array.array("f", ((-1 if i & 1 else 1) * (1000 + i) / 32768 for i in range(3072)))
        for data, obj, adjustments, channel, gain in (
                (self.loudness, fixed, None, 2, 1),
                (self.interaction, interactive, None, 2, 1),
                (self.interaction, interactive, [UhdAdjustment(223, -200), UhdAdjustment(7, half, 30)], 0, .5),
                (self.interaction, interactive, [UhdAdjustment(7, -200)], 2, 0)):
            with self.subTest(adjustments=adjustments, code=obj.loudness_code), self.library.dts_reader(
                    presentation="uhd_objects", uhd_presentation=0,
                    uhd_adjustments=iter(adjustments) if adjustments else None) as reader:
                records = self.collect_dts(reader.decode(data[i:i + 61] for i in range(0, len(data), 61)))
                self.assertEqual(len(records), 3)
                reader.close()
                for au, (_, meta, scene) in enumerate(records):
                    self.assertEqual(meta.uhd_objects, (obj,))
                    self.assertEqual(meta.uhd_presentation_index, 0)
                    self.assertEqual(scene.start_sample, 1024 * au)
                    wave, = scene.planes
                    self.assertEqual(wave, original[au * 1024:(au + 1) * 1024])
                    self.assertAlmostEqual(scene.updates[0].first.gain, gain)
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=48000) as renderer:
                        audio = concatenate(renderer.process(s) for _, _, s in records)
                    self.assertEqual(len(audio), 6)
                    for ch, plane in enumerate(audio):
                        self.assertEqual(len(plane), len(original))
                        level = gain if ch == channel else 0
                        self.assertLess(max(abs(v - level * x) for v, x in zip(plane, original)), 1e-6)

    def test_uhd_adjustments_check_stream_limits_on_activation(self):
        self.require("dts_uhd_objects", minor=36)
        from ooa.dts import UhdAdjustment
        options = dict(presentation="uhd_objects", object_ids=[7],
                       uhd_adjustments=[UhdAdjustment(7, elevation_delta=30)])
        with self.library.dts_reader(**options) as reader:
            with next(reader.decode([self.interaction])) as first, reader.clone(0) as branch:
                self.assertAlmostEqual(first.copy().updates[0].first.position[2], .5)
                reader.reset()
                with self.assertRaises(ooa.Error) as denied:
                    reader.push(self.loudness)
                self.assertEqual(denied.exception.status_name, "invalid_argument")
                records = self.collect_dts(branch.decode([]))
                self.assertEqual(len(records), 2)
                for _, meta, scene in records:
                    self.assertEqual(meta.uhd_objects, first.dts_info().uhd_objects)
                    self.assertAlmostEqual(scene.updates[0].first.position[2], .5)
        with self.library.dts_reader(presentation="uhd_objects",
                                     uhd_adjustments=[UhdAdjustment(7, azimuth_delta=46)]) as reader:
            with self.assertRaises(ooa.Error) as limited:
                reader.push(self.interaction)
            self.assertEqual(limited.exception.status_name, "invalid_argument")
        # Selecting group 224 exposes object 12 at AU 2, then activates it at AU 3.
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[224], uhd_scale="table_25",
                                     uhd_adjustments=[UhdAdjustment(12, gain_db=3)]) as reader:
            frames = reader.decode([self.late])
            with next(frames), next(frames), next(frames) as third:
                meta = third.dts_info()
                self.assertEqual({o.object_id: o.presentation_index for o in meta.uhd_objects}, {11: 1, 12: 1, 21: 1})
                self.assertNotIn(12, meta.active_ids)
            with self.assertRaises(ooa.Error) as denied:
                next(frames)
            self.assertEqual((denied.exception.status_name, denied.exception.diagnostic["access_unit"]),
                             ("invalid_argument", 3))

    @staticmethod
    def uhd_object_waveform(channel, start, count):
        magnitude = (3000, 9000)[channel]
        return array.array("f", ((-1 if (i >> channel) & 1 else 1) * (magnitude + i) / 32768
                                 for i in range(start, start + count)))

    def test_uhd_waveforms_follow_object_navigation_and_timed_positions(self):
        self.require("dts_uhd_objects")
        options = dict(presentation="uhd_objects", epoch=9, start_sample=-512, source_byte_offset=83)
        size = len(self.objects) // 2
        with self.library.dts_reader(**options) as reader:
            chunks = (self.objects[i:i + 113] for i in range(0, len(self.objects), 113))
            frames = list(reader.decode(chunks))
        with self.library.dts_reader(**options, input_mode="access_unit") as reader:
            packets = list(reader.decode([self.objects[:size], self.objects[size:]]))
        self.assertEqual((len(frames), len(packets)), (2, 2))
        # Chunk 3 holds two 16-bit signals. Object 7 uses its second waveform, object 11 its first.
        signal0, signal1 = 1 + 3 * 256, 2 + 3 * 256
        object7, object11 = 1 + 7 * 256, 1 + 11 * 256
        for n, (frame, packet) in enumerate(zip(frames, packets)):
            with frame, packet:
                scene = frame.copy()
                self.assertEqual(packet.copy(), scene)
                ids = (7, 11) if self.library.abi >= (1, 11) else None
                expected_info = ooa.dts.DtsInfo("uhd_xll", False, False, size, ids, ids)
                if self.library.abi >= (1, 122) and hasattr(ooa.dts, "DtsUhdClock"):
                    expected_info = replace(expected_info, uhd_clock=ooa.dts.DtsUhdClock(48000, 1024, True, None))
                if self.library.abi >= (1, 28):
                    expected_info = replace(expected_info, uhd_presentation_count=1, uhd_selectable_indices=(0,),
                                            uhd_presentation_indices=(0,), uhd_presentation_index=0,
                                            uhd_waveform_count=2)
                if self.library.abi >= (1, 30):
                    expected_info = replace(expected_info, uhd_default_representation=6)
                if self.library.abi >= (1, 31):
                    expected_info = replace(expected_info, uhd_default_channel_mask=0)
                if self.library.abi >= (1, 36):
                    objects = tuple(ooa.dts.DtsUhdObject(i, 0, object_type=0, importance=7) for i in ids)
                    expected_info = replace(expected_info, uhd_objects=objects)
                self.assertEqual(frame.dts_info(), expected_info)
                self.assertEqual(frame.info().source_byte_offset, 83 + n * size)
                start = n * 1024 - 512
                self.assertEqual((scene.epoch, scene.start_sample, scene.sample_count, scene.sample_rate),
                                 (9, start, 1024, 48000))
                for channel, signal in enumerate((signal0, signal1)):
                    self.assertEqual(scene.plane(signal), self.uhd_object_waveform(channel, 0, 1024))
                self.assertEqual({e.id: (e.kind, e.signal_ids) for e in scene.elements},
                                 {object7: ("object", (signal1,)), object11: ("object", (signal0,))})
                self.assertTrue(all(e.gain_smoothing == 0 for e in scene.elements))
                for element, first_x, gain in ((object7, -0.5, 1), (object11, 0.5, 23170 / 32768)):
                    changes = [u for u in scene.updates if u.element_id == element]
                    self.assertEqual([(u.activation, u.begin_sample, u.end_sample) for u in changes],
                                     [("initial", start, start), ("update", start + 512, start + 512)])
                    for change, x in zip(changes, (first_x, -first_x)):
                        self.assertAlmostEqual(change.first.position[0], x)
                        self.assertEqual(change.first.gain, gain)
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=48000, epoch=9) as renderer:
                        audio = renderer.process(frame)
                    self.assertEqual((audio.start_sample, audio.sample_count, len(audio.planes)), (start, 1024, 6))
                    left = scene.plane(signal1)
                    right = array.array("f", (v * (23170 / 32768) for v in scene.plane(signal0)))
                    front = (left[:512] + right[512:], right[:512] + left[512:])
                    for actual, expected in zip(audio.planes[:2], front):
                        self.assertLess(max(abs(a - b) for a, b in zip(actual, expected)), 1e-6)
                    self.assertLess(max(abs(v) for plane in audio.planes[2:] for v in plane), 1e-6)

    def test_uhd_pbr_delivery_and_timing(self):
        self.require("dts_uhd_objects", minor=39)
        from ooa.dts import DtsUhdPbr
        for rate, (stream, plain) in self.uhd_pbr.items():
            count = 512 * (rate // 48000)
            origin = 2**35 + 7
            options = dict(presentation="uhd_objects", start_sample=-3 * count, source_byte_offset=origin)
            with self.subTest(rate=rate), self.library.dts_reader(**options) as reader:
                reference = self.collect_dts(reader.decode([plain]))
                reader.reset(epoch=0, start_sample=-3 * count, source_byte_offset=origin)
                frames = list(reader.decode(stream[i:i + 59] for i in range(0, len(stream), 59)))
                self.assertEqual((len(frames), len(reference)), (8, 8))
                reader.close()
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=rate) as renderer:
                        # An empty scene still needs a full destination. Retry it on the same renderer.
                        statuses = []

                        def render_first(buffer, result):
                            status = ooa.render._call(self.library, "renderer_process", renderer._live(),
                                                      frames[0].handle(), buffer, result)
                            statuses.append(status)
                            return status

                        first = ooa.render.render_call(self.library, 6, count - 1, render_first, self.fail)
                        self.assertEqual(statuses, [ooa.render.BUFFER_TOO_SMALL, ooa.OK])
                        output = [first] + [renderer.process(f) for f in frames[1:]]
                    self.assertEqual([b.start_sample for b in output], [(i - 3) * count for i in range(8)])
                    for block in output[:3]:
                        self.assertEqual(block.sample_count, count)
                        self.assertFalse(any(any(p) for p in block.planes))
                    with self.library.renderer("5.1", sample_rate=rate) as renderer:
                        self.assertEqual(output[3:], [renderer.process(s) for _, _, s in reference[3:]])
                # Logical XLL lengths for AUs 3 through 7. The last physical payload is just four bytes.
                au3, au4, au5, au6, au7 = (2080,) * 5 if rate == 48000 else (7012, 7076, 7140, 7328, 7652)
                offsets = (None, 8, None, au3 - 512, au4 - 12, None, 0, None)
                delays = (None, 2, None, 1, 1, None, 0, None)
                sent = (12, 16, 504, au3 - 512 + 12, au4 - 12 + 1024, au5 - 1024, au6 + au7 - 4, 4)
                buffered = (0, 8, 512, 12, 1024, 0, au7 - 4, 0)
                position = origin
                for i, (frame, (_, ref, original)) in enumerate(zip(frames, reference)):
                    with frame:
                        info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    self.assertIsNone(ref.uhd_pbr)
                    if self.library.abi >= (1, 122) and hasattr(ooa.dts, "DtsUhdClock"):
                        self.assertEqual(meta.uhd_clock, ooa.dts.DtsUhdClock(48000, 512, i % 2 == 0, None))
                        self.assertEqual(meta.uhd_clock, ref.uhd_clock)
                    self.assertEqual(meta.uhd_pbr, DtsUhdPbr(offsets[i] is not None, offsets[i], delays[i],
                                                             131072 if i else None, sent[i], buffered[i], i < 3))
                    self.assertEqual((info.access_unit, info.source_byte_offset), (i, position))
                    if not i and self.features.get("dts_uhd_sync"):
                        # The first physical AU contains only 12 XLL bytes, well
                        # before the first audible AU after the PBR delay.
                        found = self.library.dts_uhd_find_sync(stream)
                        self.assertEqual((found.status, found.offset, found.frame_bytes, found.full_channel),
                                         (ooa.OK, 0, meta.access_unit_bytes, False))
                        self.assertEqual((found.sample_rate, found.sample_count), (rate, count))
                    position += meta.access_unit_bytes
                    self.assertEqual((scene.start_sample, scene.sample_count, scene.sample_rate),
                                     ((i - 3) * count, count, rate))
                    self.assertEqual((meta.active_ids, meta.uhd_objects, meta.uhd_presentation_indices),
                                     ((7, 11), ref.uhd_objects, (0,)))
                    self.assertFalse(meta.xll_muted)
                    self.assertEqual((info.base_decoded, info.scene_bound, meta.uhd_waveform_count),
                                     (0, 0, 0) if i < 3 else (1, 1, 2))
                    if i < 3:
                        self.assertEqual((scene.planes, scene.elements, scene.updates), ((), (), ()))
                    else:
                        self.assertEqual(scene, original)
                self.assertEqual(position - origin, len(stream))

    def test_uhd_pbr_recovery_after_loss(self):
        require_uhd_boundary(self.library)
        origin = (1 << 34) + 9
        for rate, (stream, plain) in self.uhd_pbr.items():
            with self.library.dts_reader(presentation="uhd_objects") as reader:
                reference = self.collect_dts(reader.decode([plain]))
                reader.reset()
                offsets = [pos for pos, _, _ in self.collect_dts(reader.decode([stream]))]
                step = 512 * (rate // 48000)
                # Only the fixture and the reference know where the loss occurred.
                cases = ((2, 8, 4), (4, 4, 5), (6, 4, 6), (6, offsets[6] - offsets[5], 6),
                         (4, offsets[4] - offsets[2] - 52, 5))
                for target, lost, first_pcm in cases:
                    pos = offsets[target] - lost
                    damaged = stream[:pos] + stream[offsets[target]:]
                    for chunk in (13, len(damaged)):
                        with self.subTest(rate=rate, target=target, lost=lost, chunk=chunk):
                            reader.reset(source_byte_offset=origin)
                            base = origin
                            source = io.BytesIO(damaged)
                            chunks = iter(lambda: source.read(chunk), b"")
                            window = bytearray()

                            def feed():
                                for block in chunks:
                                    window.extend(block)
                                    yield block

                            with self.assertRaises(ooa.Error) as failure:
                                for frame in reader.decode(feed()):
                                    with frame:
                                        delivered = frame.info().source_byte_offset
                                    del window[:delivered - base]
                                    base = delivered
                            self.assertEqual(failure.exception.status_name, "corrupt")
                            # Resume the same forward-only input from the retained
                            # window. Only the diagnostic supplies the old boundary.
                            boundary = failure.exception.diagnostic["byte"]
                            eof = False
                            while True:
                                sync = self.library.dts_uhd_find_sync(
                                    window, expected_offset=max(0, boundary - base), at_end=eof)
                                if sync.status != ooa.NEED_INPUT:
                                    break
                                self.assertFalse(eof)
                                del window[:sync.offset]
                                base += sync.offset
                                block = next(chunks, b"")
                                eof = not block
                                window.extend(block)
                            found = base + sync.offset
                            self.assertEqual((sync.status, found), (ooa.OK, origin + pos))
                            # The test clock supplies the target timestamp independently.
                            reader.reset(epoch=0, start_sample=target * step, source_byte_offset=found)
                            resumed = self.collect_dts(reader.decode(chain([window[sync.offset:]], chunks)))
                            self.assertEqual(len(resumed), 8 - target)
                            for i, (offset, info, scene) in enumerate(resumed, target):
                                self.assertEqual((offset, scene.start_sample), (origin + offsets[i] - lost, i * step))
                                self.assertEqual(info.uhd_pbr.muted, i < first_pcm)
                                if i < first_pcm:
                                    self.assertEqual((scene.planes, scene.sample_count), ((), step))
                                else:
                                    self.assertEqual(scene, reference[i][2])

    def test_uhd_pbr_clone_reset_and_cut(self):
        self.require("dts_uhd_objects", minor=39)
        stream, plain = self.uhd_pbr[48000]
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            reference = self.collect_dts(reader.decode([stream]))
            # Both the native queue and the Python iterator's partial AU belong to the snapshot.
            for n in (2, 7):
                reader.reset(epoch=0)
                offset, meta, _ = reference[n]
                cut = offset + meta.access_unit_bytes - 1
                iterator = reader.decode([stream[:cut]])
                for _ in range(n):
                    next(iterator).release()
                with reader.clone(0) as branch:
                    reader.reset()
                    with next(reader.decode([plain])) as ordinary:
                        self.assertIsNone(ordinary.dts_info().uhd_pbr)
                    self.assertEqual(self.collect_dts(branch.decode([stream[cut:]])), reference[n:])
            reader.reset(epoch=0)
            deadline = reference[3][0]
            with self.assertRaises(ooa.Error) as eof:
                self.collect_dts(reader.decode([stream[:deadline]]))
            diag = eof.exception.diagnostic
            self.assertEqual((eof.exception.status_name, diag["access_unit"], diag["sample"], diag["byte"]),
                             ("truncated", 3, 3 * 512, deadline))
            reader.reset(epoch=0)
            # The prefetched bytes of AU 7 have no time interval of their own.
            self.assertEqual(self.collect_dts(reader.decode([stream[:reference[7][0]]])), reference[:7])

    def test_uhd_fourfold_clock_and_frame_copy(self):
        self.require("dts_uhd_objects")
        origin = (1 << 34) + 37  # PCM clock, deliberately off the 2,048-sample grid.
        for (rate, count), data in self.fourfold.items():
            with self.subTest(rate=rate, samples=count):
                with self.library.dts_reader(presentation="uhd_objects", start_sample=origin) as reader:
                    frames = list(reader.decode(data[i:i + 379] for i in range(0, len(data), 379)))
                self.assertEqual(len(frames), 1 if count == 16384 else 2)
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=rate) as renderer:
                        native = [renderer.process(f) for f in frames]
                if self.features["scene_binaural"] and count == 16384:
                    with self.library.renderer("binaural", sample_rate=48000) as ears:
                        with self.assertRaises(ooa.Error) as err:
                            ears.process(frames[0])
                    self.assertEqual(err.exception.status_name, "invalid_argument")
                # Release the native frames before checking the Python-owned planes and updates.
                copies = self.collect_dts(frames)
                for au, (_, meta, scene) in enumerate(copies):
                    start = origin + au * count
                    self.assertEqual((scene.sample_rate, scene.start_sample, scene.sample_count), (rate, start, count))
                    self.assertEqual((meta.profile, meta.active_ids, meta.uhd_waveform_count), ("uhd_xll", (7, 11), 2))
                    self.assertEqual({e.id: e.signal_ids for e in scene.elements}, {1793: (770,), 2817: (769,)})
                    for ch, signal in enumerate((769, 770)):
                        self.assertEqual(scene.plane(signal), self.uhd_object_waveform(ch, au * count, count))
                    for element in scene.elements:
                        times = [u.begin_sample for u in scene.updates if u.element_id == element.id]
                        self.assertEqual(times, list(range(start, start + count, 2048)))
                if self.features["scene_render"]:
                    with self.library.renderer("5.1", sample_rate=rate) as renderer:
                        self.assertEqual([renderer.process(s) for _, _, s in copies], native)

    def test_uhd_clone_in_partial_predictive_frame(self):
        self.require("dts_uhd_objects")
        base, epoch = (1 << 35) + 3, (1 << 64) - 1
        with self.library.dts_reader(presentation="uhd_objects", epoch=4, start_sample=-123,
                                     source_byte_offset=base) as reader:
            used, first = reader.push(self.smooth)
            with first:
                split = first.dts_info().access_unit_bytes
            cut = split + 13
            self.assertEqual(reader.push(self.smooth[used:cut]), (cut - used, None))
            with self.assertRaises(ValueError):
                reader.clone(1 << 64)
            branch = reader.clone(epoch)
            self.addCleanup(branch.close)
            second, = reader.decode([self.smooth[cut:]])
            with second:
                expected = second.copy()
            self.assertEqual(expected.epoch, 4)
            with self.assertRaises(ooa.Error) as failure:
                reader.clone(8)
            self.assertEqual(failure.exception.status_name, "invalid_state")
        with self.assertRaises(ooa.ClosedError):
            reader.clone(5)
        with branch:
            second, = branch.decode((self.smooth[cut:-1], self.smooth[-1:]))
            branch.reset()
            self.assertEqual(branch.epoch, 0)
        with second:
            info = second.info()
            self.assertEqual((info.epoch, info.start_sample, info.access_unit, info.source_byte_offset),
                             (epoch, 512 - 123, 1, base + split))
            self.assertEqual(second.copy(), replace(expected, epoch=epoch))

    def test_uhd_clone_keeps_only_the_paused_chunk(self):
        self.require("dts_uhd_objects")
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            frames = reader.decode([self.smooth, self.objects])
            with next(frames):
                branch = reader.clone(42)
                self.addCleanup(branch.close)
            with self.assertRaises(RuntimeError):
                next(reader.decode([self.objects]))
            with next(frames) as second:
                expected = replace(second.copy(), epoch=42)
            reader.reset()
            self.assertEqual(list(frames), [])
        with branch, branch.clone(43) as manual:
            second, = branch.decode([])
            with second:
                self.assertEqual(second.copy(), expected)
            used, pending = manual.push(self.objects)
            self.assertEqual(used, 0)
            with pending:
                self.assertEqual(pending.copy(), replace(expected, epoch=43))
            with next(manual.decode([self.objects])) as third:
                self.assertEqual((third.info().access_unit, third.info().start_sample), (2, 1024))

    def test_uhd_multipoint_copy_preserves_shared_signal(self):
        self.require("dts_uhd_objects")
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            first, second = reader.decode([self.multipoint])
        with first, second:
            for frame in (first, second):
                scene = frame.copy()
                self.assertEqual(scene.signal_ids, (769, 770))
                shared = 1 + 7 * 256
                self.assertEqual({e.id: e.signal_ids for e in scene.elements},
                                 {shared: (770,), shared + 1: (770,), shared + 2: (770,), 1 + 11 * 256: (769,)})
                with ooa.render.create_native(self.library, scene) as rebuilt:
                    self.assertEqual(rebuilt.copy(), scene)

    def test_uhd_selectable_presentations(self):
        self.require("dts_uhd_objects", minor=28)
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            default = self.collect_dts(reader.decode([self.presentations]))
        self.assertEqual(len(default), 4)
        packets = [self.presentations[offset:offset + info.access_unit_bytes] for offset, info, _ in default]
        with self.library.dts_reader(presentation="uhd_objects", uhd_presentation=0,
                                     input_mode="access_unit") as reader:
            self.assertEqual(self.collect_dts(reader.decode(packets)), default)
        with self.library.dts_reader(presentation="uhd_objects", uhd_presentation=31,
                                     input_mode="access_unit") as reader:
            with self.assertRaises(ooa.Error) as missing:
                reader.push(packets[0])
            self.assertEqual(missing.exception.status_name, "unsupported")

        # AP 0 supplies a shared waveform to AP 1. Its two object IDs
        # change order halfway through the sequence. AP 2 stands alone.
        for options, selected, included, ids, signals, activities in (
                ({}, 1, (0, 1), (7, 11, 15), (769, 770), ((7, 15), (11, 15)) * 2),
                ({"uhd_presentation": 1}, 2, (2,), (21,), (770,), ((21,),) * 4),
                ({"object_ids": [7, 21]}, None, (0, 2), (7, 11, 15, 21), (769, 770), ((7, 21),) * 4),
                ({"object_ids": [1]}, None, (), (7, 11, 15, 21), (769, 770), ((),) * 4)):
            with self.subTest(options=options), self.library.dts_reader(
                    presentation="uhd_objects", uhd_source_index="count", uhd_scale="table_25", **options) as reader:
                records = self.collect_dts(reader.decode([self.presentations]))
                self.assertEqual(len(records), 4)
                for au, (_, meta, scene) in enumerate(records):
                    self.assertEqual((meta.uhd_presentation_count, meta.uhd_selectable_indices), (3, (1, 2)))
                    self.assertEqual((meta.uhd_presentation_index, meta.uhd_presentation_indices), (selected, included))
                    self.assertEqual(meta.uhd_waveform_count, 2)
                    self.assertCountEqual(scene.signal_ids, signals)
                    active = activities[au]
                    self.assertEqual((meta.available_ids, meta.active_ids), (ids, active))
                    self.assertEqual({e.id: e.signal_ids for e in scene.elements},
                                     {1 + 256 * i: (769 if i == 15 else 770,) for i in active})
                    for signal in signals:
                        channel = signal - 769
                        base = 9000 if channel else 3000
                        wave = array.array("f", ((-1 if (i >> channel) & 1 else 1) * (base + i) / 32768
                                                 for i in range(512 * au, 512 * (au + 1))))
                        self.assertEqual(scene.plane(signal), wave)
                reader.reset(epoch=3)
                with next(reader.decode([self.presentations])), reader.clone(0) as branch:
                    reader.close()
                    self.assertEqual(self.collect_dts(branch.decode([])), records[1:])

    def test_uhd_late_object_and_group_prediction(self):
        self.require("dts_uhd_objects", minor=28)
        # AP1 initially contributes packed IDs only. Its static centre (12)
        # rejoins the catalogue when this AP first participates at AU 2.
        base = (7, 9, 11, 12)
        full = base + (21, 224)
        catalogue = (base, (7, 9, 11), full, full, base, full)
        # ID -> (signal, azimuth, gain, smoothing). The FR update occurs
        # before the first group definition and the FL update in the gap.
        q = 23170 / 32768
        centre = (769, 0, 1, 0)
        surround = (769, 110, 1, 0)
        cases = {
            21: {2: {21: surround}, 3: {21: surround}, 5: {21: (770, 0, q, 0)}},
            224: {2: {11: (770, 30, q, 0.9978)}, 3: {12: centre},
                  5: {11: (770, -30, 1, 0.9978), 12: centre}},
        }
        for requested, updates in cases.items():
            with self.subTest(requested=requested), self.library.dts_reader(
                    presentation="uhd_objects", object_ids=[requested], uhd_scale="table_25") as reader:
                frames = self.collect_dts(reader.decode([self.late]))
                self.assertEqual(len(frames), 6)
                for au, (_, meta, scene) in enumerate(frames):
                    expected = updates.get(au, {})
                    active = tuple(expected) + ((224,) if expected and requested == 224 else ())
                    self.assertEqual((meta.available_ids, meta.active_ids), (catalogue[au], active))
                    self.assertEqual(meta.uhd_presentation_indices, (1,) if expected else ())
                    self.assertEqual(meta.uhd_scale_codes, (None, None, None, 19 if expected else None))
                    self.assertEqual(tuple(c for c, _ in scene.output_gains), (2, 5, 7, 11) if expected else ())
                    for _, gain in scene.output_gains:
                        self.assertAlmostEqual(gain, 10 ** (-6 / 20), places=12)
                    self.assertEqual((scene.start_sample, scene.sample_count), (au * 512, 512))
                    self.assertEqual(scene.signal_ids, (769, 770))
                    elements = {e.id >> 8: (e.signal_ids, e.gain_smoothing) for e in scene.elements}
                    self.assertEqual(elements, {i: ((wave,), smoothing)
                                                for i, (wave, _, _, smoothing) in expected.items()})
                    states = {u.element_id >> 8: u.first for u in scene.updates}
                    self.assertEqual(states.keys(), expected.keys())
                    for i, (_, azimuth, level, _) in expected.items():
                        angle = math.radians(azimuth)
                        self.assertLess(math.dist(states[i].position, (math.sin(angle), math.cos(angle), 0)), 1e-6)
                        self.assertEqual(states[i].gain, level)

    def test_uhd_late_presentation_clone_and_scale_activation(self):
        self.require("dts_uhd_objects", minor=28)
        # The ordinal path follows AP1 from sync. Its default objects are
        # precisely the ones requested below whenever the late IDs exist.
        with self.library.dts_reader(presentation="uhd_objects", uhd_presentation=1, uhd_scale="table_25") as reader:
            reference = self.collect_dts(reader.decode([self.late]))
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[21, 224], uhd_scale="table_25") as reader:
            records = self.collect_dts(reader.decode([self.late]))
            self.assertEqual(len(records), 6)
            reader.reset(epoch=0)
            data = io.BytesIO(self.late)
            self.assertEqual(self.collect_dts(reader.decode(iter(lambda: data.read(37), b""))), records)
            for index in (2, 3, 5):
                self.assertEqual(records[index][2], reference[index][2])
            # Fork in the first partial AU that needs the old AP history.
            reader.reset(epoch=8)
            for offset, meta, _ in records[:2]:
                used, frame = reader.push(self.late[offset:offset + meta.access_unit_bytes])
                with frame:
                    self.assertEqual((used, frame.dts_info()), (meta.access_unit_bytes, meta))
            offset = records[2][0]
            self.assertEqual(reader.push(self.late[offset:offset + 13]), (13, None))
            with reader.clone(0) as branch:
                reader.close()
                self.assertEqual(self.collect_dts(branch.decode([self.late[offset + 13:]])), records[2:])
        # AP1's scale applies only while a requested ID is present.
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[7]) as reader:
            self.assertEqual([meta.active_ids for _, meta, _ in self.collect_dts(reader.decode([self.late]))],
                             [(7,)] * 6)
        with self.library.dts_reader(presentation="uhd_objects", object_ids=[224]) as reader:
            with self.assertRaises(ooa.Error) as strict:
                self.collect_dts(reader.decode([self.late]))
            self.assertEqual((strict.exception.status_name, strict.exception.diagnostic["access_unit"]),
                             ("unsupported", 2))

    def test_uhd_reference_studio_follows_participating_presentations(self):
        self.require("dts_uhd_objects", minor=29)
        # Only AP2 transmits its studio, once at sync. The environment
        # remains associated with its wire index under object selection.
        for options, indices in (({"uhd_presentation": 0}, (0,)), ({"uhd_presentation": 2}, (2,)),
                                 ({"object_ids": [7]}, (0,)), ({"object_ids": [7, 9]}, (0, 2))):
            with self.subTest(options=options), self.library.dts_reader(
                    presentation="uhd_objects", **options) as reader:
                records = self.collect_dts(reader.decode([self.late]))
                self.assertEqual(len(records), 6)
                expected = (ooa.dts.DtsUhdStudio(2, 8, 50, 1),) if 2 in indices else ()
                for _, meta, _ in records:
                    self.assertEqual((meta.uhd_presentation_indices, meta.uhd_studios), (indices, expected))

        with self.library.dts_reader(presentation="uhd_objects", object_ids=[9]) as reader:
            frames = reader.decode([self.late])
            with next(frames) as first, reader.clone(1) as branch:
                reader.reset()
                with next(reader.decode([self.presentations])) as other:
                    self.assertEqual(other.dts_info().uhd_studios, ())
                studio = first.dts_info().uhd_studios
                self.assertEqual(studio, (ooa.dts.DtsUhdStudio(2, 8, 50, 1),))
                tail = self.collect_dts(branch.decode([]))
                self.assertEqual(len(tail), 5)
                for _, meta, scene in tail:
                    self.assertEqual((meta.active_ids, meta.uhd_studios), ((9,), studio))
                    self.assertEqual(scene.elements[0].signal_ids, (770,))

    def test_uhd_scale_follows_presentation_and_object_selection(self):
        self.require("dts_uhd_objects", minor=28)
        # AP 1 and AP 2 each declare just the 11-channel class. Selecting
        # objects across both takes the higher AP index, independent of ID order.
        for options, included, code in (
                ({"uhd_presentation": 0}, (0, 1), 25),
                ({"uhd_presentation": 1}, (2,), 19),
                ({"object_ids": [15]}, (1,), 25),
                ({"object_ids": [21, 15]}, (1, 2), 19),
                ({"object_ids": [7]}, (0,), None)):
            with self.subTest(options=options), self.library.dts_reader(
                    presentation="uhd_objects", uhd_scale="table_25",
                    uhd_source_index="last_index", **options) as reader:
                records = self.collect_dts(reader.decode([self.presentation_scales]))
                self.assertEqual(len(records), 4)
                for _, meta, scene in records:
                    self.assertEqual(meta.uhd_presentation_indices, included)
                    self.assertEqual(meta.uhd_scale_codes, (None, None, None, code))
                    if code is None:
                        self.assertEqual((meta.uhd_scale_mode, meta.uhd_scale_mask, scene.output_gains), (None, 0, ()))
                    else:
                        self.assertEqual((meta.uhd_scale_mode, meta.uhd_scale_mask), ("table_25", 8))
                        self.assertEqual(tuple(ch for ch, _ in scene.output_gains), (2, 5, 7, 11))
                        for _, gain in scene.output_gains:
                            self.assertAlmostEqual(gain, 10 ** ((code - 25) / 20), places=12)

    def test_uhd_source_index_resolves_ambiguous_points(self):
        self.require("dts_uhd_objects", minor=26)
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            with self.assertRaises(ooa.Error) as ambiguous:
                next(reader.decode([self.ambiguous]))
            self.assertEqual(ambiguous.exception.status_name, "unsupported")

        # Both widths consume the same bits. One lowers point 1 by 78
        # degrees, the other shifts point 0 left by 27 degrees.
        front = (0., 1., 0.)
        down, left = math.radians(78), math.radians(27)
        positions = {"last_index": (front, (0., math.cos(down), -math.sin(down))),
                     "count": ((-math.sin(left), math.cos(left), 0.), front)}
        for mode, expected in positions.items():
            with self.subTest(mode=mode), self.library.dts_reader(
                    presentation="uhd_objects", uhd_source_index=mode, object_ids=[7]) as reader:
                frames = self.collect_dts(reader.decode([self.ambiguous]))
                self.assertEqual(len(frames), 3)
                for index, (_, info, scene) in enumerate(frames):
                    self.assertEqual((info.available_ids, info.active_ids), ((7, 11), (7,)))
                    self.assertEqual({e.id: e.signal_ids for e in scene.elements}, {1793: (770,), 1794: (770,)})
                    states = {u.element_id: u.first for u in scene.updates}
                    for slot, position in enumerate(expected):
                        state = states[1793 + slot]
                        self.assertLess(math.dist(state.position, position), 1e-6)
                        self.assertEqual(state.gain, 0 if index == 2 and slot == 1 else 1)
                    start = 512 * index
                    wave = array.array("f", ((-1 if i & 2 else 1) * (9000 + i) / 32768
                                             for i in range(start, start + 512)))
                    self.assertEqual(scene.plane(770), wave)
                # Clone before the first index is decoded. Both policy and
                # object selection must survive reset and a partial sync AU.
                reader.reset(epoch=8)
                self.assertEqual(reader.push(self.ambiguous[:7]), (7, None))
                with reader.clone(0) as copy:
                    reader.close()
                    self.assertEqual(self.collect_dts(copy.decode([self.ambiguous[7:]])), frames)

    def test_uhd_new_points_across_ticks_and_cloned_frames(self):
        self.require("dts_uhd_objects", minor=29)
        # Two 512-sample ticks per AU. Points 3/4 and 5/6 first appear
        # halfway through AUs 0 and 1. AU 3 reactivates and mirrors them.
        masks = (7, 31, 31, 127, 13, 13, 127, 127)
        for mode, raw, angles, selection in (
                ("object_defaults", self.new_points["defaults"], (-30, 0, 30, 0, 0, 0, 0),
                 {"object_ids": [7], "uhd_source_index": "count"}),
                ("point_start", self.new_points["start"], (-30, 0, 30, -110, 110, -30, 30),
                 {"uhd_presentation": 0, "uhd_source_index": "last_index"})):
            with self.library.dts_reader(presentation="uhd_objects") as strict:
                with self.assertRaises(ooa.Error) as rejected:
                    next(strict.decode([raw]))
                self.assertEqual(rejected.exception.status_name, "unsupported")
            with self.subTest(mode=mode), self.library.dts_reader(
                    presentation="uhd_objects", uhd_new_points=mode, uhd_scale="table_25", **selection) as reader:
                frames = self.collect_dts(reader.decode([raw]))
                self.assertEqual(len(frames), 4)
                for au, (_, meta, scene) in enumerate(frames):
                    count = 5 if au == 0 else 7
                    self.assertEqual((meta.available_ids, meta.active_ids), ((7, 11), (7,)))
                    self.assertEqual({e.id: (e.signal_ids, e.gain_smoothing) for e in scene.elements},
                                     {1793 + i: ((770,), 0.9978) for i in range(count)})
                    self.assertEqual({e.id - 1793 for e in scene.elements if e.reset_gain_history},
                                     ({3, 4}, {5, 6}, set(), set())[au])
                    states = {(u.begin_sample, u.element_id): u.first for u in scene.updates}
                    self.assertEqual(len(states), 2 * count)
                    for tick in (2 * au, 2 * au + 1):
                        for i in range(count):
                            point = states[tick * 512, 1793 + i]
                            angle = math.radians(-angles[i] if tick >= 6 else angles[i])
                            self.assertLess(math.dist(point.position, (math.sin(angle), math.cos(angle), 0)), 1e-6)
                            self.assertEqual(point.gain, 23170 / 32768 if masks[tick] & (1 << i) else 0)
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)
                # The branch must inherit point definitions and the rule
                # used for the next registration, partway through AU 1.
                reader.reset(epoch=8)
                cut = frames[1][0]
                used, first = reader.push(raw[:cut])
                with first:
                    self.assertEqual(used, cut)
                    self.assertEqual(first.copy(), replace(frames[0][2], epoch=8))
                self.assertEqual(reader.push(raw[cut:cut + 13]), (13, None))
                with reader.clone(0) as branch:
                    reader.close()
                    self.assertEqual(self.collect_dts(branch.decode([raw[cut + 13:]])), frames[1:])

    def test_uhd_scale_presence_inheritance_and_scene_copy(self):
        self.require("dts_uhd_objects", minor=27)
        with self.library.dts_reader(presentation="uhd_objects") as strict:
            with self.assertRaises(ooa.Error) as rejected:
                next(strict.decode([self.scales]))
            self.assertEqual(rejected.exception.status_name, "unsupported")
        # Each sync AU declares a different subset of 2, 5, 7 and 11.
        # The following predictive AU inherits it and reorders the objects.
        waves = [array.array("f", ((-1 if i & 2 else 1) * (9000 + i) / 32768
                                   for i in range(start, start + 512))) for start in (0, 512)]
        for mode, origin in (("table_25", 25), ("text_19", 19)):
            with self.subTest(mode=mode), self.library.dts_reader(
                    presentation="uhd_objects", uhd_scale=mode, uhd_source_index="count", object_ids=[7]) as reader:
                frames = self.collect_dts(reader.decode([self.scales]))
                self.assertEqual(len(frames), 32)
                for i, (_, meta, scene) in enumerate(frames):
                    mask = 15 - i // 2
                    codes = tuple(c if mask & (1 << j) else None for j, c in enumerate((31, 25, 0, 19)))
                    self.assertEqual((meta.uhd_scale_mode, meta.uhd_scale_mask, meta.uhd_scale_codes),
                                     (mode if mask else None, mask, codes))
                    self.assertEqual(meta.active_ids, (7,))
                    self.assertEqual(scene.plane(770), waves[i % 2])
                    self.assertEqual(tuple(ch for ch, _ in scene.output_gains), (2, 5, 7, 11) if mask else ())
                    for j, (_, gain) in enumerate(scene.output_gains):
                        code = next((c for c in codes[j:] if c is not None), origin)
                        self.assertAlmostEqual(gain, 10 ** ((code - origin) / 20), places=12)
                    with ooa.render.create_native(self.library, scene) as rebuilt:
                        self.assertEqual(rebuilt.copy(), scene)

    def test_uhd_scale_clone_and_multipoint_rebuild(self):
        self.require("dts_uhd_objects", minor=27)
        with self.library.dts_reader(presentation="uhd_objects", uhd_scale="table_25") as reader:
            frames = reader.decode([self.smooth_scales])
            with next(frames) as first:
                gains = first.copy().output_gains
            with reader.clone(42) as branch:
                with next(branch.decode([])) as second:
                    self.assertEqual(second.copy().output_gains, gains)
                    self.assertEqual(second.dts_info().uhd_scale_mode, "table_25")
        # A type 7 object keeps its per-point smoothing and its common
        # waveform when attaching a mix gain table to a Python copy.
        with self.library.dts_reader(presentation="uhd_objects", uhd_scale="text_19",
                                     uhd_source_index="last_index", object_ids=[7]) as reader:
            with next(reader.decode([self.ambiguous])) as first:
                scene = first.copy()
        self.assertEqual(scene.output_gains, ())
        self.assertEqual([e.gain_smoothing for e in scene.elements], [0.9978, 0.9978])
        scaled = replace(scene, output_gains=gains)
        with ooa.render.create_native(self.library, scaled) as rebuilt:
            self.assertEqual(rebuilt.copy(), scaled)

    def test_uhd_scale_render_after_smoothing(self):
        self.require("dts_uhd_objects", minor=27)
        self.require("scene_render")
        with self.library.dts_reader(presentation="uhd_objects", uhd_scale="table_25") as reader:
            frames = reader.decode([self.smooth_scales])
            with next(frames) as a, next(frames) as b, next(frames) as c:
                copies = [a.copy(), b.copy(), c.copy()]
                self.assertEqual([e.gain_smoothing for e in copies[0].elements], [0.9978, 0.9978])
                # AU 3 drops the stereo code and inherits 0 dB from the 5-channel entry.
                targets = [("2.0", (6, 6, 0)), ("5.1", (0,) * 3), ("5.1.2", (-25,) * 3)]
                if self.features["oamd_render"] or self.features["truehd_render"]:
                    targets.extend((("7.1.4", (-6,) * 3), ("9.1.6", (-6,) * 3)))
                if self.library.abi >= (1, 92):
                    targets.extend((("7.1.6", (-6,) * 3), ("9.1.4", (-6,) * 3)))
                if self.library.can_render_output_gains("scene_binaural"):
                    targets.append(("binaural", (6, 6, 0)))
                for layout, levels in targets:
                    with self.subTest(layout=layout), self.library.renderer(layout, sample_rate=48000) as renderer:
                        direct = [renderer.process(frame) for frame in (a, b, c)]
                        renderer.reset(0)
                        self.assertEqual([renderer.process(scene) for scene in copies], direct)
                        renderer.reset(0)
                        # Scale the waveforms independently to keep smoothing
                        # history intact and include the previous binaural tail.
                        for scene, db, block in zip(copies, levels, direct):
                            factor = 10 ** (db / 20)
                            pcm = tuple(array.array("f", (x * factor for x in p)) for p in scene.planes)
                            reference = renderer.process(replace(scene, planes=pcm, output_gains=()))
                            self.assertTrue(any(any(plane) for plane in reference.planes))
                            for actual, expected in zip(block.planes, reference.planes):
                                self.assertLess(max(abs(x - y) for x, y in zip(actual, expected)), 2e-6)

    def test_uhd_group_switches_survive_chunking_and_clone(self):
        self.require("dts_uhd_objects")
        # Clone after the first mask switch, with the next AU split across chunks.
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            stream = io.BytesIO(self.groups)
            frames = reader.decode(iter(lambda: stream.read(37), b""))
            with next(frames) as left, next(frames) as right:
                cut = stream.tell()
                a, b = left.dts_info(), right.dts_info()
                self.assertGreater(cut, a.access_unit_bytes + b.access_unit_bytes)
                if self.library.abi >= (1, 11):
                    self.assertEqual(a.available_ids, (7, 11, 15, 224, 255))
                    self.assertEqual((a.active_ids, b.active_ids), ((7, 15, 224, 255), (11, 15, 224, 255)))
                scenes = [left.copy(), right.copy()]
                branch = reader.clone(42)
            with next(frames) as muted, next(frames) as last:
                scenes.extend((muted.copy(), last.copy()))
        with branch:
            with_frames = branch.decode([self.groups[cut:]])
            for expected in scenes[2:]:
                with next(with_frames) as actual:
                    self.assertEqual(actual.copy(), replace(expected, epoch=42))
        self.assertEqual([{e.id: e.signal_ids for e in scene.elements} for scene in scenes],
                         [{1793: (770,), 3841: (769,)}, {2817: (770,), 3841: (769,)},
                          {3841: (769,)}, {2817: (770,)}])
        for scene in scenes:
            self.assertEqual(scene.signal_ids, (769, 770))
            with ooa.render.create_native(self.library, scene) as rebuilt:
                self.assertEqual(rebuilt.copy(), scene)

    def test_uhd_object_selection_precedes_group_masks(self):
        self.require("dts_uhd_objects", minor=11)
        # Parent 255 enables group 224. Its zero bits can also disable an explicitly selected member.
        masked = [(7, 224, 255), (11, 224, 255), (224, 255), (11, 224, 255)]
        for ids, expected in (([7], [(7,)] * 4), ([15], [(15,)] * 4), ([255], masked),
                              ([7, 255], masked), ([0, *range(32, 63)], [()] * 4)):
            with self.subTest(ids=ids), self.library.dts_reader(
                    presentation="uhd_objects", object_ids=iter(ids)) as reader:
                active = []
                for frame in reader.decode([self.groups]):
                    with frame:
                        scene, info = frame.copy(), frame.dts_info()
                    self.assertEqual((scene.start_sample, scene.sample_count), (512 * len(active), 512))
                    self.assertEqual(info.available_ids, (7, 11, 15, 224, 255))
                    self.assertEqual(tuple(e.id for e in scene.elements),
                                     tuple(1 + 256 * i for i in info.active_ids if i < 224))
                    active.append(info.active_ids)
                self.assertEqual(active, expected)

    def test_uhd_shared_waveform_selection_survives_reset_and_clone(self):
        self.require("dts_uhd_objects", minor=11)
        ids = [7, 11]
        with self.library.dts_reader(presentation="uhd_objects", object_ids=ids) as reader:
            ids.clear()
            frames = reader.decode([self.groups])
            with next(frames) as first:
                initial = first.copy()
            with reader.clone(42) as branch:
                reader.reset(epoch=42)
                replay = reader.decode([self.groups])
                with next(replay) as reset:
                    self.assertEqual(reset.copy(), replace(initial, epoch=42))
                with next(branch.decode([])) as restored, next(replay) as second:
                    scene = restored.copy()
                    self.assertEqual(scene, second.copy())
                    self.assertEqual(restored.dts_info().active_ids, (7, 11))
        self.assertEqual(scene.signal_ids, (769, 770))
        self.assertEqual({e.id: e.signal_ids for e in scene.elements}, {1793: (770,), 2817: (770,)})
        self.assertEqual({u.element_id: u.first.gain for u in scene.updates}, {1793: 1, 2817: 23170 / 32768})
        wave = array.array("f", ((-1 if i & 2 else 1) * (9000 + i) / 32768 for i in range(512, 1024)))
        self.assertEqual(scene.plane(770), wave)
        if self.features["scene_render"]:
            with self.library.renderer("5.1", sample_rate=48000, epoch=42) as renderer:
                output = renderer.process(scene)
            self.assertEqual([len(p) for p in output.planes], [512] * 6)
            for plane, gain in zip(output.planes, (1, 23170 / 32768, 0, 0, 0, 0)):
                self.assertLess(max(abs(a - gain * b) for a, b in zip(plane, wave)), 1e-6)

    def test_uhd_dormant_points_keep_smoothing_on_copy(self):
        self.require("dts_uhd_objects")
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            a, b, c = reader.decode([self.point_activity])
        with a, b, c:
            scenes = [f.copy() for f in (a, b, c)]
            for scene in scenes:
                point, = (e for e in scene.elements if e.id == 1795)
                self.assertEqual((point.signal_ids, point.gain_smoothing), ((770,), 0.9978))
            self.assertEqual([u.first.gain for s in scenes for u in s.updates if u.element_id == 1795],
                             [23170 / 32768] * 4 + [0] * 4 + [16423 / 32768] * 4)
            if self.features["scene_render"]:
                with self.library.renderer("5.1", sample_rate=48000) as native:
                    direct = concatenate(native.process(f) for f in (a, b, c))
                with self.library.renderer("5.1", sample_rate=48000) as copied:
                    self.assertEqual(direct, concatenate(copied.process(s) for s in scenes))

    def test_uhd_smoothing_follows_objects_across_reordered_frames(self):
        self.require("dts_uhd_objects")
        with self.library.dts_reader(presentation="uhd_objects") as reader:
            first, second = reader.decode([self.smooth])
        with first, second:
            scenes = first.copy(), second.copy()
            left, right = (1 + 7 * 256, 0.9999), (1 + 11 * 256, 0.9978)
            for scene, order in zip(scenes, ((left, right), (right, left))):
                self.assertEqual(tuple((e.id, e.gain_smoothing) for e in scene.elements), order)
                with ooa.render.create_native(self.library, scene) as rebuilt:
                    self.assertEqual(rebuilt.copy(), scene)
            if not self.features["scene_render"]:
                return
            with self.library.renderer("5.1", sample_rate=48000) as native, \
                    self.library.renderer("5.1", sample_rate=48000) as copied:
                direct = concatenate(native.process(f) for f in (first, second))
                self.assertEqual(direct, concatenate(copied.process(s) for s in scenes))

        # Closed-form step response. The front gain decays after 512 samples
        # while the same waveform builds up in its surround loudspeaker.
        self.assertEqual([len(p) for p in direct], [1024] * 6)
        for front, surround, wave, peak, gain, weight in ((0, 4, 1, 9000, 1.0, left[1]),
                                                         (1, 5, 0, 3000, 23170 / 32768, right[1])):
            for i in range(1024):
                pcm = (-1 if (i >> wave) & 1 else 1) * (peak + i) / 32768
                elapsed = max(0, i + 1 - 512)
                decay = weight ** elapsed
                expected = pcm * gain * (1 - weight ** min(i + 1, 512)) * decay
                self.assertAlmostEqual(direct[front][i], expected, delta=1e-7)
                self.assertAlmostEqual(direct[surround][i], pcm * gain * (1 - decay), delta=1e-7)
        self.assertLess(max(abs(v) for plane in direct[2:4] for v in plane), 1e-7)


class AdmSerialReaderTests(unittest.TestCase):
    """One mono object in 1 ms local-time frames. Each transport selects a different PCM track."""
    static = """<audioProgramme audioProgrammeID="APR_1001" audioProgrammeName="Point" start="00:00:01.00000">
        <audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>
        <audioContent audioContentID="ACO_1001" audioContentName="Source">
        <audioObjectIDRef>AO_1001</audioObjectIDRef></audioContent>
        <audioObject audioObjectID="AO_1001" audioObjectName="Point">
        <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
        </audioObject>
        <audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Mono" typeLabel="0003">
        <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef></audioPackFormat>
        <audioTrackUID UID="ATU_00000001"><audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
        <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef></audioTrackUID>"""
    flow = "93be4da6-6570-4e75-9963-5953b224615e"

    def document(self, index=0, kind="full", chunk=None):
        frame_id = f"FF_{index + 1:08X}"
        attributes, children = 'countToFull="1"', ""
        if chunk is not None:
            frame_id += f"_{chunk:02X}"
            kind = "divided"
            attributes = 'numMetadataChunks="2" countToSameChunk="3"'
            if chunk == 1:
                children = ("<chunkAdmElement>audioProgramme</chunkAdmElement>"
                            "<chunkAdmElement>audioObject</chunkAdmElement>")
        if kind == "intermediate":
            children = ('<changedIDs><audioChannelFormatIDRef status="extended">AC_00031001</audioChannelFormatIDRef>'
                        '</changedIDs>')
        transport, elements = "", ""
        if kind == "full" or chunk == 1:
            transport = "".join(f'<transportTrackFormat transportID="TP_000{track}"><audioTrack trackID="{track}">'
                                '<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack></transportTrackFormat>'
                                for track in (1, 2))
            elements = self.static
        if chunk != 1:
            elements += f"""<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Point"
                typeLabel="0003"><audioBlockFormat audioBlockFormatID="AB_00031001_{index + 1:08X}"
                lstart="0S48000" lduration="48S48000"><position coordinate="azimuth">{30 - 10 * index}</position>
                <position coordinate="elevation">0</position><position coordinate="distance">1</position>
                <jumpPosition>1</jumpPosition></audioBlockFormat></audioChannelFormat>"""
        return f"""<frame version="ITU-R_BS.2125-1"><frameHeader><frameFormat frameFormatID="{frame_id}"
            start="00:00:01.{index * 100:05d}" duration="00:00:00.00100" type="{kind}" flowID="{self.flow}"
            timeReference="local" {attributes}>{children}</frameFormat>{transport}</frameHeader>
            <audioFormatExtended>{elements}</audioFormatExtended></frame>"""

    def setUp(self):
        self.library = ooa.Library(library_path)
        if not self.library.can_read_adm_serial():
            self.skipTest("this SDK has no S-ADM reader")
        self.pcm = array.array("f", (v for i in range(48) for v in (-0.5, i / 64)))

    def reader(self):
        return self.library.adm_serial_reader(sample_rate=48000, channels=2, programme="APR_1001",
                                              transport_id="TP_0002", epoch=7)

    def test_config_and_transport_selection(self):
        for option in ({"channels": -1}, {"sample_rate": 1 << 32}, {"epoch": 1 << 64}, {"transport_id": "TP_0001\0x"}):
            with self.subTest(option=option), self.assertRaises(ValueError):
                self.library.adm_serial_reader(**{"sample_rate": 48000, "channels": 2, **option})
        with self.assertRaises(ooa.Error) as invalid:
            self.library.adm_serial_reader(sample_rate=0, channels=2)
        self.assertEqual((invalid.exception.status_name, invalid.exception.diagnostic["stage"]),
                         ("invalid_argument", "reader"))
        with self.library.adm_serial_reader(sample_rate=48000, channels=2) as reader:
            with self.assertRaises(ooa.Error) as ambiguous:
                reader.push(self.document())
            self.assertEqual(ambiguous.exception.status_name, "unsupported")
        with self.library.adm_serial_reader(sample_rate=48000, channels=2, transport_id="TP_0001") as reader:
            reader.push(self.document())
            self.assertEqual(reader.read(self.pcm).planes[0], self.pcm[::2])
        with self.library.adm_serial_reader(sample_rate=48000, channels=2, programme="APR_1002",
                                            transport_id="TP_0001") as reader:
            with self.assertRaises(ooa.Error) as missing:
                reader.push(self.document())
            self.assertEqual((missing.exception.status_name, missing.exception.diagnostic["stage"]),
                             ("not_found", "binding"))

    def test_buffered_mode_and_input_ranges(self):
        if not self.library.can_read_adm_serial_fir():
            self.skipTest("buffered S-ADM requires ABI 1.60")
        config = dict(sample_rate=48000, channels=2, transport_id="TP_0002")
        for enabled, limit in ((False, 1), (True, -1), (True, 1 << 32)):
            with self.subTest(enabled=enabled, limit=limit), self.assertRaises(ValueError):
                self.library.adm_serial_reader(**config, matrix_fir=enabled, matrix_max_delay_samples=limit)
        with self.reader() as reader:
            reader.push(self.document())
            for operation in (reader.pull, reader.finish, lambda: reader.write(self.pcm)):
                with self.assertRaises(ooa.Error) as wrong_mode:
                    operation()
                self.assertEqual(wrong_mode.exception.status_name, "invalid_argument")
            self.assertEqual(reader.read(self.pcm).planes[0], self.pcm[1::2])
        with self.library.adm_serial_reader(**config, matrix_fir=True) as reader:
            reader.push(self.document())
            with self.assertRaises(ooa.Error) as wrong_mode:
                reader.read(self.pcm)
            self.assertEqual((wrong_mode.exception.status_name, reader.remaining), ("invalid_argument", 48))
            self.assertEqual(reader.write(self.pcm), 48)
            self.assertEqual(reader.write(self.pcm), 0)
            reader.finish()
            with self.assertRaises(ValueError):
                reader.pull(1 << 32)
            frame, metadata = reader.pull()
            self.assertEqual(frame.plane(metadata.bindings[0].signal_id), self.pcm[1::2])
        for operation in (reader.pull, reader.finish, lambda: reader.write(self.pcm)):
            with self.assertRaises(ooa.ClosedError):
                operation()

    def test_buffered_metadata_copy_failure_releases_both_handles(self):
        if not self.library.can_read_adm_serial_fir():
            self.skipTest("buffered S-ADM requires ABI 1.60")
        with self.library.adm_serial_reader(sample_rate=48000, channels=2, transport_id="TP_0002",
                                            matrix_fir=True) as reader:
            reader.push(self.document())
            reader.write(self.pcm)
            reader.finish()
            releases = {name: Mock(wraps=self.library._calls[name])
                        for name in ("frame_release", "adm_metadata_release")}
            with patch.dict(self.library._calls, releases), \
                    patch.object(ooa.adm, "_copy_metadata", side_effect=MemoryError):
                try:
                    reader.pull_native(7)
                except MemoryError:
                    # The traceback still holds the native frame wrapper at this point.
                    for release in releases.values():
                        release.assert_called_once()
                        self.assertTrue(release.call_args.args[0])
                else:
                    self.fail("metadata allocation failure should propagate")
            tail, metadata = reader.pull()
            self.assertEqual((tail.start_sample, tail.sample_count), (7, 41))
            self.assertEqual(tail.plane(metadata.bindings[0].signal_id), self.pcm[15::2])

    def test_local_frames_transport_and_partial_reads(self):
        with self.reader() as reader:
            self.assertIsNone(reader.metadata)
            first = reader.push(self.document())
            meta = reader.metadata
            head = reader.read(memoryview(self.pcm)[:14])
            self.assertEqual((head.epoch, head.start_sample, head.sample_count, reader.remaining), (7, 0, 7, 41))
            update = self.document(1, "intermediate").encode()
            with self.assertRaises(ooa.Error) as early:
                reader.push(update)
            self.assertEqual((early.exception.status_name, early.exception.diagnostic["stage"], reader.remaining),
                             ("invalid_argument", "reader", 41))
            tail = reader.read(memoryview(self.pcm)[14:].toreadonly())
            self.assertEqual((tail.start_sample, tail.sample_count, reader.remaining), (7, 41, 0))
            self.assertIsNone(reader.read(self.pcm))
            second = reader.push(update)
            self.assertEqual(reader.metadata.readable_frames, 96)
            native = reader.read_native(self.pcm)
        with native:
            frame = native.copy()
        self.assertEqual((frame.epoch, frame.start_sample, frame.sample_count), (7, 48, 48))
        self.assertEqual((head.updates[0].last.position, frame.updates[-1].last.position), ((30, 0, 1), (20, 0, 1)))
        binding, = meta.bindings
        self.assertEqual((meta.selected_programme, meta.sample_format, meta.readable_frames), ("APR_1001", "float", 48))
        self.assertEqual((binding.track_uid, binding.physical_track), ("ATU_00000001", 2))
        self.assertEqual(head.plane(binding.signal_id) + tail.plane(binding.signal_id), self.pcm[1::2])
        self.assertEqual(frame.plane(binding.signal_id), self.pcm[1::2])
        h = first.header
        self.assertEqual((first.status, first.epoch, h.type, h.counter, h.time_reference),
                         ("presented", 7, "full", 1, "local"))
        self.assertEqual((h.frame_format_id, h.flow_id, h.count_to_full, h.transport_tracks),
                         ("FF_00000001", self.flow, 1, True))
        self.assertEqual((h.start, h.duration, h.start_sample, h.sample_count),
                         ("00:00:01.00000", "00:00:00.00100", 0, 48))
        self.assertEqual((second.status, second.header.type, second.header.transport_tracks),
                         ("presented", "intermediate", False))
        change, = second.header.changes
        self.assertEqual((change.id, change.status), ("AC_00031001", "extended"))

    def test_native_render_after_missing_frame(self):
        if not self.library.capabilities()["scene_render"]:
            self.skipTest("requires a scene renderer")
        with self.reader() as reader:
            # The selected track starts at 30 degrees. Drop frame 2,
            # then restore the scene with the object at the centre.
            for index, kind, channel in ((0, "full", 0), (2, "intermediate", None), (3, "full", 2)):
                header = reader.push(self.document(index, kind))
                with reader.read_native(self.pcm) as frame:
                    self.assertEqual(frame.info().scene_bound, channel is not None)
                    with self.library.renderer("5.1", sample_rate=48000, epoch=header.epoch) as renderer:
                        block = renderer.process(frame)
                self.assertEqual(len(block.planes), 6)
                for i, plane in enumerate(block.planes):
                    self.assertEqual(len(plane), 48)
                    for actual, sample in zip(plane, self.pcm[1::2]):
                        self.assertAlmostEqual(actual, sample if i == channel else 0.0, delta=1e-6)

    def test_pcm_buffer_alignment_and_interval_boundary(self):
        next_pcm = self.pcm[::-1]
        pcm = self.pcm + next_pcm
        unaligned = memoryview(bytearray(b"x" + pcm.tobytes()))[1:].cast("f")
        native = memoryview((ctypes.c_float * len(pcm)).from_buffer(pcm))
        for samples in (memoryview(pcm), memoryview(pcm).toreadonly(), unaligned, native, native.toreadonly()):
            with self.reader() as reader:
                reader.push(self.document())
                first = reader.read(samples)
                self.assertEqual((first.sample_count, first.planes[0], reader.remaining), (48, self.pcm[1::2], 0))
                self.assertIsNone(reader.read(samples))
                reader.push(self.document(1, "intermediate"))
                second = reader.read(samples[first.sample_count * 2:])
                self.assertEqual((second.start_sample, second.planes[0]), (48, next_pcm[1::2]))

    def test_programme_ends_inside_interval(self):
        # A 24-sample programme followed by 24 samples outside its presentation.
        document = self.document().replace('audioProgrammeName="Point"',
                                           'audioProgrammeName="Point" end="00:00:01.00050"')
        with self.reader() as reader:
            reader.push(document)
            frame = reader.read(self.pcm)
            self.assertEqual((frame.sample_count, reader.remaining), (24, 24))
            self.assertEqual(frame.planes[0], self.pcm[1:48:2])
            gap = reader.read(self.pcm[frame.sample_count * 2:])
            self.assertEqual((gap.start_sample, gap.sample_count, gap.planes, reader.remaining), (24, 24, (), 0))

    def test_divided_chunks_reset_and_resynchronisation(self):
        with self.reader() as reader:
            static = reader.push(memoryview(self.document(chunk=1).encode()))
            self.assertEqual((static.status, reader.remaining, reader.metadata), ("partial", 0, None))
            full = reader.push(self.document(chunk=2))
            self.assertEqual((full.status, full.header.chunk, full.header.sample_count), ("presented", 2, 48))
            self.assertEqual(reader.read(self.pcm[:2]).plane(reader.metadata.bindings[0].signal_id)[0], 0.0)
            reader.reset()
            self.assertEqual((reader.remaining, reader.metadata), (0, None))
            waiting = reader.push(self.document(1, chunk=2))
            self.assertEqual((waiting.status, waiting.header.start_sample, reader.metadata), ("waiting", 48048, None))
            gap = reader.read(self.pcm)
            self.assertEqual((gap.epoch, gap.elements, gap.planes, gap.sample_count), (8, (), (), 48))
            restored = reader.push(self.document(2))
            self.assertEqual((restored.status, restored.epoch, restored.header.start_sample), ("resynchronised", 9, 96))
            frame = reader.read(self.pcm)
            self.assertEqual((frame.start_sample, frame.planes[0]), (96, self.pcm[1::2]))
        h = static.header
        self.assertEqual((h.type, h.chunk, h.chunk_count, h.count_to_same_chunk, h.count_to_full),
                         ("divided", 1, 2, 3, None))
        self.assertEqual(h.chunk_elements, ("audioProgramme", "audioObject"))

    def test_bad_input_recovery_and_close(self):
        with self.reader() as reader:
            reader.push(self.document())
            with self.assertRaises(TypeError):
                reader.read(array.array("d", [1.0, 0.0]))
            swapped = ctypes.c_float.__ctype_be__ if sys.byteorder == "little" else ctypes.c_float.__ctype_le__
            with self.assertRaises(TypeError):
                reader.read((swapped * 2)(0.25, -0.5))
            with self.assertRaises(ValueError):
                reader.read(self.pcm[:-1])
            with self.assertRaises(ooa.Error) as empty:
                reader.read(array.array("f"))
            self.assertEqual((empty.exception.status_name, empty.exception.diagnostic["stage"]),
                             ("invalid_argument", "reader"))
            self.assertEqual(reader.remaining, 48)
            reader.read(self.pcm)
            with self.assertRaises(ooa.Error) as bad:
                reader.push(b"<frame>")
            self.assertEqual(bad.exception.diagnostic["stage"], "xml")
            self.assertIsNone(reader.metadata)
            self.assertEqual(reader.push(self.document(1, "intermediate")).status, "waiting")
            reader.read(self.pcm)
            self.assertEqual(reader.push(self.document(2)).status, "resynchronised")
        reader.close()
        self.assertTrue(reader.closed)
        with self.assertRaises(ooa.ClosedError):
            reader.read(self.pcm)
        with self.assertRaises(ooa.ClosedError):
            reader.reset()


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
        for component in (S.HoaComponent(2**32, 0), S.HoaComponent(0, 2**32), S.HoaComponent(0, -(2**32))):
            bad = replace(element, hoa_components=(component, *element.hoa_components[1:]))
            with self.assertRaises(ValueError):
                ooa.render.create_native(self.library, replace(frame, elements=(bad,)))
        # A degree beyond its order is refused by frame_create.
        bad = replace(element, hoa_components=(S.HoaComponent(0, 0), S.HoaComponent(1, -2), S.HoaComponent(1, 1)))
        with self.assertRaises(ooa.Error):
            ooa.render.create_native(self.library, replace(frame, elements=(bad,)))

    def test_scene_bed_adaptation_capability(self):
        supported = self.library.can_adapt_scene_bed()
        self.assertEqual(supported, self.library.abi >= (1, 22) and self.library.capabilities()["scene_render"])
        self.assertEqual(self.library.capability_report()["scene_adapt_bed"], supported)
        for target, profile in (("2.0", "oamd"), ("binaural", "scene")):
            with self.subTest(target=target, profile=profile), self.assertRaises(ValueError):
                self.library.renderer(target, sample_rate=48000, profile=profile, adapt_bed=True)
        with patch.object(self.library, "abi", (1, 21)):
            self.assertFalse(self.library.can_adapt_scene_bed())
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.renderer("2.0", sample_rate=48000, adapt_bed=True)
            self.assertEqual(missing.exception.feature, "scene_adapt_bed")

    def test_query_frame_render_scene(self):
        if not hasattr(self.library, "query_frame_render"):
            self.skipTest("requires Python frame queries")
        centre = ooa.Speaker(2, "centre", 0, None)
        bed = ooa.scene.Element(2**34 + 7, "direct_speakers", (11,), (centre,))
        plane = array.array("f", [1, -.25])
        frame = ooa.scene.SceneFrame(2**40 + 9, 48000, -2, 2, (0, 2), (11,), (plane,), (bed,))
        query = self.library.query_frame_render
        if self.library.abi < (1, 135):
            with self.assertRaises(ooa.Error) as missing:
                query(frame, "2.0")
            self.assertEqual(missing.exception.status_name, "abi_mismatch")
            return
        strict = query(frame, "2.0")
        self.assertEqual((strict.support, strict.status_name, strict.channel_count, strict.delay_samples),
                         ("no", "unsupported", None, None))
        if not self.library.feature_support("scene_render"):
            ears = query(frame, "binaural", binaural_filters="oar-direct")
            self.assertEqual((ears.support, ears.status_name), ("no", "unsupported"))
            return
        with self.library.renderer("2.0", sample_rate=frame.sample_rate, epoch=frame.epoch) as renderer:
            with self.assertRaises(ooa.Error) as failure:
                renderer.process(frame)
            self.assertEqual((strict.status, strict.stage, strict.element_index),
                             (failure.exception.status, "scene_render", bed.id))
        with ooa.render.create_native(self.library, frame) as native:
            self.assertEqual(query(native, "2.0"), strict)
            self.assertEqual(query(native, "5.1", epoch=0).status_name, "invalid_argument")
            self.assertEqual(query(native, "5.1", mode="prepare").support, "no")
            adapted = query(native, "2.0", adapt_bed=True)
            self.assertEqual(adapted, query(frame, "2.0", adapt_bed=True))
            with self.library.renderer("2.0", sample_rate=frame.sample_rate, epoch=frame.epoch,
                                       adapt_bed=True) as renderer:
                block = renderer.process(native)
            self.assertEqual((adapted.support, adapted.channel_count, adapted.delay_samples, adapted.native_profile),
                             ("yes", len(block.planes), block.delay_samples, None))
            self.assertAlmostEqual(block.planes[0][0], math.sqrt(.5), places=6)
        with self.assertRaises(ooa.ClosedError):
            query(native, "2.0")

    def test_custom_scene_array(self):
        self.require("scene_render")
        if self.library.abi < (1, 135):
            self.skipTest("requires custom scene geometry")
        # Send the two front impulses by direction and the subwoofers by identity.
        roles = ("front_left", "front_right", "lfe", "lfe2")
        speakers = tuple(ooa.Speaker(ooa.ROLES.index(name), name, 0, None) for name in roles)
        bed = ooa.scene.Element(1, "direct_speakers", (1, 2, 3, 4), speakers)
        planes = tuple(array.array("f", [float(i == j) for i in range(4)]) for j in range(4))
        frame = ooa.scene.SceneFrame(7, 48000, 0, 4, (0, 4), bed.signal_ids, planes, (bed,))
        layout = list(polar_outputs(ooa.Speaker))
        layout[-2] = replace(layout[-2], position=(-30, 0, 1))
        layout[-1] = replace(layout[-1], position=(30, 0, 1))
        with self.assertRaises(ValueError):
            self.library.query_frame_render(frame, speakers[2:], adapt_bed=True)
        invalid = self.library.query_frame_render(frame, [replace(layout[-1], custom_id=0)], adapt_bed=True)
        self.assertEqual((invalid.support, invalid.status_name), ("no", "invalid_argument"))
        report = self.library.query_frame_render(frame, layout, adapt_bed=True)
        with self.library.renderer(layout, sample_rate=48000, epoch=7, adapt_bed=True) as renderer:
            expected = tuple(layout)
            layout.clear()
            self.assertEqual(renderer.speakers, expected)
            block = renderer.process(frame)
        self.assertEqual((report.support, report.channel_count, report.native_profile), ("yes", 64, None))
        self.assertEqual((block.planes[-1], block.planes[-2], block.planes[-3], block.planes[0]), planes)
        self.assertFalse(any(any(p) for p in block.planes[1:-3]))

    def test_scene_bed_adaptation_and_clone(self):
        if not self.library.can_adapt_scene_bed():
            self.skipTest("requires ABI 1.22 scene bed adaptation")
        # Excite C, LFE and L separately. Stereo receives a phantom centre,
        # no LFE, and an unchanged left channel.
        roles = ("centre", "lfe", "front_left")
        speakers = tuple(ooa.Speaker(ooa.ROLES.index(name), name, 0, None) for name in roles)
        bed = ooa.scene.Element(7, "direct_speakers", (11, 12, 13), speakers)
        planes = tuple(array.array("f", p) for p in ((1, 0, 0), (0, .5, 0), (0, 0, -.25)))
        frame = ooa.scene.SceneFrame(0, 48000, 0, 3, (None, None), bed.signal_ids, planes, (bed,))
        with self.library.renderer("2.0", sample_rate=48000) as strict:
            with self.assertRaises(ooa.Error) as refused:
                strict.process(frame)
            self.assertEqual(refused.exception.status_name, "unsupported")
        with self.library.renderer("2.0", sample_rate=48000, adapt_bed=True, cloneable=True) as source:
            left, right = source.process(frame).planes
            self.assertAlmostEqual(left[0], math.sqrt(.5), places=6)
            self.assertEqual(left[0], right[0])
            self.assertEqual((list(left[1:]), list(right[1:])), ([0, -.25], [0, 0]))
            branch = source.clone(9)
            self.addCleanup(branch.close)
            reference = source.process(replace(frame, start_sample=3))
        with branch:
            self.assertEqual(branch.process(replace(frame, epoch=9, start_sample=3)), reference)

    def test_layout_mix_candidates_gaps_silence_and_legacy_rejection(self):
        S = ooa.scene
        if self.library.abi < (1, 31) and not hasattr(S.Element, "layout_mixes"):
            self.skipTest("installed Python package predates layout mixes")
        left = ooa.Speaker(0, "front_left", 0, None)
        right = ooa.Speaker(1, "front_right", 0, None)
        mixes = (
            S.LayoutMix(0, 1, (right,), (S.MixTerm(12, 0, -1),), extend=True, fallback=True),
            S.LayoutMix(0, 1, (left, right), (S.MixTerm(12, 0, -0.5), S.MixTerm(11, 1, 0.25))),
            S.LayoutMix(1, 2, (left, right)),
            S.LayoutMix(2, 3, (right,), (S.MixTerm(12, 0, 0.5),), extend=True, fallback=True),
        )
        bed = S.Element(1, "direct_speakers", (11,), (left,), layout_mixes=mixes)
        planes = (array.array("f", (1, 2, 3, 4)), array.array("f", (2, 4, 6, 8)))
        scene = S.SceneFrame(0, 48000, -40, 4, (0, 4), (11, 12), planes, (bed,))
        if self.library.abi < (1, 31):
            with self.assertRaises(ooa.Error) as rejected:
                ooa.render.create_native(self.library, scene)
            self.assertEqual(rejected.exception.status_name, "unsupported")
            return
        with ooa.render.create_native(self.library, scene) as native:
            restored = native.copy()
        self.assertEqual(restored, scene)
        for term in (S.MixTerm(12 + 2**64, 0, 1), S.MixTerm(12, 2**32, 1)):
            invalid = replace(mixes[0], terms=(term,))
            invalid_bed = replace(bed, layout_mixes=(invalid,))
            with self.assertRaises(ValueError):
                ooa.render.create_native(self.library, replace(scene, elements=(invalid_bed,)))
        if self.library.can_render_layout_mixes():
            for layout, expected in (("2.0", [[-1, 0, 0, 4], [0.25, 0, 3, 0]]),
                                     ("5.1", [[0, 2, 0, 4], [-2, 0, 3, 0]])):
                with self.library.renderer(layout, sample_rate=48000) as renderer:
                    block = renderer.process(restored)
                    self.assertEqual([list(p) for p in block.planes[:2]], expected)
                    self.assertFalse(any(any(plane) for plane in block.planes[2:]))

    def test_layout_mix_smoothing_routes_gaps_and_reset(self):
        S = ooa.scene
        if self.library.abi < (1, 32) and not hasattr(self.library, "can_render_layout_mix_smoothing"):
            self.skipTest("installed Python package predates layout mix smoothing")
        left = ooa.Speaker(0, "front_left", 0, None)
        right = ooa.Speaker(1, "front_right", 0, None)
        stereo = (left, right)
        primary = S.LayoutMix(0, 1, stereo, (S.MixTerm(12, 0, 1),))
        bed = S.Element(7, "direct_speakers", (11,), (left,), gain_smoothing=0.5)

        def frame(start, *mixes, reset=False):
            element = replace(bed, layout_mixes=mixes, reset_gain_history=reset)
            planes = (array.array("f", [0.125] * 3), array.array("f", [1] * 3))
            return S.SceneFrame(0, 48000, start, 3, (None, None), (11, 12), planes, (element,))

        # Reordering the bus keeps signal 12 on the same physical left
        # speaker. Switching to signal 11 then starts a separate history.
        first = frame(0, primary, S.LayoutMix(1, 2, (right, left), (S.MixTerm(12, 1, 1),)),
                      S.LayoutMix(2, 3, stereo, (S.MixTerm(11, 0, 1),)))
        with patch.object(self.library, "abi", (1, 31)), self.assertRaises(ooa.CapabilityError) as old:
            ooa.render.create_native(self.library, first)
        self.assertEqual(old.exception.feature, "layout_mix_smoothing")
        if self.library.abi < (1, 32):
            return
        reset = frame(9, replace(primary, end=3), reset=True)
        with ooa.render.create_native(self.library, reset) as native:
            self.assertEqual(native.copy().elements, reset.elements)
        if not self.library.can_render_layout_mix_smoothing():
            return
        # A matched empty matrix decays. A nonmatching one, an uncovered
        # interval, or a missing element or signal ends that route's history.
        second = frame(3, S.LayoutMix(0, 1, stereo), S.LayoutMix(1, 2, (left,)), replace(primary, begin=2, end=3))
        gap = frame(6, replace(primary, begin=1, end=3))
        missing = replace(reset, start_sample=12, elements=())
        resumed = frame(15, replace(primary, end=3))
        no_source = replace(frame(18, S.LayoutMix(0, 3, stereo)),
                            signal_ids=(11,), planes=resumed.planes[:1])
        restored = replace(resumed, start_sample=21)
        with self.library.renderer("2.0", sample_rate=48000) as renderer:
            for scene, expected in ((first, [0.5, 0.75, 0.4375]), (second, [0.21875, 0.125, 0.5]),
                                    (gap, [0.125, 0.5, 0.75]), (reset, [0.5, 0.75, 0.875]),
                                    (missing, [0, 0, 0]), (resumed, [0.5, 0.75, 0.875]),
                                    (no_source, [0, 0, 0]), (restored, [0.5, 0.75, 0.875])):
                block = renderer.process(scene)
                self.assertEqual([list(p) for p in block.planes], [expected, [0, 0, 0]])

    def test_point_layout_mix_preserves_panning_history(self):
        S = ooa.scene
        if self.library.abi < (1, 33) and not hasattr(self.library, "can_render_point_layout_mixes"):
            self.skipTest("installed Python package predates point layout mixes")
        stereo = (ooa.Speaker(0, "front_left", 0, None), ooa.Speaker(1, "front_right", 0, None))
        mix = S.LayoutMix(1, 3, stereo, (S.MixTerm(3, 0, -1),))
        right = S.Endpoint((0.5, 0.75 ** 0.5, 0), 0.5)

        def frame(start, *mixes):
            element = S.Element(7, "object", (3,), (), gain_smoothing=0.5, layout_mixes=mixes)
            step = S.Update(7, "physical_linear", "initial", start, start, right, right)
            pcm = (array.array("f", [1] * 4), array.array("f", [0] * 4))
            return S.SceneFrame(0, 48000, start, 4, (0, 4), (3, 4), pcm, (element,), (step,))

        first = frame(0, mix)
        with patch.object(self.library, "abi", (1, 32)), self.assertRaises(ooa.CapabilityError) as old:
            ooa.render.create_native(self.library, first)
        self.assertEqual(old.exception.feature, "point_layout_mixes")
        if self.library.abi < (1, 33):
            return
        # These motions, gains and signals are valid without a matrix.
        # A point mix requires physical motion, its own signal and no IAMF.
        foreign = replace(mix, terms=(S.MixTerm(4, 0, 1),))
        gain = (S.IamfGainSubblock(0, 4, S.IamfCurve("step", -6, -6)),)
        point = replace(first.elements[0], gain_smoothing=0)
        adm = replace(first.updates[0], kind="adm_cartesian", begin_time=0, end_time=0)
        for invalid in (frame(0, foreign), replace(first, elements=(replace(point, iamf_gains=(gain,)),)),
                        replace(first, elements=(point,), updates=(adm,))):
            original = replace(invalid.elements[0], layout_mixes=())
            with ooa.render.create_native(self.library, replace(invalid, elements=(original,))) as native:
                self.assertEqual(native.copy().elements, (original,))
            with self.assertRaises(ooa.Error) as rejected:
                ooa.render.create_native(self.library, invalid)
            self.assertEqual(rejected.exception.status_name, "invalid_argument")
        if not self.library.can_render_point_layout_mixes():
            return
        # Cover a gap, a nonmatching mono candidate, and whole frames
        # with and without a matrix. Both routes update one gain history.
        second = frame(4, replace(mix, begin=0, end=1), replace(mix, speakers=stereo[:1]),
                       replace(mix, begin=3, end=4))
        with self.library.renderer("2.0", sample_rate=48000) as renderer:
            blocks = [renderer.process(first), renderer.process(second), renderer.process(frame(8))]
        left_pcm, right_pcm = concatenate(blocks)
        x = y = 0
        for i in range(12):
            a, b = (-1, 0) if i in (1, 2, 4, 7) else (0, 0.5)
            x, y = (x + a) / 2, (y + b) / 2
            self.assertAlmostEqual(left_pcm[i], x, delta=1e-7)
            self.assertAlmostEqual(right_pcm[i], y, delta=1e-7)

    def point_impulse(self, position):
        S = ooa.scene
        source = S.Endpoint(position, 1)
        step = S.Update(7, "physical_linear", "initial", 0, 0, source, source)
        point = S.Element(7, "object", (3,), ())
        return S.SceneFrame(0, 48000, 0, 1, (0, 1), (3,), (array.array("f", [1]),), (point,), (step,))

    def test_adm_cartesian_selection(self):
        with self.assertRaises(ValueError):
            self.library.can_render_adm_allocentric("oamd_render")
        with self.assertRaises(ValueError):
            self.library.can_render_adm_allocentric_direct("oamd_render")
        for profile, mode in (("scene", "unknown"), ("oamd", "allocentric"), ("oamd", "direct"), ("oamd", "all")):
            with self.subTest(profile=profile, mode=mode), self.assertRaises(ValueError):
                self.library.renderer("5.1", sample_rate=48000, profile=profile, adm_cartesian=mode)
        features = self.library.capabilities()
        report = self.library.capability_report()
        for layout, feature in (("5.1", "scene_render"), ("binaural", "scene_binaural")):
            for mode, minor, key, query in (
                ("allocentric", 56, "adm_allocentric", self.library.can_render_adm_allocentric),
                ("direct", 57, "adm_allocentric_direct", self.library.can_render_adm_allocentric_direct),
            ):
                if layout == "binaural":
                    key += "_binaural"
                enabled = self.library.abi >= (1, minor) and features[feature]
                self.assertEqual(query(feature), enabled)
                self.assertEqual(report[key], enabled)
                with patch.object(self.library, "abi", (1, minor - 1) if enabled else self.library.abi):
                    with self.assertRaises(ooa.CapabilityError) as missing:
                        self.library.renderer(layout, sample_rate=48000, adm_cartesian=mode)
                    self.assertEqual(missing.exception.feature, key)
            with patch.object(self.library, "abi", min((1, 56), self.library.abi)):
                with self.assertRaises(ooa.CapabilityError):
                    self.library.renderer(layout, sample_rate=48000, adm_cartesian="all")

        if not features["scene_render"]:
            return
        origin = self.point_impulse((0, 0, 0))
        step = replace(origin.updates[0], kind="adm_cartesian", begin_time=0, end_time=0)
        origin = replace(origin, updates=(step,))

        def gains(**options):
            with self.library.renderer("5.1", sample_rate=48000, **options) as renderer:
                return tuple(plane[0] for plane in renderer.process(origin).planes)

        default = gains()
        self.assertEqual(default, gains(adm_cartesian="polar"))
        if not self.library.can_render_adm_allocentric():
            return
        # At the origin, half the power goes to C and half to the surround pair.
        allocated = gains(adm_cartesian="allocentric")
        self.assertNotEqual(default, allocated)
        for value, expected in zip(allocated, (0, 0, math.sqrt(.5), 0, .5, .5)):
            self.assertAlmostEqual(value, expected, delta=1e-6)

        if self.library.can_render_adm_allocentric("scene_binaural"):
            # The 9.1.6 virtual layout has a side pair at Y=0. Route the same
            # impulse through those two speakers directly, including the filter tail.
            sides = (ooa.Speaker(6, "side_left", 0, None), ooa.Speaker(7, "side_right", 0, None))
            bed = ooa.scene.Element(7, "direct_speakers", (3, 4), sides)
            reference = replace(origin, signal_ids=bed.signal_ids, planes=(array.array("f", [math.sqrt(.5)]),) * 2,
                                elements=(bed,), updates=())

            def ears(frame, **options):
                with self.library.renderer("binaural", sample_rate=48000, binaural_filters="oar-direct",
                                           **options) as renderer:
                    return concatenate([renderer.process(frame), renderer.drain()])

            expected = ears(reference)
            self.assertGreater(max(map(abs, expected[0])), 0)
            self.assertEqual(ears(origin, adm_cartesian="allocentric"), expected)

    def test_cartesian_direct_frame_round_trip(self):
        S = ooa.scene
        limits = (None, None)
        speaker = S.AdmDirectSpeaker(3, 0, 0, 1, 1, limits, limits, limits, None, None, None, (),
                                     cartesian=(-.5, .25, .125))
        for d in (speaker, replace(speaker, x_max=0), replace(speaker, screen_edge_lock=("left", "top")),
                  replace(speaker, x_min=-1, x_max=.5, y_min=-.25, y_max=1, z_min=0, z_max=.75)):
            element = S.Element(7, "adm_direct_speaker", (3,), (), d)
            frame = replace(self.point_impulse((0, 0, 0)), elements=(element,), updates=())
            if d != speaker:
                with patch.object(self.library, "abi", min((1, 56), self.library.abi)), \
                        self.assertRaises(ooa.CapabilityError):
                    ooa.render.create_native(self.library, frame)
                if self.library.abi < (1, 57):
                    continue
            with ooa.render.create_native(self.library, frame) as native:
                self.assertEqual(native.copy().elements, frame.elements)

    def test_cartesian_direct_and_object_modes(self):
        if not self.library.can_render_adm_allocentric_direct():
            self.skipTest("Cartesian DirectSpeakers need the ABI 1.57 scene renderer")
        S = ooa.scene
        # Separate impulses isolate the object at the origin and the rear-left speaker.
        origin = self.point_impulse((0, 0, 0))
        step = replace(origin.updates[0], kind="adm_cartesian", begin_time=0, end_time=0)
        limits = (None, None)
        direct = S.AdmDirectSpeaker(4, 0, 0, 1, 1, limits, limits, limits, None, None, None, (), cartesian=(-1, -1, 0))
        speaker = S.Element(8, "adm_direct_speaker", (4,), (), direct)
        mixed = replace(origin, sample_count=2, codec_valid=(0, 2), signal_ids=(3, 4),
                        planes=(array.array("f", [1, 0]), array.array("f", [0, 1])),
                        elements=(*origin.elements, speaker), updates=(step,))

        def gains(mode):
            with self.library.renderer("7.1.4", sample_rate=48000, adm_cartesian=mode) as renderer:
                return tuple(zip(*renderer.process(mixed).planes))

        old_point, old_speaker = gains("polar")
        point, rear = gains("all")
        self.assertNotEqual(old_point, point)
        self.assertNotEqual(old_speaker, rear)
        self.assertEqual(gains("direct"), (old_point, rear))
        self.assertEqual(gains("allocentric"), (point, old_speaker))
        self.assertEqual(rear, (0,) * 6 + (1,) + (0,) * 5)

        if self.library.can_render_adm_allocentric_direct("scene_binaural"):
            # On the virtual 9.1.6 layout the two signals feed the side pair and rear left.
            speakers = tuple(ooa.Speaker(i, ooa.ROLES[i], 0, None) for i in (6, 7, 8))
            bed = S.Element(7, "direct_speakers", (3, 4, 5), speakers)
            reference = replace(mixed, signal_ids=bed.signal_ids, elements=(bed,), updates=(),
                                planes=(array.array("f", [math.sqrt(.5), 0]),) * 2 + (mixed.planes[1],))

            def ears(frame, mode):
                with self.library.renderer("binaural", sample_rate=48000, binaural_filters="oar-direct",
                                           adm_cartesian=mode) as renderer:
                    return concatenate([renderer.process(frame), renderer.drain()])

            rear_bed = S.Element(8, "direct_speakers", (4,), (speakers[2],))
            direct_reference = replace(mixed, elements=(*origin.elements, rear_bed))
            self.assertEqual(ears(mixed, "direct"), ears(direct_reference, "polar"))
            self.assertEqual(ears(mixed, "all"), ears(reference, "polar"))

    def test_point_panner_selection(self):
        enabled = self.library.abi >= (1, 54) and self.library.capabilities()["scene_render"]
        self.assertEqual(self.library.can_render_psr_5_1(), enabled)
        self.assertEqual(self.library.capability_report()["psr_5_1"], enabled)
        for layout, profile, panner in (("5.1", "scene", "unknown"), ("5.1", "oamd", "psr-5.1"),
                                         ("7.1", "scene", "psr-5.1"), ("binaural", "scene", "psr-5.1")):
            with self.subTest(layout=layout, profile=profile, panner=panner), self.assertRaises(ValueError):
                self.library.renderer(layout, sample_rate=48000, profile=profile, point_panner=panner)
        with patch.object(self.library, "abi", (1, 53) if enabled else self.library.abi):
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.renderer("5.1", sample_rate=48000, point_panner="psr-5.1")
            self.assertEqual(missing.exception.feature, "psr_5_1")
        if not enabled:
            return

        # The upper left-front virtual speaker folds to FL alone in TS 103 584 Tables 34 and 60.
        frame = self.point_impulse((-.5, .5, math.sqrt(.5)))

        def gains(**options):
            with self.library.renderer("5.1", sample_rate=48000, **options) as renderer:
                return tuple(plane[0] for plane in renderer.process(frame).planes)

        default = gains()
        self.assertEqual(default, gains(point_panner="ear"))
        self.assertAlmostEqual(default[0], .921281, delta=1e-6)
        self.assertAlmostEqual(default[4], .340553, delta=1e-6)
        psr = gains(point_panner="psr-5.1")
        self.assertEqual(len(psr), 6)
        for value, expected in zip(psr, (1, 0, 0, 0, 0, 0)):
            self.assertAlmostEqual(value, expected, delta=1e-6)

    def test_point_panner_auto(self):
        enabled = self.library.abi >= (1, 55) and self.library.capabilities()["scene_render"]
        self.assertEqual(self.library.can_render_psr_auto(), enabled)
        self.assertEqual(self.library.capability_report()["psr_auto"], enabled)
        for layout, profile in (("5.1", "scene"), ("7.1.2", "scene"), ("binaural", "scene"), ("7.1", "oamd")):
            with self.subTest(layout=layout, profile=profile), self.assertRaises(ValueError):
                self.library.renderer(layout, profile=profile, sample_rate=48000, point_panner="psr-auto")
        with patch.object(self.library, "abi", (1, 54) if enabled else self.library.abi):
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.renderer("7.1", sample_rate=48000, point_panner="psr-auto")
            self.assertEqual(missing.exception.feature, "psr_auto")
        if not enabled:
            return

        # Lower front virtual centre. Fold the two -3 dB rays at ±45° onto the
        # front pair (±30°) and the next pair (±90° or ±110°).
        frame = self.point_impulse((0, math.sqrt(.5), -math.sqrt(.5)))
        for layout, count, angle in (("7.1", 8, 90), ("5.1.4", 10, 110), ("7.1.4", 12, 90)):
            scale = 10 ** (-3 / 20) / math.sin(math.radians(angle - 30))
            front = scale * math.sin(math.radians(angle - 45))
            side = scale * math.sin(math.radians(15))
            expected = (front, front, 1, 0, side, side) + (0,) * (count - 6)
            norm = math.hypot(*expected)
            with self.subTest(layout=layout), self.library.renderer(
                    layout, sample_rate=48000, point_panner="psr-auto") as renderer:
                planes = renderer.process(frame).planes
                self.assertEqual(len(planes), count)
                for plane, gain in zip(planes, expected):
                    self.assertAlmostEqual(plane[0], gain / norm, delta=1e-6)

    def test_psr_near_field_and_spread(self):
        enabled = self.library.abi >= (1, 56) and self.library.capabilities()["scene_render"]
        self.assertEqual(self.library.can_render_psr_extent(), enabled)
        self.assertEqual(self.library.capability_report()["psr_extent"], enabled)
        if not enabled:
            return
        with patch.object(self.library, "abi", (1, 55)):
            self.assertFalse(self.library.can_render_psr_extent())
            self.assertTrue(self.library.can_render_psr_auto())

        S = ooa.scene
        frame = self.point_impulse((0, 1, 0))
        point = replace(frame.elements[0], point_controls=S.PointControls(spreads=(S.PointSpread(0, 1, 90, 30),)),
                        point_geometry=S.PointGeometry(radii=(S.PointRadius(0, 1, .5, .5),)))
        for layout, panner in (("5.1", "psr-5.1"), ("7.1.4", "psr-auto")):
            with self.subTest(layout=layout), self.library.renderer(
                    layout, sample_rate=48000, point_panner=panner, adm_cartesian="allocentric") as renderer:
                block = renderer.process(replace(frame, elements=(point,)))
                powers = [plane[0] ** 2 for plane in block.planes]
                self.assertEqual(powers.pop(3), 0)
                self.assertAlmostEqual(sum(powers), 1, delta=1e-6)
                # At radius 0.5 half the power is uniform. The angular spread
                # adds more to front left than to the speaker behind the listener.
                self.assertGreaterEqual(min(powers), .5 / len(powers) - 1e-6)
                self.assertGreater(powers[0], powers[-1])

    def test_point_controls_roundtrip_and_legacy(self):
        S = ooa.scene
        if self.library.abi < (1, 34) and not hasattr(S, "PointControls"):
            self.skipTest("installed Python package predates point controls")
        centre = ooa.Speaker(2, "centre", 0, (0, 0, 1))
        spread = S.PointSpread(0, 1, 18, 24)
        controls = S.PointControls(True, 72, (centre,), (spread, S.PointSpread(2, 4, 360, 180)))
        point = S.Endpoint((0, 1, 0), 1)
        step = S.Update(7, "physical_linear", "initial", 0, 0, point, point)

        def frame(value):
            element = S.Element(7, "object", (3,), (), point_controls=value)
            return S.SceneFrame(0, 48000, 0, 4, (0, 4), (3,), (array.array("f", [1] * 4),), (element,), (step,))

        with ooa.render.create_native(self.library, frame(None)) as native:
            self.assertIsNone(native.copy().elements[0].point_controls)
        with patch.object(self.library, "abi", (1, 33)), self.assertRaises(ooa.CapabilityError) as old:
            ooa.render.create_native(self.library, frame(controls))
        self.assertEqual(old.exception.feature, "point_controls")
        if self.library.abi < (1, 34):
            return
        for value in (S.PointControls(), controls):
            with ooa.render.create_native(self.library, frame(value)) as native:
                copied = native.copy()
            self.assertEqual(copied.elements[0].point_controls, value)
        for invalid in (replace(spread, begin=2**32), replace(spread, end=2**32 + 1)):
            with self.assertRaises(ValueError):
                ooa.render.create_native(self.library, frame(replace(controls, spreads=(invalid,))))
        for bad in (replace(controls, snap_angle=math.nan), replace(controls, spreads=(spread, spread)),
                    replace(controls, spreads=(replace(spread, end=5),)),
                    replace(controls, spreads=(replace(spread, second=361),)),
                    replace(controls, excluded=(ooa.Speaker(3, "lfe", 0, None),))):
            with self.subTest(bad=bad), self.assertRaises(ooa.Error) as invalid:
                ooa.render.create_native(self.library, frame(bad))
            self.assertEqual(invalid.exception.status_name, "invalid_argument")

    def test_point_control_exclusion_clears_only_one_matrix_feed(self):
        self.require("scene_render")
        if self.library.abi < (1, 34):
            self.skipTest("requires point controls")
        S = ooa.scene
        stereo = (ooa.Speaker(0, "front_left", 0, None), ooa.Speaker(1, "front_right", 0, None))
        mix = S.LayoutMix(0, 2, stereo, (S.MixTerm(3, 0, 1), S.MixTerm(3, 1, -0.5)))
        point = S.Endpoint((0, 1, 0), 0.25)
        controls = S.PointControls(snap_angle=90, spreads=(S.PointSpread(0, 2, 180, 60),))
        with self.library.renderer("2.0", sample_rate=48000) as renderer:
            blocks = []
            for start, excluded in ((0, ()), (2, stereo[:1]), (4, ())):
                element = S.Element(7, "object", (3,), (), gain_smoothing=0.5, layout_mixes=(mix,),
                                    point_controls=replace(controls, excluded=excluded))
                step = S.Update(7, "physical_linear", "initial", start, start, point, point)
                scene = S.SceneFrame(0, 48000, start, 2, (0, 2), (3,), (array.array("f", [1, 1]),),
                                     (element,), (step,))
                blocks.append(renderer.process(scene))
        left, right = concatenate(blocks)
        self.assertEqual(list(left), [0.5, 0.75, 0, 0, 0.5, 0.75])
        self.assertEqual(list(right), [-0.5 * (1 - 0.5 ** n) for n in range(1, 7)])

    def test_point_geometry_roundtrip_and_legacy(self):
        S = ooa.scene
        if self.library.abi < (1, 35) and not hasattr(S, "PointGeometry"):
            self.skipTest("installed Python package predates point geometry")
        source = S.Endpoint((0, 1, 0), 1)
        update = S.Update(7, "physical_linear", "initial", 0, 0, source, source)
        radius = S.PointRadius(0, 2, 0, 5)
        geometry = S.PointGeometry(S.PointScreen(180, 1.78), (radius, S.PointRadius(3, 4, 2, 0.5)))

        def frame(value):
            point = S.Element(7, "object", (3,), (), point_geometry=value)
            return S.SceneFrame(0, 48000, 0, 4, (0, 4), (3,), (array.array("f", [1] * 4),), (point,), (update,))

        with ooa.render.create_native(self.library, frame(None)) as native:
            self.assertIsNone(native.copy().elements[0].point_geometry)
        with patch.object(self.library, "abi", (1, 34)), self.assertRaises(ooa.CapabilityError) as old:
            ooa.render.create_native(self.library, frame(geometry))
        self.assertEqual(old.exception.feature, "point_geometry")
        if self.library.abi < (1, 35):
            return
        for value in (S.PointGeometry(), geometry):
            with ooa.render.create_native(self.library, frame(value)) as native:
                copied = native.copy()
            self.assertEqual(copied.elements[0].point_geometry, value)
        for bad in (replace(radius, begin=2**32), replace(radius, end=2**32 + 2)):
            with self.assertRaises(ValueError):
                ooa.render.create_native(self.library, frame(S.PointGeometry(radii=(bad,))))
        for bad in (S.PointGeometry(S.PointScreen(0, 1)), S.PointGeometry(S.PointScreen(181, 1)),
                    S.PointGeometry(S.PointScreen(80, 0)), S.PointGeometry(radii=(radius, radius)),
                    S.PointGeometry(radii=(replace(radius, end=5),)),
                    S.PointGeometry(radii=(replace(radius, radius=-1),)),
                    S.PointGeometry(radii=(replace(radius, radius_aux=math.inf),))):
            with self.subTest(bad=bad), self.assertRaises(ooa.Error) as invalid:
                ooa.render.create_native(self.library, frame(bad))
            self.assertEqual(invalid.exception.status_name, "invalid_argument")

    def test_point_geometry_precedes_snap_and_yields_to_a_layout_mix(self):
        self.require("scene_render")
        if self.library.abi < (1, 35):
            self.skipTest("requires point geometry")
        S = ooa.scene
        angle = math.radians(16)
        source = S.Endpoint((-math.sin(angle), math.cos(angle), 0), 1)
        update = S.Update(7, "physical_linear", "initial", 0, 0, source, source)
        geometry = S.PointGeometry(S.PointScreen(80, 1.78), (S.PointRadius(0, 2, 2, 2), S.PointRadius(3, 4, 4, 4)))
        with self.library.renderer("5.1", sample_rate=48000, screen=S.PolarScreen(width_azimuth=120)) as renderer:
            # Screen mapping moves 16° to 24°, within 7° of FL. Only
            # sample 1 follows the signed right-hand send at full level.
            mix = S.LayoutMix(1, 2, renderer.speakers[:2], (S.MixTerm(3, 1, -1),), extend=True)
            point = S.Element(7, "object", (3,), (), layout_mixes=(mix,), point_controls=S.PointControls(snap_angle=14),
                              point_geometry=geometry)
            scene = S.SceneFrame(0, 48000, 0, 4, (0, 4), (3,), (array.array("f", [1] * 4),), (point,), (update,))
            block = renderer.process(scene)
        expected = ([0.5, 0, 1, 0.25], [0, -1, 0, 0], *([0] * 4 for _ in range(4)))
        for actual, target in zip(block.planes, expected):
            for value, level in zip(actual, target):
                self.assertAlmostEqual(value, level, delta=1e-7)

    def test_reset_gain_history_only_restarts_the_marked_object(self):
        scene = ooa.scene
        if self.library.abi < (1, 29) and not hasattr(scene.Element, "reset_gain_history"):
            self.skipTest("installed Python package predates per-element gain reset")

        def frame(start, restart=False):
            elements = tuple(scene.Element(i, "object", (3,), (), gain_smoothing=0.5,
                                           reset_gain_history=restart and i == 1) for i in (1, 2))
            updates = []
            for element, x in zip(elements, (-0.5, 0.5)):
                gain = 0.0 if element.reset_gain_history else 1.0
                point = scene.Endpoint((x, 0.75 ** 0.5, 0), gain)
                updates.append(scene.Update(element.id, "physical_linear", "initial", start, start, point, point))
            return scene.SceneFrame(0, 48000, start, 1, (0, 1), (3,), (array.array("f", [1]),),
                                    elements, tuple(updates))

        marked = frame(1, restart=True)
        if self.library.abi < (1, 29):
            with ooa.render.create_native(self.library, frame(0)) as old:
                self.assertEqual(old.copy().elements, frame(0).elements)
            with self.assertRaises(ooa.Error) as rejected:
                ooa.render.create_native(self.library, marked)
            self.assertEqual(rejected.exception.status_name, "unsupported")
            return
        with ooa.render.create_native(self.library, marked) as native:
            restored = native.copy()
        self.assertEqual(restored.elements, marked.elements)
        if self.library.capabilities()["scene_render"]:
            # A reused ID on the left starts silent. The right continues
            # its step response from the previous frame on the same PCM.
            with self.library.renderer("5.1", sample_rate=48000) as renderer:
                for f, left, right in ((frame(0), 0.5, 0.5), (restored, 0, 0.75), (frame(2), 0.5, 0.875)):
                    block = renderer.process(f)
                    self.assertAlmostEqual(block.planes[0][0], left)
                    self.assertAlmostEqual(block.planes[1][0], right)

    def test_scene_clone_continues_gain_and_sample_clock(self):
        self.require("scene_render")
        scene = ooa.scene
        point = scene.Endpoint((-0.5, 0.75 ** 0.5, 0), 1.0)
        element = scene.Element(1, "object", (3,), (), gain_smoothing=0.5)

        def frame(epoch, start):
            step = scene.Update(1, "physical_linear", "initial", start, start, point, point)
            return scene.SceneFrame(epoch, 48000, start, 1, (0, 1), (3,), (array.array("f", [1]),), (element,), (step,))

        epoch = (1 << 40) + 9
        with self.library.renderer("5.1", sample_rate=48000) as renderer:
            self.assertAlmostEqual(renderer.process(frame(0, -1)).planes[0][0], 0.5)
            with self.assertRaises(ValueError):
                renderer.clone(-1)
            branch = renderer.clone(epoch)
            self.addCleanup(branch.close)
            reference = renderer.process(frame(0, 0))
            self.assertAlmostEqual(reference.planes[0][0], 0.75)
            self.assertIsNone(renderer.drain())
        with self.assertRaises(ooa.ClosedError):
            renderer.clone(epoch)
        with branch:
            self.assertEqual(branch.speakers, renderer.speakers)
            self.assertEqual(branch.process(frame(epoch, 0)), reference)
            self.assertAlmostEqual(branch.process(frame(epoch, 1)).planes[0][0], 0.875)

    def test_binaural_clone_retains_partial_blocks_and_tail(self):
        self.require("scene_binaural")
        left = ooa.Speaker(0, "front_left", 0, None)
        bed = ooa.scene.Element(3, "direct_speakers", (11,), (left,))
        signal = array.array("f", [0]) * 317
        signal[240], signal[303] = 1.0, -0.5
        first = ooa.scene.SceneFrame(5, 48000, -91, len(signal), (None, None), (11,), (signal,), (bed,))
        silence = replace(first, start_sample=226, sample_count=103, planes=(array.array("f", [0]) * 103,))
        with self.library.renderer("binaural", sample_rate=48000, epoch=5) as ordinary:
            with self.assertRaises(ooa.Error) as refused:
                ordinary.clone(6)
            self.assertEqual(refused.exception.status_name, "unsupported")
        with self.library.renderer("binaural", sample_rate=48000, epoch=5, binaural_block_samples=128,
                                   binaural_filters="oar-direct", cloneable=True) as source:
            source.process(first)
            branch = source.clone(6)
            self.addCleanup(branch.close)
            reference, tail = source.process(silence), source.drain()
            self.assertGreater(max(map(abs, tail.planes[0])), 0)
        with branch:
            self.assertEqual((branch.layout, branch.filters.name, branch.delay_samples, branch.tail_samples),
                             ("binaural", "oar-direct", 127, 382))
            self.assertEqual(branch.process(replace(silence, epoch=6)), reference)
            self.assertEqual(branch.drain(), tail)
            self.assertIsNone(branch.drain())
            branch.reset(7)
            branch.add_head_pose(0, (1, 0, 0, 0))
            with self.assertRaises(ooa.Error) as refused:
                branch.clone(8)
            self.assertEqual(refused.exception.status_name, "unsupported")

    def test_binaural_clone_keeps_motion_and_future_poses(self):
        if not hasattr(self.library, "can_clone_head_poses") or not self.library.can_clone_head_poses():
            self.skipTest("requires ABI 1.97 binaural head-pose snapshots")
        left = ooa.Speaker(0, "front_left", 0, None)
        bed = ooa.scene.Element(3, "direct_speakers", (11,), (left,))
        signal = array.array("f", [((n * 7919 + 13) % 1009) / 1009 - 0.5 for n in range(1203)])

        def frame(epoch, begin, end):
            return ooa.scene.SceneFrame(epoch, 48000, begin - 117, end - begin, (None, None), (11,),
                                        (signal[begin:end],), (bed,))

        def pose(yaw):
            half = math.radians(yaw) / 2
            return math.cos(half), 0, 0, math.sin(half)

        def prefix(renderer):
            for sample, yaw in ((-117, 0), (101, 65), (590, -60), (975, 10)):
                renderer.add_head_pose(sample, pose(yaw))
            # Three complete blocks and 61 pending samples, partway through a turn.
            return renderer.process(frame(5, 0, 445))

        options = dict(sample_rate=48000, epoch=5, binaural_block_samples=128, binaural_filters="oar-direct")
        with self.library.renderer("binaural", **options) as ordinary:
            head = prefix(ordinary)
            expected = ordinary.process(frame(5, 445, len(signal)))
            tail = ordinary.drain()
            self.assertTrue(any(tail.planes[0]))
        for cloneable in (False, True):
            with self.subTest(cloneable=cloneable), self.library.renderer(
                    "binaural", clone_head_poses=True, cloneable=cloneable, **options) as source:
                self.assertEqual(prefix(source), head)
                with source.clone(6) as branch:
                    # Change the queued trajectory on the original only.
                    source.add_head_pose(975, pose(100))
                    self.assertNotEqual(source.process(frame(5, 445, len(signal))).planes, expected.planes)
                    source.close()
                    self.assertEqual(branch.process(frame(6, 445, len(signal))), expected)
                    self.assertEqual(branch.drain(), tail)
                    self.assertIsNone(branch.drain())

    def test_binaural_scene_rendering(self):
        if not self.library.capabilities()["scene_binaural"]:
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.renderer("binaural", sample_rate=48000)
            self.assertEqual(missing.exception.feature, "scene_binaural")
            return
        for arguments in ({"binaural_block_samples": 31}, {"binaural_block_samples": 16385}):
            with self.subTest(arguments=arguments), self.assertRaises(ValueError):
                self.library.renderer("binaural", sample_rate=48000, **arguments)
        with self.assertRaises(ValueError):
            self.library.renderer("5.1", sample_rate=48000, binaural_block_samples=256)
        with self.assertRaises(ooa.Error) as rate:
            self.library.renderer("binaural", sample_rate=44100)
        self.assertEqual(rate.exception.status_name, "unsupported")

        # A first-order plane wave from the left: W and Y of one signal.
        S = ooa.scene
        signal = array.array("f", [((n * 7919 + 13) % 1009) / 1009 - 0.5 for n in range(1000)])
        element = S.Element(7, "hoa", (11, 12), (), hoa_normalization="sn3d",
                            hoa_components=(S.HoaComponent(0, 0), S.HoaComponent(1, -1)))

        def render(cuts, **options):
            planes = [array.array("f"), array.array("f")]
            with self.library.renderer("binaural", sample_rate=48000, epoch=5, **options) as renderer:
                self.assertEqual(renderer.speakers, ())
                for begin, end in zip((0,) + cuts, cuts + (1000,)):
                    part = signal[begin:end]
                    block = renderer.process(S.SceneFrame(5, 48000, begin, end - begin, (None, None), (11, 12),
                                                          (part, part), (element,)))
                    self.assertEqual((block.start_sample, block.sample_count), (begin, end - begin))
                    for plane, samples in zip(planes, block.planes):
                        plane.extend(samples)
                tail = renderer.drain()
                self.assertEqual((tail.start_sample, tail.sample_count), (1000, renderer.tail_samples))
                self.assertIsNone(renderer.drain())
                for plane, samples in zip(planes, tail.planes):
                    plane.extend(samples)
                return (renderer.delay_samples, renderer.tail_samples), planes

        # A frame too long for the remaining signed clock is a retryable
        # input error. The accepted impulse still reaches the ears.
        with self.library.renderer("binaural", sample_rate=48000, epoch=5) as renderer:
            end = 2**63 - 1 - renderer.tail_samples
            def near_end(start, values):
                part = array.array("f", values)
                return S.SceneFrame(5, 48000, start, len(part), (None, None), (11, 12), (part, part), (element,))
            renderer.process(near_end(end - 2, [1.0]))
            with self.assertRaises(ooa.Error) as invalid:
                renderer.process(near_end(end - 1, [0.0, 0.0]))
            self.assertEqual(invalid.exception.status_name, "invalid_argument")
            renderer.process(near_end(end - 1, [0.0]))
            tail = renderer.drain()
            self.assertEqual(tail.start_sample + tail.sample_count, 2**63 - 1)
            self.assertGreater(max(map(abs, tail.planes[0])), 0)

        sizes, planes = render(())
        self.assertEqual(sizes, (255, 8191 + 255))
        self.assertEqual(render((1, 700)), (sizes, planes))  # The division into frames changes nothing.
        left, right = (sum(v * v for v in plane) for plane in planes)
        self.assertGreater(left, 4 * right)
        sizes, aligned = render((), binaural_block_samples=32)
        self.assertEqual(sizes, (31, 8191 + 31))
        for plane, other in zip(planes, aligned):
            self.assertLess(max(abs(a - b) for a, b in zip(plane[255:], other[31:])), 1e-5)
        self.assertEqual(render((), decorrelate=True)[0], (510, 8191 + 511 + 255))

        # The named filter sets, one of them taken between two frames.
        sets = self.library.binaural_filters()
        self.assertEqual([(s.name, s.sample_rate, s.length) for s in sets],
                         [("oar-ambient", 48000, 8192), ("oar-direct", 48000, 256), ("oar-reverberant", 48000, 8192)])
        self.assertTrue(all(len(s.sha256) == 64 and s.source and s.description for s in sets))
        direct = render((), binaural_filters="oar-direct")
        self.assertEqual(direct[0], (255, 255 + 255))
        for invalid in ("", "direct"):
            with self.assertRaises(ValueError):
                self.library.renderer("binaural", sample_rate=48000, binaural_filters=invalid)
        with self.assertRaises(ValueError):
            self.library.renderer("5.1", sample_rate=48000, binaural_filters="oar-direct")
        with self.library.renderer("5.1", sample_rate=48000) as renderer, self.assertRaises(ValueError):
            renderer.select_filters("oar-direct")

        def frame(begin, end):
            part = signal[begin:end]
            return S.SceneFrame(5, 48000, begin, end - begin, (None, None), (11, 12), (part, part), (element,))

        with self.library.renderer("binaural", sample_rate=48000, epoch=5) as renderer:
            renderer.process(frame(0, 400))
            renderer.select_filters("oar-direct")
            self.assertEqual((renderer.filters.name, renderer.tail_samples), ("oar-direct", 510))
            renderer.process(frame(400, 1000))
            self.assertEqual(renderer.drain().sample_count, 8191 + 255 - 600)  # The room still rings.
            renderer.reset(5)
            head = renderer.process(frame(0, 1000))
            end = renderer.drain()
            for plane, first, last in zip(direct[1], head.planes, end.planes):
                self.assertEqual(plane, first + last)

        # The head turned to the source: alike in both ears, until reset() discards the pose.
        with self.library.renderer("binaural", sample_rate=48000, epoch=5) as renderer:
            for sample, pose, error in ((0, (1, 1, 0, 0), ooa.Error), (0.5, (1, 0, 0, 0), TypeError),
                                        (1 << 63, (1, 0, 0, 0), ValueError), (0, (1, 0, 0), ValueError)):
                with self.subTest(sample=sample, pose=pose), self.assertRaises(error):
                    renderer.add_head_pose(sample, pose)
            renderer.add_head_pose(0, (0.5 ** 0.5, 0, 0, 0.5 ** 0.5))
            left, right = (sum(v * v for v in p) for p in renderer.process(frame(0, 1000)).planes)
            self.assertLess(abs(left / right - 1), 0.1)
            renderer.reset(5)
            left, right = (sum(v * v for v in p) for p in renderer.process(frame(0, 1000)).planes)
            self.assertGreater(left, 4 * right)
        with self.library.renderer("5.1", sample_rate=48000) as renderer, self.assertRaises(ooa.Error) as refused:
            renderer.add_head_pose(0, (1, 0, 0, 0))
        self.assertEqual(refused.exception.status_name, "unsupported")

    def test_native_frames_belong_to_the_loaded_library(self):
        self.require("scene_render")
        if peer_library is None:
            # Load a second image even when only one SDK is available. On Windows
            # the process must exit before the temporary DLL can be removed.
            peer = self.work / ("peer-" + library_path.name)
            shutil.copyfile(library_path, peer)
            result = subprocess.run([sys.executable, "-B", __file__, "--library", library_path, "--python-dir",
                                     python_dir, "--peer-library", peer, "SceneTests." + self._testMethodName],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return
        same = ooa.Library(library_path)
        other = ooa.Library(peer_library)
        left = ooa.Speaker(0, "front_left", 0, None)
        bed = ooa.scene.Element(3, "direct_speakers", (11,), (left,))
        frame = ooa.scene.SceneFrame(0, 48000, 0, 2, (None, None), (11,), (array.array("f", [0.5, -0.25]),), (bed,))
        with ooa.render.create_native(self.library, frame) as native, \
                same.renderer("2.0", sample_rate=48000) as shared, other.renderer("2.0", sample_rate=48000) as foreign:
            self.assertEqual(shared.process(native).planes[0], frame.planes[0])
            with self.assertRaises(ValueError):
                foreign.process(native)
            self.assertEqual(foreign.process(native.copy()).planes[0], frame.planes[0])

    def test_custom_oamd_layout_contract(self):
        channel = ooa.Speaker(19, "custom", 1, (12.5, -5, 2.5))
        polar = "ooa-polar-v1"
        options = dict(sample_rate=48000, profile="oamd")
        for count in (0, 65):
            layout = [replace(channel, custom_id=i + 1) for i in range(count)]
            with self.subTest(count=count), self.assertRaises(ValueError):
                self.library.renderer(layout, **options)
        with self.assertRaises(TypeError):
            self.library.renderer([channel, (0, 0, 1)], **options)
        with self.assertRaises(ValueError):
            self.library.renderer([channel], sample_rate=48000)
        with self.assertRaises(ValueError):
            self.library.renderer([channel], native_profile="ooa-room-v1", **options)
        from ooa import render
        custom_truehd = hasattr(render, "POLAR_PROFILE")
        if custom_truehd:
            with self.assertRaises(ValueError):
                self.library.truehd_reader(layout=(channel,), native_profile="ooa-room-v1")
            with self.assertRaises(ValueError):
                self.library.truehd_reader(layout=[channel] * 65)
            # Profile 6 was already available for named targets before the
            # TrueHD config could carry an array of speakers.
            with patch.object(self.library, "abi", (1, 106)), self.assertRaises(ooa.CapabilityError) as old:
                self.library.truehd_reader(layout=(channel,), native_profile=polar)
            self.assertEqual(old.exception.feature, "truehd_custom_layout")

        # A library can predate this algorithm while implementing the same ABI.
        query = self.library._query

        def without_polar(feature, profile=None, **kwargs):
            if feature in (ooa.OAMD_RENDER, ooa.TRUEHD_RENDER) and profile == 6:
                return ooa.CapabilityInfo()
            return query(feature, profile, **kwargs)

        with patch.object(self.library, "_query", side_effect=without_polar):
            self.assertNotIn(polar, self.library.capability_report()["native_render_profiles"])
            for selected in (None, polar):
                with self.subTest(profile=selected), self.assertRaises(ooa.CapabilityError):
                    self.library.renderer((channel,), native_profile=selected, **options)
            if custom_truehd and self.library.abi >= (1, 107) and self.library.feature_support("truehd_render"):
                with self.assertRaises(ooa.CapabilityError) as unavailable:
                    self.library.truehd_reader(layout=(channel,))
                self.assertEqual(unavailable.exception.feature, polar)

        if not query(ooa.OAMD_RENDER, 6).supported:
            with self.assertRaises(ooa.CapabilityError):
                self.library.renderer((channel,), **options)
            return
        for layout in ((channel, channel), (replace(channel, custom_id=0),), (replace(channel, position=None),),
                       (replace(channel, position=(0, 91, 1)),), (replace(channel, position=(0, 0, 0)),),
                       (ooa.Speaker(3, "lfe", 0, None), ooa.Speaker(30, "lfe2", 0, None))):
            with self.subTest(layout=layout), self.assertRaises(ooa.Error):
                self.library.renderer(layout, **options)
        with self.assertRaises(ValueError):
            self.library.renderer([replace(channel, custom_id=1 << 32)], **options)

    def test_custom_oamd_joc_pcm(self):
        self.require("decode", "joc", "oamd_render")
        if not self.library._query(ooa.OAMD_RENDER, 6).supported:
            self.skipTest("this library lacks the polar renderer")
        with self.library.decoder(intent="scene", native=True) as decoder:
            config, *frames = decoder.decode(ooa.read_chunks(self.room, 7))
        for frame in frames:
            self.addCleanup(frame.release)
        self.assertTrue(frames)

        def render(layout, selected=None):
            expected = tuple(layout)
            with self.library.renderer(layout, profile="oamd", native_profile=selected,
                                       sample_rate=config.sample_rate, epoch=config.epoch) as renderer:
                if isinstance(layout, list):
                    layout.clear()
                self.assertEqual(renderer.layout, expected)
                self.assertEqual(renderer.speakers, expected)
                blocks = [renderer.process(frame) for frame in frames]
                for frame, block in zip(frames, blocks):
                    info = frame.info()
                    self.assertEqual((block.native_profile, len(block.planes), block.start_sample, block.sample_count),
                                     (6, len(expected), info.start_sample, info.sample_count))
                self.assertIsNone(renderer.drain())
            return concatenate(blocks)

        # c_api_room.ec3 carries two top-back bed feeds. Keep each custom
        # identity stationary while exchanging the actual directions.
        left = ooa.Speaker(19, "custom", 101, (135, 30, 1.25))
        right = ooa.Speaker(19, "custom", 0xffffffff, (-135, 30, 1.25))
        pair = render((left, right))
        swapped = render([replace(left, position=right.position), replace(right, position=left.position)])
        self.assertNotEqual(pair[0], pair[1])
        for a, b in zip(pair, reversed(swapped)):
            self.assertLess(max(abs(x - y) for x, y in zip(a, b)), 1e-6)
            self.assertGreater(max(map(abs, a)), 1e-3)
        mono, = render([ooa.Speaker(19, "custom", 7, (0, 0, 1))])
        self.assertGreater(max(map(abs, mono)), 1e-3)

        # The same physical speakers, including the named LFE, can also
        # arrive through the preset selector with an explicit polar profile.
        with self.library.renderer("7.1.4", sample_rate=config.sample_rate, epoch=config.epoch,
                                   profile="oamd", native_profile="ooa-polar-v1") as named:
            from_array = render(named.speakers)
            from_preset = concatenate(named.process(frame) for frame in frames)
            self.assertEqual(from_array, from_preset)

        with_bass = render([left, ooa.Speaker(3, "lfe", 0, None),
                            ooa.Speaker(30, "lfe2", 0, (-60, -20, 1.5)), right])
        self.assertEqual(with_bass[::3], pair)
        self.assertFalse(any(with_bass[1]) or any(with_bass[2]))  # No LFE source.

        # Four or more elevated feeds give the same height trim. Isolate the
        # two signals on their exact axes, then use the spherical cosine rule
        # to predict the inverse squared chord weights of the whole ring.
        a, b, _, _ = render((left, right, ooa.Speaker(19, "custom", 3, (30, 30, 1)),
                             ooa.Speaker(19, "custom", 4, (-30, 30, 1))))
        ring = tuple(ooa.Speaker(19, "custom", i + 1, (360 * i / 64 - 177, 15, 2.5)) for i in range(64))
        forward = render(list(ring))
        backward = render(ring[::-1], "ooa-polar-v1")

        def weights(source):
            high, low = math.radians(30), math.radians(15)
            vertical = math.sin(high) * math.sin(low)
            horizontal = math.cos(high) * math.cos(low)
            gains = [1 / (1 - vertical - horizontal * math.cos(math.radians(s.position[0] - source))) for s in ring]
            norm = math.sqrt(sum(g * g for g in gains))
            return [g / norm for g in gains]

        for channel, (pcm, reverse, l, r) in enumerate(zip(forward, reversed(backward), weights(135), weights(-135))):
            self.assertTrue(all(map(math.isfinite, pcm)))
            self.assertGreater(max(map(abs, pcm)), 1e-4, channel)
            self.assertLess(max(abs(x - y) for x, y in zip(pcm, reverse)), 1e-6, channel)
            self.assertLess(max(abs(v - l * x - r * y) for v, x, y in zip(pcm, a, b)), 1e-6, channel)

    def test_object_identity_and_timing_cannot_alias_by_integer_wrap(self):
        scene = ooa.scene
        point = scene.Endpoint((0.5, 0.75 ** 0.5, 0), 1.0)
        step = scene.Update(1, "physical_linear", "initial", 1, 1, point, point)
        element = scene.Element(1, "object", (3,), (), gain_smoothing=0.5)
        frame = scene.SceneFrame(0, 48000, 1, 1, (0, 1), (3,), (array.array("f", [1]),), (element,), (step,))
        wrap = 1 << 64
        cases = {
            "element": replace(frame, elements=(replace(element, id=wrap + 1),),
                               updates=(replace(step, element_id=wrap + 1),)),
            "signal": replace(frame, elements=(replace(element, signal_ids=(wrap + 3,)),)),
            "epoch": replace(frame, epoch=wrap),
            "start": replace(frame, start_sample=1 - wrap),
            "motion": replace(frame, updates=(replace(step, begin_sample=wrap + 1, end_sample=wrap + 1),)),
            "validity": replace(frame, codec_valid=(0, (1 << 32) + 1)),
            "sample clock": replace(frame, sample_rate=(1 << 32) + 48000),
        }
        for name, invalid in cases.items():
            with self.subTest(name=name), self.assertRaises(ValueError):
                ooa.render.create_native(self.library, invalid)
        for role, custom in ((1 << 32, 0), (0, 1 << 32)):
            speaker = ooa.Speaker(role, "front_left", custom, None)
            bed = scene.Element(1, "direct_speakers", (3,), (speaker,))
            with self.subTest(role=role, custom_id=custom), self.assertRaises(ValueError):
                ooa.render.create_native(self.library, replace(frame, elements=(bed,), updates=()))
        with ooa.render.create_native(self.library, frame) as native:
            self.assertEqual(native.copy().elements, frame.elements)

    def test_output_gain_round_trip_and_legacy_rejection(self):
        if self.library.abi < (1, 27) and not hasattr(ooa.scene.SceneFrame, "output_gains"):
            self.skipTest("installed Python package predates frame output gains")
        gains = ((2, 0.5), (5, 1.0), (7, 0.25), (11, 2.0))
        speaker = ooa.Speaker(0, "front_left", 0, None)
        bed = ooa.scene.Element(1, "direct_speakers", (3,), (speaker,))
        frame = ooa.scene.SceneFrame(0, 48000, 0, 1, (0, 1), (3,), (array.array("f", [0.5]),), (bed,),
                                     output_gains=gains)
        with patch.object(self.library, "abi", (1, 26)), self.assertRaises(ooa.CapabilityError) as old:
            ooa.render.create_native(self.library, frame)
        self.assertEqual(old.exception.feature, "frame_output_gains")
        if self.library.abi < (1, 27):
            return
        with ooa.render.create_native(self.library, frame) as native:
            copy = native.copy()
        self.assertEqual(copy.output_gains, gains)
        with self.assertRaises(ValueError):
            ooa.render.create_native(self.library, replace(frame, output_gains=((2 ** 32 + 2, 1.0),)))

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
        if cli is None or stream_cli:
            self.skipTest("requires the file CLI inspect command")
        with self.library.decoder(intent="inspect") as decoder:
            frames = [e for e in decoder.decode(ooa.read_chunks(self.room)) if isinstance(e, ooa.scene.SceneFrame)]
        rows = [json.loads(line) for line in run_native([cli, "inspect", self.room], check=True, stdout=subprocess.PIPE).stdout.splitlines()]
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

    def test_query_native_frame_render_and_prepare(self):
        self.require("decode", "joc", "oamd_render", "oamd_prepare")
        if self.library.abi < (1, 135):
            self.skipTest("requires frame render queries")
        with self.library.decoder(intent="scene", native=True, epoch=42) as decoder:
            config, first, tail = decoder.decode(ooa.read_chunks(self.room, 7))
        options = dict(profile="oamd", native_profile="ooa-room-v1")
        with first, tail, self.library.renderer("7.1.4", sample_rate=config.sample_rate, epoch=config.epoch,
                                                **options) as renderer:
            original = first.copy()
            process = self.library.query_frame_render(first, "7.1.4", **options)
            plan = self.library.query_frame_render(first, "7.1.4", mode="prepare", **options)
            self.assertEqual(first.copy(), original)
            block = renderer.process(first)
            self.assertEqual((process.support, process.channel_count, process.native_profile, process.delay_samples),
                             ("yes", len(block.planes), block.native_profile, block.delay_samples))
            self.assertEqual(plan, process)
            expected = renderer.process(tail)
            renderer.reset(config.epoch)
            self.assertEqual(renderer.process(first), block)
            self.library.query_frame_render(tail, "7.1.4", mode="prepare", **options)
            self.assertEqual(renderer.process(tail), expected)

    def test_native_rendering_matches_the_cli(self):
        self.require("decode", "joc", "oamd_render")
        if cli is None:
            self.skipTest("the SDK has no ooa CLI")
        targets = [("5.1.4", None), ("5.1.4", "ooa-room-v1")]
        targets.extend((layout, None) for layout in ("5.1.2-top-front", "5.1.6", "9.1", "9.1.2"))
        if self.library.abi >= (1, 92):
            targets.extend((("7.1.6", "ooa-room-v1"), ("9.1.4", "ooa-room-v1")))
        if self.library.abi >= (1, 93):
            targets.append(("9.1.6", "ooa-isf-overlap-v1"))
        if stream_cli:
            targets = [(layout, None) for layout in dict.fromkeys(layout for layout, _ in targets)]
        for layout, native_profile in targets:
            with self.subTest(layout=layout, native_profile=native_profile):
                planes, renderer = None, None
                with self.library.decoder(intent="scene", native=True) as decoder:
                    for event in decoder.decode(ooa.read_chunks(self.room)):
                        if isinstance(event, ooa.StreamConfig):
                            self.assertEqual(event.profile, 1)
                            self.assertIsNone(renderer)  # One configuration in this stream.
                            renderer = self.library.renderer(layout, sample_rate=event.sample_rate,
                                                             epoch=event.epoch, profile="oamd",
                                                             native_profile=native_profile)
                            continue
                        with event:
                            block = renderer.process(event)
                        planes = planes or [array.array("f") for _ in block.planes]
                        for target, plane in zip(planes, block.planes):
                            target.extend(plane)
                        self.assertEqual(block.native_profile, {None: 1, "ooa-room-v1": 2,
                                                                 "ooa-isf-overlap-v1": 5}[native_profile])
                self.assertIsNone(renderer.drain())
                speakers = [s.name for s in renderer.speakers]
                renderer.close()
                out = self.work / f"room-{layout}-{native_profile}.wav"
                args = ["--native-profile", native_profile] if native_profile else []
                run_native([cli, "render", self.room, "--target", layout, *args, "-o", out], check=True,
                               capture_output=True)
                if not stream_cli:
                    rows = [json.loads(line) for line in Path(str(out) + ".jsonl").read_text().splitlines()]
                    segment, = [r for r in rows if r["type"] == "segment"]
                    self.assertEqual(speakers, [s["name"] for s in segment["speakers"]])
                self.assertEqual([p.tobytes() for p in planes], [p.tobytes() for p in wav_planes(out)])

    def test_phase_scene_cursor_and_export_match_native_rendering(self):
        self.require("decode", "joc", "oamd_render")
        if fixture is None or self.library.abi < (1, 116):
            self.skipTest("requires the full-rate JOC fixture and core ABI 1.116")
        try:
            self.library.io_abi
        except FileNotFoundError:
            self.skipTest("no file component installed")
        # Raw E-AC-3 includes the complete filter response. Export precisely
        # the codec-valid interval, including the audio delivered during drain.
        layout = "7.1.4"
        for downmix, fscod, rate in ((3, 1, 44100), (4, 2, 32000)):
            with self.subTest(downmix=downmix, rate=rate):
                source = self.work / f"phase-{rate}.ec3"
                run_native([fixture, "phase-scene", source, self.room, str(downmix), str(fscod)], check=True)
                with self.library.decoder(intent="scene", native=True) as decoder:
                    events = decoder.decode(ooa.read_chunks(source, 179))
                    config = next(events)
                    self.assertEqual((config.sample_rate, config.delay_samples, config.tail_samples), (rate, 1217, 2432))
                    with self.library.renderer(layout, sample_rate=rate, epoch=config.epoch, profile="oamd") as renderer:
                        blocks = []
                        for frame in events:
                            with frame:
                                blocks.append(renderer.process(frame))
                audible = [array.array("f") for _ in range(12)]
                for block in blocks:
                    first, end = block.codec_valid
                    for dest, plane in zip(audible, block.planes):
                        dest.extend(plane[first:end])
                self.assertEqual(len(audible[0]), 4 * 1536)
                self.assertEqual([i for i, p in enumerate(audible) if any(p)], [10, 11])
                with self.library.open(source, layout=layout) as audio:
                    self.assertEqual(audio.sample_rate, rate)
                    self.assertEqual(audio.seek(sample=config.delay_samples), config.delay_samples)
                    read = concatenate(iter(lambda: audio.read(317), None))
                    self.assertEqual(read, [p[config.delay_samples:] for p in concatenate(blocks)])
                out = self.work / f"valid-{rate}.wav"
                info = self.library.render_file(source, out, layout=layout, start_sample=config.delay_samples,
                                                frame_count=len(audible[0]))
                self.assertEqual((info.sample_rate, info.frame_count), (rate, 4 * 1536))
                self.assertEqual(wav_planes(out), audible)

    def test_native_binaural_rendering(self):
        available = self.library.capabilities()
        if not available["oamd_binaural"]:
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.library.renderer("binaural", profile="oamd", sample_rate=48000)
            self.assertEqual(missing.exception.feature, "oamd_binaural")
            return
        with self.assertRaises(ooa.Error) as rate:
            self.library.renderer("binaural", profile="oamd", sample_rate=44100)
        self.assertEqual(rate.exception.status_name, "unsupported")
        self.require("decode", "joc")
        with self.library.decoder(intent="scene", native=True) as decoder:
            config, *frames = decoder.decode(ooa.read_chunks(self.room, 7))
        for frame in frames:
            self.addCleanup(frame.release)
        native = dict(profile="oamd", native_profile="ooa-room-v1")
        ears = dict(sample_rate=config.sample_rate, epoch=config.epoch,
                    binaural_block_samples=1024, binaural_filters="oar-direct")
        with self.library.renderer("binaural", **native, **ears) as renderer:
            self.assertEqual(renderer.speakers, ())
            self.assertEqual((renderer.delay_samples, renderer.tail_samples), (1023, 1023 + 255))
            if self.library.abi >= (1, 135):
                report = self.library.query_frame_render(frames[0], "binaural", **native, **ears)
                self.assertEqual((report.support, report.channel_count, report.delay_samples, report.native_profile),
                                 ("yes", 2, renderer.delay_samples, 2))
                plan = self.library.query_frame_render(frames[0], "binaural", mode="prepare", **native, **ears)
                self.assertEqual((plan.support, plan.status_name), ("no", "unsupported"))
            # The decoder's partial first frame and filter tail both feed the
            # renderer. Its own response extends past the final decoder frame.
            blocks = [renderer.process(frame) for frame in frames]
            blocks.append(renderer.drain())
            self.assertIsNone(renderer.drain())
            self.assertEqual([(b.start_sample, b.sample_count, b.codec_valid, b.filter_tail) for b in blocks],
                             [(-577, 1536, (577, 1536), False), (959, 1152, (0, 577), True),
                              (2111, 1278, (0, 1278), True)])
            for block in blocks:
                self.assertEqual((len(block.planes), block.native_profile, block.delay_samples), (2, 2, 1023))
            for plane in blocks[-1].planes:
                self.assertGreater(max(map(abs, plane)), 0.01)

            renderer.reset(config.epoch)
            renderer.add_head_pose(0, (0.5 ** 0.5, 0, 0, 0.5 ** 0.5))
            turned = [renderer.process(frame) for frame in frames]
            self.assertNotEqual(turned[-1].planes, blocks[-2].planes)
            renderer.reset(config.epoch)
            renderer.select_filters("oar-ambient")
            renderer.process(frames[0])
            renderer.select_filters("oar-direct")
            renderer.process(frames[1])
            # The old response outlasts the new set, requiring the drain retry.
            self.assertEqual(renderer.drain().sample_count, 8191 + 1023 - 1152)
            renderer.reset(config.epoch)
            self.assertEqual([renderer.process(f) for f in frames] + [renderer.drain()], blocks)

        if available["scene_binaural"]:
            # Route the same profile's 7.1.4 PCM by speaker identity through
            # the public scene path, independent of the native binaural adapter.
            with self.library.renderer("7.1.4", sample_rate=config.sample_rate, epoch=config.epoch, **native) as bed, \
                    self.library.renderer("binaural", **ears) as reference:
                ids = tuple(range(1, len(bed.speakers) + 1))
                element = ooa.scene.Element(1, "direct_speakers", ids, bed.speakers)
                for frame, actual in zip(frames, blocks):
                    b = bed.process(frame)
                    scene = ooa.scene.SceneFrame(config.epoch, config.sample_rate, b.start_sample, b.sample_count,
                                                 b.codec_valid, ids, b.planes, (element,))
                    self.assertEqual(actual.planes, reference.process(scene).planes)
                self.assertEqual(blocks[-1].planes, reference.drain().planes)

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
    parser.add_argument("--stream-cli", action="store_true", help="compare against the stream-tools CLI")
    parser.add_argument("--peer-library", type=Path, help="second libooa image for native frame ownership tests")
    parser.add_argument("--python-dir", type=Path, required=True, help="installed Python package directory")
    parser.add_argument("--fixture", type=Path, help="build-tree ooa_cli_fixture for generated inputs")
    parser.add_argument("--dts-fixture", type=Path, help="build-tree ooa_dts_host_fixture for DTS inputs")
    parser.add_argument("--expect-features", help="comma-separated capabilities the library must report, or none")
    parser.add_argument("--adm-fixtures", type=Path, help="directory written by ooa_adm_c_api_fixture")
    parser.add_argument("--expect-dts-native",
                        help=f"comma-separated native DTS options the library must report ({','.join(NATIVE_DTS_OPTIONS)}), "
                             "or none")
    args, rest = parser.parse_known_args()
    preload_sanitizer(str(args.library))
    library_path, python_dir, fixture, adm_fixtures = args.library, args.python_dir, args.fixture, args.adm_fixtures
    peer_library = args.peer_library
    dts_fixture = args.dts_fixture
    expected_features = None
    if args.expect_features is not None:
        expected_features = set() if args.expect_features == "none" else set(args.expect_features.split(","))
    expected_dts_native = None
    if args.expect_dts_native is not None:
        expected_dts_native = set() if args.expect_dts_native == "none" else set(args.expect_dts_native.split(","))
        unknown = expected_dts_native - set(NATIVE_DTS_OPTIONS)
        if unknown:
            parser.error(f"unknown native DTS options: {', '.join(sorted(unknown))}")
    sys.path.insert(0, str(python_dir))
    import ooa  # noqa: E402  (the installed copy)
    import ooa.render  # noqa: E402
    import ooa.scene  # noqa: E402
    installed_cli = python_dir.parents[2] / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")
    cli = installed_cli if installed_cli.is_file() else None
    stream_cli = args.stream_cli
    unittest.main(argv=[sys.argv[0], *rest])
