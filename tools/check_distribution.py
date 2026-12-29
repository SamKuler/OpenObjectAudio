#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare the installed Full SDK's notices, sources and patches with its pinned inputs."""
import argparse
import hashlib
import json
from pathlib import Path
import tarfile

import build_sdk


def require(condition, label):
    if not condition:
        raise ValueError(f"missing or mismatched {label}")


def members(source, names):
    # Work directly on the archives, including plain git archive and Boost's large tar.xz.
    wanted = set(names)
    with tarfile.open(source, "r|*") as archive:
        for item in archive:
            name = item.name.partition("/")[2]
            if item.isfile() and name in wanted:
                yield name, archive.extractfile(item).read()
                wanted.remove(name)
                if not wanted:
                    return
    raise ValueError(f"missing archive members: {sorted(wanted)}")


def check_eigen(root, source, receipt):
    pin = build_sdk.load_json("third_party/libear/pinned.json")["dependencies"]["eigen"]
    require(receipt.get("file") == "eigen/sources.tar.gz", "bundled Eigen source")
    require(build_sdk.digest_file(root / "eigen/SOURCE.md") == receipt["notice_sha256"], "Eigen source notice")
    bundle = root / receipt["file"]
    require(build_sdk.digest_file(bundle) == receipt["sha256"], "Eigen bundle SHA-256")
    with tarfile.open(source) as archive:
        expected = {}
        for item in archive:
            name = item.name.partition("/")[2]
            if item.isfile() and (name.startswith("Eigen/") or name in pin["license_files"]):
                expected[f"eigen-{pin['version']}/{name}"] = archive.extractfile(item).read()
    with tarfile.open(bundle, "r:gz") as archive:
        for item in archive:
            require(item.isfile() and item.name in expected and
                    archive.extractfile(item).read() == expected.pop(item.name), f"Eigen member {item.name}")
    require(not expected, f"Eigen members {sorted(expected)}")


