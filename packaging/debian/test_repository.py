# SPDX-License-Identifier: Apache-2.0
"""Check local APT index generation and updates before signing a release."""
from email.parser import BytesParser
from email.utils import parsedate_to_datetime
import gzip
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import apt_repo


def check_downloads(release):
    fields = BytesParser().parsebytes(release.read_bytes())
    if fields["Acquire-By-Hash"] != "yes":
        raise SystemExit("Clients cannot request indexes by content hash")
    if parsedate_to_datetime(fields["Date"]).timestamp() != int(os.environ["SOURCE_DATE_EPOCH"]):
        raise SystemExit("Release does not preserve the requested publication date")
    for algorithm in ("SHA256", "SHA512"):
        for row in fields[algorithm].splitlines():
            if not row.strip():
                continue
            digest, size, name = row.split()
            index = release.parent / name
            data = (index.parent / "by-hash" / algorithm / digest).read_bytes()
            if (len(data) != int(size) or hashlib.new(algorithm, data).hexdigest() != digest
                    or data != index.read_bytes()):
                raise SystemExit(f"Invalid immutable download for {name}")
            if index.suffix == ".gz" and gzip.decompress(data) != index.with_suffix("").read_bytes():
                raise SystemExit(f"Compressed and plain indexes disagree for {name}")


def check_repository(work, packages):
    suite = "noble"
    os.environ["SOURCE_DATE_EPOCH"] = "1767225600"
    incomplete = [p for p in packages if not p.name.startswith("python3-ooa_")]
    try:
        apt_repo.index_packages(work / "incomplete", suite, incomplete)
    except ValueError:
        pass
    else:
        raise SystemExit("Indexed libooa-dev without its Python dependency")
    first, second = work / "first", work / "second"
    release = apt_repo.index_packages(first, suite, packages)
    check_downloads(release)

    # Exercise a previously published by-hash URL and a real older .deb
    # without advertising the fixture in the new catalog.
    pool = first / apt_repo.POOL
    fixture = work / "fixture"
    (fixture / "DEBIAN").mkdir(parents=True)
    (fixture / "DEBIAN/control").write_text(
        "Package: python3-ooa\nArchitecture: all\nVersion: 0.1~fixture1-1\n"
        "Maintainer: OOA CI <ci@example.invalid>\nDescription: APT update test fixture\n")
    previous = pool / "python3-ooa_0.1~fixture1-1_all.deb"
    subprocess.run(["dpkg-deb", "--build", fixture, previous], check=True)
    old = apt_repo.output("dpkg-scanpackages", "--multiversion", "pool", "/dev/null", cwd=first)
    indexes = sorted(release.parent.glob("main/binary-*/Packages"))
    index = indexes[0]
    archived = index.parent / "by-hash/SHA256" / hashlib.sha256(old).hexdigest()
    archived.write_bytes(old)
    updated = apt_repo.index_packages(second, suite, reversed(packages), first)
    if updated.read_bytes() != release.read_bytes():
        raise SystemExit("Input order or retained downloads changed the Release index")
    check_downloads(updated)
    for path in (archived, previous):
        if (second / path.relative_to(first)).read_bytes() != path.read_bytes():
            raise SystemExit(f"Broken cached APT download for {path.name}")
    # Different bytes at the same pool URL would break a cached Packages file.
    next((second / apt_repo.POOL).glob("libooa0_*.deb")).write_bytes(b"changed")
    try:
        apt_repo.retain_previous(second, first, suite, {p.parent.name.removeprefix("binary-") for p in indexes})
    except ValueError:
        pass
    else:
        raise SystemExit("Accepted changed package bytes under the same revision")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        check_repository(Path(directory), sorted(Path(sys.argv[1]).glob("*.deb")))
