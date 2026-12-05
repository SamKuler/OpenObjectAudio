# SPDX-License-Identifier: Apache-2.0
"""Cache identity and reuse tests for tools/build_sdk.py with scripted components."""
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

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import build_ffmpeg_backend  # noqa: E402
import build_sdk  # noqa: E402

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
        """Git's directory, first on PATH, holds an sh alone; MSYS2's holds sh, make and patch.
        FFmpeg's recipe runs MSYS2's three (build_ffmpeg_backend.msys_tools), and the identity
        records those: updating MSYS2's sh rebuilds, an unchanged selection reuses."""
        def tool(directory, name, version):
            path = directory / f"{name}{build_ffmpeg_backend.EXECUTABLE_SUFFIX}"
            path.write_text(f"#!/bin/sh\necho {name} {version}\n")
            path.chmod(0o755)
        git, msys = self.materials.parent / "git-bin", self.materials.parent / "msys-bin"
        git.mkdir()
        msys.mkdir()
        tool(git, "sh", "git")
        for name in build_ffmpeg_backend.POSIX_TOOLS:
            tool(msys, name, "msys 1")
        path = os.pathsep.join([str(git), str(msys), os.environ["PATH"]])
        selected = build_ffmpeg_backend.msys_tools(path)
        self.assertEqual({Path(p).parent for p in selected.values()}, {msys})

        # The stand-ins are not programs: their versions are not asked for, so
        # Windows never tries to start them (it would show a dialog).
        def machine():
            with mock.patch.dict(os.environ, {"PATH": path}), mock.patch.object(build_sdk, "MSYS_TOOLS", True), \
                    mock.patch.object(build_sdk, "cmake_selection", dict), \
                    mock.patch.object(build_sdk, "tool_output", lambda command: "not run"):
                return build_sdk.toolchain()
        before = machine()
        self.assertEqual(Path(before["tools"]["sh"]["path"]).parent, git.resolve())
        self.assertEqual({Path(before["msys"][name]["path"]).parent for name in build_ffmpeg_backend.POSIX_TOOLS},
                         {msys.resolve()})
        self.cache.machine = before
        first = self.ensure()
        self.cache.machine = machine()
        self.assertTrue(self.ensure()["reused"])
        tool(msys, "sh", "msys 2")
        self.cache.machine = machine()
        updated = self.ensure()
        self.assertFalse(updated["reused"])
        self.assertNotEqual(updated["key"], first["key"])
        self.cache.machine = machine()
        self.assertTrue(self.ensure()["reused"])
        self.assertEqual(self.runs(), 2)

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
        for target, value in (("ROOT", self.repo), ("components", lambda: [component]),
                              ("material_pins", lambda: pins), ("toolchain", lambda: {"tools": {"cc": "fixed"}}),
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
        fixture_writer = f"ooa_{self.c_fixture_format}_c_api_fixture" + (".exe" if os.name == "nt" else "")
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
                self.assertEqual({path: path.read_bytes() for path in files}, self.c_fixture_files)
                self.c_consumer = tree
        elif command[:2] == ["cmake", "--build"]:
            tree = Path(command[2])
            if self.c_fixture_format and tree == self.trees / "full-release":
                config = tree / command[command.index("--config") + 1]
                config.mkdir(exist_ok=True)
                (config / fixture_writer).touch()
            if tree == self.c_consumer:
                (tree / "linked-consumer").touch()
        elif command[:2] == ["cmake", "--install"]:
            library = Path(command[command.index("--prefix") + 1]) / "lib"
            library.mkdir(parents=True)
            (library / "ooa.txt").write_text("sdk")
            package = library / "cmake/OpenObjectAudio"
            package.mkdir(parents=True)
            (package / "OpenObjectAudioConfig.cmake").touch()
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

    def build(self, config="full", cache=None, trees=None, sdks=None, *, skip_tests=False):
        arguments = ["build", "--config", config, "--materials", str(self.materials), "--cache",
                     str(cache or self.cache), "--build", str(trees or self.trees), "--install", str(sdks or self.sdks)]
        if skip_tests:
            arguments.append("--skip-tests")
        with mock.patch("sys.stdout"), mock.patch("sys.stderr"):
            return build_sdk.main(arguments)

    def report(self, config="full"):
        return json.loads((self.trees / f"{config}-release" / "ooa-sdk-build.json").read_text())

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
                self.assertEqual(report["installed_consumers"], ["tests/installed"])
                self.assertEqual((self.sdks / "full-release" / "lib" / "ooa.txt").read_text(), "sdk")
        self.assertEqual(sorted(p.name for p in self.sdks.iterdir()), ["full-release"])

    def test_each_configuration_builds_its_components_and_declares_its_capabilities(self):
        # The read configuration builds libear only as a dependency of adm and
        # configures libooa without it; no renderer is passed on.
        def component(name, cmake, depends=()):
            return build_sdk.Component(name, ["alpha"], ["step.py", "recipe.txt"],
                                       [["{python}", "step.py", "{prefix}", "{alpha}", str(self.base / "runs")]],
                                       cmake=cmake, depends=depends)
        every = [component("kissfft", "OOA_KISSFFT_PREFIX"), component("libear", "OOA_LIBEAR_PREFIX"),
                 component("adm", "OOA_ADM_PREFIX", ["libear"]), component("oar", "OOA_OAR_PREFIX")]
        expected = {"core": ([], "none"), "read": (["kissfft", "libear", "adm"], "decode;joc;adm_read"),
                    "full": (["kissfft", "libear", "adm", "oar"],
                             "decode;joc;scene_render;oamd_render;isf;iamf_decode;oar_render;adm_read")}
        passed = {"core": set(), "read": {"OOA_KISSFFT_PREFIX", "OOA_ADM_PREFIX"},
                  "full": {"OOA_KISSFFT_PREFIX", "OOA_LIBEAR_PREFIX", "OOA_ADM_PREFIX", "OOA_OAR_PREFIX"}}
        with mock.patch.object(build_sdk, "components", lambda: every):
            for config, (names, features) in expected.items():
                with self.subTest(config=config):
                    self.commands.clear()
                    self.assertEqual(self.build(config), 0)
                    self.assertEqual([c["component"] for c in self.report(config)["components"]], names)
                    configure = next(c for c in self.commands if c[:3] == ["cmake", "-S", str(self.repo)])
                    values = dict(arg[2:].split("=", 1) for arg in configure if arg.startswith("-DOOA_"))
                    self.assertEqual({k for k in ("OOA_KISSFFT_PREFIX", "OOA_LIBEAR_PREFIX", "OOA_ADM_PREFIX",
                                                  "OOA_OAR_PREFIX") if values[k]}, passed[config])
                    consumer = next(c for c in self.commands
                                    if c[:3] == ["cmake", "-S", str(self.repo / "tests/installed")])
                    self.assertIn(f"-DOOA_EXPECTED_FEATURES={features}", consumer)

    def assert_c_scratch_cleaned(self):
        self.assertEqual(self.c_ctest_runs, 1)
        self.assertFalse(self.c_consumer.parent.exists())
        self.assertTrue(all(not path.parent.exists() for path in self.c_fixture_files))
        self.assertEqual(sorted(p.name for p in self.sdks.iterdir()), ["full-release"])

    def check_installed_c_consumer_runs_when_build_tests_are_skipped(self, fixture_format):
        self.c_fixture_format = fixture_format
        self.assertEqual(self.build(skip_tests=True), 0)
        self.assertEqual(self.report()["installed_consumers"], ["tests/installed", f"tests/installed_{fixture_format}_c"])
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
        consumer = self.repo / "tests/installed"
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
        self.assertEqual(controls, [42])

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
        write_package(shadow, "0.2.0")
        installed_version = "0.2.0"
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
        self.assertEqual(self.report("core")["installed_consumers"], ["tests/installed"])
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
    def test_every_full_component_material_is_pinned(self):
        pins = build_sdk.material_pins()
        for component in build_sdk.components():
            for material in component.materials:
                self.assertIn(material, pins)
                self.assertRegex(pins[material]["sha256"], "^[0-9a-f]{64}$")
            for path in component.inputs:
                self.assertTrue((build_sdk.ROOT / path).is_file(), path)
        self.assertEqual(json.loads(json.dumps(pins)), pins)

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


if __name__ == "__main__":
    unittest.main()
