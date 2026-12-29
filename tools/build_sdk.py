#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build, test and install the OpenObjectAudio SDK from pinned local materials.

Dependencies are built by the existing tools/build_*.py, tools/extract_*.py and
third_party CMake recipes into a content-addressed cache. Nothing is downloaded:
materials are local archives identified by their pinned SHA-256.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlparse
from xml.etree import ElementTree

from build_libear import cmake_cache

ROOT = Path(__file__).resolve().parents[1]
SCHEMA = 2
SANITIZER_FLAGS = "-fsanitize=address,undefined -fno-omit-frame-pointer"
SANITIZER_LINK_FLAGS = "-fsanitize=address,undefined"
SEAL = "ooa-sdk-component.json"
# Written into a component build directory before anything else, so that prune can tell an
# unfinished build of this tool from other data in a shared cache.
WORK_MARKER = "ooa-sdk-work.json"
TREE_RECORD = "ooa-sdk-tree.json"
# Environment that compilers, linkers, CMake or the Apple toolchain read and that
# changes what a build produces (target platform, generator, flags).
ENV_VARIABLES = ("CC", "CXX", "CPPFLAGS", "CFLAGS", "CXXFLAGS", "LDFLAGS", "AR", "RANLIB",
                 "MACOSX_DEPLOYMENT_TARGET", "SDKROOT", "DEVELOPER_DIR", "CMAKE_OSX_ARCHITECTURES",
                 "CMAKE_TOOLCHAIN_FILE", "CMAKE_GENERATOR", "CMAKE_GENERATOR_INSTANCE",
                 "CMAKE_GENERATOR_PLATFORM", "CMAKE_GENERATOR_TOOLSET",
                 # MSVC's cl and link add options from CL, _CL_, LINK and _LINK_, and find headers
                 # and libraries through INCLUDE, LIB and LIBPATH.
                 "CL", "_CL_", "LINK", "_LINK_", "INCLUDE", "LIB", "LIBPATH")
# The MSVC compiler, linker and librarian the Windows builds call from PATH (CMake when no
# CC/CXX is set, FFmpeg's MSVC toolchain always).
MSVC_TOOLS = ("cl", "link", "lib") if os.name == "nt" else ()
# FFmpeg's recipe on Windows runs sh and make from one MSYS2 directory, which need
# not be the first sh on PATH (Git's).
MSYS_TOOLS = os.name == "nt"
# What CMake selects when a recipe configures: a Visual Studio generator picks its instance
# and toolset by itself, so its compiler need not be the cl on PATH.
CMAKE_PROBE = """cmake_minimum_required(VERSION 3.20)
project(ooa_toolchain_probe C CXX)
set(selected "")
foreach(name IN ITEMS CMAKE_GENERATOR CMAKE_GENERATOR_INSTANCE CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET
        CMAKE_VS_PLATFORM_TOOLSET CMAKE_VS_PLATFORM_TOOLSET_VERSION CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION
        CMAKE_C_COMPILER CMAKE_C_COMPILER_ID CMAKE_C_COMPILER_VERSION
        CMAKE_CXX_COMPILER CMAKE_CXX_COMPILER_ID CMAKE_CXX_COMPILER_VERSION CMAKE_LINKER CMAKE_AR
        CMAKE_OSX_SYSROOT CMAKE_OSX_DEPLOYMENT_TARGET)
    string(APPEND selected "${name}=${${name}}\\n")
endforeach()
file(WRITE "${CMAKE_BINARY_DIR}/ooa-toolchain.txt" "${selected}")
"""
CMAKE_PROGRAMS = ("CMAKE_C_COMPILER", "CMAKE_CXX_COMPILER", "CMAKE_LINKER", "CMAKE_AR")
PREFIX_VARIABLES = ("OOA_KISSFFT_PREFIX", "OOA_LIBEAR_PREFIX", "OOA_ETSI_TABLES_DIR",
                    "OOA_EAC3_AHT_TABLES_DIR", "OOA_DTS_CORE_TABLES_DIR", "OOA_DTS_ACE_TABLES_DIR", "OOA_ETSI_ISF_TABLES_DIR",
                    "OOA_AC4_ASF_TABLES_DIR", "OOA_AC4_AJOC_TABLES_DIR",
                    "OOA_CLI_BOOST_PREFIX", "OOA_ADM_PREFIX", "OOA_BW64_PREFIX", "OOA_ZLIB_PREFIX",
                    "OOA_OAR_PREFIX", "OOA_IAMF_PREFIX", "OOA_MYSOFA_PREFIX", "OOA_OPUS_REFERENCE_PREFIX")


class BuildError(RuntimeError):
    pass


# Materials generated locally rather than downloaded, by the file name their documentation
# gives. Downloads are expected under the last path segment of their URL.
MATERIAL_FILES = {"dts-vq": "core-vq.bin"}


# Each configuration's components (None: all), and the capabilities its libooa
# must report. All include native TrueHD decoding and DTS-UHD XLL objects.
# Both read configurations add ADM/BW64 and build libear only for the Boost
# headers the ADM recipe uses. The read configuration also adds E-AC-3/JOC and DTS.
CONFIG_COMPONENTS = {
    "core": (),
    "read": ("kissfft", "cli-boost", "adm", "bw64", "zlib", "etsi-joc-tables"),
    "adm-read": ("adm", "bw64", "zlib"),
    "full": None,
}
# The same backend enables all of these. Older packages declare only the
# features introduced by their installed ABI.
MPEGH_FD_MIN_MINOR = {
    "mpegh_fd": 63,
    "mpegh_fd_dependent": 64,
    "mpegh_fd_short": 65,
    "mpegh_fd_kbd": 66,
    "mpegh_fd_tns": 66,
    "mpegh_fd_separate": 69,
    "mpegh_fd_bed": 70,
    "mpegh_fd_objects": 71,
    "mpegh_fd_spread": 74,
    "mpegh_fd_hoa": 76,
    "mpegh_fd_element_lengths": 76,
    "mpegh_fd_mae": 77,
    "mpegh_fd_mae_position": 78,
    "mpegh_fd_mae_downmix": 78,
    "mpegh_fd_hoa_higher": 82,
    "mpegh_fd_prediction": 83,
    "mpegh_fd_hoa_variable": 86,
    "mpegh_fd_hoa_vectors": 87,
    "mpegh_fd_bed_downmix": 108,
}
MPEGH_FD_FEATURES = tuple(MPEGH_FD_MIN_MINOR)
AC4_ASF_EXTENSIONS = {
    "ac4_asf_multichannel": 62,
    "ac4_asf_seven_channels": 63,
    "ac4_direct_objects": 64,
    "ac4_oamd": 64,
    "ac4_ajoc_core": 65,
    "ac4_oamd_precision": 79,
    "ac4_oamd_zones": 80,
    "ac4_oamd_divergence": 82,
    "ac4_hfr": 84,
    "ac4_presentation": 85,
    "ac4_playback": 86,
    "ac4_grouped_channels": 88,
    "ac4_embedded": 89,
    "ac4_oamd_width": 90,
    "ac4_oamd_anchors": 91,
    "ac4_direct_lfe": 102,
    "ac4_direct_substreams": 103,
    "ac4_direct_slots": 109,
    "ac4_distributed_beds": 112,
}
AC4_AJOC_EXTENSIONS = {
    "ac4_ajoc_wet": 66,
    "ac4_ajoc_rates": 68,
    "ac4_ajoc_adaptive": 72,
    "ac4_ajoc_adaptive_core": 73,
    "ac4_direct_qmf": 75,
    "ac4_ajoc_group_timing": 83,
    "ac4_ajoc_slots": 109,
    "ac4_ajoc_substreams": 131,
    "ac4_ajoc_main": 132,
    "ac4_main_groups": 133,
}
CONFIG_FEATURES = {
    "core": ("truehd_decode", "truehd_segments", "dts_uhd_objects", "dts_uhd_sync"),
    "read": ("decode", "joc", "adm_read", "truehd_decode", "truehd_segments", "dts_decode", "dts_fixed_heights", "dts_uhd_objects", "dts_uhd_sync",
             *MPEGH_FD_FEATURES),
    "adm-read": ("adm_read", "truehd_decode", "truehd_segments", "dts_uhd_objects", "dts_uhd_sync"),
    "full": ("decode", "joc", "scene_render", "oamd_render", "isf", "iamf_decode", "oar_render", "adm_read",
             "scene_binaural", "oamd_binaural", "oamd_prepare",
             "truehd_decode", "truehd_segments", "truehd_render", "truehd_isf", "truehd_binaural",
             "dts_decode", "dts_fixed_heights", "dts_uhd_objects", "dts_uhd_sync", *MPEGH_FD_FEATURES),
}


def digest_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as data:
        while chunk := data.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def canonical(value) -> bytes:
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def load_json(relative: str) -> dict:
    return json.loads((ROOT / relative).read_text())


def ffmpeg_pin() -> dict:
    import build_ffmpeg_backend as script
    return {"project": "FFmpeg", "version": script.RELEASE.removeprefix("ffmpeg-"),
            "archive_url": f"https://ffmpeg.org/releases/{script.RELEASE}.tar.xz",
            "archive_sha256": script.ARCHIVE_SHA256, "license": "LGPL-2.1-or-later (selected configuration)"}


