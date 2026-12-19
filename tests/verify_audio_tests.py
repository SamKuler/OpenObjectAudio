# SPDX-License-Identifier: Apache-2.0
"""Behaviour tests for tools/verify_audio.py with distinct per-channel signals.

Without arguments the tests drive a scripted stand-in for the CLI. With --cli and
--fixture they also verify a real 16-channel multi-dependent decode against
references assembled from separately encoded sources.
"""
import argparse
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import verify_audio  # noqa: E402

FAKE_CLI = r'''
import json, struct, sys
from pathlib import Path
args = sys.argv[1:]
if args == ["capabilities"]:
    print(json.dumps({"type": "capabilities", "library_version": "fake", "abi_major": 1, "abi_minor": 1}))
    raise SystemExit(0)
scenario = json.loads(Path(args[1]).read_text())
output = Path(args[args.index("--output") + 1])
if scenario.get("exit"):
    sys.stderr.write("scripted failure\n")
    raise SystemExit(scenario["exit"])
for path in scenario.get("clobber", []):
    Path(path).write_bytes(Path(path).read_bytes()[:-4] + b"\0\0\x80\x3f")
rows = [{"type": "input", "format": "fake"}]
for number, segment in enumerate(scenario["segments"]):
    name = output.name if number == 0 else f"{output.stem}.config-{number + 1}{output.suffix}"
    planes = segment["pcm"]
    rows.append({"type": "configuration", "id": number + 1, "sample_rate": segment["rate"],
                 "signals": len(planes)})
    rows.append({"type": "segment", "config": number + 1, "file": name, "channels": len(planes),
                 "rate": segment.get("sidecar_rate", segment["rate"]),
                 "speakers": [{"name": n} for n in segment["speakers"]], "signal_ids": segment.get("signal_ids")})
    if not segment.get("omit_wave"):
        values = []
        for frame in range(len(planes[0])):
            for plane in planes:
                v = plane[frame]
                values.append(float(v) if not isinstance(v, str) else float(v))
        data = struct.pack("<%df" % len(values), *values)
        fmt = struct.pack("<HHIIHH", 3, len(planes), segment["rate"], segment["rate"] * 4 * len(planes),
                          4 * len(planes), 32)
        if "mask" in segment:
            fmt = (struct.pack("<HHIIHHHHI", 0xFFFE, len(planes), segment["rate"], segment["rate"] * 4 * len(planes),
                               4 * len(planes), 32, 22, 32, segment["mask"])
                   + bytes.fromhex("0300000000001000800000aa00389b71"))
        body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
        (output.parent / name).write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)
    if not segment.get("omit_end"):
        rows.append({"type": "segment_end", "file": segment.get("end_file", name), "samples": len(planes[0])})
rows.append({"type": "end", "frames": 1})
Path(str(output) + ".jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
'''


def write_wave(path, rate, planes, *, extensible=False, mask=0):
    frames = len(planes[0])
    data = struct.pack("<%df" % (frames * len(planes)), *(planes[c][i] for i in range(frames) for c in range(len(planes))))
    if extensible:
        fmt = struct.pack("<HHIIHHHHI", 0xFFFE, len(planes), rate, rate * 4 * len(planes), 4 * len(planes), 32, 22, 32, mask)
        fmt += verify_audio.FLOAT_SUBFORMAT
    else:
        fmt = struct.pack("<HHIIHH", 3, len(planes), rate, rate * 4 * len(planes), 4 * len(planes), 32)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def write_pcm_wave(path, rate, planes, bits, *, extensible=False):
    """Integer PCM; planes hold integers of the given width."""
    frames, channels, width = len(planes[0]), len(planes), bits // 8
    data = b"".join(planes[c][i].to_bytes(width, "little", signed=True) for i in range(frames) for c in range(channels))
    if extensible:
        fmt = struct.pack("<HHIIHHHHI", 0xFFFE, channels, rate, rate * width * channels, width * channels, bits, 22, bits, 0)
        fmt += verify_audio.PCM_SUBFORMAT
    else:
        fmt = struct.pack("<HHIIHH", 1, channels, rate, rate * width * channels, width * channels, bits)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def tone(channel, frames, rate=48000):
    """Distinct frequency and polarity per channel so that swaps and shifts change samples."""
    frequency = 220.0 * (channel + 1) + 37.0
    sign = -1.0 if channel % 2 else 1.0
    return [sign * 0.25 * math.sin(2 * math.pi * frequency * n / rate) for n in range(frames)]


def float32(values):
    return list(struct.unpack("<%df" % len(values), struct.pack("<%df" % len(values), *values)))


