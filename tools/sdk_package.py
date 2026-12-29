# SPDX-License-Identifier: Apache-2.0
"""Packages an SDK that tools/build_sdk.py built, tested and published, and verifies a
package by unpacking it into a new directory and consuming it there.

The package is the published SDK unchanged, plus share/OpenObjectAudio/package with the
source revision, ABI, configuration, platform, dependency manifest, license files and a
SHA-256 for every file. The same SDK always gives the same archive bytes.
"""
from __future__ import annotations

import gzip
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath, PureWindowsPath
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tarfile
import time
import zipfile

import build_sdk
from build_sdk import BuildError, digest_file

SCHEMA = 2
PACKAGE_DIR = "share/OpenObjectAudio/package"
METADATA = f"{PACKAGE_DIR}/package.json"
CHECKSUMS = f"{PACKAGE_DIR}/SHA256SUMS"
README = f"{PACKAGE_DIR}/README.md"
EXAMPLES = "share/OpenObjectAudio/examples"
LICENSE_DIRS = ("share/OpenObjectAudio/licenses/", "share/OpenObjectAudio/cli-licenses/",
                "share/OpenObjectAudioAdm/licenses/", "share/OpenObjectAudioIamf/licenses/")
FORMATS = {"tar.gz": ".tar.gz", "zip": ".zip"}
# Environment that makes CMake, the loader or Python find something other than the
# unpacked package.
SEARCH_VARIABLES = ("CMAKE_PREFIX_PATH", "CMAKE_INCLUDE_PATH", "CMAKE_LIBRARY_PATH", "CMAKE_PROGRAM_PATH",
                    "CMAKE_FRAMEWORK_PATH", "CMAKE_APPBUNDLE_PATH", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
                    "PYTHONPATH", "PYTHONHOME", "PYTHONSTARTUP", "PYTHONUSERBASE",
                    "CC", "CXX", "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "LIBRARY_PATH",
                    "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "CMAKE_TOOLCHAIN_FILE",
                    "CL", "_CL_", "LINK", "_LINK_")
SEARCH_PREFIXES = ("LD_", "DYLD_", "OOA_", "OPENOBJECTAUDIO")
# ZIP times start in 1980.
ZIP_EPOCH = 315532800


def platform_tag(summary: dict) -> str:
    system = {"darwin": "macos"}.get(summary["system"].lower(), summary["system"].lower())
    machine = {"amd64": "x86_64", "x64": "x86_64"}.get(summary["machine"].lower(), summary["machine"].lower())
    return f"{system}-{machine}"


def header_abi(header: Path, prefix: str = "OOA") -> dict:
    text = header.read_text()
    found = {part: re.search(rf"#define {prefix}_ABI_{part.upper()} (\d+)u?\b", text) for part in ("major", "minor")}
    if not all(found.values()):
        raise BuildError(f"no {prefix}_ABI_MAJOR/{prefix}_ABI_MINOR in {header}")
    return {part: int(match.group(1)) for part, match in found.items()}


def check_native_tables(metadata: dict) -> None:
    """Bind the installed decoder tables to the SDK's build materials."""
    sources, deps = metadata["materials"], metadata["dependencies"]
    dts = deps.get("dts-core", {})
    receipts = {"etsi-dts": dts.get("pdf_sha256"),
                "dts-vq": dts.get("vq", {}).get("sha256"),
                "etsi-eac3-aht": deps.get("eac3-aht", {}).get("pdf_sha256")}
    for name, digest in receipts.items():
        if sources.get(name) != digest:
            raise BuildError(f"{name} table receipt differs from the SDK materials")


def check_reader_notices(root: Path, metadata: dict, files: dict[str, str]) -> bool:
    """Validate the ADM and optional CLI SOFA reader receipts. Only the CLI opens SOFA files."""
    materials = metadata["materials"]

    def check_license(component: str, receipt: dict, directory: str) -> None:
        if receipt["archive_sha256"] != materials.get(component):
            raise BuildError(f"{component} receipt differs from the SDK materials")
        license_sha = receipt["sha256"][f"share/licenses/{component}/LICENSE"]
        if files.get(f"{directory}/{component}/LICENSE") != license_sha:
            raise BuildError(f"{component} license in {directory} differs from its receipt")

    zlib = metadata["dependencies"].get("zlib")
    if "zlib" in materials and not zlib:
        raise BuildError("missing zlib receipt for the ADM reader")
    if zlib:
        check_license("zlib", zlib, "share/OpenObjectAudio/licenses")
    cli = "share/OpenObjectAudio/cli-licenses"
    if "libmysofa" not in materials:
        if any(path.startswith(f"{cli}/libmysofa/") for path in files):
            raise BuildError("libmysofa notices without the SOFA build material")
        return False
    if "truehd_binaural" not in metadata["features"] or not ("bin/ooa" in files or "bin/ooa.exe" in files):
        raise BuildError("libmysofa requires the CLI and TrueHD binaural rendering")
    for component, name in (("libmysofa", "mysofa"), ("zlib", "zlib")):
        path = f"{cli}/{component}/ooa-{name}.json"
        if path not in files:
            raise BuildError(f"missing {component} receipt for the SOFA reader")
        receipt = json.loads((root / path).read_bytes())
        if component == "zlib" and receipt != zlib:
            raise BuildError("the SOFA and ADM readers use different zlib builds")
        check_license(component, receipt, cli)
    return True


