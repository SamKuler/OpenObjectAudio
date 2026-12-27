# SPDX-License-Identifier: Apache-2.0
"""DTS-HD and DTS-UHD scene inspection, clocks and offline rendering."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from cli_tests import chna_chunk, wave_planes, wave_with_fact
from dts_mp4_fixture import mp4, pcm_track, track
from fixtures.psr_reference import LAYOUTS, extent_gains, point_panner


GAIN = 23170 / 32768  # Q15 gain code 54 on waveform 0; waveform 1 is at unity.
TICK_GAINS = (1, GAIN, GAIN, 16423 / 32768, 16423 / 32768, 1)
BED_714 = [(0, "front_left"), (1, "front_right"), (2, "centre"), (3, "lfe"),
           (6, "side_left"), (7, "side_right"), (8, "rear_left"), (9, "rear_right"),
           (10, "top_front_left"), (11, "top_front_right"), (16, "top_rear_left"), (17, "top_rear_right")]
BED_51 = BED_714[:4] + [(4, "surround_left"), (5, "surround_right")]


def hd_wave(channel, i, au, bits=24):
    """Signed HD fixture waveforms in 24-bit units."""
    sign = -1 if (i >> channel) & 1 else 1
    return sign * ((channel + 1) * 701 + 187 * au + i) * (1 << (24 - bits))


def hd_rendered_left(i, left, right, height, bits):
    # Inverse fold ramps from the two ±34.5° / 12° gains to [1, 0].
    # Panning places the left point on L immediately at the AU boundary.
    mix = (-1 if i & 1 else 1) * (2 * 1301 + i)
    top = math.floor(hd_wave(height, i, 1, bits) * GAIN + 0.5)
    first, second = hd_wave(left, i, 1, bits), hd_wave(right, i, 1, bits)
    transition = (1 - i / 512) * ((1 - 0.915177954699) * first - 0.130516743632 * second)
    return (mix - top + transition) / 2**23


def lcr_rendered_sample(index):
    # Unity panning restores each separated C/L/R component to its own
    # speaker. Only the four height signals move out of the input mix.
    au, i = divmod(index, 512)
    mix = [(-1 if i & 1 else 1) * (c * 1301 + i) for c in (2, 3, 1, 4, 5, 6, 7, 8)]
    tops = [hd_wave(c, i, au) for c in range(3, 7)]
    for dest, sample in zip((0, 1, 6, 7), tops):
        mix[dest] -= math.floor(sample * GAIN + 0.5)
    return [v / 2**23 for v in mix + tops]


def lcr_surround_sample(index, retain_heights):
    # The C/L/R objects coincide with their original speakers. For each
    # side at 90°, resolve against 30° and 110° by the sine rule. Each rear
    # at 135° sits between the surrounds at 110° and 250°.
    left, right, centre, lfe, ls, rs, lb, rb, tfl, tfr, tbl, tbr = lcr_rendered_sample(index)
    if not retain_heights:
        left, right, lb, rb = left + tfl, right + tfr, lb + tbl, rb + tbr
    a, b = math.sin(math.radians(20)), math.sin(math.radians(60))
    front, side = a / math.hypot(a, b), b / math.hypot(a, b)
    near, far = math.cos(math.radians(25)), math.sin(math.radians(25))
    result = [left + front * ls, right + front * rs, centre, lfe,
              side * ls + near * lb + far * rb, side * rs + near * rb + far * lb]
    return result + [tfl, tfr, tbl, tbr] if retain_heights else result


def source_pair(i, gain=GAIN):
    """XLL waveforms in object order, with the authored gain applied once."""
    first = (3000 + i) * (-1 if i & 1 else 1) / 32768 * gain
    second = (9000 + i) * (-1 if i & 2 else 1) / 32768
    return second, first


def xll_inputs(count, i):
    """Unscaled XLL samples shared by the channel-bed and AmbiX vectors."""
    if count == 2:
        return source_pair(i, gain=1)[::-1]
    return [(-1 if (i >> c) & 1 else 1) * (1000 * (c + 1) + i) / 32768 for c in range(count)]


def rem_targets(bed, smooth):
    """Dense stereo targets, one row per output and one column per original waveform."""
    p = 16423 / 32768
    if bed:
        normal = ((GAIN, 1, 0, p, 0), (GAIN, 0, 1, 0, -p))  # C, L, R, Ls, Rs
    else:
        normal = ((1, GAIN), (-p, 1))  # A, B before the AmbiX adapter
    for tick, gain in enumerate(TICK_GAINS):
        rows = normal[::-1] if 1 <= tick <= 3 else normal
        if smooth and tick == 3:
            # Only the first waveform still feeds L. Every omitted term
            # decays towards zero, including all previous contributions to R.
            rows = ((1,) + (0,) * (len(normal[0]) - 1), (0,) * len(normal[0]))
        yield [[gain * coefficient for coefficient in row] for row in rows]


def rem_pcm(input_count, targets, coefficients):
    """Closed form for each 512-sample step, continuous across access units."""
    levels = [[0.0] * len(row) for row in targets[0]]
    for tick, target in enumerate(targets):
        initial = levels
        for n in range(512):
            decay = coefficients[tick // 2] ** (n + 1)
            levels = [[b + (a - b) * decay for a, b in zip(start, end)]
                      for start, end in zip(initial, target)]
            inputs = xll_inputs(input_count, (tick % len(TICK_GAINS)) * 512 + n)
            yield [sum(x * w for x, w in zip(inputs, row)) for row in levels]


# ACNs carried in XLL order. The custom two-channel matrix supplies W,Y,X.
HOA_INPUTS = {"hoa": (0, 1, 2, 3), "hoa-order2": tuple(range(9)),
              "hoa-b-horizontal": (0, 3, 1), "hoa-b": (0, 3, 1, 2),
              "hoa-matrix": (0, 1), "hoa-2h0v": (0, 1, 3, 4, 8),
              "hoa-2h1p": (0, 1, 2, 3, 4, 8), "hoa-2h1v": (0, 1, 2, 3, 4, 5, 7, 8)}


def ambix_sample(name, i):
    gain = TICK_GAINS[i // 512]
    if name == "hoa-matrix":
        b, a = source_pair(i, gain=1)
        return [gain * v / 32768 for v in (32846 * (a + b), 46340 * (a - b), 0, -32846 * b)]
    acns = HOA_INPUTS[name]
    out = [0.0] * (4 if len(acns) <= 4 else 9)
    for acn, sample in zip(acns, xll_inputs(len(acns), i)):
        out[acn] = sample * gain
    if name.startswith("hoa-b"):
        out[0] *= 62725 / 32768  # TS 103 491 Table 5-1, SQRT2Q1DOT15.
    return out


def hoa_surround_matrix(count):
    # Python EAR reference (fixtures/ear_hoa_reference.hpp), restricted
    # to the transmitted order. Restore unit power in the N3D basis.
    front = (0.233721511377, 0.289821220849, 0, 0.2867113923, 0.370178519878, 0, 0.121830360684, 0, -0.0377936578434)
    centre = (0.154238059325, 0, 0, 0.247855517427, 0, 0, 0.159461696609, 0, 0.254263279619)
    rear = (0.43604470155, 0.42090204809, 0, -0.401699632998, -0.0989484163348, 0, 0.0855436787074, 0, -0.0757183126692)

    def mirror(row):
        return tuple(-v if k in (1, 4, 5) else v for k, v in enumerate(row))

    rows = (front, mirror(front), centre, (0,) * count, rear, mirror(rear))
    power = sum(v * v / (2 * math.isqrt(k) + 1) for row in rows for k, v in enumerate(row[:count]))
    return [[v / math.sqrt(power) for v in row[:count]] for row in rows]


def scale_table(mask, reference):
    """Authoring order converted to 2, 5, 7 and 11 full-range channels."""
    codes = [code if mask & (1 << i) else None for i, code in enumerate((31, 25, 0, 19))]
    gains = []
    for band in range(4):
        code = next((c for c in codes[band:] if c is not None), reference)
        gains.append(10 ** ((code - reference) / 20))
    return codes, gains


def scaled_pairs(reference, band):
    # Each sync restarts the waveform, while the two object gains keep
    # their smoothing history. The presentation gain changes in one step.
    for section in range(16):
        gain = scale_table(15 - section, reference)[1][band]
        for i in range(1024):
            level = gain * (1 - 0.9978 ** (section * 1024 + i + 1))
            left, right = source_pair(i)
            yield level * left, level * right


def stereo_bed(pairs):
    fmt = struct.pack("<HHIIHH", 3, 2, 48000, 48000 * 8, 8, 32)
    chna = chna_chunk([(i, f"ATU_{i:08x}", f"AC_000100{i:02x}", "AP_00010002") for i in (1, 2)])
    data = b"".join(struct.pack("<ff", *pair) for pair in pairs)
    return wave_with_fact(fmt, len(data) // 8, data, chna)


def crossing(index):
    i = index % 1024
    pair = source_pair(i)
    return pair if i < 512 else pair[::-1]


def smooth_surround(i):
    """Closed-form response to two 512-sample gain steps, starting from silence."""
    sample = i + 1
    moved = max(0, sample - 512)
    output = [0.0] * 6
    for c, (value, coefficient) in enumerate(zip(source_pair(i), (0.9999, 0.9978))):
        output[c] = value * (1 - coefficient ** min(sample, 512)) * coefficient ** moved
        output[4 + c] = value * (1 - coefficient ** moved)
    return output


def rows(text):
    return [json.loads(line) for line in text.splitlines()]


def object_options(ids):
    return [arg for value in ids for arg in ("--dts-object", str(value))]


def static_metadata(au):
    """Expected AP 0 metadata from the two authored packet sets in static.dtsuhd."""
    nominal = au < 4
    complete = au not in (0, 4)
    reused = au in (2, 3)
    rows = ((28, 1, 3, -24), (11, 2, 2, -29.5), (41, 3, 1, -20.5)) if nominal else ((32, 1, 4, -23), (0, 10, 5, -40))
    measurements = [dict(loudness_code=code, asset_type=asset, measurement_type=kind, integrated_loudness=db)
                    for code, asset, kind, db in rows]
    profiles = []
    if complete:
        profiles = [dict(curve_index=index, curve_code=None, curve_parameters=None,
                         smoothing_codes=None, smoothing_parameters=None)
                    for index in ((None, 5, None) if nominal else (15, 0, None))]
        if not nominal:
            profiles[0].update(curve_code=11482, curve_parameters=[10, 4, 8, 5, -5, 8, -25],
                               smoothing_codes=[5, 44, 20, 63, 33, 53], smoothing_parameters=[1, 100, 100, 2000, 10, .01])
    return [dict(presentation_index=0, packet_count=2, packet_bytes=3 if nominal else 7,
                 packets_received=(1, 2, 1, 2, 1, 2, 2)[au], update=not reused, reused=reused,
                 complete=complete, nominal=nominal, measurement_count=len(rows),
                 offline=True if complete and not nominal else None,
                 measurements=measurements if complete else measurements[:1], profiles=profiles)]


class DtsCliTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        cls.features = cls.caps["features"]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        subprocess.run([fixture, self.work], check=True)
        self.objects = self.work / "objects.dtsuhd"
        self.wav = self.work / "out.wav"
        self.sidecar = self.work / "out.wav.jsonl"

    def invoke(self, *args, code=0):
        result = subprocess.run([cli, *args], text=True, capture_output=True)
        self.assertEqual(result.returncode, code, result.stderr)
        return result

    def render(self, path, target, *options, rate=48000):
        self.invoke("render", path, "--target", target, "--overwrite", "-o", self.wav, *options)
        report = rows(self.sidecar.read_text(encoding="utf-8"))
        segment, = (r for r in report if r["type"] == "segment")
        pcm = wave_planes(self.wav)
        self.assertEqual((segment["target"], segment["rate"], segment["channels"]), (target, rate, len(pcm)))
        self.assertEqual((report[-1]["type"], report[-1]["exported_samples"]), ("end", len(pcm[0])))
        self.assertTrue(all(math.isfinite(v) for plane in pcm for v in plane))
        return report, segment, pcm

    def hd_frames(self, path, option, codec, speakers, count, fold, *, declarations=None, position_ids=()):
        data = path.read_bytes()
        offsets = [0, data.index(bytes.fromhex("7ffe8001"), 4), len(data)]
        report = rows(self.invoke("inspect", path, option, "--stream", "0").stdout)
        self.assertEqual((report[0]["codec"], report[0]["time_base"]), (codec, [1, 48000]))
        self.assertEqual((report[-1]["frames"], report[-1]["packets"]), (2, None))
        frames = [r for r in report if r["type"] == "frame"]
        self.assertEqual(len(frames), 2)
        bed_signals = [role + 1 for role, _ in speakers]
        points = [256 + n for n in range(count)]
        for n, row in enumerate(frames):
            self.assertEqual((row["au"], row["source_byte"], row["access_unit_bytes"]),
                             (n, offsets[n], offsets[n + 1] - offsets[n]))
            self.assertEqual((row["start_sample"], row["sample_count"], row["sample_rate"]),
                             (n * 512, 512, 48000))
            self.assertEqual((row["profile"], row["scene_bound"]), (0, True))
            self.assertIs(row["standard_heights"], speakers == BED_714)
            self.assertFalse(row["compatibility_fallback"])
            self.assertEqual(row.get("hd_fold"), fold if self.caps["abi_minor"] >= 14 else None)
            if self.caps["abi_minor"] >= 15:
                self.assertEqual(row["hd_declarations"], count if declarations is None else declarations)
                self.assertEqual(row["hd_position_ids"], list(position_ids))
            else:
                self.assertNotIn("hd_declarations", row)
                self.assertNotIn("hd_position_ids", row)
            self.assertEqual(row["dts_available_ids"], list(range(count)))
            self.assertEqual(row["dts_active_ids"], list(range(count)))
            self.assertEqual(row["signal_ids"], bed_signals + points)
            bed, *objects = row["elements"]
            self.assertEqual((bed["id"], bed["kind"], bed["signals"]), (1, 0, bed_signals))
            self.assertEqual([(s["role"], s["name"]) for s in bed["speakers"]], speakers)
            self.assertEqual([(e["id"], e["kind"], e["signals"]) for e in objects],
                             [(p, 1, [p]) for p in points])
            self.assertEqual([(u["element_id"], u["kind"], u["begin_sample"], u["end_sample"])
                              for u in row["updates"]], [(p, 0, n * 512, n * 512) for p in points])
        return frames

    def check_point(self, step, azimuth, elevation, gain=1):
        self.assertEqual(step["first"], step["last"])
        self.assertEqual(step["first"]["gain"], gain)
        az, el = map(math.radians, (azimuth, elevation))
        position = (math.sin(az) * math.cos(el), math.cos(az) * math.cos(el), math.sin(el))
        for actual, expected in zip(step["first"]["position"], position):
            self.assertAlmostEqual(actual, expected)

    def test_mode1_mixed_scene(self):
        enabled = self.caps["abi_minor"] >= 13 and self.features["dts_decode"]
        self.assertIs(self.caps["dts_hd_mode1_v1"], enabled)
        if not enabled:
            path = self.work / "d3.dts"
            self.assertFalse(self.invoke("inspect", path, "--dts-hd-mode1", code=1).stdout)
            self.invoke("render", path, "--dts-hd-mode1", "--target", "7.1.4", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        # The backend labels the one- and two-point fixtures MA X IMAX
        # and the four-point fixture MA. The selected scene model is common.
        for count, profile in ((1, 7), (2, 7), (4, 5)):
            with self.subTest(objects=count):
                path = self.work / f"d{count - 1}.dts"
                frames = self.hd_frames(path, "--dts-hd-mode1", "dts_hd_mode1_v1", BED_714, count, "explicit")
                self.assertEqual([r["dts_profile"] for r in frames], [profile, profile])
                self.check_point(frames[0]["updates"][0], 0, 25.5)
                self.check_point(frames[1]["updates"][0], -110, 0)
                if self.caps["dts_hd_objects_v1"]:
                    expanded = self.hd_frames(path, "--dts-hd-objects", "dts_hd_objects_v1",
                                              BED_714, count, "explicit")
                    self.assertEqual(expanded, frames)

    def test_hd_objects_mixed_scene(self):
        enabled = self.caps["abi_minor"] >= 14 and self.features["dts_decode"]
        self.assertIs(self.caps["dts_hd_objects_v1"], enabled)
        small = self.work / "d0-51.dts"
        if not enabled:
            self.assertFalse(self.invoke("inspect", small, "--dts-hd-objects", code=1).stdout)
            self.invoke("render", small, "--dts-hd-objects", "--target", "5.1", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        pair = self.work / "d1-position.dts"
        for path in (small, pair):
            self.invoke("inspect", path, code=1)
            refused = self.invoke("inspect", path, "--dts-hd-mode1", code=1)
            self.assertFalse(refused.stdout)
            self.assertEqual(json.loads(refused.stderr.splitlines()[0])["status"], -4)
        frames = self.hd_frames(small, "--dts-hd-objects", "dts_hd_objects_v1", BED_51, 1, "explicit")
        self.check_point(frames[0]["updates"][0], 0, 25.5)
        self.check_point(frames[1]["updates"][0], -30, 0)
        frames = self.hd_frames(pair, "--dts-hd-objects", "dts_hd_objects_v1", BED_714, 2, "position",
                                position_ids=(0, 1))
        for index, sign in enumerate((-1, 1)):
            self.check_point(frames[0]["updates"][index], sign * 34.5, 12)
            self.check_point(frames[1]["updates"][index], sign * 30, 0)

    def test_hd_objects_loudspeakers(self):
        if not self.caps["dts_hd_objects_v1"]:
            self.skipTest("DTS-HD Objects v1 unavailable")
        small = self.work / "d0-51.dts"
        pair = self.work / "d1-position.dts"
        if not self.features["scene_render"]:
            self.invoke("render", small, "--dts-hd-objects", "--target", "5.1", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        for path, target in ((small, "2.0"), (pair, "5.1")):
            failed = self.invoke("render", path, "--dts-hd-objects", "--target", target, "-o", self.wav, code=1)
            error = json.loads(failed.stderr.splitlines()[0])
            self.assertEqual((error["operation"], error["status"]), ("renderer_process", -4))
            self.assertFalse(self.wav.exists() or self.sidecar.exists())

        cases = [(small, "5.1", BED_51, "explicit")]
        if self.features["oamd_render"] or self.features["truehd_render"]:
            cases.append((pair, "7.1.4", BED_714, "position"))
        for path, target, speakers, fold in cases:
            with self.subTest(target=target):
                report, segment, pcm = self.render(path, target, "--dts-hd-objects")
                self.assertEqual((report[0]["codec"], segment["render_profile"]), ("dts_hd_objects_v1", "scene"))
                self.assertEqual([(s["role"], s["name"]) for s in segment["speakers"]], speakers)
                self.assertEqual([r["hd_fold"] for r in report if r["type"] == "frame"], [fold, fold])
                self.assertEqual([len(p) for p in pcm], [1024] * len(speakers))
                self.assertTrue(all(any(p) for p in pcm))
                if path == small:
                    # The second AU folds the point at unity into L. Panning to
                    # the same speaker recovers the input mix, sample for sample.
                    left = [(-1 if i & 1 else 1) * (2 * 1301 + i) / 2**23 for i in range(512)]
                    self.assertEqual(pcm[0][512:], left)
                    self.assertNotEqual(pcm[0][:512], left)
                else:
                    self.assertLess(max(abs(v - hd_rendered_left(i, 0, 1, 2, 20))
                                        for i, v in enumerate(pcm[0][512:])), 3e-8)
                    # The points land on the two front speakers in AU 2.
                    # Only the four signed 20-bit height signals reach the tops.
                    for channel, plane in enumerate(pcm[8:], 2):
                        self.assertEqual(plane[512:], [hd_wave(channel, i, 1, 20) / 2**23 for i in range(512)])

    def test_adapt_bed(self):
        enabled = self.caps["abi_minor"] >= 22 and self.features["scene_render"]
        self.assertIs(self.caps["scene_adapt_bed"], enabled)
        path = self.work / "d0-51.dts"
        profiles = []
        if self.caps["dts_hd_expanded_sources"]:
            profiles.append("--dts-hd-objects")
        if self.caps["dts_native_core"]:
            profiles.append("--dts-native-objects")
        if not enabled:
            for option in profiles:
                self.invoke("render", path, option, "--adapt-bed", "--target", "2.0", "-o", self.wav, code=1)
                self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        for option in profiles:
            with self.subTest(option=option):
                _, segment, stereo = self.render(path, "2.0", option, "--adapt-bed")
                self.assertIs(segment["adapt_bed"], True)
                self.assertEqual([len(plane) for plane in stereo], [1024, 1024])
                # In AU 2 the point returns to L. Centre and the near
                # surround play at -3 dB, with no contribution from LFE.
                for ch, samples in enumerate(stereo):
                    for i, actual in enumerate(samples[512:]):
                        left_or_right = (2 + ch) * 1301 + i
                        centre_and_surround = (5 + ch) * 1301 + 2 * i
                        value = left_or_right + centre_and_surround / math.sqrt(2)
                        self.assertAlmostEqual(actual, (-1 if i & 1 else 1) * value / 2**23, delta=1e-9)
                _, strict, pcm = self.render(path, "5.1", option)
                self.assertNotIn("adapt_bed", strict)
                self.assertEqual(self.render(path, "5.1", option, "--adapt-bed")[2], pcm)

                layouts = ["5.1"]
                if self.features["oamd_render"] or self.features["truehd_render"]:
                    layouts.append("5.1.4")
                for layout in layouts:
                    _, _, pcm = self.render(self.work / "d0-lcr.dts", layout, option, "--adapt-bed")
                    self.assertEqual([len(p) for p in pcm], [1024] * (6 if layout == "5.1" else 10))
                    for i, samples in enumerate(zip(*pcm)):
                        wanted = lcr_surround_sample(i, layout == "5.1.4")
                        self.assertLess(max(abs(v - w) for v, w in zip(samples, wanted)), 1e-9)

    def test_adapt_bed_ranges(self):
        if not self.caps["scene_adapt_bed"]:
            self.skipTest("speaker bed adaptation unavailable")
        schedule = self.work / "slices.txt"
        schedule.write_text("777 53\n500 20\n777 53\n", encoding="ascii")
        path = self.work / "d3.dts"
        for option, seek in (("--dts-hd-mode1", "dts_hd_seek"), ("--dts-hd-objects", "dts_hd_seek"),
                             ("--dts-native-objects", "dts_native_hd_seek")):
            if not self.caps[seek]:
                continue
            with self.subTest(option=option):
                args = (path, "5.1.2", option, "--adapt-bed")
                _, _, pcm = self.render(*args)
                self.assertEqual(len(pcm), 8)
                self.assertTrue(all(any(plane) for plane in pcm))
                report, segment, part = self.render(*args, "--ranges", schedule, "--interval", "512")
                self.assertIs(segment["adapt_bed"], True)
                self.assertEqual([r["checkpoint_frame"] for r in report if r["type"] == "range"], [512, 0, 512])
                self.assertEqual(part, [p[777:830] + p[500:520] + p[777:830] for p in pcm])

    def test_hd_expanded_sources(self):
        enabled = self.caps["abi_minor"] >= 15 and self.features["dts_decode"]
        self.assertIs(self.caps["dts_hd_expanded_sources"], enabled)
        lcr = self.work / "d0-lcr.dts"
        mixed = self.work / "d4-mixed.dts"
        for path in (lcr, mixed):
            if self.caps["dts_hd_mode1_v1"]:
                refused = self.invoke("inspect", path, "--dts-hd-mode1", code=1)
                self.assertFalse(refused.stdout)
                self.assertEqual(json.loads(refused.stderr.splitlines()[0])["status"], -4)
            if not enabled:
                self.assertFalse(self.invoke("inspect", path, "--dts-hd-objects", code=1).stdout)
        if not enabled:
            return
        frames = self.hd_frames(lcr, "--dts-hd-objects", "dts_hd_objects_v1", BED_714, 3, "components",
                                declarations=1)
        for frame in frames:
            for step, azimuth in zip(frame["updates"], (0, -30, 30)):
                self.check_point(step, azimuth, 0)
        frames = self.hd_frames(mixed, "--dts-hd-objects", "dts_hd_objects_v1", BED_714, 5, "mixed",
                                position_ids=(1, 4))
        angles = [[(0, 25.5), (-34.5, 12), (-30, 0), (-145.5, 28.5), (34.5, 12)],
                  [(-110, 0), (-30, 0), (30, 0), (145.5, 27), (30, 0)]]
        for frame, points in zip(frames, angles):
            for step, point in zip(frame["updates"], points):
                self.check_point(step, *point)
        if not (self.features["scene_render"] and (self.features["oamd_render"] or self.features["truehd_render"])):
            return
        for path, fold, declarations, ids in ((lcr, "components", 1, []), (mixed, "mixed", 5, [1, 4])):
            with self.subTest(source=path):
                report, segment, pcm = self.render(path, "7.1.4", "--dts-hd-objects")
                self.assertEqual([(s["role"], s["name"]) for s in segment["speakers"]], BED_714)
                self.assertEqual([len(p) for p in pcm], [1024] * 12)
                self.assertEqual([(r["hd_fold"], r["hd_declarations"], r["hd_position_ids"])
                                  for r in report if r["type"] == "frame"], [(fold, declarations, ids)] * 2)
                if path == lcr:
                    for i, samples in enumerate(zip(*pcm)):
                        self.assertEqual(list(samples), lcr_rendered_sample(i), f"sample {i}")
                else:
                    self.assertLess(max(abs(v - hd_rendered_left(i, 1, 4, 5, 24))
                                        for i, v in enumerate(pcm[0][512:])), 3e-8)

    def test_native_objects_and_residual_ranges(self):
        # The native object profile remains distinct from the compatibility options.
        option = "--dts-native-objects"
        mixed = self.work / "d4-mixed.dts"
        if not self.caps["dts_native_core"]:
            self.assertFalse(self.invoke("inspect", mixed, option, code=1).stdout)
            return
        self.hd_frames(mixed, option, "dts_native_hd_objects_v1", BED_714, 5, "mixed",
                       position_ids=(1, 4))
        self.hd_frames(self.work / "d0-51.dts", option, "dts_native_hd_objects_v1", BED_51, 1, "explicit")
        self.invoke("inspect", mixed, option, "--dts-hd-objects", code=2)
        sources = ["d4-history.dts"]
        if self.caps["dts_native_vq"]:
            sources.append("d4-predicted.dts")
        for name in sources:
            with self.subTest(source=name):
                self.check_native_ranges(self.work / name, option)

    def check_native_ranges(self, path, option):
        report = rows(self.invoke("inspect", path, option).stdout)
        self.assertEqual([r["au"] for r in report if r.get("hd_core_residual")], [2])
        self.assertEqual(report[-1]["frames"], 8)
        sizes = [r["access_unit_bytes"] for r in report if r["type"] == "frame"]
        # Start on the Core residual, then on a point that inherits its position.
        # Include the delayed last sample, a crossing and a repeated request.
        segments = [(1024, 129), (1536, 777), (4095, 1), (510, 633), (1536, 777)]
        schedule = self.work / "ranges.txt"
        schedule.write_text("".join(f"{s} {n}\n" for s, n in segments), encoding="ascii")
        options = ("--ranges", schedule, "--interval", "512")
        clone = self.caps["dts_native_clone"]
        for layout, enabled in (("7.1.4", self.caps["dts_native_hd_seek"] and
                                 (self.features["oamd_render"] or self.features["truehd_render"])),
                                ("binaural", self.caps["dts_native_hd_binaural_seek"])):
            if not enabled:
                continue
            with self.subTest(layout=layout):
                _, _, pcm = self.render(path, layout, option)
                if self.caps["dts_hd_expanded_sources"]:
                    self.assertEqual(self.render(path, layout, "--dts-hd-objects")[2], pcm)
                records, segment, partial = self.render(path, layout, option, *options)
                requests = [r for r in records if r["type"] == "range"]
                self.assertEqual(len(requests), len(segments))
                delay = segment["delay_samples"]
                self.assertEqual(delay > 0, layout == "binaural")
                for row, (start, count), history in zip(requests, segments, (2, 3, 1, 0, 3)):
                    packet, skip = divmod(start, 512)
                    end = (start + count + delay + 511) // 512
                    replay = 0 if clone else history
                    self.assertEqual((row["checkpoint_frame"], row["preroll_frames"],
                                      row["decoder_preroll_frames"], row["bytes_read"]),
                                     (packet * 512, skip, replay * 512, sum(sizes[packet-replay:end])))
                for plane, full in zip(partial, pcm):
                    self.assertEqual(plane, [v for s, n in segments for v in full[s:s+n]])
                if clone and self.caps["dts_hd_expanded_sources"]:
                    reference, _, compat = self.render(path, layout, "--dts-hd-objects", *options)
                    self.assertEqual(partial, compat)
                    compat_requests = [r for r in reference if r["type"] == "range"]
                    if self.caps["dts_clone"]:
                        self.assertEqual(compat_requests, requests)
                    else:
                        self.assertLess(sum(r["bytes_read"] for r in requests),
                                        sum(r["bytes_read"] for r in compat_requests))

    def test_mode1_speakers_and_binaural(self):
        if not self.caps["dts_hd_mode1_v1"]:
            self.skipTest("DTS-HD Mode 1 unavailable")
        path = self.work / "d3.dts"
        if not self.features["scene_render"]:
            self.invoke("render", path, "--dts-hd-mode1", "--target", "7.1.4", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        if self.features["oamd_render"] or self.features["truehd_render"]:
            report, segment, pcm = self.render(path, "7.1.4", "--dts-hd-mode1")
            self.assertEqual((report[0]["codec"], segment["render_profile"]), ("dts_hd_mode1_v1", "scene"))
            self.assertEqual([len(p) for p in pcm], [1024] * 12)
            self.assertEqual([(s["role"], s["name"]) for s in segment["speakers"]], BED_714)
            # Bed LFE passes through independently of the object moves.
            lfe = [(-1 if i & 1 else 1) * (4 * 1301 + i) / 2**23 for i in range(512)]
            self.assertEqual(list(pcm[3]), lfe * 2)
            self.assertTrue(all(any(p) for p in pcm))
            if self.caps["dts_hd_objects_v1"]:
                self.assertEqual(self.render(path, "7.1.4", "--dts-hd-objects")[2], pcm)
        else:
            self.invoke("render", path, "--dts-hd-mode1", "--target", "7.1.4", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
        if not self.features["scene_binaural"]:
            self.invoke("render", path, "--dts-hd-mode1", "--target", "binaural", "--overwrite", "-o", self.wav,
                        code=1)
            return
        report, segment, ears = self.render(path, "binaural", "--dts-hd-mode1", "--binaural-filters", "oar-direct")
        self.assertEqual((segment["render_profile"], segment["virtual_layout"], segment["binaural_filters"]),
                         ("scene", "9.1.6", "oar-direct"))
        self.assertEqual((segment["delay_samples"], segment["delay_compensated"]), (255, True))
        self.assertEqual([len(p) for p in ears], [1024, 1024])
        tail, = (r for r in report if r["type"] == "tail")
        self.assertEqual(tail["written"], [{"source_sample": 769, "output_sample": 769, "samples": 255}])
        self.assertTrue(all(any(p[-255:]) for p in ears))

    def test_hd_option_scope(self):
        path = self.work / "d3.dts"
        self.invoke("inspect", path, "--dts-hd-objects", "--adapt-bed", code=2)
        self.invoke("render", Path(__file__).with_name("c_api_room.ec3"), "--adapt-bed",
                    "--target", "2.0", "-o", self.wav, code=2)
        self.invoke("render", self.objects, "--dts-uhd", "--adapt-bed", "--target", "binaural",
                    "-o", self.wav, code=2)
        self.invoke("render", path, "--dts-native-objects", "--adapt-bed", "--target", "binaural",
                    "-o", self.wav, code=2)
        self.invoke("inspect", path, "--dts-hd-objects", "--dts-hd-mode1", code=2)
        for option in ("--dts-hd-mode1", "--dts-hd-objects"):
            for command in (("tracks", path), ("programmes", path), ("capabilities",),
                            ("decode", path, "--scene", "-o", self.wav)):
                self.invoke(*command, option, code=2)
            for conflict in (("--dts-uhd",), ("--dts-object", "0"),
                             ("--interval", "512"), ("--max-checkpoints", "2"), ("--stream", "1"),
                             ("--programme", "0"), ("--presentation", "0"), ("--segment", "0"),
                             ("--complementary", "AO_1001"), ("--base",), ("--assume-au-offset",),
                             ("--native-profile", "ooa-room-v1"), ("--binaural-filters", "oar-direct")):
                with self.subTest(option=option, conflict=conflict):
                    self.invoke("render", path, option, "--target", "7.1.4", "-o", self.wav, *conflict, code=2)
        self.assertFalse(self.wav.exists() or self.sidecar.exists())

    def test_hd_forced_reader_and_rollback(self):
        if not self.caps["dts_hd_mode1_v1"]:
            self.skipTest("DTS-HD Mode 1 unavailable")
        movie = self.work / "objects.mp4"
        movie.write_bytes(mp4(track(self.objects))[0])
        options = ["--dts-hd-mode1"]
        if self.caps["dts_hd_objects_v1"]:
            options.append("--dts-hd-objects")
        for option in options:
            rejected = self.invoke("inspect", movie, option, code=1)
            self.assertFalse(rejected.stdout)
            for path in (self.objects, self.work / "core.dts", self.work / "fixed.dts"):
                with self.subTest(option=option, source=path):
                    result = self.invoke("inspect", path, option, code=1)
                    self.assertFalse(result.stdout)
                    self.assertEqual(json.loads(result.stderr.splitlines()[0])["au"], 0)
        path = self.work / "d3.dts"
        self.invoke("inspect", path, code=1)
        raw = path.read_bytes()
        path.write_bytes(raw[:-1])
        self.wav.write_bytes(b"previous audio")
        self.sidecar.write_bytes(b"previous report")
        before = {p: p.read_bytes() for p in self.work.iterdir()}
        for option in options:
            result = self.invoke("inspect", path, option, "--overwrite", "-o", self.sidecar, code=1)
            error = json.loads(result.stderr.splitlines()[0])
            self.assertEqual((error["status"], error["au"], error["byte"], error["sample"]),
                             (-7, 1, raw.rindex(bytes.fromhex("64582025")), 512))
            if self.features["oamd_render"] or self.features["truehd_render"]:
                result = self.invoke("render", path, option, "--target", "7.1.4", "--overwrite", "-o", self.wav,
                                     code=1)
                self.assertEqual(json.loads(result.stderr.splitlines()[0]), error)
            self.assertEqual({p: p.read_bytes() for p in self.work.iterdir()}, before)

    def test_inspect_and_explicit_reader(self):
        path = self.work / "stream.bin"
        path.write_bytes(self.objects.read_bytes() * 5)  # AUs straddling the input read boundary.
        if not self.features["dts_uhd_objects"]:
            error = self.invoke("inspect", path, "--dts-uhd", code=1)
            self.assertIn("ABI 1.8" if self.caps["abi_minor"] < 8 else "DTS-UHD", error.stderr)
            self.assertFalse(error.stdout)
            return
        report = rows(self.invoke("inspect", path).stdout)
        output = self.work / "report.jsonl"
        self.invoke("inspect", path, "--dts-uhd", "--stream", "0", "-o", output)
        self.assertEqual(rows(output.read_text(encoding="utf-8")), report)
        self.assertEqual((report[0]["codec"], report[0]["time_base"]), ("dts_uhd", [1, 48000]))
        frames = [r for r in report if r["type"] == "frame"]
        self.assertEqual((len(frames), report[-1]["frames"], report[-1]["exported_samples"]), (10, 10, 0))
        size = self.objects.stat().st_size // 2
        for n, row in enumerate(frames):
            self.assertEqual((row["au"], row["source_byte"], row["access_unit_bytes"]), (n, n * size, size))
            self.assertEqual((row["start_sample"], row["sample_count"], row["sample_rate"]), (n * 1024, 1024, 48000))
            self.assertEqual((row["dts_profile"], row["profile"], row["scene_bound"]), (9, 0, True))
            self.assertNotIn("hd_fold", row)
            self.assertNotIn("hd_declarations", row)
            self.assertNotIn("hd_position_ids", row)
            # Object 7 selects waveform 1 of chunk 3, object 11 selects waveform 0.
            self.assertEqual(row["signal_ids"], [769, 770])
            self.assertEqual({e["id"]: (e["kind"], e["signals"]) for e in row["elements"]},
                             {1793: (1, [770]), 2817: (1, [769])})
            self.assertFalse(any("gain_smoothing" in e for e in row["elements"]))
            updates = {(u["element_id"], u["begin_sample"]): u for u in row["updates"]}
            self.assertEqual(len(row["updates"]), 4)
            for element, x, gain in ((1793, -0.5, 1.0), (2817, 0.5, GAIN)):
                for tick, direction in ((0, x), (512, -x)):
                    at = n * 1024 + tick
                    step = updates[element, at]
                    self.assertEqual((step["end_sample"], step["first"]), (at, step["last"]))
                    self.assertEqual(step["first"]["gain"], gain)
                    for actual, expected in zip(step["first"]["position"], (direction, math.sqrt(3) / 2, 0)):
                        self.assertAlmostEqual(actual, expected)

    def test_object_selection_and_group_masks(self):
        path = self.work / "groups.dtsuhd"
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 11
        self.assertIs(self.caps["dts_uhd_object_selection"], supported)
        if not supported:
            refused = self.invoke("inspect", path, "--dts-object", "7", code=1)
            self.assertFalse(refused.stdout)
            return
        # Group 255 enables group 224, whose final membership update
        # adds object 15 and clears its bit. Direct selection bypasses both.
        masks = [(7,), (11,), (), (11,)]
        cases = [
            ((), [(7, 15), (11, 15), (15,), (11,)]),
            ((7,), [(7,)] * 4),
            ((11, 7), [(7, 11)] * 4),
            ((15,), [(15,)] * 4),
            ((255,), masks),
            ((7, 255), masks),
            ((0,), [()] * 4),
            ((*range(32, 63), 7), [(7,)] * 4),
        ]
        for ids, active in cases:
            with self.subTest(ids=ids):
                options = object_options(ids)
                report = rows(self.invoke("inspect", path, *options).stdout)
                self.assertEqual(report[0].get("dts_object_ids"), list(ids) or None)
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual([r["start_sample"] for r in frames], [0, 512, 1024, 1536])
                groups = [224, 255] if not ids or 255 in ids else []
                for row, enabled in zip(frames, active):
                    self.assertEqual(row["dts_available_ids"], [7, 11, 15, 224, 255])
                    self.assertEqual(row["dts_active_ids"], [*enabled, *groups])
                    self.assertEqual(row["signal_ids"], [769, 770])
                    self.assertEqual({e["id"]: e["signals"] for e in row["elements"]},
                                     {1 + 256 * n: [769 if n == 15 else 770] for n in enabled})
                    self.assertEqual({u["element_id"]: u["first"]["gain"] for u in row["updates"]},
                                     {1 + 256 * n: GAIN if n == 11 else 1 for n in enabled})
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(path, "5.1", *options)
                self.assertEqual(rendered[0], report[0])
                self.assertEqual((len(pcm), len(pcm[0])), (6, 2048))
                for i, samples in enumerate(zip(*pcm)):
                    enabled = active[i // 512]
                    shared, centre = source_pair(i, gain=1)
                    expected = (shared if 7 in enabled else 0, GAIN * shared if 11 in enabled else 0,
                                centre if 15 in enabled else 0, 0, 0, 0)
                    self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-7, f"sample {i}")

        movie = self.work / "grouped.mp4"
        movie.write_bytes(mp4(pcm_track(), track(path))[0])
        selected = rows(self.invoke("inspect", movie, "--stream", "1", "--dts-uhd", "--dts-object", "7").stdout)
        self.assertEqual((selected[0]["stream"], selected[0]["dts_object_ids"]), (1, [7]))
        self.assertEqual([[e["id"] for e in f["elements"]] for f in selected if f["type"] == "frame"],
                         [[1793]] * 4)
        self.invoke("inspect", movie, "--stream", "0", "--dts-object", "7", code=1)

    def test_presentation_option_scope_and_availability(self):
        option = "--dts-uhd-presentation"
        for args in [(), ("-1",), ("32",), ("1.5",), ("0", option, "1"), ("0", "--dts-object", "7"),
                     ("0", "--dts-native-objects"), ("0", "--presentation", "0"), ("0", "--programme", "0")]:
            with self.subTest(args=args):
                self.invoke("inspect", self.objects, option, *args, code=2)
        self.invoke("tracks", self.objects, option, "0", code=2)
        self.invoke("decode", self.objects, "--scene", "-o", self.wav, option, "0", code=2)
        self.invoke("inspect", Path(__file__).with_name("c_api_room.ec3"), option, "0", code=1)
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 28
        self.assertIs(self.caps["dts_uhd_presentation_selection"], supported)
        if not supported:
            # Even ordinal zero needs a selection-aware library when explicitly requested.
            if self.features["dts_uhd_objects"]:
                self.invoke("inspect", self.objects)
            self.assertFalse(self.invoke("inspect", self.objects, option, "0", code=1).stdout)
            self.invoke("render", self.objects, "--target", "5.1", "-o", self.wav, option, "0", code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        path = self.work / "presentations.dtsuhd"
        for ordinal in ("2", "31"):
            result = self.invoke("inspect", path, option, ordinal, code=1)
            self.assertFalse(result.stdout)
            error = json.loads(result.stderr.splitlines()[0])
            self.assertEqual((error["status"], error["au"], error["byte"]), (-4, 0, 0))

    def test_selectable_presentations_and_dependency_masks(self):
        if not self.caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires presentation selection")
        path = self.work / "presentations.dtsuhd"
        option = "--dts-uhd-presentation"
        # AP0 is dependency-only. AP1's explicit list is held across a
        # reversal of AP0's packing order at AU 2. AP2 uses only waveform 1.
        first = [[7, 15], [11, 15]] * 2
        azimuth = {7: -30, 11: 30, 15: 0, 21: 110}
        cases = [((), None, 1, 3, [7, 11, 15], first),
                 (("--dts-uhd", option, "0"), 0, 1, 3, [7, 11, 15], first),
                 ((option, "1"), 1, 2, 4, [21], [[21]] * 4),
                 (object_options((7, 21)), None, None, 5, [7, 11, 15, 21], [[7, 21]] * 4)]
        for args, ordinal, index, mask, available, active in cases:
            with self.subTest(args=args):
                report = rows(self.invoke("inspect", path, *args).stdout)
                self.assertEqual(report[0].get("dts_uhd_presentation"), ordinal)
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual([r["start_sample"] for r in frames], [0, 512, 1024, 1536])
                for row, ids in zip(frames, active):
                    self.assertEqual((row["uhd_presentation_count"], row["uhd_selectable_mask"],
                                      row["uhd_presentation_index"], row["uhd_presentation_mask"]),
                                     (3, 6, index, mask))
                    self.assertEqual((row["dts_available_ids"], row["dts_active_ids"]), (available, ids))
                    self.assertEqual(row["uhd_waveform_count"], 2)
                    self.assertEqual(row["signal_ids"], [770] if index == 2 else [769, 770])
                    self.assertEqual({e["id"]: e["signals"] for e in row["elements"]},
                                     {1 + 256 * n: [769 if n == 15 else 770] for n in ids})
                    updates = {u["element_id"]: u for u in row["updates"]}
                    for n in ids:
                        self.check_point(updates[1 + 256 * n], azimuth[n], 0)
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(path, "5.1", *args)
                self.assertEqual(rendered[0], report[0])
                self.assertEqual([len(p) for p in pcm], [2048] * 6)
                for i, samples in enumerate(zip(*pcm)):
                    enabled = active[i // 512]
                    shared, centre = source_pair(i, gain=1)
                    expected = (shared if 7 in enabled else 0, shared if 11 in enabled else 0,
                                centre if 15 in enabled else 0, 0, 0, shared if 21 in enabled else 0)
                    self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-7, f"sample {i}")

    def test_split_object_metadata_matches_one_chunk(self):
        if not self.caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires the UHD presentation directory")
        source = self.work / "parts.dtsuhd"
        control = self.work / "parts-reference.dtsuhd"
        # The static centre (16) is carried forward. Dynamic object 41
        # registers in the first predictive frame using the other waveform.
        for ids in ((), (41,), (16, 41)):
            with self.subTest(objects=ids):
                args = object_options(ids)
                report = rows(self.invoke("inspect", source, *args).stdout)
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual([f["start_sample"] for f in frames], [0, 512, 1024, 1536])
                for au, frame in enumerate(frames):
                    available = [7, 11, *range(16, 40)] + ([41] if au else [])
                    active = [n for n in ids if n in available] if ids else [7, 11]
                    self.assertEqual((frame["dts_available_ids"], frame["dts_active_ids"]), (available, active))
                    self.assertEqual((frame["uhd_presentation_count"], frame["uhd_presentation_mask"]),
                                     (1, int(bool(active))))
                    self.assertEqual({e["id"]: e["signals"] for e in frame["elements"]},
                                     {1 + 256 * n: [770 if n in (7, 41) else 769] for n in active})
                if not self.features["scene_render"]:
                    continue
                _, _, pcm = self.render(source, "5.1", *args)
                self.assertEqual([len(p) for p in pcm], [2048] * 6)
                self.assertEqual(pcm, self.render(control, "5.1", *args)[2])
                for i, samples in enumerate(zip(*pcm)):
                    expected = [0.0] * 6
                    if ids:
                        late, fixed = source_pair(i, gain=1)
                        expected[2] = (fixed if 16 in ids else 0) + (late if i >= 512 else 0)
                    else:
                        base = 4 if 512 <= i < 1536 else 0
                        expected[base:base + 2] = source_pair(i)
                    self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-7, f"sample {i}")

    def test_late_object_reenters_with_new_signal_and_inherited_scale(self):
        if not self.caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires presentation selection")
        source = self.work / "late.dtsuhd"
        selection = ("--dts-object", "21")
        # AP1 carries the scale at sync. It first participates at AU 2.
        refused = self.invoke("inspect", source, *selection, code=1)
        diagnostic = json.loads(refused.stderr.splitlines()[0])
        self.assertEqual((diagnostic["message"], diagnostic["au"], diagnostic["sample"]),
                         ("unsupported_dts_uhd_presentation_scale", 2, 1024))
        args = (*selection, "--dts-scale", "table-25")
        frames = [f for f in rows(self.invoke("inspect", source, *args).stdout) if f["type"] == "frame"]
        self.assertEqual([f["start_sample"] for f in frames], list(range(0, 3072, 512)))
        for au, frame in enumerate(frames):
            self.assertEqual(frame["signal_ids"], [769, 770])
            self.assertIsNone(frame["uhd_presentation_index"])
            # Before AP1 participates, AU 1 advertises only transmitted IDs.
            # After participation the static centre remains visible at AU 4.
            available = [7, 9, 11] if au == 1 else [7, 9, 11, 12]
            if au in (0, 1, 4):
                self.assertEqual(frame["dts_available_ids"], available)
                self.assertEqual((frame["uhd_presentation_mask"], frame["dts_active_ids"]), (0, []))
                self.assertNotIn("presentation_scale", frame)
                self.assertFalse(frame["elements"] or frame["updates"])
                continue
            self.assertEqual(frame["dts_available_ids"], available + [21, 224])
            self.assertEqual((frame["uhd_presentation_mask"], frame["dts_active_ids"]), (2, [21]))
            self.assertEqual(frame["presentation_scale"]["codes"], [None, None, None, 19])
            element, = frame["elements"]
            self.assertEqual((element["id"], element["signals"]), (5377, [770] if au == 5 else [769]))
            update, = frame["updates"]
            self.check_point(update, 0 if au == 5 else 110, 0, gain=GAIN if au == 5 else 1)
        if not self.features["scene_render"]:
            return
        _, _, solo = self.render(source, "5.1", *args)
        _, _, group = self.render(source, "5.1", "--dts-object", "224", "--dts-scale", "table-25")
        for pcm in (solo, group):
            self.assertEqual([len(p) for p in pcm], [3072] * 6)
        level = 10 ** (-6 / 20)
        for i in range(3072):
            au, local = divmod(i, 512)
            wave1, wave0 = source_pair(i, gain=1)
            # Group 224 activates 11 at FR, then 12 at C. Both return
            # after the gap, with 11 inheriting the new FL position.
            ramp = wave1 * (1 - 0.9978 ** (local + 1))
            expected_solo = (0, 0, GAIN * wave1 if au == 5 else 0, 0, 0, wave0 if au in (2, 3) else 0)
            expected_group = (ramp if au == 5 else 0, GAIN * ramp if au == 2 else 0,
                              wave0 if au in (3, 5) else 0, 0, 0, 0)
            for pcm, expected in ((solo, expected_solo), (group, expected_group)):
                error = max(abs(p[i] - level * sample) for p, sample in zip(pcm, expected))
                self.assertLess(error, 1e-7, f"sample {i}")

    def test_reference_studio_follows_the_participating_presentation(self):
        if self.caps["abi_minor"] < 29 or not self.features["dts_uhd_objects"]:
            self.skipTest("requires UHD reference studio metadata")
        late = (self.work / "late.dtsuhd").read_bytes()
        path = self.work / "studio.dtsuhd"
        path.write_bytes(late * 2)
        declaration = [{"presentation_index": 2, "radius_m": 8, "horizontal_angle_deg": 50, "aspect_ratio": 1}]
        # AP2 object 9 is FL, AP0 object 7 is C. Only AP2 has a studio.
        for args, active in ((("--dts-uhd-presentation", "2"), 9), (("--dts-object", "9"), 9),
                             (("--dts-object", "7"), 7)):
            with self.subTest(args=args):
                frames = [f for f in rows(self.invoke("inspect", path, *args).stdout) if f["type"] == "frame"]
                self.assertEqual([f["start_sample"] for f in frames], list(range(0, 6144, 512)))
                for frame in frames:
                    self.assertEqual(frame["dts_active_ids"], [active])
                    if active == 9:
                        self.assertEqual(frame["uhd_studios"], declaration)
                    else:
                        self.assertNotIn("uhd_studios", frame)
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(path, "5.1", *args)
                self.assertEqual([f.get("uhd_studios") for f in rendered if f["type"] == "frame"],
                                 [f.get("uhd_studios") for f in frames])
                self.assertEqual([len(p) for p in pcm], [6144] * 6)
                for i, samples in enumerate(zip(*pcm)):
                    left, centre = source_pair(i % 3072, gain=1)
                    expected = (left if active == 9 else 0, 0, centre if active == 7 else 0, 0, 0, 0)
                    self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-7, f"sample {i}")

        # A new sync clears the declaration until AP2 returns.
        path.write_bytes(late + (self.work / "parts-reference.dtsuhd").read_bytes() + late)
        report = rows(self.invoke("inspect", path, "--dts-object", "9").stdout)
        self.assertEqual(["uhd_studios" in f for f in report if f["type"] == "frame"],
                         [True] * 6 + [False] * 4 + [True] * 6)

    def test_selected_presentation_uses_its_own_scale(self):
        if not self.caps["dts_uhd_presentation_selection"]:
            self.skipTest("requires presentation selection")
        path = self.work / "presentation-scales.dtsuhd"
        for ordinal, code, channel in ((0, 25, 2), (1, 19, 5)):
            with self.subTest(ordinal=ordinal):
                selection = ("--dts-uhd-presentation", str(ordinal), "--dts-source-index", "count")
                self.invoke("inspect", path, *selection, code=1)
                args = (*selection, "--dts-scale", "table-25")
                report = rows(self.invoke("inspect", path, *args).stdout)
                self.assertEqual([r["presentation_scale"]["codes"] for r in report if r["type"] == "frame"],
                                 [[None, None, None, code]] * 4)
                if not self.features["scene_render"]:
                    continue
                _, _, pcm = self.render(path, "5.1", *args)
                factor = 10 ** ((code - 25) / 20)
                self.assertEqual(len(pcm[channel]), 2048)
                for i, sample in enumerate(pcm[channel]):
                    self.assertAlmostEqual(sample, factor * source_pair(i, gain=1)[1 - ordinal], delta=1e-7)

    def test_source_index_scope_and_auto(self):
        option = "--dts-source-index"
        for values in [(), ("unknown",), ("count", option, "last-index"), ("auto", "--dts-native-objects")]:
            with self.subTest(values=values):
                self.invoke("inspect", self.objects, option, *values, code=2)
        self.invoke("tracks", self.objects, option, "count", code=2)
        self.invoke("decode", self.objects, "--scene", "-o", self.wav, option, "count", code=2)
        wrong = self.invoke("inspect", Path(__file__).with_name("c_api_room.ec3"), option, "auto", code=1)
        self.assertFalse(wrong.stdout)

        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 26
        self.assertIs(self.caps["dts_uhd_source_index"], supported)
        if not supported:
            # A readable, unambiguous file must still reject an unavailable override.
            for mode in ("last-index", "count"):
                self.assertFalse(self.invoke("inspect", self.objects, option, mode, code=1).stdout)
        if not self.features["dts_uhd_objects"]:
            return
        control = self.invoke("inspect", self.objects)
        self.assertEqual(self.invoke("inspect", self.objects, option, "auto").stdout, control.stdout)
        source = self.work / "index-ambiguous.dtsuhd"
        for options in ((), (option, "auto")):
            refused = self.invoke("inspect", source, *options, code=1)
            self.assertFalse(refused.stdout)
            diagnostic = json.loads(refused.stderr.splitlines()[0])
            self.assertEqual((diagnostic["status"], diagnostic["au"], diagnostic["byte"]), (-4, 0, 0))

    def test_uhd_bed_order_scope_and_strict_default(self):
        flag = "--dts-bed-order"
        for args in ((), ("unknown",), ("strict", flag, "mask"), ("strict", "--dts-native-objects"),
                     ("mask", "--presentation", "0")):
            with self.subTest(args=args):
                self.invoke("inspect", self.objects, flag, *args, code=2)
        self.invoke("tracks", self.objects, flag, "mask", code=2)
        self.invoke("decode", self.objects, flag, "mask", "--scene", "-o", self.wav, code=2)
        self.invoke("inspect", Path(__file__).with_name("c_api_room.ec3"), flag, "strict", code=1)
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 31
        self.assertIs(self.caps["dts_uhd_bed_mask_order"], supported)
        self.assertIs(self.caps["dts_uhd_rem"], supported)
        if not supported:
            self.assertFalse(self.invoke("inspect", self.objects, flag, "mask", code=1).stdout)
            return
        mono = self.work / "bed-10.dtsuhd"
        self.assertEqual(self.invoke("inspect", mono, flag, "strict").stdout, self.invoke("inspect", mono).stdout)
        # A solo point needs no ordering convention for the inactive bed.
        solo = self.invoke("inspect", self.work / "bed-mixed.dtsuhd", "--dts-object", "11")
        frames = [r for r in rows(solo.stdout) if r["type"] == "frame"]
        self.assertEqual([r["dts_active_ids"] for r in frames], [[11]] * 3)
        for frame in frames:
            self.assertNotIn("uhd_default_channel_mask", frame)
            self.assertNotIn("uhd_default_representation", frame)
        for args in ((), (flag, "strict")):
            result = self.invoke("inspect", self.work / "bed.dtsuhd", *args, code=1)
            error = json.loads(result.stderr.splitlines()[0])
            self.assertEqual((error["status"], error["au"], error["byte"]), (-4, 0, 0))
            self.assertFalse(result.stdout)

    def test_uhd_bed_speaker_identity_and_gain(self):
        if not self.caps["dts_uhd_bed_mask_order"]:
            self.skipTest("requires DTS-UHD channel beds")
        # Table 7-28 orders C ahead of L/R. For 7.1 the rears precede
        # the sides. The single-speaker bits below use Table B-5 instead.
        cases = (("bed-10", "5.1", [2], 1), ("bed-20", "2.0", [0, 1], 6),
                 ("bed", "5.1", [2, 0, 1, 4, 5, 3], 0x3f),
                 ("bed-71", "7.1.2", [2, 0, 1, 3, 8, 9, 6, 7], 0x7a7),
                 ("bed-mixed", "5.1", [2, 0, 1, 4, 5, 3], None))
        for name, target, roles, mask in cases:
            with self.subTest(bed=name):
                path = self.work / f"{name}.dtsuhd"
                args = () if len(roles) == 1 else ("--dts-bed-order", "mask")
                report = rows(self.invoke("inspect", path, *args).stdout)
                self.assertEqual(report[0].get("dts_bed_order"), "mask" if args else None)
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual([f["start_sample"] for f in frames], [0, 1024, 2048])
                wires = [769 + c for c in range(len(roles))]
                scaled = [65537 + 7 * 256 + c for c in range(len(roles))]
                for frame in frames:
                    self.assertEqual(frame["uhd_default_representation"], 7 if mask is None else 0)
                    if mask is not None:
                        self.assertEqual(frame["uhd_default_channel_mask"], mask)
                    self.assertEqual(frame["uhd_waveform_count"], len(wires))
                    self.assertEqual(frame["signal_ids"], wires + scaled)
                    elements = {e["id"]: e for e in frame["elements"]}
                    bed = elements[1793]
                    self.assertEqual((bed["kind"], bed["signals"]), (0, scaled))
                    self.assertEqual([s["role"] for s in bed["speakers"]], roles)
                    self.assertNotIn("layout_mixes", bed)
                    if mask is None:
                        self.assertEqual(elements[2817]["signals"], [769])
                if not self.features["scene_render"]:
                    continue
                _, segment, pcm = self.render(path, target, *args)
                outputs = [s["role"] for s in segment["speakers"]]
                self.assertTrue(set(roles).issubset(outputs))
                self.assertEqual([len(p) for p in pcm], [3072] * sum(map(int, target.split("."))))
                for i, samples in enumerate(zip(*pcm)):
                    inputs = xll_inputs(len(wires), i)
                    expected = {role: value * TICK_GAINS[i // 512] for role, value in zip(roles, inputs)}
                    if mask is None:
                        expected[0] += inputs[0]  # The shared point keeps unity gain.
                    error = max(abs(sample - expected.get(role, 0)) for role, sample in zip(outputs, samples))
                    self.assertLess(error, 1e-7, f"sample {i}")

    def test_uhd_missing_bed_roles_use_explicit_adaptation(self):
        if not (self.caps["dts_uhd_bed_mask_order"] and self.caps["scene_adapt_bed"]):
            self.skipTest("requires DTS-UHD bed adaptation")
        path = self.work / "bed.dtsuhd"
        args = ("--dts-bed-order", "mask")
        self.invoke("render", path, *args, "--target", "2.0", "-o", self.wav, code=1)
        _, segment, stereo = self.render(path, "2.0", *args, "--adapt-bed")
        self.assertTrue(segment["adapt_bed"])
        self.assertEqual([len(p) for p in stereo], [3072, 3072])
        for i, samples in enumerate(zip(*stereo)):
            centre, left, right, sl, sr, _ = xll_inputs(6, i)
            for sample, direct, surround in zip(samples, (left, right), (sl, sr)):
                value = direct + (centre + surround) / math.sqrt(2)
                self.assertAlmostEqual(sample, value * TICK_GAINS[i // 512], delta=1e-7)

    def test_uhd_rendering_exceptions_use_original_waveforms(self):
        if not self.caps["dts_uhd_rem"]:
            self.skipTest("requires DTS-UHD rendering exceptions")
        self.check_uhd_rendering_exceptions(smooth=False)

    def test_uhd_rendering_exception_smoothing(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 32
        self.assertIs(self.caps["dts_uhd_rem_smoothing"], supported)
        if not supported:
            self.assertFalse(self.invoke("inspect", self.work / "hoa-smooth.dtsuhd", code=1).stdout)
            return
        self.check_uhd_rendering_exceptions(smooth=True)

    def check_uhd_rendering_exceptions(self, smooth):
        repeats = 2 if smooth else 1
        coefficients = (0.9999, 0.9999, 0) * repeats if smooth else (0, 0, 0)
        suffix = "smooth" if smooth else "rem"
        for kind, plain in (("bed", "bed"), ("hoa", "hoa-matrix")):
            with self.subTest(kind=kind):
                path = self.work / f"{kind}-{suffix}.dtsuhd"
                bed = kind == "bed"
                # The PCM ramp restarts at sync. The matching routes carry
                # their last gains into the second occurrence.
                if smooth:
                    path.write_bytes(path.read_bytes() * repeats)
                targets = list(rem_targets(bed, smooth)) * repeats
                args = ("--dts-bed-order", "mask") if bed else ()
                frames = [r for r in rows(self.invoke("inspect", path, *args).stdout) if r["type"] == "frame"]
                self.assertEqual(len(frames), len(coefficients))
                for au, frame in enumerate(frames):
                    element, = frame["elements"]
                    self.assertEqual(element.get("gain_smoothing", 0), coefficients[au])
                    mixes = element["layout_mixes"]
                    self.assertEqual([(m["begin"], m["end"]) for m in mixes], [(0, 512), (512, 1024)])
                    for tick, mix in enumerate(mixes, start=2 * au):
                        self.assertEqual([s["role"] for s in mix["speakers"]], [0, 1])
                        self.assertFalse(mix["extend"] or mix["fallback"])
                        expected = {(769 + c, output): gain for output, row in enumerate(targets[tick])
                                    for c, gain in enumerate(row) if gain}
                        self.assertEqual({(t["signal_id"], t["output"]): t["gain"] for t in mix["terms"]}, expected)
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(path, "2.0", *args)
                self.assertEqual([r["elements"] for r in rendered if r["type"] == "frame"],
                                 [r["elements"] for r in frames])
                self.assertEqual([len(plane) for plane in pcm], [3072 * repeats] * 2)
                for i, stereo in enumerate(rem_pcm(6 if bed else 2, targets, coefficients)):
                    samples = (pcm[0][i], pcm[1][i])
                    self.assertLess(max(abs(a - b) for a, b in zip(samples, stereo)), 1e-7, f"sample {i}")
                # A matching exception supersedes bed adaptation. Other
                # layouts retain the standard mix, including an independent LFE.
                self.assertEqual(self.render(path, "2.0", *args, "--adapt-bed")[2], pcm)
                normal = self.render(self.work / f"{plain}.dtsuhd", "5.1", *args)[2]
                self.assertEqual(self.render(path, "5.1", *args)[2], [plane * repeats for plane in normal])

    def test_uhd_point_mixes_follow_their_own_waveforms(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 33
        self.assertIs(self.caps["dts_uhd_point_rem"], supported)
        path = self.work / "point-rem.dtsuhd"
        if not supported:
            self.assertFalse(self.invoke("inspect", path, code=1).stdout)
            return
        # Type 6 sends the same stereo matrix as the two-input HOA case.
        # Each element receives only its own column, including empty columns.
        targets = list(rem_targets(bed=False, smooth=True))
        coefficients = (0.9999, 0.9999, 0)
        frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        self.assertEqual([f["start_sample"] for f in frames], [0, 1024, 2048])
        for au, frame in enumerate(frames):
            self.assertEqual(frame["signal_ids"], [769, 770])
            elements = {e["id"]: e for e in frame["elements"]}
            self.assertEqual(set(elements), {1793, 1794})
            for channel in range(2):
                element = elements[1793 + channel]
                self.assertEqual(element["signals"], [769 + channel])
                self.assertEqual(element.get("gain_smoothing", 0), coefficients[au])
                mixes = element["layout_mixes"]
                self.assertEqual([(m["begin"], m["end"]) for m in mixes], [(0, 512), (512, 1024)])
                for tick, mix in enumerate(mixes, 2 * au):
                    expected = [{"signal_id": 769 + channel, "output": output, "gain": row[channel]}
                                for output, row in enumerate(targets[tick]) if row[channel]]
                    self.assertEqual(mix["terms"], expected)
        if not self.features["scene_render"]:
            return
        rendered, _, stereo = self.render(path, "2.0")
        self.assertEqual([r["elements"] for r in rendered if r["type"] == "frame"],
                         [r["elements"] for r in frames])
        _, _, surround = self.render(path, "5.1")
        self.assertEqual([len(p) for p in stereo + surround], [3072] * 8)
        # On a nonmatching layout the two points retain FL and FR.
        direct = [((gain, 0), (0, gain)) for gain in TICK_GAINS]
        for planes, matrix in ((stereo, targets), (surround, direct)):
            for i, (left, right) in enumerate(rem_pcm(2, matrix, coefficients)):
                self.assertAlmostEqual(planes[0][i], left, delta=1e-7)
                self.assertAlmostEqual(planes[1][i], right, delta=1e-7)
            for plane in planes[2:]:
                self.assertLess(max(map(abs, plane)), 1e-7)

    def test_uhd_multipoint_routes_the_shared_signal_once(self):
        if not self.caps["dts_uhd_point_rem"]:
            self.skipTest("requires UHD point rendering exceptions")
        # All five points share one waveform. At tick 3 only 5.0 has an
        # exception, so the three active points play at FL, FR, FL in stereo.
        normal = (GAIN, -GAIN)
        full = (1, 1, 1, 0, 1, 1)
        sparse = (1, 1, 0, 0, 1, 0)
        stereo = (normal, normal[::-1], normal[::-1], (2, 1), normal, normal)
        surround = (full, sparse, sparse, (0, 0, -1, 0, 0, 0), full, full)
        for name, decay in (("multipoint-rem", 0), ("multipoint-rem-smooth", 0.9999)):
            path = self.work / f"{name}.dtsuhd"
            frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
            self.assertEqual(len(frames), 3)
            for au, frame in enumerate(frames):
                self.assertEqual(frame["signal_ids"], [769])
                elements = {e["id"]: e for e in frame["elements"]}
                for slot in range(5):
                    point = elements[1793 + slot]
                    self.assertEqual(point["signals"], [769])
                    self.assertEqual(point.get("gain_smoothing", 0), decay)
                    mixes = point["layout_mixes"]
                    self.assertEqual(len(mixes), 2)
                    for tick, mix in enumerate(mixes, 2 * au):
                        roles = [2, 0, 1, 4, 5] if tick == 3 else [0, 1]
                        self.assertEqual([s["role"] for s in mix["speakers"]], roles)
                        gains = (-1,) if tick == 3 else stereo[tick]
                        terms = [{"signal_id": 769, "output": ch, "gain": gain * TICK_GAINS[tick]}
                                 for ch, gain in enumerate(gains)] if slot == 0 else []
                        self.assertEqual(mix["terms"], terms)
            if not self.features["scene_render"]:
                continue
            for layout, routing in (("2.0", stereo), ("5.1", surround)):
                with self.subTest(layout=layout, decay=decay):
                    _, _, pcm = self.render(path, layout)
                    self.assertEqual([len(p) for p in pcm], [3072] * len(routing[0]))
                    # Identical coefficients let us sum the per-point targets
                    # before solving the continuous response over each step.
                    targets = [[(weight * gain,) for weight in row] for row, gain in zip(routing, TICK_GAINS)]
                    for i, expected in enumerate(rem_pcm(1, targets, (decay,) * 3)):
                        error = max(abs(p[i] - v) for p, v in zip(pcm, expected))
                        self.assertLess(error, 1e-7, f"sample {i}")

    def test_uhd_snap_excludes_centre_from_panning_and_matrix(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 34
        self.assertIs(self.caps["dts_uhd_point_controls"], supported)
        if not supported:
            self.assertFalse(self.invoke("inspect", self.work / "enhanced-snap.dtsuhd", code=1).stdout)
            return
        # The nearest eligible speaker switches from FL to FR at sample 1536.
        snap = [(1, 0)] * 3 + [(0, 1)] * 3
        multi = [(1, 1, 0, 0, int(t == 3), int(t != 3)) for t in range(6)]
        for name, routing in (("snap", snap), ("multi", multi), ("rem", [(-GAIN, 0)] * 6)):
            path = self.work / f"enhanced-{name}.dtsuhd"
            frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
            self.assertEqual([f["start_sample"] for f in frames], [0, 1024, 2048])
            for frame in frames:
                self.assertEqual(len(frame["elements"]), 3 if name == "multi" else 1)
                for point in frame["elements"]:
                    self.assertEqual(point["signals"], [769])
                    self.assertEqual(point["point_controls"], dict(
                        snap_angle=72, arc_cap=False, spreads=[],
                        excluded=[dict(role=2, name="centre", custom_id=0, polar=[0, 0, 1])]))
                if name == "rem":
                    # Keep both sends in the scene. The C send must be silent
                    # on rendering, while stereo falls back to snapping.
                    for mix in frame["elements"][0]["layout_mixes"]:
                        self.assertEqual({t["output"]: t["gain"] for t in mix["terms"]}, {0: GAIN, 1: -GAIN})
            if not self.features["scene_render"]:
                continue
            with self.subTest(stream=name):
                _, _, planes = self.render(path, "5.1")
                self.assertEqual([len(p) for p in planes], [3072] * 6)
                stereo = self.render(path, "2.0")[2] if name == "rem" else ()
                for i in range(3072):
                    sample, = xll_inputs(1, i)
                    for channel, gain in enumerate(routing[i // 512]):
                        self.assertAlmostEqual(planes[channel][i], gain * sample, delta=1e-7)
                    for channel, plane in enumerate(stereo):
                        self.assertAlmostEqual(plane[i], snap[i // 512][channel] * sample, delta=1e-7)
                for plane in planes[len(routing[0]):]:
                    self.assertLess(max(map(abs, plane)), 1e-7)

    def test_uhd_point_spread_intervals_and_output_energy(self):
        if not self.caps["dts_uhd_point_controls"]:
            self.skipTest("requires UHD point controls")
        pairs = [(0, 0), (18, 24), (18, 24), (90, 60), (360, 180), (0, 0)]
        for name in ("width", "arc"):
            path = self.work / f"enhanced-{name}.dtsuhd"
            frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
            self.assertEqual(len(frames), 3)
            for au, frame in enumerate(frames):
                point, = frame["elements"]
                steps = pairs[2 * au:2 * au + 2]
                spreads = [dict(begin=t * 512, end=(t + 1) * 512, first=a, second=b)
                           for t, (a, b) in enumerate(steps) if a or b]
                self.assertEqual(point["point_controls"], dict(
                    snap_angle=0, arc_cap=name == "arc", excluded=[], spreads=spreads))
            if not self.features["scene_render"]:
                continue
            _, _, planes = self.render(path, "5.1.2")
            self.assertEqual([len(p) for p in planes], [3072] * 8)
            for i in range(3072):
                sample, = xll_inputs(1, i)
                gains = [p[i] / sample for p in planes]
                self.assertAlmostEqual(sum(g * g for g in gains), 1, delta=1e-5)
                self.assertEqual(gains[3], 0)
                if pairs[i // 512] == (0, 0):
                    self.assertAlmostEqual(gains[2], 1, delta=1e-6)
                else:
                    for left in (0, 4, 6):
                        self.assertAlmostEqual(gains[left], gains[left + 1], delta=1e-5)
                    # The 90° arc distributes power over off-centre caps,
                    # whereas the 90° × 60° extent still favours the centre.
                    if i // 512 == 3:
                        self.assertEqual(gains[0] > gains[2], name == "arc")
                    if i // 512 == 4:
                        self.assertGreater(min(gains[:3] + gains[4:]), 0.01)

    def geometry_gains(self, path):
        # Each point holds for 512 samples. Recover its speaker gains from
        # the first sample and check the whole bipolar ramp against them.
        _, _, pcm = self.render(path, "5.1.2-top-front")
        self.assertEqual([len(p) for p in pcm], [4096] * 8)
        self.assertFalse(any(pcm[3]))
        gains = []
        for start in range(0, 4096, 512):
            sample, = xll_inputs(1, start)
            row = [p[start] / sample for p in pcm]
            gains.append(row)
            for i in range(start, start + 512):
                wave, = xll_inputs(1, i)
                self.assertLess(max(abs(p[i] - wave * g) for p, g in zip(pcm, row)), 1e-7, f"sample {i}")
        return gains

    def test_uhd_static_metadata_and_unmodified_pcm(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 37
        self.assertIs(self.caps["dts_uhd_static_metadata"], supported)
        if not self.features["dts_uhd_objects"]:
            return
        plain = next(r for r in rows(self.invoke("inspect", self.objects).stdout) if r["type"] == "frame")
        if not supported:
            self.assertNotIn("uhd_static_metadata", plain)
            return
        self.assertEqual(plain["uhd_static_metadata"], [])
        path = self.work / "static.dtsuhd"
        report = rows(self.invoke("inspect", path).stdout)
        frames = [r["uhd_static_metadata"] for r in report if r["type"] == "frame"]
        self.assertEqual(frames, [static_metadata(i) for i in range(7)])
        omitted = rows(self.invoke("inspect", path, "--dts-object", "0").stdout)
        self.assertEqual([r["uhd_static_metadata"] for r in omitted if r["type"] == "frame"], [[]] * 7)
        movie = self.work / "static.mp4"
        for fragmented in (False, True):
            data, _ = mp4(pcm_track(), track(path, waveforms=1), fragmented=fragmented, fragment_size=4)
            movie.write_bytes(data)
            tracks = rows(self.invoke("tracks", movie).stdout)
            self.assertTrue(tracks[1]["codec_supported"])
            selected = rows(self.invoke("inspect", movie, "--stream", "1").stdout)
            self.assertEqual([r["uhd_static_metadata"] for r in selected if r["type"] == "frame"], frames)
        if self.features["scene_render"]:
            _, _, pcm = self.render(path, "5.1")
            self.assertEqual([len(p) for p in pcm], [7168] * 6)
            for channel, plane in enumerate(pcm):
                if channel == 2:
                    self.assertLess(max(abs(x - xll_inputs(1, i)[0]) for i, x in enumerate(plane)), 1e-7)
                else:
                    self.assertLess(max(map(abs, plane)), 1e-7)

    def test_uhd_point_panner_scope_and_abi(self):
        self.invoke("render", self.objects, "--target", "5.1", "-o", self.wav, "--dts-panner", "unknown", code=2)
        layouts = ("2.0", "5.1", "5.1.2", "5.1.2-top-front", "5.1.4", "7.1", "7.1.2",
                   "7.1.4", "7.1.6", "9.1.4", "9.1.6", "binaural")
        uhd_render = self.features["dts_uhd_objects"] and self.features["scene_render"]
        for name, minor, targets in (("psr-5.1", 54, ("5.1",)), ("psr-auto", 55, ("7.1", "5.1.4", "7.1.4"))):
            option = ("--dts-panner", name)
            output = ("--target", targets[0], "-o", self.wav)
            self.invoke("inspect", self.objects, *option, code=2)
            self.invoke("decode", self.objects, "--scene", "-o", self.wav, *option, code=2)
            self.invoke("render", self.objects, *output, "--dts-native-objects", *option, code=2)
            self.invoke("render", Path(__file__).with_name("c_api_room.ec3"), *output, *option, code=2)
            for layout in layouts:
                if layout not in targets:
                    self.invoke("render", self.objects, "--target", layout, "-o", self.wav, *option, code=2)
            if not uhd_render or self.caps["abi_minor"] < minor:
                refused = self.invoke("render", self.objects, *output, *option, code=1)
                if self.features["dts_uhd_objects"] and self.caps["abi_minor"] < minor:
                    self.assertIn(f"ABI 1.{minor}", refused.stderr)
        self.assertFalse(self.wav.exists() or self.sidecar.exists())

    def test_uhd_point_panner_is_opt_in_and_leaves_beds_and_hoa_unchanged(self):
        if not (self.caps["psr_5_1"] and self.features["dts_uhd_objects"]):
            self.skipTest("requires PSR 5.1 rendering and DTS-UHD")
        subprocess.run([fixture, self.work, "--psr"], check=True)
        option = ("--dts-panner", "psr-5.1")
        source = self.work / "psr-virtual.dtsuhd"
        default, _, ear = self.render(source, "5.1", "--dts-object", "7")
        report, _, psr = self.render(source, "5.1", "--dts-object", "7", *option)
        self.assertFalse(any("dts_panner" in row for row in default))
        self.assertEqual(report, [dict(default[0], dts_panner="psr-5.1"), *default[1:]])
        # The upper front-left virtual speaker folds to L alone in PSR.
        self.assertGreater(ear[4][0], .05)
        self.assertAlmostEqual(psr[0][0], 9000 / 32768, delta=1e-7)
        self.assertLess(max(abs(plane[0]) for plane in psr[1:]), 1e-7)
        for target in ("5.1", "7.1", "5.1.4", "7.1.4"):
            if target != "5.1" and not self.caps["psr_auto"]:
                continue
            panner = "psr-5.1" if target == "5.1" else "psr-auto"
            for name, args in (("bed", ("--dts-bed-order", "mask", "--adapt-bed")), ("hoa", ())):
                path = self.work / f"{name}.dtsuhd"
                _, _, reference = self.render(path, target, *args)
                _, _, actual = self.render(path, target, *args, "--dts-panner", panner)
                self.assertEqual(actual, reference)

    def test_uhd_psr_extent_across_predicted_frames(self):
        if not (self.caps["psr_5_1"] and self.features["dts_uhd_objects"]):
            self.skipTest("requires PSR 5.1 rendering and DTS-UHD")
        # A change at sample 512 is inherited at the next AU (sample 1024).
        # The third period ends at the first new position in that AU.
        held = {"enhanced-width": (0, 0, 1, 1, 18, 24, False),
                "enhanced-arc": (0, 0, 1, 1, 18, 24, True),
                "geometry-radial": (-30, 0, .5, .5, 0, 0, False)}
        for target, panner in (("5.1", "psr-5.1"), ("7.1.4", "psr-auto")):
            if panner == "psr-auto" and not self.caps["psr_auto"]:
                continue
            pan = point_panner(LAYOUTS[target])
            for name, point in held.items():
                path = self.work / f"{name}.dtsuhd"
                if self.caps.get("psr_extent", False):
                    _, _, pcm = self.render(path, target, "--dts-panner", panner)
                    expected = extent_gains(pan, *point)
                    for i in range(512, 1536):
                        sample, = xll_inputs(1, i)
                        error = max(abs(p[i] - sample * g) for p, g in zip(pcm, expected))
                        self.assertLess(error, 1e-7, f"{name} {target} sample {i}")
                    continue
                # Older PSR libraries refuse these points and preserve
                # the default render and its metadata on disk.
                self.render(path, target)
                previous = self.wav.read_bytes(), self.sidecar.read_bytes()
                refused = self.invoke("render", path, "--target", target, "--dts-panner", panner,
                                      "--overwrite", "-o", self.wav, code=1)
                self.assertEqual(json.loads(refused.stderr.splitlines()[0])["status"], -4)
                self.assertEqual((self.wav.read_bytes(), self.sidecar.read_bytes()), previous)

    def test_uhd_playback_options_and_abi(self):
        uhd = self.caps["abi_minor"] >= 38 and self.features["dts_uhd_objects"]
        self.assertIs(self.caps["dts_uhd_playback"], uhd and self.features["scene_render"])
        self.assertIs(self.caps["dts_uhd_playback_binaural"], uhd and self.features["scene_binaural"])
        path = self.work / "playback.dtsuhd"
        args = ("render", path, "--target", "5.1", "-o", self.wav)
        for value in ("-40.1", "0.01", "nan", "-inf"):
            self.invoke(*args, "--dts-target-loudness", value, code=2)
        for mode in ("off", "loud", "1"):
            self.invoke(*args, "--dts-drc", mode, code=2)
        for option in (("--dts-target-loudness", "-27"), ("--dts-drc", "low")):
            self.invoke("inspect", path, *option, code=2)
            self.invoke("decode", path, "--scene", "-o", self.wav, *option, code=2)
            self.invoke(*args, "--dts-native-xll", *option, code=2)
            self.invoke(*args, "--dts-object", "7", *option, code=2)
            if not self.caps["dts_uhd_playback"]:
                refused = self.invoke(*args, *option, code=1)
                if self.features["dts_uhd_objects"] and self.caps["abi_minor"] < 38:
                    self.assertIn("ABI 1.38", refused.stderr)
        self.assertFalse(self.wav.exists() or self.sidecar.exists())

    def test_uhd_playback_measurement_and_curve_availability(self):
        if not self.caps["dts_uhd_playback"]:
            self.skipTest("requires DTS-UHD playback levels")
        path = self.work / "static.dtsuhd"
        default, _, original = self.render(path, "5.1")
        self.assertFalse(any("dts_playback" in row for row in default))
        # The first packet already supplies the programme measurement.
        # The next sync reuses its profile. AU 4 starts a new packet set.
        for mode, states in (
                ("off", ["disabled"] * 7),
                ("medium", ["pending", "preset", "preset", "preset", "pending", "none", "none"]),
                ("high", ["pending", "default", "default", "default", "pending", "default", "default"])):
            options = () if mode == "off" else ("--dts-drc", mode)
            report, _, pcm = self.render(path, "5.1", "--dts-target-loudness", "-27.5", *options)
            self.assertEqual(report[0]["dts_playback"],
                             dict(profile="ooa_dts_uhd_v1", target_loudness=-27.5, drc=mode))
            frames = [r["dts_playback"] for r in report if r["type"] == "frame"]
            self.assertEqual(len(frames), len(states))
            for i, (p, state) in enumerate(zip(frames, states)):
                measured = -24 if i < 4 else -23
                gain = -27.5 - measured
                self.assertEqual(p, dict(presentation_index=0, measured_loudness=measured, normalization_db=gain,
                                         drc=mode, drc_status=state, drc_min_db=0, drc_max_db=0,
                                         curve_index={"preset": 5, "none": 0}.get(state), custom_smoothing=None))
                scale = 10 ** (gain / 20)
                self.assertLess(max(abs(pcm[2][j] - original[2][j] * scale)
                                    for j in range(i * 1024, (i + 1) * 1024)), 1e-7)
        # Object loudness is not a measurement of the complete presentation.
        path = self.work / "interaction.dtsuhd"
        _, _, plain = self.render(path, "5.1", "--dts-adjust", "7,-3")
        report, _, pcm = self.render(path, "5.1", "--dts-adjust", "7,-3", "--dts-target-loudness", "-40",
                                     "--dts-drc", "low")
        self.assertEqual(plain, pcm)
        for row in report:
            if row["type"] == "frame":
                p = row["dts_playback"]
                self.assertEqual((p["measured_loudness"], p["normalization_db"], p["drc_status"]), (None, 0, "missing"))

    def test_uhd_pbr_drc_starts_at_first_waveform(self):
        if not (self.caps["dts_uhd_pbr"] and self.caps["dts_uhd_playback"]):
            self.skipTest("requires DTS-UHD PBR and playback levels")
        options = ("--dts-target-loudness", "-27", "--dts-drc", "low")
        plain, _, reference = self.render(self.work / "playback.dtsuhd", "5.1", *options)
        rows, _, delayed = self.render(self.work / "playback-pbr.dtsuhd", "5.1", *options)
        wait, first = (r["dts_playback"] for r in rows if r["type"] == "frame")
        self.assertEqual((wait["drc_status"], wait["measured_loudness"]), ("pending", -24))
        self.assertEqual((wait["normalization_db"], wait["drc_min_db"], wait["drc_max_db"]), (0, 0, 0))
        self.assertEqual(first, next(r["dts_playback"] for r in plain if r["type"] == "frame"))
        self.assertTrue(any(reference[2][:1024]))
        for plane, expected in zip(delayed, reference):
            self.assertFalse(any(plane[:1024]))
            self.assertEqual(plane[1024:], expected[:1024])

    def test_uhd_playback_drc_gain_matches_pcm(self):
        if not self.caps["dts_uhd_playback"]:
            self.skipTest("requires DTS-UHD playback levels")
        for custom, name in ((True, "playback"), (False, "playback-instant")):
            path = self.work / (name + ".dtsuhd")
            report, _, pcm = self.render(path, "5.1", "--dts-drc", "low")
            self.assertEqual(report[0]["dts_playback"],
                             dict(profile="ooa_dts_uhd_v1", target_loudness=None, drc="low"))
            frames = [r["dts_playback"] for r in report if r["type"] == "frame"]
            self.assertEqual((len(frames), len(pcm[2])), (8, 8192))
            # Normalization changes the final multiplier, not the DRC detector input.
            combined, _, normalized = self.render(path, "5.1", "--dts-drc", "low", "--dts-target-loudness", "-27")
            levels = [r["dts_playback"] for r in combined if r["type"] == "frame"]
            self.assertEqual(len(levels), len(frames))
            for au, p in enumerate(frames):
                self.assertEqual((p["presentation_index"], p["drc"], p["drc_status"], p["curve_index"],
                                  p["custom_smoothing"]), (0, "low", "applied", 15, custom))
                self.assertEqual((p["measured_loudness"], p["normalization_db"]), (-24 if au < 4 else -32, 0))
                # The source has unit gain at C and a nonzero sample at every index.
                gains = [20 * math.log10(pcm[2][i] / xll_inputs(1, i)[0]) for i in range(au * 1024, (au + 1) * 1024)]
                self.assertAlmostEqual(p["drc_min_db"], min(gains), delta=2e-6)
                self.assertAlmostEqual(p["drc_max_db"], max(gains), delta=2e-6)
                delta = -27 - p["measured_loudness"]
                self.assertEqual(levels[au], dict(p, normalization_db=delta))
                scale = 10 ** (delta / 20)
                self.assertLess(max(abs(normalized[2][i] - pcm[2][i] * scale)
                                    for i in range(au * 1024, (au + 1) * 1024)), 1e-7)
            self.assertLess(frames[-1]["drc_min_db"], -1)

    def test_uhd_adjustment_syntax_and_profile(self):
        path = self.work / "interaction.dtsuhd"
        for value in ("7", "7,", "7,0,1", "7,0,1,2,3", "7,0,1,2x", "7.5,0", "224,1", "7,nan", "7,1e999",
                      "7,-200.1", "7,12.1", "7,1,-181,0", "7,1,0,181"):
            with self.subTest(value=value):
                self.invoke("inspect", path, "--dts-adjust", value, code=2)
        self.invoke("inspect", path, "--dts-adjust", "7,1", "--dts-adjust", "07,2", code=2)
        self.invoke("inspect", path, "--dts-adjust", "7,1", "--dts-native-xll", code=2)
        self.invoke("decode", path, "--base", "--dts-adjust", "7,1", "-o", self.wav, code=2)

    def test_uhd_adjustment_uses_authored_limits_and_keeps_selection(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 36
        self.assertIs(self.caps["dts_uhd_object_metadata"], supported)
        self.assertIs(self.caps["dts_uhd_adjustments"], supported)
        path = self.work / "interaction.dtsuhd"
        if not supported:
            refused = self.invoke("inspect", path, "--dts-adjust", "7,1", code=1)
            self.assertFalse(refused.stdout)
            if self.features["dts_uhd_objects"]:
                self.assertIn("ABI 1.36", refused.stderr)
            return
        options = ("--dts-adjust", "7,0,+45,-30", "--dts-adjust", "223,-2.5")
        report = rows(self.invoke("inspect", path, *options).stdout)
        self.assertNotIn("dts_object_ids", report[0])
        self.assertEqual(report[0]["dts_adjustments"], [
            dict(object_id=7, gain_db=0, azimuth_delta=45, elevation_delta=-30),
            dict(object_id=223, gain_db=-2.5, azimuth_delta=0, elevation_delta=0)])
        frames = [r for r in report if r["type"] == "frame"]
        self.assertEqual(len(frames), 3)
        for row in frames:
            self.assertEqual(row["dts_active_ids"], [7])
            self.assertEqual(row["uhd_objects"], [dict(
                object_id=7, presentation_index=0, object_type=6, importance=5,
                loudness=dict(code=0, integrated_loudness=-61, match_replaced=True, match_similar=False),
                interaction=dict(limits_present=True, max_boost_db=12, max_attenuation_db=200,
                                 max_azimuth_delta=45, max_elevation_delta=30))])
            self.assertEqual(len(row["updates"]), 2)
            for step in row["updates"]:
                self.check_point(step, -45, -30)  # Positive CLI azimuth is left, scene x is right.
        inactive = rows(self.invoke("inspect", path, "--dts-object", "0", *options).stdout)
        for row in inactive:
            if row["type"] == "frame":
                self.assertEqual(row["dts_active_ids"], [])
                self.assertEqual(row["elements"], [])
        fixed = self.work / "loudness.dtsuhd"
        for source, value, reason in ((path, "7,0,-45.1,0", "dts_uhd_adjustment_out_of_range"),
                                      (path, "7,0,0,30.1", "dts_uhd_adjustment_out_of_range"),
                                      (fixed, "7,1", "dts_uhd_adjustment_not_interactive")):
            rejected = self.invoke("inspect", source, "--dts-adjust", value, code=1)
            error = json.loads(rejected.stderr.splitlines()[0])
            self.assertEqual((error["status"], error["au"], error["message"]), (-2, 0, reason))
        if not self.features["scene_render"]:
            return
        self.invoke("render", path, "--target", "5.1", "--dts-adjust", "7,0,0,31", "-o", self.wav, code=1)
        self.assertFalse(self.wav.exists() or self.sidecar.exists())
        for value, db, dest in (("7,+12,+30,0", 12, 0), ("7,-3.5", -3.5, 2), ("7,-200", -200, None)):
            with self.subTest(value=value):
                rendered, _, pcm = self.render(path, "5.1", "--dts-uhd-presentation", "0", "--dts-adjust", value)
                self.assertEqual(rendered[0]["dts_adjustments"][0]["gain_db"], db)
                self.assertEqual([len(p) for p in pcm], [3072] * 6)
                for channel, plane in enumerate(pcm):
                    if channel == dest:
                        gain = 10 ** (db / 20)
                        self.assertLess(max(abs(x - gain * xll_inputs(1, i)[0]) for i, x in enumerate(plane)), 1e-7)
                    else:
                        self.assertLessEqual(max(map(abs, plane)), 0 if dest is None else 1e-7)

    def test_uhd_screen_projection_preserves_authored_directions(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 35
        self.assertIs(self.caps["dts_uhd_point_geometry"], supported)
        path = self.work / "geometry-screen.dtsuhd"
        if not supported:
            self.assertFalse(self.invoke("inspect", path, code=1).stdout)
            return
        frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        self.assertEqual(len(frames), 4)
        directions = [(-30, 0), (30, 0), (30, 0), (60, 0), (0, 30), (0, 12), (-120, 0), (0, 0)]
        for au, frame in enumerate(frames):
            point, = frame["elements"]
            self.assertEqual(point["point_geometry"], dict(screen=dict(width_azimuth=80, aspect_ratio=1.78), radii=[]))
            self.assertEqual(len(frame["updates"]), 2)
            for t, step in enumerate(frame["updates"], 2 * au):
                self.check_point(step, *directions[t])
        if not self.features["scene_render"]:
            return
        # Reconstruct the panned direction from the physical speaker vectors.
        # The authored and playback screens subtend 80° and 58° respectively.
        speakers = [(-30, 0), (30, 0), (0, 0), (0, 0), (-110, 0), (110, 0), (-30, 30), (30, 30)]
        source_top, target_top = (math.atan(math.tan(math.radians(a)) / 1.78) for a in (40, 29))
        for gains, (az, el) in zip(self.geometry_gains(path), directions):
            x = y = z = 0
            for gain, (a, b) in zip(gains, speakers):
                a, b = math.radians(a), math.radians(b)
                x += gain * math.sin(a) * math.cos(b)
                y += gain * math.cos(a) * math.cos(b)
                z += gain * math.sin(b)
            if abs(az) <= 40 and abs(math.radians(el)) <= source_top:
                az *= 29 / 40
                el *= target_top / source_top
            self.assertAlmostEqual(math.hypot(*gains), 1, delta=1e-6)
            self.assertAlmostEqual(math.degrees(math.atan2(x, y)), az, delta=1e-5)
            self.assertAlmostEqual(math.degrees(math.atan2(z, math.hypot(x, y))), el, delta=1e-5)

    def test_uhd_playback_screen(self):
        source = self.work / "geometry-screen.dtsuhd"
        flag = "--dts-screen"
        command = ("render", source, "--target", "5.1", "-o", self.wav, flag)
        self.invoke("inspect", source, flag, "none", code=2)
        for args in (("nan,1.78",), ("0,1",), ("60,0",), ("60,1,5",), ("60,1,0,0,0",),
                     ("60:1",), ("180.1,2",), ("60,2,0,91",), ("none", "--dts-native-xll")):
            with self.subTest(args=args):
                self.invoke(*command, *args, code=2)
                self.assertFalse(self.wav.exists() or self.sidecar.exists())
        if not self.caps["dts_uhd_point_geometry"]:
            self.invoke(*command, "none", code=1)
            return
        if not self.features["scene_render"]:
            return

        def render(value):
            report, _, pcm = self.render(source, "5.1.2-top-front", flag, value)
            return report[0]["dts_screen"], pcm

        disabled, direct = render("none")
        self.assertIsNone(disabled)
        settings, same = render("80,1.78")
        self.assertEqual(settings, dict(width_azimuth=80, aspect_ratio=1.78, azimuth=0, elevation=0))
        for a, b in zip(direct, same):
            self.assertLess(max(abs(x - y) for x, y in zip(a, b)), 1e-7)
        # An off-centre display moves the authored centre to the left
        # speaker. Positions outside the reference display stay in place.
        settings, left = render("40,2.39,30,0")
        self.assertEqual(settings, dict(width_azimuth=40, aspect_ratio=2.39, azimuth=30, elevation=0))
        self.assertGreater(max(map(abs, direct[2][-512:])), .1)
        self.assertEqual(left[0][-512:], direct[2][-512:])
        for a, b in zip(direct, left):
            self.assertEqual(a[3*512:5*512], b[3*512:5*512])
        _, _, radial = self.render(self.work / "geometry-radial.dtsuhd", "5.1")
        _, _, other = self.render(self.work / "geometry-radial.dtsuhd", "5.1", flag, "100,1.85")
        self.assertEqual(radial, other)

    def test_uhd_radius_distance_and_endpoint_power(self):
        path = self.work / "geometry-radial.dtsuhd"
        if not self.caps["dts_uhd_point_geometry"]:
            self.assertFalse(self.invoke("inspect", path, code=1).stdout)
            return
        radii = [(0, 0), (.5, .5), (.5, .5), (1, 1), (2, 2), (.5, 2), (5, 1), (1, 1)]
        frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        self.assertEqual(len(frames), 4)
        for au, frame in enumerate(frames):
            point, = frame["elements"]
            intervals = [dict(begin=t * 512, end=(t + 1) * 512, radius=r, radius_aux=s)
                         for t, (r, s) in enumerate(radii[2 * au:2 * au + 2]) if (r, s) != (1, 1)]
            self.assertEqual(point["point_geometry"], dict(screen=None, radii=intervals))
            for step in frame["updates"]:
                self.check_point(step, -30, 0)
        if not self.features["scene_render"]:
            return
        gains = self.geometry_gains(path)
        for row, (r, s) in zip(gains, radii):
            power = (max(1, r) ** -2 + max(1, s) ** -2) / 2
            self.assertAlmostEqual(math.hypot(*row) ** 2, power, delta=1e-6)
        self.assertGreater(min(gains[0][:3] + gains[0][4:]), 0)
        self.assertLess(gains[1][0], 1)
        for tick, level in ((3, 1), (4, .5), (7, 1)):
            self.assertAlmostEqual(gains[tick][0], level, delta=1e-6)
        for near, inherited, far, mixed in zip(gains[1], gains[2], gains[4], gains[5]):
            self.assertAlmostEqual(near, inherited, delta=1e-6)
            self.assertAlmostEqual(mixed ** 2, (near ** 2 + far ** 2) / 2, delta=1e-6)
        self.assertGreater(gains[6][2], 0)  # The final radial span also has angular extent.

    def test_hoa_signal_identities_and_speaker_mix(self):
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 30
        self.assertIs(self.caps["dts_uhd_hoa"], supported)
        if not supported:
            self.assertFalse(self.invoke("inspect", self.work / "hoa.dtsuhd", code=1).stdout)
            return
        for name, acns in HOA_INPUTS.items():
            with self.subTest(adapter=name):
                path = self.work / f"{name}.dtsuhd"
                inspected = rows(self.invoke("inspect", path).stdout)
                frames = [f for f in inspected if f["type"] == "frame"]
                self.assertEqual([f["start_sample"] for f in frames], [0, 1024, 2048])
                count = 4 if len(acns) <= 4 else 9
                raw = [769 + c for c in range(len(acns))]
                adapted = [65537 + 256 * 7 + k for k in range(count)]
                components = []
                for k, signal in enumerate(adapted):
                    n = math.isqrt(k)
                    components.append({"signal_id": signal, "acn": k, "order": n, "degree": k - n * (n + 1)})
                for frame in frames:
                    self.assertEqual(frame["uhd_default_representation"], 4)
                    self.assertEqual(frame["uhd_waveform_count"], len(raw))
                    self.assertEqual(frame["signal_ids"], raw + adapted)
                    self.assertEqual((frame["dts_available_ids"], frame["dts_active_ids"]), ([7, 11], [7]))
                    element, = frame["elements"]
                    self.assertEqual((element["kind"], element["id"], element["signals"]), (6, 1793, adapted))
                    self.assertEqual(element["hoa_normalization"], "sn3d")
                    self.assertEqual(element["hoa_components"], components)
                    self.assertFalse(frame["updates"])
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(path, "5.1")
                self.assertEqual([r["elements"] for r in rendered if r["type"] == "frame"],
                                 [r["elements"] for r in frames])
                self.assertEqual([len(p) for p in pcm], [3072] * 6)
                reference = [ambix_sample(name, i) for i in range(3072)]
                for plane, weights in zip(pcm, hoa_surround_matrix(count)):
                    expected = (sum(v * w for v, w in zip(s, weights)) for s in reference)
                    self.assertLess(max(abs(a - e) for a, e in zip(plane, expected)), 2e-7)
                if not (self.features["oamd_render"] or self.features["truehd_render"]):
                    continue
                # Horizontal playback cannot resolve ACNs 2, 5 and 7.
                # Also check the Python EAR 5.1.4 top-front-left projection.
                height = ((0.149546415, 0.143526594, 0.2939597347, 0.1461870486) if count == 4 else
                          (0.1349075616, 0.129477011, 0.2651844981, 0.131877038, 0.1218772086,
                           0.194913649, 0.1548803518, 0.1894873223, 0.02099237918))
                _, _, wide = self.render(path, "5.1.4")
                expected = (sum(v * w for v, w in zip(s, height)) for s in reference)
                self.assertLess(max(abs(a - e) for a, e in zip(wide[6], expected)), 2e-7)

    def test_hoa_and_point_share_the_original_waveform(self):
        if not self.caps["dts_uhd_hoa"]:
            self.skipTest("requires DTS-UHD AmbiX")
        path = self.work / "hoa-mixed.dtsuhd"
        frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        for frame in frames:
            self.assertEqual((frame["uhd_default_representation"], frame["dts_active_ids"]), (7, [7, 11]))
            elements = {e["id"]: e for e in frame["elements"]}
            self.assertEqual(elements[2817]["signals"], [769])
            self.assertNotIn("hoa_components", elements[2817])
            self.assertNotIn("hoa_normalization", elements[2817])
        if not self.features["scene_render"]:
            return
        _, _, mix = self.render(path, "5.1")
        _, _, field = self.render(path, "5.1", "--dts-object", "7")
        report, _, point = self.render(path, "5.1", "--dts-object", "11")
        for frame in (r for r in report if r["type"] == "frame"):
            self.assertNotIn("uhd_default_representation", frame)
            self.assertEqual(frame["signal_ids"], [769, 770, 771, 772])
        # The shared FL sample keeps its original level through all six
        # gain steps of the soundfield, including the second predictive AU.
        for i in range(3072):
            wave = (1000 + i) * (-1 if i & 1 else 1) / 32768
            self.assertAlmostEqual(point[0][i], wave, delta=1e-7)
            self.assertAlmostEqual(mix[0][i], field[0][i] + wave, delta=1e-7)
        self.assertEqual(mix[1:], field[1:])

    def test_new_point_option_scope_and_strict_default(self):
        option = "--dts-new-points"
        for args in [(), ("auto",), ("strict", "--dts-native-objects"),
                     ("object-defaults", option, "point-start"), ("point-start", "--programme", "0")]:
            with self.subTest(args=args):
                self.invoke("inspect", self.objects, option, *args, code=2)
        self.invoke("tracks", self.objects, option, "strict", code=2)
        self.invoke("decode", self.objects, "--scene", "-o", self.wav, option, "point-start", code=2)
        self.invoke("inspect", Path(__file__).with_name("c_api_room.ec3"), option, "strict", code=1)
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 29
        self.assertIs(self.caps["dts_uhd_new_points"], supported)
        if not supported:
            for mode in ("object-defaults", "point-start"):
                self.assertFalse(self.invoke("inspect", self.objects, option, mode, code=1).stdout)
        if not self.features["dts_uhd_objects"]:
            return
        self.assertEqual(self.invoke("inspect", self.objects, option, "strict").stdout,
                         self.invoke("inspect", self.objects).stdout)
        for name in ("new-points-defaults.dtsuhd", "new-points-start.dtsuhd"):
            for args in ((), (option, "strict")):
                with self.subTest(name=name, args=args):
                    refused = self.invoke("inspect", self.work / name, *args, code=1)
                    error = json.loads(refused.stderr.splitlines()[0])
                    self.assertFalse(refused.stdout)
                    self.assertEqual((error["message"], error["au"], error["sample"]),
                                     ("unsupported_dts_uhd_source_count_change", 0, 0))

    def test_new_point_positions_and_smoothed_mix(self):
        if not self.caps["dts_uhd_new_points"]:
            self.skipTest("requires type 7 point initialization")
        active = (7, 31, 31, 127, 13, 13, 127, 127)
        for name, mode, later in (("defaults", "object-defaults", (0, 0, 0, 0)),
                                  ("start", "point-start", (-110, 110, -30, 30))):
            with self.subTest(mode=mode):
                path = self.work / f"new-points-{name}.dtsuhd"
                args = ("--dts-new-points", mode, "--dts-source-index", "last-index", "--dts-object", "7")
                report = rows(self.invoke("inspect", path, *args).stdout)
                self.assertEqual(report[0]["dts_new_points"], mode)
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual([r["start_sample"] for r in frames], [0, 1024, 2048, 3072])
                angles = (-30, 0, 30, *later)
                targets = []
                for au, frame in enumerate(frames):
                    count = 5 if au == 0 else 7
                    self.assertEqual({e["id"]: (e["signals"], e["gain_smoothing"]) for e in frame["elements"]},
                                     {1793 + slot: ([770], 0.9978) for slot in range(count)})
                    updates = {(u["element_id"], u["begin_sample"]): u for u in frame["updates"]}
                    self.assertEqual(len(frame["updates"]), count * 2)
                    for tick in (2 * au, 2 * au + 1):
                        audible = []
                        for slot, angle in enumerate(angles[:count]):
                            direction = -angle if tick >= 6 else angle
                            enabled = active[tick] & (1 << slot)
                            self.check_point(updates[1793 + slot, tick * 512], direction, 0, GAIN if enabled else 0)
                            if enabled:
                                audible.append(direction)
                        targets.append([GAIN * audible.count(a) for a in (-30, 30, 0, None, -110, 110)])
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(path, "5.1", *args)
                self.assertEqual(rendered[0], report[0])
                self.assertEqual([len(p) for p in pcm], [4096] * 6)
                # All slots share a waveform and coefficient. The summed
                # speaker gain has a closed-form response to each 512-sample
                # step, including the decay when a registered slot goes quiet.
                levels = [0.0] * 6
                for tick, target in enumerate(targets):
                    initial = levels
                    for n in range(512):
                        decay = 0.9978 ** (n + 1)
                        levels = [end + (start - end) * decay for start, end in zip(initial, target)]
                        i = tick * 512 + n
                        wave = source_pair(i)[0]
                        error = max(abs(p[i] - wave * g) for p, g in zip(pcm, levels))
                        # Up to five independently rounded float32 terms meet at C.
                        self.assertLess(error, 4e-7, f"sample {i}")

    def test_manual_source_index_and_panning(self):
        if not self.caps["dts_uhd_source_index"]:
            self.skipTest("requires source index selection")
        source = self.work / "index-ambiguous.dtsuhd"
        for mode, first, second in (("last-index", (0, 0), (0, -78)), ("count", (-27, 0), (0, 0))):
            with self.subTest(mode=mode):
                options = ("--dts-source-index", mode, "--dts-object", "7")
                report = rows(self.invoke("inspect", source, *options).stdout)
                self.assertEqual((report[0]["dts_source_index"], report[0]["dts_object_ids"]), (mode, [7]))
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual([r["start_sample"] for r in frames], [0, 512, 1024])
                for i, frame in enumerate(frames):
                    self.assertEqual((frame["dts_available_ids"], frame["dts_active_ids"]), ([7, 11], [7]))
                    self.assertEqual({e["id"]: (e["signals"], e["gain_smoothing"]) for e in frame["elements"]},
                                     {1793: ([770], 0.9978), 1794: ([770], 0.9978)})
                    updates = {u["element_id"]: u for u in frame["updates"]}
                    self.check_point(updates[1793], *first)
                    self.check_point(updates[1794], *second, gain=0 if i == 2 else 1)
                if not self.features["scene_render"]:
                    continue
                rendered, _, pcm = self.render(source, "5.1", *options)
                self.assertEqual(rendered[0], report[0])
                self.assertEqual([len(plane) for plane in pcm], [1536] * 6)
                # Slot 1 leaves at sample 1024. Its gain decays while slot 0
                # continues to rise. Both slots reference the same signed ramp.
                a, b = math.sin(math.radians(27)), math.sin(math.radians(3))
                for n, samples in enumerate(zip(*pcm), 1):
                    wave = source_pair(n - 1)[0]
                    live = wave * (1 - 0.9978 ** n)
                    fading = wave * (1 - 0.9978 ** min(n, 1024)) * 0.9978 ** max(0, n - 1024)
                    if mode == "count":
                        # Slot 0 lies between FL and C, slot 1 is at C.
                        scale = live / math.hypot(a, b)
                        expected = (scale * a, 0, scale * b + fading, 0, 0, 0)
                        self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-7)
                    else:
                        # Remove the centre point to measure the other point's
                        # constant-power, left/right symmetric projection below C.
                        left, right, centre, lfe, sl, sr = samples
                        self.assertEqual(lfe, 0)
                        self.assertAlmostEqual(left, right, delta=1e-7)
                        self.assertAlmostEqual(sl, sr, delta=1e-7)
                        power = math.hypot(left, right, centre - live, sl, sr)
                        self.assertAlmostEqual(power, abs(fading), delta=1e-7)

    def test_shared_object_mix_matches_solos(self):
        if not (self.caps["dts_uhd_object_selection"] and self.features["scene_render"]):
            self.skipTest("requires UHD selection and scene rendering")
        path = self.work / "shared.dtsuhd"
        targets = ["7.1.2"]
        if self.features["scene_binaural"]:
            targets.append("binaural")
        for target in targets:
            with self.subTest(target=target):
                # 7 and 11 share one waveform and converge on the same
                # speaker with different smoothing. Include both filter tails.
                solos = [self.render(path, target, "--dts-object", str(i))[2] for i in (7, 11)]
                mixed = self.render(path, target, "--dts-object", "224")[2]
                for a, b, out in zip(*solos, mixed):
                    self.assertEqual((len(a), len(b)), (len(out), len(out)))
                    error = max(abs(x + y - z) for x, y, z in zip(a, b, out))
                    self.assertLess(error, 1e-5)

    def test_split_precision_and_corrupt_second_au(self):
        if not (self.features["dts_uhd_objects"] and self.features["scene_render"]):
            self.skipTest("requires DTS-UHD rendering")
        source = self.work / "split.dtsuhd"
        _, _, planes = self.render(source, "5.1")
        self.assertEqual([len(p) for p in planes], [1024] * 6)
        # Five exact boundary values, offset by 73 samples on waveform 1.
        # The object metadata sends waveform 1 left and waveform 0 right.
        for i, value in enumerate((-1.0, 1 - 2**-19, -2**-19, 0.0, 2**-19)):
            self.assertEqual(planes[0][512 - 73 + i], value)
            self.assertAlmostEqual(planes[1][512 + i], value * GAIN, delta=2**-24)
        self.assertEqual(planes[0][:512], planes[0][512:])
        before = self.wav.read_bytes(), self.sidecar.read_bytes()
        bad = bytearray(source.read_bytes())
        bad[-8] ^= 1  # Second AU's last low word, before CRC and NAVI.
        source.write_bytes(bad)
        result = self.invoke("render", source, "--target", "5.1", "--overwrite", "-o", self.wav, code=1)
        error = json.loads(result.stderr.splitlines()[0])
        self.assertEqual((error["message"], error["byte"], error["sample"]),
                         ("dts_xll_lsb_crc", len(bad) // 2, 512))
        self.assertEqual((self.wav.read_bytes(), self.sidecar.read_bytes()), before)

    def test_object_selection_option_scope(self):
        for ids in [(-1,), (256,), ("9" * 40,), ("7.0",), ("7x",), (7, "007"), tuple(range(33))]:
            with self.subTest(ids=ids):
                self.invoke("inspect", self.objects, *object_options(ids), code=2)
        self.invoke("inspect", self.objects, "--dts-object", code=2)
        for command in (("tracks", self.objects), ("programmes", self.objects), ("capabilities",),
                        ("decode", self.objects, "--scene", "-o", self.wav)):
            self.invoke(*command, "--dts-object", "7", code=2)
        for conflict in (("--programme", "0"), ("--presentation", "0"), ("--segment", "0"),
                         ("--complementary", "AO_1001"), ("--base",), ("--assume-au-offset",),
                         ("--native-profile", "ooa-room-v1")):
            with self.subTest(conflict=conflict):
                self.invoke("render", self.objects, "--target", "2.0", "-o", self.wav,
                            "--dts-object", "7", *conflict, code=2)
        # An explicit selection forces the DTS-UHD reader even for an input
        # that would otherwise be accepted by the E-AC-3 reader.
        wrong = self.invoke("inspect", Path(__file__).with_name("c_api_room.ec3"), "--dts-object", "7", code=1)
        self.assertFalse(wrong.stdout or self.wav.exists() or self.sidecar.exists())

    def test_explicit_presentation_scale_requires_a_mapping(self):
        option = "--dts-scale"
        for args in [(), ("unknown",), ("strict", "--dts-native-xll"), ("table-25", option, "text-19")]:
            with self.subTest(args=args):
                self.invoke("inspect", self.objects, option, *args, code=2)
        self.invoke("tracks", self.objects, option, "table-25", code=2)
        self.invoke("inspect", Path(__file__).with_name("c_api_room.ec3"), option, "strict", code=1)
        supported = self.features["dts_uhd_objects"] and self.caps["abi_minor"] >= 27
        self.assertIs(self.caps["dts_uhd_presentation_scale"], supported)
        if not supported:
            for mode in ("table-25", "text-19"):
                self.assertFalse(self.invoke("inspect", self.objects, option, mode, code=1).stdout)
        if not self.features["dts_uhd_objects"]:
            return
        control = self.invoke("inspect", self.objects)
        self.assertEqual(self.invoke("inspect", self.objects, option, "strict").stdout, control.stdout)
        path = self.work / "scales.dtsuhd"
        commands = [("inspect", path), ("inspect", path, option, "strict")]
        if self.features["scene_render"]:
            commands.append(("render", path, "--target", "5.1", "-o", self.wav))
        for command in commands:
            result = self.invoke(*command, code=1)
            error = json.loads(result.stderr.splitlines()[0])
            self.assertEqual((error["status"], error["byte"], error["message"]),
                             (-4, 0, "unsupported_dts_uhd_presentation_scale"))
            self.assertFalse(result.stdout or self.wav.exists() or self.sidecar.exists())

    def test_presentation_scale_metadata(self):
        if not self.caps["dts_uhd_presentation_scale"]:
            self.skipTest("requires presentation scale mapping")
        # No recorded scales. An explicit mapping must keep the type 7
        # interpretation and object selection unchanged on every AU.
        selected = (self.work / "index-ambiguous.dtsuhd", "--dts-source-index", "count", "--dts-object", "7")
        ordinary = rows(self.invoke("inspect", *selected).stdout)
        mapped = rows(self.invoke("inspect", *selected, "--dts-scale", "table-25").stdout)
        self.assertEqual(mapped, [dict(ordinary[0], dts_scale="table-25"), *ordinary[1:]])
        for mode, reference in (("table-25", 25), ("text-19", 19)):
            with self.subTest(mode=mode):
                report = rows(self.invoke("inspect", self.work / "scales.dtsuhd", "--dts-scale", mode).stdout)
                self.assertEqual(report[0]["dts_scale"], mode)
                frames = [r for r in report if r["type"] == "frame"]
                self.assertEqual(len(frames), 32)
                for au, frame in enumerate(frames):
                    # The predictive AU reverses object order. Scaling belongs
                    # to the presentation and leaves each authored gain intact.
                    self.assertEqual({u["element_id"]: u["first"]["gain"] for u in frame["updates"]},
                                     {1793: 1, 2817: GAIN})
                    mask = 15 - au // 2
                    if not mask:
                        self.assertNotIn("presentation_scale", frame)
                        continue
                    codes, gains = scale_table(mask, reference)
                    scale = frame["presentation_scale"]
                    self.assertEqual((scale["mode"], scale["codes"]), (mode, codes))
                    self.assertEqual(len(scale["gains"]), 4)
                    for actual, expected in zip(scale["gains"], gains):
                        self.assertAlmostEqual(actual, expected, delta=1e-6)

    def test_presentation_scale_after_smoothing(self):
        if not (self.caps["dts_uhd_presentation_scale"] and self.features["scene_render"]):
            self.skipTest("requires presentation scale mapping and a speaker renderer")
        # The LFE does not contribute to the speaker count. Height speakers do.
        layouts = {"2.0": 0, "5.1": 1, "5.1.2": 2, "7.1.2": 3}
        if self.features["oamd_render"] or self.features["truehd_render"]:
            layouts.update({"7.1": 2, "5.1.4": 3, "7.1.4": 3, "9.1.6": 3})
        if self.caps["abi_minor"] >= 92:
            layouts.update({"7.1.6": 3, "9.1.4": 3})
        source = self.work / "scales-smooth.dtsuhd"
        for mode, reference in (("table-25", 25), ("text-19", 19)):
            for target, band in layouts.items():
                with self.subTest(mode=mode, target=target):
                    report, _, pcm = self.render(source, target, "--dts-scale", mode)
                    self.assertEqual(report[0]["dts_scale"], mode)
                    self.assertEqual((len(pcm), len(pcm[0])), (sum(map(int, target.split("."))), 16384))
                    for channel, expected in enumerate(zip(*scaled_pairs(reference, band))):
                        error = max(abs(v - e) for v, e in zip(pcm[channel], expected))
                        self.assertLess(error, 3e-7)
                    for plane in pcm[2:]:
                        self.assertLess(max(map(abs, plane)), 1e-7)

    def test_binaural_scale_precedes_filtering(self):
        if not (self.caps["dts_uhd_presentation_scale"] and self.features["scene_binaural"]
                and self.features["adm_read"]):
            self.skipTest("requires presentation scale mapping, binaural rendering and ADM")
        source = self.work / "scales-smooth.dtsuhd"
        bed = self.work / "scaled.wav"
        for mode, reference in (("table-25", 25), ("text-19", 19)):
            with self.subTest(mode=mode):
                # A pre-scaled stereo ADM bed keeps the previous filter tail
                # at its original gain when the next sync switches levels.
                bed.write_bytes(stereo_bed(scaled_pairs(reference, 0)))
                _, _, delayed = self.render(bed, "binaural")
                _, segment, ears = self.render(source, "binaural", "--dts-scale", mode)
                delay = segment["delay_samples"]
                self.assertEqual([len(p) for p in ears], [16384, 16384])
                for actual, expected in zip(ears, delayed):
                    self.assertLess(max(abs(v - e) for v, e in zip(actual, expected[delay:])), 2e-6)

    def test_loudspeakers_and_predictive_frame(self):
        if not (self.features["dts_uhd_objects"] and self.features["scene_render"]):
            self.invoke("render", self.objects, "--target", "5.1", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        layouts = {"2.0": 2, "5.1": 6, "5.1.2": 8, "5.1.2-top-front": 8, "7.1.2": 10}
        if self.features["oamd_render"] or self.features["truehd_render"]:
            layouts.update({"5.1.4": 10, "7.1": 8, "7.1.4": 12, "9.1.6": 16})
        if self.caps["abi_minor"] >= 92:
            layouts.update({"7.1.6": 14, "9.1.4": 14})
        for target, channels in layouts.items():
            with self.subTest(target=target):
                report, segment, pcm = self.render(self.objects, target, "--dts-uhd")
                self.assertEqual((len(pcm), len(pcm[0])), (channels, 2048))
                self.assertEqual([s["name"] for s in segment["speakers"][:2]], ["front_left", "front_right"])
                self.assertEqual([r["render"]["delay_samples"] for r in report if r["type"] == "frame"], [0, 0])
                for c, plane in enumerate(pcm):
                    self.assertLess(max(abs(v - (crossing(i)[c] if c < 2 else 0))
                                        for i, v in enumerate(plane)), 1e-6)
        # The predictive AU reverses metadata order and moves to ±110°.
        # The height stream moves to ±90°, +30° inside its single AU.
        for target, source, role, starts in (("5.1", "movement", "surround", [0, 512]),
                                             ("5.1.2", "heights", "top_side", [0]),
                                             ("7.1.2", "heights", "top_side", [0])):
            with self.subTest(target=target, source=source):
                report, segment, pcm = self.render(self.work / (source + ".dtsuhd"), target)
                self.assertEqual([s["name"] for s in segment["speakers"][-2:]], [role + "_left", role + "_right"])
                self.assertEqual([r["start_sample"] for r in report if r["type"] == "frame"], starts)
                self.assertEqual((len(pcm), len(pcm[0])), (layouts[target], 1024))
                for i, samples in enumerate(zip(*pcm)):
                    expected = [0.0] * layouts[target]
                    offset = 0 if i < 512 else layouts[target] - 2
                    expected[offset:offset + 2] = source_pair(i)
                    self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-6)

    def test_smoothing_codebook_and_sync_continuity(self):
        if not self.features["dts_uhd_objects"] or self.caps["abi_minor"] < 9:
            self.skipTest("DTS-UHD object smoothing unavailable")
        path = self.work / "coefficients.dtsuhd"
        frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        self.assertEqual(len(frames), 32)
        coefficients = [{e["id"]: e.get("gain_smoothing", 0) for e in f["elements"]} for f in frames]
        grid = [pair[1793] for pair in coefficients]
        self.assertEqual(grid[::-1], [pair[2817] for pair in coefficients])
        # TS 103 491 §5.2.2.7, 32 numerical values in units of 0.0001, as u16le.
        encoded = struct.pack("<32H", *(round(v * 10000) for v in grid))
        self.assertEqual(hashlib.sha256(encoded).hexdigest(),
                         "4258d0bdace5110b4b73cc536f96adec17f2bd29ef2d62500c88ef692c790507")
        if not self.features["scene_render"]:
            return
        _, _, pcm = self.render(path, "5.1")
        self.assertEqual(len(pcm[0]), 32 * 1024)
        # The two signals cross at tick 512. Evaluate each interval in
        # closed form, carrying the previous endpoint through sync frames.
        history = [[0.0, 0.0], [0.0, 0.0]]
        for frame_index, pair in enumerate(coefficients):
            for half in (0, 1):
                for n in range(512):
                    i = half * 512 + n
                    expected = [0., 0.]
                    for source, amplitude in enumerate(source_pair(i)):
                        decay = pair[(1793, 2817)[source]] ** (n + 1)
                        for c in (0, 1):
                            target = float(c == (source ^ half))
                            level = target + (history[source][c] - target) * decay
                            expected[c] += amplitude * level
                            if n == 511:
                                history[source][c] = level
                    for c in (0, 1):
                        self.assertLess(abs(pcm[c][frame_index * 1024 + i] - expected[c]), 1e-7)
        for plane in pcm[2:]:
            self.assertLess(max(map(abs, plane)), 1e-7)

    def test_smoothing_follows_object_identity(self):
        if not self.features["dts_uhd_objects"] or self.caps["abi_minor"] < 9:
            self.skipTest("DTS-UHD decoder unavailable")
        path = self.work / "smooth.dtsuhd"
        inspected = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        self.assertEqual([r["start_sample"] for r in inspected], [0, 512])
        # The second AU reverses object order and inherits both coefficients.
        for frame in inspected:
            self.assertEqual({e["id"]: (e["signals"], e["gain_smoothing"]) for e in frame["elements"]},
                             {1793: ([770], 0.9999), 2817: ([769], 0.9978)})
        if not self.features["scene_render"]:
            return
        reference = [smooth_surround(i) for i in range(1024)]
        report, _, pcm = self.render(path, "5.1")
        self.assertEqual([r["elements"] for r in report if r["type"] == "frame"],
                         [r["elements"] for r in inspected])
        self.assertEqual((len(pcm), len(pcm[0])), (6, 1024))
        for c, plane in enumerate(pcm):
            self.assertLess(max(abs(v - sample[c]) for v, sample in zip(plane, reference)), 1e-7)
        # The stereo panner sends ±110° to the same side at 1/sqrt(2).
        _, _, stereo = self.render(path, "2.0")
        self.assertEqual((len(stereo), len(stereo[0])), (2, 1024))
        for c, plane in enumerate(stereo):
            self.assertLess(max(abs(v - (s[c] + s[c + 4] / math.sqrt(2))) for v, s in zip(plane, reference)), 1e-7)

        if not (self.features["scene_binaural"] and self.features["adm_read"]):
            return
        # Route the analytic response into ADM feeds for the virtual stage.
        # ±110° lies between the side (90°) and rear (135°) directions.
        side, rear = math.sin(math.radians(25)), math.sin(math.radians(20))
        norm = math.hypot(side, rear)
        data = bytearray()
        for left, right, _, _, sl, sr in reference:
            data.extend(struct.pack("<12f", left, right, 0, 0, sl * side / norm, sr * side / norm,
                                    sl * rear / norm, sr * rear / norm, 0, 0, 0, 0))
        fmt = struct.pack("<HHIIHH", 3, 12, 48000, 48000 * 48, 48, 32)
        channels = (1, 2, 3, 4, 10, 11, 28, 29, 34, 35, 30, 31)
        chna = chna_chunk([(i, f"ATU_{i:08x}", f"AC_000100{c:02x}", "AP_00010017")
                           for i, c in enumerate(channels, 1)])
        bed = self.work / "smoothed-bed.wav"
        bed.write_bytes(wave_with_fact(fmt, 1024, data, chna))
        _, _, delayed = self.render(bed, "binaural")
        _, segment, ears = self.render(path, "binaural")
        self.assertEqual((segment["delay_samples"], len(ears), len(ears[0])), (255, 2, 1024))
        for actual, ref in zip(ears, delayed):
            self.assertLess(max(abs(v - e) for v, e in zip(actual, ref[255:])), 1e-6)

    def test_multipoint_shared_waveform_and_centre_mix(self):
        if not self.features["dts_uhd_objects"] or self.caps["abi_minor"] < 9:
            self.skipTest("DTS-UHD object smoothing unavailable")
        path = self.work / "multipoint.dtsuhd"
        frames = [r for r in rows(self.invoke("inspect", path).stdout) if r["type"] == "frame"]
        self.assertEqual([(r["start_sample"], r["sample_count"]) for r in frames], [(0, 512), (512, 512)])
        shared, single = 1 + 256 * 7, 1 + 256 * 11
        coefficient, next_gain = 0.9978, 16423 / 32768
        bindings = {shared + i: ([770], coefficient) for i in range(3)}
        bindings[single] = ([769], 0)
        for frame, angle, gain in zip(frames, (30, 110), (GAIN, next_gain)):
            self.assertEqual(frame["signal_ids"], [769, 770])
            self.assertEqual(len(frame["elements"]), 4)
            self.assertEqual({e["id"]: (e["signals"], e.get("gain_smoothing", 0)) for e in frame["elements"]},
                             bindings)
            # The predictive AU changes both object order and source order.
            updates = {u["element_id"]: u["first"] for u in frame["updates"]}
            for element, direction in ((shared, -angle), (shared + 1, 0), (shared + 2, angle), (single, 0)):
                x, y, z = updates[element]["position"]
                self.assertAlmostEqual(x, math.sin(math.radians(direction)))
                self.assertAlmostEqual(y, math.cos(math.radians(direction)))
                self.assertEqual(z, 0)
                self.assertEqual(updates[element]["gain"], 1 if element == single else gain)
        if not self.features["scene_render"]:
            return
        _, _, pcm = self.render(path, "5.1")
        self.assertEqual((len(pcm), len(pcm[0])), (6, 1024))
        for i, actual in enumerate(zip(*pcm)):
            wave = (9000 + i) * (-1 if i & 2 else 1) / 32768
            centre = (3000 + i) * (-1 if i & 1 else 1) / 32768
            # The centre point retains its previous level as the new gain rises.
            decay = coefficient ** max(0, i + 1 - 512)
            front = wave * GAIN * (1 - coefficient ** min(512, i + 1)) * decay
            surround = wave * next_gain * (1 - decay)
            expected = (front, front, centre + front + surround, 0, surround, surround)
            self.assertLess(max(abs(v - e) for v, e in zip(actual, expected)), 1e-7, f"sample {i}")

    def test_double_rate_metadata_clock(self):
        if not self.features["dts_uhd_objects"]:
            self.skipTest("DTS-UHD decoder unavailable")
        path = self.work / "double-rate.dtsuhd"
        rows96 = rows(self.invoke("inspect", path).stdout)
        self.assertEqual(rows96[0]["time_base"], [1, 96000])
        frames = [r for r in rows96 if r["type"] == "frame"]
        self.assertEqual([(f["start_sample"], f["sample_count"]) for f in frames], [(0, 2048), (2048, 2048)])
        self.assertEqual([sorted(u["begin_sample"] for u in f["updates"]) for f in frames],
                         [[0, 0, 1024, 1024], [2048, 2048, 3072, 3072]])
        if self.features["scene_binaural"]:
            self.invoke("render", path, "--target", "binaural", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
        if self.features["scene_render"]:
            _, _, pcm = self.render(path, "5.1.2", rate=96000)
            self.assertEqual((len(pcm), len(pcm[0])), (8, 4096))
            for index, samples in enumerate(zip(*pcm)):
                i = index % 2048
                expected = [0.0] * 8
                offset = 0 if i < 1024 else 6
                expected[offset:offset + 2] = source_pair(i)
                self.assertLess(max(abs(v - e) for v, e in zip(samples, expected)), 1e-6)

    def test_uhd_pbr_physical_clock_and_current_objects(self):
        supported = self.caps["abi_minor"] >= 39 and self.features["dts_uhd_objects"]
        self.assertIs(self.caps["dts_uhd_pbr"], supported)
        if not supported:
            self.assertFalse(self.invoke("inspect", self.work / "objects-pbr.dtsuhd", code=1).stdout)
            return
        for name, rate, count in (("objects-pbr", 48000, 512), ("objects-192000-pbr", 192000, 2048)):
            source = self.work / f"{name}.dtsuhd"
            reference = self.work / f"{name}-reference.dtsuhd"
            packets = track(source).samples
            # Extract the logical XLL sizes from the unbuffered reference.
            sizes = [len(p) - p.index(bytes.fromhex("41a29547")) for p in track(reference).samples]
            offsets = [None, 8, None, sizes[3] - 512, sizes[4] - 12, None, 0, None]
            delays = [None, 2, None, 1, 1, None, 0, None]
            payloads = [12, 16, 504, sizes[3] - 512 + 12, sizes[4] - 12 + 1024,
                        sizes[5] - 1024, sizes[6] + sizes[7] - 4, 4]
            held = [0, 8, 512, 12, 1024, 0, sizes[7] - 4, 0]
            report = rows(self.invoke("inspect", source).stdout)
            frames = [r for r in report if r["type"] == "frame"]
            self.assertEqual(len(frames), 8)
            position = 0
            for i, row in enumerate(frames):
                muted = i < 3
                if self.caps["abi_minor"] >= 122:
                    self.assertEqual(row["uhd_clock"], {"rate_hz": 48000, "duration_ticks": 512, "sync_frame": i % 2 == 0})
                self.assertEqual((row["au"], row["source_byte"], row["access_unit_bytes"]),
                                 (i, position, len(packets[i])))
                position += len(packets[i])
                self.assertEqual((row["sample_rate"], row["start_sample"], row["sample_count"]), (rate, i * count, count))
                self.assertEqual(row["uhd_pbr"], dict(sync_present=offsets[i] is not None,
                    sync_offset_bytes=offsets[i], initial_delay_frames=delays[i], buffer_bytes=131072 if i else None,
                    payload_bytes=payloads[i], buffered_bytes=held[i], muted=muted))
                self.assertEqual((row["base_decoded"], row["scene_bound"], row["uhd_waveform_count"]),
                                 (not muted, not muted, 0 if muted else 2))
                self.assertEqual(row["dts_active_ids"], [7, 11])
                self.assertEqual(sorted(o["object_id"] for o in row["uhd_objects"]), [7, 11])
                self.assertEqual(row["signal_ids"], [] if muted else [769, 770])
                self.assertEqual((len(row["elements"]), len(row["updates"])), (0, 0) if muted else (2, 2))
            self.assertEqual(position, source.stat().st_size)
            if not self.features["scene_render"]:
                continue
            ref, _, unbuffered = self.render(reference, "5.1", rate=rate)
            self.assertFalse(any("uhd_pbr" in r for r in ref))
            _, _, pcm = self.render(source, "5.1", rate=rate)
            self.assertEqual([len(p) for p in pcm], [8 * count] * 6)
            for plane, plain in zip(pcm, unbuffered):
                self.assertFalse(any(plane[:3 * count]))
                self.assertEqual(plane[3 * count:], plain[3 * count:])
            # AU 3 uses the current surround positions, although its audio
            # first arrived in AU 1 and crossed the AU 2 sync boundary.
            for i in range(3 * count, 8 * count):
                offset = 4 if (i // count) % 2 else 0
                for ch, expected in enumerate(source_pair(i), offset):
                    self.assertAlmostEqual(pcm[ch][i], expected, delta=1e-6)

    def test_uhd_pbr_binaural_matches_encoded_silence(self):
        if not (self.caps["dts_uhd_pbr"] and self.features["scene_binaural"]):
            self.skipTest("requires PBR and binaural rendering")
        _, baseline, plain = self.render(self.work / "objects-pbr-silence.dtsuhd", "binaural")
        report, segment, pcm = self.render(self.work / "objects-pbr.dtsuhd", "binaural")
        self.assertEqual([len(p) for p in pcm], [4096, 4096])
        self.assertEqual(segment["delay_samples"], baseline["delay_samples"])
        self.assertEqual([r["render"]["output_frames"] for r in report if r["type"] == "frame"], [512] * 8)
        self.assertEqual(pcm, plain)

    def test_fourfold_rate_objects_and_full_length_frame(self):
        if not self.features["dts_uhd_objects"]:
            self.skipTest("DTS-UHD decoder unavailable")
        for rate, long_frame in ((128000, False), (176400, False), (192000, False), (192000, True)):
            with self.subTest(rate=rate, long_frame=long_frame):
                suffix = "-long" if long_frame else ""
                path = self.work / f"objects-{rate}{suffix}.dtsuhd"
                report = rows(self.invoke("inspect", path).stdout)
                self.assertEqual(report[0]["time_base"], [1, rate])
                frames = [r for r in report if r["type"] == "frame"]
                intervals = [(0, 16384)] if long_frame else [(0, 2048), (2048, 2048)]
                self.assertEqual([(r["start_sample"], r["sample_count"]) for r in frames], intervals)
                for row, (start, count) in zip(frames, intervals):
                    self.assertEqual(row["sample_rate"], rate)
                    # Each 512-tick object state starts on a 2,048-sample boundary.
                    updates = {(u["begin_sample"], u["element_id"]): u for u in row["updates"]}
                    self.assertEqual(len(updates), 2 * (count // 2048))
                    for i in range(start, start + count, 2048):
                        # The long AU swaps L/R at the second tick. The two-AU
                        # stream moves to the surrounds on its predictive AU.
                        azimuth = -30 if i == 0 else (30 if long_frame else -110)
                        self.check_point(updates[i, 1793], azimuth, 0)
                        self.check_point(updates[i, 2817], -azimuth, 0, GAIN)
                if not self.features["scene_render"]:
                    continue
                _, _, pcm = self.render(path, "5.1", rate=rate)
                self.assertEqual([len(p) for p in pcm], [sum(count for _, count in intervals)] * 6)
                for i, samples in enumerate(zip(*pcm)):
                    left, right = source_pair(i)
                    if i < 2048:
                        expected = (left, right, 0, 0, 0, 0)
                    elif long_frame:
                        expected = (right, left, 0, 0, 0, 0)
                    else:
                        expected = (0, 0, 0, 0, left, right)
                    self.assertLess(max(abs(x - y) for x, y in zip(samples, expected)), 1e-6, f"sample {i}")

    def test_binaural_delay_and_audio(self):
        if not (self.features["dts_uhd_objects"] and self.features["scene_binaural"]):
            self.invoke("render", self.objects, "--target", "binaural", "-o", self.wav, code=1)
            self.assertFalse(self.wav.exists() or self.sidecar.exists())
            return
        # An independently authored ADM stereo bed feeds the same virtual
        # speakers. ADM exports the full delayed response including decay.
        reference = self.work / "reference.wav"
        reference.write_bytes(stereo_bed(crossing(i) for i in range(2048)))
        for name, length in (("oar-ambient", 8192), ("oar-direct", 256)):
            options = () if name == "oar-ambient" else ("--binaural-filters", name)
            report, segment, pcm = self.render(self.objects, "binaural", *options)
            self.assertEqual([s["name"] for s in segment["speakers"]], ["left_ear", "right_ear"])
            self.assertEqual((segment["delay_samples"], segment["delay_compensated"]), (255, True))
            self.assertEqual((segment["virtual_layout"], segment["binaural_filters"]), ("9.1.6", name))
            self.assertEqual((len(pcm), len(pcm[0])), (2, 2048))
            tail, = (r for r in report if r["type"] == "tail")
            self.assertEqual((tail["start_sample"], tail["samples"]), (2048, 255 + length - 1))
            self.assertEqual(tail["written"], [{"source_sample": 1793, "output_sample": 1793, "samples": 255}])
            self.assertTrue(all(any(p[-255:]) for p in pcm))
            if self.features["adm_read"]:
                _, _, delayed = self.render(reference, "binaural", *options)
                for plane, ref in zip(pcm, delayed):
                    self.assertLess(max(abs(v - e) for v, e in zip(plane, ref[255:])), 1e-6)

    def test_rejected_sources_and_rollback(self):
        if not self.features["dts_uhd_objects"]:
            self.skipTest("DTS-UHD decoder unavailable")
        # Full-channel ACE FTOC from dts_uhd_tests.cpp, with its own CRC.
        ace = self.work / "mix.bin"
        ace.write_bytes(bytes.fromhex("40411bf2 2a18032060 736e") + bytes([0xa5]) * 15)
        refused = self.invoke("inspect", ace, "--dts-uhd", code=1)
        self.assertFalse(refused.stdout)
        failure = json.loads(refused.stderr.splitlines()[0])
        self.assertEqual((failure["status"], failure["message"]), (-4, "unsupported_dts_uhd_mix"))
        # The automatic path recognises the ACE header. The placeholder
        # payload disagrees with its sampling rate and must fail at AU 0.
        automatic = self.invoke("inspect", ace, code=1)
        self.assertFalse(automatic.stdout)
        if self.caps["dts_native_ace"]:
            failure = json.loads(automatic.stderr.splitlines()[0])
            self.assertEqual((failure["status"], failure["message"], failure["au"], failure["byte"]),
                             (-6, "ace_sample_rate_mismatch", 0, 0))
        else:
            self.assertIn("requires the native ACE decoder", automatic.stderr)
        for src in (self.work / "fixed.dts", Path(__file__).with_name("c_api_room.ec3")):
            refused = self.invoke("inspect", src, "--dts-uhd", code=1)
            self.assertFalse(refused.stdout)
            self.assertEqual(json.loads(refused.stderr.splitlines()[0])["byte"], 0)
        self.invoke("render", self.objects, "--target", "2.0", "--native-profile", "ooa-room-v1",
                    "-o", self.wav, code=2)
        self.invoke("inspect", self.objects, "--stream", "1", code=2)
        truncated = self.work / "short.dtsuhd"
        truncated.write_bytes(self.objects.read_bytes()[:-1])
        self.wav.write_bytes(b"previous audio")
        self.sidecar.write_bytes(b"previous report")
        before = {p: p.read_bytes() for p in self.work.iterdir()}
        self.invoke("inspect", self.objects, "--overwrite", "-o", self.objects, code=1)
        error = self.invoke("inspect", truncated, "--overwrite", "-o", self.sidecar, code=1)
        d = json.loads(error.stderr.splitlines()[0])
        self.assertEqual((d["status"], d["au"], d["byte"], d["sample"]),
                         (-7, 1, self.objects.stat().st_size // 2, 1024))
        if self.features["scene_render"]:
            self.invoke("render", truncated, "--target", "5.1", "--overwrite", "-o", self.wav, code=1)
        self.assertEqual({p: p.read_bytes() for p in self.work.iterdir()}, before)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--fixture", required=True)
    args, rest = parser.parse_known_args()
    cli, fixture = args.cli, args.fixture
    unittest.main(argv=[__file__, *rest])
