# SPDX-License-Identifier: Apache-2.0
"""Repack the unmodified Eigen header tree and its notices, without tests or unsupported modules."""
import gzip
import hashlib
import io
import json
from pathlib import Path
import sys
import tarfile


def bundle(source, output):
    eigen = json.loads(Path(__file__).with_name("pinned.json").read_bytes())["dependencies"]["eigen"]
    data = source.read_bytes()
    if hashlib.sha256(data).hexdigest() != eigen["archive_sha256"]:
        raise SystemExit("Eigen source archive differs from third_party/libear/pinned.json")
    # The pinned tar determines member order. Discard machine and filesystem metadata.
    with tarfile.open(fileobj=io.BytesIO(data)) as upstream, output.open("wb") as destination:
        with gzip.GzipFile(filename="", mode="wb", fileobj=destination, mtime=0, compresslevel=9) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.USTAR_FORMAT) as archive:
                for member in upstream:
                    path = member.name.removeprefix(eigen["archive_root"] + "/")
                    if member.isfile() and (path.startswith("Eigen/") or path in eigen["license_files"]):
                        header = tarfile.TarInfo(f"eigen-{eigen['version']}/{path}")
                        header.size = member.size
                        archive.addfile(header, upstream.extractfile(member))


if __name__ == "__main__":
    bundle(Path(sys.argv[1]), Path(sys.argv[2]))