def check_io(root: Path, metadata: dict, files: dict[str, str]) -> dict | None:
    """The optional file library has its own ABI and backend receipt."""
    header = "include/ooa/io.h"
    manifest = metadata["dependencies"]
    entry = manifest.get("OpenObjectAudioIO")
    if entry is None and header not in files:
        return None
    if entry is None or header not in files:
        raise BuildError("file I/O header and library receipt disagree")
    core_sha = manifest["OpenObjectAudio"]["sha256"]
    if not any(sha == core_sha and files.get(PurePosixPath(path).with_name(entry["file"]).as_posix()) == entry["sha256"]
               for path, sha in files.items()):
        raise BuildError("no matching libooa_io next to libooa")
    abi = header_abi(root / header, "OOA_IO")
    cli_receipt = "share/OpenObjectAudio/cli-licenses/ffmpeg.json"
    if "backend" in entry:
        if entry["backend"] != "native" or "FFmpeg" in entry or cli_receipt in files:
            raise BuildError("inconsistent native file I/O backend receipt")
        return abi
    # Earlier SDKs shared an FFmpeg build between the file library and CLI.
    if "FFmpeg" not in entry:
        raise BuildError("missing file I/O backend receipt")
    ffmpeg = entry["FFmpeg"]
    if ffmpeg["archive_sha256"] != metadata["materials"].get("ffmpeg"):
        raise BuildError("libooa_io FFmpeg receipt differs from the SDK materials")
    if "share/OpenObjectAudio/licenses/ffmpeg/COPYING.LGPLv2.1" not in metadata["licenses"]:
        raise BuildError("missing FFmpeg license file")
    if ("bin/ooa" in files or "bin/ooa.exe" in files) and cli_receipt not in files:
        raise BuildError("missing CLI FFmpeg receipt")
    if cli_receipt in files and ffmpeg != json.loads((root / cli_receipt).read_text()):
        raise BuildError("libooa_io and the CLI use different FFmpeg builds")
    return abi


def ace_enabled(metadata: dict) -> bool | None:
    """Before ABI 1.23 the ACE materials were consumed only by the stream tool."""
    abi = metadata["abi"]
    if (abi["major"], abi["minor"]) < (1, 23):
        return None
    dependencies, materials = metadata["dependencies"], metadata["materials"]
    if "etsi-dts-ace" not in materials and "dts-ace" not in dependencies:
        return False
    pdf = materials.get("etsi-dts-ace")
    if not pdf or dependencies.get("dts-ace", {}).get("pdf_sha256") != pdf:
        raise BuildError("DTS ACE table receipt differs from the SDK materials")
    check_kissfft(metadata)
    return True


def check_kissfft(metadata: dict) -> None:
    dependencies, materials = metadata["dependencies"], metadata["materials"]
    fft = set(dependencies).intersection({"kissfft", "qmf-kissfft"})
    if len(fft) != 1:
        raise BuildError("expected one KISS FFT receipt")
    key = fft.pop()
    if "kissfft" not in materials or dependencies[key].get("archive_sha256") != materials["kissfft"]:
        raise BuildError("KISS FFT receipt differs from the SDK materials")
    for name in ("COPYING", "BSD-3-Clause"):
        if f"share/OpenObjectAudio/licenses/{key}/{name}" not in metadata["licenses"]:
            raise BuildError(f"missing KISS FFT license file {name}")


def check_table_pin(root: Path, metadata: dict, component: str, directory: str) -> None:
    tables = f"share/OpenObjectAudio/licenses/{directory}"
    receipt = metadata["dependencies"].get(component)
    if not receipt:
        raise BuildError(f"missing {component} table receipt")
    for name in ("pinned.json", "LICENSE", "NOTICE", "README.md"):
        if f"{tables}/{name}" not in metadata["licenses"]:
            raise BuildError(f"missing {component} table notice: {name}")
    if receipt != json.loads((root / tables / "pinned.json").read_text()):
        raise BuildError(f"{component} table receipt differs from the installed pin")
    for name in ("LICENSE", "NOTICE"):
        if digest_file(root / tables / name) != receipt["source_sha256"][name]:
            raise BuildError(f"{component} {name} differs from the installed pin")


def check_mpegh_fd(root: Path, metadata: dict) -> None:
    for feature in ("mpegh_fd_hoa_directions", "mpegh_fd_hoa_huffman", "mpegh_fd_hoa_codebook",
                    "mpegh_fd_hoa_spatial_prediction", "mpegh_fd_fdp"):
        if feature in metadata["features"]:
            raise BuildError(f"{feature} uses local-only tables and cannot be packaged")
    enabled = "mpegh_fd" in metadata["features"]
    abi = metadata["abi"]
    version = abi["major"], abi["minor"]
    for feature, minor in build_sdk.MPEGH_FD_MIN_MINOR.items():
        required = enabled and version >= (1, minor)
        if (feature in metadata["features"]) != required:
            raise BuildError(f"{'Missing' if required else 'Unexpected'} {feature} for ABI "
                             f"{version[0]}.{version[1]} with MPEG-H FD {'enabled' if enabled else 'disabled'}")
    # Native IAMF AAC-LC uses the MPEG-H scalefactor table even without the FD reader.
    dependencies = metadata["dependencies"]
    iamf = dependencies.get("iamf", {})
    native_aac = "mp4a" in iamf.get("codecs", ()) and iamf.get("aac_backend") == "ooa"
    if not enabled and not native_aac:
        if "MPEGH_AAC" in dependencies:
            raise BuildError("MPEG-H spectral table receipt without the FD reader or native IAMF AAC-LC")
        return
    check_kissfft(metadata)
    if native_aac:
        check_table_pin(root, metadata, "AAC_LC", "aac-lc")
    if native_aac or version >= (1, 101) or "MPEGH_AAC" in dependencies:
        check_table_pin(root, metadata, "MPEGH_AAC", "mpegh-aac")
        return
    # Through ABI 1.100 the spectral tables came from the FFmpeg archive.
    archive = metadata["materials"].get("ffmpeg")
    if not archive or dependencies.get("FFmpeg", {}).get("archive_sha256") != archive:
        raise BuildError("missing MPEG-H spectral table receipt")
    for name in ("COPYING.LGPLv2.1", "ooa-mpegh-aac.json", "MPEGH.md"):
        if f"share/OpenObjectAudio/licenses/ffmpeg/{name}" not in metadata["licenses"]:
            raise BuildError(f"missing FFmpeg spectral table notice: {name}")


