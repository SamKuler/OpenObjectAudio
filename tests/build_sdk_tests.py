# SPDX-License-Identifier: Apache-2.0
"""Cache identity and reuse tests for tools/build_sdk.py with scripted components, and
packaging tests for tools/sdk_package.py with a scripted SDK."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import build_ffmpeg_backend  # noqa: E402
import build_sdk  # noqa: E402
import sdk_package  # noqa: E402
import sdk_release_paths  # noqa: E402

SOURCE_ROOT = build_sdk.ROOT

# Writes one output derived from the archive, repository input and compile flags (from the
# environment and, as CMake reads it, the toolchain file), and records each run.
STEP = r'''
import os, sys
from pathlib import Path
prefix, archive, counter = map(Path, sys.argv[1:4])
if Path("fail-marker").exists():
    raise SystemExit(5)
prefix.mkdir()
toolchain = os.environ.get("CMAKE_TOOLCHAIN_FILE")
(prefix / "lib.a").write_bytes(archive.read_bytes() + Path("recipe.txt").read_bytes()
                              + os.environ.get("CFLAGS", "").encode()
                              + (Path(toolchain).read_bytes() if toolchain else b""))
with counter.open("a") as runs:
    runs.write("run\n")
'''


class CacheTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        base = Path(directory.name)
        self.repo = base / "repo"
        self.repo.mkdir()
        (self.repo / "step.py").write_text(STEP)
        (self.repo / "recipe.txt").write_text("patch v1\n")
        self.materials = base / "materials"
        self.materials.mkdir()
        self.archive = self.materials / "any-name.tar"
        self.archive.write_bytes(b"pinned archive bytes")
        self.counter = base / "runs.txt"
        self.pins = {"alpha": {"name": "alpha", "sha256": build_sdk.digest_file(self.archive), "url": "local"}}
        self.cache = build_sdk.Cache(base / "cache", lambda message: None, {"tools": {"cc": "fixed"}})
        patcher = mock.patch.object(build_sdk, "ROOT", self.repo)
        patcher.start()
        self.addCleanup(patcher.stop)
        # Identities depend on these variables; start from none of them, whatever the host sets.
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        for variable in build_sdk.ENV_VARIABLES:
            os.environ.pop(variable, None)

    def component(self, *, variant_sensitive=True):
        return build_sdk.Component("alpha-prefix", ["alpha"], ["step.py", "recipe.txt"],
                                   [["{python}", "step.py", "{prefix}", "{alpha}", str(self.counter)]],
                                   variant_sensitive=variant_sensitive, cmake="OOA_ALPHA")

    def ensure(self, variant="release", component=None, archive=None, dependencies=None):
        return self.cache.ensure(component or self.component(), variant, {"alpha": archive or self.archive},
                                 self.pins, 1, dependencies)

    def runs(self):
        return len(self.counter.read_text().splitlines()) if self.counter.exists() else 0

    def test_second_run_reuses_the_sealed_prefix(self):
        first = self.ensure()
        self.assertFalse(first["reused"])
        self.assertTrue((Path(first["prefix"]) / "lib.a").is_file())
        second = self.ensure()
        self.assertEqual((second["reused"], second["prefix"]), (True, first["prefix"]))
        self.assertEqual(self.runs(), 1)
        # Archives are identified by content, so another local copy reuses the same build.
        copy = self.materials.parent / "renamed.tar"
        shutil.copyfile(self.archive, copy)
        self.assertTrue(self.ensure(archive=copy)["reused"])

    def test_changed_inputs_and_flags_select_a_new_build(self):
        first = self.ensure()
        (self.repo / "recipe.txt").write_text("patch v2\n")
        patched = self.ensure()
        self.assertFalse(patched["reused"])
        self.assertNotEqual(patched["key"], first["key"])
        self.assertIn(b"patch v2", (Path(patched["prefix"]) / "lib.a").read_bytes())
        sanitized = self.ensure("sanitize")
        self.assertFalse(sanitized["reused"])
        self.assertIn(build_sdk.SANITIZER_FLAGS.encode(), (Path(sanitized["prefix"]) / "lib.a").read_bytes())
        with mock.patch.dict(os.environ, {"CFLAGS": "-O1"}):
            self.assertFalse(self.ensure()["reused"])
        self.assertEqual(self.runs(), 4)
        # Earlier configurations stay available.
        (self.repo / "recipe.txt").write_text("patch v1\n")
        self.assertEqual(self.ensure()["prefix"], first["prefix"])
        self.assertEqual(self.runs(), 4)

    def test_toolchain_is_part_of_the_identity(self):
        first = self.ensure()
        self.cache.machine = {"tools": {"cc": "upgraded"}}
        self.assertNotEqual(self.ensure()["key"], first["key"])

    def test_msvc_options_and_search_paths_select_a_new_build(self):
        first = self.ensure()
        for variable, value in (("CL", "/O1"), ("_CL_", "/DOOA_REVIEW=1"), ("LINK", "/DEBUG"), ("_LINK_", "/LTCG"),
                                ("INCLUDE", "C:/other/include"), ("LIB", "C:/other/lib"), ("LIBPATH", "C:/other")):
            with self.subTest(variable=variable), mock.patch.dict(os.environ, {variable: value}):
                changed = self.ensure()
                self.assertFalse(changed["reused"])
                self.assertNotEqual(changed["key"], first["key"])
        self.assertTrue(self.ensure()["reused"])

    def test_tools_found_on_path_are_the_identity(self):
        """Two directories each hold a compiler named like MSVC's cl and an sh, which print a
        different version. The one PATH selects is recorded with its path, banner and, for
        the MSVC names, its digest; switching PATH alone rebuilds, going back reuses."""
        directories = []
        for label in ("A", "B"):
            directory = self.materials.parent / f"tools-{label}"
            directory.mkdir()
            for name in ("cl", "sh"):
                if os.name == "nt":
                    (directory / f"{name}.bat").write_text(f"@echo {name} version {label}\r\n@exit /b 2\r\n")
                else:
                    script = directory / name
                    script.write_text(f"#!/bin/sh\necho {name} version {label}\nexit 2\n")
                    script.chmod(0o755)
            directories.append(directory)
        machines = []
        with mock.patch.object(build_sdk, "MSVC_TOOLS", ("cl",)), mock.patch.object(build_sdk, "cmake_selection", dict):
            for directory in directories:
                with mock.patch.dict(os.environ, {"PATH": os.pathsep.join([str(directory), os.environ["PATH"]])}):
                    machines.append(build_sdk.toolchain())
        a, b = machines
        self.assertEqual(Path(a["tools"]["cl"]["path"]).parent, directories[0].resolve())
        self.assertEqual((a["tools"]["cl"]["version"], b["tools"]["cl"]["version"]), ("cl version A", "cl version B"))
        self.assertNotEqual(a["tools"]["cl"]["sha256"], b["tools"]["cl"]["sha256"])
        self.assertEqual(Path(b["tools"]["sh"]["path"]).parent, directories[1].resolve())
        self.cache.machine = a
        first = self.ensure()
        self.assertTrue(self.ensure()["reused"])
        self.cache.machine = b
        switched = self.ensure()
        self.assertFalse(switched["reused"])
        self.assertNotEqual(switched["key"], first["key"])
        self.cache.machine = a
        self.assertEqual(self.ensure()["prefix"], first["prefix"])
        self.assertEqual(self.runs(), 2)

    def test_cmake_selection_is_what_cmake_configures(self):
        """The probe configures a C and C++ project as the recipes do and reports the
        generator and the programs it chose, which exist and carry their digests. A Visual
        Studio generator's compiler lies in the instance it picked, not where PATH points."""
        selected = build_sdk.cmake_selection()
        self.assertIsNotNone(selected)
        self.assertTrue(selected["CMAKE_GENERATOR"])
        for name in ("CMAKE_C_COMPILER", "CMAKE_CXX_COMPILER"):
            self.assertTrue(Path(selected[name]).is_file(), selected[name])
            self.assertEqual(selected[f"{name}_SHA256"], build_sdk.digest_file(Path(selected[name])))
        if selected["CMAKE_GENERATOR"].startswith("Visual Studio"):
            instance = Path(selected["CMAKE_GENERATOR_INSTANCE"]).resolve()
            self.assertIn(instance, Path(selected["CMAKE_CXX_COMPILER"]).resolve().parents)

    def test_generator_instance_alone_selects_a_new_build(self):
        """Another Visual Studio instance (CMAKE_GENERATOR_INSTANCE, or a newer installation the
        generator prefers) changes the compiler CMake uses while PATH and the cl on it stay the
        same: the selection is the identity, so the build is redone; the same selection reuses."""
        def selection(instance):
            compiler = f"C:/VS/{instance}/VC/Tools/MSVC/14.50/bin/Hostx64/x64/cl.exe"
            return {"CMAKE_GENERATOR": "Visual Studio 18 2026", "CMAKE_GENERATOR_INSTANCE": f"C:/VS/{instance}",
                    "CMAKE_CXX_COMPILER": compiler, "CMAKE_CXX_COMPILER_SHA256": instance * 8}
        machines = {}
        for instance in ("BuildTools", "Enterprise"):
            with mock.patch.object(build_sdk, "cmake_selection", lambda instance=instance: selection(instance)):
                machines[instance] = build_sdk.toolchain()
        self.assertEqual(machines["BuildTools"]["tools"], machines["Enterprise"]["tools"])
        self.cache.machine = machines["BuildTools"]
        first = self.ensure()
        self.assertTrue(self.ensure()["reused"])
        self.cache.machine = machines["Enterprise"]
        other = self.ensure()
        self.assertFalse(other["reused"])
        self.assertNotEqual(other["key"], first["key"])
        self.assertTrue(self.ensure()["reused"])
        self.assertEqual(self.runs(), 2)

    def test_msys_tools_are_the_ones_ffmpeg_runs(self):
        """Git's directory, first on PATH, holds an sh alone; MSYS2's holds sh and make.
        FFmpeg's recipe runs both tools from MSYS2 (build_ffmpeg_backend.msys_tools), and the identity
        records those: updating MSYS2's sh rebuilds, an unchanged selection reuses."""
        def tool(directory, name, version):
            path = directory / f"{name}{build_ffmpeg_backend.EXECUTABLE_SUFFIX}"
            path.write_text(f"#!/bin/sh\necho {name} {version}\n")
            path.chmod(0o755)
        git, msys = self.materials.parent / "git-bin", self.materials.parent / "msys-bin"
        git.mkdir()
        msys.mkdir()
        tool(git, "sh", "git")
        tool(git, "llvm-objcopy", "llvm 1")
        for name in build_ffmpeg_backend.POSIX_TOOLS:
            tool(msys, name, "msys 1")
        path = os.pathsep.join([str(git), str(msys), os.environ["PATH"]])
        selected = build_ffmpeg_backend.msys_tools(path)
        self.assertEqual({Path(p).parent for p in selected.values()}, {msys})

        # The stand-ins are not programs: their versions are not asked for, so
        # Windows never tries to start them (it would show a dialog).
        reference = self.component()
        reference.name = "opus-reference"
        with mock.patch.dict(os.environ, {"PATH": path}), mock.patch.object(build_sdk, "MSYS_TOOLS", True), \
                mock.patch.object(build_sdk, "cmake_selection", dict), \
                mock.patch.object(build_sdk, "tool_output", lambda command: "not run"):
            self.cache.machine = build_sdk.toolchain()
            self.assertEqual(Path(self.cache.machine["tools"]["sh"]["path"]).parent, git.resolve())
            before = self.cache.identity(reference, "release", self.pins, {})["toolchain"]
            self.assertEqual({Path(before["msys"][name]["path"]).parent for name in build_ffmpeg_backend.POSIX_TOOLS},
                             {msys.resolve()})
            self.ensure()
            first = self.ensure(component=reference)
            self.assertTrue(self.ensure(component=reference)["reused"])
            tool(msys, "sh", "msys 2")
            updated = self.ensure(component=reference)
            self.assertFalse(updated["reused"])
            self.assertNotEqual(updated["key"], first["key"])
            self.assertTrue(self.ensure(component=reference)["reused"])
            # The archive postprocessor is selected on the original PATH.
            tool(git, "llvm-objcopy", "llvm 2")
            self.assertFalse(self.ensure(component=reference)["reused"])
            self.assertTrue(self.ensure()["reused"])
            self.assertEqual(self.runs(), 4)

    def test_target_platform_and_generator_select_a_new_build(self):
        first = self.ensure()
        for variable, value in (("MACOSX_DEPLOYMENT_TARGET", "13.0"), ("SDKROOT", "/sdk"),
                                ("CMAKE_GENERATOR", "Ninja Multi-Config"), ("CPPFLAGS", "-DX=1"),
                                ("CMAKE_GENERATOR_INSTANCE", "C:/VS/Enterprise")):
            with self.subTest(variable=variable), mock.patch.dict(os.environ, {variable: value}):
                changed = self.ensure()
                self.assertFalse(changed["reused"])
                self.assertNotEqual(changed["key"], first["key"])
        self.assertTrue(self.ensure()["reused"])

    def test_dependency_prefix_and_identity_are_passed_on(self):
        (self.repo / "consumer.py").write_text(
            "import sys\nfrom pathlib import Path\nPath(sys.argv[1]).mkdir()\n"
            "(Path(sys.argv[1]) / 'from.txt').write_text(sys.argv[2])\n")
        consumer = build_sdk.Component("beta", [], ["consumer.py"],
                                       [["{python}", "consumer.py", "{prefix}", "{alpha-prefix_prefix}"]],
                                       depends=["alpha-prefix"])
        base = self.ensure()
        built = self.cache.ensure(consumer, "release", {}, self.pins, 1, {"alpha-prefix": base})
        self.assertEqual((Path(built["prefix"]) / "from.txt").read_text(), base["prefix"])
        (self.repo / "recipe.txt").write_text("patch v2\n")
        rebuilt_base = self.ensure()
        again = self.cache.ensure(consumer, "release", {}, self.pins, 1, {"alpha-prefix": rebuilt_base})
        self.assertFalse(again["reused"])
        self.assertNotEqual(again["key"], built["key"])

    def test_variant_insensitive_data_is_shared(self):
        tables = self.component(variant_sensitive=False)
        release = self.ensure(component=tables)
        self.assertTrue(self.ensure("sanitize", component=tables)["reused"])
        self.assertEqual(self.ensure("sanitize", component=tables)["prefix"], release["prefix"])

    def test_failed_build_is_never_reused_and_rerun_succeeds(self):
        (self.repo / "fail-marker").write_text("")
        with self.assertRaises(build_sdk.BuildError):
            self.ensure()
        home = self.cache.root / "alpha-prefix"
        self.assertEqual([p.name.startswith(".build-") for p in home.iterdir()], [True])
        (self.repo / "fail-marker").unlink()
        result = self.ensure()
        self.assertFalse(result["reused"])
        self.assertTrue(self.ensure()["reused"])

    def test_modified_or_unsealed_prefix_is_rebuilt(self):
        first = Path(self.ensure()["prefix"])
        (first / "lib.a").write_bytes(b"tampered")
        result = self.ensure()
        self.assertFalse(result["reused"])
        self.assertNotEqual((Path(result["prefix"]) / "lib.a").read_bytes(), b"tampered")
        (first.parent / build_sdk.SEAL).unlink()
        self.assertFalse(self.ensure()["reused"])
        self.assertEqual(self.runs(), 3)

    def test_staged_materials_carry_an_extension_from_their_content(self):
        import gzip
        import zipfile
        stage = self.materials.parent / "stage"
        gz = self.materials / "0123abcd"
        gz.write_bytes(gzip.compress(b"tar bytes"))
        zipped = self.materials / "4567ef"
        with zipfile.ZipFile(zipped, "w") as archive:
            archive.writestr("a.txt", "x")
        bz = self.materials / "89"
        bz.write_bytes(b"BZh91AY&SY")
        tar = self.materials / "cd"
        with tarfile.open(tar, "w") as archive:
            archive.addfile(tarfile.TarInfo("pffft/pffft.c"), io.BytesIO())
        for path, name, suffix in ((gz, "libadm", ".tar.gz"), (zipped, "etsi-joc", ".zip"), (bz, "expat", ".tar.bz2"),
                                   (tar, "pffft", ".tar"), (self.archive, "alpha", "")):
            with self.subTest(name=name):
                staged = build_sdk.stage_material(path, name, stage)
                self.assertEqual(staged.name, name + suffix)
                self.assertEqual(staged.read_bytes(), path.read_bytes())

    def test_materials_are_found_by_digest(self):
        (self.materials / "unrelated.bin").write_bytes(b"other")
        found = build_sdk.scan_materials([self.materials], self.pins)
        self.assertEqual(found, {"alpha": self.archive.resolve()})
        self.archive.write_bytes(b"altered archive")
        self.assertEqual(build_sdk.scan_materials([self.materials], self.pins), {})


