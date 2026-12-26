#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and check the optional native DTS configurations of the core SDK.

`prepare` writes generated materials into a local materials directory and lists what is
still missing. `run` builds each profile with tools/build_sdk.py from those materials, then
checks that the build tree and the installed consumers registered exactly the tests the
profile must run, with the arguments of its configuration, and that they passed.
`run` downloads nothing. Where the platform allows, the whole build runs without network.

Exit status: 0 every profile passed, 3 materials missing, 4 a material has the expected
name but another SHA-256, 5 tests missing, unexpected or registered for another
configuration, 1 build or test failure, 2 usage or offline isolation unavailable.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys

import build_sdk

ROOT = build_sdk.ROOT
CONFIG = "core"
CONSUMER = "tests/installed"
REPORT = "dts-native-check.json"


@dataclass(frozen=True)
class Profile:
    options: tuple[str, ...]
    core: bool
    vq: bool
    ace: bool

    @property
    def express(self) -> bool:
        # Clause 9 tables come from the same PDF as the Core tables.
        return self.core

    def native_options(self) -> set[str]:
        """What the installed Python package must report, by capability report suffix."""
        enabled = set()
        if self.core:
            enabled |= {"core", "xch"}
        if self.vq:
            enabled |= {"vq", "x96", "hra"}
        if self.express:
            enabled.add("express")
        if self.ace:
            enabled.add("ace")
        return enabled


PROFILES = {
    "dts-core": Profile(("--with-dts-core",), core=True, vq=False, ace=False),
    "dts-vq": Profile(("--with-dts-vq",), core=True, vq=True, ace=False),
    "dts-ace": Profile(("--with-dts-ace",), core=False, vq=False, ace=True),
}


def tests(*names: str) -> tuple[str, ...]:
    return tuple(f"ooa.{name}" for name in names)


# Tests that CMake registers only with a table set, by the switch that adds them.
GROUPS = {
    "core": tests("dts_core", "dts_core_lfe", "dts_core_subbands", "dts_xll_buffer", "dts_xll_residual",
                  "dts_xch", "dts_core_cli", "dts_xll_buffer_host"),
    "express": tests("dts_lbr_lfe", "dts_lbr_synthesis", "dts_lbr_tones", "dts_lbr_residual", "dts_lbr_downmix",
                     "dts_native_express", "dts_lbr_short_grid", "dts_express_presentations",
                     "dts_express_host_inputs"),
    # ADPCM, high-frequency VQ, X96, XBR and XXCH, then the ExSS paths built on HRA:
    # cross-AU Core alignment, the substream chain with its Python host, XLL
    # replacement sets and per-asset mixing.
    "vq": tests("dts_x96", "dts_xbr", "dts_xxch", "dts_xxch_sets", "dts_xxch_joint", "dts_xxch_reference",
                "dts_xxch_reference_extensions", "dts_hra_reference",
                "dts_hd_file", "dts_hd_programmes", "dts_hd_programme_edges",
                "dts_exss_presentations", "dts_core_alignment", "dts_exss_chain", "dts_mix_sets", "dts_exss_mix"),
    "ace": tests(*(f"dts_ace_{suite}" for suite in ("tables", "bits", "layout", "lfe", "stream", "allocation",
                                                    "bands", "vq", "synthesis")), "dts_ace", "dts_ace_mp4"),
}


def flags(command: list[str]) -> set[str]:
    return {part for part in command[1:] if part.startswith("--")}


def native_host(profile: Profile, command: list[str]) -> bool:
    # The C host takes the fixture directory and the table set it must decode.
    if not profile.core:
        return len(command) == 1
    expected = {"--express"} | ({"--hra"} if profile.vq else set())
    return len(command) >= 2 and flags(command) == expected


def express_host(profile: Profile, command: list[str]) -> bool:
    return len(command) == 4 if profile.express else len(command) == 1


def ace_host(profile: Profile, command: list[str]) -> bool:
    script = any(Path(part).name == "dts_ace_host.py" for part in command)
    return script if profile.ace else len(command) == 1


def installed_ace(profile: Profile, command: list[str]) -> bool:
    return ("--enabled" in command) == profile.ace


