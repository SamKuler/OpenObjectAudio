# SPDX-License-Identifier: Apache-2.0
"""Check the payloads of the installed Debian packages after debug splitting."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import subprocess
import sysconfig


def payload(package):
    files = subprocess.check_output(["dpkg-query", "--listfiles", package], text=True)
    hashes = {}
    for line in files.splitlines():
        path = Path(line)
        if not path.is_file() or path.is_symlink():
            continue
        with path.open("rb") as stream:
            hashes[path] = hashlib.file_digest(stream, "sha256").hexdigest()
    return hashes


def check_install(prefix):
    lib = prefix / "lib" / sysconfig.get_config_var("MULTIARCH")
    share = prefix / "share"
    sdk = share / "OpenObjectAudio"
    licenses = sdk / "licenses"
    manifest = json.loads((licenses / "manifest.json").read_bytes())
    io = manifest["OpenObjectAudioIO"]
    arch = subprocess.check_output(["dpkg", "--print-architecture"], text=True).strip()
    packages = {name: payload(name) for name in ("libooa-dev", "ooa", "python3-ooa")}
    for stem, package, soname in (("ooa", "libooa0", "0"), ("ooa_io", "libooa-io0", "0"),
                                  ("ooa_transport_host", "libooa-transport1", "1")):
        packages[package] = payload(f"{package}:{arch}")
        link = lib / f"lib{stem}.so"
        runtime = link.with_name(f"{link.name}.{soname}")
        if not link.samefile(runtime) or runtime.resolve() not in packages[package]:
            raise SystemExit(f"{link} does not select the installed {package} runtime")
    if (packages["libooa0"][(lib / "libooa.so.0").resolve()] != manifest["OpenObjectAudio"]["sha256"]
            or packages["libooa-io0"][lib / io["file"]] != io["sha256"]):
        raise SystemExit("SDK manifest differs from the packaged libraries")

    if io.get("backend") != "native" or "FFmpeg" in io:
        raise SystemExit("Expected the native file I/O runtime")
    docs = share / "doc/libooa0/licenses"
    notices = {path.relative_to(licenses): digest for path, digest in packages["libooa-dev"].items()
               if path.is_relative_to(licenses) and path.suffix not in (".json", ".patch")}
    runtime = {}
    for path, digest in packages["libooa0"].items():
        if not path.is_relative_to(docs):
            continue
        name = path.relative_to(docs)
        # Undo dh_compress only for notices distributed uncompressed in the SDK.
        # Compare source archives byte-for-byte, including their compression.
        if name.suffix == ".gz" and name not in notices:
            name = name.with_suffix("")
            with gzip.open(path) as stream:
                digest = hashlib.file_digest(stream, "sha256").hexdigest()
        runtime[name] = digest
    if runtime != notices:
        raise SystemExit(f"Runtime and SDK notices differ: {runtime.items() ^ notices.items()}")
    if packages["ooa"][sdk / "cli-licenses/boost/LICENSE_1_0.txt"] != runtime[Path("adm/boost/LICENSE_1_0.txt")]:
        raise SystemExit("The CLI and ADM reader ship different Boost licences")

    # The release keeps attribution and provenance, including the hashes below.
    local = {manifest[kind][key] for kind in ("etsi", "isf")
             for key in ("archive_sha256", "member_sha256", "generated_header_sha256")}
    aht, dts = manifest["eac3-aht"], manifest["dts-core"]
    local.update((aht["pdf_sha256"], aht["header_sha256"], dts["pdf_sha256"], dts["vq"]["sha256"]))
    local.update(dts["output_sha256"].values())
    streams = share / "OOAStreams"
    if (packages["ooa"][streams / "etsi/NOTICE.md"] != runtime[Path("etsi/NOTICE.md")]
            or json.loads((streams / "dts-core/provenance.json").read_bytes()) != dts):
        raise SystemExit("Command-line DTS provenance or ETSI notice differs from the native SDK")
    for key, directory in (("MPEGH_AAC", "mpegh-aac"), ("AAC_LC", "aac-lc")):
        tables = licenses / directory
        pin = json.loads((tables / "pinned.json").read_bytes())
        if pin != manifest[key]:
            raise SystemExit(f"{key} spectral data differs from the SDK receipt")
        for name in ("LICENSE", "NOTICE"):
            if runtime.get(Path(directory) / name) != pin["source_sha256"][name]:
                raise SystemExit(f"{directory}/{name} differs from its pinned source")
        local.add(pin["header_sha256"])
        local.update(digest for name, digest in pin["source_sha256"].items() if name.endswith(".c"))
    for files in packages.values():
        for path, digest in files.items():
            if digest in local or path.name == "tables.json":
                raise SystemExit(f"Build-only table material shipped in {path}")
    print(f"Checked {len(packages)} Debian packages for {lib.name} and both installed library receipts")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    check_install(parser.parse_args().prefix.resolve())