def check_ac4_asf(metadata: dict, files: dict[str, str]) -> None:
    enabled = "ac4_asf" in metadata["features"]
    abi = metadata["abi"]
    version = abi["major"], abi["minor"]
    for feature, minor in build_sdk.AC4_ASF_EXTENSIONS.items():
        if (feature in metadata["features"]) != (enabled and version >= (1, minor)):
            raise BuildError(f"{feature} capability disagrees with ASF reader or ABI")
    ajoc = "ac4_ajoc_objects" in metadata["features"]
    if ajoc and "ac4_ajoc_core" not in metadata["features"]:
        raise BuildError("AC-4 A-JOC object reconstruction requires the A-JOC core")
    for feature, minor in build_sdk.AC4_AJOC_EXTENSIONS.items():
        if (feature in metadata["features"]) != (ajoc and version >= (1, minor)):
            raise BuildError(f"{feature} capability disagrees with A-JOC objects or ABI")
    if version < (1, 61):
        if enabled:
            raise BuildError("AC-4 ASF requires ABI 1.61 or later")
        return
    materials, dependencies = metadata["materials"], metadata["dependencies"]
    if enabled != ("etsi-ac4-asf" in materials) or enabled != ("ac4-asf" in dependencies):
        raise BuildError("AC-4 ASF capability, material and table receipt disagree")
    if ajoc != ("ac4-ajoc" in dependencies):
        raise BuildError("AC-4 A-JOC object capability and table receipt disagree")
    wet = "ac4_ajoc_wet" in metadata["features"]
    if wet != ("etsi-ac4-ajoc-pdf" in materials):
        raise BuildError("AC-4 A-JOC wet capability and Part 1 PDF material disagree")
    if not enabled:
        return
    receipt = dependencies["ac4-asf"]
    if receipt["archive_sha256"] != materials["etsi-ac4-asf"]:
        raise BuildError("AC-4 ASF table receipt differs from the SDK materials")
    # The PDF, ZIPs, their C sources and the generated tables stay on the build machine.
    local = {receipt["archive_sha256"], receipt["member_sha256"], receipt["output_sha256"]["ooa_ac4_asf.hpp"]}
    if ajoc:
        tables = dependencies["ac4-ajoc"]
        if wet != ("part1_pdf" in tables):
            raise BuildError("AC-4 A-JOC wet capability and Part 1 PDF receipt disagree")
        if wet:
            pdf = materials["etsi-ac4-ajoc-pdf"]
            if not pdf or tables["part1_pdf"].get("archive_sha256") != pdf:
                raise BuildError("AC-4 A-JOC Part 1 PDF receipt differs from the SDK materials")
            local.add(pdf)
        for part, material, shared in (("part1", "etsi-ac4-asf", "ac4-asf"), ("part2", "etsi-isf", "isf")):
            source = tables[part]
            if source["archive_sha256"] != materials.get(material):
                raise BuildError(f"AC-4 A-JOC {part} table receipt differs from the SDK materials")
            if shared in dependencies and source["member_sha256"] != dependencies[shared]["member_sha256"]:
                raise BuildError(f"AC-4 A-JOC {part} source differs from {shared}")
            local.update((source["archive_sha256"], source["member_sha256"]))
        local.add(tables["output_sha256"]["ooa_ac4_ajoc.hpp"])
    for path, digest in files.items():
        if digest in local:
            raise BuildError(f"AC-4 {'A-JOC' if ajoc else 'ASF'} build material in SDK: {path}")
    check_kissfft(metadata)


def forbidden_roots(labelled: dict[str, list[str]]) -> list[tuple[str, bytes]]:
    """Byte strings that would place a file on the build machine: each absolute path as
    written natively, with forward slashes, and escaped as in JSON."""
    needles = []
    for label, paths in labelled.items():
        for raw in paths:
            if not raw:
                continue
            path = Path(raw)
            for form in {str(path), path.as_posix(), str(path).replace("\\", "\\\\")}:
                # A filesystem root or a drive is no evidence of anything.
                if len(form.strip("/\\:")) > 3:
                    needles.append((label, form.encode()))
    return needles


def scan(files: dict[str, Path], needles: list[tuple[str, bytes]]) -> tuple[list[dict], list[dict]]:
    """Files that contain a build-machine path: text files (no NUL byte), where a path
    is configuration a consumer would follow, and binaries, where it is a string a
    compiler or a dependency's build embedded."""
    text, binary = [], []
    for relative, path in sorted(files.items()):
        data = path.read_bytes()
        labels = sorted({label for label, needle in needles if needle in data})
        if labels:
            (binary if b"\0" in data[:8192] else text).append({"file": relative, "roots": labels})
    return text, binary


def read_report(args) -> tuple[dict, Path]:
    name = f"{args.config}-release"
    tree = (args.build / name).resolve()
    path = tree / "ooa-sdk-build.json"
    try:
        report = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        raise BuildError(f"cannot read the build report {path}: {error}") from error
    if report.get("tool") != "build_sdk" or report.get("status") != "ok":
        raise BuildError(f"{path} does not record a completed build")
    if (report.get("config"), report.get("variant")) != (args.config, "release"):
        raise BuildError(f"{path} records {report.get('config')}-{report.get('variant')}, not {name}")
    if report.get("tests") != "passed":
        raise BuildError(f"{path} records a build whose tests did not run; build it again without --skip-tests")
    if "executables" not in report.get("installed", {}) or "revision" not in report or not report.get("source"):
        raise BuildError(f"{path} predates packaging; build the SDK again")
    sdk = (args.install / name).resolve()
    if Path(report["install"]).resolve() != sdk:
        raise BuildError(f"{path} published its SDK at {report['install']}, not {sdk}")
    if build_sdk.tree_listing(sdk) != report["installed"]:
        raise BuildError(f"{sdk} changed after it was built and tested; build it again")
    return report, sdk


