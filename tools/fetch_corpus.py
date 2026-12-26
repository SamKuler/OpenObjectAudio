#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage pinned GitHub test vectors for installed-CLI conformance checks."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time
from urllib.parse import unquote

import corpus_manifest

# Non-cone sparse checkout uses gitignore patterns, so accept only literal paths.
PINNED_FILE = re.compile(r"https://raw\.githubusercontent\.com/([\w.-]+/[\w.-]+)/([0-9a-f]{40})/([\w./ -]+)")


def checkout(tree: Path, repository: str, commit: str, paths: list[str]) -> None:
    def git(*args, attempts=1, input=None):
        for attempt in range(attempts):
            if attempt:
                time.sleep(5)
            result = subprocess.run(["git", *args], cwd=tree, input=input)
            if not result.returncode:
                return
        result.check_returncode()

    # As in packaging/fetch_materials.sh, fetch just the pinned tree. A
    # single sparse checkout batches its missing blobs. Pass rooted Git
    # patterns over stdin so Git Bash cannot convert them to Windows paths.
    git("init", "-q")
    git("remote", "add", "origin", f"https://github.com/{repository}.git")
    git("fetch", "-q", "--no-tags", "--depth=1", "--filter=blob:none", "origin", commit, attempts=5)
    # A manifest naming a directory must not select all files underneath it.
    patterns = "".join(f"/{path}\n!/{path}/\n" for path in paths)
    git("sparse-checkout", "set", "--no-cone", "--stdin", input=patterns.encode())
    git("-c", "core.autocrlf=false", "-c", "core.eol=lf", "checkout", "-q", "--detach", "--force", commit, attempts=5)


def fetch(root: Path, manifests: list[Path]) -> None:
    groups = {}
    for manifest in manifests:
        document = json.loads(manifest.read_text(encoding="utf-8"))
        for asset in corpus_manifest.validate_manifest(document):
            match = PINNED_FILE.fullmatch(unquote(asset["source"]))
            if not match or {"", ".", ".."}.intersection(match[3].split("/")):
                raise corpus_manifest.ManifestError(f"{asset['id']}: expected a file at a pinned GitHub commit")
            repository, commit, path = match.groups()
            target = corpus_manifest.local_path(root, asset["path"])
            groups.setdefault((repository, commit), []).append(({**asset, "path": path}, target))

    root.mkdir(parents=True, exist_ok=True)
    for (repository, commit), entries in groups.items():
        assets = [asset for asset, _ in entries]
        with tempfile.TemporaryDirectory(dir=root) as directory:
            tree = Path(directory)
            checkout(tree, repository, commit, [asset["path"] for asset in assets])
            report = corpus_manifest.verify({"schema_version": 1, "assets": assets}, tree)
            if not report["ok"]:
                failed = [row for row in report["assets"] if row["status"] != "matched"]
                raise corpus_manifest.ManifestError(json.dumps(failed))
            for asset, target in entries:
                target.parent.mkdir(parents=True, exist_ok=True)
                (tree / asset["path"]).replace(target)
            print(f"{repository}@{commit}: verified {len(assets)} files")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifests", type=Path, nargs="+")
    parser.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    try:
        fetch(args.root, args.manifests)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