def exss_chain(profile: Profile, command: list[str]) -> bool:
    return {"--library", "--python-dir"} <= flags(command)


def installed_python(profile: Profile, command: list[str]) -> bool:
    if "--expect-dts-native" not in command[:-1]:
        return False
    value = command[command.index("--expect-dts-native") + 1]
    stated = set() if value == "none" else set(value.split(","))
    return stated == profile.native_options()


# Tests registered in every configuration whose command shows which one was built.
BUILD_VARIANTS = {
    "ooa.dts_native_host": native_host,
    "ooa.dts_express_host": express_host,
    "ooa.dts_ace_host": ace_host,
    "ooa.dts_exss_chain": exss_chain,
}
CONSUMER_VARIANTS = {
    "ooa.installed_dts_native": native_host,
    "ooa.installed_dts_express": express_host,
    "ooa.installed_dts_ace": installed_ace,
    "ooa.installed_python": installed_python,
}


def required_and_absent(profile: Profile) -> tuple[set[str], set[str]]:
    switches = {"core": profile.core, "express": profile.express, "vq": profile.vq, "ace": profile.ace}
    required = {name for group, on in switches.items() if on for name in GROUPS[group]}
    absent = {name for group, on in switches.items() if not on for name in GROUPS[group]}
    return required, absent


def registration_problems(profile: Profile, build_tests: list[dict] | None,
                          consumer_tests: list[dict] | None) -> list[dict]:
    """What the listings lack, hold in excess or hold for another configuration."""
    problems = []
    required, absent = required_and_absent(profile)
    for label, listing, variants in (("build", build_tests, BUILD_VARIANTS),
                                     ("installed", consumer_tests, CONSUMER_VARIANTS)):
        if listing is None:
            problems.append({"tree": label, "problem": "not_listed"})
            continue
        commands = {test["name"]: test["command"] for test in listing}
        if label == "build":
            problems += [{"tree": label, "test": name, "problem": "not_registered"}
                         for name in sorted(required - commands.keys())]
            problems += [{"tree": label, "test": name, "problem": "unexpected"}
                         for name in sorted(absent & commands.keys())]
        for name, check in variants.items():
            if name in absent:
                continue
            if name not in commands:
                if label == "installed" or name not in required:
                    # Required build tests were reported above.
                    problems.append({"tree": label, "test": name, "problem": "not_registered"})
            elif not check(profile, commands[name]):
                problems.append({"tree": label, "test": name, "problem": "other_configuration",
                                 "command": commands[name][1:]})
    return problems


def offline_prefix(mode: str) -> tuple[list[str], str]:
    """A command prefix that removes network access, and how it was obtained."""
    if mode == "off":
        return [], "not isolated (--offline off)"
    if mode == "inherited":
        if not sys.platform.startswith("linux") or [name for _, name in socket.if_nameindex()] != ["lo"]:
            usage("--offline inherited requires a Linux network namespace with only loopback")
        return [], "isolated: inherited loopback-only network namespace"
    unshare = shutil.which("unshare") if sys.platform.startswith("linux") else None
    if unshare:
        prefix = [unshare, "--map-current-user", "--net"]
        probe = subprocess.run([*prefix, sys.executable, "-c", "pass"], capture_output=True)
        if probe.returncode == 0:
            return prefix, "isolated: new network namespace (unshare --net)"
    if mode == "require":
        usage("--offline require needs unshare with user namespaces")
    return [], "not isolated: no unprivileged network namespace on this machine"


def usage(message: str):
    print(f"dts_native_check: {message}", file=sys.stderr)
    raise SystemExit(2)


def inside(path: Path, roots: list[Path]) -> Path | None:
    resolved = path.resolve()
    return next((root for root in roots if build_sdk.overlaps(resolved, root.resolve())), None)


def check_areas(materials: list[Path], others: list[Path]) -> None:
    for directory in materials:
        clash = inside(directory, [ROOT, *others])
        if clash:
            usage(f"keep materials outside the source, build and install directories: "
                  f"{directory} overlaps {clash}")