def check_distribution(prefix, directories, c_only):
    share = prefix / "share"
    root = share / "OpenObjectAudio/licenses"
    cli = root.parent / "cli-licenses/boost"
    manifest = json.loads((root / "manifest.json").read_bytes())
    pins, _ = build_sdk.recipes(with_dts_core=True, with_dts_vq=True, with_dts_ace="dts-ace" in manifest,
                                with_ac4_asf="ac4-asf" in manifest, with_ac4_ajoc="ac4-ajoc" in manifest,
                                with_eac3_aht=True)
    sources = build_sdk.scan_materials(directories, pins)
    require(sources.keys() == pins.keys(), f"materials {sorted(pins.keys() - sources.keys())}")
    ear = manifest["libear"]["dependencies"]
    oar = manifest["oar"]["dependencies"]
    iamf = manifest["iamf"]["dependencies"]
    boost = json.loads((cli / "ooa-cli-boost.json").read_bytes())
    records = {"libadm": manifest["adm"], "libiamf": manifest["iamf"], "kissfft": manifest["qmf-kissfft"],
               "etsi-joc": manifest["etsi"], "etsi-isf": manifest["isf"], "etsi-eac3-aht": manifest["eac3-aht"],
               "etsi-dts": manifest["dts-core"], "dts-vq": manifest["dts-core"]["vq"]}
    for material, key in (("etsi-dts-ace", "dts-ace"), ("etsi-ac4-asf", "ac4-asf")):
        if key in manifest:
            records[material] = manifest[key]
    if "ac4-ajoc" in manifest:
        records["etsi-ac4-ajoc-pdf"] = manifest["ac4-ajoc"]["part1_pdf"]
    for key, pin in pins.items():
        entry = records.get(key) or manifest.get(key) or ear.get(key) or oar.get(key) or iamf[key]
        digest = entry.get("archive_sha256") or entry.get("pdf_sha256") or entry.get("sha256")
        url = entry.get("archive_url") or entry.get("source_url") or entry.get("url")
        require((digest, url) == (pin["sha256"], pin.get("url")), f"{key} source receipt")
    for entry in (oar["eigen"], manifest["eigen-source"]):
        require(entry["archive_sha256"] == pins["eigen"]["sha256"] and
                entry["archive_url"] == pins["eigen"]["url"], "Eigen source receipt")
    require(boost["archive_sha256"] == pins["boost"]["sha256"] and
            boost["archive_url"] == pins["boost"]["url"] and "command" not in boost, "CLI Boost receipt")
    check_eigen(root, sources["eigen"], manifest["eigen-source"])
    _, definitions = next(members(sources["libadm"], ["resources/common_definitions.xml"]))
    require(hashlib.sha256(definitions).hexdigest() == manifest["adm"]["common_definitions_sha256"],
            "embedded ADM common definitions")

    # Keys are paths inside each upstream archive after removing its top directory.
    dependencies = build_sdk.load_json("third_party/libear/pinned.json")["dependencies"]
    notices = {
        "libear": {"LICENSE": "libear/libear/LICENSE",
                   **{"submodules/kissfft/" + name: "libear/kissfft/" + name
                      for name in dependencies["kissfft"]["license_files"]}},
        "eigen": {name: "libear/eigen/" + name for name in dependencies["eigen"]["license_files"]},
        "xsimd": {"LICENSE": "libear/xsimd/LICENSE"},
        "boost": {"LICENSE_1_0.txt": "libear/boost/LICENSE_1_0.txt"},
        "libadm": {"LICENSE": "adm/libadm/LICENSE", "submodules/rapidxml/license.txt": "adm/rapidxml/license.txt"},
        "expat": {"COPYING": "adm/expat/COPYING"},
        "libbw64": {"LICENSE": "libbw64/LICENSE"},
        "zlib": {"LICENSE": "zlib/LICENSE"},
        "kissfft": {"COPYING": "qmf-kissfft/COPYING", "LICENSES/BSD-3-Clause": "qmf-kissfft/BSD-3-Clause"},
        "oar": {"LICENSE": "oar/oar/LICENSE", "PATENTS": "oar/oar/PATENTS"},
        "pffft": {"pffft.h": "oar/pffft/LICENSE-header.h"},
        "abseil": {"LICENSE": "oar/abseil/LICENSE"},
        "libiamf": {"code/LICENSE": "iamf/libiamf/LICENSE", "code/PATENTS": "iamf/libiamf/PATENTS",
                    "code/src/iamf_dec/resample.license": "iamf/libiamf/speex-resampler.license",
                    "code/dep_external/src/wav/dep_wavwriter.license": "iamf/libiamf/dep_wavwriter.license"},
        "opus": {"COPYING": "iamf/opus/COPYING"},
        "flac": {"COPYING.Xiph": "iamf/flac/COPYING.Xiph"},
    }
    expected = {"OpenObjectAudio/LICENSE": (build_sdk.ROOT / "LICENSE").read_bytes()}
    for origin, mapping in notices.items():
        for name, data in members(sources[origin], mapping):
            expected[mapping[name]] = data
    for name in ("COPYING.MPL2", "COPYING.README"):
        expected["oar/eigen/" + name] = expected["libear/eigen/" + name]
    expected["adm/boost/LICENSE_1_0.txt"] = expected["libear/boost/LICENSE_1_0.txt"]
    cli_files = {"LICENSE_1_0.txt": expected["adm/boost/LICENSE_1_0.txt"],
                 "ooa-cli-boost.json": (cli / "ooa-cli-boost.json").read_bytes()}

    third_party = build_sdk.ROOT / "third_party"
    expected["libear/libear/NOTICE"] = (third_party / "libear/NOTICE").read_bytes()
    for name in ("oar/binaural-filters.json", "etsi/NOTICE.md",
                 "aac-lc/LICENSE", "aac-lc/NOTICE", "mpegh-aac/LICENSE", "mpegh-aac/NOTICE"):
        expected[name] = (third_party / name).read_bytes()
    for component in ("libear", "libbw64", "iamf", "oar", "adm"):
        folder = "bw64" if component == "libbw64" else component
        pin = build_sdk.load_json(f"third_party/{folder}/pinned.json")
        if component == "adm":
            digests = {"libadm-dom-bridge.patch": pin["adm"]["patch_sha256"]}
            require(manifest["adm"]["patch_sha256"] == pin["adm"]["patch_sha256"], "ADM patch receipt")
        else:
            digests = pin["patches_sha256"]
            require(manifest[component]["patches_sha256"] == digests, f"{component} patch receipt")
        for patch, digest in digests.items():
            path = third_party / folder / patch
            require(build_sdk.digest_file(path) == digest, patch)
            expected[f"{component}/{patch}"] = path.read_bytes()
    measurement = "dts-core/vq-measurement-source.json"
    expected[measurement] = (root / measurement).read_bytes()
    dts = build_sdk.load_json("third_party/etsi/dts-pinned.json")
    require(json.loads(expected[measurement]) == dts["vq_measurement_source"], "DTS measurement reference")
    expected["eigen/sources.tar.gz"] = (root / "eigen/sources.tar.gz").read_bytes()
    expected["eigen/SOURCE.md"] = (root / "eigen/SOURCE.md").read_bytes()

    checked = {}

    def compare(directory, files):
        for name, data in files.items():
            path = directory / name
            require(path.read_bytes() == data, f"{path} contents")
            checked[path.relative_to(prefix).as_posix()] = hashlib.sha256(data).hexdigest()

    compare(root, expected)
    compare(cli, cli_files)
    standalone = {name.replace("qmf-kissfft/", "kissfft/"): data for name, data in expected.items()}
    if not c_only:
        for sdk, folders in (("Adm", {"OpenObjectAudio", "adm", "libbw64", "libear", "eigen", "zlib"}),
                             ("Iamf", {"OpenObjectAudio", "oar", "iamf", "eigen", "aac-lc", "mpegh-aac", "kissfft"})):
            compare(share / f"OpenObjectAudio{sdk}/licenses",
                    {name: data for name, data in standalone.items() if name.partition("/")[0] in folders})
    streams = share / "OOAStreams"
    if streams.is_dir():
        standalone["LICENSE"] = standalone.pop("OpenObjectAudio/LICENSE")
        compare(streams, standalone)
        compare(streams / "boost", cli_files)
        dependencies = json.loads((streams / "dependencies.json").read_bytes())
        manifest.pop("OpenObjectAudioIO", None)
        manifest["OpenObjectAudio"].pop("sha256")
        require(dependencies == manifest, "stream-tools dependencies")
    return {"materials": {key: pin["sha256"] for key, pin in pins.items()}, "files": checked}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--materials", type=Path, action="append", required=True)
    parser.add_argument("--c-only", action="store_true", help="omit the standalone C++ SDKs, e.g. Debian")
    args = parser.parse_args()
    try:
        print(json.dumps(check_distribution(args.prefix, args.materials, args.c_only), indent=2, sort_keys=True))
    except (OSError, KeyError, ValueError, tarfile.TarError, build_sdk.BuildError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
