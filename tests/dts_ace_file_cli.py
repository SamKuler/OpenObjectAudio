# SPDX-License-Identifier: Apache-2.0
"""Native ACE delivery, binding and edited-timeline seeks through the file CLI."""
import argparse
from array import array
from dataclasses import replace
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

import dts_ace as ace
from cli_tests import wav_payload, wave_planes
from dts_ace_mp4 import pair, track
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import SYNC, mp4, pcm_track


DTS_UHD_ACE = 10
STEREO = ["front_left", "front_right"]
SURROUND = ["lfe", "centre", "surround_left", "surround_right", *STEREO]
ORDER = "--dts-ace-order", ",".join(SURROUND)
TEST_ORDER_514 = ["lfe", "centre", "top_rear_left", "top_rear_right",
                  "top_front_left", "top_front_right", *SURROUND[2:]]
HINTS_514 = ",".join(role if i in (2, 5, 6) else "_" for i, role in enumerate(TEST_ORDER_514))
BINAURAL_DELAY = 255
SPECTRAL = "--dts-ace-spectral-profile"


def switching_pairs():
    # Different spectral pulses in each group expose a stale snapshot.
    return tuple(unit for order in ((0, 1, 2, 3), (1, 3, 2, 0), (3, 0, 1, 2))
                 for unit in ace.pair_switches(order))


class AceFileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))

    def require_binaural(self):
        if not self.caps["features"]["scene_binaural"]:
            self.skipTest("requires the scene binaural renderer")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        work = Path(tmp.name)
        self.raw = work / "audio.dtsx"
        self.movie = work / "audio.mp4"
        self.wav = work / "out.wav"
        self.report = work / "out.wav.jsonl"
        self.schedule = work / "ranges.tsv"

    def invoke(self, action, source, *options, target="2.0", reject=False):
        # A spectral profile selects native ACE on its own.
        args = [cli, action, source]
        if SPECTRAL not in options:
            args.append("--dts-native-ace")
        args.extend(options)
        if action == "render":
            args.extend(["--target", target, "--overwrite", "-o", self.wav])
        result = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(result.returncode, int(reject), (args, result.stderr))
        if reject:
            self.assertFalse(self.wav.exists() or self.report.exists())
            return result.stderr
        report = rows(result.stdout if action == "inspect" else self.report.read_text(encoding="utf-8"))
        if "dts_native_ace_envelope_v1" in self.caps:
            for flag, key, default in ((SPECTRAL, "ace_spectral_profile", "default"),
                                       ("--dts-ace-prediction", "ace_prediction", "uniform11")):
                value = options[options.index(flag) + 1] if flag in options else default
                self.assertEqual(report[0][key], value)
        return report

    def inspect(self, source, units, offsets, *options, rate=48000, binding="unique", roles=STEREO):
        header, *rest = self.invoke("inspect", source, *options)
        self.assertEqual(header["sample_rate"], rate)
        frames = [r for r in rest if r["type"] == "frame"]
        self.assertEqual(len(frames), len(units))
        for i, (row, unit) in enumerate(zip(frames, units)):
            self.assertEqual((row["au"], row["source_byte"], row["access_unit_bytes"]), (i, offsets[i], len(unit)))
            self.assertEqual((row["start_sample"], row["sample_count"]), (i * ace.N, ace.N))
            self.assertEqual(row["sync"], unit.startswith(SYNC))
            self.assertEqual((row["dts_profile"], row["ace_lookahead_samples"]), (DTS_UHD_ACE, ace.N))
            self.assertEqual((row["ace_binding"], row["ace_coded_roles"]), (binding, roles))
            self.assertEqual(row["scene_bound"], binding != "partial")
        return header, frames

    def render(self, source, *options, rate=48000, target="2.0"):
        report = self.invoke("render", source, *options, target=target)
        segment, = (r for r in report if r["type"] == "segment")
        channels = 2 if target == "binaural" else sum(map(int, target.split(".")))
        wave = self.wav.read_bytes()
        self.assertEqual(struct.unpack_from("<HI", wave, wave.index(b"fmt ") + 10), (channels, rate))
        self.assertEqual((segment["channels"], segment["rate"]), (channels, rate))
        if target == "binaural":
            filters = (options[options.index("--binaural-filters") + 1]
                       if "--binaural-filters" in options else "oar-ambient")
            self.assertEqual((segment["binaural_filters"], segment["delay_samples"], segment["delay_compensated"]),
                             (filters, BINAURAL_DELAY, True))
        pcm = wav_payload(self.wav)
        self.assertEqual(len(pcm), report[-1]["exported_samples"] * channels * 4)
        return pcm, report

    def check_ranges(self, source, pcm, cuts, *options, rate=48000, target="2.0"):
        self.schedule.write_text("".join(f"{start}\t{count}\n" for start, count in cuts), encoding="ascii")
        actual, report = self.render(source, *options, "--ranges", self.schedule, "--interval", str(ace.N),
                                     rate=rate, target=target)
        channels = 2 if target == "binaural" else sum(map(int, target.split(".")))
        self.assertEqual(report[0]["edited_samples"], len(pcm) // (4 * channels))
        requests = [r for r in report if r["type"] == "range"]
        self.assertEqual([(r["start"], r["count"]) for r in requests], cuts)
        expected = b"".join(clip(pcm, start, start + count, channels) for start, count in cuts)
        self.assertTrue(actual == expected, f"range PCM mismatch for {source.name}, cuts {cuts}")
        return requests

    def check_snapshot_reads(self, units, requests, delay=0):
        # On an unedited timeline a non-origin checkpoint already
        # owns the AU at its PCM cursor. Replay starts with the next packet.
        self.assertGreater(requests[0]["checkpoint_frame"], 0)
        for row in requests:
            point = row["checkpoint_frame"]
            self.assertEqual(row["preroll_frames"], row["start"] - point)
            first = point // ace.N + 1 if point else 0
            last = (row["start"] + row["count"] - 1 + delay) // ace.N
            # The final window uses drain instead of an extra input AU.
            self.assertEqual(row["bytes_read"], sum(map(len, units[first:last + 2])))

    def check_stereo_tones(self, count):
        planes = wave_planes(self.wav)
        for i, values in enumerate(ace.expected(True, count)):
            ace.compare(planes[i], values, STEREO[i])

    def reject_render(self, source, *options, target="2.0"):
        # Even a first-sample request must validate the complete index.
        self.schedule.write_text("0 1\n", encoding="ascii")
        self.invoke("render", source, *options, target=target, reject=True)
        self.invoke("render", source, *options, "--ranges", self.schedule, target=target, reject=True)

    def test_raw_lookahead_and_drain(self):
        for rate, count, prediction in ((48000, 1, None), (48000, 2, "uniform11"), (44100, 2, "unary21")):
            with self.subTest(rate=rate, count=count):
                stamp = 0 if count == 1 else 0x876543210
                first = ace.frame(ace.spectral(True, False), True, rate=rate, time_code=stamp)
                delta = "001" if prediction == "unary21" else "000"
                second = ace.frame(ace.spectral(True, True, delta=delta), True, sync=False)
                units = (first, second)[:count]
                self.raw.write_bytes(b"".join(units))
                options = ("--dts-ace-prediction", prediction) if prediction else ()
                _, frames = self.inspect(self.raw, units, [0, len(first)], *options, rate=rate)
                if self.caps["abi_minor"] >= 122:
                    expected = [dict(rate_hz=rate, duration_ticks=ace.N, sync_frame=True, time_code=stamp),
                                dict(rate_hz=rate, duration_ticks=ace.N, sync_frame=False)]
                    self.assertEqual([f["uhd_clock"] for f in frames], expected[:count])
                pcm, _ = self.render(self.raw, *options, rate=rate)
                self.check_stereo_tones(count)
                cuts = [(count * ace.N - 1, 1), (0, 1)]
                if count == 2:
                    cuts.append((ace.N - 1, 2))
                self.check_ranges(self.raw, pcm, cuts, *options, rate=rate)

    def test_reserved_sync_and_deemphasis(self):
        # Same stream set, with de-emphasis switched off at the second sync.
        # The old AU keeps its own filter through lookahead and seek replay.
        for rate, profile, fragmented in ((48000, 2, False), (44100, 3, True)):
            units = tuple(ace.surround(4, predicted, rate=rate, reserved=True, deemphasis=enabled)
                          for enabled in (True, False) for predicted in (False, True))
            entry = track(units, 0x0180a03f, rate=rate, profile=profile)
            movie, offsets = mp4(entry, fragmented=fragmented, fragment_size=2)
            self.movie.write_bytes(movie)
            hint = "--dts-ace-order", HINTS_514
            self.inspect(self.movie, units, offsets[0], *hint, rate=rate, binding="external", roles=TEST_ORDER_514)
            pcm, rows = self.render(self.movie, *hint, target="5.1.4", rate=rate)
            speakers = next(row["speakers"] for row in rows if row["type"] == "segment")
            planes = {s["name"]: p for s, p in zip(speakers, wave_planes(self.wav))}
            channels = ace.expected(False, 2, repeat=2)
            for pair_id in range(4):
                channels.extend(ace.expected(True, 2, pair_id, repeat=2))
            for role, signal in zip(TEST_ORDER_514[1:], channels):
                ace.deemphasize(signal, 2 * ace.N)
                ace.compare(planes[role], signal, role)
            self.assertAlmostEqual(sum(planes["lfe"][:ace.N]) / ace.N, .035, delta=1e-7)
            cuts = [(2045, 8), (0, 1), (4095, 1), (1023, 3)]
            self.check_ranges(self.movie, pcm, cuts, *hint, rate=rate, target="5.1.4")

    def test_lfe_only(self):
        # A standard 5.1 target has LFE1. LFE2 needs explicit bed adaptation.
        second = ace.lfe_only(0x1000)
        self.raw.write_bytes(b"".join(second))
        self.reject_render(self.raw, target="5.1")
        self.movie.write_bytes(mp4(track(second, 0x20))[0])
        self.invoke("inspect", self.movie, reject=True)
        reference = self.raw.with_suffix(".f32le")
        subprocess.check_output([cli, "streams", "decode", "dts-ace", self.raw, reference])
        expected = list(struct.unpack("<4096f", reference.read_bytes()))
        cuts = [(4095, 1), (2046, 5), (1023, 2), (0, 1)]
        for activity, mask, name, default in ((8, 0x20, "lfe", "0"), (0x1000, 0x10000, "lfe2", "10")):
            with self.subTest(role=name):
                units = ace.lfe_only(activity, rem_smoothing=(f"11{22:05b}", default))
                movie, positions = mp4(track(units, mask), fragmented=True, fragment_size=2)
                self.movie.write_bytes(movie)
                # A matrix with zero input rows needs no row-order declaration.
                self.inspect(self.movie, units, positions[0], roles=[name])
                opts = ("--adapt-bed",) if name == "lfe2" else ()
                pcm, _ = self.render(self.movie, *opts, target="5.1")
                planes = wave_planes(self.wav)
                self.assertEqual(planes.pop(3), expected)
                self.assertFalse(any(map(any, planes)))
                requests = self.check_ranges(self.movie, pcm, cuts, *opts, target="5.1")
                self.check_snapshot_reads(units, requests)

    def test_prediction_bit_budget(self):
        # The uniform11 delta in this pair consumes three bits. Reading it
        # as unary21 leaves insufficient space for the spectral pulses.
        self.raw.write_bytes(b"".join(pair()))
        self.reject_render(self.raw, "--dts-ace-prediction", "unary21")

    def test_spectral_profile(self):
        feature = "dts_native_ace_envelope_v1"
        if feature not in self.caps:
            self.skipTest("legacy CLI without spectral profile selection")
        self.assertIs(self.caps[feature], self.caps["abi_minor"] >= 98 and self.caps["dts_native_ace"])

        # Equal +3 residuals, one active band. Of 46 bits, 32 refine the
        # uncoded suffix in envelope_v1. The pulses land in bins 0 and 7.
        units = ace.refinement_units()
        first = units[0]
        self.raw.write_bytes(first)
        for options in (("unary21",), ("envelope_v1", "--dts-uhd"), ("default", SPECTRAL, "default")):
            result = subprocess.run([cli, "render", self.raw, SPECTRAL, *options, "--target", "2.0", "-o", self.wav],
                                    capture_output=True)
            self.assertEqual(result.returncode, 2, (options, result.stderr))
            self.assertFalse(self.wav.exists() or self.report.exists())
        if self.caps[feature]:
            # The final sync lacks its 32 suffix bits. Reject even a
            # request for an earlier sample after valid PCM was available.
            self.raw.write_bytes(first + first + ace.refinement_units(mode="per-bin")[0])
        # An older runtime must reject even the complete single AU.
        self.reject_render(self.raw, SPECTRAL, "envelope_v1")
        self.raw.write_bytes(first)
        baseline, _ = self.render(self.raw)
        explicit, _ = self.render(self.raw, SPECTRAL, "default")
        self.assertEqual(explicit, baseline)
        if not self.caps[feature]:
            return

        trial, _ = self.render(self.raw, SPECTRAL, "envelope_v1")
        self.assertTrue(trial != baseline, "the spectral profile left the decoded PCM unchanged")
        # Unary slope prediction followed by a held allocation (model 4).
        self.raw.write_bytes(b"".join(units))
        opts = SPECTRAL, "envelope_v1", "--dts-ace-prediction", "unary21"
        self.inspect(self.raw, units, [0, len(first), len(first) + len(units[1])], *opts)
        pcm, _ = self.render(self.raw, *opts)
        for ch, plane in enumerate(wave_planes(self.wav)):
            ace.compare(plane, ace.refinement_reference(ch), ch)
        cuts = [(3 * ace.N - 1, 1), (ace.N - 1, 2), (0, ace.N), (2 * ace.N - 1, 2)]
        self.check_snapshot_reads(units, self.check_ranges(self.raw, pcm, cuts, *opts))

    def test_envelope_reuses_lts_filter(self):
        if not self.caps.get("dts_native_ace_envelope_v1"):
            self.skipTest("requires the envelope_v1 spectral profile")
        # No new spectrum after the sync tone. Set lag 1022 and filter 28,
        # then compare the reuse bit to an explicit repeat of that filter.
        def prediction(bits):
            return ace.frame(ace.pack("011" + bits), True, sync=False)

        prefix = ace.refinement_units()[0] + prediction("1" * 15)

        def render(update):
            self.raw.write_bytes(prefix + prediction("00001" + update))
            self.render(self.raw, SPECTRAL, "envelope_v1")
            return [p[2 * ace.N + 102:] for p in wave_planes(self.wav)]  # After the predictor transition.

        held = render("1")
        self.assertTrue(all(map(any, held)))
        self.assertEqual(held, render("0" + "11111"))
        self.assertFalse(any(map(any, render("0" + "0000"))))

    def test_single_sample_movies(self):
        # Both the sequential reader and the range index deliver this AU at EOF.
        units = pair()[:1]
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(track(units, 6), fragmented=fragmented)
                self.movie.write_bytes(data)
                self.inspect(self.movie, units, offsets[0])
                pcm, _ = self.render(self.movie)
                self.check_stereo_tones(1)
                self.check_ranges(self.movie, pcm, [(ace.N - 1, 1), (0, 1)])

    def test_edited_movies(self):
        # The doubled media clock and 90 kHz movie clock select PCM
        # [1011, 1068) and [2028, 4096), including the last drain sample.
        for profile, rate in ((2, 48000), (3, 48000), (3, 44100)):
            with self.subTest(profile=profile, rate=rate):
                self.check_edited_movies(profile, rate)

    def test_edited_binaural_lookahead(self):
        self.require_binaural()
        # The filter tail supplies the final edited samples after delay
        # compensation. ACE itself contributes one AU of lookahead only.
        for profile in (2, 3):
            with self.subTest(profile=profile):
                self.check_edited_movies(profile, 48000, target="binaural")

    def check_edited_movies(self, profile, rate, target="2.0"):
        units = pair(rate=rate) + (ace.frame(ace.spectral(True, False, 1), True, rate=rate),
                                   ace.frame(ace.spectral(True, True, 1), True, sync=False))
        edits = ((2021, 107), (4055, 3877)) if rate == 48000 else ((2021, 116), (4055, 4221))
        source = replace(track(units, 6, 2 * rate, profile=profile, rate=rate), edits=edits)
        self.raw.write_bytes(b"".join(units))
        full, _ = self.render(self.raw, rate=rate, target=target)
        if target == "binaural":
            self.assertTrue(all(any(p[-BINAURAL_DELAY:]) for p in wave_planes(self.wav)))
        self.assertEqual(len(full), 4 * ace.N * 8)
        edited = clip(full, 1011, 1068, 2) + clip(full, 2028, 4096, 2)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = mp4(pcm_track(), replace(source, edit_version=int(fragmented)),
                                    fragmented=fragmented, fragment_size=2)
                self.movie.write_bytes(data)
                opts = "--stream", "1"
                header, frames = self.inspect(self.movie, units, offsets[1], *opts, rate=rate)
                self.assertEqual((header["stream"], header["decoder_profile"], header["fragmented"]),
                                 (1, profile, fragmented))
                self.assertEqual(header["time_base"], [1, source.clock])
                self.assertEqual([r["decode_time"] for r in frames], [i * source.ticks for i in range(len(units))])
                pcm, _ = self.render(self.movie, *opts, rate=rate, target=target)
                self.assertTrue(pcm == edited, "edited ACE PCM differs from raw PCM")
                # Reverse, straddle a splice, rewind and replay the last prediction.
                cuts = [(2124, 1), (56, 2), (0, 1), (76, 2), (56, 2), (1101, 1024)]
                requests = self.check_ranges(self.movie, pcm, cuts, *opts, rate=rate, target=target)
                self.assertGreater(requests[-1]["checkpoint_frame"], 0)

    def test_regrouped_sets_in_fragments(self):
        units = ace.regrouped(2)
        movie, positions = mp4(track(units, 0x3f), fragmented=True, fragment_size=4)
        self.movie.write_bytes(movie)
        # A pairing inferred at the first sync ceases to be unique at AU 2.
        self.reject_render(self.movie, "--dts-ace-order", "_,_,surround_left,_,_,_", target="5.1")

        # Decode both groupings from a sync and include the drained tails.
        independent = ace.regrouped(2, sync=True)
        def isolated(start):
            self.raw.write_bytes(b"".join(independent[start:start + 2]))
            return self.render(self.raw, *ORDER, target="5.1")[0]

        stereo, split = isolated(0), isolated(2)
        hint = "--dts-ace-order", "_,centre,surround_left,_,_,_"
        self.inspect(self.movie, units, positions[0], *hint, binding="external", roles=SURROUND)
        pcm, _ = self.render(self.movie, *hint, target="5.1")
        self.assertTrue(pcm == stereo + split + stereo)
        # Visit both changes in reverse, restore the middle AU, then replay it.
        cuts = [(4093, 8), (2045, 8), (2048, 1024), (6143, 1), (2045, 8)]
        requests = self.check_ranges(self.movie, pcm, cuts, *hint, target="5.1")
        self.check_snapshot_reads(units, requests)

    def test_replacement_bed_roles(self):
        # A production hint fixes the first pair to FL/FR in all three
        # sets. The other pair moves from surrounds to front then rear
        # heights. The LFE changes position in the declaration too.
        units = []
        for mask, code, gain in ((0x0f, "0", None), (0x2b, "10", 54), (0x800b, "0", None)):
            metadata = b"\x01" + ace.pack("000001110" + f"{mask:016b}" + "0" + ace.gain_bits(gain))
            units.extend((ace.surround(2, False, metadata=metadata, set_code=code),
                          ace.surround(2, True, set_code=code)))
        self.raw.write_bytes(b"".join(units))
        hint = "--dts-ace-order", "_,_,front_left,_,_,_"
        # A fixed track mask and a fixed surround hint each conflict
        # with the second segment. Without hints the pairs are ambiguous.
        offsets = [sum(map(len, units[:i])) for i in range(len(units))]
        movie, positions = mp4(track(units, 0x3f))
        self.movie.write_bytes(movie)
        fixed = "--dts-ace-order", "_,_,front_left,_,surround_left,_"
        for source, options, status, byte in ((self.movie, hint, -6, positions[0][2]),
                                               (self.raw, fixed, -5, offsets[2])):
            error = self.invoke("inspect", source, *options, reject=True)
            diag = json.loads(error.splitlines()[0])
            self.assertEqual((diag["status"], diag["au"], diag["sample"], diag["byte"]), (status, 2, 2048, byte))
        self.inspect(self.raw, units, offsets, binding="partial", roles=["lfe", "centre"] + [None] * 4)
        self.reject_render(self.raw, target="5.1.4")

        pcm, report = self.render(self.raw, *hint, target="5.1.4")
        rows = [r for r in report if r["type"] == "frame"]
        planes = wave_planes(self.wav)
        stationary = [*ace.expected(True, 2), *ace.expected(False, 2)]
        moving = ace.expected(True, 2, 1)
        for i, pair in enumerate(("surround", "top_front", "top_rear")):
            gain = 23170 / 32768 if i == 1 else 1
            roles = ["lfe", "centre", *STEREO, pair + "_left", pair + "_right"]
            for j in (2 * i, 2 * i + 1):
                self.assertEqual((rows[j]["ace_coded_roles"], rows[j]["ace_object_gain"]), (roles, gain))
                self.assertEqual(rows[j]["elements"][0]["speakers"], rows[j]["ace_declared_speakers"])
            interval = slice(i * 2048, (i + 1) * 2048)
            for channel, signal in enumerate(stationary):
                ace.compare(planes[channel][interval], [gain * x for x in signal], channel)
            for channel in range(4, 10):
                predicted = moving[channel % 2] if channel // 2 == i + 2 else [0.] * 2048
                ace.compare(planes[channel][interval], [gain * x for x in predicted], channel)
            self.assertAlmostEqual(sum(planes[3][interval][:1024]) / 1024, gain * .035, delta=1e-7)
        cuts = [(4093, 8), (2045, 8), (2048, 1024), (6143, 1), (2045, 8)]
        requests = self.check_ranges(self.raw, pcm, cuts, *hint, target="5.1.4")
        self.check_snapshot_reads(units, requests)

    def test_replacement_matrix_history(self):
        from fixtures import dts_ace_rem as rem
        # FL/FR retain their role IDs, but a new bed starts a new matrix.
        # The rightmost row and its signal ID change with the speaker mask.
        first = rem.metadata("0011", rem.FIRST)
        second = rem.metadata("1110" + f"{0x2b:016b}", rem.SECOND, smoothing=31)
        units = (ace.surround(2, False, metadata=first), ace.surround(2, True),
                 ace.surround(2, False, metadata=second, set_code="10"), ace.surround(2, True, set_code="10"))
        options = "--dts-ace-order", "_,_,front_left,_,_,_", "--dts-bed-order", "mask"
        # The sync point alone cannot move the live set's speakers.
        self.raw.write_bytes(b"".join(units[:2]) + ace.surround(2, False, metadata=second))
        error = self.invoke("inspect", self.raw, *options, reject=True)
        diag = json.loads(error.splitlines()[0])
        self.assertEqual((diag["status"], diag["au"], diag["sample"]), (-4, 2, 2048))

        self.raw.write_bytes(b"".join(units))
        pcm, _ = self.render(self.raw, *options)
        front_l, front_r = ace.expected(True, 2)
        centre, = ace.expected(False, 2)
        side_l, side_r = ace.expected(True, 2, 1)
        q = 23170 / 32768
        head, tail = ([], []), ([], [])
        for n, (c, l, r, sl, sr) in enumerate(zip(centre, front_l, front_r, side_l, side_r)):
            weight = 1 - .9999 ** (n + 1)
            head[0].append(l + q * (c - sl))
            head[1].append(r + q * (c + sr))
            tail[0].append(weight * (r - q * c - sr))
            tail[1].append(weight * (q * c - l))
        for ch, actual in enumerate(wave_planes(self.wav)):
            ace.compare(actual[:2048], head[ch], ch)
            ace.compare(actual[2048:], tail[ch], ch)
        self.check_ranges(self.raw, pcm, [(2047, 3), (4095, 1), (0, 1)], *options)

    def test_partial_and_external_binding(self):
        units = ace.surround(2, False), ace.surround(2, True)
        self.raw.write_bytes(b"".join(units))
        offsets = [0, len(units[0])]
        self.inspect(self.raw, units, offsets, binding="partial", roles=["lfe", "centre"] + [None] * 4)
        self.reject_render(self.raw, target="5.1")
        self.inspect(self.raw, units, offsets, *ORDER, binding="external", roles=SURROUND)
        pcm, report = self.render(self.raw, *ORDER, target="5.1")
        segment, = (r for r in report if r["type"] == "segment")
        planes = {s["name"]: plane for s, plane in zip(segment["speakers"], wave_planes(self.wav))}
        # The encoder puts surrounds before fronts. Each pair uses distinct IMDCT bins.
        tones = ace.expected(False, 2) + ace.expected(True, 2, 0) + ace.expected(True, 2, 1)
        for name, values in zip(SURROUND[1:], tones):
            ace.compare(planes[name], values, name)
        self.assertAlmostEqual(sum(planes["lfe"][:ace.N]) / ace.N, 4.48 / 128, delta=1e-7)
        hint = "--dts-ace-order", "_,_,_,surround_right,_,_"
        self.inspect(self.raw, units, offsets, *hint, binding="external", roles=SURROUND)
        self.check_ranges(self.raw, pcm, [(2047, 1), (1023, 2), (0, 1)], *hint, target="5.1")

    def calibrate(self, planes, mask, *options, ambiguous=False):
        from verify_audio_tests import write_wave
        reference = self.raw.with_name("reference.wav")
        write_wave(reference, 48000, planes, extensible=True, mask=mask)
        script = Path(__file__).resolve().parents[1] / "tools" / "dts_ace_order.py"
        result = subprocess.run([sys.executable, "-B", script, cli, self.movie, reference,
                                 "--atol", "1e-6", *options], capture_output=True)
        self.assertEqual(result.returncode, int(ambiguous), result.stderr)
        report = json.loads(result.stdout)
        if ambiguous:
            self.assertEqual(report["status"], "ambiguous")
            self.assertNotIn("ace_source_order", report)
            return "--dts-ace-order", report["ace_source_hints"]
        self.assertEqual(report["status"], "verified")
        return "--dts-ace-order", report["ace_source_order"]

    def test_calibration_uses_only_selected_samples(self):
        # The only distinct pulses and their overlap are outside the edit.
        # The final AU alone cannot distinguish the two silent stereo pairs.
        silent = ace.surround_frame([b"\x40"] * 3, False)
        units = ace.surround(2, False), silent, silent
        entry = replace(track(units, 0x3f), edits=((2 * ace.N, ace.N),))
        self.movie.write_bytes(mp4(entry, movie_clock=48000)[0])
        left = ace.reference([(2, 2 ** (8.85546875 + 2.75)), (0, 0), (0, 0)])
        order = self.calibrate([left], 0x1, "--coded-stream", "0")
        self.assertEqual(order[1], "LFE,FC,Ls,Rs,FL,FR")
        self.calibrate([left[-ace.N:]], 0x1, "--coded-stream", "0", "--timeline", "movie", ambiguous=True)

    def test_reference_selects_decoder_and_four_pairs(self):
        if not self.caps.get("dts_native_ace_envelope_v1"):
            self.skipTest("requires both ACE host profiles")
        from verify_audio_tests import write_wave
        units = ace.profile_mix()
        entry = track(units, 0x0180a03f)
        movie, positions = mp4(pcm_track(), entry, fragmented=True, fragment_size=3)
        self.movie.write_bytes(movie)
        channels = ace.profile_reference()
        reference = self.raw.with_suffix(".wav")
        write_wave(reference, 48000, [channels[i] for i in (7, 0, 4, 1)], extensible=True, mask=0xc005)
        script = Path(__file__).resolve().parents[1] / "tools" / "dts_ace_order.py"
        data = subprocess.check_output([sys.executable, "-B", script, cli, self.movie, reference,
                                        "--select-profile", "--atol", "1e-6", "--coded-stream", "1"])
        calibration = json.loads(data)
        # All four candidates can decode. Only one explains the reference.
        self.assertCountEqual([r["status"] for r in calibration["profile_trials"]], ["verified"] + ["unmatched"] * 3)
        options = calibration["file_options"]
        self.inspect(self.movie, units, positions[1], *options, binding="external", roles=TEST_ORDER_514)
        pcm, rows = self.render(self.movie, *options, target="5.1.4")
        speakers = next(row["speakers"] for row in rows if row["type"] == "segment")
        planes = {s["name"]: p for s, p in zip(speakers, wave_planes(self.wav))}
        for role, expected in zip(TEST_ORDER_514[1:], channels):
            ace.compare(planes[role], expected, role)
        cuts = [(4 * ace.N - 1, 1), (ace.N - 31, 126), (0, 4 * ace.N)]
        self.check_ranges(self.movie, pcm, cuts, *options, target="5.1.4")

    def test_calibration_across_regrouping(self):
        units = ace.regrouped(4)
        # Include both sides of each regrouping in a different movie order.
        edits = ((3982, 260), (1981, 220), (6077, 67))
        source = replace(track(units, 0x0180a03f), edits=edits)
        movie, offsets = mp4(pcm_track(), source, movie_clock=48000, fragmented=True, fragment_size=4)
        self.movie.write_bytes(movie)
        signals = ace.regrouped_reference(4)
        edited = [[v for start, count in edits for v in p[start:start + count]] for p in signals]
        # FL, TFR and TBL in WAVE mask order. signals excludes the LFE.
        order = self.calibrate([edited[i] for i in (7, 4, 1)], 0xc001,
                               "--coded-stream", "1", "--timeline", "movie", "--fixed-slots")
        self.assertEqual(order[1], "LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR")
        opts = "--stream", "1", *order
        self.inspect(self.movie, units, offsets[1], *opts, binding="external", roles=TEST_ORDER_514)
        pcm, report = self.render(self.movie, *opts, target="5.1.4")
        segment, = (r for r in report if r["type"] == "segment")
        planes = {s["name"]: p for s, p in zip(segment["speakers"], wave_planes(self.wav))}
        for role, signal in zip(TEST_ORDER_514[1:], edited):
            ace.compare(planes[role], signal, role)
        self.check_ranges(self.movie, pcm, [(546, 1), (250, 20), (0, 547), (250, 20)], *opts, target="5.1.4")

    def test_calibrated_order_across_cli_and_edits(self):
        # Calibrate both timelines. Rendering follows the edit list, including
        # the last drained sample, then seeks across the splice.
        units = (ace.surround(4, False), ace.surround(4, True)) * 2
        self.raw.write_bytes(b"".join(units))
        edits = ((1007, 102), (3691, 405))
        entry = replace(track(units, 0x0180a03f), edits=edits)
        movie, offsets = mp4(pcm_track(), entry, movie_clock=48000, fragmented=True, fragment_size=2)
        self.movie.write_bytes(movie)
        pairs = [ace.expected(True, 2, i, repeat=2) for i in range(4)]
        reference = [pairs[3][0], pairs[1][1], pairs[0][0]]
        order = self.calibrate(reference, 0xc001, "--coded-stream", "1")
        edited = [plane[1007:1109] + plane[3691:] for plane in reference]
        movie_options = "--coded-stream", "1", "--timeline", "movie"
        partial = self.calibrate(edited[:1], 0x1, *movie_options, ambiguous=True)
        self.inspect(self.movie, units, offsets[1], "--stream", "1", *partial, binding="partial",
                     roles=["lfe", "centre"] + [None] * 6 + STEREO)
        self.reject_render(self.movie, "--stream", "1", *partial, target="5.1.4")
        combined = self.calibrate(edited[1:], 0xc000, *movie_options, "--ace-source-order", partial[1])
        self.assertEqual(combined, order)
        # The second excerpt starts at the edit boundary in output samples,
        # even though its first coded sample is 3,691.
        from verify_audio_tests import write_wave
        last = self.raw.with_name("last.wav")
        write_wave(last, 48000, [edited[2][102:]], extensible=True, mask=0x8000)
        excerpts = self.calibrate([p[:102] for p in edited[:2]], 0x4001, *movie_options,
                                  "--reference-start", "0", "--reference-window", "102", "mask", last)
        self.assertEqual(excerpts, order)
        opts = "--stream", "1", *combined
        _, frames = self.inspect(self.movie, units, offsets[1], *opts, binding="external", roles=TEST_ORDER_514)

        # Map every full-band signal directly from its analytic IMDCT.
        full, rows = self.render(self.raw, *order, target="5.1.4")
        segment, = (row for row in rows if row["type"] == "segment")
        planes = {s["name"]: p for s, p in zip(segment["speakers"], wave_planes(self.wav))}
        tones = [*ace.expected(False, 2, repeat=2), *(p for pair in pairs for p in pair)]
        for role, signal in zip(TEST_ORDER_514[1:], tones):
            ace.compare(planes[role], signal, role)

        # The stream tool also accepts the file inspector's long names.
        mapped = self.raw.with_suffix(".f32le")
        metadata = json.loads(subprocess.check_output(
            [cli, "streams", "decode", "dts-ace", self.raw, mapped,
             "--ace-source-order", ",".join(frames[0]["ace_coded_roles"])]))
        self.assertEqual(metadata["coded_speakers"], order[1].split(","))
        decoded = array("f", mapped.read_bytes())
        if sys.byteorder == "big":
            decoded.byteswap()
        for i, speaker in enumerate(frames[0]["ace_declared_speakers"]):
            self.assertEqual(list(decoded[i::10]), planes[speaker["name"]])

        pcm, _ = self.render(self.movie, *opts, target="5.1.4")
        expected = b"".join(clip(full, start, start + count, 10) for start, count in edits)
        self.assertEqual(pcm, expected)
        cuts = [(506, 1), (101, 3), (0, 2), (101, 3)]
        requests = self.check_ranges(self.movie, pcm, cuts, *opts, target="5.1.4")
        self.assertGreater(requests[0]["checkpoint_frame"], 0)

    def test_prediction_history_after_checkpoint_compaction(self):
        units = switching_pairs()
        self.raw.write_bytes(b"".join(units))
        opts = "--dts-ace-order", ",".join(TEST_ORDER_514)
        pcm, _ = self.render(self.raw, *opts, target="5.1.4")
        cuts = [(11 * ace.N, ace.N), (4 * ace.N - 5, 17), (0, 1), (11 * ace.N, ace.N)]
        requests = self.check_ranges(self.raw, pcm, cuts, *opts, "--max-checkpoints", "4", target="5.1.4")
        self.check_snapshot_reads(units, requests)

    def test_binaural_snapshot_reads_and_drain(self):
        self.require_binaural()
        units = switching_pairs()
        self.raw.write_bytes(b"".join(units))
        self.movie.write_bytes(mp4(track(units, 0x0180a03f, profile=3), fragmented=True, fragment_size=4)[0])
        end = len(units) * ace.N
        tail = end - BINAURAL_DELAY
        # Adjacent samples need different numbers of packets from the AU 8
        # checkpoint. The last two boundaries use decoder and renderer drain.
        edge = 9 * ace.N - BINAURAL_DELAY
        cuts = [(end - 1, 1), (edge - 1, 1), (edge, 1), (tail - ace.N - 1, 2),
                (tail - 1, 2), (tail, BINAURAL_DELAY), (0, 1), (edge, 1)]
        outputs = set()
        for entry in self.caps["binaural_filters"]:
            with self.subTest(filters=entry["name"]):
                filters = "--binaural-filters", entry["name"]
                pcm, report = self.render(self.raw, "--dts-ace-order", ",".join(TEST_ORDER_514),
                                          *filters, target="binaural")
                outputs.add(pcm)
                self.assertEqual(len(pcm), end * 8)
                drain, = (r for r in report if r["type"] == "tail")
                self.assertEqual((drain["start_sample"], drain["samples"]), (end, BINAURAL_DELAY + entry["length"] - 1))
                self.assertEqual(drain["written"], [dict(source_sample=tail, output_sample=tail, samples=BINAURAL_DELAY)])
                requests = self.check_ranges(self.movie, pcm, cuts, "--dts-ace-order", HINTS_514,
                                             "--max-checkpoints", "4", *filters, target="binaural")
                self.check_snapshot_reads(units, requests, BINAURAL_DELAY)
        self.assertEqual(len(outputs), len(self.caps["binaural_filters"]))

    def test_single_au_binaural_edits(self):
        self.require_binaural()
        units = pair()[:1]
        self.raw.write_bytes(units[0])
        full, _ = self.render(self.raw, target="binaural")
        # The first edit lies entirely in the filter drain. Then rewind
        # one sample before it and repeat the last sample in isolation.
        tail = ace.N - BINAURAL_DELAY
        edits = ((tail, BINAURAL_DELAY), (tail - 1, 2), (ace.N - 1, 1))
        expected = b"".join(clip(full, start, start + n, 2) for start, n in edits)
        entry = replace(track(units, 6), edits=edits)
        self.movie.write_bytes(mp4(entry, movie_clock=48000)[0])
        pcm, _ = self.render(self.movie, target="binaural")
        self.assertEqual(pcm, expected)
        self.check_ranges(self.movie, pcm, [(BINAURAL_DELAY - 1, 4), (0, BINAURAL_DELAY)], target="binaural")

    def test_binaural_rate_limit(self):
        self.require_binaural()
        units = pair(rate=44100)
        self.raw.write_bytes(b"".join(units))
        data, offsets = mp4(track(units, 6, profile=3, rate=44100), fragmented=True)
        self.movie.write_bytes(data)
        for path, positions in ((self.raw, [0, len(units[0])]), (self.movie, offsets[0])):
            self.inspect(path, units, positions, rate=44100)
            self.reject_render(path, target="binaural")

    def test_rem_row_order_and_source_order(self):
        units = ace.rem_frames()[:2] + (ace.surround(2, False, sync=False, set_code="10"),
                                       ace.surround(2, True, set_code="10"))
        movie, offsets = mp4(track(units, 0x3f), fragmented=True)
        self.movie.write_bytes(movie)
        mask = "--dts-bed-order", "mask"
        order = self.calibrate([ace.expected(True, 2, 1)[0] * 2], 0x1, "--coded-stream", "0")
        self.reject_render(self.movie, *order)
        self.reject_render(self.movie, *mask)
        self.inspect(self.movie, units, offsets[0], *order, *mask, binding="external", roles=SURROUND)
        pcm, _ = self.render(self.movie, *order, *mask)
        # Both sets have independent windows. The presentation inherits
        # its gain and signed matrix, whose coefficients rise across all four AUs.
        q = 23170 / 32768
        centre, = ace.expected(False, 2)
        fronts = ace.expected(True, 2, 1)
        for sign, front, plane in zip((1, -1), fronts, wave_planes(self.wav)):
            expected = [q * (x + sign * q * c) * (1 - .9978 ** (n + 1))
                        for n, (x, c) in enumerate(zip(front * 2, centre * 2))]
            ace.compare(plane, expected, sign)
        cuts = [(2047, 2), (1023, 2), (0, 1), (4095, 1)]
        self.check_snapshot_reads(units, self.check_ranges(self.movie, pcm, cuts, *order, *mask))

    def test_single_sample_mask_conflict(self):
        # A surround pair in udts has the same channel count as the front pair.
        self.movie.write_bytes(mp4(track(pair()[:1], 0x18))[0])
        self.invoke("inspect", self.movie, reject=True)
        self.reject_render(self.movie)

    def test_profile_three_layout_limits_and_empty_track(self):
        # The same stream is declared with two LFE positions or ten
        # full-band positions, both beyond the native ACE decoder.
        good = track(pair(), 6, profile=3)
        entries = [replace(good, samples=()), track(pair(), 0x10020, profile=3),
                   track(pair(), 0x7df, profile=3), good]
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                self.movie.write_bytes(mp4(*entries, fragmented=fragmented)[0])
                *unavailable, valid = rows(subprocess.check_output([cli, "tracks", self.movie]))
                self.assertEqual([r["diagnostic"]["status"] for r in unavailable], ["unsupported"] * 3)
                self.assertTrue(valid["codec_supported"])
                header, *_ = self.invoke("inspect", self.movie)
                self.assertEqual(header["stream"], 3)
                for index in range(3):
                    self.invoke("inspect", self.movie, "--stream", str(index), reject=True)

    def test_catalogue_probes_only_the_first_sample(self):
        sync, pred = pair()
        damaged = track((sync, pred[:-1]), 6)
        partial = track((ace.surround(2, False),), 0x3f)
        self.movie.write_bytes(mp4(pcm_track(), damaged, partial)[0])
        _, stereo, surround = rows(subprocess.check_output([cli, "tracks", self.movie]))
        self.assertEqual([(r["stream"], r["channels"], r["codec_supported"], r["scene_bound"])
                          for r in (stereo, surround)], [(1, 2, True, True), (2, 6, True, False)])
        self.invoke("inspect", self.movie, "--stream", "1", reject=True)
        # With an explicit MP4 stream, the entry identifies the Profile 2 reader.
        report = rows(subprocess.check_output([cli, "inspect", self.movie, "--stream", "2"]))
        frame, = (r for r in report if r["type"] == "frame")
        self.assertEqual(frame["ace_binding"], "partial")

    def test_auto_detection_and_shared_level_options(self):
        units = ace.static_frames(gains=(0, 54))
        self.raw.write_bytes(b"".join(units))
        reference, _ = self.render(self.raw, "--dts-drc", "low")
        for profile in (None, 2, 3):
            source = self.raw
            if profile:
                self.movie.write_bytes(mp4(track(units, 6, profile=profile))[0])
                source = self.movie
            subprocess.run([cli, "render", source, "--dts-drc", "low", "--target", "2.0",
                            "-o", self.wav, "--overwrite"], check=True)
            self.assertEqual(wav_payload(self.wav), reference)
            frames = [r for r in rows(self.report.read_text()) if r["type"] == "frame"]
            self.assertEqual([r["ace_object_gain"] for r in frames], [0, 0, 23170/32768, 23170/32768, 1])

    def test_catalogue_and_renderer_file_diagnostics(self):
        first, _ = pair()
        damaged = track((first + b'X',), 6)
        partial = track((ace.surround(2, False),), 0x3f)
        data, offsets = mp4(pcm_track(), damaged, partial, fragmented=True)
        self.movie.write_bytes(data)
        _, bad, _ = rows(subprocess.check_output([cli, "tracks", self.movie]))
        self.assertFalse(bad["codec_supported"])
        self.assertEqual(bad["diagnostic"]["status"], "invalid_data")
        self.assertEqual(bad["diagnostic"]["byte"], offsets[1][0] + len(first))
        result = self.invoke("render", self.movie, "--stream", "2", target="5.1", reject=True)
        error = json.loads(result.splitlines()[0])
        self.assertEqual((error["status"], error["au"], error["byte"]), (-5, 0, offsets[2][0]))

    def test_track_mask_resolves_ambiguous_header(self):
        # Identical AU bytes admit two metadata parses. Only the second
        # track's udts identifies the signal as a front centre channel.
        unit, planes, candidates = next(ace.ambiguous_layouts())
        self.raw.write_bytes(unit)
        self.invoke("inspect", self.raw, reject=True)
        for profile in (2, 3):
            data, offsets = mp4(*(track((unit,), mask, profile=profile) for mask, *_ in candidates))
            self.movie.write_bytes(data)
            for stream, role in enumerate(("top_rear_centre", "centre")):
                self.inspect(self.movie, (unit,), offsets[stream], "--stream", str(stream), roles=[role])
            pcm, _ = self.render(self.movie, "--stream", "1", target="5.1")
            ace.compare(wave_planes(self.wav)[2], planes[0], "centre")
            self.check_ranges(self.movie, pcm, [(0, ace.N)], "--stream", "1", target="5.1")

    def test_truncated_last_prediction(self):
        sync, pred = pair()
        units = sync, pred, sync, pred[:-1]
        self.raw.write_bytes(b"".join(units))
        for profile, fragmented in ((None, False), (2, False), (2, True), (3, False), (3, True)):
            with self.subTest(profile=profile, fragmented=fragmented):
                path = self.raw
                byte = sum(map(len, units[:-1]))
                if profile:
                    data, offsets = mp4(track(units, 6, profile=profile), fragmented=fragmented, fragment_size=2)
                    self.movie.write_bytes(data)
                    path, byte = self.movie, offsets[0][-1]
                    entry, = rows(subprocess.check_output([cli, "tracks", path]))
                    self.assertTrue(entry["codec_supported"])
                error = self.invoke("inspect", path, reject=True)
                diagnostic = json.loads(error.splitlines()[0])
                self.assertEqual((diagnostic["byte"], diagnostic["au"], diagnostic["sample"]), (byte, 3, 3 * ace.N))
                self.reject_render(path)

    def check_androidx_planes(self, full, report, coded):
        segment, = (r for r in report if r["type"] == "segment")
        speakers = [s["name"] for s in segment["speakers"]]
        self.assertCountEqual(speakers, TEST_ORDER_514)
        pcm = array("f", full)
        if sys.byteorder == "big":
            pcm.byteswap()
        for i, name in enumerate(speakers):
            plane = pcm[i::len(speakers)]
            expected = coded[TEST_ORDER_514.index(name)::len(speakers)]
            self.assertTrue(any(plane) and all(map(math.isfinite, plane)), name)
            self.assertTrue(plane.tobytes() == expected.tobytes(), f"wrong coded plane for {name}")

    def androidx_references(self, streams, data):
        targets = {"5.1.4": 10}
        if self.caps["scene_adapt_bed"]:
            targets.update({"2.0": 2, "5.1": 6, "7.1": 8})
        if self.caps["features"]["scene_binaural"]:
            targets["binaural"] = 2
        for prediction in ("uniform11", "unary21"):
            _, baseline = ace.decode(streams, data, prediction=prediction)
            yield prediction, "default", targets, baseline
            if self.caps.get("dts_native_ace_envelope_v1"):
                # The 5.1.4 output exposes all ten coded planes without a downmix.
                _, trial = ace.decode(streams, data, prediction=prediction, masking="envelope",
                                      refinement="per-bin-tail", partition="centered", lts="reuse")
                self.assertTrue(trial != baseline, f"unchanged AndroidX PCM with {prediction}")
                self.assertEqual(trial[::10].tobytes(), baseline[::10].tobytes(), "LFE changed with spectral profile")
                yield prediction, "envelope_v1", {"5.1.4": 10}, trial

    def test_androidx(self):
        if not androidx:
            self.skipTest("optional AndroidX elementary stream and Media3 dump")
        source, dump, streams = androidx
        data = ace.read_androidx(source)
        units, offsets = ace.androidx_units(data, dump)
        self.raw.write_bytes(data)
        partial = ["lfe", "centre"] + [None] * 8
        self.inspect(self.raw, units, offsets, binding="partial", roles=partial)
        self.reject_render(self.raw, target="5.1.4")

        # The sample identifies C and LFE only. Inject the synthetic fixture's
        # order to test routing without assuming the original pair identities.
        # Cuts span sync AUs 93/187, changed predictions 138/185 and EOF.
        edits = ((93 * ace.N - 7, 1103), (138 * ace.N - 31, 1721),
                 (185 * ace.N + 2, 2170), (233 * ace.N, ace.N))
        movies = []
        for fragmented in (False, True):
            entry = replace(track(units, 0x0180a03f), edits=edits if fragmented else (),
                            edit_version=int(fragmented))
            movie, positions = mp4(pcm_track(), entry, movie_clock=48000, fragmented=fragmented, fragment_size=187)
            path = self.movie.with_name("fragmented.mp4") if fragmented else self.movie
            path.write_bytes(movie)
            self.inspect(path, units, positions[1], "--stream", "1", binding="partial", roles=partial)
            movies.append((path, entry.edits))

        for prediction, profile, targets, coded in self.androidx_references(streams, data):
            for target, channels in targets.items():
                with self.subTest(prediction=prediction, profile=profile, target=target):
                    opts = ["--dts-ace-order", ",".join(TEST_ORDER_514), "--dts-ace-prediction", prediction]
                    if profile != "default":
                        opts.extend([SPECTRAL, profile])
                    if target not in ("5.1.4", "binaural"):
                        opts.append("--adapt-bed")
                    full, report = self.render(self.raw, *opts, target=target)
                    self.assertEqual(len(full), len(units) * ace.N * channels * 4)
                    if target == "5.1.4":
                        self.check_androidx_planes(full, report, coded)
                    for path, windows in movies:
                        # Use just three singly identified pairs against
                        # the fully specified raw-stream reference.
                        options = ["--dts-ace-order", HINTS_514, *opts[2:], "--stream", "1"]
                        pcm, _ = self.render(path, *options, target=target)
                        expected = (b"".join(clip(full, s, s + n, channels) for s, n in windows)
                                    if windows else full)
                        self.assertTrue(pcm == expected, f"sequential PCM mismatch for {path.name}")
                        count = len(pcm) // (4 * channels)
                        # Cover every sample out of order, including one repeat
                        # across a splice or sync frame, with a small snapshot cap.
                        a = (windows[0][1] if windows else 93 * ace.N) - 7
                        b = (sum(n for _, n in windows[:2]) if windows else 185 * ace.N) - 31
                        end = count - ace.N - 1
                        cuts = [(end, count - end), (a, b - a), (0, a), (b, end - b), (a, 61)]
                        requests = self.check_ranges(path, pcm, cuts, *options, "--max-checkpoints", "8",
                                                     target=target)
                        if not windows:
                            self.check_snapshot_reads(units, requests, BINAURAL_DELAY if target == "binaural" else 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli")
    parser.add_argument("--androidx", nargs=3, type=Path, metavar=("INPUT", "DUMP", "OOA_STREAMS"),
                        help="demuxed AndroidX DTS-UHD sample, Media3 extractor dump and ooa_streams")
    args = parser.parse_args()
    cli, androidx = args.cli, args.androidx
    unittest.main(argv=[sys.argv[0]])