def material_pins() -> dict[str, dict]:
    """Every external archive the full SDK consumes, keyed by a short name."""
    libear = load_json("third_party/libear/pinned.json")
    dependencies = libear["dependencies"]
    etsi, isf = load_json("third_party/etsi/pinned.json"), load_json("third_party/etsi/isf-pinned.json")
    adm = load_json("third_party/adm/pinned.json")
    oar, iamf = load_json("third_party/oar/pinned.json"), load_json("third_party/iamf/pinned.json")
    etsi_terms = "ETSI copyright; see third_party/etsi/README.md"
    pins = {
        "kissfft": load_json("third_party/kissfft/pinned.json"),
        "libear": libear,
        "eigen": dependencies["eigen"],
        "xsimd": dependencies["xsimd"],
        "boost": dependencies["boost"],
        "libadm": {"project": "libadm", "version": adm["adm"]["version"], "archive_url": adm["adm"]["url"],
                   "archive_sha256": adm["adm"]["archive_sha256"], "license": "Apache-2.0"},
        "expat": {"project": "Expat", "version": adm["expat"]["version"], "archive_url": adm["expat"]["url"],
                  "archive_sha256": adm["expat"]["archive_sha256"], "license": "MIT"},
        "libbw64": load_json("third_party/bw64/pinned.json"),
        "zlib": load_json("third_party/zlib/pinned.json"),
        "etsi-joc": {"project": etsi["standard"], "archive_url": etsi["source_url"],
                     "archive_sha256": etsi["archive_sha256"], "license": etsi_terms},
        "etsi-isf": {"project": isf["standard"], "archive_url": isf["source_url"],
                     "archive_sha256": isf["archive_sha256"], "license": etsi_terms},
        "oar": oar,
        "abseil": oar["dependencies"]["abseil"],
        "googletest": oar["dependencies"]["googletest"],
        "pffft": oar["dependencies"]["pffft"],
        "libiamf": iamf,
        "opus": iamf["dependencies"]["opus"],
        "flac": iamf["dependencies"]["flac"],
    }
    return {name: material_row(name, pin) for name, pin in pins.items()}


def material_row(name: str, pin: dict) -> dict:
    row = {"name": name, "project": pin.get("project"), "version": pin.get("version"),
           "url": pin["archive_url"], "sha256": pin["archive_sha256"], "license": pin.get("license")}
    if "git_url" in pin:
        # No release archive exists: the material is `git archive` of a commit,
        # limited to the listed paths, as a plain tar with LF line endings.
        row["git"] = {"url": pin["git_url"], "commit": pin["commit"], "prefix": pin["archive_prefix"],
                      "paths": pin["archive_paths"]}
    return row


class Component:
    """A dependency prefix produced by an existing repository script or CMake recipe."""

    def __init__(self, name, materials, inputs, steps, *, variant_sensitive=True, cmake=None, depends=()):
        self.name = name
        self.materials = materials  # Material names in step placeholders.
        self.inputs = inputs  # Repository files whose content affects the result.
        # Argument templates run in order from the repository root. Placeholders:
        # {python}, {prefix}, {work}, {jobs}, material names and {<dependency>_prefix}.
        self.steps = steps
        self.variant_sensitive = variant_sensitive
        self.cmake = cmake  # CMake cache variable that receives the prefix.
        self.depends = tuple(depends)


def cmake_recipe(source: str, *definitions: str) -> list[list[str]]:
    build = "{work}/build"
    return [["cmake", "-S", source, "-B", build, "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_INSTALL_PREFIX={prefix}",
             *definitions],
            ["cmake", "--build", build, "--config", "Release", "--parallel", "{jobs}"],
            ["cmake", "--install", build, "--config", "Release"]]


def components() -> list[Component]:
    py = "{python}"
    release_paths = "third_party/OOAReleasePaths.cmake"
    ear_patches = sorted(load_json("third_party/libear/pinned.json")["patches_sha256"])
    return [
        Component("kissfft", ["kissfft"], ["tools/build_kissfft.py", "third_party/kissfft/pinned.json"],
                  [[py, "tools/build_kissfft.py", "{kissfft}", "{prefix}"]], cmake="OOA_KISSFFT_PREFIX"),
        Component("cli-boost", ["boost"], ["tools/build_cli_boost.py", "third_party/libear/pinned.json"],
                  [[py, "tools/build_cli_boost.py", "--archive", "{boost}", "--output", "{prefix}",
                    "--jobs", "{jobs}", "{boost_sanitizers}"]], cmake="OOA_CLI_BOOST_PREFIX"),
        Component("libear", ["libear", "eigen", "xsimd", "boost"],
                  ["tools/build_libear.py", "third_party/libear/pinned.json", "third_party/libear/NOTICE",
                   *(f"third_party/libear/{patch}" for patch in ear_patches)],
                  [[py, "tools/build_libear.py", "--libear-archive", "{libear}", "--eigen-archive", "{eigen}",
                    "--xsimd-archive", "{xsimd}", "--boost-archive", "{boost}", "--prefix", "{prefix}",
                    "--jobs", "{jobs}"]], cmake="OOA_LIBEAR_PREFIX"),
        # Boost headers and license come from the libear prefix, as the recipe requires.
        Component("adm", ["libadm", "expat"],
                  [release_paths, "third_party/adm/CMakeLists.txt", "third_party/adm/pinned.json",
                   "third_party/adm/libadm-dom-bridge.patch", "third_party/adm/receipt.cmake.in"],
                  cmake_recipe("third_party/adm", "-DADM_ARCHIVE={libadm}", "-DEXPAT_ARCHIVE={expat}",
                               "-DBOOST_PREFIX={libear_prefix}"),
                  cmake="OOA_ADM_PREFIX", depends=["libear"]),
        # Headers, patch receipt and license only: nothing is compiled.
        Component("bw64", ["libbw64"],
                  ["third_party/bw64/CMakeLists.txt", "third_party/bw64/pinned.json",
                   "third_party/bw64/bounded-reader.patch"],
                  [["cmake", "-S", "third_party/bw64", "-B", "{work}/build", "-DOOA_BW64_ARCHIVE={libbw64}",
                    "-DCMAKE_INSTALL_PREFIX={prefix}"],
                   ["cmake", "--install", "{work}/build", "--config", "Release"]],
                  variant_sensitive=False, cmake="OOA_BW64_PREFIX"),
        Component("zlib", ["zlib"],
                  [release_paths, "third_party/zlib/CMakeLists.txt", "third_party/zlib/pinned.json",
                   "third_party/zlib/receipt.cmake.in"],
                  cmake_recipe("third_party/zlib", "-DOOA_ZLIB_ARCHIVE={zlib}"), cmake="OOA_ZLIB_PREFIX"),
        Component("etsi-joc-tables", ["etsi-joc"], ["tools/extract_etsi_tables.py", "third_party/etsi/pinned.json"],
                  [[py, "tools/extract_etsi_tables.py", "{etsi-joc}", "{prefix}"]],
                  variant_sensitive=False, cmake="OOA_ETSI_TABLES_DIR"),
        # OAR with its binaural renderer; Eigen is the same archive as libear's.
        Component("oar", ["oar", "abseil", "googletest", "pffft", "eigen"],
                  [release_paths, "third_party/oar/CMakeLists.txt", "third_party/oar/pinned.json",
                   "third_party/oar/null-vector-reset.patch", "third_party/oar/receipt.cmake.in", "third_party/libear/pinned.json"],
                  cmake_recipe("third_party/oar", "-DOAR_ARCHIVE={oar}", "-DABSEIL_ARCHIVE={abseil}",
                               "-DGOOGLETEST_ARCHIVE={googletest}", "-DPFFFT_ARCHIVE={pffft}",
                               "-DEIGEN_ARCHIVE={eigen}"),
                  cmake="OOA_OAR_PREFIX"),
        # libiamf uses OAR here. The final SDK link supplies the native AAC-LC decoder.
        Component("iamf", ["libiamf", "opus", "flac"],
                  [release_paths, "third_party/iamf/CMakeLists.txt", "third_party/iamf/pinned.json",
                   "third_party/iamf/observer.patch", "third_party/iamf/pending-frames.patch",
                   "third_party/iamf/flac-bounds.patch", "third_party/iamf/scalable-layers.patch",
                   "third_party/iamf/aac-planar.patch", "third_party/iamf/receipt.cmake.in"],
                  cmake_recipe("third_party/iamf", "-DIAMF_ARCHIVE={libiamf}", "-DOPUS_ARCHIVE={opus}",
                               "-DFLAC_ARCHIVE={flac}", "-DOAR_PREFIX={oar_prefix}",
                               "-DOOA_NATIVE_AAC=ON"),
                  cmake="OOA_IAMF_PREFIX", depends=["oar"]),
        Component("etsi-isf-tables", ["etsi-isf"],
                  ["tools/extract_etsi_isf_tables.py", "third_party/etsi/isf-pinned.json"],
                  [[py, "-B", "tools/extract_etsi_isf_tables.py", "{etsi-isf}", "{prefix}"]],
                  variant_sensitive=False, cmake="OOA_ETSI_ISF_TABLES_DIR"),
    ]


