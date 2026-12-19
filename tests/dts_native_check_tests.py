# SPDX-License-Identifier: Apache-2.0
"""Tests for tools/dts_native_check.py with scripted test listings, logs and SDK builds."""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import build_sdk  # noqa: E402
import dts_native_check as check  # noqa: E402

PROFILES = check.PROFILES
REAL_RUN = subprocess.run


def listing(profile):
    """The build-tree and installed tests that CMake registers for a profile."""
    build = [{"name": "ooa.version", "command": ["ooa_tests"]}]
    switches = {"core": profile.core, "express": profile.express, "vq": profile.vq, "ace": profile.ace}
    for group, on in switches.items():
        if on:
            build += [{"name": name, "command": ["runner", "--library", "lib", "--python-dir", "py"]}
                      for name in check.GROUPS[group]]
    native = ["host", "fixtures"] + (["--hra"] if profile.vq else []) + ["--express"] if profile.core else ["host"]
    express = ["host", "a.dts", "b.dts", "c.dts"] if profile.express else ["host"]
    ace = ["python", "-B", "tests/dts_ace_host.py", "host"] if profile.ace else ["host"]
    build += [{"name": "ooa.dts_native_host", "command": native},
              {"name": "ooa.dts_express_host", "command": express},
              {"name": "ooa.dts_ace_host", "command": ace}]
    options = ",".join(sorted(profile.native_options())) or "none"
    installed = [{"name": "ooa.installed_dts_native", "command": native},
                 {"name": "ooa.installed_dts_express", "command": express},
                 {"name": "ooa.installed_dts_ace", "command": ["host", "--enabled"] if profile.ace else ["host"]},
                 {"name": "ooa.installed_python", "command": ["python", "test.py", "--expect-dts-native", options]}]
    return build, installed


def without(tests, name):
    return [test for test in tests if test["name"] != name]


class RegistrationTests(unittest.TestCase):
    def test_each_profile_accepts_its_own_listing(self):
        for name, profile in PROFILES.items():
            with self.subTest(profile=name):
                self.assertEqual(check.registration_problems(profile, *listing(profile)), [])

    def test_missing_test_is_reported_by_name(self):
        build, installed = listing(PROFILES["dts-vq"])
        problems = check.registration_problems(PROFILES["dts-vq"], without(build, "ooa.dts_mix_sets"), installed)
        self.assertEqual(problems, [{"tree": "build", "test": "ooa.dts_mix_sets", "problem": "not_registered"}])

    def test_tests_of_another_configuration_are_reported(self):
        # The Core build registered with VQ tables, or the default build presented as Core.
        problems = check.registration_problems(PROFILES["dts-core"], *listing(PROFILES["dts-vq"]))
        self.assertIn({"tree": "build", "test": "ooa.dts_x96", "problem": "unexpected"}, problems)
        self.assertIn("other_configuration", {p["problem"] for p in problems if p["test"] == "ooa.dts_native_host"})
        default = check.Profile((), core=False, vq=False, ace=False)
        problems = check.registration_problems(PROFILES["dts-core"], *listing(default))
        self.assertIn({"tree": "build", "test": "ooa.dts_core", "problem": "not_registered"}, problems)
        self.assertIn("other_configuration", {p["problem"] for p in problems
                                              if p["test"] == "ooa.installed_python"})

    def test_ace_switch_is_checked_both_ways(self):
        build, installed = listing(PROFILES["dts-core"])
        installed = without(installed, "ooa.installed_dts_ace") + [
            {"name": "ooa.installed_dts_ace", "command": ["host", "--enabled"]}]
        problems = check.registration_problems(PROFILES["dts-core"], build, installed)
        self.assertEqual([p["test"] for p in problems], ["ooa.installed_dts_ace"])
        build, installed = listing(PROFILES["dts-ace"])
        problems = check.registration_problems(PROFILES["dts-ace"], without(build, "ooa.dts_ace_mp4"), installed)
        self.assertEqual([p["test"] for p in problems], ["ooa.dts_ace_mp4"])

    def test_unlisted_tree_is_a_problem(self):
        build, _ = listing(PROFILES["dts-ace"])
        self.assertEqual(check.registration_problems(PROFILES["dts-ace"], build, None),
                         [{"tree": "installed", "problem": "not_listed"}])


LOG = """Start testing: Dec 18 15:00 UTC
----------------------------------------------------------
1/3 Testing: ooa.dts_exss_chain
1/3 Test: ooa.dts_exss_chain
Output:
----------------------------------------------------------
...s.
OK (skipped=2)
<end of output>
Test time =   0.50 sec
----------------------------------------------------------
Test Passed.
"ooa.dts_exss_chain" end time: Dec 18 15:00 UTC
2/3 Testing: ooa.dts_mix_sets
2/3 Test: ooa.dts_mix_sets
Output:
----------------------------------------------------------
mix mismatch
<end of output>
Test Failed.
3/3 Testing: ooa.dts_core
3/3 Test: ooa.dts_core
"""