def readme(metadata: dict, archive: str) -> str:
    features = ", ".join(f"`{name}`" for name in metadata["features"]) or "无（不含可选模块）"
    if ace_enabled(metadata):
        features += ", `dts_native_ace`（通过 `OOA_DTS_NATIVE_ACE` 查询）"
    if "libmysofa" in metadata["materials"]:
        features += "。命令行支持 `cli_truehd_sofa`"
    source = metadata["source"]
    commit = source["commit"] or "未知"
    io = metadata.get("io_abi")
    io_row = f"| 文件接口 C ABI | {io['major']}.{io['minor']}（`OOA::ooa_io`） |\n" if io else ""
    return f"""# OpenObjectAudio {metadata["version"]} SDK（{metadata["configuration"]}，{metadata["platform_tag"]}）

| 项 | 值 |
| --- | --- |
| 源码提交 | `{commit}`{"（构建时工作树有未提交改动）" if source["dirty"] else ""} |
| C ABI | {metadata["abi"]["major"]}.{metadata["abi"]["minor"]} |
{io_row}| 构建配置 | `{metadata["configuration"]}`，Release |
| 可用模块 | {features} |
| 平台 | {metadata["platform"]["system"]} {metadata["platform"]["machine"]}，{metadata["platform"].get("generator") or "—"} |

`package.json` 记录以上信息、链接进库的依赖版本与归档摘要（与 `share/OpenObjectAudio/licenses/manifest.json` 相同）、可执行文件、全部许可与来源文件，以及构建所用材料的 SHA-256。`SHA256SUMS` 列出包内每个普通文件的 SHA-256，符号链接及其目标记在 `package.json`。

## 安装

把 `{archive}` 解压到任意目录，前缀可以迁移，不依赖构建机的路径。在解压出的顶层目录核对文件：

```sh
sha256sum -c {CHECKSUMS}
```

## 在 CMake 工程中使用

```cmake
find_package(OpenObjectAudio {metadata["version"]} EXACT CONFIG REQUIRED)
target_link_libraries(app PRIVATE OOA::ooa)
```

配置时用 `-DCMAKE_PREFIX_PATH=/path/to/{metadata["name"]}` 指向解压目录。`{EXAMPLES}` 是可以直接构建的 C 示例工程，`ooa_c_capabilities` 打印头文件与所装库的 ABI、库版本和可用模块：

```sh
cmake -S /path/to/{metadata["name"]}/{EXAMPLES} -B /tmp/ooa-examples \\
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/{metadata["name"]}
cmake --build /tmp/ooa-examples --config Release
/tmp/ooa-examples/ooa_c_capabilities
```

Windows 上示例工程把 `ooa.dll` 复制到程序旁；多配置生成器的程序在 `Release` 子目录中。

## 在 Python 中使用

```sh
PYTHONPATH=/path/to/{metadata["name"]}/share/OpenObjectAudio/python python3 -c \\
  "import ooa; print(ooa.Library.from_prefix('/path/to/{metadata["name"]}').capability_report())"
```

## 许可

OpenObjectAudio 以 Apache-2.0 许可发布。链接进库的第三方组件的许可文本、版本与来源记录在 `share/OpenObjectAudio/licenses`，CLI 另用的组件在 `share/OpenObjectAudio/cli-licenses`。完整配置中两个 C++ SDK 的许可与来源文件分别位于 `share/OpenObjectAudioAdm/licenses` 和 `share/OpenObjectAudioIamf/licenses`。
"""


def archive_entries(entries: dict[str, tuple[str, object]], stem: str) -> list[tuple[str, str, object]]:
    """(name, kind, payload) for every entry under the top directory, directories first
    within their parent, sorted by path, with every parent directory present."""
    directories = {""}
    for relative in entries:
        parent = PurePosixPath(relative).parent
        while str(parent) != ".":
            directories.add(parent.as_posix())
            parent = parent.parent
    rows = [(f"{stem}/{d}/" if d else f"{stem}/", "dir", None) for d in directories]
    rows += [(f"{stem}/{relative}", kind, payload) for relative, (kind, payload) in entries.items()]
    return sorted(rows, key=lambda row: row[0].rstrip("/"))


def file_bytes(payload) -> bytes:
    return payload if isinstance(payload, bytes) else Path(payload).read_bytes()


def file_mode(payload) -> int:
    return 0o644 if isinstance(payload, bytes) else build_sdk.installed_mode(payload)


def write_tar(target: Path, rows, mtime: int) -> None:
    with target.open("wb") as raw:
        # No name and a zero time in the gzip header, so the bytes depend on the content alone.
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9, mtime=0) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as tar:
                for name, kind, payload in rows:
                    info = tarfile.TarInfo(name.rstrip("/"))
                    info.mtime, info.uid, info.gid, info.uname, info.gname = mtime, 0, 0, "", ""
                    if kind == "dir":
                        info.type, info.mode = tarfile.DIRTYPE, 0o755
                        tar.addfile(info)
                    elif kind == "symlink":
                        info.type, info.mode, info.linkname = tarfile.SYMTYPE, 0o777, payload
                        tar.addfile(info)
                    else:
                        data = file_bytes(payload)
                        info.size, info.mode = len(data), file_mode(payload)
                        tar.addfile(info, io.BytesIO(data))


def write_zip(target: Path, rows, mtime: int) -> None:
    stamp = time.gmtime(max(mtime, ZIP_EPOCH))[:6]
    with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, kind, payload in rows:
            if kind == "symlink":
                raise BuildError(f"ZIP packages cannot hold the symbolic link {name}; use --format tar.gz")
            info = zipfile.ZipInfo(name, stamp)
            info.create_system = 3  # Unix permission bits in external_attr.
            if kind == "dir":
                info.external_attr = (stat.S_IFDIR | 0o755) << 16 | 0x10
                archive.writestr(info, b"")
            else:
                info.external_attr = (stat.S_IFREG | file_mode(payload)) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(info, file_bytes(payload))


