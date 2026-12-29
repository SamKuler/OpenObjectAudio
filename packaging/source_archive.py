#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Export a committed OpenObjectAudio source release and a SHA-256 sidecar."""
import argparse
import gzip
import hashlib
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def release():
    version = (ROOT / "VERSION").read_text().strip()
    first = (ROOT / "packaging/debian/changelog").read_text().splitlines()[0]
    match = re.match(r"openobjectaudio \(([0-9]+\.[0-9]+\.[0-9]+)(?:~preview([1-9][0-9]*))?-([1-9][0-9]*)\) ", first)
    if not match or match[1] != version:
        raise SystemExit(f"VERSION ({version}) and Debian changelog must describe one release: {first}")
    return version, match[2], int(match[3])


def export(directory):
    commit = subprocess.check_output(["git", "rev-parse", "--verify", "HEAD"], cwd=ROOT, text=True).strip()
    if subprocess.run(["git", "diff", "--quiet", commit, "--"], cwd=ROOT).returncode:
        raise SystemExit("Commit tracked changes before exporting the release")
    version, preview, revision = release()
    stem = f"openobjectaudio-{version}" + (f"-preview{preview}" if preview else "")
    if revision > 1:
        stem += f"-r{revision}"
    # Git records modes, commit time and the commit ID, independently of checkout mtimes.
    tar = subprocess.check_output(["git", "-c", "tar.umask=0022", "-c", "core.autocrlf=false",
                                   "archive", "--format=tar", f"--prefix={stem}/", commit], cwd=ROOT)
    directory.mkdir(parents=True, exist_ok=True)
    archive = directory / f"{stem}.tar.gz"
    with archive.open("xb") as stream:
        with gzip.GzipFile(filename="", mode="wb", fileobj=stream, mtime=0, compresslevel=9) as out:
            out.write(tar)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    archive.with_suffix(".gz.sha256").write_text(f"{digest}  {archive.name}\n")
    return archive


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="directory for the source archive and checksum")
    print(export(parser.parse_args().output))
