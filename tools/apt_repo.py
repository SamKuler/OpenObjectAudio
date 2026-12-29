#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a signed, local APT suite from one binary release of OpenObjectAudio."""
import argparse
from email.utils import formatdate
import gzip
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


POOL = Path("pool/main/o/openobjectaudio")


def output(*args, cwd=None):
    return subprocess.check_output(args, cwd=cwd)


def retain_previous(root, previous, suite, arches):
    """Keep cached Release and Packages requests usable across a suite switch."""
    old = previous / "dists" / suite
    if not (old / "Release").is_file():
        raise ValueError(f"Missing previous suite {suite} in {previous}")
    for index in (old / "main").glob("binary-*"):
        if index.name.removeprefix("binary-") not in arches:
            raise ValueError(f"Missing previously published architecture: {index.name}")
    # Copy only immutable URLs, after building the current catalog. Older
    # binaries must remain downloadable without becoming install candidates.
    for path in (previous / POOL).glob("*.deb"):
        dest = root / POOL / path.name
        if dest.exists():
            if path.read_bytes() != dest.read_bytes():
                raise ValueError(f"Package bytes changed for {path.name}; increase the package revision")
        else:
            shutil.copyfile(path, dest)
    for path in (old / "main").glob("binary-*/by-hash/*/*"):
        dest = root / path.relative_to(previous)
        if not dest.exists():
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, dest)


def write_catalog(index, catalog):
    index.mkdir(parents=True)
    packages = index / "Packages"
    packages.write_bytes(catalog)
    compressed = index / "Packages.gz"
    compressed.write_bytes(gzip.compress(catalog, compresslevel=9, mtime=0))
    return packages, compressed


def add_hashes(files):
    # Create immutable URLs only after apt-ftparchive has scanned the suite.
    for path in files:
        data = path.read_bytes()
        for digest in (hashlib.sha256(data), hashlib.sha512(data)):
            directory = path.parent / "by-hash" / digest.name.upper()
            directory.mkdir(parents=True, exist_ok=True)
            (directory / digest.hexdigest()).hardlink_to(path)


def index_packages(root, suite, packages, previous=None):
    recipes = Path(__file__).resolve().parents[1] / "packaging"
    version_expected = output("dpkg-parsechangelog", "-SVersion", cwd=recipes).decode().strip()
    expected = set(output("dh_listpackages", cwd=recipes).decode().split())
    independent = set(output("dh_listpackages", "-i", cwd=recipes).decode().split())
    pool = root / POOL
    pool.mkdir(parents=True)
    arches = set()
    for path in packages:
        name, version, arch = (output("dpkg-deb", "-f", path, field).decode().strip()
                               for field in ("Package", "Version", "Architecture"))
        if name.endswith("-dbgsym"):
            continue
        if (name not in expected or version != version_expected or not re.fullmatch(r"[a-z0-9-]+", arch)
                or (arch == "all") != (name in independent)):
            raise ValueError(f"Expected a binary from openobjectaudio {version_expected}, got {name} {version} {arch} in {path}")
        if arch != "all":
            arches.add(arch)
        dest = pool / f"{name}_{version.replace(':', '%3a')}_{arch}.deb"
        if dest.parent != pool or dest.exists():
            raise ValueError(f"Invalid or duplicate package name in {path}")
        shutil.copyfile(path, dest)
    if not arches:
        raise ValueError("Supply at least one architecture-specific binary")

    dist = root / "dists" / suite
    files = []
    for arch in sorted(arches):
        index = dist / "main" / f"binary-{arch}"
        catalog = output("dpkg-scanpackages", "--arch", arch, "pool", "/dev/null", cwd=root)
        listed = set(re.findall(r"^Package: (.+)$", catalog.decode(), re.MULTILINE))
        if expected != listed:
            raise ValueError(f"Incomplete package list for {arch}: missing {sorted(expected - listed)}")
        files.extend(write_catalog(index, catalog))

    fields = {"Origin": "OpenObjectAudio", "Label": "OpenObjectAudio", "Suite": suite, "Codename": suite,
              "Architectures": " ".join(sorted(arches)), "Components": "main", "Acquire-By-Hash": "yes"}
    if "SOURCE_DATE_EPOCH" in os.environ:
        fields["Date"] = formatdate(int(os.environ["SOURCE_DATE_EPOCH"]), usegmt=True)
    options = [f"-oAPT::FTPArchive::Release::{k}={v}" for k, v in fields.items()]
    release = dist / "Release"
    release.write_bytes(output("apt-ftparchive", *options, "release", ".", cwd=dist))
    add_hashes(files)
    if previous is not None:
        retain_previous(root, previous, suite, arches)
    return release


def assemble(root, suite, key, packages, previous=None):
    release = index_packages(root, suite, packages, previous)
    dist = release.parent
    for mode, name in (("--clearsign", "InRelease"), ("--detach-sign", "Release.gpg")):
        subprocess.run(["gpg", "--batch", "--armor", "--local-user", key,
                        "--output", dist / name, mode, release], check=True)
    public = root / "ooa-archive-keyring.gpg"
    public.write_bytes(output("gpg", "--batch", "--export-options", "export-minimal", "--export", key))
    subprocess.run(["gpgv", "--keyring", public, dist / "InRelease"], check=True)
    subprocess.run(["gpgv", "--keyring", public, dist / "Release.gpg", release], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite", required=True, help="distribution codename, e.g. trixie or noble")
    parser.add_argument("--key", required=True, help="full signing key fingerprint in the active GnuPG keyring")
    parser.add_argument("--output", required=True, type=Path, help="new local directory")
    parser.add_argument("--previous", type=Path, help="retain immutable downloads from this previous local suite")
    parser.add_argument("packages", type=Path, nargs="+")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-z][a-z0-9-]*", args.suite):
        parser.error("invalid distribution codename")
    if not re.fullmatch(r"(?:[a-fA-F0-9]{40}|[a-fA-F0-9]{64})", args.key):
        parser.error("provide a full key fingerprint")
    target = args.output.absolute()
    if target.exists() or target.is_symlink():
        parser.error("output must be a new directory")
    with tempfile.TemporaryDirectory(dir=target.parent) as stage:
        root = Path(stage) / "repo"
        assemble(root, args.suite, args.key, args.packages, args.previous)
        root.rename(target)


if __name__ == "__main__":
    main()