class VerifierTests(unittest.TestCase):
    speakers = ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.fake = self.root / "fake_cli.py"
        self.fake.write_text(FAKE_CLI)
        self.frames = 3000
        self.planes = [float32(tone(c, self.frames)) for c in range(6)]
        self.reference = self.root / "reference.wav"
        write_wave(self.reference, 48000, self.planes)
        self.runs = 0

    def scenario(self, planes=None, **segment):
        path = self.root / f"scenario-{self.runs}.json"
        segments = segment.pop("segments", None) or [
            {"rate": 48000, "speakers": self.speakers, "pcm": planes if planes is not None else self.planes, **segment}]
        extra = {key: segment[key] for key in ("exit", "clobber") if key in segment}
        path.write_text(json.dumps({"segments": segments, **extra}))
        return path

    def case(self, scenario, *, mode="exact", speakers=None, samples=None, reference=None, kind="regression",
             metadata=(), extra_segments=(), **limits):
        pcm = {"mode": mode, **limits}
        segment = {"sample_rate": 48000, "samples": self.frames if samples is None else samples,
                   "speakers": speakers or self.speakers, "pcm": pcm,
                   "reference": {"kind": kind, "wav": str(reference or self.reference)}}
        return {"id": "case", "input": {"path": str(scenario)},
                "command": ["decode", "{input}", "--base", "--output", "{output}"],
                "segments": [segment, *extra_segments], "metadata": list(metadata)}

    def verify(self, *cases):
        self.runs += 1
        manifest = self.root / f"manifest-{self.runs}.json"
        manifest.write_text(json.dumps({"schema_version": 1, "cases": list(cases)}))
        report = verify_audio.run(manifest, [sys.executable, str(self.fake)], self.root / f"work-{self.runs}")
        json.dumps(verify_audio.sanitize(report), allow_nan=False)  # The report is strict JSON.
        return report

    def failures(self, report):
        case, = report["cases"]
        return set(case["failures"]) | {f for s in case.get("segments", []) for f in s["failures"]}

    def test_identical_output_passes_exactly(self):
        report = self.verify(self.case(self.scenario()))
        self.assertTrue(report["ok"], report)
        segment, = report["cases"][0]["segments"]
        self.assertTrue(segment["pcm"]["bit_exact"])
        self.assertEqual(segment["pcm"]["compared_frames"], self.frames)
        self.assertEqual(segment["reference"]["kind"], "regression")
        self.assertEqual(report["build"]["library_version"], "fake")

    def test_swapped_channels_fail_and_report_both_channels(self):
        swapped = list(self.planes)
        swapped[1], swapped[4] = swapped[4], swapped[1]
        report = self.verify(self.case(self.scenario(swapped), mode="tolerance", max_abs_error=1e-6, rms_error=1e-7))
        self.assertFalse(report["ok"])
        self.assertTrue({"max_abs_error", "rms_error"} <= self.failures(report))
        channels = report["cases"][0]["segments"][0]["pcm"]["per_channel"]
        self.assertEqual([c["max_abs_error"] > 0.1 for c in channels], [False, True, False, False, True, False])

    def test_identity_order_is_checked_separately_from_pcm(self):
        order = list(self.speakers)
        order[0], order[1] = order[1], order[0]
        report = self.verify(self.case(self.scenario(), speakers=order))
        self.assertEqual(self.failures(report), {"speaker_identity"})

    def test_truncation_shift_and_gain_are_detected(self):
        truncated = [p[:-1] for p in self.planes]
        shifted = [[0.0] + p[:-1] for p in self.planes]
        louder = [float32([v * 1.001 for v in p]) for p in self.planes]
        report = self.verify(self.case(self.scenario(truncated), mode="tolerance", max_abs_error=1e-4, rms_error=1e-4))
        self.assertIn("sample_count", self.failures(report))
        for planes in (shifted, louder):
            with self.subTest(gain=planes is louder):
                report = self.verify(self.case(self.scenario(planes), mode="tolerance",
                                               max_abs_error=1e-5, rms_error=1e-5))
                self.assertIn("max_abs_error", self.failures(report))
                exact = self.verify(self.case(self.scenario(planes)))
                self.assertEqual(self.failures(exact), {"pcm_not_exact"})

    def test_tolerance_accepts_only_declared_error(self):
        nudged = [float32([v + (3e-6 if i == 17 else 0.0) for i, v in enumerate(p)]) for p in self.planes]
        report = self.verify(self.case(self.scenario(nudged), mode="tolerance", max_abs_error=1e-5, rms_error=1e-6))
        self.assertTrue(report["ok"], report)
        pcm = report["cases"][0]["segments"][0]["pcm"]
        self.assertFalse(pcm["bit_exact"])
        self.assertTrue(2e-6 < pcm["max_abs_error"] < 4e-6)
        self.assertEqual(pcm["per_channel"][0]["first_difference_frame"], 17)
        tight = self.verify(self.case(self.scenario(nudged), mode="tolerance", max_abs_error=1e-6, rms_error=1e-6))
        self.assertEqual(self.failures(tight), {"max_abs_error"})

    def test_nonfinite_output_fails(self):
        for value in ("nan", "inf"):
            with self.subTest(value=value):
                planes = [list(p) for p in self.planes]
                planes[2][5] = value
                report = self.verify(self.case(self.scenario(planes), mode="tolerance", max_abs_error=1.0, rms_error=1.0))
                self.assertIn("nonfinite_output", self.failures(report))
        # Samples past the end of the reference are still scanned.
        longer = [p + [0.0] * 40000 for p in self.planes]
        longer[3][-1] = "nan"
        report = self.verify(self.case(self.scenario(longer), mode="tolerance", max_abs_error=1.0, rms_error=1.0))
        self.assertTrue({"sample_count", "nonfinite_output"} <= self.failures(report))
        self.assertEqual(report["cases"][0]["segments"][0]["pcm"]["per_channel"][3]["nonfinite_actual"], 1)

    def test_process_failure_and_missing_output(self):
        failed = self.verify(self.case(self.scenario(exit=3)))
        self.assertEqual(self.failures(failed), {"process_failed"})
        self.assertEqual(failed["cases"][0]["returncode"], 3)
        self.assertIn("scripted failure", failed["cases"][0]["stderr"])
        missing = self.verify(self.case(self.scenario(omit_wave=True)))
        self.assertEqual(self.failures(missing), {"missing_output"})
        absent = self.verify(self.case(self.scenario(), reference=self.root / "absent.wav"))
        self.assertEqual(self.failures(absent), {"missing_reference"})

    def test_reference_must_exist_before_the_run_and_stay_unchanged(self):
        # The case's own output path does not exist before the run and lies in the work directory.
        own_output = self.root / f"work-{self.runs + 1}" / "case" / "output.wav"
        report = self.verify(self.case(self.scenario(), reference=own_output, kind="independent"))
        self.assertFalse(report["ok"])
        self.assertEqual(self.failures(report), {"reference_inside_work"})
        self.assertNotIn("returncode", report["cases"][0])
        self.assertEqual(report["summary"]["passed"], 0)
        clobbered = self.verify(self.case(self.scenario(clobber=[str(self.reference)])))
        self.assertEqual(self.failures(clobbered), {"reference_changed"})

    def test_empty_segments_with_identical_shape_pass_exactly(self):
        empty = [[] for _ in self.speakers]
        reference = self.root / "empty.wav"
        write_wave(reference, 48000, empty)
        report = self.verify(self.case(self.scenario(empty), samples=0, reference=reference))
        self.assertTrue(report["ok"], report)
        pcm = report["cases"][0]["segments"][0]["pcm"]
        self.assertEqual((pcm["bit_exact"], pcm["compared_frames"]), (True, 0))
        # An empty output against a nonempty reference still fails on its length.
        report = self.verify(self.case(self.scenario(empty), samples=0))
        self.assertTrue({"sample_count", "pcm_not_exact"} <= self.failures(report))

    def test_metadata_and_segment_checks(self):
        second = {"rate": 44100, "speakers": ["centre"], "pcm": [self.planes[2][:441]]}
        scenario = self.scenario(segments=[{"rate": 48000, "speakers": self.speakers, "pcm": self.planes}, second])
        reference = self.root / "second.wav"
        write_wave(reference, 44100, [self.planes[2][:441]], extensible=True, mask=4)
        extra = {"sample_rate": 44100, "samples": 441, "speakers": ["centre"], "pcm": {"mode": "exact"},
                 "reference": {"kind": "independent", "wav": str(reference)}}
        good = [{"type": "configuration", "index": 1, "path": "sample_rate", "equals": 44100},
                {"type": "segment", "path": "speakers.2.name", "equals": "centre"}]
        report = self.verify(self.case(scenario, metadata=good, extra_segments=[extra]))
        self.assertTrue(report["ok"], report)
        self.assertEqual(report["summary"]["by_reference_kind"], {"regression": 1, "independent": 1, "final_mix": 0})
        self.assertEqual(report["summary"]["passed_by_reference_kind"],
                         {"regression": 1, "independent": 1, "final_mix": 0})
        self.assertEqual(report["summary"]["final_mix_targets"], [])
        bad = [{"type": "configuration", "index": 1, "path": "sample_rate", "equals": 48000},
               {"type": "configuration", "index": 2, "path": "sample_rate", "equals": 48000}]
        report = self.verify(self.case(scenario, metadata=bad, extra_segments=[extra]))
        self.assertEqual(self.failures(report), {"metadata"})
        found = [m["found"] for m in report["cases"][0]["metadata"]]
        self.assertEqual(found, [True, False])
        report = self.verify(self.case(scenario))
        self.assertEqual(self.failures(report), {"segment_count"})

    def test_wave_channel_masks_must_agree_with_the_declared_speakers(self):
        mono = [self.planes[2]]
        scenario = self.scenario(segments=[{"rate": 48000, "speakers": ["centre"], "pcm": mono}])
        references = {}
        for label, options in (("front_right", {"extensible": True, "mask": 0x2}),
                               ("centre", {"extensible": True, "mask": 0x4}), ("plain", {}),
                               ("zero_mask", {"extensible": True, "mask": 0}),
                               ("top_rear_centre", {"extensible": True, "mask": 0x10000}),
                               ("unnamed_bit", {"extensible": True, "mask": 0x40000}),
                               ("too_many_bits", {"extensible": True, "mask": 0x6})):
            references[label] = self.root / f"{label}.wav"
            write_wave(references[label], 48000, mono, **options)
        # The same samples, but the reference's mask puts them on the front right speaker.
        report = self.verify(self.case(scenario, speakers=["centre"], reference=references["front_right"]))
        self.assertEqual(self.failures(report), {"reference_speaker_identity"})
        layouts = report["cases"][0]["segments"][0]["wave_speakers"]
        self.assertEqual((layouts["reference"]["speakers"], layouts["actual"]["speakers"]), (["front_right"], None))
        for label in ("centre", "plain", "zero_mask", "unnamed_bit", "too_many_bits"):
            with self.subTest(reference=label):
                report = self.verify(self.case(scenario, speakers=["centre"], reference=references[label]))
                self.assertTrue(report["ok"], report)
        report = self.verify(self.case(scenario, speakers=["centre"], reference=references["top_rear_centre"]))
        self.assertEqual(self.failures(report), {"reference_speaker_identity"})
        # Top back centre sits between the rear height pair in WAVE mask order.
        heights = ["top_rear_left", "top_rear_centre", "top_rear_right"]
        top = self.root / "heights.wav"
        write_wave(top, 48000, self.planes[:3], extensible=True, mask=0x38000)
        for order in (heights, [heights[0], heights[2], heights[1]]):
            signal = self.scenario(segments=[{"rate": 48000, "speakers": order,
                                              "pcm": self.planes[:3], "mask": 0x38000}])
            report = self.verify(self.case(signal, speakers=order, reference=top))
            if order == heights:
                self.assertTrue(report["ok"], report)
            else:
                self.assertEqual(self.failures(report), {"reference_speaker_identity", "output_speaker_identity"})
        # An output whose own mask contradicts the declared order fails as well.
        masked = self.scenario(segments=[{"rate": 48000, "speakers": ["centre"], "pcm": mono, "mask": 0x2}])
        report = self.verify(self.case(masked, speakers=["centre"], reference=references["centre"]))
        self.assertEqual(self.failures(report), {"output_speaker_identity"})
        # Masks are read in bit order: a rear-surround mask does not name side or generic surrounds.
        rear = self.root / "rear.wav"
        write_wave(rear, 48000, self.planes, extensible=True, mask=0x3F)
        report = self.verify(self.case(self.scenario(), reference=rear))
        self.assertEqual(self.failures(report), {"reference_speaker_identity"})
        rear_names = ["front_left", "front_right", "centre", "lfe", "rear_left", "rear_right"]
        report = self.verify(self.case(self.scenario(segments=[{"rate": 48000, "speakers": rear_names,
                                                                "pcm": self.planes, "mask": 0x3F}]),
                                       speakers=rear_names, reference=rear))
        self.assertTrue(report["ok"], report)
        # Object signals keep their signal identities; a mask on the reference is not consulted.
        objects = self.scenario(segments=[{"rate": 48000, "speakers": [], "signal_ids": [7], "pcm": mono}])
        case = self.case(objects, reference=references["front_right"])
        del case["segments"][0]["speakers"]
        case["segments"][0]["signal_ids"] = [7]
        self.assertTrue(self.verify(case)["ok"])

    def test_sidecar_segments_are_paired_with_their_wave_files(self):
        second = self.root / "second.wav"
        write_wave(second, 44100, [self.planes[2][:441]], extensible=True, mask=4)
        extra = {"sample_rate": 44100, "samples": 441, "speakers": ["centre"], "pcm": {"mode": "exact"},
                 "reference": {"kind": "independent", "wav": str(second)}}

        def run(**first):
            segments = [{"rate": 48000, "speakers": self.speakers, "pcm": self.planes, **first},
                        {"rate": 44100, "speakers": ["centre"], "pcm": [self.planes[2][:441]]}]
            report = self.verify(self.case(self.scenario(segments=segments), extra_segments=[extra]))
            case = report["cases"][0]
            return case, {s["file"]: set(s["failures"]) for s in case["segments"]}

        case, by_file = run()
        self.assertEqual((case["status"], by_file), ("pass", {"output.wav": set(), "output.config-2.wav": set()}))
        case, by_file = run(omit_end=True)
        self.assertEqual(by_file, {"output.wav": {"sidecar_missing_end"}, "output.config-2.wav": set()})
        # The first segment's end record names the second file: the first stays open and the
        # misplaced record is reported with the file it names.
        case, by_file = run(end_file="output.config-2.wav")
        self.assertEqual(by_file, {"output.wav": {"sidecar_missing_end"}, "output.config-2.wav": set()})
        self.assertEqual(case["failures"], ["sidecar_orphan_end"])
        self.assertEqual([(e["file"], e["open_segment"]) for e in case["orphan_segment_ends"]],
                         [("output.config-2.wav", "output.wav")])
        case, by_file = run(sidecar_rate=8000)
        self.assertEqual(by_file, {"output.wav": {"sidecar_sample_rate"}, "output.config-2.wav": set()})
        self.assertEqual(case["segments"][0]["sample_rate"]["sidecar"], 8000)

    def test_final_mix_references_name_a_target_and_count_apart(self):
        scenario = self.scenario()
        mix = self.case(scenario, kind="final_mix")
        mix["segments"][0]["reference"]["target"] = "vendor 7.1.4 render"
        report = self.verify(mix)
        self.assertTrue(report["ok"], report)
        self.assertEqual(report["cases"][0]["segments"][0]["reference"]["target"], "vendor 7.1.4 render")
        self.assertEqual(report["summary"]["by_reference_kind"], {"regression": 0, "independent": 0, "final_mix": 1})
        self.assertEqual(report["summary"]["passed_by_reference_kind"],
                         {"regression": 0, "independent": 0, "final_mix": 1})
        self.assertEqual(report["summary"]["final_mix_targets"], ["vendor 7.1.4 render"])
        # A failing final-mix segment is counted but not passed.
        louder = [float32([v * 1.001 for v in p]) for p in self.planes]
        failing = self.case(self.scenario(louder), kind="final_mix")
        failing["segments"][0]["reference"]["target"] = "vendor 7.1.4 render"
        report = self.verify(failing)
        self.assertEqual(report["summary"]["by_reference_kind"]["final_mix"], 1)
        self.assertEqual(report["summary"]["passed_by_reference_kind"]["final_mix"], 0)
        untargeted = self.case(scenario, kind="final_mix")
        blank = self.case(scenario, kind="final_mix")
        blank["segments"][0]["reference"]["target"] = "  "
        stray = self.case(scenario, kind="independent")
        stray["segments"][0]["reference"]["target"] = "vendor 7.1.4 render"
        for case in (untargeted, blank, stray):
            with self.subTest(reference=case["segments"][0]["reference"]), \
                    self.assertRaises(verify_audio.ManifestError):
                self.verify(case)

    def test_reference_offset_drops_declared_leading_frames(self):
        delayed = self.root / "delayed.wav"
        write_wave(delayed, 48000, [[0.25] * 7 + p for p in self.planes])
        case = self.case(self.scenario(), reference=delayed)
        self.assertIn("sample_count", self.failures(self.verify(case)))
        case["segments"][0]["reference"]["offset_frames"] = 7
        report = self.verify(case)
        self.assertTrue(report["ok"], report)
        segment, = report["cases"][0]["segments"]
        self.assertEqual(segment["reference"]["offset_frames"], 7)
        self.assertEqual(segment["pcm"]["compared_frames"], self.frames)
        case["segments"][0]["reference"]["offset_frames"] = 6
        self.assertFalse(self.verify(case)["ok"])
        for offset in (-1, 1.5, True, "7"):
            case["segments"][0]["reference"]["offset_frames"] = offset
            with self.subTest(offset=offset), self.assertRaises(verify_audio.ManifestError):
                self.verify(case)

    def test_manifest_requires_explicit_limits_and_reference_kind(self):
        scenario = self.scenario()
        bad = [
            self.case(scenario, mode="tolerance", max_abs_error=1e-6),
            self.case(scenario, kind="unknown"),
            {**self.case(scenario), "command": ["decode", "{input}", "--base"]},
        ]
        for case in bad:
            with self.subTest(case=case), self.assertRaises(verify_audio.ManifestError):
                self.verify(case)

    def test_streaming_reader_rejects_other_formats_and_odd_lengths(self):
        pcm8 = self.root / "pcm8.wav"
        fmt = struct.pack("<HHIIHH", 1, 1, 48000, 48000, 1, 8)
        body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", 2) + b"\0\0"
        pcm8.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)
        with self.assertRaises(verify_audio.WaveError):
            verify_audio.FloatWave(pcm8)
        report = self.verify(self.case(self.scenario(), reference=pcm8))
        self.assertEqual(self.failures(report), {"invalid_wave"})
        odd = self.root / "odd.wav"
        fmt = struct.pack("<HHIIHH", 1, 2, 48000, 192000, 4, 16)
        body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", 6) + bytes(6)
        odd.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)
        with self.assertRaises(verify_audio.WaveError):
            verify_audio.FloatWave(odd)

    def test_integer_pcm_references_compare_as_scaled_floats(self):
        # 16-bit samples of the tones; outputs that carry exactly value / 32768 match bit for bit.
        quantized = [[max(-32768, min(32767, round(v * 32768))) for v in plane] for plane in self.planes]
        exact = [[v / 32768.0 for v in plane] for plane in quantized]
        references = {}
        for bits, extensible in ((16, False), (24, True), (32, False)):
            path = self.root / f"s{bits}.wav"
            write_pcm_wave(path, 48000, [[v << (bits - 16) for v in plane] for plane in quantized], bits,
                           extensible=extensible)
            references[bits] = path
            with verify_audio.FloatWave(path) as wave:
                self.assertEqual((wave.sample_format, wave.frames, wave.channels), (f"s{bits}", self.frames, 6))
            report = self.verify(self.case(self.scenario(exact), reference=path))
            self.assertTrue(report["ok"], report)
            segment = report["cases"][0]["segments"][0]
            self.assertTrue(segment["pcm"]["bit_exact"])
            self.assertEqual(segment["sample_format"], {"actual": "float32", "reference": f"s{bits}"})
        # The unquantized tones differ from the 16-bit reference by at most half a step.
        report = self.verify(self.case(self.scenario(), reference=references[16]))
        self.assertEqual(self.failures(report), {"pcm_not_exact"})
        report = self.verify(self.case(self.scenario(), mode="tolerance", reference=references[16],
                                       max_abs_error=0.5 / 32768 + 1e-9, rms_error=0.5 / 32768))
        self.assertTrue(report["ok"], report)

    def test_saturated_integer_reference_limits_the_output_first(self):
        # A 16-bit reference clipped at full scale: the output overshoots it on
        # channel 0 by 0.5 and on channel 1 below -1, as float output can.
        loud = [float32([v * 6 for v in plane]) for plane in self.planes[:2]]
        clipped = [[max(-32768, min(32767, round(v * 32768))) for v in plane] for plane in loud]
        reference = self.root / "clipped.wav"
        write_pcm_wave(reference, 48000, clipped, 16)
        speakers = self.speakers[:2]
        limits = {"max_abs_error": 0.5 / 32768 + 1e-9, "rms_error": 0.5 / 32768}
        plain = self.verify(self.case(self.scenario(loud, speakers=speakers), mode="tolerance", speakers=speakers,
                                      reference=reference, **limits))
        self.assertEqual(self.failures(plain), {"max_abs_error", "rms_error"})
        report = self.verify(self.case(self.scenario(loud, speakers=speakers), mode="tolerance", speakers=speakers,
                                       reference=reference, reference_saturates=True, **limits))
        self.assertTrue(report["ok"], report)
        pcm = report["cases"][0]["segments"][0]["pcm"]
        overshoot = [sum(1 for v in plane if not -1.0 <= v <= 32767 / 32768) for plane in loud]
        self.assertTrue(all(overshoot))
        self.assertEqual([c["saturated_actual"] for c in pcm["per_channel"]], overshoot)
        self.assertEqual(pcm["saturated_actual"], sum(overshoot))
        self.assertEqual(pcm["saturated_to"], [-1.0, 32767 / 32768])
        # Limiting the output does not hide an output that stops short of a clipped sample.
        short = [list(plane) for plane in loud]
        peak = max(range(self.frames), key=lambda n: short[0][n])
        short[0][peak] = 0.5
        report = self.verify(self.case(self.scenario(short, speakers=speakers), mode="tolerance", speakers=speakers,
                                       reference=reference, reference_saturates=True, **limits))
        self.assertEqual(self.failures(report), {"max_abs_error", "rms_error"})
        # A float reference holds any value, so the option is refused there; exact mode never limits.
        report = self.verify(self.case(self.scenario(), mode="tolerance", reference_saturates=True,
                                       max_abs_error=1e-6, rms_error=1e-6))
        self.assertEqual(self.failures(report), {"saturation_needs_integer_reference"})
        for case in (self.case(self.scenario(), reference_saturates=True),
                     self.case(self.scenario(), mode="tolerance", reference_saturates="yes",
                               max_abs_error=1e-6, rms_error=1e-6)):
            with self.subTest(case=case["segments"][0]["pcm"]), self.assertRaises(verify_audio.ManifestError):
                self.verify(case)

    def test_references_named_by_corpus_asset(self):
        corpus = self.root / "corpus"
        corpus.mkdir()
        reference = corpus / "tones.wav"
        write_wave(reference, 48000, self.planes)
        size, digest = verify_audio.corpus_manifest.fingerprint(reference)
        (self.root / "corpus.json").write_text(json.dumps({"schema_version": 1, "assets": [{
            "id": "tones", "path": "tones.wav", "source": "authored", "license": "CC0-1.0", "terms": "test",
            "redistribution": "permitted", "size_bytes": size, "sha256": digest, "purposes": ["reference"],
            "capture": {"tool": "authored", "track": 0, "layout": "5.1", "delay_frames": 0, "gain_db": 0.0}}]}))
        case = self.case(self.scenario())
        case["segments"][0]["reference"] = {"kind": "independent", "asset": "tones"}

        def verify(corpus_root, *cases):
            self.runs += 1
            manifest = self.root / f"manifest-{self.runs}.json"
            manifest.write_text(json.dumps({"schema_version": 1, "corpus": {"manifest": "corpus.json", "root": "absent"},
                                            "cases": list(cases)}))
            return verify_audio.run(manifest, [sys.executable, str(self.fake)], self.root / f"work-{self.runs}",
                                    corpus_root=corpus_root)

        report = verify(corpus, case)
        self.assertTrue(report["ok"], report)
        self.assertEqual(report["cases"][0]["segments"][0]["reference"]["asset"], "tones")
        self.assertEqual(report["cases"][0]["segments"][0]["reference"]["capture"]["layout"], "5.1")
        with self.assertRaises(verify_audio.ManifestError):
            verify(corpus, {**case, "segments": [{**case["segments"][0], "reference": {"kind": "independent",
                                                                                         "asset": "other"}}]})
        with self.assertRaises(verify_audio.ManifestError):
            verify(corpus, {**case, "segments": [{**case["segments"][0], "reference": {
                "kind": "independent", "asset": "tones", "wav": str(reference)}}]})
        # A reference whose bytes no longer match the corpus manifest fails the corpus check.
        reference.write_bytes(reference.read_bytes()[:-4] + b"\0\0\0\0")
        self.assertFalse(verify(corpus, case)["ok"])