def package_materials(report: dict) -> dict:
    return {name: entry["sha256"] for name, entry in report.get("materials", {}).items() if not entry.get("test_only")}


def package_record(metadata: dict, archive: Path, sha256: str) -> dict:
    return {**metadata, "archive": {"name": archive.name, "sha256": sha256, "size": archive.stat().st_size}}


def release_record_sha256(installed: dict, record: dict) -> str:
    """Bind the tested tree and the external package report to what was unpacked."""
    return hashlib.sha256(build_sdk.canonical({"installed": installed, "package": record})).hexdigest()


def package(args) -> int:
    report, sdk = read_report(args)
    output = args.output.resolve()
    roots = {"source": [str(build_sdk.ROOT), report["source"]], "cache": [report["paths"]["cache"]],
             "build": [report["paths"]["build"]], "install": [str(Path(report["install"]).parent)],
             "materials": report["paths"].get("materials", [])}
    for label, paths in roots.items():
        for path in paths:
            if path and build_sdk.contains(Path(path).resolve(), output):
                raise BuildError(f"--output {output} lies in the {label} directory {path}")
    revision = report["revision"]
    if not revision.get("commit") or revision.get("dirty") is not False:
        if not args.allow_dirty:
            raise BuildError("the SDK was built from a source tree with uncommitted changes, or outside Git; "
                             "commit them or pass --allow-dirty")
    listing = report["installed"]
    clash = [path for path in listing["files"] if path.startswith(PACKAGE_DIR + "/")]
    if clash:
        raise BuildError(f"the SDK already holds {PACKAGE_DIR}: {clash[0]}")
    manifest = json.loads((sdk / "share/OpenObjectAudio/licenses/manifest.json").read_text())
    version = manifest["OpenObjectAudio"]["version"]
    header = sdk / "include/ooa/ooa.h"
    abi = header_abi(header)
    # Keep the capabilities validated at build time, even if the packaging
    # tool now builds a different ABI. Earlier reports predate this field.
    features = report.get("features")
    if features is None:
        declared = {name.lower() for name in re.findall(r"\bOOA_CAP_([A-Z0-9_]+)\b", header.read_text())}
        features = [name for name in build_sdk.CONFIG_FEATURES[args.config] if name in declared]
    tag = platform_tag(report["platform"])
    commit = revision.get("commit")
    label = f"g{commit[:12]}" if commit else "unversioned"
    if revision.get("dirty") is not False:
        label += "-dirty"
    stem = f"openobjectaudio-{version}-{label}-{args.config}-{tag}"
    if len(safe_parts(stem)) != 1:
        raise BuildError(f"invalid package name {stem!r}")
    for relative, link in listing["symlinks"].items():
        safe_parts(link)
        check_link(sdk, sdk / relative)
    files = {relative: sdk / relative for relative in listing["files"]}

    text_leaks, binary_leaks = scan(files, forbidden_roots(roots))
    if text_leaks:
        raise BuildError("SDK files name build-machine directories: "
                         + "; ".join(f"{leak['file']} ({', '.join(leak['roots'])})" for leak in text_leaks[:20]))

    metadata = {
        "schema": SCHEMA,
        "name": stem,
        "project": "OpenObjectAudio",
        "version": version,
        "abi": abi,
        "source": {key: revision.get(key) for key in ("commit", "dirty", "commit_time")},
        "configuration": args.config,
        "build_type": "Release",
        "features": features,
        "platform_tag": tag,
        "platform": report["platform"],
        "dependencies": manifest,
        "licenses": sorted(path for path in listing["files"] if path.startswith(LICENSE_DIRS)),
        "materials": package_materials(report),
        "examples": EXAMPLES if any(path.startswith(EXAMPLES + "/") for path in listing["files"]) else None,
        "symlinks": listing["symlinks"],
        "executables": listing["executables"],
        # Strings in binaries (from a compiler or a dependency's own build) that name a
        # directory of the build machine; nothing reads them to find files.
        "build_paths_in_binaries": binary_leaks,
    }
    # A previous checkout may have left a tested SDK under the same configuration name.
    dependencies = metadata["dependencies"]
    for consumer in (dependencies, dependencies.get("OpenObjectAudioIO", {})):
        if "FFmpeg" in consumer and consumer["FFmpeg"].get("source_patches") != []:
            raise BuildError("rebuild the SDK with unmodified FFmpeg before packaging")
    io_abi = check_io(sdk, metadata, listing["files"])
    if bool(io_abi) != report.get("io_enabled", False):
        raise BuildError("file I/O installation differs from the build report")
    if io_abi:
        metadata["io_abi"] = io_abi
    check_native_tables(metadata)
    check_mpegh_fd(sdk, metadata)
    check_ac4_asf(metadata, listing["files"])
    check_reader_notices(sdk, metadata, listing["files"])
    extras = {METADATA: (json.dumps(metadata, indent=2, sort_keys=True) + "\n").encode()}
    archive_name = stem + FORMATS[args.format]
    extras[README] = readme(metadata, archive_name).encode()
    digests = {**listing["files"], **{path: hashlib.sha256(data).hexdigest() for path, data in extras.items()}}
    extras[CHECKSUMS] = "".join(f"{digests[path]}  {path}\n" for path in sorted(digests)).encode()

    entries = {relative: ("file", path) for relative, path in files.items()}
    entries.update({relative: ("symlink", target) for relative, target in listing["symlinks"].items()})
    entries.update({relative: ("file", data) for relative, data in extras.items()})
    rows = archive_entries(entries, stem)
    mtime = revision.get("commit_time") or 0
    output.mkdir(parents=True, exist_ok=True)
    partial = output / f".{archive_name}.partial-{secrets.token_hex(4)}"
    try:
        (write_tar if args.format == "tar.gz" else write_zip)(partial, rows, mtime)
        target = output / archive_name
        os.replace(partial, target)
    finally:
        partial.unlink(missing_ok=True)
    sha = digest_file(target)
    (output / f"{archive_name}.sha256").write_text(f"{sha}  {archive_name}\n")
    record = package_record(metadata, target, sha)
    (output / f"{stem}.json").write_text(json.dumps(record, indent=2, sort_keys=True) + "\n")
    print(json.dumps({"archive": str(target), "sha256": sha, "size": target.stat().st_size,
                      "files": len(digests) + 1, "symlinks": len(listing["symlinks"]),
                      "build_paths_in_binaries": binary_leaks}, indent=2))
    return 0