class BuildCommandTests(unittest.TestCase):
    """Runs the build command end to end with one scripted dependency. CMake and CTest are
    stood in for: like CMake, configure takes flags from the toolchain file only when it
    creates a tree's cache, and install writes the SDK to the given prefix."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name).resolve()
        self.repo = self.base / "repo"
        self.repo.mkdir()
        (self.repo / "step.py").write_text(STEP)
        (self.repo / "recipe.txt").write_text("patch v1\n")
        self.materials = self.base / "materials"
        self.materials.mkdir()
        archive = self.materials / "alpha.tar"
        archive.write_bytes(b"pinned archive bytes")
        pins = {"alpha": {"name": "alpha", "sha256": build_sdk.digest_file(archive), "url": "local"}}
        component = build_sdk.Component("alpha-prefix", ["alpha"], ["step.py", "recipe.txt"],
                                        [["{python}", "step.py", "{prefix}", "{alpha}", str(self.base / "runs")]],
                                        cmake="OOA_ALPHA")
        self.cache, self.trees, self.sdks = self.base / "cache", self.base / "build", self.base / "install"
        self.commands = []
        self.c_fixture_format = None
        self.fail_c_consumer = False
        self.c_fixture_files = {}
        self.c_consumer = None
        self.c_ctest_runs = 0
        # The scripted SDK uses a single dependency in place of the release
        # libraries and tables. Keep the optional fixture recipes.
        recipes = build_sdk.recipes

        def fixture_recipes(core, vq, ace, asf, ajoc, aht, reference, mysofa):
            return recipes(False, False, ace, asf, ajoc, False, reference, mysofa)

        for target, value in (("ROOT", self.repo), ("components", lambda: [component]), ("recipes", fixture_recipes),
                              ("material_pins", lambda: pins.copy()), ("toolchain", lambda: {"tools": {"cc": "fixed"}}),
                              ("run", self.emulate)):
            patcher = mock.patch.object(build_sdk, target, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        for variable in build_sdk.ENV_VARIABLES:
            os.environ.pop(variable, None)

    def emulate(self, command, log, **kwargs):
        command = [str(part) for part in command]
        self.commands.append(command)
        suffix = ".exe" if os.name == "nt" else ""
        fixture_writer = f"ooa_{self.c_fixture_format}_c_api_fixture" + suffix
        iamf_writers = {"ooa_iamf_host_c_api_fixture" + suffix: "host", "ooa_iamf_native_aac_fixture" + suffix: "aac"}
        if command[:2] == ["cmake", "-S"]:
            tree = Path(command[command.index("-B") + 1])
            tree.mkdir(parents=True, exist_ok=True)
            if not (tree / "CMakeCache.txt").exists():
                toolchain = kwargs["env"].get("CMAKE_TOOLCHAIN_FILE")
                flags = Path(toolchain).read_text() if toolchain else ""
                package_dirs = [arg[2:] for arg in command if arg.startswith("-DOpenObjectAudio")]
                (tree / "CMakeCache.txt").write_text("\n".join((flags, *package_dirs)))
            if Path(command[2]) == self.repo / f"tests/installed_{self.c_fixture_format}_c":
                definitions = dict(arg[2:].split("=", 1) for arg in command if arg.startswith("-D"))
                prefix = Path(definitions["CMAKE_PREFIX_PATH"])
                self.assertEqual(prefix.parent, self.sdks)
                self.assertNotEqual(prefix, self.sdks / "full-release")
                self.assertTrue((prefix / "lib/ooa.txt").is_file())
                if self.c_fixture_format == "adm":
                    fixture_dir = Path(definitions["OOA_ADM_C_FIXTURE_DIR"])
                    files = [fixture_dir / "common-stereo.wav"]
                else:
                    names = ("OOA_IAMF_FIXTURE", "OOA_IAMF_SEEK_FIXTURE", "OOA_IAMF_MASKED_FIXTURE")
                    files = [Path(definitions[name]) for name in names]
                    files.extend(Path(definitions[f"OOA_IAMF_{kind.upper()}_FIXTURE_DIR"]) / f"{kind}.iamf"
                                 for kind in iamf_writers.values())
                self.assertEqual({path: path.read_bytes() for path in files}, self.c_fixture_files)
                self.c_consumer = tree
        elif command[:2] == ["cmake", "--build"]:
            tree = Path(command[2])
            if self.c_fixture_format and tree.parent == self.trees:
                config = tree / command[command.index("--config") + 1]
                config.mkdir(exist_ok=True)
                (config / fixture_writer).touch()
                if self.c_fixture_format == "iamf":
                    for writer in iamf_writers:
                        (config / writer).touch()
            if tree == self.c_consumer:
                (tree / "linked-consumer").touch()
        elif command[:2] == ["cmake", "--install"]:
            library = Path(command[command.index("--prefix") + 1]) / "lib"
            library.mkdir(parents=True)
            (library / "ooa.txt").write_text("sdk")
            package = library / "cmake/OpenObjectAudio"
            package.mkdir(parents=True)
            (package / "OpenObjectAudioConfig.cmake").touch()
        elif Path(command[0]).name in iamf_writers:
            directory, = map(Path, command[1:])
            directory.mkdir()
            kind = iamf_writers[Path(command[0]).name]
            path = directory / f"{kind}.iamf"
            self.c_fixture_files[path] = kind.encode()
            path.write_bytes(self.c_fixture_files[path])
        elif Path(command[0]).name == fixture_writer:
            if self.c_fixture_format == "adm":
                fixture_dir, = map(Path, command[1:])
                fixture_dir.mkdir(parents=True, exist_ok=True)
                self.c_fixture_files = {fixture_dir / "common-stereo.wav": b"stereo"}
            else:
                full, seek, masked = map(Path, command[1:])
                self.c_fixture_files = {full: b"full", seek: b"seek", masked: b"masked"}
            for path, payload in self.c_fixture_files.items():
                path.write_bytes(payload)
        elif command[:2] == ["ctest", "--test-dir"] and Path(command[2]) == self.c_consumer:
            self.assertTrue((self.c_consumer / "linked-consumer").is_file())
            self.assertTrue(all(path.is_file() for path in self.c_fixture_files))
            self.c_ctest_runs += 1
            if self.fail_c_consumer:
                raise build_sdk.BuildError("installed C consumer failed")

    def build(self, config="full", cache=None, trees=None, sdks=None, *, skip_tests=False, ace=False,
              asf=False, ajoc=False, options=()):
        arguments = ["build", "--config", config, "--materials", str(self.materials), "--cache",
                     str(cache or self.cache), "--build", str(trees or self.trees), "--install", str(sdks or self.sdks),
                     *options]
        if skip_tests:
            arguments.append("--skip-tests")
        if ace:
            arguments.append("--with-dts-ace")
        if asf:
            arguments.append("--with-ac4-asf")
        if ajoc:
            arguments.append("--with-ac4-ajoc")
        with mock.patch("sys.stdout"), mock.patch("sys.stderr"):
            return build_sdk.main(arguments)

    def report(self, config="full"):
        return json.loads((self.trees / f"{config}-release" / "ooa-sdk-build.json").read_text())

    def component(self, name, cmake, depends=()):
        return build_sdk.Component(name, ["alpha"], ["step.py", "recipe.txt"],
                                   [["{python}", "step.py", "{prefix}", "{alpha}", str(self.base / "runs")]],
                                   cmake=cmake, depends=depends)

    def with_fft(self):
        fft = self.component("kissfft", "OOA_KISSFFT_PREFIX")
        components = build_sdk.components()
        return mock.patch.object(build_sdk, "components", lambda: [fft, *components])

    def asf_archive(self):
        archive = self.materials / "renamed input"
        with zipfile.ZipFile(archive, "w") as data:
            data.writestr("table", b"coded data")
        pin = self.repo / "third_party/etsi/ac4-asf-pinned.json"
        pin.parent.mkdir(parents=True)
        pin.write_text(json.dumps(dict(standard="ASF", source_url="https://example.invalid/ac4.zip", notice="test",
                                       archive_sha256=build_sdk.digest_file(archive))))
        tools = self.repo / "tools"
        tools.mkdir()
        (tools / "extract_etsi_tables.py").touch()
        (tools / "extract_ac4_asf.py").write_text("""
import sys, zipfile
from pathlib import Path
source, directory = map(Path, sys.argv[1:])
directory.mkdir()
with zipfile.ZipFile(source) as data:
    (directory / "ooa_ac4_asf.hpp").write_bytes(data.read("table"))
""")
        return archive

    def test_ac4_asf_selects_the_archive_tables_and_installed_reader_together(self):
        archive = self.asf_archive()
        with mock.patch("sys.stdout", new_callable=io.StringIO) as output:
            self.assertEqual(build_sdk.main(["materials", "--with-ac4-asf", "--check", str(self.materials)]), 0)
        row = next(row for row in json.loads(output.getvalue()) if row["name"] == "etsi-ac4-asf")
        self.assertEqual(row["needed_by"], ["etsi-ac4-asf-tables"])
        self.assertEqual(Path(row["present"]), archive)
        installed = ["cmake", "-S", str(self.repo / "tests/installed")]
        with self.with_fft():
            for config, features in build_sdk.CONFIG_FEATURES.items():
                with self.subTest(config=config):
                    self.commands.clear()
                    self.assertEqual(self.build(config, asf=True), 0)
                    report = self.report(config)
                    built = {c["component"]: Path(c["prefix"]) for c in report["components"]}
                    if config == "core":
                        self.assertEqual(set(built), {"kissfft", "etsi-ac4-asf-tables"})
                    flags = dict(arg[2:].split("=", 1) for arg in report["cmake_configure"] if arg.startswith("-D"))
                    self.assertEqual(Path(flags["OOA_KISSFFT_PREFIX"]), built["kissfft"])
                    self.assertEqual(flags["OOA_BUILD_JOC_SIGNAL"] == "ON", "joc" in features)
                    self.assertEqual(flags["OOA_BUILD_MPEGH_FD"] == "ON", "mpegh_fd" in features)
                    self.assertEqual(Path(flags["OOA_AC4_ASF_ARCHIVE"]), archive)
                    tables = Path(flags["OOA_AC4_ASF_TABLES_DIR"])
                    self.assertEqual((tables / "ooa_ac4_asf.hpp").read_bytes(), b"coded data")
                    consumer = next(c for c in self.commands if c[:3] == installed)
                    self.assertIn("-DOOA_EXPECT_AC4_ASF=ON", consumer)
                    self.assertIn("-DOOA_EXPECT_AC4_AJOC=OFF", consumer)
                    self.assertIn("-DOOA_EXPECT_MPEGH_FD=" + ("ON" if "mpegh_fd" in features else "OFF"), consumer)
                    self.assertEqual(report["features"], [*features, "ac4_asf", "ac4_asf_multichannel",
                                                          "ac4_asf_seven_channels", "ac4_direct_objects", "ac4_oamd",
                                                          "ac4_ajoc_core", "ac4_oamd_precision", "ac4_oamd_zones",
                                                          "ac4_oamd_divergence", "ac4_hfr", "ac4_presentation", "ac4_playback",
                                                          "ac4_grouped_channels", "ac4_embedded", "ac4_oamd_width",
                                                          "ac4_oamd_anchors", "ac4_direct_lfe", "ac4_direct_substreams",
                                                          "ac4_direct_slots", "ac4_distributed_beds"])
                    self.assertIn("-DOOA_EXPECTED_FEATURES=" + ";".join(report["features"]), consumer)
            self.commands.clear()
            self.assertEqual(self.build("core"), 0)
            core = self.report("core")
            self.assertEqual(core["features"], list(build_sdk.CONFIG_FEATURES["core"]))
            self.assertFalse(core["components"])
            self.assertIn("-DOOA_AC4_ASF_ARCHIVE=", core["cmake_configure"])
            self.assertIn("-DOOA_AC4_ASF_TABLES_DIR=", core["cmake_configure"])
            self.assertIn("-DOOA_EXPECT_AC4_ASF=OFF", next(c for c in self.commands if c[:3] == installed))
            archive.rename(self.materials / "ac4.zip").write_bytes(b"changed")
            self.assertEqual(self.build("core", asf=True), 4)
            self.assertEqual(self.report("core")["mismatched_materials"][0]["name"], "etsi-ac4-asf")

    def test_ajoc_objects_share_two_archives_without_enabling_isf_or_joc_in_core(self):
        part1 = self.asf_archive()
        part2 = self.materials / "renamed part 2"
        with zipfile.ZipFile(part2, "w") as data:
            data.writestr("dry", b"dry matrix")
        pdf = self.materials / "renamed part 1 pdf"
        pdf.write_bytes(b"decorrelator coefficients")
        pins = build_sdk.material_pins()
        pins["etsi-isf"] = dict(name="etsi-isf", sha256=build_sdk.digest_file(part2), url="local")
        pdf_pin = dict(standard="Part 1", source_url="https://example.invalid/part1.pdf", notice="test",
                       archive_sha256=build_sdk.digest_file(pdf))
        (self.repo / "third_party/etsi/ac4-ajoc-pinned.json").write_text(json.dumps({"part1_pdf": pdf_pin}))
        (self.repo / "tools/extract_ac4_ajoc.py").write_text("""
import argparse, zipfile
from pathlib import Path
args = argparse.ArgumentParser()
for name in ("part1", "part2", "directory"):
    args.add_argument(name, type=Path)
args.add_argument("--part1-pdf", type=Path, required=True)
inputs = args.parse_args()
inputs.directory.mkdir()
with zipfile.ZipFile(inputs.part1) as a, zipfile.ZipFile(inputs.part2) as b:
    header = inputs.directory / "ooa_ac4_ajoc.hpp"
    header.write_bytes(a.read("table") + b.read("dry") + inputs.part1_pdf.read_bytes())
""")
        with self.with_fft(), mock.patch.object(build_sdk, "material_pins", pins.copy):
            with mock.patch("sys.stdout", new_callable=io.StringIO) as output:
                self.assertEqual(build_sdk.main(["materials", "--with-ac4-ajoc", "--check", str(self.materials)]), 0)
            rows = {row["name"]: row["needed_by"] for row in json.loads(output.getvalue())}
            self.assertEqual(rows["etsi-ac4-asf"], ["etsi-ac4-asf-tables", "etsi-ac4-ajoc-tables"])
            self.assertEqual(rows["etsi-isf"], ["etsi-ac4-ajoc-tables"])
            self.assertEqual(rows["etsi-ac4-ajoc-pdf"], ["etsi-ac4-ajoc-tables"])
            self.assertEqual(self.build("core", ajoc=True), 0)
            report = self.report("core")
            self.assertEqual([c["component"] for c in report["components"]],
                             ["kissfft", "etsi-ac4-asf-tables", "etsi-ac4-ajoc-tables"])
            flags = dict(arg[2:].split("=", 1) for arg in report["cmake_configure"] if arg.startswith("-D"))
            self.assertEqual(flags["OOA_BUILD_JOC_SIGNAL"], "OFF")
            self.assertEqual(flags["OOA_ETSI_ISF_TABLES_DIR"], "")
            self.assertEqual(Path(flags["OOA_AC4_ASF_ARCHIVE"]), part1)
            self.assertEqual(Path(flags["OOA_ETSI_ISF_ARCHIVE"]), part2)
            self.assertEqual(Path(flags["OOA_AC4_AJOC_PDF"]), pdf)
            directory = Path(flags["OOA_AC4_AJOC_TABLES_DIR"])
            self.assertEqual((directory / "ooa_ac4_ajoc.hpp").read_bytes(), b"coded datadry matrix" + pdf.read_bytes())
            consumer = next(c for c in self.commands if c[:3] == ["cmake", "-S", str(self.repo / "tests/installed")])
            self.assertIn("-DOOA_EXPECT_AC4_ASF=ON", consumer)
            self.assertIn("-DOOA_EXPECT_AC4_AJOC=ON", consumer)
            self.assertIn("-DOOA_EXPECTED_FEATURES=" + ";".join(report["features"]), consumer)
            self.assertEqual(self.build("core", asf=True), 0)
            core = self.report("core")
            self.assertEqual(core["build_tree"], "reused")
            ajoc = ["ac4_ajoc_objects", "ac4_ajoc_wet", "ac4_ajoc_rates", "ac4_ajoc_adaptive",
                    "ac4_ajoc_adaptive_core", "ac4_direct_qmf", "ac4_ajoc_group_timing", "ac4_ajoc_slots",
                    "ac4_ajoc_substreams", "ac4_ajoc_main", "ac4_main_groups"]
            self.assertEqual(report["features"], [*core["features"], *ajoc])
            self.assertIn("-DOOA_AC4_AJOC_TABLES_DIR=", core["cmake_configure"])
            self.assertIn("-DOOA_ETSI_ISF_ARCHIVE=", core["cmake_configure"])
            self.assertIn("-DOOA_AC4_AJOC_PDF=", core["cmake_configure"])
            self.assertEqual(self.build("full", ajoc=True), 0)
            self.assertEqual(self.report("full")["features"][-len(ajoc):], ajoc)
            pdf.rename(self.materials / "part1.pdf").write_bytes(b"changed")
            self.assertEqual(self.build("core", ajoc=True), 4)
            self.assertEqual(self.report("core")["mismatched_materials"][0]["name"], "etsi-ac4-ajoc-pdf")
            (self.materials / "part1.pdf").unlink()
            part2.unlink()
            self.assertEqual(self.build("core", ajoc=True), 3)
            self.assertEqual(self.report("core")["blocked_components"],
                             [{"component": "etsi-ac4-ajoc-tables", "missing": ["etsi-isf", "etsi-ac4-ajoc-pdf"]}])

    def test_ace_adds_an_independent_native_decoder_to_each_sdk(self):
        pdf = self.materials / "renamed.pdf"
        pdf.write_bytes(b"test standard")
        pin = self.repo / "third_party/etsi/dts-ace-pinned.json"
        pin.parent.mkdir(parents=True)
        pin.write_text(json.dumps(dict(standard="ACE", source_url="local", notice="test",
                                       pdf_sha256=build_sdk.digest_file(pdf))))
        # Exercise the real material selection and cache with a local table generator.
        tools = self.repo / "tools"
        tools.mkdir()
        (tools / "extract_etsi_tables.py").touch()
        (tools / "extract_dts_ace.py").write_text("""