SEVERITY = ("digest_mismatch", "missing_materials", "unregistered", "failed", "ok")
EXIT = {"digest_mismatch": 4, "missing_materials": 3, "unregistered": 5, "failed": 1, "ok": 0}


def run_profile(name: str, args, prefix: list[str], network: str) -> dict:
    profile = PROFILES[name]
    tree, sdk = args.build / name, args.install / name
    command = [*prefix, sys.executable, "-B", str(ROOT / "tools/build_sdk.py"), "build", "--config", CONFIG,
               *profile.options, "--test-results", "--variant", args.variant, "--cache", str(args.cache),
               "--build", str(tree), "--install", str(sdk), "--jobs", str(args.jobs)]
    for directory in args.materials:
        command += ["--materials", str(directory)]
    print(f"[dts_native_check] {name}: {' '.join(command)}", flush=True)
    code = subprocess.run(command).returncode
    built = tree / f"{CONFIG}-{args.variant}"
    path = built / "ooa-sdk-build.json"
    report = json.loads(path.read_text()) if path.is_file() else {}
    result = {"profile": name, "options": list(profile.options), "network": network, "build_sdk_exit": code,
              "build_report": str(path) if path.is_file() else None,
              "expected_native_options": sorted(profile.native_options())}
    stage = report.get("status")
    if stage in ("missing_materials", "digest_mismatch"):
        result.update(status=stage, missing=[m["name"] for m in report.get("missing_materials", [])],
                      mismatched=report.get("mismatched_materials", []))
        return result
    consumers = (report.get("consumer_tests") or {}).get(CONSUMER)
    problems = []
    build = report.get("build_tests")
    if "build_tests" in report or stage == "ok":
        problems = registration_problems(profile, build, consumers)
        if consumers is None and stage != "ok":
            # Consumers run after the build tests; a build-tree failure leaves them unlisted.
            problems = [p for p in problems if p["tree"] != "installed"]
    required, absent = required_and_absent(profile)
    watched = sorted((required | BUILD_VARIANTS.keys() | CONSUMER_VARIANTS.keys()) - absent)
    results = {row["name"]: row for listing in (build, consumers) for row in listing or []}
    result["tests"] = {
        name: {"result": results.get(name, {}).get("result", "not_run"),
               "skipped": results.get(name, {}).get("skipped", 0)} for name in watched}
    result["installed_consumers"] = report.get("installed_consumers", [])
    result["problems"] = problems
    failed = [test for test, outcome in result["tests"].items() if outcome["result"] != "passed"]
    if problems:
        result["status"] = "unregistered"
    elif code != 0 or stage != "ok" or failed:
        result["status"] = "failed"
        result["error"] = report.get("error") or (f"build_sdk exited {code}" if code else
                                                   f"no passing result for {', '.join(failed)}")
    else:
        result["status"] = "ok"
    return result


def run(args) -> int:
    names = list(PROFILES) if "all" in args.profile else list(dict.fromkeys(args.profile))
    check_areas(args.materials, [args.build, args.install, args.cache])
    prefix, network = offline_prefix(args.offline)
    results = [run_profile(name, args, prefix, network) for name in names]
    overall = min((r["status"] for r in results), key=SEVERITY.index)
    summary = {"tool": "dts_native_check", "config": CONFIG, "variant": args.variant, "status": overall,
               "revision": build_sdk.source_revision(), "network": network, "profiles": results}
    report = args.report or args.build / REPORT
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(json.dumps(summary, indent=2) + "\n")
    for result in results:
        line = f"[dts_native_check] {result['profile']}: {result['status']}"
        if result.get("missing") and not result.get("mismatched"):
            line += f" (missing {', '.join(result['missing'])})"
        for row in result.get("mismatched", []):
            line += f" ({row['name']}: {row['path']} has sha256 {row['sha256']})"
        print(line)
        for problem in result.get("problems", []):
            print(f"  {problem['tree']}: {problem.get('test', '')} {problem['problem']} {problem.get('command', '')}")
        for test, outcome in result.get("tests", {}).items():
            if outcome["result"] != "passed":
                print(f"  {test}: {outcome['result']}")
    print(f"[dts_native_check] {network}; report {report}")
    return EXIT[overall]


