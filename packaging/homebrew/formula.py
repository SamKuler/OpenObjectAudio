# SPDX-License-Identifier: Apache-2.0
"""Render Formula/libooa.rb using the Full SDK pins from this release checkout."""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
from string import Template
import subprocess
import sys
import tarfile
from urllib.parse import urlsplit


sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from source_archive import ROOT, release


def check_archive(archive):
    # The trusted material resolver and all of its pins must match the version being packaged.
    inputs = ["VERSION", "CMakeLists.txt", "packaging/debian/changelog", "tools/build_sdk.py"]
    inputs.extend(p.relative_to(ROOT).as_posix() for p in (ROOT / "third_party").rglob("*pinned.json"))
    with tarfile.open(archive, "r:gz") as source:
        roots = [PurePosixPath(m.name).parent for m in source if m.isfile()
                 and PurePosixPath(m.name).name == "VERSION" and len(PurePosixPath(m.name).parts) <= 2]
        if len(roots) != 1:
            raise SystemExit("Expected one OpenObjectAudio source root with VERSION")
        for name in inputs:
            try:
                member = source.getmember((roots[0] / name).as_posix())
            except KeyError:
                raise SystemExit(f"Missing release input: {name}") from None
            if not member.isfile() or source.extractfile(member).read() != (ROOT / name).read_bytes():
                raise SystemExit(f"Release input differs from this checkout: {name}")


def full_materials(directories):
    # Read the trusted checkout's pins without executing the input archive.
    sdk = ROOT / "tools/build_sdk.py"
    command = [sys.executable, "-B", sdk, "materials", "--config", "full"]
    for directory in directories:
        command.extend(["--check", directory])
    result = subprocess.run(command, stdout=subprocess.PIPE)
    if result.returncode in (3, 4):
        missing = [row["name"] for row in json.loads(result.stdout) if not row["present"]]
        raise SystemExit(f"Missing or incorrect Full SDK archives: {', '.join(missing)}")
    result.check_returncode()
    return json.loads(result.stdout)


def ruby_string(value):
    return json.dumps(value, ensure_ascii=False).replace("#", r"\#")


def resource(row):
    name = ruby_string(row["name"])
    if "git" in row and not row.get("present"):
        git = row["git"]
        spec = f'url {ruby_string(git["url"])}, revision: {ruby_string(git["commit"])}'
        if git["paths"]:
            path, = git["paths"]
            spec += f", only_path: {ruby_string(path)}"
    else:
        url = Path(row["present"]).as_uri() if row.get("present") else row["url"]
        spec = f'url {ruby_string(url)}\n    sha256 {ruby_string(row["sha256"])}'
    return f"  resource {name} do\n    {spec}\n  end"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="source .tar.gz, optionally with one enclosing directory")
    parser.add_argument("--url", help="HTTPS URL of that same archive (default: local file URI)")
    parser.add_argument("--materials", type=Path, action="append", default=[],
                        help="use verified local archives for all resources (repeatable; default: pinned upstreams)")
    args = parser.parse_args()
    if args.url is not None:
        parsed = urlsplit(args.url)
        if parsed.scheme != "https" or not parsed.hostname or parsed.username is not None:
            parser.error("--url requires an HTTPS download URL without credentials")
        if args.materials:
            parser.error("--materials is for local formulae only, omit --url")
    url = args.url or args.archive.resolve().as_uri()
    version, preview, revision = release()
    check_archive(args.archive)
    pins = full_materials(args.materials)
    # A verified local response replaces its build-time measurement source.
    downloads = [pin["measurement_source"] if "generator" in pin and not pin.get("present") else pin
                 for pin in pins]
    template = Template(Path(__file__).with_name("libooa.rb.in").read_text())
    print(template.substitute(url=ruby_string(url), version=version + (f"-pre{preview}" if preview else ""),
                              revision=f"  revision {revision - 1}\n" if revision > 1 else "",
                              sha256=hashlib.sha256(args.archive.read_bytes()).hexdigest(),
                              resources="\n\n".join(map(resource, downloads))), end="")


if __name__ == "__main__":
    main()
