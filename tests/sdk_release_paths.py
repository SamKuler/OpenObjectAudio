#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check Release paths and the separation of test-only codec references from the SDK."""
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import sdk_package  # noqa: E402


def package_errors(build, package_report, verify_report):
    package = json.loads(package_report.read_bytes())
    verified = json.loads(verify_report.read_bytes())
    archive = package["archive"]
    if (package["source"] != build["revision"] or package["configuration"] != build["config"]
            or package["platform"] != build["platform"]):
        sys.exit(f"{archive['name']} does not match the SDK build revision, configuration or platform")
    if (verified["status"] != "ok" or verified["archive"] != archive["name"]
            or verified["sha256"] != archive["sha256"]):
        sys.exit(f"Expected a successful verify-package report for {archive['name']} ({archive['sha256']})")
    if (("features" in build and package["features"] != build["features"])
            or bool(package.get("io_abi")) != build.get("io_enabled", False)
            or package["materials"] != sdk_package.package_materials(build)):
        sys.exit(f"{archive['name']} does not match the SDK build features or materials")
    if verified.get("release_record_sha256") != sdk_package.release_record_sha256(build["installed"], package):
        sys.exit(f"{archive['name']} was verified with a different SDK tree or package report")
    print(archive["name"], archive["size"], "bytes,", len(package["licenses"]), "license files")
    errors = []
    for stage, report in (("package", package), ("verify-package", verified)):
        for leak in report["build_paths_in_binaries"]:
            errors.append(f"{stage}: {leak['file']} ({', '.join(leak['roots'])})")

    dependencies = package["dependencies"]
    if ("ffmpeg" in package["materials"] or "FFmpeg" in dependencies
            or "FFmpeg" in dependencies.get("OpenObjectAudioIO", {})):
        sys.exit("Found the test-only FFmpeg dependency in the Release SDK")

    return errors


def main(build_report, *package_reports):
    # The standalone codec comparison builds and tests its reference libraries
    # without packaging the SDK. Package jobs also check any references they used.
    build = json.loads(build_report.read_bytes())
    errors = package_errors(build, *package_reports) if package_reports else []
    needles = sdk_package.forbidden_roots({"cache": [build["paths"]["cache"]]})
    libraries = {}
    for component in build["components"]:
        if component["component"] != "opus-reference":
            continue
        prefix = Path(component["prefix"])
        backend = prefix / "ooa-backend.json"
        for name in json.loads(backend.read_bytes())["sha256"]:
            if name.endswith((".a", ".lib")):
                libraries[f"{component['component']}/{name}"] = prefix / "lib" / name
    if not package_reports and not libraries:
        sys.exit("No codec reference libraries in the build report")
    if libraries:
        if not build["materials"]["ffmpeg"].get("test_only"):
            sys.exit("The FFmpeg reference must be marked test_only")
        print("Checking", *libraries)
    for leaks in sdk_package.scan(libraries, needles):
        errors.extend(f"{leak['file']} (cache)" for leak in leaks)
    if errors:
        sys.exit("Build paths in Release binaries:\n" + "\n".join(errors))


if __name__ == "__main__":
    if len(sys.argv) not in (2, 4):
        sys.exit("Usage: sdk_release_paths.py BUILD_REPORT [PACKAGE_REPORT VERIFY_REPORT]")
    main(*map(Path, sys.argv[1:]))