class RealCliTests(unittest.TestCase):
    """Uses the 16-signal multi-dependent fixture and separately encoded donor sources."""

    order = [("front_left", 1, 0), ("front_right", 2, 0), ("centre", 0, 2), ("lfe", 0, 3),
             ("rear_left", 3, 0), ("rear_right", 3, 1), ("front_left_of_centre", 4, 0),
             ("front_right_of_centre", 4, 1), ("back_centre", 5, 0), ("surround_left", 0, 4),
             ("surround_right", 0, 5), ("top_centre", 6, 0), ("top_front_left", 7, 0),
             ("top_front_right", 7, 1), ("top_surround_left", 8, 0), ("top_surround_right", 8, 1)]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.input = self.root / "multi-dependent.ec3"
        subprocess.run([fixture, "multi-dependent", self.input], check=True)
        donors = []
        for source, channels in enumerate((6, 1, 1, 2, 2, 1, 1, 2, 2)):
            path = self.root / f"source-{source}.ec3"
            wav = path.with_suffix(".wav")
            subprocess.run([fixture, "multi-dependent-donor", path, str(source)], check=True)
            subprocess.run([cli, "decode", path, "--base", "-o", wav], check=True, capture_output=True)
            with verify_audio.FloatWave(wav) as wave:
                values = verify_audio.floats(wave.read(wave.frames))
            donors.append([list(values[c::channels]) for c in range(channels)])
        self.planes = [donors[source][channel] for _, source, channel in self.order]
        self.assertTrue(all(max(map(abs, plane)) > 0.01 for plane in self.planes))

    def verify(self, planes, *, speakers=None, mode="exact", case=None, **limits):
        reference = self.root / "reference.wav"
        write_wave(reference, 48000, planes)
        manifest = self.root / "manifest.json"
        segment = {"sample_rate": 48000, "samples": len(planes[0]),
                   "speakers": speakers or [name for name, _, _ in self.order],
                   "pcm": {"mode": mode, **limits}, "reference": {"kind": "independent", "wav": str(reference)}}
        case = case or {
            "id": "multi-dependent-programme-1", "input": {"path": str(self.input)},
            "command": ["decode", "{input}", "--programme", "1", "--base", "--output", "{output}"],
            "metadata": [{"type": "configuration", "path": "presentation_source_id", "equals": 1},
                         {"type": "configuration", "path": "signals", "equals": 16}]}
        manifest.write_text(json.dumps({"schema_version": 1, "cases": [{**case, "segments": [segment]}]}))
        work = self.root / "work"
        call = subprocess.run([sys.executable, "-B", Path(verify_audio.__file__), manifest, "--cli", cli,
                               "--work", work, "--report", self.root / "report.json"], capture_output=True)
        report = json.loads((self.root / "report.json").read_text())
        shutil.rmtree(work, ignore_errors=True)
        return call.returncode, report

    def test_independent_reference_passes_and_mutations_fail(self):
        code, report = self.verify(self.planes)
        self.assertEqual(code, 0, report)
        self.assertTrue(report["cases"][0]["segments"][0]["pcm"]["bit_exact"])
        self.assertEqual(report["build"]["abi_major"], 1)

        swapped = list(self.planes)
        swapped[4], swapped[13] = swapped[13], swapped[4]
        shifted = [[0.0] + p[:-1] for p in self.planes]
        quieter = [float32([v * 0.999 for v in p]) for p in self.planes]
        for label, planes in (("swap", swapped), ("shift", shifted), ("gain", quieter)):
            with self.subTest(label):
                code, report = self.verify(planes, mode="tolerance", max_abs_error=1e-6, rms_error=1e-7)
                self.assertEqual(code, 1)
                self.assertIn("max_abs_error", report["cases"][0]["segments"][0]["failures"])
        code, report = self.verify([p[:-256] for p in self.planes])
        self.assertEqual(code, 1)
        self.assertIn("sample_count", report["cases"][0]["segments"][0]["failures"])

    def test_rendered_7_1_4_speakers_carry_their_bed_signals(self):
        caps = json.loads(subprocess.check_output([cli, "capabilities"]).splitlines()[0])
        if not caps["features"]["oamd_render"] or not caps["features"]["joc"]:
            self.skipTest("native JOC rendering unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        scene = self.root / "scene.wav"
        subprocess.run([cli, "decode", room, "--scene", "-o", scene], check=True, capture_output=True)
        with verify_audio.FloatWave(scene) as wave:
            values = verify_audio.floats(wave.read(wave.frames))
        beds = [list(values[0::2]), list(values[1::2])]
        silent = [0.0] * len(beds[0])
        names = ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left",
                 "rear_right", "top_front_left", "top_front_right", "top_rear_left", "top_rear_right"]
        case = {"id": "room-7.1.4", "input": {"path": str(room)},
                "command": ["render", "{input}", "--target", "7.1.4", "--output", "{output}"],
                "metadata": [{"type": "segment", "path": "target", "equals": "7.1.4"},
                             {"type": "frame", "path": "render.native_profile", "equals": 1}]}
        # The source's top-back bed pair feeds the top-rear speakers directly (S448
        # Table 6). The renderer's float gain path differs from the decoded rows by
        # about 1e-5 at most, far below the signal level the mutations move.
        limits = {"mode": "tolerance", "max_abs_error": 1e-4, "rms_error": 1e-5}
        code, report = self.verify([silent] * 10 + beds, speakers=names, case=case, **limits)
        self.assertEqual(code, 0, report)
        per_channel = report["cases"][0]["segments"][0]["pcm"]["per_channel"]
        self.assertTrue(all(c["max_abs_error"] == 0 for c in per_channel[:10]))
        for label, planes in (("swapped", [silent] * 10 + beds[::-1]),
                              ("side", [silent] * 4 + beds + [silent] * 6)):
            with self.subTest(label):
                code, report = self.verify(planes, speakers=names, case=case, **limits)
                self.assertEqual(code, 1)
                self.assertIn("max_abs_error", report["cases"][0]["segments"][0]["failures"])

    def test_corrupt_input_reports_process_failure(self):
        self.input.write_bytes(self.input.read_bytes()[:-1])
        code, report = self.verify(self.planes)
        self.assertEqual(code, 1)
        self.assertEqual(report["cases"][0]["failures"], ["process_failed"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", type=Path)
    parser.add_argument("--fixture", type=Path)
    args, rest = parser.parse_known_args()
    cli, fixture = args.cli, args.fixture
    if (cli is None) != (fixture is None):
        parser.error("--cli and --fixture go together")
    if cli is None:
        del RealCliTests
    unittest.main(argv=[sys.argv[0], *rest])