def needed_materials(names: list[str]) -> tuple[dict[str, dict], list[str]]:
    pins: dict[str, dict] = {}
    needed: set[str] = set()
    for name in names:
        profile = PROFILES[name]
        profile_pins, every = build_sdk.recipes(profile.core, profile.vq, profile.ace)
        pins.update(profile_pins)
        _, selected = build_sdk.select_components(CONFIG, profile.core, profile.ace, every)
        needed |= {material for component in selected for material in component.materials}
    return pins, sorted(needed)


def prepare(args) -> int:
    names = list(PROFILES) if "all" in args.profile else list(dict.fromkeys(args.profile))
    check_areas([args.materials], [])
    args.materials.mkdir(parents=True, exist_ok=True)
    pins, needed = needed_materials(names)
    present = build_sdk.scan_materials([args.materials], pins)
    if "dts-vq" in needed and "dts-vq" not in present:
        target = args.materials / build_sdk.MATERIAL_FILES["dts-vq"]
        if target.exists():
            print(f"[dts_native_check] {target} exists with another SHA-256; move it aside to measure again",
                  file=sys.stderr)
        elif args.dcadec_archive or args.ffmpeg:
            source = (["--dcadec-archive", args.dcadec_archive] if args.dcadec_archive
                      else ["--ffmpeg", args.ffmpeg])
            # The measurement script writes the file only when it matches the pin.
            subprocess.run([sys.executable, "-B", ROOT / pins["dts-vq"]["generator"], target, *source],
                           check=False, stdout=sys.stderr)
            present = build_sdk.scan_materials([args.materials], pins)
    absent = [name for name in needed if name not in present]
    wrong = {row["name"]: row for row in build_sdk.mismatched_materials([args.materials], pins, absent)}
    rows = []
    for name in needed:
        pin = pins[name]
        row = {"name": name, "sha256": pin["sha256"], "file": build_sdk.material_file(name, pin)}
        if pin.get("url"):
            row["url"] = pin["url"]
        if pin.get("generator"):
            row["generator"] = pin["generator"]
            row["measurement_source"] = pin["measurement_source"]
        row["status"] = "present" if name in present else "digest_mismatch" if name in wrong else "missing"
        if name in present:
            row["path"] = str(present[name])
        elif name in wrong:
            row["path"], row["found_sha256"] = wrong[name]["path"], wrong[name]["sha256"]
        rows.append(row)
    print(json.dumps(rows, indent=2))
    if wrong:
        return 4
    return 3 if absent else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    choices = (*PROFILES, "all")
    ready = commands.add_parser("prepare", help="generate local materials and list the ones still missing")
    ready.add_argument("--materials", type=Path, required=True, help="local materials directory")
    ready.add_argument("--profile", action="append", choices=choices, default=None)
    source = ready.add_mutually_exclusive_group()
    source.add_argument("--dcadec-archive", type=Path, help="pinned source tarball for a temporary measurement CLI")
    source.add_argument("--ffmpeg", help="optional FFmpeg executable for measuring the same DTS VQ responses")
    check = commands.add_parser("run", help="build, test and check each profile offline")
    check.add_argument("--profile", action="append", choices=choices, default=None)
    check.add_argument("--materials", type=Path, action="append", required=True)
    check.add_argument("--cache", type=Path, required=True)
    check.add_argument("--build", type=Path, required=True, help="build trees, one directory per profile")
    check.add_argument("--install", type=Path, required=True, help="installed SDKs, one directory per profile")
    check.add_argument("--variant", choices=("release", "sanitize"), default="release")
    check.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    check.add_argument("--offline", choices=("auto", "require", "inherited", "off"), default="auto",
                       help="use a new network namespace (auto or require), verify an inherited "
                            "loopback-only Linux namespace, or disable isolation (off)")
    check.add_argument("--report", type=Path, help=f"summary path (default BUILD/{REPORT})")
    args = parser.parse_args(argv)
    args.profile = args.profile or ["all"]
    if args.command == "prepare":
        return prepare(args)
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    return run(args)


if __name__ == "__main__":
    raise SystemExit(main())