class ResultTests(unittest.TestCase):
    def test_log_gives_outcome_and_skips(self):
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "LastTest.log"
            log.write_text(LOG)
            self.assertEqual(check.test_results(log), {
                "ooa.dts_exss_chain": {"result": "passed", "skipped": 2},
                "ooa.dts_mix_sets": {"result": "failed", "skipped": 0},
                "ooa.dts_core": {"result": "not_finished", "skipped": 0}})
            self.assertEqual(check.test_results(Path(temporary) / "absent.log"), {})


def fake_build(status, profile, problem=None):
    """A build_sdk stand-in that writes the report the real script writes."""
    def run(command, **kwargs):
        if "--build" not in command:
            return REAL_RUN(command, **kwargs)
        tree = Path(command[command.index("--build") + 1]) / "core-release"
        tree.mkdir(parents=True)
        report = {"status": status}
        if status == "missing_materials":
            report["missing_materials"] = [{"name": "etsi-dts"}]
        elif status == "digest_mismatch":
            report["missing_materials"] = [{"name": "etsi-dts"}]
            report["mismatched_materials"] = [{"name": "etsi-dts", "path": "/m/ts.pdf", "sha256": "00"}]
        else:
            build, installed = listing(profile)
            if problem:
                build = without(build, problem)
            report["build_tests"] = build
            report["consumer_tests"] = {check.CONSUMER: installed}
            log = tree / "Testing/Temporary/LastTest.log"
            log.parent.mkdir(parents=True)
            log.write_text("".join(f"1/1 Testing: {t['name']}\nTest Passed.\n" for t in build))
        (tree / "ooa-sdk-build.json").write_text(json.dumps(report))
        code = {"ok": 0, "missing_materials": 3, "digest_mismatch": 4}.get(status, 1)
        return subprocess.CompletedProcess(command, code)
    return run


class RunTests(unittest.TestCase):
    def run_check(self, status, problem=None):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            argv = ["run", "--profile", "dts-vq", "--materials", str(root / "materials"), "--cache",
                    str(root / "cache"), "--build", str(root / "build"), "--install", str(root / "install"),
                    "--offline", "off"]
            with mock.patch.object(check.subprocess, "run", fake_build(status, PROFILES["dts-vq"], problem)), \
                    contextlib.redirect_stdout(io.StringIO()):
                code = check.main(argv)
            return code, json.loads((root / "build" / check.REPORT).read_text())

    def test_outcomes_are_distinguished(self):
        cases = {("ok", None): (0, "ok"), ("missing_materials", None): (3, "missing_materials"),
                 ("digest_mismatch", None): (4, "digest_mismatch"),
                 ("ok", "ooa.dts_exss_mix"): (5, "unregistered"), ("failed", None): (1, "failed")}
        for (status, problem), (code, outcome) in cases.items():
            with self.subTest(status=status, problem=problem):
                result, report = self.run_check(status, problem)
                self.assertEqual((result, report["status"]), (code, outcome))
                self.assertEqual(report["profiles"][0]["network"], "not isolated (--offline off)")
        _, report = self.run_check("digest_mismatch")
        self.assertEqual(report["profiles"][0]["mismatched"][0]["sha256"], "00")
        _, report = self.run_check("ok")
        self.assertEqual(report["profiles"][0]["tests"]["ooa.dts_exss_chain"], {"result": "passed", "skipped": 0})

    def test_materials_inside_the_source_tree_are_refused(self):
        with tempfile.TemporaryDirectory() as temporary, self.assertRaises(SystemExit):
            check.main(["run", "--materials", str(build_sdk.ROOT / "third_party"), "--cache", temporary,
                        "--build", temporary + "/b", "--install", temporary + "/i", "--offline", "off"])


class PrepareTests(unittest.TestCase):
    def prepare(self, directory, profile):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = check.main(["prepare", "--materials", str(directory), "--profile", profile])
        return code, {row["name"]: row for row in json.loads(output.getvalue())}

    def test_missing_and_wrong_materials_differ(self):
        with tempfile.TemporaryDirectory() as temporary:
            materials = Path(temporary)
            code, rows = self.prepare(materials, "dts-core")
            self.assertEqual(code, 3)
            self.assertEqual(rows["etsi-dts"]["status"], "missing")
            self.assertEqual(rows["etsi-dts"]["file"], "ts_102114v010601p.pdf")
            (materials / "ts_102114v010601p.pdf").write_bytes(b"not the standard")
            code, rows = self.prepare(materials, "dts-core")
            self.assertEqual(code, 4)
            self.assertEqual(rows["etsi-dts"]["status"], "digest_mismatch")
            code, rows = self.prepare(materials, "dts-vq")
            self.assertEqual(rows["dts-vq"]["status"], "missing")
            self.assertIn("generator", rows["dts-vq"])
            code, rows = self.prepare(materials, "dts-ace")
            self.assertEqual(set(rows), {"etsi-dts-ace", "kissfft"})
            self.assertEqual(code, 3)


if __name__ == "__main__":
    unittest.main()