def scan_materials(directories: list[Path], pins: dict[str, dict]) -> dict[str, Path]:
    """Identifies archives by content, so local file names do not matter."""
    wanted = {pin["sha256"]: name for name, pin in pins.items()}
    found: dict[str, Path] = {}
    for directory in directories:
        if not directory.is_dir():
            raise BuildError(f"materials directory does not exist: {directory}")
        for path in sorted(directory.iterdir()):
            if not path.is_file():
                continue
            name = wanted.get(digest_file(path))
            if name and name not in found:
                found[name] = path.resolve()
    return found


ARCHIVE_MAGIC = ((b"\x1f\x8b", ".tar.gz"), (b"BZh", ".tar.bz2"), (b"\xfd7zXZ\x00", ".tar.xz"), (b"PK\x03\x04", ".zip"))


def material_file(name: str, pin: dict) -> str | None:
    if name in MATERIAL_FILES:
        return MATERIAL_FILES[name]
    url = urlparse(pin.get("url") or "")
    segment = Path(url.path).name if url.scheme in ("http", "https") else ""
    return segment or None


def mismatched_materials(directories: list[Path], pins: dict[str, dict], names) -> list[dict]:
    """Files that carry a missing material's expected name but other content. Content alone
    still identifies a material; the name only tells a wrong or damaged file from an absent one."""
    found = []
    for name in names:
        expected = material_file(name, pins[name])
        candidates = [directory / expected for directory in directories if expected]
        path = next((path for path in candidates if path.is_file()), None)
        if path:
            found.append({"name": name, "path": str(path.resolve()), "sha256": digest_file(path),
                          "expected_sha256": pins[name]["sha256"]})
    return found


def test_listing(tree: Path, build_type: str, env: dict | None = None) -> list[dict] | None:
    """The tests CTest registered in a tree with their commands, or None when it cannot list them."""
    call = subprocess.run(["ctest", "--test-dir", str(tree), "-C", build_type, "-N", "--show-only=json-v1"],
                          capture_output=True, text=True, env=env)
    if call.returncode:
        return None
    try:
        tests = json.loads(call.stdout)["tests"]
    except (ValueError, KeyError, TypeError):
        return None
    return [{"name": test["name"], "command": [str(part) for part in test.get("command", [])]} for test in tests]


def run_ctest(tree: Path, build_type: str, log, env: dict, listing: list[dict] | None, *,
              record_results: bool, jobs: int | None = None) -> None:
    command = ["ctest", "--test-dir", str(tree), "-C", build_type, "--no-tests=error", "--output-on-failure"]
    if jobs:
        command.extend(["-j", str(jobs)])
    if not record_results or not listing:
        run(command, log, env=env)
        return
    # LastTest.log can mark skipped and disabled tests as passed. Keep the
    # structured outcomes before the temporary consumer build tree goes away.
    with tempfile.TemporaryDirectory(dir=tree) as folder:
        junit = Path(folder) / "results.xml"
        try:
            run([*command, "--output-junit", str(junit)], log, env=env)
            if not junit.is_file():
                raise BuildError(f"missing CTest JUnit report in {tree}, --test-results requires CTest 3.21+")
        finally:
            if junit.is_file():
                record_ctest_results(junit, listing)


def record_ctest_results(junit: Path, listing: list[dict]) -> None:
    try:
        results = {case.attrib["name"]: case for case in ElementTree.parse(junit).iter("testcase")}
    except ElementTree.ParseError as error:
        raise BuildError(f"invalid CTest JUnit report in {junit.parent}: {error}") from error
    for test in listing:
        case = results.get(test["name"])
        if case is None:
            continue
        if case.find("skipped") is not None or case.get("status") in ("notrun", "disabled"):
            test["result"] = "skipped"
        elif case.get("status") == "run" and case.find("failure") is None and case.find("error") is None:
            test["result"] = "passed"
        else:
            test["result"] = "failed"
        skipped = re.search(r"^(?:OK|FAILED) .*?\bskipped=(\d+)", case.findtext("system-out") or "", re.MULTILINE)
        test["skipped"] = int(skipped.group(1)) if skipped else 0


def stage_material(path: Path, name: str, directory: Path) -> Path:
    """Gives an archive a conventional name, since some recipes (CMake FetchContent)
    choose the extractor by file extension. Content alone identified the archive."""
    with path.open("rb") as data:
        head = data.read(262)
    suffix = next((suffix for magic, suffix in ARCHIVE_MAGIC if head.startswith(magic)), "")
    if not suffix and head[257:262] == b"ustar":
        suffix = ".tar"
    directory.mkdir(parents=True, exist_ok=True)
    staged = directory / f"{name}{suffix}"
    try:
        os.link(path, staged)
    except OSError:
        shutil.copyfile(path, staged)
    return staged