def safe_parts(name: str) -> list[str]:
    """Portable package names; each part must remain a filename on the extraction host."""
    parts = name.split("/")
    for part in parts:
        if not part or part.endswith((" ", ".")) or "\\" in part or ":" in part:
            raise BuildError(f"unsafe archive path {name!r}")
        if os.name == "nt":
            reserved = os.path.isreserved(part) if hasattr(os.path, "isreserved") else PureWindowsPath(part).is_reserved()
            if reserved:
                raise BuildError(f"reserved Windows name in {name!r}")
    return parts


def member_target(root: Path, name: str) -> Path:
    stem, *parts = safe_parts(name)
    if stem != root.name:
        raise BuildError(f"unexpected top directory in {name!r}")
    target = root.joinpath(*parts)
    if not build_sdk.contains(root, target.resolve()):
        raise BuildError(f"archive member {name!r} leaves the package")
    return target


def check_link(root: Path, target: Path) -> None:
    try:
        resolved = target.resolve(strict=True)
    except (OSError, RuntimeError) as error:
        raise BuildError(f"unresolved package link {target}: {error}") from error
    if not build_sdk.contains(root, resolved) or not resolved.is_file():
        raise BuildError(f"{target} does not resolve to a file inside the package")


def extract(archive: Path, stem: str, destination: Path) -> list[str]:
    """Write regular files first, then in-package file links. No writes follow a link."""
    if len(safe_parts(stem)) != 1:
        raise BuildError(f"invalid package name {stem!r}")
    root = destination.resolve() / stem
    root.mkdir(parents=True)
    links = []
    executables = []

    def make_directory(target: Path, mode: int) -> None:
        if stat.S_IMODE(mode) != 0o755:
            raise BuildError(f"invalid archive directory permissions for {target}: {stat.S_IMODE(mode):04o}")
        target.mkdir(parents=True, exist_ok=True)

    def write_file(target, source, mode):
        # Check the original permissions even on Windows, where chmod only
        # changes read-only status and stat derives execution from the suffix.
        mode = stat.S_IMODE(mode)
        if mode not in (0o644, 0o755):
            raise BuildError(f"invalid archive permissions for {target}: {mode:04o}")
        if mode == 0o755:
            executables.append(target.relative_to(root).as_posix())
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as sink:
            shutil.copyfileobj(source, sink)
        target.chmod(mode)

    if archive.name.endswith(".zip"):
        with zipfile.ZipFile(archive) as data:
            for info in data.infolist():
                target = member_target(root, info.filename.removesuffix("/"))
                mode = info.external_attr >> 16
                if stat.S_IFMT(mode) not in (0, stat.S_IFDIR if info.is_dir() else stat.S_IFREG):
                    raise BuildError(f"unexpected ZIP member type: {info.filename}")
                if info.is_dir():
                    make_directory(target, mode)
                    continue
                with data.open(info) as source:
                    write_file(target, source, mode)
        return sorted(executables)
    with tarfile.open(archive, "r:gz") as data:
        for member in data:
            target = member_target(root, member.name)
            if member.isdir():
                make_directory(target, member.mode)
            elif member.isfile():
                with data.extractfile(member) as source:
                    write_file(target, source, member.mode)
            elif member.issym():
                safe_parts(member.linkname)
                target.parent.mkdir(parents=True, exist_ok=True)
                links.append((target, member.linkname))
            else:
                raise BuildError(f"unexpected archive member type: {member.name}")
    for target, linkname in links:
        os.symlink(linkname, target)
    # CMake installs chains of versioned library links. Check the final file once
    # all links exist, including links to members later in the archive.
    for target, _ in links:
        check_link(root, target)
    return sorted(executables)


def clean_environment(forbidden: list[Path]) -> dict[str, str]:
    """This environment without what points CMake, the loader or Python elsewhere, and
    without PATH entries in the given directories."""
    env = {}
    for name, value in os.environ.items():
        upper = name.upper()
        if upper in SEARCH_VARIABLES or upper.startswith(SEARCH_PREFIXES):
            continue
        env[name] = value
    for name in [n for n in env if n.upper() in ("PATH", "INCLUDE", "LIB", "LIBPATH")]:
        entries = [entry for entry in env[name].split(os.pathsep)
                   if entry and not any(build_sdk.contains(root, Path(entry).resolve()) for root in forbidden)]
        env[name] = os.pathsep.join(entries)
    return env


def run_json(command: list[str], env: dict, label: str, cwd: Path) -> dict:
    call = subprocess.run(command, cwd=cwd, env=env, capture_output=True, encoding="utf-8", timeout=600)
    if call.returncode != 0:
        raise BuildError(f"{label} failed with exit {call.returncode}: {call.stderr.strip()}")
    lines = [line for line in call.stdout.splitlines() if line.strip()]
    try:
        return json.loads(lines[-1])
    except (IndexError, ValueError) as error:
        raise BuildError(f"{label} printed no JSON: {call.stdout!r}") from error