import sys
from pathlib import Path
source, directory = map(Path, sys.argv[1:])
directory.mkdir()
(directory / "ooa_dts_ace.hpp").write_bytes(source.read_bytes())
""")
        with mock.patch("sys.stdout", new_callable=io.StringIO) as output:
            self.assertEqual(build_sdk.main(["materials", "--with-dts-ace", "--check", str(self.materials)]), 0)
        row = next(row for row in json.loads(output.getvalue()) if row["name"] == "etsi-dts-ace")
        self.assertEqual(row["needed_by"], ["etsi-dts-ace-tables"])
        self.assertEqual(Path(row["present"]), pdf)
        installed = ["cmake", "-S", str(self.repo / "tests/installed")]
        with self.with_fft():
            for config, features in build_sdk.CONFIG_FEATURES.items():
                with self.subTest(config=config):
                    self.commands.clear()
                    self.assertEqual(self.build(config, ace=True), 0)
                    report = self.report(config)
                    self.assertEqual(report["features"], list(features))
                    consumer = next(c for c in self.commands if c[:3] == installed)
                    self.assertIn("-DOOA_EXPECT_DTS_ACE=ON", consumer)
                    built = {c["component"]: Path(c["prefix"]) for c in report["components"]}
                    if config == "core":
                        self.assertEqual(set(built), {"kissfft", "etsi-dts-ace-tables"})
                    flags = dict(arg[2:].split("=", 1) for arg in report["cmake_configure"] if arg.startswith("-D"))
                    self.assertEqual(Path(flags["OOA_KISSFFT_PREFIX"]), built["kissfft"])
                    self.assertEqual(flags["OOA_BUILD_JOC_SIGNAL"] == "ON", "joc" in features)
                    tables = Path(flags["OOA_DTS_ACE_TABLES_DIR"])
                    self.assertEqual((tables / "ooa_dts_ace.hpp").read_bytes(), pdf.read_bytes())
        self.commands.clear()
        self.assertEqual(self.build(), 0)
        consumer = next(c for c in self.commands if c[:3] == installed)
        self.assertIn("-DOOA_EXPECT_DTS_ACE=OFF", consumer)
        self.assertNotIn("etsi-dts-ace", self.report()["materials"])
        self.assertIn("-DOOA_DTS_ACE_TABLES_DIR=", self.report()["cmake_configure"])
        pdf.write_bytes(b"changed")
        self.assertEqual(self.build(ace=True), 3)
        self.assertEqual([m["name"] for m in self.report()["missing_materials"]], ["etsi-dts-ace"])
        # A file under the pinned download's name with other content is a wrong material, not a missing one.
        pin.write_text(json.dumps(dict(standard="ACE", source_url="https://example.invalid/ts_ace.pdf",
                                       notice="test", pdf_sha256="0" * 64)))
        pdf.rename(self.materials / "ts_ace.pdf")
        self.assertEqual(self.build(ace=True), 4)
        report = self.report()
        self.assertEqual(report["status"], "digest_mismatch")
        self.assertEqual(report["mismatched_materials"][0]["sha256"], build_sdk.digest_file(self.materials / "ts_ace.pdf"))
        with mock.patch("sys.stdout", new_callable=io.StringIO) as output:
            self.assertEqual(build_sdk.main(["materials", "--with-dts-ace", "--check", str(self.materials)]), 4)
        row = next(row for row in json.loads(output.getvalue()) if row["name"] == "etsi-dts-ace")
        self.assertEqual(Path(row["mismatch"]["path"]), (self.materials / "ts_ace.pdf").resolve())

    def test_empty_build_tree_suite_cannot_publish_a_tested_sdk(self):
        # Let CTest inspect the empty build tree produced by the scripted compiler.
        def run(command, log, **kwargs):
            if command[0] == "ctest" and Path(command[2]) == self.trees / "core-release":
                if subprocess.run(command, capture_output=True, **kwargs).returncode:
                    raise build_sdk.BuildError("empty suite")
            else:
                self.emulate(command, log, **kwargs)

        with mock.patch.object(build_sdk, "run", run):
            self.assertEqual(self.build("core"), 1)
        self.assertFalse((self.sdks / "core-release").exists())

    def prune(self, *reports):
        arguments = ["prune", "--cache", str(self.cache)]
        for report in reports:
            arguments += ["--keep", str(report)]
        with mock.patch("sys.stdout"), mock.patch("sys.stderr"):
            return build_sdk.main(arguments)

    def test_msvc_options_rebuild_dependencies_and_reconfigure_the_tree(self):
        self.assertEqual(self.build(), 0)
        self.assertTrue(all(not c["reused"] for c in self.report()["components"]))
        self.assertEqual(self.build(), 0)
        self.assertEqual(self.report()["build_tree"], "reused")
        self.assertTrue(all(c["reused"] for c in self.report()["components"]))
        with mock.patch.dict(os.environ, {"CL": "/DOOA_REVIEW=1"}):
            self.assertEqual(self.build(), 0)
            report = self.report()
            self.assertEqual(report["build_tree"], "reconfigured")
            self.assertTrue(all(not c["reused"] for c in report["components"]))

    def test_separate_directories_build_and_install_again(self):
        for run in range(2):
            with self.subTest(run=run):
                self.assertEqual(self.build(), 0)
                report = self.report()
                self.assertEqual((report["status"], report["components"][0]["reused"]), ("ok", run == 1))
                self.assertEqual(report["build_tree"], "fresh" if run == 0 else "reused")
                self.assertEqual(report["installed_consumers"], ["tests/installed", "tests/abi/1.4/clients"])
                self.assertEqual((self.sdks / "full-release" / "lib" / "ooa.txt").read_text(), "sdk")
        self.assertEqual(sorted(p.name for p in self.sdks.iterdir()), ["full-release"])

    def test_each_configuration_builds_its_components_and_declares_its_capabilities(self):
        # The read configurations build libear only as a dependency of adm and
        # configure libooa without it; no renderer is passed on.
        component = self.component
        every = [component("kissfft", "OOA_KISSFFT_PREFIX"), component("libear", "OOA_LIBEAR_PREFIX"),
                 component("adm", "OOA_ADM_PREFIX", ["libear"]), component("zlib", "OOA_ZLIB_PREFIX"),
                 component("oar", "OOA_OAR_PREFIX")]
        mpegh = ("mpegh_fd;mpegh_fd_dependent;mpegh_fd_short;mpegh_fd_kbd;mpegh_fd_tns;"
                 "mpegh_fd_separate;mpegh_fd_bed;mpegh_fd_objects;mpegh_fd_spread;"
                 "mpegh_fd_hoa;mpegh_fd_element_lengths;mpegh_fd_mae;"
                 "mpegh_fd_mae_position;mpegh_fd_mae_downmix;mpegh_fd_hoa_higher;mpegh_fd_prediction;"
                 "mpegh_fd_hoa_variable;mpegh_fd_hoa_vectors;mpegh_fd_bed_downmix")
        expected = {"core": ([], "truehd_decode;truehd_segments;dts_uhd_objects;dts_uhd_sync"),
                    "read": (["kissfft", "libear", "adm", "zlib"],
                             f"decode;joc;adm_read;truehd_decode;truehd_segments;dts_decode;dts_fixed_heights;dts_uhd_objects;dts_uhd_sync;{mpegh}"),
                    "adm-read": (["libear", "adm", "zlib"], "adm_read;truehd_decode;truehd_segments;dts_uhd_objects;dts_uhd_sync"),
                    "full": (["kissfft", "libear", "adm", "zlib", "oar"],
                             "decode;joc;scene_render;oamd_render;isf;iamf_decode;oar_render;adm_read;scene_binaural;"
                             "oamd_binaural;oamd_prepare;truehd_decode;truehd_segments;truehd_render;truehd_isf;truehd_binaural;"
                             f"dts_decode;dts_fixed_heights;dts_uhd_objects;dts_uhd_sync;{mpegh}")}
        passed = {"core": set(), "read": {"OOA_KISSFFT_PREFIX", "OOA_ADM_PREFIX", "OOA_ZLIB_PREFIX"},
                  "adm-read": {"OOA_ADM_PREFIX", "OOA_ZLIB_PREFIX"},
                  "full": {"OOA_KISSFFT_PREFIX", "OOA_LIBEAR_PREFIX", "OOA_ADM_PREFIX",
                           "OOA_ZLIB_PREFIX", "OOA_OAR_PREFIX"}}
        with mock.patch.object(build_sdk, "components", lambda: every):
            for config, (names, features) in expected.items():
                with self.subTest(config=config):
                    self.commands.clear()
                    self.assertEqual(self.build(config), 0)
                    self.assertEqual([c["component"] for c in self.report(config)["components"]], names)
                    self.assertEqual(self.report(config)["features"], features.split(";"))
                    configure = next(c for c in self.commands if c[:3] == ["cmake", "-S", str(self.repo)])
                    values = dict(arg[2:].split("=", 1) for arg in configure if arg.startswith("-DOOA_"))
                    self.assertEqual(values["OOA_BUILD_MPEGH_FD"], "ON" if config in ("read", "full") else "OFF")
                    self.assertEqual(values["OOA_EAC3_NATIVE"], "ON" if config in ("read", "full") else "OFF")
                    self.assertEqual({k for k in ("OOA_KISSFFT_PREFIX", "OOA_LIBEAR_PREFIX", "OOA_ADM_PREFIX",
                                                  "OOA_ZLIB_PREFIX", "OOA_OAR_PREFIX") if values[k]}, passed[config])
                    for source in ("tests/installed", "tests/abi/1.4/clients"):
                        consumer = next(c for c in self.commands if c[:3] == ["cmake", "-S", str(self.repo / source)])
                        self.assertIn(f"-DOOA_EXPECTED_FEATURES={features}", consumer)

    def test_required_cache_reuse_never_rebuilds_or_replaces_an_sdk(self):
        output = self.base / "check.cmake"
        check = ["prepare", "--require-reuse", "--materials", str(self.materials),
                 "--cache", str(self.cache), "--output", str(output)]
        with mock.patch("sys.stdout"), mock.patch("sys.stderr"):
            self.assertEqual(build_sdk.main(check), 1)
            self.assertFalse(self.cache.exists())
            self.assertFalse(output.exists())
            self.assertEqual(self.build(), 0)
            report = self.report()
            self.commands.clear()
            self.assertEqual(build_sdk.main(check), 0)
            self.assertTrue(output.is_file())
            output.unlink()
            archive = Path(report["components"][0]["prefix"]) / "lib.a"
            archive.write_bytes(b"corrupt")
            self.assertEqual(build_sdk.main(check), 1)
            self.assertFalse(output.exists())
            self.assertEqual(archive.read_bytes(), b"corrupt")
            self.assertEqual(self.commands, [])
            self.assertEqual(self.report(), report)

    @unittest.skipIf(os.name == "nt", "sanitizer recipes use GCC or Clang flags")
    def test_prepare_reuses_only_the_requested_sanitizer_variant(self):
        output = self.base / "release.cmake"
        check = ["prepare", "--materials", str(self.materials), "--cache", str(self.cache),
                 "--output", str(output)]
        with self.with_fft(), mock.patch("sys.stdout"), mock.patch("sys.stderr"):
            self.assertEqual(build_sdk.main(check), 0)
            check += ["--variant", "sanitize"]
            self.assertEqual(build_sdk.main([*check, "--require-reuse"]), 1)
            self.assertEqual(build_sdk.main(check), 0)
            self.assertEqual(build_sdk.main([*check, "--require-reuse"]), 0)
        (self.repo / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\nproject(sanitize NONE)\n")
        project = self.base / "check"
        subprocess.run(["cmake", "-C", output, "-S", self.repo, "-B", project], check=True, capture_output=True)
        cache = build_sdk.cmake_cache(project)
        self.assertEqual(cache["OOA_ENABLE_SANITIZERS"], "ON")
        self.assertIn(build_sdk.SANITIZER_FLAGS.encode(), (Path(cache["OOA_KISSFFT_PREFIX"]) / "lib.a").read_bytes())


    def test_release_cache_matches_default_sdk(self):
        # Consume the generated cache in CMake, including a path with literal CMake syntax.
        case = self.base / "name with spaces ]=] ${value}"
        initial = case / "release.cmake"
        materials = ["--materials", str(self.materials), "--cache", str(case / "cache")]
        with self.with_fft(), mock.patch("sys.stdout"):
            self.assertEqual(build_sdk.main(["prepare", *materials, "--output", str(initial)]), 0)
            self.assertEqual(build_sdk.main(["build", *materials, "--build", str(self.trees),
                                             "--install", str(self.sdks)]), 0)
        report = self.report()
        self.assertEqual(report["features"], list(build_sdk.CONFIG_FEATURES["full"]))
        self.assertTrue(all(item["reused"] for item in report["components"]))
        (self.repo / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\nproject(release NONE)\n")
        project = self.base / "package"
        subprocess.run(["cmake", "-C", initial, "-S", self.repo, "-B", project], check=True, capture_output=True)
        cache = build_sdk.cmake_cache(project)
        expected = dict(flag[2:].split("=", 1) for flag in report["cmake_configure"] if flag.startswith("-DOOA_"))
        for key, value in expected.items():
            self.assertEqual(cache[key], value, key)
        self.assertTrue((Path(cache["OOA_KISSFFT_PREFIX"]) / "lib.a").is_file())

    def configure_sdk(self, command, log, **kwargs):
        if command[:3] == ["cmake", "-S", str(self.repo)]:
            subprocess.run(command, capture_output=True, check=True, **kwargs)
        else:
            self.emulate(command, log, **kwargs)

    def test_mpegh_fd_follows_the_selected_profile_in_a_reused_tree(self):
        (self.repo / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(native_mpegh NONE)
option(OOA_BUILD_MPEGH_FD "Build MPEG-H FD" OFF)
""")

        fd = "--with-mpegh-fd"
        cases = (("core", [fd], True), ("core", [], False), ("core", ["--native-eac3"], True),
                 ("adm-read", [fd], True), ("read", [fd], True), ("full", [fd], True))
        with self.with_fft(), mock.patch.object(build_sdk, "run", self.configure_sdk):
            for config, options, enabled in cases:
                with self.subTest(config=config, options=options):
                    self.commands.clear()
                    self.assertEqual(self.build(config, options=options), 0)
                    report = self.report(config)
                    cache = build_sdk.cmake_cache(self.trees / f"{config}-release")
                    consumer = ["cmake", "-S", str(self.repo / "tests/installed")]
                    installed = next(c for c in self.commands if c[:3] == consumer)
                    flags = dict(arg[2:].split("=", 1) for arg in installed if arg.startswith("-D"))
                    self.assertEqual(cache["OOA_BUILD_MPEGH_FD"], "ON" if enabled else "OFF")
                    self.assertEqual(flags["OOA_EXPECT_MPEGH_FD"], cache["OOA_BUILD_MPEGH_FD"])
                    self.assertEqual(flags["OOA_EXPECTED_FEATURES"].split(";"), report["features"])
                    expected = list(build_sdk.MPEGH_FD_FEATURES) if enabled else []
                    self.assertEqual([f for f in report["features"] if f.startswith("mpegh_fd")], expected)
                    if config == "core":
                        self.assertEqual(cache["OOA_BUILD_JOC_SIGNAL"], "ON" if "--native-eac3" in options else "OFF")
                        if options != [fd]:
                            self.assertEqual(report["build_tree"], "reused")
                    if enabled:
                        self.assertTrue((Path(cache["OOA_KISSFFT_PREFIX"]) / "lib.a").is_file())
                    else:
                        self.assertFalse(cache["OOA_KISSFFT_PREFIX"])

    def test_iamf_prepare_and_installed_consumers_follow_the_selected_profile(self):
        (self.repo / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\nproject(iamf NONE)\n")
        components = [self.component("kissfft", "OOA_KISSFFT_PREFIX"), self.component("oar", "OOA_OAR_PREFIX"),
                      self.component("iamf", "OOA_IAMF_PREFIX", ["oar"]),
                      self.component("cli-boost", "OOA_CLI_BOOST_PREFIX")]

        def run(command, log, **kwargs):
            self.configure_sdk(command, log, **kwargs)
            if command[:2] == ["cmake", "--install"] and self.c_fixture_format:
                package = Path(command[command.index("--prefix") + 1]) / "lib/cmake/OpenObjectAudioIamf"
                package.mkdir()
                (package / "OpenObjectAudioIamfConfig.cmake").touch()

        initial = self.base / "iamf.cmake"
        project = self.base / "package"
        iamf = "--with-iamf"
        with mock.patch.object(build_sdk, "components", lambda: components), mock.patch.object(build_sdk, "run", run):
            with mock.patch("sys.stdout"):
                self.assertEqual(build_sdk.main(["prepare", "--config", "core", iamf, "--materials", str(self.materials),
                                                 "--cache", str(self.cache), "--output", str(initial)]), 0)
            subprocess.run(["cmake", "-C", initial, "-S", self.repo, "-B", project], check=True, capture_output=True)
            prepared = build_sdk.cmake_cache(project)
            self.c_fixture_format = "iamf"
            for config, options in (("core", [iamf]), ("adm-read", [iamf]), ("read", [iamf]), ("full", []),
                                    ("full", [iamf, "--without-io"]), ("read", [iamf, "--without-io"]),
                                    ("core", [iamf, "--native-eac3"])):
                with self.subTest(config=config, options=options):
                    self.commands.clear()
                    self.assertEqual(self.build(config, options=options), 0)
                    report = self.report(config)
                    cache = build_sdk.cmake_cache(self.trees / f"{config}-release")
                    for key in ("OOA_KISSFFT_PREFIX", "OOA_OAR_PREFIX", "OOA_IAMF_PREFIX"):
                        self.assertTrue((Path(prepared[key]) / "lib.a").is_file())
                        self.assertEqual(cache[key], prepared[key])
                    cli = config in ("read", "full")
                    io = cli and "--without-io" not in options
                    self.assertEqual(bool(cache["OOA_CLI_BOOST_PREFIX"]), cli)
                    self.assertEqual(cache["OOA_BUILD_IO"], "ON" if io else "OFF")
                    self.assertEqual(report["io_enabled"], io)
                    self.assertFalse(cache["OOA_OPUS_REFERENCE_PREFIX"])
                    self.assertEqual(report["features"].count("iamf_decode"), 1)
                    self.assertEqual(report["features"].count("oar_render"), 1)
                    for feature in ("scene_binaural", "oamd_binaural", "truehd_binaural"):
                        self.assertEqual(feature in report["features"], config == "full" or "--native-eac3" in options)
                    self.assertEqual(report["installed_consumers"][-2:], ["tests/installed_iamf", "tests/installed_iamf_c"])
                    for source in ("tests/installed", "tests/abi/1.4/clients"):
                        consumer = next(c for c in self.commands if c[:3] == ["cmake", "-S", str(self.repo / source)])
                        self.assertIn("-DOOA_EXPECTED_FEATURES=" + ";".join(report["features"]), consumer)
            # CMake leaves the old fixture writers on disk when IAMF is switched off.
            self.c_fixture_format = None
            self.assertEqual(self.build("core"), 0)
            report = self.report("core")
            self.assertEqual(report["build_tree"], "reused")
            self.assertEqual(report["features"], list(build_sdk.CONFIG_FEATURES["core"]))
            self.assertEqual(report["installed_consumers"], ["tests/installed", "tests/abi/1.4/clients"])

    def test_mysofa_shares_zlib_and_clears_on_reconfigure(self):
        (self.repo / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\nproject(sdk NONE)\n")
        recipe = self.repo / "third_party/mysofa"
        recipe.mkdir(parents=True)
        archive = self.materials / "renamed-reader"
        archive.write_bytes(b"SOFA reader")
        pin = dict(archive_url="https://example.invalid/sofa.tar.gz", archive_sha256=build_sdk.digest_file(archive))
        (recipe / "pinned.json").write_text(json.dumps(pin))
        # Retain the actual inputs selected by the SDK in the fixture prefix.
        (recipe / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(reader NONE)
# Match the reader recipe so CMake converts native Windows separators
# before writing paths into cmake_install.cmake.
set(OOA_MYSOFA_ARCHIVE "" CACHE FILEPATH "Source archive")
set(OOA_ZLIB_PREFIX "" CACHE PATH "Installed zlib")
install(FILES "${OOA_MYSOFA_ARCHIVE}" DESTINATION . RENAME reader)
install(FILES "${OOA_ZLIB_PREFIX}/lib.a" DESTINATION .)
""")
        (recipe / "receipt.cmake.in").touch()
        (recipe.parent / "OOAReleasePaths.cmake").touch()
        (recipe.parent / "zlib").mkdir()
        (recipe.parent / "zlib/import.cmake").touch()
        zlib = self.component("zlib", "OOA_ZLIB_PREFIX")
        initial, tree = self.base / "initial.cmake", self.trees / "full-release"
        with mock.patch.object(build_sdk, "components", lambda: [zlib]), \
                mock.patch.object(build_sdk, "run", self.configure_sdk), mock.patch("sys.stdout"):
            self.assertEqual(build_sdk.main(["prepare", "--with-mysofa", "--materials", str(self.materials),
                                             "--cache", str(self.cache), "--output", str(initial)]), 0)
            subprocess.run(["cmake", "-C", initial, "-S", self.repo, "-B", self.base / "prepared"],
                           capture_output=True, check=True)
            prepared = build_sdk.cmake_cache(self.base / "prepared")
            self.assertEqual(self.build(options=["--with-mysofa", "--without-io"]), 0)
            enabled = self.report()
            self.assertTrue(all(item["reused"] for item in enabled["components"]))
            cache = build_sdk.cmake_cache(tree)
            reader = Path(cache["OOA_MYSOFA_PREFIX"])
            self.assertEqual(cache["OOA_MYSOFA_PREFIX"], prepared["OOA_MYSOFA_PREFIX"])
            self.assertEqual((reader / "reader").read_bytes(), archive.read_bytes())
            self.assertEqual((reader / "lib.a").read_bytes(), (Path(cache["OOA_ZLIB_PREFIX"]) / "lib.a").read_bytes())
            archive.unlink()
            subprocess.run(["cmake", "-S", self.repo, "-B", tree, "-DOOA_TEST_SOFA=local.sofa"],
                           capture_output=True, check=True)
            self.assertEqual(self.build(), 0)
            default = self.report()
            self.assertEqual(default["build_tree"], "reused")
            self.assertEqual(default["features"], enabled["features"])
            self.assertNotIn("libmysofa", default["materials"])
            reset = build_sdk.cmake_cache(tree)
            self.assertFalse(reset["OOA_MYSOFA_PREFIX"])
            self.assertFalse(reset["OOA_TEST_SOFA"])
            self.assertEqual(reset["OOA_ZLIB_PREFIX"], cache["OOA_ZLIB_PREFIX"])
            self.assertEqual(self.build(options=["--with-mysofa"]), 3)
            self.assertEqual([row["name"] for row in self.report()["missing_materials"]], ["libmysofa"])

    def test_codec_reference_is_opt_in_and_clears_on_reconfigure(self):
        (self.repo / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.20)\nproject(reference NONE)\n")
        (self.repo / "tools").mkdir()
        (self.repo / "tools/build_ffmpeg_backend.py").write_text("""
import argparse
from pathlib import Path
parser = argparse.ArgumentParser()
parser.add_argument("--opus-reference", action="store_true", required=True)
parser.add_argument("--archive", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
parser.add_argument("--jobs", type=int)
args = parser.parse_args()
args.output.mkdir()
(args.output / "codec.a").write_bytes(args.archive.read_bytes())
""")
        data = b"comparison material"
        archive = self.materials / "reference.tar"
        archive.write_bytes(data)
        digest = build_sdk.digest_file(archive)
        reference = ["--with-codec-reference"]
        with mock.patch.object(build_ffmpeg_backend, "ARCHIVE_SHA256", digest), \
                mock.patch.object(build_sdk, "run", self.configure_sdk):
            self.assertEqual(self.build(options=reference), 0)
            report = self.report()
            cache = build_sdk.cmake_cache(self.trees / "full-release")
            self.assertEqual((Path(cache["OOA_OPUS_REFERENCE_PREFIX"]) / "codec.a").read_bytes(), data)
            self.assertEqual(report["materials"]["ffmpeg"]["sha256"], digest)
            self.assertTrue(report["materials"]["ffmpeg"]["test_only"])
            archive.unlink()
            self.assertEqual(self.build(), 0)
            default = self.report()
            self.assertEqual(default["build_tree"], "reused")
            self.assertEqual(default["features"], report["features"])
            self.assertNotIn("ffmpeg", default["materials"])
            self.assertFalse(build_sdk.cmake_cache(self.trees / "full-release")["OOA_OPUS_REFERENCE_PREFIX"])
            self.assertEqual(self.build(options=reference), 3)
            self.assertEqual([row["name"] for row in self.report()["missing_materials"]], ["ffmpeg"])
            with self.assertRaises(SystemExit):
                self.build("read", options=reference)

    def test_reused_sdk_tree_clears_local_mpegh_tables(self):
        (self.repo / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(local_nodes NONE)
set(OOA_MPEGH_HOA_NODES "" CACHE FILEPATH "Local nodes")
set(OOA_MPEGH_HOA_HUFFMAN "" CACHE FILEPATH "Local Huffman input")
set(OOA_MPEGH_HOA_CODEBOOK "" CACHE FILEPATH "Local vector codebooks")
set(OOA_MPEGH_FDP "" CACHE FILEPATH "Local prediction coefficients")
""")

        tree = self.trees / "full-release"
        with mock.patch.object(build_sdk, "run", self.configure_sdk):
            self.assertEqual(self.build(), 0)
            # A manual CMake configuration keeps the SDK's toolchain identity.
            subprocess.run(["cmake", "-S", self.repo, "-B", tree,
                            f"-DOOA_MPEGH_HOA_NODES={self.base / '900.txt'}",
                            f"-DOOA_MPEGH_HOA_HUFFMAN={self.base / 'rom.c'}",
                            f"-DOOA_MPEGH_HOA_CODEBOOK={self.base / 'rom.c'}",
                            f"-DOOA_MPEGH_FDP={self.base / 'ia_core_coder_rom.c'}"], capture_output=True, check=True)
            self.assertTrue(build_sdk.cmake_cache(tree)["OOA_MPEGH_FDP"])
            self.assertTrue(build_sdk.cmake_cache(tree)["OOA_MPEGH_HOA_CODEBOOK"])
            self.assertTrue(build_sdk.cmake_cache(tree)["OOA_MPEGH_HOA_HUFFMAN"])
            self.assertTrue(build_sdk.cmake_cache(tree)["OOA_MPEGH_HOA_NODES"])
            self.assertEqual(self.build(), 0)
            self.assertEqual(self.report()["build_tree"], "reused")
            self.assertEqual(build_sdk.cmake_cache(tree)["OOA_MPEGH_HOA_NODES"], "")
            self.assertEqual(build_sdk.cmake_cache(tree)["OOA_MPEGH_HOA_HUFFMAN"], "")
            self.assertEqual(build_sdk.cmake_cache(tree)["OOA_MPEGH_HOA_CODEBOOK"], "")
            self.assertEqual(build_sdk.cmake_cache(tree)["OOA_MPEGH_FDP"], "")

    def assert_c_scratch_cleaned(self):
        self.assertEqual(self.c_ctest_runs, 1)
        self.assertFalse(self.c_consumer.parent.exists())
        self.assertTrue(all(not path.parent.exists() for path in self.c_fixture_files))
        self.assertEqual(sorted(p.name for p in self.sdks.iterdir()), ["full-release"])

    def check_installed_c_consumer_runs_when_build_tests_are_skipped(self, fixture_format):
        self.c_fixture_format = fixture_format
        self.assertEqual(self.build(skip_tests=True), 0)
        self.assertEqual(self.report()["installed_consumers"], ["tests/installed", "tests/abi/1.4/clients", f"tests/installed_{fixture_format}_c"])
        self.assertEqual(self.report()["tests"], "skipped")
        self.assert_c_scratch_cleaned()

    def check_failed_installed_c_consumer_keeps_previous_sdk(self, fixture_format):
        self.assertEqual(self.build(), 0)
        previous = self.sdks / "full-release" / "lib/ooa.txt"
        previous.write_bytes(b"previous published SDK")
        self.c_fixture_format = fixture_format
        self.fail_c_consumer = True
        self.assertEqual(self.build(), 1)
        self.assertEqual(previous.read_bytes(), b"previous published SDK")
        self.assert_c_scratch_cleaned()

    def test_iamf_c_consumer_runs_against_relocated_sdk_even_when_build_tests_are_skipped(self):
        self.check_installed_c_consumer_runs_when_build_tests_are_skipped("iamf")

    def test_failed_iamf_c_consumer_keeps_previous_sdk(self):
        self.check_failed_installed_c_consumer_keeps_previous_sdk("iamf")

    def test_adm_c_consumer_runs_against_relocated_sdk_even_when_build_tests_are_skipped(self):
        self.check_installed_c_consumer_runs_when_build_tests_are_skipped("adm")

    def test_failed_adm_c_consumer_keeps_previous_sdk(self):
        self.check_failed_installed_c_consumer_keeps_previous_sdk("adm")

    @unittest.skipIf(os.name == "nt", "Windows consumer CTests set PATH from the imported DLL target")
    def test_installed_consumer_loads_relocated_library(self):
        # Build two different implementations with the same loader name. The
        # consumer's exit status identifies the implementation actually called.
        (self.repo / "identity.c").write_text("int sdk_id(void) { return SDK_ID; }\n")
        (self.repo / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(sdk_identity C)
foreach(name IN ITEMS ooa other)
    add_library(${name} SHARED identity.c)
    set_target_properties(${name} PROPERTIES OUTPUT_NAME ooa LIBRARY_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/${name}>")
endforeach()
target_compile_definitions(ooa PRIVATE SDK_ID=0)
target_compile_definitions(other PRIVATE SDK_ID=42)
install(TARGETS ooa EXPORT sdk LIBRARY DESTINATION lib/custom)
install(EXPORT sdk FILE OpenObjectAudioConfig.cmake DESTINATION lib/custom/cmake/OpenObjectAudio)
""")
        # Both consumers of the core SDK: the current one and the frozen ABI 1.4 hosts.
        for consumer in (self.repo / "tests/installed", self.repo / "tests/abi/1.4/clients"):
            consumer.mkdir(parents=True)
            (consumer / "main.c").write_text("int sdk_id(void);\nint main(void) { return sdk_id(); }\n")
            (consumer / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(consumer C)
find_package(OpenObjectAudio CONFIG REQUIRED)
add_executable(consumer main.c)
target_link_libraries(consumer PRIVATE ooa)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/consumer-$<CONFIG>.txt" CONTENT "$<TARGET_FILE:consumer>")
enable_testing()
add_test(NAME loaded_sdk COMMAND consumer)
""")
        shadow = self.trees / "core-release/other"
        variable = "DYLD_LIBRARY_PATH" if sys.platform == "darwin" else "LD_LIBRARY_PATH"
        controls = []

        def run(command, log, **kwargs):
            if command[:2] == ["ctest", "--test-dir"]:
                exe = (Path(command[2]) / "consumer-Release.txt").read_text()
                controls.append(subprocess.run([exe], env=os.environ).returncode)
                self.assertEqual(kwargs["env"][variable].split(os.pathsep)[1:], [str(shadow)])
            else:
                self.assertEqual(kwargs["env"][variable], str(shadow))
            result = subprocess.run(command, capture_output=True, text=True, **kwargs)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        with mock.patch.dict(os.environ, {variable: str(shadow)}), mock.patch.object(build_sdk, "run", run):
            self.assertEqual(self.build("core", skip_tests=True), 0)
        self.assertEqual(controls, [42, 42])

    def test_relocated_sdk_wins_over_same_version_package_root(self):
        self.c_fixture_format = "iamf"
        relative_config = Path("lib/cmake/OpenObjectAudio/OpenObjectAudioConfig.cmake")
        relative_library = Path("lib/ooa.txt")

        def write_package(prefix, version):
            config = prefix / relative_config
            config.parent.mkdir(parents=True, exist_ok=True)
            config.write_text(
                'add_library(OOA::ooa UNKNOWN IMPORTED)\n'
                'set_target_properties(OOA::ooa PROPERTIES IMPORTED_LOCATION '
                '"${CMAKE_CURRENT_LIST_DIR}/../../ooa.txt")\n'
            )
            (prefix / relative_library).write_text("SDK package")
            config.with_name("OpenObjectAudioConfigVersion.cmake").write_text(
                f'set(PACKAGE_VERSION {version})\n'
                'if(PACKAGE_FIND_VERSION VERSION_EQUAL PACKAGE_VERSION)\n'
                '    set(PACKAGE_VERSION_EXACT TRUE)\n'
                'endif()\n'
            )

        shadow = self.base / "shadow SDK"
        installed_version = (SOURCE_ROOT / "VERSION").read_text().strip()
        write_package(shadow, installed_version)
        probe = self.base / "record-sdk.cmake"
        probe.write_text(
            'function(record_sdk)\n'
            '    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/resolved-$<CONFIG>.txt" '
            'CONTENT "${OpenObjectAudio_CONFIG}\\n$<TARGET_FILE:OOA::ooa>\\n")\n'
            'endfunction()\n'
            'cmake_language(DEFER CALL record_sdk)\n'
        )
        observed = []

        def run_with_probe(command, log, **kwargs):
            if command[:2] == ["cmake", "--install"]:
                self.emulate(command, log, **kwargs)
                write_package(Path(command[command.index("--prefix") + 1]), installed_version)
                return
            if command[:2] == ["cmake", "-S"] and Path(command[2]).parent == self.repo / "tests":
                probe_command = command.copy()
                probe_command[2] = str(SOURCE_ROOT / "tests" / Path(command[2]).name)
                probe_command.append(f"-DCMAKE_PROJECT_INCLUDE={probe}")
                result = subprocess.run(probe_command, capture_output=True, text=True, **kwargs)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                tree = Path(command[command.index("-B") + 1])
                actual = (tree / "resolved-Release.txt").read_text().splitlines()
                prefix = next(Path(arg.split("=", 1)[1]) for arg in command if arg.startswith("-DCMAKE_PREFIX_PATH="))
                observed.append((Path(command[2]).name, prefix, [Path(path).resolve() for path in actual]))
            self.emulate(command, log, **kwargs)

        published_version = (self.sdks / "full-release" / relative_config).with_name("OpenObjectAudioConfigVersion.cmake")
        with mock.patch.object(build_sdk, "run", run_with_probe):
            with mock.patch.dict(os.environ, {"OpenObjectAudio_ROOT": str(shadow)}):
                self.assertEqual(self.build(skip_tests=True), 0)
                self.assertEqual([source for source, _, _ in observed], ["installed", "installed_iamf_c"])
                for _, prefix, paths in observed:
                    self.assertEqual(paths, [prefix / relative_config, prefix / relative_library])

                # An incompatible staged config causes CMake to search again. Reject the
                # fallback before building the consumer or publishing the staged SDK.
                previous_version = published_version.read_bytes()
                installed_version = "0.2.1"
                observed.clear()
                self.commands.clear()
                self.assertEqual(self.build(skip_tests=True), 1)
        (source, _, paths), = observed
        self.assertEqual(source, "installed")
        self.assertEqual(paths, [shadow / relative_config, shadow / relative_library])
        build_trees = [Path(command[2]) for command in self.commands if command[:2] == ["cmake", "--build"]]
        self.assertEqual(build_trees, [self.trees / "full-release"])
        self.assertEqual(published_version.read_bytes(), previous_version)

    def test_overlapping_build_install_and_cache_are_refused_before_writing(self):
        shared = self.base / "shared"
        (shared / "full-release").mkdir(parents=True)
        (shared / "notes.txt").write_text("mine")
        (shared / "full-release" / "keep.txt").write_text("mine too")
        cases = [("same path", self.cache, shared, shared),
                 ("equivalent path", self.cache, shared, shared / ".." / "shared"),
                 ("SDK inside the tree", self.cache, shared, shared / "full-release"),
                 ("tree inside the SDK", self.cache, shared / "full-release", shared),
                 ("cache inside the tree", shared / "full-release" / "cache", shared, self.sdks)]
        if os.name == "nt":
            cases.append(("other case", self.cache, shared, Path(str(shared).upper())))
        for label, cache, trees, sdks in cases:
            with self.subTest(label), self.assertRaises(SystemExit) as refused:
                self.build(cache=cache, trees=trees, sdks=sdks)
            self.assertEqual(refused.exception.code, 2)
        self.assertEqual(self.commands, [])
        self.assertFalse(self.cache.exists())
        self.assertEqual(sorted(p.relative_to(shared).as_posix() for p in shared.rglob("*")),
                         ["full-release", "full-release/keep.txt", "notes.txt"])

    def link_directory(self, link, target):
        link.parent.mkdir(parents=True, exist_ok=True)
        try:
            link.symlink_to(target, target_is_directory=True)
        except OSError as error:
            if os.name == "nt" and getattr(error, "winerror", None) == 1314:
                self.skipTest("directory symlinks require Windows developer mode or privilege")
            raise

    def test_configuration_symlinks_are_checked_before_writing(self):
        # Resolve the configuration directory itself, including containment and
        # source/cache aliases; none of these layouts may enter the build phase.
        cases = ("same target", "SDK inside tree", "tree inside SDK", "cache inside tree",
                 "tree in source", "SDK in source", "tree contains source")
        for case in cases:
            with self.subTest(case), tempfile.TemporaryDirectory(dir=self.base) as directory:
                base = Path(directory)
                trees, sdks, cache = base / "build", base / "install", base / "cache"
                tree, sdk = base / "real-tree", base / "real-sdk"
                if case == "same target":
                    tree = sdk
                elif case == "SDK inside tree":
                    sdk = tree / "sdk"
                elif case == "tree inside SDK":
                    tree = sdk / "build"
                elif case == "cache inside tree":
                    cache = tree / "cache"
                elif case == "tree in source":
                    tree = self.repo / "generated"
                elif case == "SDK in source":
                    sdk = self.repo / "generated"
                elif case == "tree contains source":
                    tree = self.base
                for target in (tree, sdk):
                    target.mkdir(parents=True, exist_ok=True)
                    (target / "keep.txt").write_text("keep")
                self.link_directory(trees / "full-release", tree)
                self.link_directory(sdks / "full-release", sdk)
                before = {p.relative_to(self.base): p.read_bytes() for p in self.base.rglob("*") if p.is_file()}
                with self.assertRaises(SystemExit) as refused:
                    self.build(cache=cache, trees=trees, sdks=sdks)
                self.assertEqual(refused.exception.code, 2)
                self.assertEqual(self.commands, [])
                self.assertEqual(before, {p.relative_to(self.base): p.read_bytes()
                                         for p in self.base.rglob("*") if p.is_file()})
                self.assertFalse(cache.exists())
                self.assertTrue((trees / "full-release").is_symlink())
                self.assertTrue((sdks / "full-release").is_symlink())

    def test_separate_configuration_symlinks_survive_reuse_and_reconfigure(self):
        tree, sdk = self.base / "real-tree", self.base / "real-sdk"
        tree.mkdir()
        sdk.mkdir()
        self.link_directory(self.trees / "full-release", tree)
        self.link_directory(self.sdks / "full-release", sdk)
        for expected in ("fresh", "reused", "reconfigured"):
            if expected == "reconfigured":
                os.environ["CFLAGS"] = "-OOA_RECONFIGURE"
            with self.subTest(expected):
                self.assertEqual(self.build(), 0)
                self.assertEqual(self.report()["build_tree"], expected)
                self.assertEqual(self.report()["install"], str(sdk.resolve()))
                self.assertTrue((self.trees / "full-release").is_symlink())
                self.assertTrue((self.sdks / "full-release").is_symlink())
                self.assertTrue((tree / "CMakeCache.txt").is_file())
                self.assertEqual((sdk / "lib/ooa.txt").read_text(), "sdk")

    def test_toolchain_file_edited_in_place_rebuilds_dependencies_and_reconfigures(self):
        toolchain = self.base / "toolchain.cmake"
        toolchain.write_text("set(CMAKE_C_FLAGS_INIT -DOOA_TOOLCHAIN=1)\n")
        os.environ["CMAKE_TOOLCHAIN_FILE"] = str(toolchain)
        tree_cache = self.trees / "full-release" / "CMakeCache.txt"
        self.assertEqual(self.build(), 0)
        first = self.report()["components"][0]
        self.assertIn(b"OOA_TOOLCHAIN=1", (Path(first["prefix"]) / "lib.a").read_bytes())
        self.assertIn("OOA_TOOLCHAIN=1", tree_cache.read_text())
        toolchain.write_text("set(CMAKE_C_FLAGS_INIT -DOOA_TOOLCHAIN=2)\n")
        self.assertEqual(self.build(), 0)
        second = self.report()
        self.assertFalse(second["components"][0]["reused"])
        self.assertIn(b"OOA_TOOLCHAIN=2", (Path(second["components"][0]["prefix"]) / "lib.a").read_bytes())
        self.assertEqual(second["build_tree"], "reconfigured")
        self.assertIn("OOA_TOOLCHAIN=2", tree_cache.read_text())
        self.assertEqual(self.build(), 0)
        third = self.report()
        self.assertEqual((third["components"][0]["reused"], third["build_tree"]), (True, "reused"))

    def test_prune_with_build_reports_removes_only_this_tools_entries(self):
        self.assertEqual(self.build(), 0)
        old = Path(self.report()["components"][0]["prefix"]).parent
        (self.repo / "recipe.txt").write_text("patch v2\n")
        (self.repo / "fail-marker").write_text("")
        self.assertEqual(self.build(), 1)
        (self.repo / "fail-marker").unlink()
        self.assertEqual(self.build(), 0)
        current = Path(self.report()["components"][0]["prefix"]).parent
        home = self.cache / "alpha-prefix"
        failed, = home.glob(".build-*")
        # Data that this tool cannot show it made: another tool's tree, a file and an
        # unsealed directory in a component home, and a build directory without the marker.
        foreign = [self.cache / "other-tool" / "versions" / "keep.txt", home / "notes.txt",
                   home / ("0" * 24) / "data.bin", home / ".build-elsewhere" / "data.bin"]
        for path in foreign:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("keep")
        not_a_report = self.base / "unrelated.json"
        not_a_report.write_text(json.dumps({"components": []}))
        self.assertEqual(self.prune(not_a_report), 1)
        self.assertTrue(old.exists() and failed.exists())

        self.assertEqual(self.prune(self.trees / "full-release" / "ooa-sdk-build.json"), 0)
        self.assertEqual((old.exists(), failed.exists(), current.exists()), (False, False, True))
        self.assertTrue(all(path.is_file() for path in foreign))
        # A core build reports no components, so pruning against it keeps no prefix.
        self.assertEqual(self.build("core"), 0)
        self.assertEqual(self.report("core")["components"], [])
        self.assertEqual(self.report("core")["installed_consumers"], ["tests/installed", "tests/abi/1.4/clients"])
        self.assertEqual(self.prune(self.trees / "core-release" / "ooa-sdk-build.json"), 0)
        self.assertFalse(current.exists())
        self.assertTrue(all(path.is_file() for path in foreign))


class TreeTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.tree = Path(directory.name) / "full-release"
        self.messages = []

    def configure(self, identity):
        """Stands in for a configure run: a cache file plus the recorded identity."""
        state = build_sdk.prepare_tree(self.tree, identity, self.messages.append)
        self.tree.mkdir(exist_ok=True)
        (self.tree / "CMakeCache.txt").write_text(json.dumps(identity))
        (self.tree / build_sdk.TREE_RECORD).write_text(json.dumps(identity))
        return state

    def test_changed_flags_or_compiler_reconfigure_the_tree(self):
        flags_1 = {"environment": {"CFLAGS": "-DOOA_REVIEW_FLAGS=1"}, "toolchain": {"cc": "gcc 13"}}
        self.assertEqual(self.configure(flags_1), "fresh")
        (self.tree / "object.o").write_text("stale")
        self.assertEqual(self.configure(flags_1), "reused")
        self.assertTrue((self.tree / "object.o").exists())
        flags_2 = {**flags_1, "environment": {"CFLAGS": "-DOOA_REVIEW_FLAGS=2"}}
        self.assertEqual(self.configure(flags_2), "reconfigured")
        self.assertFalse((self.tree / "object.o").exists())
        self.assertEqual(json.loads((self.tree / "CMakeCache.txt").read_text()), flags_2)
        compiler = {**flags_2, "toolchain": {"cc": "clang 21"}}
        self.assertEqual(self.configure(compiler), "reconfigured")

    def test_unrecorded_configured_tree_is_not_trusted(self):
        self.tree.mkdir()
        (self.tree / "CMakeCache.txt").write_text("from an earlier tool")
        self.assertEqual(build_sdk.prepare_tree(self.tree, {"a": 1}, self.messages.append), "reconfigured")
        self.assertFalse(self.tree.exists())

    def test_programs_are_found_for_single_and_multi_config_trees(self):
        name = "ooa_cli_fixture" + (".exe" if os.name == "nt" else "")
        (self.tree / "Release").mkdir(parents=True)
        self.assertIsNone(build_sdk.built_program(self.tree, "ooa_cli_fixture", "Release"))
        (self.tree / "Release" / name).write_text("")
        self.assertEqual(build_sdk.built_program(self.tree, "ooa_cli_fixture", "Release"),
                         self.tree / "Release" / name)
        self.assertIsNone(build_sdk.built_program(self.tree, "ooa_cli_fixture", "Debug"))
        (self.tree / name).write_text("")
        self.assertEqual(build_sdk.built_program(self.tree, "ooa_cli_fixture", "Debug"), self.tree / name)


class PinTests(unittest.TestCase):
    def test_release_mapping_changes_invalidate_cached_native_dependencies(self):
        # Simulate an update in place, with the same materials, toolchain and cache.
        pins, components = build_sdk.recipes(False, with_codec_reference=True, with_mysofa=True)
        cache = build_sdk.Cache(Path("cache"), lambda message: None, {})

        def keys():
            built = {}
            for component in components:
                identity = cache.identity(component, "release", pins, {}, built)
                built[component.name] = {"key": cache.key(identity)}
            return built

        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory)
            for component in components:
                for name in component.inputs:
                    (repo / name).parent.mkdir(exist_ok=True, parents=True)
                    shutil.copyfile(SOURCE_ROOT / name, repo / name)
            with mock.patch.object(build_sdk, "ROOT", repo):
                before = keys()
                (repo / "third_party/OOAReleasePaths.cmake").write_text("# revised mapping\n")
                after = keys()
                for name in ("adm", "zlib", "oar", "iamf", "mysofa"):
                    self.assertNotEqual(before[name], after[name], name)
                self.assertEqual(before["opus-reference"], after["opus-reference"])
                (repo / "tools/build_ffmpeg_backend.py").write_text("# revised configuration\n")
                updated = keys()
                self.assertEqual({name for name in after if after[name] != updated[name]}, {"opus-reference"})
                (repo / "third_party/iamf/aac-planar.patch").write_text("revised AAC adapter\n")
                original = keys()
                self.assertNotEqual(updated["iamf"], original["iamf"])
                (repo / "third_party/zlib/import.cmake").write_text("# revised importer\n")
                imported = keys()
                self.assertEqual({name for name in original if original[name] != imported[name]}, {"mysofa"})
                (repo / "third_party/zlib/CMakeLists.txt").write_text("# revised zlib recipe\n")
                rebuilt = keys()
                self.assertEqual({name for name in imported if imported[name] != rebuilt[name]}, {"zlib", "mysofa"})

    def test_only_full_accepts_mysofa_as_an_extra_material(self):
        def materials(*options):
            with mock.patch("sys.stdout", new_callable=io.StringIO) as output:
                self.assertEqual(build_sdk.main(["materials", *options]), 0)
                return {row["name"]: row for row in json.loads(output.getvalue())}

        extra = materials("--with-mysofa")
        reader = extra.pop("libmysofa")
        self.assertEqual(reader["needed_by"], ["mysofa"])
        self.assertEqual(reader["sha256"], build_sdk.load_json("third_party/mysofa/pinned.json")["archive_sha256"])
        self.assertEqual(extra, materials())
        for config in ("core", "read", "adm-read"):
            with self.subTest(config=config), mock.patch("sys.stderr"), self.assertRaises(SystemExit):
                materials("--config", config, "--with-iamf", "--with-mysofa")

    def test_every_full_component_material_is_pinned(self):
        pins, components = build_sdk.recipes(with_dts_core=True, with_dts_vq=True, with_dts_ace=True, with_ac4_ajoc=True)
        for component in components:
            for material in component.materials:
                self.assertIn(material, pins)
                self.assertRegex(pins[material]["sha256"], "^[0-9a-f]{64}$")
            for path in component.inputs:
                self.assertTrue((build_sdk.ROOT / path).is_file(), path)
        self.assertEqual(json.loads(json.dumps(pins)), pins)
        ajoc = build_sdk.load_json("third_party/etsi/ac4-ajoc-pinned.json")
        for part, name in (("part1", "etsi-ac4-asf"), ("part2", "etsi-isf"), ("part1_pdf", "etsi-ac4-ajoc-pdf")):
            self.assertEqual(ajoc[part]["archive_sha256"], pins[name]["sha256"])

    def test_mpegh_fd_only_needs_fft_in_core(self):
        def materials(*options):
            with mock.patch("sys.stdout", new_callable=io.StringIO) as output:
                self.assertEqual(build_sdk.main(["materials", "--config", "core", *options]), 0)
            return [row["name"] for row in json.loads(output.getvalue())]

        self.assertEqual(materials(), [])
        self.assertEqual(materials("--with-mpegh-fd"), ["kissfft"])
        native = materials("--native-eac3")
        self.assertNotIn("ffmpeg", native)
        self.assertEqual(native, materials("--native-eac3", "--with-mpegh-fd"))

    def test_release_materials_include_native_decode_tables(self):
        for config in build_sdk.CONFIG_COMPONENTS:
            with self.subTest(config=config), mock.patch("sys.stdout", new_callable=io.StringIO) as output:
                self.assertEqual(build_sdk.main(["materials", "--config", config]), 0)
                users = {row["name"]: row["needed_by"] for row in json.loads(output.getvalue())}
                expected = {"etsi-eac3-aht": ["etsi-eac3-aht-tables"], "etsi-dts": ["etsi-dts-tables"],
                            "dts-vq": ["etsi-dts-tables"]}
                self.assertEqual({key: users[key] for key in users.keys() & expected.keys()},
                                 expected if config in ("read", "full") else {})
                self.assertNotIn("ffmpeg", users)

    def test_iamf_materials_only_add_ffmpeg_for_explicit_reference(self):
        for config in build_sdk.CONFIG_COMPONENTS:
            with self.subTest(config=config), mock.patch("sys.stdout", new_callable=io.StringIO) as output:
                self.assertEqual(build_sdk.main(["materials", "--config", config, "--with-iamf"]), 0)
                users = {row["name"]: row["needed_by"] for row in json.loads(output.getvalue())}
                self.assertEqual(users["kissfft"], ["kissfft"])
                for codec in ("libiamf", "opus", "flac"):
                    self.assertEqual(users[codec], ["iamf"])
                self.assertEqual(users["oar"], ["oar"])
                self.assertNotIn("ffmpeg", users)
                with mock.patch("sys.stdout", new_callable=io.StringIO) as enabled:
                    options = ["--with-iamf"] if config != "full" else []
                    self.assertEqual(build_sdk.main(["materials", "--config", config, *options,
                                                     "--with-codec-reference"]), 0)
                extra = {row["name"]: row for row in json.loads(enabled.getvalue())}
                reference = extra.pop("ffmpeg")
                self.assertEqual(reference["needed_by"], ["opus-reference"])
                self.assertEqual(reference["sha256"], build_ffmpeg_backend.ARCHIVE_SHA256)
                self.assertEqual({name: row["needed_by"] for name, row in extra.items()}, users)

    def test_ac4_ace_and_mpegh_share_one_fft_dependency(self):
        _, components = build_sdk.recipes(False, with_dts_ace=True, with_ac4_ajoc=True)
        for config in ("core", "read", "adm-read", "full"):
            _, selected = build_sdk.select_components(config, False, True, components, with_ac4_ajoc=True, with_mpegh_fd=True)
            names = [component.name for component in selected]
            self.assertEqual(names.count("kissfft"), 1)
            self.assertIn("etsi-ac4-asf-tables", names)
            self.assertIn("etsi-ac4-ajoc-tables", names)
            self.assertEqual("etsi-isf-tables" in names, config == "full")
            self.assertIn("etsi-dts-ace-tables", names)

    def test_dependency_prefixes_name_declared_dependencies(self):
        names = {component.name for component in build_sdk.components()}
        for component in build_sdk.components():
            used = {word[1:-len("_prefix}")] for step in component.steps for argument in step
                    for word in re.findall(r"\{[a-z0-9-]+_prefix\}", argument)}
            self.assertLessEqual(used, set(component.depends), component.name)
            self.assertLessEqual(set(component.depends), names, component.name)

    def test_git_materials_name_a_commit_prefix_and_paths(self):
        pins = build_sdk.material_pins()
        for name, paths in (("pffft", []), ("libiamf", ["code"])):
            with self.subTest(name=name):
                git = pins[name]["git"]
                self.assertRegex(git["commit"], "^[0-9a-f]{40}$")
                self.assertTrue(git["url"].startswith("https://") and git["prefix"].endswith("/"))
                self.assertEqual(git["paths"], paths)
        # OBR's Eigen is the archive libear already pins.
        self.assertIn("eigen", next(c for c in build_sdk.components() if c.name == "oar").materials)


class PackageTests(unittest.TestCase):
    """An SDK as build_sdk publishes it, with its build report, packed and checked
    without building anything."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name)
        self.source = self.base / "source"
        self.source.mkdir()
        patcher = mock.patch.object(build_sdk, "ROOT", self.source)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.build_dir, self.install, self.cache = (self.base / name for name in ("build", "install", "cache"))
        self.sdk = self.install / "core-release"
        files = {
            "include/ooa/ooa.h": "#define OOA_ABI_MAJOR 1u\n#define OOA_ABI_MINOR 5u\n",
            "lib/libooa.so.0.2.0": "\x7fELF library\0bytes",
            "lib/cmake/OpenObjectAudio/OpenObjectAudioConfig.cmake": "include(${CMAKE_CURRENT_LIST_DIR}/t.cmake)\n",
            "share/OpenObjectAudio/licenses/OpenObjectAudio/LICENSE": "Apache License\n",
            "share/OpenObjectAudio/licenses/manifest.json":
                json.dumps({"OpenObjectAudio": {"version": "0.2.0", "license": "Apache-2.0"}}),
            "share/OpenObjectAudio/examples/CMakeLists.txt": "project(x C)\n",
        }
        for relative, text in files.items():
            (self.sdk / relative).parent.mkdir(parents=True, exist_ok=True)
            (self.sdk / relative).write_bytes(text.encode())
        if os.name != "nt":
            os.symlink("libooa.so.0.2.0", self.sdk / "lib/libooa.so.0")
        self.revision = {"commit": "a" * 40, "dirty": False, "commit_time": 1797134216}
        self.write_report()

    def write_report(self, **changes):
        report = {"tool": "build_sdk", "schema": build_sdk.SCHEMA,
                  "config": self.sdk.name.removesuffix("-release"), "variant": "release",
                  "source": str(self.source), "revision": self.revision, "status": "ok", "tests": "passed",
                  "paths": {"cache": str(self.cache), "build": str(self.build_dir / self.sdk.name),
                            "install": str(self.sdk), "materials": []},
                  "platform": {"system": "Linux", "machine": "x86_64", "generator": "Ninja",
                               "compilers": {"C": "GNU 13", "CXX": "GNU 13"}},
                  "components": [], "materials": {}, "install": str(self.sdk.resolve()), "installed": build_sdk.tree_listing(self.sdk)}
        report.update(changes)
        (self.build_dir / self.sdk.name).mkdir(parents=True, exist_ok=True)
        (self.build_dir / self.sdk.name / "ooa-sdk-build.json").write_text(json.dumps(report))

    def package(self, output: str, allow_dirty=False, form="tar.gz") -> Path:
        args = argparse.Namespace(command="package", config=self.sdk.name.removesuffix("-release"),
                                  build=self.build_dir, install=self.install,
                                  output=self.base / output, format=form, allow_dirty=allow_dirty)
        with mock.patch("sys.stdout", new_callable=io.StringIO):
            self.assertEqual(sdk_package.package(args), 0)
        archives = list((self.base / output).glob(f"*.{form}"))
        self.assertEqual(len(archives), 1)
        return archives[0]

    def verify(self, archive: Path, work: str) -> None:
        args = argparse.Namespace(command="verify-package", archive=archive, work=self.base / work, forbid=[])
        with mock.patch("sys.stdout", new_callable=io.StringIO):
            sdk_package.verify(args)

    def test_release_reports_belong_to_one_artifact(self):
        build = self.build_dir / "core-release" / "ooa-sdk-build.json"
        first = self.package("first")
        package = next(first.parent.glob("*.json"))
        verified = self.base / "verified.json"
        installed = json.loads(build.read_text())["installed"]
        record = json.loads(package.read_text())
        verified.write_text(json.dumps({"archive": first.name, "sha256": build_sdk.digest_file(first),
                                        "release_record_sha256": sdk_package.release_record_sha256(installed, record),
                                        "status": "ok", "build_paths_in_binaries": []}))
        with mock.patch("sys.stdout", new_callable=io.StringIO):
            sdk_release_paths.main(build, package, verified)
        # A stale external package description can still name the right archive and digest.
        package.write_text(json.dumps({**record, "licenses": []}))
        with self.assertRaises(SystemExit):
            sdk_release_paths.main(build, package, verified)
        package.write_text(json.dumps(record))
        # A complete package and verification pair for another build of the same commit.
        (self.sdk / "share/OpenObjectAudio/examples/CMakeLists.txt").write_text("project(second C)\n")
        self.write_report()
        with self.assertRaises(SystemExit):
            sdk_release_paths.main(build, package, verified)
        second = self.package("second")
        with self.assertRaises(SystemExit):
            sdk_release_paths.main(build, next(second.parent.glob("*.json")), verified)
        # A matching package and verification pair from the previous revision.
        self.write_report(revision={**self.revision, "commit": "b" * 40})
        with self.assertRaises(SystemExit):
            sdk_release_paths.main(build, package, verified)

    def test_package_is_reproducible_and_describes_the_sdk(self):
        extras = ["share/OpenObjectAudio/cli-licenses/boost.json",
                  "share/OpenObjectAudioAdm/licenses/libear/ooa-adm-libear.json",
                  "share/OpenObjectAudioIamf/licenses/opus/COPYING"]
        for name in extras:
            (self.sdk / name).parent.mkdir(parents=True)
            (self.sdk / name).write_text("{}")
        self.write_report()
        first, second = self.package("one"), self.package("two")
        self.assertEqual(first.name, "openobjectaudio-0.2.0-gaaaaaaaaaaaa-core-linux-x86_64.tar.gz")
        self.assertEqual(first.read_bytes(), second.read_bytes())
        digest = build_sdk.digest_file(first)
        self.assertEqual(Path(f"{first}.sha256").read_text(), f"{digest}  {first.name}\n")
        stem = first.name.removesuffix(".tar.gz")
        with tarfile.open(first) as archive:
            members = {member.name: member for member in archive.getmembers()}
            self.assertTrue(all(m.uid == 0 and m.mtime == 1797134216 for m in members.values()))
            metadata = json.loads(archive.extractfile(f"{stem}/{sdk_package.METADATA}").read())
            sums = archive.extractfile(f"{stem}/{sdk_package.CHECKSUMS}").read().decode()
        self.assertEqual(metadata["abi"], {"major": 1, "minor": 5})
        self.assertEqual(metadata["features"], [])
        self.assertEqual(metadata["version"], "0.2.0")
        self.assertEqual(metadata["source"], self.revision)
        self.assertEqual(metadata["licenses"], sorted(extras + ["share/OpenObjectAudio/licenses/OpenObjectAudio/LICENSE",
                                                                "share/OpenObjectAudio/licenses/manifest.json"]))
        listed = dict(reversed(line.split("  ")) for line in sums.splitlines())
        self.assertEqual(listed["include/ooa/ooa.h"], build_sdk.digest_file(self.sdk / "include/ooa/ooa.h"))
        self.assertIn(sdk_package.METADATA, listed)
        self.assertNotIn(sdk_package.CHECKSUMS, listed)
        if os.name != "nt":
            self.assertEqual(members[f"{stem}/lib/libooa.so.0"].linkname, "libooa.so.0.2.0")
            self.assertEqual(metadata["symlinks"], {"lib/libooa.so.0": "libooa.so.0.2.0"})
        self.assertNotIn(str(self.base), json.dumps(metadata))

    def test_native_file_io_package_is_independent_of_test_materials(self):
        (self.sdk / "include/ooa/io.h").write_text("#define OOA_IO_ABI_MAJOR 1u\n#define OOA_IO_ABI_MINOR 0u\n")
        library = self.sdk / "lib/libooa_io.so.0.2.0"
        library.write_bytes(b"\x7fELF file library\0bytes")
        (self.sdk / "bin").mkdir()
        (self.sdk / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")).write_bytes(b"cli")
        manifest = self.sdk / "share/OpenObjectAudio/licenses/manifest.json"
        dependencies = json.loads(manifest.read_text())
        dependencies["OpenObjectAudio"]["sha256"] = build_sdk.digest_file(self.sdk / "lib/libooa.so.0.2.0")
        entry = {"file": library.name, "sha256": build_sdk.digest_file(library), "backend": "native"}
        dependencies["OpenObjectAudioIO"] = entry
        manifest.write_text(json.dumps(dependencies))
        self.write_report(io_enabled=True)
        default = self.package("default")
        self.write_report(io_enabled=True, materials={"ffmpeg": {"sha256": "b" * 64, "test_only": True}})
        self.assertEqual(self.package("reference").read_bytes(), default.read_bytes())
        with tarfile.open(default) as archive:
            name = default.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{name}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["io_abi"], {"major": 1, "minor": 0})
        self.assertEqual(metadata["dependencies"]["OpenObjectAudioIO"], entry)
        entry["backend"] = "unknown"
        manifest.write_text(json.dumps(dependencies))
        self.write_report(io_enabled=True)
        with self.assertRaisesRegex(build_sdk.BuildError, "backend receipt"):
            self.package("unknown")

    def test_adm_zlib_material_requires_its_receipt_without_sofa(self):
        self.sdk = self.sdk.rename(self.install / "full-release")
        self.write_report(features=["adm_read"], materials={"zlib": {"sha256": "a" * 64}})
        with self.assertRaisesRegex(build_sdk.BuildError, "zlib"):
            self.package("missing-receipt")

    def test_sofa_cli_uses_the_shared_zlib_and_the_recorded_licenses(self):
        self.sdk = self.sdk.rename(self.install / "full-release")
        share = self.sdk / "share/OpenObjectAudio"
        cli = share / "cli-licenses"
        manifest = share / "licenses/manifest.json"
        dependencies = json.loads(manifest.read_text())
        materials = {}
        for component, name in (("zlib", "zlib"), ("libmysofa", "mysofa")):
            directory = cli / component
            directory.mkdir(parents=True)
            license_text = f"{component} license".encode()
            (directory / "LICENSE").write_bytes(license_text)
            archive = hashlib.sha256(component.encode()).hexdigest()
            materials[component] = {"sha256": archive}
            receipt = {"archive_sha256": archive, "sha256": {
                f"share/licenses/{component}/LICENSE": hashlib.sha256(license_text).hexdigest(),
                f"lib/lib{name}.a": "1" * 64}}
            (directory / f"ooa-{name}.json").write_text(json.dumps(receipt))
            if component == "zlib":
                dependencies["zlib"] = receipt
                (share / "licenses/zlib").mkdir()
                (share / "licenses/zlib/LICENSE").write_bytes(license_text)
        manifest.write_text(json.dumps(dependencies))
        (self.sdk / "include/ooa/ooa.h").write_text("#define OOA_ABI_MAJOR 1u\n#define OOA_ABI_MINOR 134u\n")
        (self.sdk / "bin").mkdir()
        (self.sdk / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")).write_bytes(b"cli")

        def bundle(inputs=materials):
            self.write_report(features=["truehd_binaural"], materials=inputs)
            return self.package("sofa")

        bundle()
        with self.assertRaisesRegex(build_sdk.BuildError, "libmysofa"):
            bundle({**materials, "libmysofa": {"sha256": "b" * 64}})
        with self.assertRaisesRegex(build_sdk.BuildError, "libmysofa"):
            bundle({"zlib": materials["zlib"]})
        for license_path in (cli / "libmysofa/LICENSE", cli / "zlib/LICENSE", share / "licenses/zlib/LICENSE"):
            original = license_path.read_bytes()
            license_path.write_bytes(b"license from a different release")
            with self.subTest(license=license_path), self.assertRaisesRegex(build_sdk.BuildError, "license"):
                bundle()
            license_path.write_bytes(original)
        dependencies["zlib"]["sha256"]["lib/libzlib.a"] = "2" * 64
        manifest.write_text(json.dumps(dependencies))
        with self.assertRaisesRegex(build_sdk.BuildError, "zlib"):
            bundle()

    def test_package_checks_file_library_separately_from_core_capabilities(self):
        (self.sdk / "include/ooa/io.h").write_text("#define OOA_IO_ABI_MAJOR 1u\n#define OOA_IO_ABI_MINOR 0u\n")
        notices = self.sdk / "share/OpenObjectAudio/licenses"
        (notices / "ffmpeg").mkdir()
        (notices / "ffmpeg/COPYING.LGPLv2.1").write_text("LGPL")
        backend = {"archive_sha256": "b" * 64, "source_patches": [], "sha256": {"libavformat.a": "d" * 64}}
        cli = notices.parent / "cli-licenses/ffmpeg.json"
        cli.parent.mkdir()
        cli.write_text(json.dumps(backend))
        library = self.sdk / "lib/libooa_io.so.0.2.0"
        library.write_bytes(b"\x7fELF file library\0bytes")
        manifest = notices / "manifest.json"
        dependencies = json.loads(manifest.read_text())
        dependencies["OpenObjectAudio"]["sha256"] = build_sdk.digest_file(self.sdk / "lib/libooa.so.0.2.0")
        dependencies["OpenObjectAudioIO"] = {"file": library.name, "sha256": build_sdk.digest_file(library),
                                            "FFmpeg": backend}
        manifest.write_text(json.dumps(dependencies))
        report = {"io_enabled": True, "materials": {"ffmpeg": {"sha256": backend["archive_sha256"]}}}
        self.write_report(**report)
        backend["source_patches"] = ["legacy.patch"]
        manifest.write_text(json.dumps(dependencies))
        cli.write_text(json.dumps(backend))
        self.write_report(**report)
        with self.assertRaisesRegex(build_sdk.BuildError, "unmodified FFmpeg"):
            self.package("legacy-io")
        backend["source_patches"] = []
        manifest.write_text(json.dumps(dependencies))
        cli.write_text(json.dumps(backend))
        self.write_report(**report)
        package = self.package("with-io")
        with tarfile.open(package) as archive:
            name = package.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{name}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["abi"], {"major": 1, "minor": 5})
        self.assertEqual(metadata["io_abi"], {"major": 1, "minor": 0})
        self.assertEqual(metadata["features"], [])
        cli.write_text(json.dumps({**backend, "sha256": {"libavformat.a": "e" * 64}}))
        self.write_report(**report)
        with self.assertRaisesRegex(build_sdk.BuildError, "different FFmpeg builds"):
            self.package("mixed")
        cli.unlink()
        (self.sdk / "bin").mkdir()
        (self.sdk / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")).write_bytes(b"cli")
        self.write_report(**report)
        with self.assertRaisesRegex(build_sdk.BuildError, "missing CLI FFmpeg receipt"):
            self.package("missing-receipt")
        cli.write_text(json.dumps(backend))
        library.rename(self.sdk / library.name)
        self.write_report(**report)
        with self.assertRaisesRegex(build_sdk.BuildError, "next to libooa"):
            self.package("misplaced")

    def test_python_file_library_must_resolve_to_the_recorded_binary(self):
        library = self.sdk / "lib/libooa_io.so.0.2.0"
        library.write_bytes(b"current")
        alias = library.with_name("libooa_io.so")
        report = {"io_library_path": str(alias), "io_abi": [1, 0]}
        expected = build_sdk.digest_file(library)
        alias.write_bytes(b"older build with the same ABI")
        with self.assertRaisesRegex(build_sdk.BuildError, "differs from"):
            sdk_package.check_library(report, "Python libooa_io", self.sdk.resolve(),
                                      build_sdk.tree_listing(self.sdk)["files"], expected, path_key="io_library_path")
        alias.unlink()
        if os.name == "nt":
            shutil.copy(library, alias)
        else:
            alias.symlink_to(library.name)
        sdk_package.check_library(report, "Python libooa_io", self.sdk.resolve(),
                                  build_sdk.tree_listing(self.sdk)["files"], expected, path_key="io_library_path")

    def test_package_preserves_features_tested_by_the_sdk_builder(self):
        (self.sdk / "include/ooa/ooa.h").write_text("#define OOA_ABI_MAJOR 1u\n#define OOA_ABI_MINOR 7u\n")
        self.write_report(features=["truehd_decode"])
        with mock.patch.dict(build_sdk.CONFIG_FEATURES, {"core": ("truehd_decode", "truehd_render")}):
            package = self.package("newer-tool")
        with tarfile.open(package) as archive:
            name = package.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{name}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["features"], ["truehd_decode"])

    def test_native_table_package_matches_measurement_and_standards(self):
        manifest = self.sdk / "share/OpenObjectAudio/licenses/manifest.json"
        dependencies = json.loads(manifest.read_text())
        dependencies["eac3-aht"] = {"pdf_sha256": "a" * 64}
        dependencies["dts-core"] = {"pdf_sha256": "b" * 64, "vq": {"sha256": "c" * 64}}
        manifest.write_text(json.dumps(dependencies))
        materials = {name: {"sha256": key * 64} for name, key in
                     (("etsi-eac3-aht", "a"), ("etsi-dts", "b"), ("dts-vq", "c"))}
        self.write_report(materials=materials)
        self.package("native")
        for name in materials:
            with self.subTest(material=name), self.assertRaisesRegex(build_sdk.BuildError, name):
                self.write_report(materials={**materials, name: {"sha256": "e" * 64}})
                self.package("mismatch")

    def test_ace_sdk_matches_installed_receipts_and_materials(self):
        materials = {"etsi-dts-ace": "a" * 64, "kissfft": "b" * 64}
        metadata = {"abi": {"major": 1, "minor": 22}, "materials": materials,
                    "dependencies": {}, "licenses": []}
        # 1.22 used these two materials only for the optional stream tools.
        self.assertIsNone(sdk_package.ace_enabled(metadata))
        metadata["abi"]["minor"] = 23
        self.assertFalse(sdk_package.ace_enabled({**metadata, "materials": {}}))
        with self.assertRaises(build_sdk.BuildError):
            sdk_package.ace_enabled(metadata)
        table = {"pdf_sha256": materials["etsi-dts-ace"]}
        fft = {"archive_sha256": materials["kissfft"]}
        for key in ("kissfft", "qmf-kissfft"):
            with self.subTest(key=key):
                metadata["dependencies"] = {"dts-ace": table, key: fft}
                metadata["licenses"] = [f"share/OpenObjectAudio/licenses/{key}/{name}"
                                        for name in ("BSD-3-Clause", "COPYING")]
                self.assertTrue(sdk_package.ace_enabled(metadata))
                with self.assertRaises(build_sdk.BuildError):
                    sdk_package.ace_enabled({**metadata, "licenses": metadata["licenses"][:1]})
        for name in materials:
            with self.assertRaises(build_sdk.BuildError):
                sdk_package.ace_enabled({**metadata, "materials": {**materials, name: "c" * 64}})
        metadata["dependencies"]["kissfft"] = fft
        with self.assertRaises(build_sdk.BuildError):
            sdk_package.ace_enabled(metadata)

    def aac_notices(self, *, iamf):
        shutil.copyfile(SOURCE_ROOT / "include/ooa/ooa.h", self.sdk / "include/ooa/ooa.h")
        notices = self.sdk / "share/OpenObjectAudio/licenses"
        manifest = notices / "manifest.json"
        dependencies = json.loads(manifest.read_text())
        digest = "b" * 64
        dependencies["kissfft"] = {"archive_sha256": digest}
        (notices / "kissfft").mkdir()
        for name in ("COPYING", "BSD-3-Clause"):
            (notices / "kissfft" / name).write_text("license")
        tables = {"MPEGH_AAC": "mpegh-aac"}
        if iamf:
            dependencies["iamf"] = {"codecs": ["ipcm", "mp4a"], "aac_backend": "ooa"}
            tables["AAC_LC"] = "aac-lc"
        for component, directory in tables.items():
            source = SOURCE_ROOT / "third_party" / directory
            target = notices / directory
            target.mkdir()
            for name in ("pinned.json", "LICENSE", "NOTICE", "README.md"):
                shutil.copyfile(source / name, target / name)
            dependencies[component] = json.loads((target / "pinned.json").read_text())
        return manifest, dependencies, digest

    def test_native_iamf_aac_package_uses_both_tables_with_or_without_mpegh_fd(self):
        manifest, dependencies, digest = self.aac_notices(iamf=True)
        features = ["iamf_decode", "oar_render"]

        def package(receipts=dependencies, enabled=features):
            manifest.write_text(json.dumps(receipts))
            self.write_report(features=enabled, materials={"kissfft": {"sha256": digest}})
            return self.package("iamf")

        candidate = package()
        with tarfile.open(candidate) as archive:
            root = candidate.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{root}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["dependencies"], dependencies)
        self.assertEqual(metadata["features"], features)
        self.assertEqual(metadata["materials"], {"kissfft": digest})
        package(enabled=[*features, *build_sdk.MPEGH_FD_FEATURES])
        for key in ("kissfft", "AAC_LC", "MPEGH_AAC"):
            with self.subTest(missing=key), self.assertRaises(build_sdk.BuildError):
                package({k: v for k, v in dependencies.items() if k != key})
        with self.assertRaisesRegex(build_sdk.BuildError, "AAC_LC table receipt"):
            package({**dependencies, "AAC_LC": dependencies["MPEGH_AAC"]})
        notices = manifest.parent
        for directory in ("aac-lc", "mpegh-aac", "kissfft"):
            for path in sorted((notices / directory).iterdir()):
                original = path.read_bytes()
                path.unlink()
                with self.subTest(missing=path), self.assertRaises(build_sdk.BuildError):
                    package()
                path.write_bytes(original)
        # Model an archive with consistent checksums but a notice that differs from the installed pin.
        (notices / "aac-lc/NOTICE").write_text("different notice")
        with self.assertRaisesRegex(build_sdk.BuildError, "AAC_LC NOTICE"):
            package()
        with mock.patch.object(sdk_package, "check_table_pin"):
            archive = package()
        with self.assertRaisesRegex(build_sdk.BuildError, "AAC_LC NOTICE"):
            self.verify(archive, "verify-iamf")

    def test_iamf_without_native_aac_needs_no_spectral_tables(self):
        manifest = self.sdk / "share/OpenObjectAudio/licenses/manifest.json"
        dependencies = json.loads(manifest.read_text())
        features = ["iamf_decode", "oar_render"]
        dependencies["iamf"] = {"codecs": ["ipcm", "Opus", "fLaC"]}
        manifest.write_text(json.dumps(dependencies))
        self.write_report(features=features)
        self.package("iamf")
        dependencies["iamf"]["codecs"].append("mp4a")
        dependencies["FFmpeg"] = {"archive_sha256": "f" * 64, "source_patches": []}
        manifest.write_text(json.dumps(dependencies))
        self.write_report(features=features, materials={"ffmpeg": {"sha256": "f" * 64}})
        self.package("legacy-iamf")

    def test_native_mpegh_fd_package_binds_the_spectral_tables_and_notices(self):
        manifest, dependencies, digest = self.aac_notices(iamf=False)
        source = SOURCE_ROOT / "third_party/mpegh-aac"
        tables = manifest.parent / "mpegh-aac"
        files = ("pinned.json", "LICENSE", "NOTICE", "README.md")
        pin = dependencies["MPEGH_AAC"]
        features = list(build_sdk.MPEGH_FD_FEATURES)

        def package(receipts=dependencies, enabled=features):
            manifest.write_text(json.dumps(receipts))
            self.write_report(features=enabled, materials={"kissfft": {"sha256": digest}})
            return self.package("native")

        candidate = package()
        with tarfile.open(candidate) as archive:
            root = candidate.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{root}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["dependencies"], dependencies)
        self.assertEqual(metadata["materials"], {"kissfft": digest})
        self.assertEqual(metadata["features"], features)
        with self.assertRaises(build_sdk.BuildError):
            package(enabled=[])
        # Local FDP coefficient tables are refused like the local HOA tables.
        with self.assertRaisesRegex(build_sdk.BuildError, "mpegh_fd_fdp uses local-only tables"):
            package(enabled=[*features, "mpegh_fd_fdp"])
        for key in ("MPEGH_AAC", "kissfft"):
            with self.subTest(missing=key), self.assertRaises(build_sdk.BuildError):
                package({k: v for k, v in dependencies.items() if k != key})
        with self.assertRaises(build_sdk.BuildError):
            package({**dependencies, "MPEGH_AAC": {**pin, "header_sha256": "c" * 64}})
        for name in files:
            path = tables / name
            path.unlink()
            with self.subTest(missing=name), self.assertRaises(build_sdk.BuildError):
                package()
            if name in ("LICENSE", "NOTICE"):
                path.write_bytes(b"other license")
                with self.subTest(changed=name), self.assertRaises(build_sdk.BuildError):
                    package()
            shutil.copyfile(source / name, path)

    def test_mpegh_bed_downmix_tracks_the_installed_abi_and_reader(self):
        manifest, dependencies, digest = self.aac_notices(iamf=False)
        manifest.write_text(json.dumps(dependencies))
        downmix = "mpegh_fd_bed_downmix"
        previous = [name for name, minor in build_sdk.MPEGH_FD_MIN_MINOR.items() if minor < 108]
        current = [*previous, downmix]

        def package(minor, features):
            (self.sdk / "include/ooa/ooa.h").write_text(f"#define OOA_ABI_MAJOR 1u\n#define OOA_ABI_MINOR {minor}u\n")
            self.write_report(features=features, materials={"kissfft": {"sha256": digest}})
            return self.package("native")

        package(107, previous)
        package(108, current)
        for minor, features in ((107, current), (108, previous), (108, [downmix])):
            with self.subTest(minor=minor, features=features), self.assertRaisesRegex(build_sdk.BuildError, downmix):
                package(minor, features)
        # The verifier must catch a consistent archive made by a stale packager.
        with mock.patch.object(sdk_package, "check_mpegh_fd"):
            stale = package(108, previous)
        with self.assertRaisesRegex(build_sdk.BuildError, downmix):
            self.verify(stale, "verify-missing-downmix")

    def test_legacy_mpegh_fd_shared_components(self):
        notices = "share/OpenObjectAudio/licenses/"
        metadata = {"abi": {"major": 1, "minor": 63}, "features": ["mpegh_fd"],
                    "materials": {"ffmpeg": "a" * 64, "kissfft": "b" * 64},
                    "dependencies": {"FFmpeg": {"archive_sha256": "a" * 64},
                                     "qmf-kissfft": {"archive_sha256": "b" * 64}},
                    "licenses": [notices + name for name in ("qmf-kissfft/COPYING", "qmf-kissfft/BSD-3-Clause",
                                                             "ffmpeg/ooa-mpegh-aac.json", "ffmpeg/MPEGH.md",
                                                             "ffmpeg/COPYING.LGPLv2.1")]}
        sdk_package.check_mpegh_fd(self.sdk, metadata)
        abi64 = {"major": 1, "minor": 64}
        history = ["mpegh_fd", "mpegh_fd_dependent"]
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi64, "features": history})
        abi65 = {"major": 1, "minor": 65}
        short = [*history, "mpegh_fd_short"]
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi65, "features": short})
        abi66 = {"major": 1, "minor": 66}
        tns = [*short, "mpegh_fd_kbd", "mpegh_fd_tns"]
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi66, "features": tns})
        abi68 = {"major": 1, "minor": 68}
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi68, "features": tns})
        abi69 = {"major": 1, "minor": 69}
        separate = [*tns, "mpegh_fd_separate"]
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi69, "features": separate})
        sdk_package.check_mpegh_fd(self.sdk, {"abi": abi69, "features": [], "dependencies": {}})
        abi70 = {"major": 1, "minor": 70}
        bed = [*separate, "mpegh_fd_bed"]
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi70, "features": bed})
        sdk_package.check_mpegh_fd(self.sdk, {"abi": abi70, "features": [], "dependencies": {}})
        abi71 = {"major": 1, "minor": 71}
        objects = [*bed, "mpegh_fd_objects"]
        abi74 = {"major": 1, "minor": 74}
        spread = [*objects, "mpegh_fd_spread"]
        abi76 = {"major": 1, "minor": 76}
        fields = [*spread, "mpegh_fd_hoa", "mpegh_fd_element_lengths"]
        abi77 = {"major": 1, "minor": 77}
        interactive = [*fields, "mpegh_fd_mae"]
        abi78 = {"major": 1, "minor": 78}
        spatial = [*interactive, "mpegh_fd_mae_position", "mpegh_fd_mae_downmix"]
        abi82 = {"major": 1, "minor": 82}
        higher = [*spatial, "mpegh_fd_hoa_higher"]
        abi83 = {"major": 1, "minor": 83}
        prediction = [*higher, "mpegh_fd_prediction"]
        abi86 = {"major": 1, "minor": 86}
        variable = [*prediction, "mpegh_fd_hoa_variable"]
        abi87 = {"major": 1, "minor": 87}
        vector = [*variable, "mpegh_fd_hoa_vectors"]
        with self.assertRaisesRegex(build_sdk.BuildError, "missing MPEGH_AAC table receipt"):
            sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": {"major": 1, "minor": 101}, "features": vector})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi87, "features": vector})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi86, "features": variable})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi83, "features": prediction})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi82, "features": higher})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi78, "features": spatial})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi77, "features": interactive})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi76, "features": fields})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi74, "features": spread})
        sdk_package.check_mpegh_fd(self.sdk, {**metadata, "abi": abi71, "features": objects})
        sdk_package.check_mpegh_fd(self.sdk, {"abi": abi71, "features": [], "dependencies": {}})
        for changes in ({"abi": abi64}, {"features": history}, {"features": history[1:], "abi": abi64},
                        {"abi": abi65, "features": history}, {"abi": abi64, "features": short},
                        {"abi": abi65, "features": ["mpegh_fd_short"]},
                        {"abi": abi65, "features": tns}, {"abi": abi66, "features": tns[-2:]},
                        {"abi": abi66, "features": [*short, "mpegh_fd_tns"]},
                        {"abi": abi66, "features": [*short, "mpegh_fd_kbd"]},
                        {"abi": abi68, "features": separate}, {"abi": abi69, "features": tns},
                        {"abi": abi69, "features": ["mpegh_fd_separate"]},
                        {"abi": abi69, "features": bed}, {"abi": abi70, "features": separate},
                        {"abi": abi70, "features": ["mpegh_fd_bed"]},
                        {"abi": abi70, "features": objects}, {"abi": abi71, "features": bed},
                        {"abi": abi71, "features": ["mpegh_fd_objects"]},
                        {"abi": abi74, "features": objects}, {"abi": abi71, "features": spread},
                        {"abi": abi86, "features": vector}, {"abi": abi87, "features": variable},
                        {"abi": abi83, "features": variable}, {"abi": abi86, "features": prediction},
                        {"abi": abi82, "features": prediction}, {"abi": abi83, "features": higher},
                        {"abi": abi83, "features": [*prediction, "mpegh_fd_hoa_directions"]},
                        {"abi": {"major": 1, "minor": 89}, "features": [*vector, "mpegh_fd_hoa_huffman"]},
                        {"abi": {"major": 1, "minor": 90}, "features": [*vector, "mpegh_fd_hoa_codebook"]},
                        {"abi": {"major": 1, "minor": 91}, "features": [*vector, "mpegh_fd_hoa_spatial_prediction"]},
                        {"abi": abi87, "features": [*vector, "mpegh_fd_fdp"]},
                        {"abi": abi78, "features": higher}, {"abi": abi82, "features": spatial},
                        {"abi": abi77, "features": spatial}, {"abi": abi78, "features": spatial[:-1]},
                        {"abi": abi78, "features": [*interactive, "mpegh_fd_mae_downmix"]},
                        {"abi": abi76, "features": interactive}, {"abi": abi77, "features": fields},
                        {"abi": abi74, "features": fields}, {"abi": abi76, "features": fields[:-1]},
                        {"abi": abi76, "features": [*spread, "mpegh_fd_element_lengths"]},
                        {"abi": {"major": 1, "minor": 62}},
                        {"materials": {**metadata["materials"], "ffmpeg": "c" * 64}},
                        {"licenses": metadata["licenses"][:-1]}, {"licenses": metadata["licenses"][1:]}):
            with self.subTest(changes=changes), self.assertRaises(build_sdk.BuildError):
                sdk_package.check_mpegh_fd(self.sdk, {**metadata, **changes})

    def ac4_sdk(self, minor):
        (self.sdk / "include/ooa/ooa.h").write_text(f"#define OOA_ABI_MAJOR 1u\n#define OOA_ABI_MINOR {minor}u\n")
        notices = self.sdk / "share/OpenObjectAudio/licenses"
        manifest = notices / "manifest.json"
        dependencies = json.loads(manifest.read_text())
        local = (b"local zip", b"local source", b"local table")
        archive_sha, member_sha, header_sha = (hashlib.sha256(payload).hexdigest() for payload in local)
        dependencies["ac4-asf"] = {"archive_sha256": archive_sha, "member_sha256": member_sha,
                                    "output_sha256": {"ooa_ac4_asf.hpp": header_sha}}
        dependencies["kissfft"] = {"archive_sha256": "d" * 64}
        manifest.write_text(json.dumps(dependencies))
        (notices / "kissfft").mkdir()
        for name in ("COPYING", "BSD-3-Clause"):
            (notices / "kissfft" / name).write_text("license")
        materials = {"etsi-ac4-asf": {"sha256": archive_sha}, "kissfft": {"sha256": "d" * 64}}
        return manifest, dependencies, materials, local

    def test_ac4_package_requires_the_reader_receipt_and_keeps_table_inputs_local(self):
        _, dependencies, materials, local = self.ac4_sdk(61)
        self.write_report(features=["ac4_asf"], materials=materials)
        package = self.package("asf")
        with tarfile.open(package) as archive:
            root = package.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{root}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["features"], ["ac4_asf"])
        self.assertEqual(metadata["dependencies"], dependencies)
        self.assertEqual(metadata["materials"], {k: v["sha256"] for k, v in materials.items()})
        abi62 = {"major": 1, "minor": 62}
        surround = ["ac4_asf", "ac4_asf_multichannel"]
        sdk_package.check_ac4_asf({**metadata, "features": surround, "abi": abi62}, {})
        abi63 = {"major": 1, "minor": 63}
        seven = [*surround, "ac4_asf_seven_channels"]
        sdk_package.check_ac4_asf({**metadata, "features": seven, "abi": abi63}, {})
        abi64 = {"major": 1, "minor": 64}
        objects = [*seven, "ac4_direct_objects", "ac4_oamd"]
        sdk_package.check_ac4_asf({**metadata, "features": objects, "abi": abi64}, {})
        abi65 = {"major": 1, "minor": 65}
        core = [*objects, "ac4_ajoc_core"]
        sdk_package.check_ac4_asf({**metadata, "features": core, "abi": abi65}, {})
        abi68 = {"major": 1, "minor": 68}
        sdk_package.check_ac4_asf({**metadata, "features": core, "abi": abi68}, {})
        abi72 = {"major": 1, "minor": 72}
        sdk_package.check_ac4_asf({**metadata, "features": core, "abi": abi72}, {})
        abi79 = {"major": 1, "minor": 79}
        precise = [*core, "ac4_oamd_precision"]
        sdk_package.check_ac4_asf({**metadata, "features": precise, "abi": abi79}, {})
        abi80 = {"major": 1, "minor": 80}
        zones = [*precise, "ac4_oamd_zones"]
        sdk_package.check_ac4_asf({**metadata, "features": zones, "abi": abi80}, {})
        abi82 = {"major": 1, "minor": 82}
        divergence = [*zones, "ac4_oamd_divergence"]
        sdk_package.check_ac4_asf({**metadata, "features": divergence, "abi": abi82}, {})
        abi83 = {"major": 1, "minor": 83}
        sdk_package.check_ac4_asf({**metadata, "features": divergence, "abi": abi83}, {})
        abi84 = {"major": 1, "minor": 84}
        hfr = [*divergence, "ac4_hfr"]
        sdk_package.check_ac4_asf({**metadata, "features": hfr, "abi": abi84}, {})
        abi85 = {"major": 1, "minor": 85}
        presentation = [*hfr, "ac4_presentation"]
        sdk_package.check_ac4_asf({**metadata, "features": presentation, "abi": abi85}, {})
        abi86 = {"major": 1, "minor": 86}
        playback = [*presentation, "ac4_playback"]
        sdk_package.check_ac4_asf({**metadata, "features": playback, "abi": abi86}, {})
        abi88 = {"major": 1, "minor": 88}
        grouped = [*playback, "ac4_grouped_channels"]
        sdk_package.check_ac4_asf({**metadata, "features": grouped, "abi": abi88}, {})
        abi89 = {"major": 1, "minor": 89}
        embedded = [*grouped, "ac4_embedded"]
        sdk_package.check_ac4_asf({**metadata, "features": embedded, "abi": abi89}, {})
        abi90 = {"major": 1, "minor": 90}
        width = [*embedded, "ac4_oamd_width"]
        sdk_package.check_ac4_asf({**metadata, "features": width, "abi": abi90}, {})
        abi91 = {"major": 1, "minor": 91}
        anchors = [*width, "ac4_oamd_anchors"]
        sdk_package.check_ac4_asf({**metadata, "features": anchors, "abi": abi91}, {})
        abi102 = {"major": 1, "minor": 102}
        lfe = [*anchors, "ac4_direct_lfe"]
        sdk_package.check_ac4_asf({**metadata, "features": lfe, "abi": abi102}, {})
        abi103 = {"major": 1, "minor": 103}
        substreams = [*lfe, "ac4_direct_substreams"]
        sdk_package.check_ac4_asf({**metadata, "features": substreams, "abi": abi103}, {})
        abi108 = {"major": 1, "minor": 108}
        sdk_package.check_ac4_asf({**metadata, "features": substreams, "abi": abi108}, {})
        slots = [*substreams, "ac4_direct_slots"]
        asf_only = {**metadata, "features": slots, "abi": {"major": 1, "minor": 109}}
        sdk_package.check_ac4_asf(asf_only, {})
        with self.assertRaisesRegex(build_sdk.BuildError, "ac4_direct_slots"):
            sdk_package.check_ac4_asf({**asf_only, "features": substreams}, {})
        with self.assertRaisesRegex(build_sdk.BuildError, "ac4_direct_slots"):
            sdk_package.check_ac4_asf({**asf_only, "abi": abi108}, {})
        with self.assertRaisesRegex(build_sdk.BuildError, "ac4_ajoc_slots"):
            sdk_package.check_ac4_asf({**asf_only, "features": [*slots, "ac4_ajoc_slots"]}, {})
        distributed = {**asf_only, "features": [*slots, "ac4_distributed_beds"],
                       "abi": {"major": 1, "minor": 112}}
        sdk_package.check_ac4_asf(distributed, {})
        with self.assertRaisesRegex(build_sdk.BuildError, "ac4_distributed_beds"):
            sdk_package.check_ac4_asf({**distributed, "features": slots}, {})
        for changes in ({"features": []}, {"abi": {"major": 1, "minor": 60}},
                        {"abi": abi102, "features": substreams}, {"abi": abi103, "features": lfe},
                        {"abi": abi91, "features": lfe}, {"abi": abi102, "features": anchors},
                        {"abi": abi90, "features": anchors}, {"abi": abi91, "features": width},
                        {"abi": abi89, "features": width}, {"abi": abi90, "features": embedded},
                        {"abi": abi88, "features": embedded}, {"abi": abi89, "features": grouped},
                        {"abi": abi86, "features": grouped}, {"abi": abi88, "features": playback},
                        {"abi": abi85, "features": playback}, {"abi": abi86, "features": presentation},
                        {"abi": abi84, "features": presentation}, {"abi": abi85, "features": hfr},
                        {"abi": abi83, "features": hfr}, {"abi": abi84, "features": divergence},
                        {"abi": abi83, "features": [*divergence, "ac4_ajoc_group_timing"]},
                        {"abi": abi62}, {"features": surround},
                        {"abi": abi64, "features": objects[:-1]}, {"abi": abi63, "features": objects},
                        {"abi": abi72, "features": precise}, {"abi": abi79, "features": core},
                        {"abi": abi80, "features": divergence}, {"abi": abi82, "features": zones},
                        {"abi": abi79, "features": zones}, {"abi": abi80, "features": precise},
                        {"abi": abi64, "features": [*seven, "ac4_oamd"]},
                        {"abi": abi65, "features": objects}, {"abi": abi64, "features": core},
                        {"abi": abi65, "features": [*core, "ac4_ajoc_objects"]},
                        {"abi": abi68, "features": [*core, "ac4_ajoc_rates"]},
                        {"abi": abi72, "features": [*core, "ac4_ajoc_adaptive"]},
                        {"abi": abi62, "features": seven}, {"abi": abi63, "features": surround},
                        {"features": ["ac4_asf_multichannel"], "abi": abi62},
                        {"dependencies": {"kissfft": dependencies["kissfft"]}},
                        {"materials": {**metadata["materials"], "etsi-ac4-asf": "e" * 64}},
                        {"materials": {**metadata["materials"], "kissfft": "e" * 64}},
                        {"licenses": []}):
            with self.subTest(changes=changes), self.assertRaises(build_sdk.BuildError):
                sdk_package.check_ac4_asf({**metadata, **changes}, {})
        for payload in local:
            with self.subTest(payload=payload):
                (self.sdk / "renamed").write_bytes(payload)
                self.write_report(features=["ac4_asf"], materials=materials)
                with self.assertRaisesRegex(build_sdk.BuildError, "AC-4 ASF build material in SDK"):
                    self.package("leaked")

    def ajoc_sdk(self, minor):
        manifest, dependencies, materials, asf_files = self.ac4_sdk(minor)
        local = (b"second zip", b"second source", b"ajoc table")
        archive_sha, member_sha, header_sha = (hashlib.sha256(payload).hexdigest() for payload in local)
        materials["etsi-isf"] = {"sha256": archive_sha}
        receipt = {"part1": {k: dependencies["ac4-asf"][k] for k in ("archive_sha256", "member_sha256")},
                   "part2": {"archive_sha256": archive_sha, "member_sha256": member_sha},
                   "output_sha256": {"ooa_ac4_ajoc.hpp": header_sha}}
        dependencies["ac4-ajoc"] = receipt
        features = ["ac4_asf", "ac4_asf_multichannel", "ac4_asf_seven_channels", "ac4_direct_objects",
                    "ac4_oamd", "ac4_ajoc_core", "ac4_ajoc_objects"]
        return manifest, dependencies, materials, features, (*asf_files, *local)

    def test_ajoc_package_verifies_shared_sources_and_keeps_both_attachments_local(self):
        manifest, dependencies, materials, features, local = self.ajoc_sdk(65)
        receipt = dependencies["ac4-ajoc"]
        manifest.write_text(json.dumps(dependencies))
        self.write_report(features=features, materials=materials)
        package = self.package("ajoc")
        with tarfile.open(package) as archive:
            root = package.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{root}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["dependencies"]["ac4-ajoc"], receipt)
        self.assertEqual(metadata["features"], features)
        shared = {**dependencies, "isf": receipt["part2"]}
        sdk_package.check_ac4_asf({**metadata, "dependencies": shared}, {})
        for part in ("part1", "part2"):
            for field in ("archive_sha256", "member_sha256"):
                wrong = {**receipt, part: {**receipt[part], field: "0" * 64}}
                with self.subTest(part=part, field=field), self.assertRaises(build_sdk.BuildError):
                    sdk_package.check_ac4_asf({**metadata, "dependencies": {**shared, "ac4-ajoc": wrong}}, {})
        for changes in ({"features": features[:-1]}, {"features": ["ac4_ajoc_objects"]},
                        {"materials": {k: v for k, v in metadata["materials"].items() if k != "etsi-isf"}}):
            with self.subTest(changes=changes), self.assertRaises(build_sdk.BuildError):
                sdk_package.check_ac4_asf({**metadata, **changes}, {})
        for payload in local:
            with self.subTest(payload=payload):
                (self.sdk / "renamed").write_bytes(payload)
                self.write_report(features=features, materials=materials)
                with self.assertRaisesRegex(build_sdk.BuildError, "AC-4 A-JOC build material in SDK"):
                    self.package("leaked")

    def test_ajoc_wet_package_requires_part1_pdf_receipt_but_keeps_pdf_local(self):
        manifest, dependencies, materials, features, _ = self.ajoc_sdk(66)
        features.append("ac4_ajoc_wet")
        pdf = b"local Part 1 PDF"
        digest = hashlib.sha256(pdf).hexdigest()
        materials["etsi-ac4-ajoc-pdf"] = {"sha256": digest}
        dry = dependencies["ac4-ajoc"]
        dependencies["ac4-ajoc"] = {**dry, "part1_pdf": {"archive_sha256": digest}}
        manifest.write_text(json.dumps(dependencies))
        self.write_report(features=features, materials=materials)
        package = self.package("wet")
        with tarfile.open(package) as archive:
            root = package.name.removesuffix(".tar.gz")
            metadata = json.loads(archive.extractfile(f"{root}/{sdk_package.METADATA}").read())
        self.assertEqual(metadata["materials"]["etsi-ac4-ajoc-pdf"], digest)
        abi67 = {"major": 1, "minor": 67}
        abi68 = {"major": 1, "minor": 68}
        abi71 = {"major": 1, "minor": 71}
        abi72 = {"major": 1, "minor": 72}
        rates = [*features, "ac4_ajoc_rates"]
        adaptive = [*rates, "ac4_ajoc_adaptive"]
        abi73 = {"major": 1, "minor": 73}
        adaptive_core = [*adaptive, "ac4_ajoc_adaptive_core"]
        abi75 = {"major": 1, "minor": 75}
        direct_qmf = [*adaptive_core, "ac4_direct_qmf"]
        abi82 = {"major": 1, "minor": 82}
        divergence = [*direct_qmf, "ac4_oamd_precision", "ac4_oamd_zones", "ac4_oamd_divergence"]
        abi83 = {"major": 1, "minor": 83}
        timing = [*divergence, "ac4_ajoc_group_timing"]
        sdk_package.check_ac4_asf({**metadata, "abi": abi67}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi68, "features": rates}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi71, "features": rates}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi72, "features": adaptive}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi73, "features": adaptive_core}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi75, "features": direct_qmf}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi82, "features": divergence}, {})
        sdk_package.check_ac4_asf({**metadata, "abi": abi83, "features": timing}, {})
        for changes in ({"abi": {"major": 1, "minor": 65}}, {"features": features[:-1]},
                        {"abi": abi82, "features": timing}, {"abi": abi83, "features": divergence},
                        {"abi": abi67, "features": rates}, {"abi": abi68},
                        {"abi": abi73, "features": direct_qmf}, {"abi": abi75, "features": adaptive_core},
                        {"abi": abi72, "features": adaptive_core}, {"abi": abi73, "features": adaptive},
                        {"abi": abi71, "features": adaptive}, {"abi": abi72, "features": rates},
                        {"abi": abi72, "features": [*features, "ac4_ajoc_adaptive"]},
                        {"features": [*features[:-2], "ac4_ajoc_wet"]},
                        {"dependencies": {**dependencies, "ac4-ajoc": dry}},
                        {"materials": {k: v for k, v in metadata["materials"].items() if k != "etsi-ac4-ajoc-pdf"}},
                        {"materials": {**metadata["materials"], "etsi-ac4-ajoc-pdf": "e" * 64}}):
            with self.subTest(changes=changes), self.assertRaises(build_sdk.BuildError):
                sdk_package.check_ac4_asf({**metadata, **changes}, {})
        (self.sdk / "renamed").write_bytes(pdf)
        self.write_report(features=features, materials=materials)
        with self.assertRaisesRegex(build_sdk.BuildError, "AC-4 A-JOC build material in SDK"):
            self.package("leaked")

    def test_ac4_slot_support_follows_the_packaged_abi(self):
        manifest, dependencies, materials, _, _ = self.ajoc_sdk(109)
        materials["etsi-ac4-ajoc-pdf"] = {"sha256": "e" * 64}
        dependencies["ac4-ajoc"]["part1_pdf"] = {"archive_sha256": "e" * 64}
        manifest.write_text(json.dumps(dependencies))
        previous = ["ac4_asf", "ac4_ajoc_objects",
                    *(key for group in (build_sdk.AC4_ASF_EXTENSIONS, build_sdk.AC4_AJOC_EXTENSIONS)
                      for key, minor in group.items() if minor <= 108)]

        def package(minor, features):
            (self.sdk / "include/ooa/ooa.h").write_text(f"#define OOA_ABI_MAJOR 1u\n#define OOA_ABI_MINOR {minor}u\n")
            self.write_report(features=features, materials=materials)
            return self.package("slots")

        for minor, additions in ((109, ["ac4_direct_slots", "ac4_ajoc_slots"]),
                                 (112, ["ac4_distributed_beds"]),
                                 (131, ["ac4_ajoc_substreams"]),
                                 (132, ["ac4_ajoc_main"]),
                                 (133, ["ac4_main_groups"])):
            with self.subTest(minor=minor):
                package(minor - 1, previous)
                with self.assertRaisesRegex(build_sdk.BuildError, additions[-1]):
                    package(minor - 1, [*previous, additions[-1]])
                current = [*previous, *additions]
                package(minor, current)
                with self.assertRaisesRegex(build_sdk.BuildError, additions[-1]):
                    package(minor, current[:-1])
                with mock.patch.object(sdk_package, "check_ac4_asf"):
                    stale = package(minor, current[:-1])
                with self.assertRaisesRegex(build_sdk.BuildError, additions[-1]):
                    self.verify(stale, f"verify-stale-{minor}")
                previous = current

    def test_zip_package_is_reproducible_and_unpacks_to_its_checksums(self):
        (self.sdk / "lib/libooa.so.0").unlink(missing_ok=True)
        self.write_report()
        first, second = self.package("one", form="zip"), self.package("two", form="zip")
        self.assertEqual(first.read_bytes(), second.read_bytes())
        stem = first.name.removesuffix(".zip")
        sdk_package.extract(first, stem, self.base / "unpacked")
        root = self.base / "unpacked" / stem
        listed = dict(reversed(line.split("  ")) for line in (root / sdk_package.CHECKSUMS).read_text().splitlines())
        present = build_sdk.tree_listing(root)["files"]
        self.assertEqual(listed, {path: digest for path, digest in present.items() if path != sdk_package.CHECKSUMS})
        for path, digest in build_sdk.tree_listing(self.sdk)["files"].items():
            self.assertEqual(present[path], digest)
        if os.name != "nt":
            (self.sdk / "lib/libooa.so.0").symlink_to("libooa.so.0.2.0")
            self.write_report()
            with self.assertRaisesRegex(build_sdk.BuildError, "ZIP packages cannot hold"):
                self.package("three", form="zip")

    def test_changed_sdk_or_report_is_refused(self):
        (self.sdk / "lib/libooa.so.0.2.0").write_bytes(b"replaced after the tests ran")
        with self.assertRaisesRegex(build_sdk.BuildError, "changed after it was built"):
            self.package("out")
        self.write_report(status="failed")
        with self.assertRaisesRegex(build_sdk.BuildError, "completed build"):
            self.package("out")
        self.write_report(tests="skipped")
        with self.assertRaisesRegex(build_sdk.BuildError, "tests did not run"):
            self.package("out")
        # A report from before this tool recorded the installed tree.
        self.write_report()
        report = self.build_dir / "core-release/ooa-sdk-build.json"
        report.write_text(json.dumps({k: v for k, v in json.loads(report.read_text()).items() if k != "installed"}))
        with self.assertRaisesRegex(build_sdk.BuildError, "predates packaging"):
            self.package("out")

    def test_uncommitted_source_needs_allow_dirty_and_is_named(self):
        self.revision = {**self.revision, "dirty": True}
        self.write_report()
        with self.assertRaisesRegex(build_sdk.BuildError, "uncommitted"):
            self.package("out")
        self.assertIn("-dirty-core-", self.package("out", allow_dirty=True).name)

    def test_output_inside_build_inputs_is_refused(self):
        with mock.patch.object(build_sdk, "ROOT", self.base / "packager"):
            for output in ("install/packages", "cache/packages", "source/packages", "packager/packages"):
                with self.subTest(output=output), self.assertRaisesRegex(build_sdk.BuildError, "lies in the"):
                    self.package(output)
            (self.sdk / "include/ooa/ooa.h").write_text(f'#include "{self.source.as_posix()}/ooa.h"\n'
                                                      + (self.sdk / "include/ooa/ooa.h").read_text())
            self.write_report()
            with self.assertRaisesRegex(build_sdk.BuildError, r"ooa.h \(source\)"):
                self.package("out")

    @unittest.skipIf(os.name == "nt", "Windows selects executables by extension")
    def test_execute_bit_is_checked_on_disk_and_in_the_archive(self):
        cli = self.sdk / "bin/ooa"
        cli.parent.mkdir()
        cli.write_bytes(b"cli")
        cli.chmod(0o755)
        self.write_report()
        archive = self.package("out")
        cli.chmod(0o644)
        with self.assertRaisesRegex(build_sdk.BuildError, "changed after it was built"):
            self.package("again")
        cli.chmod(0o655)
        with self.assertRaisesRegex(build_sdk.BuildError, "execute bits"):
            self.package("partial")
        original = archive.read_bytes()
        with tarfile.open(fileobj=io.BytesIO(original)) as source, tarfile.open(archive, "w:gz") as target:
            for member in source:
                if member.name.endswith("/bin/ooa"):
                    member.mode = 0o644
                target.addfile(member, source.extractfile(member) if member.isfile() else None)
        Path(f"{archive}.sha256").write_text(f"{build_sdk.digest_file(archive)}  {archive.name}\n")
        with self.assertRaisesRegex(build_sdk.BuildError, "executable permissions"):
            self.verify(archive, "work")

    def test_incomplete_permissions_are_refused_before_extraction(self):
        for name, mode, kind in (("pkg/bin/ooa.exe", 0o100655, tarfile.REGTYPE),
                                 ("pkg/bin/", 0o040644, tarfile.DIRTYPE)):
            tar_path = self.base / "pkg.tar.gz"
            with tarfile.open(tar_path, "w:gz") as archive:
                member = tarfile.TarInfo(name)
                member.type, member.mode = kind, mode & 0o777
                archive.addfile(member)
            zip_path = self.base / "pkg.zip"
            with zipfile.ZipFile(zip_path, "w") as archive:
                info = zipfile.ZipInfo(name)
                info.external_attr = mode << 16
                archive.writestr(info, b"")
            for archive in (tar_path, zip_path):
                with self.subTest(archive=archive, name=name), self.assertRaisesRegex(build_sdk.BuildError, "permissions"):
                    sdk_package.extract(archive, "pkg", self.base / (f"unpacked-{mode}" + archive.suffix))

    def test_repeated_checksum_path_is_ambiguous_even_when_last_digest_matches(self):
        archive = self.package("out")
        original = archive.read_bytes()
        with tarfile.open(fileobj=io.BytesIO(original)) as source, tarfile.open(archive, "w:gz") as target:
            for member in source:
                if member.name.endswith("/" + sdk_package.CHECKSUMS):
                    data = b"0" * 64 + b"  include/ooa/ooa.h\n" + source.extractfile(member).read()
                    member.size = len(data)
                    target.addfile(member, io.BytesIO(data))
                else:
                    target.addfile(member, source.extractfile(member) if member.isfile() else None)
        Path(f"{archive}.sha256").write_text(f"{build_sdk.digest_file(archive)}  {archive.name}\n")
        with self.assertRaisesRegex(build_sdk.BuildError, "duplicate entry"):
            self.verify(archive, "work")

    def test_build_paths_fail_in_text_and_are_recorded_in_binaries(self):
        (self.sdk / "lib/libooa.so.0.2.0").write_bytes(b"\0compiled from " + str(self.cache).encode() + b"/x.c")
        self.write_report()
        archive = self.package("out")
        record = json.loads(archive.with_name(archive.name.removesuffix(".tar.gz") + ".json").read_text())
        self.assertEqual(record["build_paths_in_binaries"], [{"file": "lib/libooa.so.0.2.0", "roots": ["cache"]}])
        config = self.sdk / "lib/cmake/OpenObjectAudio/OpenObjectAudioConfig.cmake"
        config.write_text(f'include("{(self.build_dir / "core-release").as_posix()}/t.cmake")\n')
        self.write_report()
        with self.assertRaisesRegex(build_sdk.BuildError, "OpenObjectAudioConfig.cmake \\(build\\)"):
            self.package("out2")

    def test_verify_rejects_a_changed_archive_or_contents(self):
        archive = self.package("out")
        original = archive.read_bytes()
        archive.write_bytes(original + b"\0")
        with self.assertRaisesRegex(build_sdk.BuildError, "records"):
            self.verify(archive, "work-1")
        # Repacked with one file changed and a matching sidecar: SHA256SUMS catches it.
        stem = archive.name.removesuffix(".tar.gz")
        with tarfile.open(fileobj=io.BytesIO(original)) as source, tarfile.open(archive, "w:gz") as target:
            for member in source.getmembers():
                data = source.extractfile(member).read() if member.isfile() else None
                if member.name == f"{stem}/include/ooa/ooa.h":
                    data += b"/* edited */\n"
                    member.size = len(data)
                target.addfile(member, io.BytesIO(data) if data is not None else None)
        Path(f"{archive}.sha256").write_text(f"{build_sdk.digest_file(archive)}  {archive.name}\n")
        with self.assertRaisesRegex(build_sdk.BuildError, "changed \\['include/ooa/ooa.h'\\]"):
            self.verify(archive, "work-2")

    def test_extraction_refuses_members_that_leave_the_package(self):
        cases = {"escape": ("pkg/../outside", tarfile.REGTYPE, ""), "absolute": ("/pkg/x", tarfile.REGTYPE, ""),
                 "other top": ("other/x", tarfile.REGTYPE, ""),
                 "drive": ("pkg/C:/outside", tarfile.REGTYPE, ""),
                 "drive link": ("pkg/lib/link", tarfile.SYMTYPE, "D:/outside"),
                 "backslash link": ("pkg/lib/link", tarfile.SYMTYPE, r"..\..\outside"),
                 "absolute link": ("pkg/lib/link", tarfile.SYMTYPE, "/etc/passwd"),
                 "escaping link": ("pkg/lib/link", tarfile.SYMTYPE, "../../outside"),
                 "device": ("pkg/dev", tarfile.CHRTYPE, "")}
        for label, (name, kind, link) in cases.items():
            with self.subTest(label):
                path = self.base / f"{label}.tar.gz"
                with tarfile.open(path, "w:gz") as archive:
                    member = tarfile.TarInfo(name)
                    member.type, member.linkname = kind, link
                    archive.addfile(member, io.BytesIO(b""))
                with self.assertRaises(build_sdk.BuildError):
                    sdk_package.extract(path, "pkg", self.base / f"x-{label}")
                self.assertFalse((self.base / "outside").exists())
        path = self.base / "pkg.zip"
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr("pkg/C:/outside", b"")
        with self.assertRaises(build_sdk.BuildError):
            sdk_package.extract(path, "pkg", self.base / "zip")

    @unittest.skipIf(os.name == "nt", "Windows SDKs contain no symbolic links")
    def test_library_link_chain_must_end_at_an_installed_file(self):
        for final in ("libooa.so.0.2.0", "missing", "libooa.so"):
            path = self.base / f"{final}.tar.gz"
            with tarfile.open(path, "w:gz") as archive:
                for alias, link in (("libooa.so", "libooa.so.0"), ("libooa.so.0", final)):
                    member = tarfile.TarInfo(f"pkg/lib/{alias}")
                    member.type, member.linkname = tarfile.SYMTYPE, link
                    archive.addfile(member)
                archive.addfile(tarfile.TarInfo("pkg/lib/libooa.so.0.2.0"))
            destination = self.base / final
            if final == "libooa.so.0.2.0":
                sdk_package.extract(path, "pkg", destination)
                self.assertTrue((destination / "pkg/lib/libooa.so").samefile(destination / "pkg/lib" / final))
            else:
                with self.assertRaises(build_sdk.BuildError):
                    sdk_package.extract(path, "pkg", destination)

    def test_same_library_loaded_from_another_prefix_is_refused(self):
        # The current C host loads a probe built with the frozen 1.7 header.
        # Only the loader's search directory changes between the two executions.
        (self.source / "probe.c").write_text("""
#define OOA_BUILD_SHARED
#include <ooa/ooa.h>
#include <string.h>
static ooa_status OOA_CALL query(const ooa_capability_query* q, ooa_capability_info* out) {
    if (q->feature > OOA_CAP_TRUEHD_BINAURAL || q->required_flags) return OOA_UNSUPPORTED;
    out->library_version = "0.2.0";
    out->supported = q->feature == OOA_CAP_TRUEHD_DECODE;
    return OOA_OK;
}
OOA_PUBLIC ooa_status OOA_CALL ooa_get_api(uint32_t major, uint32_t minor, uint32_t capacity, void* out) {
    ooa_api_v1 api = {.written_size = sizeof(api), .abi_major = OOA_ABI_MAJOR, .abi_minor = OOA_ABI_MINOR,
                      .query_capability = query};
    if (major != OOA_ABI_MAJOR || minor > OOA_ABI_MINOR || capacity < sizeof(api)) return OOA_ABI_MISMATCH;
    memcpy(out, &api, sizeof(api));
    return OOA_OK;
}
""")
        (self.source / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(loader_probe C)
set(CMAKE_C_STANDARD 11)
add_library(ooa SHARED probe.c)
target_include_directories(ooa PRIVATE "${OOA_SOURCE}/tests/abi/1.7")
add_executable(host "${OOA_SOURCE}/examples/c_capabilities.c")
target_include_directories(host PRIVATE "${OOA_SOURCE}/include")
target_link_libraries(host PRIVATE ooa ${CMAKE_DL_LIBS})
target_compile_definitions(host PRIVATE _GNU_SOURCE)
set_target_properties(host PROPERTIES SKIP_BUILD_RPATH ON)
set_target_properties(ooa PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/sdk"
                                  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/sdk")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/paths-$<CONFIG>.txt" CONTENT "$<TARGET_FILE:host>\n$<TARGET_FILE:ooa>")
""")
        build = self.base / "probe build"
        env = sdk_package.clean_environment([])
        for command in (["cmake", "-S", self.source, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                         f"-DOOA_SOURCE={SOURCE_ROOT.as_posix()}"], ["cmake", "--build", build, "--config", "Release"]):
            result = subprocess.run(command, env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        host, library = map(Path, (build / "paths-Release.txt").read_text().splitlines())
        outside = self.base / "old"
        outside.mkdir()
        shutil.copy2(library, outside / library.name)
        variable = {"darwin": "DYLD_LIBRARY_PATH", "win32": "PATH"}.get(sys.platform, "LD_LIBRARY_PATH")
        def load(directory):
            search = os.pathsep.join([str(directory), env[variable]]) if variable in env else str(directory)
            return sdk_package.run_json([str(host)], {**env, variable: search}, "C example", self.base)

        sdk = library.resolve().parent
        local, other = load(sdk), load(outside)
        self.assertEqual(local["library_abi"], [1, 7])
        names = list(local["features"])
        self.assertEqual(local["unrecognized_features"], names[names.index("dts_decode"):])
        self.assertTrue(local["features"]["truehd_decode"])
        self.assertEqual(local["truehd_fourth_rates"], [48000])
        self.assertEqual(local["truehd_speaker_rates"], [])
        self.assertFalse(local["features"]["dts_decode"])
        self.assertFalse(local["features"]["dts_fixed_heights"])
        self.assertFalse(local["features"]["dts_uhd_objects"])
        self.assertFalse(local["features"]["dts_uhd_sync"])
        self.assertFalse(local["features"]["ac4_asf"])
        self.assertFalse(local["features"]["mpegh_fd_bed"])
        self.assertFalse(local["features"]["mpegh_fd_bed_downmix"])
        self.assertFalse(local["features"]["mpegh_fd_objects"])
        self.assertFalse(local["features"]["mpegh_fd_spread"])
        self.assertFalse(local["features"]["mpegh_fd_hoa"])
        self.assertFalse(local["features"]["mpegh_fd_element_lengths"])
        self.assertFalse(local["features"]["mpegh_fd_mae"])
        self.assertFalse(local["features"]["mpegh_fd_mae_position"])
        self.assertFalse(local["features"]["mpegh_fd_mae_downmix"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_higher"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_variable"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_vectors"])
        self.assertFalse(local["features"]["mpegh_fd_prediction"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_directions"])
        self.assertFalse(local["features"]["ac4_ajoc_adaptive"])
        self.assertFalse(local["features"]["ac4_ajoc_adaptive_core"])
        self.assertFalse(local["features"]["ac4_ajoc_slots"])
        self.assertFalse(local["features"]["ac4_direct_slots"])
        self.assertFalse(local["features"]["ac4_distributed_beds"])
        self.assertFalse(local["features"]["ac4_direct_qmf"])
        self.assertFalse(local["features"]["ac4_ajoc_group_timing"])
        self.assertFalse(local["features"]["ac4_oamd_precision"])
        self.assertFalse(local["features"]["ac4_oamd_zones"])
        self.assertFalse(local["features"]["ac4_oamd_divergence"])
        self.assertFalse(local["features"]["ac4_hfr"])
        self.assertFalse(local["features"]["ac4_presentation"])
        self.assertFalse(local["features"]["ac4_playback"])
        self.assertFalse(local["features"]["ac4_grouped_channels"])
        self.assertFalse(local["features"]["ac4_embedded"])
        self.assertFalse(local["features"]["ac4_oamd_width"])
        self.assertFalse(local["features"]["ac4_oamd_anchors"])
        self.assertFalse(local["features"]["ac4_direct_lfe"])
        self.assertFalse(local["features"]["ac4_direct_substreams"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_spatial_prediction"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_huffman"])
        self.assertFalse(local["features"]["mpegh_fd_hoa_codebook"])
        self.assertFalse(local["features"]["mpegh_fd_fdp"])
        self.assertEqual(local["features"], other["features"])
        self.assertEqual(local["library_abi"], other["library_abi"])
        self.assertEqual(local["library_version"], other["library_version"])
        self.assertTrue(Path(other["library_path"]).samefile(outside / library.name))
        files = build_sdk.tree_listing(sdk)["files"]
        sdk_package.check_library(local, "C example", sdk, files, files[library.name])
        with self.assertRaisesRegex(build_sdk.BuildError, "expected a library under"):
            sdk_package.check_library(other, "C example", sdk, files, files[library.name])

    def test_clean_environment_drops_search_variables_and_forbidden_path_entries(self):
        forbidden = self.base / "install"
        variables = {"LD_LIBRARY_PATH": "/x", "CMAKE_PREFIX_PATH": "/y", "PYTHONPATH": "/z", "OOA_LIBRARY": "/w",
                     "LDFLAGS": f"-Wl,-rpath,{forbidden}", "CFLAGS": "-I/old", "CMAKE_TOOLCHAIN_FILE": "/old.cmake",
                     "PATH": os.pathsep.join([str(forbidden / "core-release/bin"), str(self.base / "tools")]),
                     "HOME": str(self.base)}
        with mock.patch.dict(os.environ, variables, clear=True):
            env = sdk_package.clean_environment([forbidden.resolve()])
        self.assertEqual(env, {"PATH": str(self.base / "tools"), "HOME": str(self.base)})


if __name__ == "__main__":
    unittest.main()