def tool_output(command: list[str]) -> str | None:
    try:
        call = subprocess.run(command, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return (call.stdout + call.stderr).strip() if call.returncode == 0 else None


def tool_banner(command: list[str]) -> str | None:
    """The version banner a tool prints when run bare, whatever its exit status: MSVC's
    tools print it (cl to stderr, link and lib to stdout) beside their usage. The first
    line naming a version, else the first line."""
    try:
        call = subprocess.run(command, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return None
    lines = [line.strip() for line in (call.stderr + "\n" + call.stdout).splitlines() if line.strip()]
    return next((line for line in lines if "Version" in line), lines[0] if lines else None)


def cmake_selection() -> dict | None:
    """What CMake selects for a recipe configured as the recipes are (this environment, no
    generator argument): the generator with its instance, platform and toolset (a Visual
    Studio generator picks the instance and toolset by itself), the C and C++ compilers with
    their versions, the linker and the archiver, each program with its digest. None when
    CMake cannot configure a C and C++ project."""
    # The scratch tree goes even when Windows still holds a file in it (Python 3.9 has no
    # TemporaryDirectory(ignore_cleanup_errors=)).
    scratch = Path(tempfile.mkdtemp(prefix="ooa-toolchain-"))
    try:
        source, build = scratch / "source", scratch / "build"
        source.mkdir()
        (source / "CMakeLists.txt").write_text(CMAKE_PROBE)
        try:
            call = subprocess.run(["cmake", "-S", str(source), "-B", str(build)], capture_output=True, text=True,
                                  timeout=600)
        except (OSError, subprocess.TimeoutExpired):
            return None
        record = build / "ooa-toolchain.txt"
        if call.returncode or not record.is_file():
            return None
        selected = dict(line.split("=", 1) for line in record.read_text().splitlines() if "=" in line)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    for name in CMAKE_PROGRAMS:
        program = Path(selected.get(name, ""))
        if selected.get(name) and program.is_file():
            selected[f"{name}_SHA256"] = digest_file(program)
    return selected


def msys_selection() -> dict | None:
    """FFmpeg's Windows tools, including the MSYS2 runtime and the COFF postprocessor."""
    import build_ffmpeg_backend
    tools = build_ffmpeg_backend.msys_tools(os.environ.get("PATH", ""))
    if not tools:
        return None
    if objcopy := shutil.which("llvm-objcopy"):
        tools["llvm-objcopy"] = objcopy
    selected = {name: {"path": os.path.realpath(path), "version": tool_output([path, "--version"]),
                       "sha256": digest_file(Path(path))} for name, path in tools.items()}
    runtime = Path(tools["sh"]).parent / "msys-2.0.dll"
    selected["runtime_sha256"] = digest_file(runtime) if runtime.is_file() else None
    return selected


def toolchain() -> dict:
    """Compilers and build tools any step may invoke, by resolved path and version: the ones
    PATH selects, as the steps find them, and what CMake selects (cmake_selection()).
    MSVC's tools carry their banner and the digest of the executable."""
    names = {"cc", "c++", "gcc", "g++", "clang", "clang++", "cmake", "make", "ninja", "patch", "git", "sh"}
    for variable in ("CC", "CXX"):
        if os.environ.get(variable):
            names.add(os.environ[variable].split()[0])
    tools = {}
    for name in sorted(names | set(MSVC_TOOLS)):
        path = shutil.which(name)
        if not path:
            continue
        resolved = os.path.realpath(path)
        if name in MSVC_TOOLS:
            tools[name] = {"path": resolved, "version": tool_banner([path]), "sha256": digest_file(Path(resolved))}
        else:
            tools[name] = {"path": resolved, "version": tool_output([path, "--version"])}
    machine = {"tools": tools, "cmake": cmake_selection(), "python": sys.version,
               "platform": {"system": platform.system(), "machine": platform.machine(),
                            "libc": list(platform.libc_ver()), "mac": platform.mac_ver()[0]}}
    if platform.system() == "Darwin":
        machine["apple"] = {"developer_dir": tool_output(["xcode-select", "-p"]),
                            "sdk_path": tool_output(["xcrun", "--show-sdk-path"]),
                            "sdk_version": tool_output(["xcrun", "--show-sdk-version"])}
    return machine


def variant_environment(variant: str) -> dict[str, str]:
    env = dict(os.environ)
    if variant == "sanitize":
        for variable, flags in (("CFLAGS", SANITIZER_FLAGS), ("CXXFLAGS", SANITIZER_FLAGS),
                                ("LDFLAGS", SANITIZER_LINK_FLAGS)):
            env[variable] = " ".join(filter(None, [env.get(variable), flags]))
    return env


def selected_environment(env: dict) -> dict:
    selected = {name: env.get(name) for name in ENV_VARIABLES}
    # CMake reads compilers and flags from the toolchain file, so its content counts, not
    # only its path. Files it includes in turn are not followed.
    if env.get("CMAKE_TOOLCHAIN_FILE"):
        path = Path(env["CMAKE_TOOLCHAIN_FILE"]).expanduser()
        selected["CMAKE_TOOLCHAIN_FILE_SHA256"] = digest_file(path) if path.is_file() else None
    return selected


class Cache:
    def __init__(self, root: Path, log, machine: dict):
        self.root = root
        self.log = log
        self.machine = machine

    def identity(self, component: Component, variant: str, materials: dict[str, dict], env: dict,
                 dependencies: dict[str, dict] | None = None) -> dict:
        machine = self.machine
        if MSYS_TOOLS and component.name == "opus-reference":
            machine = {**machine, "msys": msys_selection()}
        return {
            "schema": SCHEMA,
            "component": component.name,
            "variant": variant if component.variant_sensitive else None,
            "materials": {name: materials[name]["sha256"] for name in component.materials},
            "repository_inputs": {path: digest_file(ROOT / path) for path in component.inputs},
            "steps": component.steps,
            "environment": selected_environment(env) if component.variant_sensitive else None,
            "dependencies": {name: (dependencies or {})[name]["key"] for name in component.depends},
            "toolchain": machine,
        }

    @staticmethod
    def key(identity: dict) -> str:
        return hashlib.sha256(canonical(identity)).hexdigest()[:24]

    @staticmethod
    def contents(directory: Path) -> dict[str, str]:
        return {path.relative_to(directory).as_posix(): digest_file(path)
                for path in sorted(directory.rglob("*")) if path.is_file() and not path.is_symlink()}

    def valid(self, directory: Path, identity: dict) -> tuple[bool, str]:
        seal = directory / SEAL
        if not seal.is_file():
            return False, "no completion record"
        try:
            record = json.loads(seal.read_text())
        except (OSError, json.JSONDecodeError):
            return False, "unreadable completion record"
        if record.get("identity") != identity:
            return False, "identity differs"
        if self.contents(directory / "prefix") != record.get("files"):
            return False, "prefix contents differ from the completion record"
        return True, "reused"

    def ensure(self, component: Component, variant: str, archives: dict[str, Path], materials: dict[str, dict],
               jobs: int, dependencies: dict[str, dict] | None = None, *, require_reuse: bool = False) -> dict:
        dependencies = dependencies or {}
        env = variant_environment(variant if component.variant_sensitive else "release")
        identity = self.identity(component, variant, materials, env, dependencies)
        key = self.key(identity)
        home = self.root / component.name
        final = home / key
        ok, reason = self.valid(final, identity)
        if ok:
            self.log(f"{component.name}: reusing {final}")
            return {"component": component.name, "key": key, "prefix": str(final / "prefix"), "reused": True}
        if require_reuse:
            raise BuildError(f"{component.name}: cannot reuse {final} ({reason})")
        if final.exists():
            self.log(f"{component.name}: cached {final} rejected ({reason}); rebuilding")
            shutil.rmtree(final)
        home.mkdir(parents=True, exist_ok=True)
        work = home / f".build-{key}-{secrets.token_hex(4)}"
        work.mkdir()
        (work / WORK_MARKER).write_text(json.dumps({"tool": "build_sdk", "component": component.name, "key": key}))
        prefix = work / "prefix"
        scratch = work / "scratch"
        staged = {name: stage_material(archives[name], name, scratch / "materials") for name in component.materials}
        values = {"python": sys.executable, "prefix": str(prefix), "work": str(scratch), "jobs": str(jobs),
                  "boost_sanitizers": "--sanitizers" if component.variant_sensitive and variant == "sanitize" else None,
                  **{name: str(path) for name, path in staged.items()},
                  **{f"{name}_prefix": dependencies[name]["prefix"] for name in component.depends}}
        commands = [[part.format(**values) if "{" in part else part for part in step
                     if part != "{boost_sanitizers}" or values["boost_sanitizers"]] for step in component.steps]
        log_path = work / "ooa-sdk.log"
        started = time.monotonic()
        self.log(f"{component.name}: building in {work} (log {log_path})")
        with log_path.open("w") as log:
            for command in commands:
                log.write(json.dumps({"command": command}) + "\n")
                log.flush()
                call = subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
                if call.returncode != 0:
                    raise BuildError(f"{component.name} failed with exit {call.returncode}; see {log_path}")
        if not prefix.is_dir():
            raise BuildError(f"{component.name} produced no prefix; see {log_path}")
        shutil.rmtree(scratch, ignore_errors=True)
        record = {"identity": identity, "key": key, "commands": commands,
                  "seconds": round(time.monotonic() - started, 1), "files": self.contents(prefix)}
        (work / SEAL).write_text(json.dumps(record, indent=2) + "\n")
        (work / WORK_MARKER).unlink()
        try:
            work.rename(final)
        except OSError:
            # Another run completed the same identity first; keep the verified one.
            ok, _ = self.valid(final, identity)
            if not ok:
                raise
            shutil.rmtree(work)
        self.log(f"{component.name}: completed in {record['seconds']} s")
        return {"component": component.name, "key": key, "prefix": str(final / "prefix"), "reused": False,
                "seconds": record["seconds"]}


def source_revision() -> dict:
    """The commit the source tree is checked out at, whether it has changes or untracked
    files beside that commit, and the commit's time. Unknown without Git."""
    def git(*arguments: str) -> str | None:
        try:
            call = subprocess.run(["git", "-C", str(ROOT), *arguments], capture_output=True, text=True, timeout=60)
        except (OSError, subprocess.TimeoutExpired):
            return None
        return call.stdout.strip() if call.returncode == 0 else None

    commit = git("rev-parse", "--verify", "HEAD")
    if not commit:
        return {"commit": None, "dirty": None, "commit_time": None}
    status = git("status", "--porcelain", "--untracked-files=normal")
    seconds = git("show", "-s", "--format=%ct", "HEAD")
    return {"commit": commit, "dirty": None if status is None else bool(status),
            "commit_time": int(seconds) if seconds and seconds.isdigit() else None}


def installed_mode(path: Path) -> int:
    """Map an installed file to its archive mode without granting missing execute bits."""
    bits = path.stat().st_mode & 0o111
    if bits not in (0, 0o111):
        raise BuildError(f"inconsistent execute bits on {path}: {bits:03o}")
    return 0o755 if bits else 0o644


def tree_listing(root: Path) -> dict:
    """Seal file contents, the executable bits used by packaging, and link targets."""
    files, links, executables = {}, {}, []
    for path in sorted(root.rglob("*")):
        relative = path.relative_to(root).as_posix()
        if path.is_symlink():
            links[relative] = os.readlink(path)
        elif path.is_file():
            files[relative] = digest_file(path)
            if installed_mode(path) == 0o755:
                executables.append(relative)
    return {"files": files, "symlinks": links, "executables": sorted(executables)}


def platform_summary(machine: dict) -> dict:
    """The target platform and the compilers CMake selected, without local paths."""
    selected = machine.get("cmake") or {}
    host = machine.get("platform") or {"system": platform.system(), "machine": platform.machine(),
                                       "libc": list(platform.libc_ver())}
    summary = {"system": host["system"], "machine": host["machine"]}
    if host["libc"][0]:
        summary["libc"] = "-".join(host["libc"])
    if selected.get("CMAKE_OSX_DEPLOYMENT_TARGET"):
        summary["macos_deployment_target"] = selected["CMAKE_OSX_DEPLOYMENT_TARGET"]
    summary["generator"] = selected.get("CMAKE_GENERATOR")
    summary["compilers"] = {language: f"{selected.get(f'CMAKE_{language}_COMPILER_ID', '')} "
                                      f"{selected.get(f'CMAKE_{language}_COMPILER_VERSION', '')}".strip() or None
                            for language in ("C", "CXX")}
    return summary


def prepare_tree(build_dir: Path, identity: dict, log) -> str:
    """CMake reads compilers and flags only when a tree is first configured, so a
    tree configured for a different identity is removed before reuse."""
    record = build_dir / TREE_RECORD
    if not build_dir.exists():
        return "fresh"
    try:
        previous = json.loads(record.read_text())
    except (OSError, json.JSONDecodeError):
        previous = None
    if previous == identity:
        return "reused"
    if previous is None and not (build_dir / "CMakeCache.txt").exists():
        return "fresh"
    log(f"build tree {build_dir} was configured for another toolchain or environment; reconfiguring")
    shutil.rmtree(build_dir)
    return "reconfigured"


def built_program(build_dir: Path, name: str, build_type: str) -> Path | None:
    """Single-configuration generators place programs in the tree, multi-configuration ones per config."""
    filename = name + (".exe" if os.name == "nt" else "")
    for candidate in (build_dir / filename, build_dir / build_type / filename):
        if candidate.is_file():
            return candidate
    return None


def run(command: list[str], log, **kwargs) -> None:
    log("$ " + " ".join(map(str, command)))
    call = subprocess.run(command, **kwargs)
    if call.returncode != 0:
        raise BuildError(f"command failed with exit {call.returncode}: {' '.join(map(str, command))}")


def recipes(with_dts_core, with_dts_vq=False, with_dts_ace=False, with_ac4_asf=False, with_ac4_ajoc=False,
            with_eac3_aht=False, with_codec_reference=False, with_mysofa=False):
    pins, parts = material_pins(), components()
    if with_mysofa:
        source = "third_party/mysofa/pinned.json"
        pins["libmysofa"] = material_row("libmysofa", load_json(source))
        parts.append(Component("mysofa", ["libmysofa"],
                               [source, "third_party/mysofa/CMakeLists.txt", "third_party/mysofa/receipt.cmake.in",
                                "third_party/zlib/import.cmake", "third_party/OOAReleasePaths.cmake"],
                               cmake_recipe("third_party/mysofa", "-DOOA_MYSOFA_ARCHIVE={libmysofa}",
                                            "-DOOA_ZLIB_PREFIX={zlib_prefix}"),
                               cmake="OOA_MYSOFA_PREFIX", depends=["zlib"]))
    if with_codec_reference:
        # Independent AAC and Opus comparisons for IAMF tests only.
        pins["ffmpeg"] = material_row("ffmpeg", ffmpeg_pin())
        parts.append(Component("opus-reference", ["ffmpeg"], ["tools/build_ffmpeg_backend.py"],
                               [["{python}", "tools/build_ffmpeg_backend.py", "--opus-reference",
                                 "--archive", "{ffmpeg}", "--output", "{prefix}", "--jobs", "{jobs}"]],
                               cmake="OOA_OPUS_REFERENCE_PREFIX"))

    def etsi_material(name, pin, digest="archive_sha256"):
        pins[name] = material_row(name, {
            "project": pin["standard"], "archive_url": pin["source_url"],
            "archive_sha256": pin[digest], "license": pin["notice"]})

    if with_eac3_aht:
        source = "third_party/etsi/eac3-aht-pinned.json"
        etsi_material("etsi-eac3-aht", load_json(source), "pdf_sha256")
        parts.append(Component("etsi-eac3-aht-tables", ["etsi-eac3-aht"],
                               [source, "tools/extract_eac3_aht.py", "tools/extract_etsi_tables.py"],
                               [["{python}", "-B", "tools/extract_eac3_aht.py", "{etsi-eac3-aht}", "{prefix}"]],
                               variant_sensitive=False, cmake="OOA_EAC3_AHT_TABLES_DIR"))
    if with_dts_core:
        source = "third_party/etsi/dts-pinned.json"
        dts = load_json(source)
        etsi_material("etsi-dts", dts, "pdf_sha256")
        inputs = ["etsi-dts"]
        step = ["{python}", "-B", "tools/extract_dts_tables.py", "{etsi-dts}", "{prefix}"]
        if with_dts_vq:
            pins["dts-vq"] = {"name": "dts-vq", "project": dts["vq"]["reference"],
                              "sha256": dts["vq"]["sha256"], "generator": dts["vq"]["method"],
                              "measurement_source": dts["vq_measurement_source"]}
            inputs.append("dts-vq")
            step.extend(["--vq", "{dts-vq}"])
        parts.append(Component("etsi-dts-tables", inputs,
                               [source, "tools/extract_dts_tables.py", "tools/extract_etsi_tables.py",
                                "tools/dts_huffman.py", "tools/extract_dts_lbr.py"],
                               [step],
                               variant_sensitive=False, cmake="OOA_DTS_CORE_TABLES_DIR"))
    if with_dts_ace:
        source = "third_party/etsi/dts-ace-pinned.json"
        etsi_material("etsi-dts-ace", load_json(source), "pdf_sha256")
        parts.append(Component("etsi-dts-ace-tables", ["etsi-dts-ace"],
                               [source, "tools/extract_dts_ace.py", "tools/extract_etsi_tables.py"],
                               [["{python}", "-B", "tools/extract_dts_ace.py", "{etsi-dts-ace}", "{prefix}"]],
                               variant_sensitive=False, cmake="OOA_DTS_ACE_TABLES_DIR"))
    if with_ac4_asf or with_ac4_ajoc:
        source = "third_party/etsi/ac4-asf-pinned.json"
        etsi_material("etsi-ac4-asf", load_json(source))
        asf_inputs = [source, "tools/extract_ac4_asf.py", "tools/extract_etsi_tables.py"]
        parts.append(Component("etsi-ac4-asf-tables", ["etsi-ac4-asf"], asf_inputs,
                               [["{python}", "-B", "tools/extract_ac4_asf.py", "{etsi-ac4-asf}", "{prefix}"]],
                               variant_sensitive=False, cmake="OOA_AC4_ASF_TABLES_DIR"))
        if with_ac4_ajoc:
            ajoc = "third_party/etsi/ac4-ajoc-pinned.json"
            etsi_material("etsi-ac4-ajoc-pdf", load_json(ajoc)["part1_pdf"])
            parts.append(Component("etsi-ac4-ajoc-tables", ["etsi-ac4-asf", "etsi-isf", "etsi-ac4-ajoc-pdf"],
                                   [*asf_inputs, ajoc, "tools/extract_ac4_ajoc.py"],
                                   [["{python}", "-B", "tools/extract_ac4_ajoc.py", "{etsi-ac4-asf}", "{etsi-isf}",
                                     "{prefix}", "--part1-pdf", "{etsi-ac4-ajoc-pdf}"]],
                                   variant_sensitive=False, cmake="OOA_AC4_AJOC_TABLES_DIR"))
    return pins, parts


def select_components(config: str, with_dts_core: bool, with_dts_ace: bool, every: list[Component],
                      with_ac4_asf: bool = False, with_ac4_ajoc: bool = False,
                      native_eac3: bool = False, with_eac3_aht: bool = False, with_mpegh_fd: bool = False,
                      with_iamf: bool = False, with_codec_reference: bool = False):
    """The components whose prefixes a configuration passes to CMake (None: all), and
    those it builds, dependencies included."""
    passed = CONFIG_COMPONENTS[config]
    if passed is None:
        return None, every
    if native_eac3 and config == "core":
        passed = (*passed, "kissfft", "etsi-joc-tables", "libear", "etsi-isf-tables")
    if with_eac3_aht:
        passed = (*passed, "etsi-eac3-aht-tables")
    if with_dts_core:
        passed = (*passed, "etsi-dts-tables")
    if with_iamf:
        passed = (*passed, "oar", "iamf")
    if with_codec_reference:
        passed = (*passed, "opus-reference")
    if (with_iamf or with_mpegh_fd or with_dts_ace or with_ac4_asf or with_ac4_ajoc) and "kissfft" not in passed:
        passed = (*passed, "kissfft")
    if with_dts_ace:
        passed = (*passed, "etsi-dts-ace-tables")
    if with_ac4_asf or with_ac4_ajoc:
        passed = (*passed, "etsi-ac4-asf-tables")
    if with_ac4_ajoc:
        passed = (*passed, "etsi-ac4-ajoc-tables")
    wanted = set(passed)
    wanted |= {d for c in every if c.name in wanted for d in c.depends}
    return passed, [c for c in every if c.name in wanted]


def build(args, build_dir: Path, final: Path, cache_root: Path) -> int:
    report: dict = {}
    try:
        return build_steps(args, build_dir, final, cache_root, report)
    except BuildError as error:
        # Keep what was recorded before the failure, such as the registered tests.
        if report:
            report["status"] = "failed"
            report["error"] = str(error)
            write_report(build_dir, report, lambda message: print(f"[build_sdk] {message}", flush=True))
        raise


def selected_recipes(args):
    """Use the same component selection for materials, prepare and build."""
    pins, every = recipes(args.with_dts_core, args.with_dts_vq, args.with_dts_ace, args.with_ac4_asf,
                          args.with_ac4_ajoc, args.with_eac3_aht, args.with_codec_reference, args.with_mysofa)
    passed, selected = select_components(args.config, args.with_dts_core, args.with_dts_ace, every,
                                         args.with_ac4_asf, args.with_ac4_ajoc, args.native_eac3,
                                         args.with_eac3_aht, args.with_mpegh_fd, args.with_iamf, args.with_codec_reference)
    needed = {material for component in selected for material in component.materials}
    return {name: pin for name, pin in pins.items() if name in needed}, passed, selected


def dependency_options(args, cache_root, report, log, machine, *, require_reuse=False):
    """Resolve the same pinned inputs for an SDK or a packaging build."""
    pins, passed, selected = selected_recipes(args)
    needed = sorted(pins)
    # Only forward archives consumed by this configuration, even in a shared materials directory.
    archives = scan_materials([d.resolve() for d in args.materials], pins) if needed else {}
    missing = [pins[material] for material in needed if material not in archives]
    report["materials"] = {material: {"path": str(archives[material]), "sha256": pins[material]["sha256"]}
                           for material in needed if material in archives}
    if args.with_codec_reference and "ffmpeg" in archives:
        report["materials"]["ffmpeg"]["test_only"] = True
    report["missing_materials"] = missing
    mismatched = mismatched_materials([d.resolve() for d in args.materials], pins,
                                      [pin["name"] for pin in missing])
    report["mismatched_materials"] = mismatched
    report["platform"] = platform_summary(machine)
    if require_reuse and not selected:
        raise BuildError("no dependency prefixes to verify for this configuration")
    cache = Cache(cache_root, log, machine)
    prefixes: dict[str, str] = {}
    built: dict[str, dict] = {}
    report["components"] = []
    blocked = []
    for component in selected:
        absent = [m for m in component.materials if m not in archives]
        absent += [f"component {d}" for d in component.depends if d not in built]
        if absent:
            blocked.append({"component": component.name, "missing": absent})
            log(f"{component.name}: skipped, missing {', '.join(absent)}")
            continue
        result = cache.ensure(component, args.variant, archives, pins, args.jobs, built, require_reuse=require_reuse)
        built[component.name] = result
        report["components"].append(result)
        if passed is None or component.name in passed:
            prefixes[component.cmake] = result["prefix"]
    report["blocked_components"] = blocked
    if blocked:
        # A file with the expected name but other content is reported apart from an absent one.
        report["status"] = "digest_mismatch" if mismatched else "missing_materials"
        wrong = {row["name"]: row for row in mismatched}
        for pin in missing:
            if pin["name"] in wrong:
                row = wrong[pin["name"]]
                print(f"material {pin['name']} digest mismatch: {row['path']} sha256 {row['sha256']}, "
                      f"expected {pin['sha256']}", file=sys.stderr)
                continue
            source = pin.get("url") or f"generate with {pin['generator']}"
            print(f"missing material {pin['name']}: {source} sha256 {pin['sha256']}", file=sys.stderr)
        return (4 if mismatched else 3), []

    io_enabled = args.config in ("read", "full") and not args.without_io
    joc_signal = args.native_eac3 or "joc" in CONFIG_FEATURES[args.config]
    options = ["-DOOA_BUILD_STREAMS=ON",
               f"-DOOA_EAC3_NATIVE={'ON' if args.native_eac3 else 'OFF'}",
               f"-DOOA_BUILD_MPEGH_FD={'ON' if args.with_mpegh_fd else 'OFF'}",
               f"-DOOA_BUILD_IO={'ON' if io_enabled else 'OFF'}",
               # A reused tree may still point to local-only tables or a SOFA test file.
               "-DOOA_MPEGH_HOA_NODES=", "-DOOA_MPEGH_HOA_HUFFMAN=", "-DOOA_MPEGH_HOA_CODEBOOK=", "-DOOA_MPEGH_FDP=",
               "-DOOA_TEST_SOFA=",
               f"-DOOA_BUILD_JOC_SIGNAL={'ON' if joc_signal else 'OFF'}",
               f"-DOOA_ENABLE_SANITIZERS={'ON' if args.variant == 'sanitize' else 'OFF'}"]
    options += [f"-D{variable}={prefixes.get(variable, '')}" for variable in PREFIX_VARIABLES]
    options.append(f"-DOOA_EIGEN_SOURCE_ARCHIVE={archives.get('eigen', '')}")
    options.append(f"-DOOA_ETSI_ISF_ARCHIVE={archives.get('etsi-isf', '')}")
    options.append(f"-DOOA_AC4_ASF_ARCHIVE={archives.get('etsi-ac4-asf', '')}")
    options.append(f"-DOOA_AC4_AJOC_PDF={archives.get('etsi-ac4-ajoc-pdf', '')}")
    return 0, options


def prepare(args):
    """Write a CMake initial cache. Release packagers own the final install layout."""
    def log(message):
        print(f"[build_sdk] {message}", flush=True)

    status, options = dependency_options(args, args.cache.resolve(), {}, log, toolchain(),
                                         require_reuse=args.require_reuse)
    if status:
        return status
    lines = ["# Generated by tools/build_sdk.py prepare"]
    for option in options:
        key, value = option[2:].split("=", 1)
        # Bracket arguments preserve literal spaces, backslashes and CMake variables.
        delimiter = "="
        while "]" + delimiter + "]" in value:
            delimiter += "="
        lines.append(f'set({key} [{delimiter}[{value}]{delimiter}] CACHE STRING "" FORCE)')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0


def build_steps(args, build_dir: Path, final: Path, cache_root: Path, report: dict) -> int:
    report.update({"tool": "build_sdk", "schema": SCHEMA, "config": args.config, "variant": args.variant,
                    "source": str(ROOT), "revision": source_revision(),
                    "paths": {"cache": str(cache_root), "build": str(build_dir), "install": str(final),
                              "materials": [str(d.resolve()) for d in args.materials]}})
    logs: list[str] = []

    def log(message: str) -> None:
        logs.append(message)
        print(f"[build_sdk] {message}", flush=True)

    name = f"{args.config}-{args.variant}"
    install_root = final.parent
    build_type = "Debug" if args.variant == "sanitize" else "Release"
    features = list(CONFIG_FEATURES[args.config])
    if args.with_dts_vq and "dts_decode" not in features:
        features.extend(("dts_decode", "dts_fixed_heights"))
    if args.native_eac3 and args.config == "core":
        features.extend(("decode", "joc", "scene_render", "oamd_render", "oamd_prepare", "isf",
                         "truehd_render", "truehd_isf"))
    if args.with_iamf and "iamf_decode" not in features:
        features.extend(("iamf_decode", "oar_render"))
        if "scene_render" in features:
            features.extend(("scene_binaural", "oamd_binaural", "truehd_binaural"))
    if args.with_mpegh_fd and "mpegh_fd" not in features:
        features.extend(MPEGH_FD_FEATURES)
    if args.with_ac4_asf or args.with_ac4_ajoc:
        features.extend(("ac4_asf", *AC4_ASF_EXTENSIONS))
    if args.with_ac4_ajoc:
        features.extend(("ac4_ajoc_objects", *AC4_AJOC_EXTENSIONS))
    machine = toolchain()
    status, options = dependency_options(args, cache_root, report, log, machine)
    if status:
        write_report(build_dir, report, log)
        return status
    definitions = dict(option.removeprefix("-D").split("=", 1) for option in options if option.startswith("-DOOA_"))
    io_enabled = definitions["OOA_BUILD_IO"] == "ON"
    # Only the file CLI is in the default install, even with --without-io.
    streams = definitions["OOA_CLI_BOOST_PREFIX"] and definitions["OOA_BUILD_STREAMS"] == "ON"
    env = variant_environment(args.variant)
    if args.variant == "sanitize":
        # Keep Debug assertions and sanitizer coverage while inlining the
        # per-ray operations in PSR integration. Explicit caller flags win.
        env["CXXFLAGS"] = "-O1 " + env["CXXFLAGS"]
        env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1")
    tree_identity = {"schema": SCHEMA, "variant": args.variant, "build_type": build_type,
                     "environment": selected_environment(env), "toolchain": machine}
    report["build_tree"] = prepare_tree(build_dir, tree_identity, log)
    configure = ["cmake", "-S", str(ROOT), "-B", str(build_dir), f"-DCMAKE_BUILD_TYPE={build_type}", *options]
    report["cmake_configure"] = configure
    (build_dir / TREE_RECORD).unlink(missing_ok=True)
    run(configure, log, env=env)
    (build_dir / TREE_RECORD).write_text(json.dumps(tree_identity, indent=2) + "\n")
    run(["cmake", "--build", str(build_dir), "--config", build_type, "--parallel", str(args.jobs)], log, env=env)
    # What the tree registered, so an optional configuration can be checked for the tests it must run.
    report["build_tests"] = test_listing(build_dir, build_type, env)
    if not args.skip_tests:
        run_ctest(build_dir, build_type, log, env, report["build_tests"],
                  record_results=args.test_results, jobs=args.jobs)
    report["tests"] = "skipped" if args.skip_tests else "passed"

    # Install into a private directory, move it once to prove relocation, consume it there, then publish.
    install_root.mkdir(parents=True, exist_ok=True)
    token = secrets.token_hex(4)
    staging = install_root / f".{name}.staging-{token}"
    relocated = install_root / f".{name} relocated-{token}"
    adm_c_scratch = build_dir / f"installed-adm-c-consumer-{token}"
    iamf_c_scratch = build_dir / f"installed-iamf-c-consumer-{token}"
    scratch = [build_dir / f"installed-consumer-{token}", build_dir / f"installed-adm-consumer-{token}",
               build_dir / f"adm-fixtures-{token}", build_dir / f"installed-iamf-consumer-{token}",
               adm_c_scratch, iamf_c_scratch, build_dir / f"abi-1.4-consumer-{token}"]
    consumers = []

    def consume(source: str, tree: Path, package: str, *definitions: str) -> None:
        directory = package_dirs.get(package)
        if directory is None:
            raise BuildError(f"{package} package config missing from {relocated}")
        package_dir = f"{package}_DIR"
        run(["cmake", "-S", str(ROOT / source), "-B", str(tree), f"-DCMAKE_BUILD_TYPE={build_type}",
             f"-DCMAKE_PREFIX_PATH={relocated}", f"-D{package_dir}:PATH={directory}", *definitions], log, env=env)
        # CMake can fall back to another SDK when the requested version rejects this config.
        resolved = cmake_cache(tree).get(package_dir)
        if not resolved or Path(resolved).resolve() != directory.resolve():
            raise BuildError(f"{source} resolved {package_dir} to {resolved!r}, expected {directory}")
        run(["cmake", "--build", str(tree), "--config", build_type, "--parallel", str(args.jobs)], log, env=env)
        test_env = env.copy()
        if os.name != "nt":
            # All OOA packages install their config in <libdir>/cmake/<package>.
            # Windows CTests prepend the imported target's DLL directory to PATH.
            variable = "DYLD_LIBRARY_PATH" if sys.platform == "darwin" else "LD_LIBRARY_PATH"
            libdir = str(directory.parent.parent)
            inherited = env.get(variable)
            test_env[variable] = libdir + os.pathsep + inherited if inherited else libdir
        listing = test_listing(tree, build_type, test_env)
        report.setdefault("consumer_tests", {})[source] = listing
        run_ctest(tree, build_type, log, test_env, listing, record_results=args.test_results, jobs=args.jobs)
        consumers.append(source)

    try:
        run(["cmake", "--install", str(build_dir), "--config", build_type, "--prefix", str(staging)], log, env=env)
        staging.rename(relocated)
        package_dirs = {config.stem.removesuffix("Config"): config.parent
                        for config in relocated.rglob("OpenObjectAudio*Config.cmake") if config.is_file()}
        fixture = built_program(build_dir, "ooa_cli_fixture", build_type)
        dts_fixture = built_program(build_dir, "ooa_dts_host_fixture", build_type)
        # The ADM files for the C11 and Python consumers.
        adm_c_writer = built_program(build_dir, "ooa_adm_c_api_fixture", build_type)
        fixtures = adm_c_scratch / "fixtures"
        if adm_c_writer:
            fixtures.mkdir(parents=True)
            run([str(adm_c_writer), str(fixtures)], log, env=env)
        expected = f"-DOOA_EXPECTED_FEATURES={';'.join(features)}"
        consume("tests/installed", scratch[0], "OpenObjectAudio", f"-DOOA_TEST_FIXTURE={fixture or ''}", expected,
                f"-DOOA_EXPECT_IO={'ON' if io_enabled else 'OFF'}",
                f"-DOOA_EXPECT_ADM_GZIP={'ON' if 'adm_read' in features else 'OFF'}",
                f"-DOOA_EXPECT_MPEGH_FD={'ON' if 'mpegh_fd' in features else 'OFF'}",
                f"-DOOA_EXPECT_STREAMS={'ON' if streams else 'OFF'}",
                f"-DOOA_AC4_AJOC_TABLES_DIR={definitions['OOA_AC4_AJOC_TABLES_DIR']}",
                f"-DOOA_EXPECT_AC4_ASF={'ON' if 'ac4_asf' in features else 'OFF'}",
                f"-DOOA_EXPECT_AC4_AJOC={'ON' if 'ac4_ajoc_objects' in features else 'OFF'}",
                f"-DOOA_DTS_TEST_FIXTURE={dts_fixture or ''}",
                f"-DOOA_EXPECT_DTS_ACE={'ON' if args.with_dts_ace else 'OFF'}",
                f"-DOOA_EXPECT_DTS_NATIVE={'ON' if args.with_dts_core else 'OFF'}",
                f"-DOOA_EXPECT_DTS_LBR={'ON' if args.with_dts_core else 'OFF'}",
                f"-DOOA_EXPECT_DTS_HRA={'ON' if args.with_dts_vq else 'OFF'}",
                f"-DOOA_ADM_FIXTURE_DIR={fixtures if adm_c_writer else ''}")
        # The C hosts shipped with ABI 1.4, with the inputs they were written for.
        consume("tests/abi/1.4/clients", scratch[6], "OpenObjectAudio", expected)
        adm_writer = built_program(build_dir, "ooa_adm_reader_tests", build_type)
        if adm_writer and "OpenObjectAudioAdm" in package_dirs:
            run([str(adm_writer), "--write-fixtures", str(scratch[2])], log, env=env)
            consume("tests/installed_adm", scratch[1], "OpenObjectAudioAdm", f"-DOOA_ADM_FIXTURE_DIR={scratch[2]}")
        if adm_c_writer:
            consume("tests/installed_adm_c", adm_c_scratch / "build", "OpenObjectAudio",
                    f"-DOOA_ADM_C_FIXTURE_DIR={fixtures}")
        if "OpenObjectAudioIamf" in package_dirs:
            consume("tests/installed_iamf", scratch[3], "OpenObjectAudioIamf")
        iamf_writer = built_program(build_dir, "ooa_iamf_c_api_fixture", build_type)
        if "iamf_decode" in features and iamf_writer:
            iamf_c_scratch.mkdir()
            full, seek, masked = (iamf_c_scratch / f"{kind}.iamf" for kind in ("full", "seek", "masked"))
            run([str(iamf_writer), str(full), str(seek), str(masked)], log, env=env)
            fixture_dirs = []
            for kind, target in (("host", "ooa_iamf_host_c_api_fixture"), ("aac", "ooa_iamf_native_aac_fixture")):
                writer = built_program(build_dir, target, build_type)
                if writer:
                    directory = iamf_c_scratch / kind
                    run([str(writer), str(directory)], log, env=env)
                    fixture_dirs.append(f"-DOOA_IAMF_{kind.upper()}_FIXTURE_DIR={directory}")
            consume("tests/installed_iamf_c", iamf_c_scratch / "build", "OpenObjectAudio",
                    f"-DOOA_IAMF_FIXTURE={full}", f"-DOOA_IAMF_SEEK_FIXTURE={seek}", f"-DOOA_IAMF_MASKED_FIXTURE={masked}",
                    *fixture_dirs)
        previous = install_root / f".{name}.previous-{token}"
        if final.exists():
            final.rename(previous)
        relocated.rename(final)
        if previous.exists():
            shutil.rmtree(previous)
    finally:
        # An unpublished SDK never stays behind; the published one keeps its name.
        for leftover in (*scratch, staging, relocated):
            if leftover.exists():
                shutil.rmtree(leftover)
    report["install"] = str(final)
    # What the tests ran against, so a package can tell whether the SDK changed since.
    report["installed"] = tree_listing(final)
    report["features"] = features
    report["io_enabled"] = io_enabled
    report["installed_consumers"] = consumers
    report["status"] = "ok"
    write_report(build_dir, report, log)
    return 0


def write_report(build_dir: Path, report: dict, log) -> None:
    build_dir.mkdir(parents=True, exist_ok=True)
    path = build_dir / "ooa-sdk-build.json"
    path.write_text(json.dumps(report, indent=2) + "\n")
    log(f"report {path}")


def materials(args) -> int:
    pins, _, every = selected_recipes(args)
    directories = [d.resolve() for d in args.check] if args.check else []
    present = scan_materials(directories, pins) if args.check else {}
    absent = [name for name in pins if name not in present]
    wrong = {row["name"]: row for row in mismatched_materials(directories, pins, absent)} if args.check else {}
    rows = []
    for pin in pins.values():
        users = [c.name for c in every if pin["name"] in c.materials]
        row = {**pin, "needed_by": users}
        if args.check:
            row["present"] = str(present[pin["name"]]) if pin["name"] in present else None
            if pin["name"] in wrong:
                row["mismatch"] = {"path": wrong[pin["name"]]["path"], "sha256": wrong[pin["name"]]["sha256"]}
        rows.append(row)
    print(json.dumps(rows, indent=2))
    if not args.check or len(present) == len(pins):
        return 0
    return 4 if wrong else 3


def made_here(home: Path, entry: Path) -> bool:
    """Whether a cache entry is this tool's: a sealed prefix whose record names this component
    and key, or an unfinished build directory carrying its marker. Anything else in a shared
    cache belongs to someone else."""
    if entry.is_symlink() or not entry.is_dir():
        return False
    unfinished = entry.name.startswith(".build-")
    try:
        record = json.loads((entry / (WORK_MARKER if unfinished else SEAL)).read_text())
    except (OSError, ValueError):
        return False
    if not isinstance(record, dict):
        return False
    if unfinished:
        return record.get("tool") == "build_sdk" and record.get("component") == home.name \
            and entry.name.startswith(f".build-{record.get('key')}-")
    identity = record.get("identity")
    return record.get("key") == entry.name and isinstance(identity, dict) and identity.get("component") == home.name


def prune(args) -> int:
    """Removes this tool's cached prefixes and unfinished builds that none of the given reports uses."""
    keep = set()
    for report in args.keep:
        try:
            document = json.loads(report.read_text())
            if document.get("tool") != "build_sdk" or not isinstance(document.get("components"), list):
                raise ValueError("not a build_sdk report")
            keep.update(Path(c["prefix"]).parent.resolve() for c in document["components"])
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
            raise BuildError(f"cannot use {report} as a build report: {error}") from error
    removed, untouched = [], []
    root = args.cache.resolve()
    for home in sorted(p for p in root.iterdir() if p.is_dir() and not p.is_symlink()) if root.is_dir() else []:
        for entry in sorted(home.iterdir()):
            if entry.resolve() in keep:
                continue
            if made_here(home, entry):
                shutil.rmtree(entry)
                removed.append(str(entry))
            else:
                untouched.append(str(entry))
    print(json.dumps({"kept": sorted(map(str, keep)), "removed": removed, "untouched": untouched}, indent=2))
    return 0


def contains(outer: Path, inner: Path) -> bool:
    """Whether resolved path inner is outer or lies below it (case-insensitively where the OS is)."""
    outer, inner = Path(os.path.normcase(outer)), Path(os.path.normcase(inner))
    return inner == outer or inner.is_relative_to(outer)


def overlaps(a: Path, b: Path) -> bool:
    return contains(a, b) or contains(b, a)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    listing = commands.add_parser("materials", help="list the pinned archives the full SDK needs")
    listing.add_argument("--check", type=Path, action="append", help="report which archives a directory holds")
    listing.add_argument("--config", choices=tuple(CONFIG_FEATURES), default="full")
    prep = commands.add_parser("prepare", help="prepare pinned dependencies for CMake -C")
    prep.add_argument("--config", choices=tuple(CONFIG_FEATURES), default="full")
    prep.add_argument("--materials", type=Path, action="append", default=[])
    prep.add_argument("--cache", type=Path, required=True)
    prep.add_argument("--output", type=Path, required=True, help="generated initial CMake cache")
    prep.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    prep.add_argument("--require-reuse", action="store_true",
                      help="verify every selected dependency in place and fail instead of building on a miss")
    prep.set_defaults(with_codec_reference=False)
    sdk = commands.add_parser("build", help="build dependencies, then build, test, install and consume the SDK")
    sdk.add_argument("--config", choices=tuple(CONFIG_FEATURES), default="full",
                     help="core: native TrueHD decoding and DTS-UHD XLL objects; "
                          "read: core plus E-AC-3/JOC, DTS channel decoding, MPEG-H FD and ADM reading; "
                          "adm-read: core plus ADM reading; full: every backend")
    for command in (listing, sdk, prep):
        command.add_argument("--with-mysofa", action="store_true",
                             help="include the pinned libmysofa reader for SOFA files in the CLI (full only)")
        command.add_argument("--with-iamf", action="store_true",
                             help="enable IAMF decoding and OAR rendering with native AAC-LC and KISS FFT "
                                  "(included in full)")
        command.add_argument("--with-mpegh-fd", action="store_true",
                             help="enable native MPEG-H FD using KISS FFT (included in read, full "
                                  "and core --native-eac3)")
        command.add_argument("--native-eac3", action="store_true",
                             help="use the native AC-3/E-AC-3 decoder; core adds JOC and speaker rendering")
        command.add_argument("--with-eac3-aht", action="store_true",
                             help="enable native E-AC-3 with AHT vectors from the TS 102 366 V1.4.1 PDF")
        command.add_argument("--with-dts-core", action="store_true",
                             help="include native DTS Core tables from a local ETSI TS 102 114 V1.6.1 PDF")
        command.add_argument("--with-dts-vq", action="store_true",
                             help="include native DTS Core and the local ADPCM/HF/LFE response file from measure_dts_vq.py")
        command.add_argument("--with-dts-ace", action="store_true",
                             help="enable experimental ACE in libooa and ooa_streams using KISS FFT "
                                  "and a local ETSI TS 103 491 V1.2.1 PDF")
        command.add_argument("--with-ac4-asf", action="store_true",
                             help="enable AC-4 ASF beds through 7.1, direct dynamic objects and the A-JOC core "
                                  "using KISS FFT and the local ETSI TS 103 190-1 V1.4.1 ZIP")
        command.add_argument("--with-ac4-ajoc", action="store_true",
                             help="include --with-ac4-asf and reconstruct A-JOC objects from static or adaptive "
                                  "downmixes using the local ETSI TS 103 190-2 ZIP shared with ISF, "
                                  "TS 103 190-1 V1.4.1 PDF and pdftotext")
    for command in (listing, sdk):
        command.add_argument("--with-codec-reference", action="store_true",
                             help="build FFmpeg AAC and Opus references for IAMF tests (full or --with-iamf)")
    for command in (sdk, prep):
        command.add_argument("--variant", choices=("release", "sanitize"), default="release")
        command.add_argument("--without-io", action="store_true",
                             help="omit libooa_io from the read and full SDKs while retaining the file CLI")
    sdk.add_argument("--materials", type=Path, action="append", default=[],
                     help="directory of local materials (repeatable), optional only for core with no --with-* options")
    sdk.add_argument("--cache", type=Path, required=True, help="reusable dependency prefixes")
    sdk.add_argument("--build", type=Path, required=True, help="OOA build trees, one per configuration")
    sdk.add_argument("--install", type=Path, required=True, help="installed SDKs, one per configuration")
    sdk.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    sdk.add_argument("--skip-tests", action="store_true", help="skip the build-tree CTest run")
    sdk.add_argument("--test-results", action="store_true",
                     help="record per-test results in the build report using CTest 3.21+ JUnit output")
    cleanup = commands.add_parser("prune", help="delete cached prefixes that the given build reports do not use")
    cleanup.add_argument("--cache", type=Path, required=True)
    cleanup.add_argument("--keep", type=Path, action="append", required=True, help="ooa-sdk-build.json to keep")
    # Run as a script this file is __main__, and sdk_package imports it again as build_sdk;
    # nothing depends on the two being one module.
    import sdk_package
    sdk_package.add_commands(commands)
    args = parser.parse_args(argv)
    if args.command in ("build", "materials", "prepare"):
        if args.with_mysofa and args.config != "full":
            parser.error("--with-mysofa requires --config full")
        if args.with_codec_reference and args.config != "full" and not args.with_iamf:
            parser.error("--with-codec-reference requires --config full or --with-iamf")
        if args.config in ("read", "full"):
            args.with_eac3_aht = True
            args.with_dts_vq = True
        args.native_eac3 |= args.with_eac3_aht
        if args.native_eac3 and args.config == "adm-read":
            parser.error("use --native-eac3 with core, read or full")
        args.with_mpegh_fd |= args.native_eac3 or "mpegh_fd" in CONFIG_FEATURES[args.config]
        args.with_dts_core |= args.with_dts_vq
    if args.command == "materials":
        return materials(args)
    if args.command in ("package", "verify-package"):
        return sdk_package.main(args)
    if args.command == "prune":
        try:
            return prune(args)
        except BuildError as error:
            print(f"[build_sdk] error: {error}", file=sys.stderr)
            return 1
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if not args.materials and (args.config != "core" or args.native_eac3 or args.with_dts_core or args.with_dts_ace
                               or args.with_iamf or args.with_mpegh_fd or args.with_ac4_asf or args.with_ac4_ajoc):
        parser.error(f"--config {args.config} needs --materials")
    if args.config != "core" and args.variant == "sanitize" and os.name == "nt":
        # The sanitizer flags of the dependency recipes are GCC/Clang options.
        parser.error(f"on Windows the {args.config} configuration is built as --variant release")
    if args.command == "prepare":
        if contains(ROOT, args.cache.resolve()):
            parser.error("keep the dependency cache outside the source tree")
        if contains(args.cache.resolve(), args.output.resolve()):
            parser.error("keep the initial CMake file outside the dependency cache")
        try:
            return prepare(args)
        except BuildError as error:
            print(f"[build_sdk] error: {error}", file=sys.stderr)
            return 1
    # Publishing an SDK replaces its directory and a changed build tree is deleted, so the
    # build tree, the installed SDK and the cache must not be the same directory or contain
    # one another. Checked before anything is written.
    name = f"{args.config}-{args.variant}"
    tree, sdk, cache = (args.build / name).resolve(), (args.install / name).resolve(), args.cache.resolve()
    for path in (tree, sdk):
        if overlaps(ROOT, path):
            parser.error(f"build products overlap the source tree: {path}")
    if contains(ROOT, cache):
        parser.error(f"keep the dependency cache outside the source tree: {cache}")
    if overlaps(tree, sdk):
        parser.error(f"--build and --install overlap for {name}: {tree} and {sdk}")
    for label, directory in (("build tree", tree), ("installed SDK", sdk)):
        if contains(directory, cache):
            parser.error(f"--cache {cache} lies in the {label} {directory}")
    try:
        return build(args, tree, sdk, cache)
    except BuildError as error:
        print(f"[build_sdk] error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