def check_library(report: dict, label: str, root: Path, files: dict, sha256: str, *, path_key="library_path") -> None:
    """Match the loaded module to a verified file of this package, even for a same-version SDK."""
    path = Path(report.get(path_key) or "")
    if not path.is_absolute() or not build_sdk.contains(root, path.resolve()):
        raise BuildError(f"{label} loaded {path}, expected a library under {root}")
    relative = path.resolve().relative_to(root).as_posix()
    if files.get(relative) != sha256:
        raise BuildError(f"{label} loaded {path}, which differs from the library in the manifest")


PYTHON_CHECK = """
import json, sys
from pathlib import Path
root = Path(sys.argv[1])
sys.path.insert(0, str(root / "share/OpenObjectAudio/python"))
import ooa
library = ooa.Library.from_prefix(root)
report = library.capability_report()
report["module"] = ooa.__file__
report["library_path"] = str(library.path)
if (root / "include/ooa/io.h").is_file():
    report["io_abi"] = library.io_abi
    report["io_library_path"] = library._file_io._dll._name
print(json.dumps(report))
"""


def verify(args) -> int:
    archive = args.archive.resolve()
    work = args.work.resolve()
    if work.exists() and any(work.iterdir()):
        raise BuildError(f"--work {work} must be a new or empty directory")
    stem = next((archive.name[:-len(suffix)] for suffix in FORMATS.values() if archive.name.endswith(suffix)), None)
    if not stem:
        raise BuildError(f"{archive.name} is not a .tar.gz or .zip package")
    sidecar = archive.with_name(archive.name + ".sha256")
    try:
        expected, named = sidecar.read_text().split()
    except (OSError, ValueError) as error:
        raise BuildError(f"cannot read {sidecar.name}: {error}") from error
    actual = digest_file(archive)
    if named != archive.name or expected != actual:
        raise BuildError(f"{archive.name} has SHA-256 {actual}; {sidecar.name} records {expected} for {named}")
    result = {"tool": "sdk_package", "archive": archive.name, "sha256": actual}

    # A new directory whose path has a space: nothing of the build is at this location.
    extracted = work / "unpacked package"
    work.mkdir(parents=True, exist_ok=True)
    executables = extract(archive, stem, extracted)
    root = extracted / stem
    metadata = json.loads((root / METADATA).read_text())
    if metadata.get("schema") != SCHEMA:
        raise BuildError(f"expected {METADATA} schema {SCHEMA}; rebuild and package the SDK")
    if metadata.get("name") != stem:
        raise BuildError(f"{METADATA} names {metadata.get('name')!r}, the archive {stem!r}")

    listed = {}
    for line in (root / CHECKSUMS).read_text().splitlines():
        digest, _, path = line.partition("  ")
        if path in listed:
            raise BuildError(f"duplicate entry for {path!r} in {CHECKSUMS}")
        listed[path] = digest
    present = build_sdk.tree_listing(root)
    unlisted = sorted(set(present["files"]) - set(listed) - {CHECKSUMS})
    absent = sorted(set(listed) - set(present["files"]))
    changed = sorted(path for path, digest in listed.items() if present["files"].get(path, digest) != digest)
    if unlisted or absent or changed:
        raise BuildError(f"package contents differ from {CHECKSUMS}: unlisted {unlisted[:5]}, missing {absent[:5]}, "
                         f"changed {changed[:5]}")
    if present["symlinks"] != metadata["symlinks"]:
        raise BuildError(f"symbolic links {present['symlinks']} differ from {METADATA}: {metadata['symlinks']}")
    if executables != metadata["executables"] or present["executables"] != executables:
        raise BuildError(f"executable permissions differ from {METADATA}")
    if sorted(p for p in present["files"] if p.startswith(LICENSE_DIRS)) != metadata["licenses"]:
        raise BuildError(f"license files differ from {METADATA}")
    manifest = json.loads((root / "share/OpenObjectAudio/licenses/manifest.json").read_text())
    if manifest != metadata["dependencies"]:
        raise BuildError(f"dependency manifest differs from {METADATA}")
    io_abi = check_io(root, metadata, present["files"])
    if io_abi != metadata.get("io_abi"):
        raise BuildError(f"file I/O header ABI differs from {METADATA}")
    check_native_tables(metadata)
    check_mpegh_fd(root, metadata)
    check_ac4_asf(metadata, present["files"])
    sofa = check_reader_notices(root, metadata, present["files"])
    ace = ace_enabled(metadata)
    library_sha = manifest["OpenObjectAudio"]["sha256"]
    if header_abi(root / "include/ooa/ooa.h") != metadata["abi"]:
        raise BuildError(f"include/ooa/ooa.h does not declare ABI {metadata['abi']}")
    result["files"] = len(present["files"])
    # Only these three regular files were added after the installation tests.
    sdk_files = {name: sha for name, sha in present["files"].items() if name not in (METADATA, README, CHECKSUMS)}
    result["release_record_sha256"] = release_record_sha256(
        {**present, "files": sdk_files}, package_record(metadata, archive, actual))

    forbidden = [Path(path).resolve() for path in args.forbid]
    text_leaks, binary_leaks = scan({path: root / path for path in present["files"]},
                                    forbidden_roots({"forbidden": [str(path) for path in forbidden]}))
    if text_leaks:
        raise BuildError("package files name build-machine directories: "
                         + ", ".join(leak["file"] for leak in text_leaks[:20]))
    result["build_paths_in_binaries"] = binary_leaks

    # Build the installed examples against the unpacked prefix alone.
    env = clean_environment(forbidden)
    examples = work / "examples build"
    configure = ["cmake", "-S", str(root / EXAMPLES), "-B", str(examples), "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCMAKE_PREFIX_PATH={root}", "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
                 "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF"]
    if os.name == "nt":
        # Verify the original DLL in the unpacked prefix instead of a post-build copy.
        configure.append("-DOOA_COPY_RUNTIME_DLLS=OFF")
    for command in (configure, ["cmake", "--build", str(examples), "--config", "Release"]):
        call = subprocess.run(command, cwd=work, env=env, capture_output=True, text=True)
        if call.returncode != 0:
            raise BuildError(f"{' '.join(command)} failed:\n{call.stdout[-4000:]}{call.stderr[-4000:]}")
    found = build_sdk.cmake_cache(examples).get("OpenObjectAudio_DIR")
    if not found or not build_sdk.contains(root.resolve(), Path(found).resolve()):
        raise BuildError(f"the examples found OpenObjectAudio at {found!r}, not in the unpacked package")
    program = build_sdk.built_program(examples, "ooa_c_capabilities", "Release")
    if program is None:
        raise BuildError("the examples build produced no ooa_c_capabilities")
    if os.name == "nt":
        env["PATH"] = str(root / "bin") + os.pathsep + env["PATH"]
    c_report = run_json([str(program)], env, "ooa_c_capabilities", work)
    check_library(c_report, "ooa_c_capabilities", root, present["files"], library_sha)
    abi = [metadata["abi"]["major"], metadata["abi"]["minor"]]
    available = sorted(name for name, on in c_report["features"].items() if on)
    problems = []
    if c_report["header_abi"] != abi or c_report["library_abi"] != abi:
        problems.append(f"ABI {c_report['header_abi']} in the header, {c_report['library_abi']} in the library, "
                        f"{abi} in {METADATA}")
    if c_report["library_version"] != metadata["version"]:
        problems.append(f"library version {c_report['library_version']}, package {metadata['version']}")
    if available != sorted(metadata["features"]):
        problems.append(f"library modules {available}, package {sorted(metadata['features'])}")
    result["c_example"] = c_report

    python_report = run_json([sys.executable, "-I", "-B", "-c", PYTHON_CHECK, str(root)], env, "Python wrapper", work)
    check_library(python_report, "Python wrapper", root, present["files"], library_sha)
    if not build_sdk.contains(root.resolve(), Path(python_report.pop("module")).resolve()):
        problems.append("Python imported ooa from outside the package")
    if [python_report["abi_major"], python_report["abi_minor"]] != abi \
            or python_report["library_version"] != metadata["version"] \
            or python_report["features"] != c_report["features"]:
        problems.append(f"Python reports ABI {python_report['abi_major']}.{python_report['abi_minor']}, version "
                        f"{python_report['library_version']} and {python_report['features']}")
    if io_abi:
        check_library(python_report, "Python libooa_io", root, present["files"],
                      manifest["OpenObjectAudioIO"]["sha256"], path_key="io_library_path")
        if python_report.get("io_abi") != [io_abi["major"], io_abi["minor"]]:
            problems.append(f"loaded libooa_io ABI differs from {METADATA}")
    result["python"] = python_report
    if ace is not None and python_report.get("dts_native_ace") != ace:
        problems.append(f"Python reports dts_native_ace={python_report.get('dts_native_ace')}, package {ace}")

    cli = root / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")
    components = build_sdk.CONFIG_COMPONENTS[metadata["configuration"]]
    if cli.is_file() != (components is None or "cli-boost" in components):
        raise BuildError(f"CLI installation differs from the {metadata['configuration']} configuration")
    if cli.is_file():
        cli_report = run_json([str(cli), "capabilities", "--library-path"], env, "ooa capabilities", work)
        check_library(cli_report, "ooa capabilities", root, present["files"], library_sha)
        if ace is not None and cli_report.get("dts_native_ace") != ace:
            problems.append(f"ooa capabilities reports dts_native_ace={cli_report.get('dts_native_ace')}, package {ace}")
        if cli_report.get("cli_truehd_sofa", False) != sofa:
            problems.append(f"ooa capabilities reports cli_truehd_sofa={cli_report.get('cli_truehd_sofa')}, "
                            f"package {sofa}")
        if cli_report["features"] != c_report["features"] or [cli_report["abi_major"], cli_report["abi_minor"]] != abi \
                or cli_report["library_version"] != metadata["version"]:
            problems.append(f"ooa capabilities reports {cli_report['features']}")
        result["cli"] = {key: cli_report[key] for key in ("abi_major", "abi_minor", "library_version",
                                                          "library_path", "features")}
        if "cli_truehd_sofa" in cli_report:
            result["cli"]["cli_truehd_sofa"] = cli_report["cli_truehd_sofa"]
    if problems:
        raise BuildError("; ".join(problems))
    result["status"] = "ok"
    (work / "ooa-package-verify.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return 0


def add_commands(commands) -> None:
    pack = commands.add_parser("package", help="pack a built, tested and published release SDK into one archive")
    pack.add_argument("--config", choices=tuple(build_sdk.CONFIG_FEATURES), default="full")
    pack.add_argument("--build", type=Path, required=True, help="the --build directory of the build")
    pack.add_argument("--install", type=Path, required=True, help="the --install directory of the build")
    pack.add_argument("--output", type=Path, required=True, help="directory for the archive and its records")
    pack.add_argument("--format", choices=tuple(FORMATS), default="zip" if os.name == "nt" else "tar.gz")
    pack.add_argument("--allow-dirty", action="store_true",
                      help="package an SDK built from uncommitted changes; the name and records say so")
    check = commands.add_parser("verify-package", help="unpack a trusted SDK, build and run its examples and tools")
    check.add_argument("archive", type=Path)
    check.add_argument("--work", type=Path, required=True, help="new or empty directory to unpack and build in")
    check.add_argument("--forbid", type=Path, action="append", default=[],
                       help="directory of the build machine (source, cache, build, install) the package must not "
                            "name; its PATH entries are dropped (repeatable)")


def main(args) -> int:
    try:
        return package(args) if args.command == "package" else verify(args)
    except (BuildError, OSError, ValueError, KeyError, tarfile.TarError, zipfile.BadZipFile,
            subprocess.TimeoutExpired) as error:
        print(f"[sdk_package] error: {error}", file=sys.stderr)
        return 1
