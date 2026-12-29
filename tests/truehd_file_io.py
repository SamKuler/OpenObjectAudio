# SPDX-License-Identifier: Apache-2.0
"""TrueHD file cursors on edited timelines, compared with linear raw-stream rendering."""
from array import array
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

from cli_tests import box, ebml, full, matroska_tracks, mkv_audio, mkv_block, words
from file_io import interval
from python_wrapper_tests import concatenate, polar_outputs, preload_sanitizer, wav_planes
from truehd_c_api import history96
from truehd_containers import (access_units, audible, clock, cut, edit_list, fourth_96k_cases,
                               interleave_ac3, matroska, mp4, segmented_track)
from truehd_eight import surround
from truehd_fourth import THREE, evolution, fourth, minor
from truehd_fragmented import COVERED_RUNS, covered_movie96, fragment, initialization, split_fragments
from truehd_native_rate import motion96
from truehd_probe import SMPTE_TIMESTAMP
from truehd_render import RAMP_64, points, timeline
from truehd_render_clock import WRAP, stream
from verify_audio import FloatWave


def splice(planes, spans):
    return [array("f", audible(p.tobytes(), spans, p.itemsize)) for p in planes]


class TruehdFileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        caps = lib.capabilities()
        if not caps["truehd_render"]:
            raise unittest.SkipTest("requires TrueHD object rendering")
        cls.binaural = caps["truehd_binaural"]
        # Two interrupted ramps, a restart at 320 and seven padding samples in the last AU.
        cls.data = timeline(last_extra=evolution(points("L", timing=RAMP_64), 16))
        cls.units = access_units(cls.data)

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.raw = self.source("objects.thd", self.data)
        self.index = self.work / "objects.idx"

    def source(self, name, data):
        path = self.work / name
        path.write_bytes(data)
        return path

    def reference(self, layout="5.1"):
        out = self.work / f"{layout}.wav"
        subprocess.run([cli, "render", self.raw, "--target", layout, "-o", out],
                       check=True, stdout=subprocess.DEVNULL)
        rows = map(json.loads, out.with_suffix(".wav.jsonl").read_text(encoding="utf-8").splitlines())
        segment, = (r for r in rows if r["type"] == "segment")
        self.assertEqual(segment["delay_samples"], 255 if layout == "binaural" else 0)
        planes = wav_planes(out)
        self.assertTrue(any(map(any, planes)))
        return [s["name"] for s in segment["channel_order"]], planes

    def consume(self, audio, expected, start=0, stop=None, size=47):
        """Read from the current position, allowing short delivery at any boundary."""
        end = len(expected[0])
        self.assertEqual(audio.frame_count, end)
        if stop is None:
            stop = end
        while start < stop:
            limit = min(size, stop - start)
            block = audio.read(limit)
            self.assertIsNotNone(block, f"early EOF at {start}")
            self.assertEqual(block.start_sample, start)
            self.assertTrue(0 < block.sample_count <= limit)
            self.assertEqual(list(block.planes), interval(expected, start, start + block.sample_count),
                             f"PCM at frame {start}")
            start += block.sample_count
        if stop == end:
            self.assertIsNone(audio.read(1))
            self.assertEqual(audio.frame_count, end)

    def test_elementary_and_smpte(self):
        stamped = self.source("带时码.mlp", SMPTE_TIMESTAMP + self.data)
        for path, layout in ((self.raw, "2.0"), (stamped, "7.1.4")):
            with self.subTest(layout=layout):
                track, = lib.probe(path).streams
                self.assertEqual((track.index, track.codec), (0, "truehd"))
                names, ref = self.reference(layout)
                self.assertEqual(len(ref[0]), 353)
                with lib.open(path, layout=layout) as audio:
                    self.assertEqual((audio.stream, audio.programme, audio.sample_rate), (0, 3, 48000))
                    self.assertEqual([s.name for s in audio.speakers], names)
                    self.consume(audio, ref, size=17)
                    self.assertEqual(audio.seek(sample=319), 319)
                    self.consume(audio, ref, 319)
                    self.assertEqual(audio.seek(seconds=54.75 / 48000), 54)
                    self.consume(audio, ref, 54, 97, size=1)
                    self.assertEqual(audio.seek(sample=353), 353)
                    self.assertIsNone(audio.read(11))

    def require_native_rates(self):
        if lib.io_abi < (1, 4) or lib.abi < (1, 111):
            self.skipTest("requires TrueHD speaker rate selection on file cursors")

    def headphone_reference(self, raw, frames, **options):
        if lib.io_abi < (1, 5) or not lib.can_render_truehd_binaural_96k():
            self.skipTest("requires 96 kHz TrueHD binaural file input")
        with lib.truehd_reader(layout="binaural", native_rates=True, **options) as reader:
            blocks = list(reader.decode([raw]))
        self.assertEqual(sum(b.source_frames for b in blocks), frames)
        # The first 295 samples are filter delay. The programme may start
        # in the drain block when the source is shorter than that delay.
        linear = interval(concatenate(blocks), 295, 295 + (frames + 1) // 2)
        self.assertTrue(all(any(p) for p in linear))
        return linear

    def test_angular_isf_profiles_share_only_the_source_index(self):
        self.require_native_rates()
        if lib.io_abi < (1, 8) or not lib.capabilities()["truehd_isf"]:
            self.skipTest("requires file profile selection and ISF matrices")
        from truehd_render_isf import ANGULAR, changing_stream
        # SR9.5.0.0 and two explicit LFE columns. The last control starts
        # after the major sync that rotates the source columns.
        timing = "metadata-48k"
        programmes = [changing_stream(3, controls, 2, timing) for controls in (ANGULAR, ANGULAR[::-1])]
        track = mkv_audio(b"A_TRUEHD", channels=8, rate=96000)
        # Each programme lasts 21 2/3 ms. A timestamp gap accompanies
        # the independent restart and is omitted from the joined PCM.
        source = self.source("rings.mka", matroska_tracks([track], [
            (1, 64 * i, data, 0) for i, (data, _, _) in enumerate(programmes)]))
        profiles = [("9.1.6", "ooa-isf-916-approx-v1"), ("9.1.6", "ooa-isf-overlap-v1")]
        if lib.can_render_truehd_binaural_96k():
            profiles.append(("binaural", "ooa-isf-reference-v1"))
        responses = []
        for index, (layout, profile) in enumerate(profiles):
            options = dict(layout=layout, native_profile=profile, native_rates=True, evolution_clock=timing)
            parts = []
            for raw, signals, _ in programmes:
                if layout == "binaural":
                    parts.append(self.headphone_reference(raw, 80 * len(signals), native_profile=profile,
                                                          evolution_clock=timing))
                else:
                    with lib.truehd_reader(**options) as reader:
                        parts.append(concatenate(reader.decode([raw])))
            split = len(parts[0][0])
            expected = [a + b for a, b in zip(*parts)]
            if layout != "binaural":
                responses.append(expected)
            options.update(index_path=self.index, segment="all")
            with self.subTest(profile=profile), lib.open(source, **options) as audio:
                self.assertEqual(audio.stats.index_reused, index != 0)
                self.consume(audio, expected)
                audio.seek(sample=109)
                self.consume(audio, expected, 109, 853)
            dst = self.work / f"{profile}.wav"
            lib.render_file(source, dst, start_sample=split - 32, frame_count=789, **options)
            self.assertEqual(wav_planes(dst), interval(expected, split - 32, split + 757))
        # Both profiles accept the same target and controls. Wides and top
        # sides distinguish signed redistribution from the 704 projection.
        for channel in (8, 9, 12, 13):
            self.assertNotEqual(responses[0][channel], responses[1][channel])

    def test_binaural_native_input_and_shared_index(self):
        extra = evolution(points("L", "R", lfe=True, snap=True), 0)
        cases = list(fourth_96k_cases(extra=extra))
        linear = self.headphone_reference(cases[0][1], 223)
        # The 90 kHz edits select [16,104), six silent samples,
        # [176,223) and [64,92) at 96 kHz. The laced MKV keeps [12,144).
        spans = {None: [(0, 112)], 90000: [(8, 52), 3, (88, 112), (32, 46)], 1000: [(6, 72)]}
        for name, data, signals, clock_rate in cases:
            with self.subTest(source=name):
                path = self.source(name, data)
                index = self.work / f"{name}.idx"
                options = dict(layout="binaural", native_rates=True, index_path=index)
                expected = splice(linear, spans[clock_rate])
                if clock_rate:
                    track, = lib.probe(path).streams
                    self.assertEqual(track.sample_rate, 96000)
                with lib.open(path, **options) as audio:
                    self.assertFalse(audio.stats.index_reused)
                    self.assertEqual((audio.sample_rate, audio.programme, audio.stats.preroll_frames), (48000, 3, 295))
                    self.assertEqual([s.name for s in audio.speakers], ["left_ear", "right_ear"])
                    self.consume(audio, expected, size=13)
                    self.assertEqual(audio.seek(seconds=41.75 / 48000), 41)
                    self.consume(audio, expected, 41, size=3)
                with self.assertRaises(ooa.Error) as disabled:
                    lib.open(path, layout="binaural", index_path=index)
                self.assertEqual(disabled.exception.status_name, "unsupported")
                with lib.open(path, layout="5.1", native_rates=True, index_path=index) as audio:
                    self.assertTrue(audio.stats.index_reused)
                    self.assertEqual((audio.sample_rate, audio.frame_count), (96000, len(signals)))
                    audio.seek(sample=len(signals) - 1)
                    self.assertEqual(audio.read(1).planes[0][0], signals[-1][1] / 2**23)
                dst = self.work / f"{name}.wav"
                result = lib.render_file(path, dst, start_sample=37, frame_count=27, **options)
                self.assertEqual((result.sample_rate, result.frame_count), (48000, 27))
                with FloatWave(dst) as wave:
                    self.assertEqual((wave.sample_rate, wave.channels, wave.frames), (48000, 2, 27))
                self.assertEqual(wav_planes(dst), interval(expected, 37, 64))

    def external_bank(self):
        if lib.io_abi < (1, 7) or lib.abi < (1, 134) or not self.binaural:
            self.skipTest("requires TrueHD external binaural file rendering")
        # Include taps on both sides of a filter block boundary. The right
        # impulse is a signed copy so the samples identify both ear banks.
        left = [0.0] * (16 * 257)
        left[0], left[256], left[-1] = 1, .125, -.25
        return left, [-.25 * tap for tap in left]

    def external_reference(self, raw, frames, delay, **options):
        with lib.truehd_reader(**options) as reader:
            linear = interval(concatenate(reader.decode([raw])), delay, delay + frames)
        self.assertGreater(max(map(abs, linear[0])), 1e-4)
        self.assertLess(max(abs(.25 * l + r) for l, r in zip(*linear)), 1e-6)
        return linear

    def test_external_filter_movie_clocks(self):
        bank = self.external_bank()
        raw, _ = covered_movie96("pcm")
        _, movie = covered_movie96("pcm", repeat=True)
        path = self.source("external.mp4", movie)
        # The same indexed movie has odd media cuts, three empty edits
        # and an AU with 17 valid samples. Only the 48 kHz bank decimates.
        for rate, frames, delay, runs in ((96000, 3137, 255, COVERED_RUNS["5.1"]),
                                          (48000, 1569, 295, COVERED_RUNS["binaural"])):
            options = dict(layout="binaural", external_filters=bank, binaural_sample_rate=rate,
                           native_rates=rate == 48000, evolution_clock="pcm")
            expected = splice(self.external_reference(raw, frames, delay, **options), runs)
            edge = runs[0] + runs[1][1] - runs[1][0]
            with self.subTest(rate=rate), lib.open(path, index_path=self.index, **options) as audio:
                self.assertEqual((audio.sample_rate, audio.stats.preroll_frames, audio.stats.index_reused),
                                 (rate, delay, rate == 48000))
                self.assertEqual([s.name for s in audio.speakers], ["left_ear", "right_ear"])
                self.consume(audio, expected, size=103)
                for pos in (edge - 3, 1, len(expected[0]) - 5):
                    self.assertEqual(audio.seek(seconds=(pos + .5) / rate), pos)
                    self.consume(audio, expected, pos, min(pos + 47, len(expected[0])), size=7)
            out = self.work / f"external-{rate}.wav"
            result = lib.render_file(path, out, index_path=self.index, start_sample=edge - 11,
                                     frame_count=59, **options)
            self.assertEqual((result.sample_rate, result.frame_count), (rate, 59))
            with FloatWave(out) as wave:
                self.assertEqual((wave.sample_rate, wave.channels, wave.frames), (rate, 2, 59))
            self.assertEqual(wav_planes(out), interval(expected, edge - 11, edge + 48))

    def test_external_filter_ownership_across_programmes(self):
        bank = self.external_bank()
        one = stream(24960)
        _, two = segmented_track(self.units)
        path = self.source("joined.mkv", matroska((0, one, 0), (700, two, 0)))
        options = dict(layout="binaural", external_filters=bank, binaural_sample_rate=48000)
        first = self.external_reference(one, 24960, 255, **options)
        second = self.external_reference(two, 560, 255, **options)
        expected = [a + b for a, b in zip(first, second)]
        # Keep the exact ctypes arrays alive and poison the caller's memory
        # after open. A new worker at the splice must use the cursor's copy.
        from ooa import io
        with patch.object(io, "_set_external_filters", wraps=io._set_external_filters) as bind, \
                lib.open(path, segment="all", **options) as audio:
            config = bind.call_args.args[0]
            config.binaural_left_acn[0] = config.binaural_right_acn[0] = float("nan")
            audio.seek(sample=24819)
            self.consume(audio, expected, 24819, 24900)
            self.assertGreater(audio.stats.checkpoints, 1)
            audio.seek(sample=24013)
            self.consume(audio, expected, 24013, 24090)
            audio.seek(sample=24935)
            self.consume(audio, expected, 24935, 25050)
            before = audio.stats.read_bytes
            polls = 0

            def stop():
                nonlocal polls
                polls += 1
                return polls == 5

            with self.assertRaises(ooa.Error) as cancelled:
                audio.seek(sample=1000, cancel=stop)
            self.assertEqual(cancelled.exception.status, -1000)
            self.assertGreater(audio.stats.read_bytes, before)
            self.consume(audio, expected, 25050)
            audio.seek(sample=24955)
            self.consume(audio, expected, 24955, 24980, size=3)

    def test_external_filter_requires_rate_and_abi(self):
        bank = self.external_bank()
        extra = evolution(points("L", "R", lfe=True, snap=True), 0)
        _, raw, _, _ = next(fourth_96k_cases(extra=extra))
        high = self.source("high.thd", raw)
        out = self.work / "external.wav"
        for path, rate, wrong, frames in ((self.raw, 48000, 96000, 353), (high, 96000, 48000, 223)):
            options = dict(layout="binaural", external_filters=bank, binaural_sample_rate=wrong,
                           index_path=self.work / f"{rate}.idx")
            with self.assertRaises(ooa.Error) as mismatch:
                lib.render_file(path, out, **options)
            self.assertEqual(mismatch.exception.status_name, "unsupported")
            self.assertFalse(out.exists())
            self.assertFalse(options["index_path"].exists())
            # The 96 kHz source is shorter than the filter delay. All its
            # valid samples come from the drain block on the native clock.
            valid = dict(layout="binaural", external_filters=bank, binaural_sample_rate=rate)
            linear = self.external_reference(path.read_bytes(), frames, 255, **valid)
            with lib.open(path, index_path=options["index_path"], **valid) as audio:
                self.assertEqual(audio.sample_rate, rate)
                self.consume(audio, linear)
            with self.assertRaises(ooa.Error) as mismatch:
                lib.open(path, **options)
            self.assertEqual(mismatch.exception.status_name, "unsupported")
        for field, version in (("abi", (1, 6)), ("core_abi", (1, 133))):
            with patch.object(lib._file_io, field, version):
                with self.assertRaises(ooa.Error) as refusal:
                    lib.render_file(self.raw, out, layout="binaural", external_filters=bank,
                                    binaural_sample_rate=48000)
                self.assertEqual(refusal.exception.status, -10)
                self.assertFalse(out.exists())

    def test_matroska_programme_selection_and_index(self):
        data, other = segmented_track(self.units)
        path = self.source("joined.mka", data)
        with lib.truehd_reader(layout="5.1") as reader:
            first = interval(concatenate(reader.decode([self.data])), 96, 353)
        with lib.truehd_reader(layout="5.1") as reader:
            second = splice(concatenate(reader.decode([other])), [(48, 304), (400, 560)])
        joined = [a + b for a, b in zip(first, second)]
        settings = dict(layout="5.1", index_path=self.index)
        for segment, expected, scanned in ((0, first, len(self.data)), (1, second, len(other)),
                                           ("all", joined, len(self.data) + len(other)), ("all", joined, 0)):
            with self.subTest(segment=segment, scan=scanned), lib.open(path, segment=segment, **settings) as audio:
                self.assertEqual((audio.programme, audio.stats.index_reused, audio.stats.scan_bytes),
                                 (3, not scanned, scanned))
                self.consume(audio, expected)
                for start in (len(expected[0]) - 1, 256, 0):
                    audio.seek(sample=start)
                    self.consume(audio, expected, start, min(start + 17, len(expected[0])))
        # A warm joined index must not opt a continuous caller into splicing.
        for segment, reason in ((None, "corrupt"), (2, "not_found")):
            with self.assertRaises(ooa.Error) as rejected:
                lib.open(path, segment=segment, **settings)
            self.assertEqual(rejected.exception.status_name, reason)
        with lib.open(path, segment=0, **settings) as audio:
            self.assertFalse(audio.stats.index_reused)
            self.consume(audio, first)
        dest = self.work / "join.wav"
        result = lib.render_file(path, dest, segment="all", start_sample=251, frame_count=14, **settings)
        self.assertEqual(result.frame_count, 14)
        self.assertEqual(wav_planes(dest), interval(joined, 251, 265))

    def test_matroska_segment_options(self):
        path = self.source("single.mka", matroska((0, self.data, 0)))
        out = self.work / "legacy.wav"
        with patch.object(lib._file_io, "abi", (1, 5)):
            with lib.open(path, layout="5.1") as audio:
                self.assertEqual(audio.frame_count, 353)
            with self.assertRaises(ooa.Error) as opening:
                lib.open(path, layout="5.1", segment=0)
            with self.assertRaises(ooa.Error) as export:
                lib.render_file(path, out, layout="5.1", segment="all")
            self.assertEqual((opening.exception.status, export.exception.status), (-10, -10))
            self.assertFalse(out.exists())
        for segment in (-1, True, 2**32, "first"):
            with self.assertRaises((TypeError, ValueError)):
                lib.open(path, layout="5.1", segment=segment)
        movie = self.source("single.mp4", mp4((self.units, 48000, None, 353)))
        for source in (self.raw, movie):
            with self.assertRaises(ooa.Error) as failure:
                lib.open(source, layout="5.1", segment=0)
            self.assertEqual(failure.exception.status_name, "invalid_argument")

    def test_matroska_segment_96k_projection(self):
        # The first programme starts before a clock wrap. Its short tail
        # precedes a fully discarded AU and a fresh zero-origin restart
        # whose length field and sync bytes span three Blocks.
        first = motion96((7, 11))
        extra = evolution(points("L", "R", lfe=True, snap=True), 9)
        _, last, _, _ = next(fourth_96k_cases(extra=extra))
        middle = fourth(THREE, 0, rate=1)
        track = mkv_audio(b"A_TRUEHD", channels=8, rate=96000, codec_delay_ns=31_250)
        path = self.source("odd.mkv", matroska_tracks([track], [
            (1, 0, access_units(first), 0, "ebml", None),
            (1, 40, middle, 833_333),
            (1, 90, last[:1], -72_917),
            (1, 91, [last[1:5], last[5:8]], 0, "xiph", None),
            (1, 91, last[8:], 0)]))
        for clock in ("pcm", "metadata-48k"):
            settings = dict(native_rates=True, evolution_clock=clock)
            with lib.truehd_reader(layout="5.1", **settings) as reader:
                a = concatenate(reader.decode([first]))
            with lib.truehd_reader(layout="5.1", **settings) as reader:
                b = concatenate(reader.decode([last]))
            room = [x[3:] + y[7:] for x, y in zip(a, b)]
            options = dict(segment="all", index_path=self.index, **settings)
            with lib.open(path, layout="5.1", **options) as audio:
                self.assertEqual((audio.sample_rate, audio.frame_count), (96000, 390))
                self.consume(audio, room, size=29)
            if not lib.can_render_truehd_binaural_96k():
                continue
            # Two independent 295-frame delays. Start the even grid again
            # after 177 valid samples, then trim to [2,89) and [4,112).
            a = self.headphone_reference(first, 177, evolution_clock=clock)
            b = self.headphone_reference(last, 223, evolution_clock=clock)
            ears = [x[2:] + y[4:] for x, y in zip(a, b)]
            with lib.open(path, layout="binaural", **options) as audio:
                self.assertTrue(audio.stats.index_reused)
                self.assertEqual((audio.sample_rate, audio.frame_count), (48000, 195))
                self.consume(audio, ears, size=3)
                self.assertEqual(audio.stats.preroll_frames, 2 * 295 + 2 + 4)
                for start in (86, 87, 194, 0, 195, 83):
                    audio.seek(sample=start)
                    self.consume(audio, ears, start, min(195, start + 13), size=7)
            dest = self.work / f"{clock}.wav"
            lib.render_file(path, dest, layout="binaural", start_sample=79, frame_count=32, **options)
            self.assertEqual(wav_planes(dest), interval(ears, 79, 111))

    def test_matroska_cross_programme_transaction(self):
        # Cancel after the next worker has read part of the second
        # programme, then continue past the first worker's input window.
        first = stream(3200)
        _, other = segmented_track(self.units)
        path = self.source("switch.mka", matroska((0, first, 0), (140, other, 0)))
        with lib.truehd_reader(layout="5.1") as reader:
            a = concatenate(reader.decode([first]))
        with lib.truehd_reader(layout="5.1") as reader:
            b = concatenate(reader.decode([other]))
        expected = [x + y for x, y in zip(a, b)]
        with lib.open(path, layout="5.1", segment="all") as audio:
            self.consume(audio, expected, 0, 29)
            before = audio.stats.read_bytes
            calls = 0

            def stop():
                nonlocal calls
                calls += 1
                return calls == 5

            with self.assertRaises(ooa.Error) as failure:
                audio.seek(sample=len(a[0]) + 500, cancel=stop)
            self.assertEqual(failure.exception.status, -1000)
            self.assertGreater(audio.stats.read_bytes, before)
            self.consume(audio, expected, 29)
        # Missing bindings in a different programme cannot be hidden by
        # exporting only a few samples, or replace a ready cursor on seek.
        unbound = fourth(THREE, 0) + minor(1, (1, 2, 3))
        path = self.source("unbound.mka", matroska((0, first, 0), (140, unbound, 0)))
        options = dict(layout="5.1", segment="all", index_path=self.index)
        with lib.open(path, **options) as audio:
            with self.assertRaises(ooa.Error) as failure:
                audio.seek(sample=len(a[0]))
            self.assertEqual(failure.exception.status_name, "binding_unresolved")
            block = audio.read(83)
            self.assertEqual(block.start_sample, 0)
            self.assertEqual(list(block.planes), interval(a, 0, block.sample_count))
        with self.assertRaises(ooa.Error) as failure:
            lib.render_file(path, self.work / "partial.wav", start_sample=len(a[0]), frame_count=1, **options)
        self.assertEqual(failure.exception.status_name, "binding_unresolved")
        self.assertFalse((self.work / "partial.wav").exists())
        # An earlier signals-only programme may be skipped in full. Even a
        # one-AU prefix must not force a render during format discovery.
        prefix = fourth(THREE, 0)
        path = self.source("prefix.mka", matroska((0, prefix, 0), (140, other, 0)))
        with lib.open(path, **options) as audio:
            with self.assertRaises(ooa.Error) as failure:
                audio.read(1)
            self.assertEqual(failure.exception.status_name, "binding_unresolved")
            audio.seek(sample=40)
            block = audio.read(97)
            self.assertEqual(block.start_sample, 40)
            self.assertEqual(list(block.planes), interval(b, 0, block.sample_count))

    def test_matroska_programme_tail_validation(self):
        # 80 samples of Block padding hide an invalid update in the final
        # AU. Exporting exactly the first programme reaches its own EOF.
        bad = timeline(last_extra=evolution(points("L"), 33))
        _, other = segmented_track(self.units)
        path = self.source("trim.mka", matroska((0, bad, 1_666_667), (90, other, 0)))
        for selection, count in ((0, 280), ("all", 280), ("all", 281)):
            with self.subTest(selection=selection, count=count):
                out = self.work / f"trim-{selection}-{count}.wav"
                with self.assertRaises(ooa.Error) as hidden:
                    lib.render_file(path, out, layout="5.1", segment=selection, frame_count=count)
                self.assertEqual(hidden.exception.status_name, "corrupt")
                self.assertFalse(out.exists())
        # A direct seek into the second programme starts a separate worker.
        with lib.open(path, segment="all", layout="5.1") as audio:
            self.assertEqual(audio.seek(sample=280), 280)
            block = audio.read(80)
            with lib.truehd_reader(layout="5.1") as reader:
                expected = concatenate(reader.decode([other]))
            self.assertEqual(list(block.planes), interval(expected, 0, block.sample_count))

    def test_matroska_export_starts_in_later_programme(self):
        # The first programme has objects with an unresolved activation
        # time. A range wholly in the second needs only its renderer.
        untimed = fourth(THREE, 0, extra=evolution(points("L"), None))
        _, other = segmented_track(self.units)
        path = self.source("untimed.mka", matroska((0, untimed, 0), (140, other, 0)))
        out = self.work / "second.wav"
        with self.assertRaises(ooa.Error) as rejected:
            lib.render_file(path, out, layout="5.1", segment="all", start_sample=39, frame_count=2)
        self.assertEqual(rejected.exception.status_name, "binding_unresolved")
        lib.render_file(path, out, layout="5.1", segment="all", start_sample=40, frame_count=77)
        with lib.truehd_reader(layout="5.1") as reader:
            expected = concatenate(reader.decode([other]))
        self.assertEqual(wav_planes(out), interval(expected, 0, 77))

    def test_matroska_empty_programme_order(self):
        # Both 40-frame programmes vanish. The bound one supplies the
        # speaker order regardless of its position in the source file.
        signals = fourth(THREE, 0)
        bound = fourth(THREE, 0, extra=evolution(points("R", "L", lfe=True, snap=True), 0))
        for first, second in ((signals, bound), (bound, signals)):
            path = self.source("empty.mka", matroska((0, first, 833_333), (140, second, 833_333)))
            with self.subTest(first_bound=first == bound), lib.open(path, layout="5.1", segment="all") as audio:
                self.assertEqual((audio.frame_count, audio.sample_rate, len(audio.speakers)), (0, 48000, 6))
                self.assertIsNone(audio.read(1))
                self.assertEqual(audio.seek(sample=0), 0)
                self.assertIsNone(audio.read(1))

    def test_interleaved_file_index(self):
        self.require_native_rates()
        raw, _ = covered_movie96("metadata-48k")
        data = interleave_ac3(raw)
        path = self.source("pair.thd+ac3", data)
        options = dict(native_rates=True, evolution_clock="metadata-48k")
        with lib.truehd_reader(layout="5.1", **options) as reader:
            expected = concatenate(reader.decode([raw]))
        with lib.open(path, layout="5.1", index_path=self.index, **options) as audio:
            self.assertEqual(audio.stats.scan_bytes, len(raw))
            self.consume(audio, expected)
        if self.binaural:
            ears = self.headphone_reference(raw, 3137, evolution_clock="metadata-48k")
            with lib.open(path, layout="binaural", index_path=self.index, **options) as audio:
                self.assertTrue(audio.stats.index_reused)
                for start in (1555, 3, 1568):
                    self.assertEqual(audio.seek(sample=start), start)
                    self.consume(audio, ears, start, min(start + 31, len(ears[0])), size=7)

    def test_ac3_companion_format_change(self):
        self.require_native_rates()
        raw, _ = covered_movie96("pcm")
        units = access_units(raw)
        first = interleave_ac3(b"".join(units[:39]))
        stereo = (Path(__file__).parent / "fixtures/ffmpeg/coupled_core.ac3").read_bytes()[:384]
        for replacement, status in ((stereo, "unsupported"), (b"", "corrupt")):
            with self.subTest(status=status):
                path = self.source("pair.thd+ac3", first + replacement + units[-1])
                with self.assertRaises(ooa.Error) as failure:
                    lib.open(path, layout="5.1", native_rates=True, evolution_clock="pcm", index_path=self.index)
                diagnostic = failure.exception.diagnostic
                self.assertEqual((failure.exception.status_name, diagnostic["stage"], diagnostic["byte"]),
                                 (status, "demux", len(first)))
                self.assertFalse(self.index.exists())

    def test_binaural_odd_movie_edits(self):
        raw = motion96((7, 11))
        # Both clocks are 96 kHz. Empty movie intervals [7,10) and
        # [15,16) yield one and zero headphone samples. The media cut
        # [5,6) also vanishes. The repeated final cut ends at source 177.
        edits = [(5, 7), (-1, 3), (9, 5), (-1, 1), (143, 80), (5, 1), (4, 9), (143, 80)]
        movie = mp4((access_units(raw), 96000, None, sum(n for _, n in edits)),
                    movie_clock=96000, elst=edit_list(*edits, version=1), rate=96000)
        path = self.source("odd.mov", movie.replace(b"isom", b"qt  ", 1))
        for clock in ("pcm", "metadata-48k"):
            linear = self.headphone_reference(raw, 177, evolution_clock=clock)
            expected = splice(linear, [(3, 6), 1, (5, 7), (72, 89), (2, 7), (72, 89)])
            options = dict(layout="binaural", native_rates=True, evolution_clock=clock, index_path=self.index)
            with self.subTest(clock=clock), lib.open(path, **options) as audio:
                self.assertEqual(audio.stats.index_reused, clock == "metadata-48k")
                self.consume(audio, expected, size=5)
                for pos in (28, 3, 22, 0):
                    audio.seek(sample=pos)
                    self.consume(audio, expected, pos, size=7)
        with self.assertRaises(ooa.Error) as ambiguous:
            lib.open(path, layout="binaural", native_rates=True, index_path=self.index)
        self.assertEqual(ambiguous.exception.status_name, "unsupported")

    def test_binaural_native_seek_and_rate_switch(self):
        # An odd restart wraps after the first AU. The last AU has 79
        # valid source samples. A fresh seek must also prime the FIR.
        raw = history96()
        ref = self.headphone_reference(raw, 17679)
        high = self.source("history.thd", raw)
        options = dict(layout="binaural", native_rates=True, index_path=self.index)
        with lib.open(high, **options) as audio:
            before = audio.stats.preroll_frames
            audio.seek(sample=8607)
            self.assertEqual(audio.stats.preroll_frames - before, 295 + 8607)
            self.consume(audio, ref, 8607)
            audio.seek(sample=55)
            self.consume(audio, ref, 55, 311)
        _, low = self.reference("binaural")
        with lib.open(self.raw, **options) as audio:
            self.assertFalse(audio.stats.index_reused)
            self.assertEqual(audio.stats.preroll_frames, 255)
            self.consume(audio, low)

    def test_native_rate_containers_and_index(self):
        self.require_native_rates()
        speakers = polar_outputs(ooa.Speaker)
        extra = evolution(points("L", "R", lfe=True, snap=True), 0)
        for name, data, signals, clock_rate in fourth_96k_cases(extra=extra):
            with self.subTest(source=name):
                path = self.source(name, data)
                index = self.work / f"{name}.idx"
                low, left, right = [array("f", (level / 2**23 for level in channel))
                                    for channel in zip(*signals)]
                silent = array("f", [0]) * len(signals)
                expected = [left, right, silent, low, silent, silent]
                # The default rate limit applies before scanning and on an index hit.
                dst = self.work / f"{name}.wav"
                with self.assertRaises(ooa.Error) as rejected:
                    lib.render_file(path, dst, layout="5.1", index_path=index)
                self.assertEqual(rejected.exception.status_name, "unsupported")
                self.assertFalse(dst.exists())
                self.assertFalse(index.exists())
                with lib.open(path, layout="5.1", native_rates=True, index_path=index) as audio:
                    self.assertEqual((audio.stream, audio.programme, audio.sample_rate), (0, 3, 96000))
                    self.assertFalse(audio.stats.index_reused)
                    self.assertGreater(audio.stats.scan_bytes, 0)
                    self.consume(audio, expected, size=19)
                    # MP4 replays the first AU after six silent frames and the short tail.
                    start = 89 if clock_rate == 90000 else 79
                    self.assertEqual(audio.seek(seconds=(start + .75) / 96000), start)
                    self.consume(audio, expected, start, size=7)
                with self.assertRaises(ooa.Error) as rejected:
                    lib.open(path, layout="5.1", index_path=index)
                self.assertEqual(rejected.exception.status_name, "unsupported")

                # Reuse the byte map with the active planes at the end of a 64-output array.
                wide = [silent] * 61 + [low, left, right]
                with lib.open(path, layout=speakers, native_rates=True, index_path=index) as audio:
                    self.assertTrue(audio.stats.index_reused)
                    self.assertEqual((audio.stats.scan_bytes, audio.sample_rate, audio.speakers), (0, 96000, speakers))
                    audio.seek(sample=len(signals) - 1)
                    self.consume(audio, wide, len(signals) - 1)
                    audio.seek(sample=0)
                    self.consume(audio, wide, size=80)
                result = lib.render_file(path, dst, layout="5.1", native_rates=True, index_path=index,
                                         start_sample=67, frame_count=len(signals) - 67)
                self.assertEqual((result.sample_rate, result.frame_count), (96000, len(signals) - 67))
                with FloatWave(dst) as wave:
                    self.assertEqual((wave.sample_rate, wave.channels, wave.frames), (96000, 6, len(signals) - 67))
                self.assertEqual(wav_planes(dst), interval(expected, 67, len(signals)))

    def test_native_rate_clock_across_edits(self):
        self.require_native_rates()
        raw = motion96((7, 11))
        # Play the interrupted ramp through the short AU, insert six samples
        # of silence, then revisit its onset. Edits use 48 kHz movie ticks.
        edits = edit_list((144, 48), (-1, 3), (32, 52))
        movie = self.source("ramp.mp4", mp4((access_units(raw), 96000, None, 103), elst=edits, rate=96000))
        for clock, first, second in (("pcm", 39, 155), ("metadata-48k", 46, 166)):
            options = dict(layout="5.1", native_rates=True, evolution_clock=clock)
            with lib.truehd_reader(**options) as reader:
                linear = concatenate(reader.decode([raw]))
            self.assertEqual([next(i for i, v in enumerate(p) if v) for p in linear[:2]], [first, second])
            expected = splice(linear, [(144, 177), 6, (32, 136)])
            with self.subTest(clock=clock), lib.open(movie, index_path=self.index, **options) as audio:
                self.assertEqual(audio.stats.index_reused, clock == "metadata-48k")
                self.consume(audio, expected, size=11)
                for start in (32, 38, second - 145, 0):
                    audio.seek(sample=start)
                    self.consume(audio, expected, start)
                dst = self.work / f"{clock}.wav"
                lib.render_file(movie, dst, start_sample=9, frame_count=106, index_path=self.index, **options)
                self.assertEqual(wav_planes(dst), interval(expected, 9, 115))
        # Reusing the index must not inherit a preceding renderer's clock policy.
        with self.assertRaises(ooa.Error) as rejected:
            lib.open(movie, layout="5.1", native_rates=True, index_path=self.index)
        self.assertEqual(rejected.exception.status_name, "unsupported")
        self.assertEqual(rejected.exception.diagnostic["byte"], 0)

    def test_fragmented_coverage_and_headphone_preroll(self):
        self.require_native_rates()
        headphones = lib.io_abi >= (1, 5) and lib.can_render_truehd_binaural_96k()
        for clock in ("pcm", "metadata-48k"):
            # The file carries each swap twice. Its continuous reference
            # schedules each only once at the same absolute sample.
            raw, _ = covered_movie96(clock)
            _, movie = covered_movie96(clock, repeat=True)
            path = self.source(f"{clock}.mp4", movie)
            index = self.work / f"{clock}.idx"
            for layout in (["5.1", "binaural"] if headphones else ["5.1"]):
                with self.subTest(clock=clock, layout=layout):
                    options = dict(layout=layout, native_rates=True, evolution_clock=clock)
                    ears = layout == "binaural"
                    if ears:
                        linear = self.headphone_reference(raw, 3137, evolution_clock=clock)
                    else:
                        with lib.truehd_reader(**options) as reader:
                            linear = concatenate(reader.decode([raw]))
                    runs = COVERED_RUNS[layout]
                    expected = splice(linear, runs)
                    first, (coded, limit) = runs[:2]
                    edge = first + limit - coded
                    with lib.open(path, index_path=index, **options) as audio:
                        self.assertEqual(audio.stats.index_reused, ears)
                        # The first interval begins mid-ramp. Prepare its
                        # source history independently of the empty edit.
                        before = audio.stats.preroll_frames
                        self.assertEqual(audio.seek(sample=first), first)
                        self.assertEqual(audio.stats.preroll_frames - before, coded + (295 if ears else 0))
                        self.consume(audio, expected, first, edge + 9)
                        for pos in (len(expected[0]) - 1, edge - 1, 0):
                            audio.seek(sample=pos)
                            self.consume(audio, expected, pos, size=29)
                    # Concatenating adjacent file exports across the first
                    # backwards edit must reproduce a single uninterrupted WAVE.
                    output = self.work / f"{clock}-{layout}.wav"
                    subprocess.run([cli, "render", path, "--target", layout, "--evolution-clock", clock,
                                    "-o", output], check=True, capture_output=True)
                    self.assertEqual(wav_planes(output), expected)
                    parts = []
                    for start, count in ((0, edge), (edge, len(expected[0]) - edge)):
                        part = self.work / f"{clock}-{layout}-{start}.wav"
                        lib.render_file(path, part, start_sample=start, frame_count=count, index_path=index, **options)
                        parts.append(wav_planes(part))
                    self.assertEqual([a + b for a, b in zip(*parts)], expected)

            # The movie ends in a replay, well before the coded tail.
            # A one-tick overrun must still point to the first announcement
            # in AU 12, even after the repeat in AU 28 and an edit replay.
            raw, invalid = covered_movie96(clock, tail_delta=1, repeat=True)
            bad = self.source(f"late-{clock}.mp4", invalid)
            dest = self.work / f"late-{clock}.wav"
            with self.assertRaises(ooa.Error) as rejected:
                lib.render_file(bad, dest, layout="5.1", native_rates=True, evolution_clock=clock)
            self.assertEqual(rejected.exception.status_name, "unsupported")
            self.assertEqual(rejected.exception.diagnostic["byte"], sum(map(len, access_units(raw)[:12])))
            self.assertFalse(dest.exists())

    def test_native_rate_missing_offset_and_wrong_duration_clock(self):
        self.require_native_rates()
        extra = evolution(points("L", snap=True), None)
        self.raw.write_bytes(fourth(THREE, 0, rate=1, values=(64, -96, 32), steps=(14,)*3, extra=extra))
        options = dict(layout="5.1", native_rates=True)
        with self.assertRaises(ooa.Error) as strict:
            lib.open(self.raw, **options)
        self.assertEqual(strict.exception.status_name, "binding_unresolved")
        expected = [array("f", [v]) * 80 for v in (-96/512, 0, 0, 0, 0, 0)]
        with lib.open(self.raw, assume_au_offset=True, **options) as audio:
            self.consume(audio, expected)
        assumed = self.work / "assumed.wav"
        lib.render_file(self.raw, assumed, assume_au_offset=True, **options)
        self.assertEqual(wav_planes(assumed), expected)

        # The first duration covers [7,155) in PCM frames. The other clock
        # breaks continuity when the second AU supplies its first event.
        raw = motion96((7, 11), durations=(148, 149), ramp_ticks=8)
        self.raw.write_bytes(raw)
        dst = self.work / "invalid.wav"
        with self.assertRaises(ooa.Error) as failure:
            lib.render_file(self.raw, dst, evolution_clock="metadata-48k", index_path=self.index, **options)
        self.assertEqual(failure.exception.status_name, "unsupported")
        self.assertEqual(failure.exception.diagnostic["byte"], len(access_units(raw)[0]))
        self.assertFalse(dst.exists())
        self.assertFalse(self.index.exists())

    def test_equal_width_layouts(self):
        # The two 14-channel targets have different speaker pairs at columns 8 and 10.
        for layout, point, column in (("7.1.6", "Tsl", 10), ("9.1.4", "Lw", 8)):
            with self.subTest(layout=layout):
                metadata = evolution(points(point, "Tbr", snap=True), 0)
                self.raw.write_bytes(fourth(THREE, 0, values=(64, 96, -32), steps=(14,) * 3, extra=metadata))
                row = [0.] * 14
                row[column], row[-1] = 96 / 512, -32 / 512
                with lib.open(self.raw, layout=layout) as audio:
                    self.consume(audio, [array("f", [value]) * 40 for value in row])

    def test_custom_layout_index_and_range(self):
        from ooa import render
        if not hasattr(render, "POLAR_PROFILE"):
            self.skipTest("installed Python package predates physical file and TrueHD targets")
        speakers = polar_outputs(ooa.Speaker)
        if lib.io_abi < (1, 3) or lib.abi < (1, 107):
            with self.assertRaises(ooa.Error) as unavailable:
                lib.open(self.raw, layout=speakers, index_path=self.index)
            self.assertEqual(unavailable.exception.status, -10)
            self.assertFalse(self.index.exists())
            return
        with lib.truehd_reader(layout=speakers) as reader:
            expected = concatenate(reader.decode([self.data]))
        self.assertEqual(len(expected[0]), 353)
        self.assertTrue(any(expected[-1]) and any(expected[-2]))
        self.assertTrue(any(expected[-3]))  # LFE
        self.assertFalse(any(expected[0]))  # LFE2
        # The first cursor builds an index. Opening it in a different speaker
        # order must reuse only the index, not the original renderer.
        supplied = list(speakers)
        with lib.open(self.raw, layout=supplied, index_path=self.index) as audio:
            supplied.clear()
            self.assertFalse(audio.stats.index_reused)
            self.assertEqual((audio.layout, audio.speakers), (speakers, speakers))
            self.consume(audio, expected, size=11)
            for start in (319, 55, 0):
                audio.seek(sample=start)
                self.consume(audio, expected, start)
        with lib.open(self.raw, layout=speakers[::-1], index_path=self.index) as audio:
            self.assertTrue(audio.stats.index_reused)
            self.assertEqual(audio.speakers, speakers[::-1])
            audio.seek(sample=87)
            self.consume(audio, expected[::-1], 87)
        out = self.work / "custom.wav"
        result = lib.render_file(self.raw, out, layout=speakers, start_sample=111, frame_count=237, index_path=self.index)
        self.assertEqual((result.speakers, result.sample_rate, result.frame_count), (speakers, 48000, 237))
        self.assertEqual(wav_planes(out), interval(expected, 111, 348))

    def test_matroska_selection_delay_and_packed_units(self):
        tracks = [mkv_audio(b"A_TRUEHD", channels=8, language="eng"),
                  mkv_audio(b"A_TRUEHD", channels=8, language="jpn", default=False, codec_delay_ns=2_000_000)]
        # CodecDelay and negative DiscardPadding overlap. Three AUs share the final packet.
        blocks = [(1, 0, surround(), 0), (2, 0, self.units[:6], -1_000_000, "ebml", 5),
                  (2, 5, b"".join(self.units[6:]), 0)]
        path = self.source("tracks.mkv", matroska_tracks(tracks, blocks))
        self.assertEqual([(s.index, s.codec, s.language) for s in lib.probe(path).streams],
                         [(0, "truehd", "eng"), (1, "truehd", "jpn")])
        self.assertEqual(lib.probe(path, stream=1).programmes, ())
        _, ref = self.reference()
        with lib.open(path, stream=1, programme=3, layout="5.1", index_path=self.index) as audio:
            self.assertEqual((audio.stream, audio.programme), (1, 3))
            self.consume(audio, interval(ref, 96, 353))
        # A cached selection must not resolve ambiguity or supply another stream's presentation.
        for choice in ({}, {"stream": 0}, {"stream": 1, "programme": 1}):
            with self.subTest(choice=choice), self.assertRaises(ooa.Error):
                lib.open(path, layout="5.1", index_path=self.index, **choice)

    def test_container_errors_before_index_publication(self):
        first = self.units[0]
        track = mkv_audio(b"A_TRUEHD", channels=8)
        # An AU covers 40 samples. 1 ms at 48 kHz would remove 48.
        padded = matroska_tracks([track], [(1, 0, first, 1_000_000)])
        short = matroska_tracks([track], [(1, 0, first[:-1], 0)])
        past_end = mp4((self.units, 48000, 400, 80))
        for name, data, status, offset in (
                ("padding", padded, "corrupt", padded.index(mkv_block(1, 0, first))),
                ("short", short, "corrupt", short.index(first[:-1])),
                ("edit", past_end, "corrupt", None)):
            with self.subTest(name=name):
                path = self.source(name, data)
                with self.assertRaises(ooa.Error) as caught:
                    lib.open(path, layout="5.1", index_path=self.index)
                d = caught.exception.diagnostic
                self.assertEqual((caught.exception.status_name, d["stage"], d["byte"]),
                                 (status, "demux", offset))
                self.assertFalse(self.index.exists())

    def test_access_units_split_across_packets(self):
        # Packets end inside the length field of AU 1, inside AU 4 and inside
        # AU 7. Seeks restore states on AU boundaries.
        starts = [sum(map(len, self.units[:i])) for i in range(len(self.units))]
        pieces, frames = cut(self.data, starts[1] + 1, starts[4] + 300, starts[7] + 400)
        mkv = self.source("split.mkv", matroska(*[(t, p, 0) for t, p in zip(clock(frames), pieces)]))
        movie = self.source("split.mp4", mp4((pieces, 48000, None, 360, frames)))
        parts, _ = cut(self.data, starts[1] + 1, starts[1] + 8, starts[7] + 10, starts[7] + 40)
        split = self.source("timed.mp4", mp4((parts, 10000, None, 360, [50, 30, 215, 25, 40])))
        _, ref = self.reference()
        for path in (mkv, movie, split):
            with self.subTest(source=path.name), lib.open(path, layout="5.1") as audio:
                self.consume(audio, ref, size=29)
                self.assertEqual(audio.seek(sample=170), 170)
                self.consume(audio, ref, 170)
                self.assertEqual(audio.seek(sample=41), 41)
                self.consume(audio, ref, 41, 90, size=13)

    def test_laced_gap_and_binaural_drain(self):
        u = self.units
        path = self.source("gap.mka", matroska((0, u[:3], 1_000_000, "xiph", 3),
                                               (3, u[3:8], -2_000_000, "fixed", 4), (7, u[8], 0)))
        for layout in (["5.1", "binaural"] if self.binaural else ["5.1"]):
            with self.subTest(layout=layout):
                names, ref = self.reference(layout)
                # The second range is entirely in the 255-frame delayed tail on headphones.
                expected = splice(ref, [(0, 72), (216, 353)])
                self.assertTrue(any(any(p[72:]) for p in expected))
                with lib.open(path, layout=layout) as audio:
                    self.assertEqual([s.name for s in audio.speakers], names)
                    self.consume(audio, expected, size=31)
                    audio.seek(sample=71)
                    self.consume(audio, expected, 71, size=256)
                    audio.seek(sample=208)
                    self.consume(audio, expected, 208)

    def test_mov_track_clock_and_index_selection(self):
        # Each packet packs three AUs. The second edit starts at media tick
        # 135 (PCM sample 72) and lasts 264 movie ticks at 48 kHz.
        movie = mp4((self.units, 48000, 25, 160), (self.units, 90000, 72, 264), group=3)
        movie = movie.replace(b"isom", b"qt  ", 1)
        # QuickTime language 0 on the first track, packed ISO 'jpn' on the second.
        movie = movie.replace(full("mdhd", words(0, 0, 90000, 675, 0)),
                              full("mdhd", words(0, 0, 90000, 675, 0x2a0e0000)))
        path = self.source("tracks.mov", movie)
        self.assertEqual([(s.index, s.language, s.sample_rate, s.channels) for s in lib.probe(path).streams],
                         [(0, "eng", 48000, 8), (1, "jpn", 48000, 8)])
        _, ref = self.reference()
        for stream, first, end, reused in ((0, 25, 185, False), (1, 72, 336, False), (1, 72, 336, True)):
            with self.subTest(stream=stream, reused=reused):
                expected = interval(ref, first, end)
                with lib.open(path, layout="5.1", stream=stream, index_path=self.index) as audio:
                    self.assertEqual((audio.stream, audio.stats.index_reused), (stream, reused))
                    self.consume(audio, expected)
                    audio.seek(sample=119 - first)
                    self.consume(audio, expected, 119 - first, size=11)
                if not reused:
                    out = self.work / f"selected-{stream}.wav"
                    subprocess.run([cli, "render", path, "--stream", str(stream), "--target", "5.1", "-o", out],
                                   check=True, stdout=subprocess.DEVNULL)
                    self.assertEqual(wav_planes(out), expected)

    def test_mp4_replay_empty_edits_and_range_export(self):
        # Each occurrence of the last 60 coded samples loses seven padding frames.
        edits = edit_list((-1, 5), (300, 60), (-1, 5), (40, 60), (-1, 2), (300, 60), (-1, 7), version=1)
        movie = mp4((self.units, 48000, None, 199), elst=edits)
        # Both back-references point into AUs cut across samples. The
        # initial one-byte sample splits the major sync's length field.
        pieces, frames = cut(self.data, 1, len(self.units[0]) + 1, sum(map(len, self.units[:7])) + 8)
        split = mp4((pieces, 48000, None, 199, frames), elst=edits)
        fragments = initialization(movie) + b"".join(
            fragment(i + 1, (1, i * 120, self.units[i*3:i*3+3])) for i in range(3))
        names, ref = self.reference("7.1.4")
        expected = splice(ref, [5, (300, 353), 5, (40, 100), 2, (300, 353), 7])
        # A skippable box can move ftyp past the initial 2 KiB. Fragment offsets are moof-relative.
        prefixed = box("zzzz", bytes(4096)) + fragments
        for name, data in (("plain", movie), ("split", split), ("fragmented", fragments), ("prefixed", prefixed),
                           ("split-fragments", split_fragments(self.units, edits=edits))):
            with self.subTest(name=name):
                path = self.source(f"{name}.mp4", data)
                if name in ("prefixed", "split"):
                    linear = self.work / f"{name}-cli.wav"
                    subprocess.run([cli, "render", path, "--target", "7.1.4", "-o", linear],
                                   check=True, stdout=subprocess.DEVNULL)
                    self.assertEqual(wav_planes(linear), expected)
                dst = self.work / f"{name}.wav"
                index = self.work / f"{name}.idx"
                with lib.open(path, layout="7.1.4", index_path=index) as audio:
                    self.consume(audio, expected, size=9)
                    audio.seek(sample=56)
                    self.consume(audio, expected, 56, 65)
                    result = lib.render_file(path, dst, layout="7.1.4", index_path=index,
                                             start_sample=56, frame_count=125)
                    self.assertEqual((result.sample_rate, result.frame_count), (48000, 125))
                    self.assertEqual([s.name for s in result.speakers], names)
                    self.assertEqual(wav_planes(dst), interval(expected, 56, 181))
                    self.consume(audio, expected, 65)
                with lib.open(path, layout="7.1.4", index_path=index) as audio:
                    self.assertTrue(audio.stats.index_reused)
                    audio.seek(sample=122)
                    self.consume(audio, expected, 122)
                before = set(self.work.iterdir())
                with self.assertRaises(ooa.Error):
                    lib.render_file(path, self.work / "short.wav", layout="7.1.4", start_sample=180, frame_count=6)
                self.assertEqual(set(self.work.iterdir()), before)

    def test_duration_checked_on_coded_clock_after_seek(self):
        from ooa import render
        if not hasattr(render, "POLAR_PROFILE") or lib.io_abi < (1, 3) or lib.abi < (1, 107):
            self.skipTest("requires a custom TrueHD target")
        speakers = polar_outputs(ooa.Speaker)
        with lib.truehd_reader(layout=speakers) as reader:
            ref = concatenate(reader.decode([timeline()]))
        edits = edit_list((0, 98), (-1, 4), (300, 60), (55, 32))
        expected = splice(ref, [(0, 98), 4, (300, 353), (55, 87)])
        # The payload starts at 87. All 266 valid frames remain covered,
        # independent of silence, skipped samples and repeated edits.
        for duration in (266, 265, 274):
            units = access_units(timeline(second_duration=duration))
            path = self.source("interval.mp4", split_fragments(units, edits=edits))
            with self.subTest(duration=duration), lib.open(path, layout=speakers) as audio:
                self.consume(audio, expected, 0, 103, size=21)
                if duration == 266:
                    for start in (154, 54, 108):
                        audio.seek(sample=start)
                        self.consume(audio, expected, start, size=19)
                else:
                    # One sample short, or beyond the nominal end. Neither
                    # the edit nor the final seek can conceal the failure.
                    with self.assertRaises(ooa.Error) as failure:
                        audio.seek(sample=audio.frame_count)
                    self.assertEqual(failure.exception.status_name, "unsupported")
                    self.assertEqual(failure.exception.diagnostic["byte"], sum(map(len, units[:2])))
                    self.consume(audio, expected, 103, 112)

    def test_repeated_edits_share_coded_pcm(self):
        # These windows span the split length field and the shortened final AU.
        # The audible cursor advances through silence while both stay reusable.
        edits = edit_list(*([(300, 60), (-1, 3), (40, 72)] * 5), version=1)
        movie = self.source("loops.mp4", split_fragments(self.units, edits=edits))
        for layout in (["5.1", "binaural"] if self.binaural else ["5.1"]):
            with self.subTest(layout=layout):
                _, ref = self.reference(layout)
                expected = splice(ref, [(300, 353), 3, (40, 112)] * 5)
                with lib.open(movie, layout=layout) as audio:
                    self.consume(audio, expected, 0, 128, size=17)
                    before = audio.stats
                    self.consume(audio, expected, 128, 639, size=29)
                    self.assertEqual(audio.stats.read_bytes, before.read_bytes)
                    self.assertEqual(audio.stats.preroll_frames, before.preroll_frames)
                    self.consume(audio, expected, 639)

    def test_failed_and_cancelled_seeks_preserve_pcm(self):
        _, ref = self.reference()
        with lib.open(self.raw, layout="5.1") as audio:
            self.consume(audio, ref, 0, 97)
            with self.assertRaises(ooa.Error):
                audio.seek(sample=354)
            self.consume(audio, ref, 97, 103)
            with self.assertRaises(ooa.Error) as cancelled:
                audio.seek(sample=352, cancel=lambda: True)
            self.assertEqual(cancelled.exception.status, -1000)
            self.consume(audio, ref, 103)

    def test_failed_preroll_and_sticky_render_error(self):
        # A valid final FBA restart carries an object update without a sample offset.
        bad = timeline(last_extra=evolution(points("L"), None))
        source = self.source("untimed.mlp", SMPTE_TIMESTAMP + bad)
        offset = sum(map(len, self.units[:-1]))
        _, ref = self.reference()
        with lib.open(source, layout="5.1") as audio:
            self.consume(audio, ref, 0, 97)
            with self.assertRaises(ooa.Error) as seek:
                audio.seek(sample=352)
            self.assertEqual(seek.exception.status_name, "binding_unresolved")
            self.assertEqual(seek.exception.diagnostic["byte"], offset)
            self.consume(audio, ref, 97, 320)
            for _ in range(2):
                with self.assertRaises(ooa.Error) as read:
                    audio.read(80)
                self.assertEqual(read.exception.status_name, "binding_unresolved")
                self.assertEqual(read.exception.diagnostic["byte"], offset)
            audio.seek(sample=79)
            self.consume(audio, ref, 79, 101)

    def test_update_after_short_final_au_prevents_publication(self):
        # The pending update starts on the first discarded frame. Only renderer finish can detect it.
        self.raw.write_bytes(timeline(last_extra=evolution(points("L"), 33)))
        before = set(self.work.iterdir())
        with self.assertRaises(ooa.Error) as failure:
            lib.render_file(self.raw, self.work / "late.wav", layout="5.1")
        self.assertEqual(failure.exception.status_name, "corrupt")
        self.assertEqual(failure.exception.diagnostic["byte"], sum(map(len, self.units[:-1])))
        self.assertEqual(set(self.work.iterdir()), before)

    def test_partial_terminal_seek_checks_pending_updates(self):
        self.raw.write_bytes(timeline(last_extra=evolution(points("L", snap=True), 32)))
        _, ref = self.reference()
        bad = self.source("late.thd", timeline(last_extra=evolution(points("L"), 33)))
        with lib.open(bad, layout="5.1") as audio:
            self.consume(audio, ref, 0, 97)
            # A zero-count prepare at the start of the 33-sample final AU
            # must fail before replacing the active cursor. Retrying it on
            # the same index must not reuse an unverified terminal block.
            for _ in range(2):
                with self.assertRaises(ooa.Error) as failure:
                    audio.seek(sample=320)
                self.assertEqual(failure.exception.status_name, "corrupt")
                self.assertEqual(failure.exception.diagnostic["byte"], sum(map(len, self.units[:-1])))
            self.consume(audio, ref, 97, 320)

        with lib.open(self.raw, layout="5.1") as audio:
            audio.seek(sample=320)
            self.consume(audio, ref, 320, 352, size=1)
            self.assertEqual(audio.read(1).planes[0][0], -96/512)
            self.assertIsNone(audio.read(1))

    def test_edits_cannot_hide_an_error_at_final_drain(self):
        units = access_units(timeline(last_extra=evolution(points("L"), 33)))
        for edits, length in (([(-1, 4), (15, 6)], 10), ([(80, 2), (-1, 3), (81, 2)], 7)):
            path = self.source("hidden.mp4", mp4((units, 48000, None, 0),
                                                   elst=edit_list(*edits, version=1)))
            for count in (length, None):
                with self.subTest(edits=edits, count=count):
                    dst = self.work / "hidden.wav"
                    with self.assertRaises(ooa.Error) as failure:
                        lib.render_file(path, dst, layout="5.1", frame_count=count, index_path=self.index)
                    self.assertEqual(failure.exception.status_name, "corrupt")
                    self.assertFalse(dst.exists())
                    self.assertFalse(self.index.exists())

    def test_file_index_and_decoder_checkpoints(self):
        data = stream(72000)
        self.raw.write_bytes(data)
        _, ref = self.reference()
        first = WRAP + 65536 - 11
        with lib.open(self.raw, layout="5.1", index_path=self.index) as audio:
            self.assertFalse(audio.stats.index_reused)
            self.assertEqual(audio.stats.scan_bytes, len(data))
            before = audio.stats
            audio.seek(sample=first)
            self.consume(audio, ref, first, first + 537)
            cold = audio.stats
            self.assertGreater(cold.checkpoints, 1)
            audio.seek(sample=0)
            self.consume(audio, ref, 0, 17)
            previous = audio.stats
            audio.seek(sample=first)
            self.consume(audio, ref, first, first + 537)
            warm = audio.stats
            self.assertLess(warm.preroll_frames - previous.preroll_frames, cold.preroll_frames - before.preroll_frames)
            self.assertLess(warm.read_bytes - previous.read_bytes, cold.read_bytes - before.read_bytes)

        with lib.open(self.raw, layout="5.1", index_path=self.index) as audio:
            self.assertTrue(audio.stats.index_reused)
            self.assertEqual(audio.stats.scan_bytes, 0)
            self.consume(audio, ref, 0, 97)
            calls = 0

            def interrupt():
                nonlocal calls
                calls += 1
                return calls >= 3

            with self.assertRaises(ooa.Error) as cancelled:
                audio.seek(sample=first, cancel=interrupt)
            self.assertEqual(cancelled.exception.status, -1000)
            self.consume(audio, ref, 97, 153)
            audio.seek(sample=first)
            self.consume(audio, ref, first, first + 537)

    def test_scrub_split_fragments(self):
        data = stream(72000)
        self.raw.write_bytes(data)
        path = self.source("scrub.mp4", split_fragments(access_units(data), scale=10000))
        _, ref = self.reference()
        for reused in (False, True):
            with self.subTest(reused=reused), lib.open(path, layout="5.1", index_path=self.index) as audio:
                self.assertEqual(audio.stats.index_reused, reused)
                for pos in (41, 199, 279, 320, 69900, 68900):
                    audio.seek(sample=pos)
                    self.consume(audio, ref, pos, pos + 73)

                # Alternate two hot windows, including the reverse seek's
                # preroll. Both share the source, each has its own reader.
                hot = audio.stats
                for pos in range(68889, 68000, -31):
                    for point in (pos, 69917):
                        audio.seek(sample=point)
                        self.consume(audio, ref, point, point + 17)
                self.assertEqual(audio.stats.read_bytes, hot.read_bytes)
                self.assertEqual(audio.stats.preroll_frames, hot.preroll_frames)

                calls = 0

                def interrupt():
                    nonlocal calls
                    calls += 1
                    return calls == 12

                with self.assertRaises(ooa.Error) as cancelled:
                    audio.seek(sample=43123, cancel=interrupt)
                self.assertEqual(cancelled.exception.status, -1000)
                self.consume(audio, ref, 69934, 70373, size=103)

                # Each reader can advance from its own prior position. Even
                # after cancellation this costs under two checkpoint intervals.
                before = audio.stats
                for pos in range(70400, 71900, 31):
                    audio.seek(sample=pos)
                    self.consume(audio, ref, pos, pos + 17)
                self.assertLess(audio.stats.preroll_frames - before.preroll_frames, 2 * 24000)

    def test_fragment_sample_table_invalidates_index(self):
        init = initialization(mp4((self.units, 48000, 60, 89)))
        part = fragment(1, (1, 0, self.units))
        gap = box("free", bytes(100))
        path = self.source("fragment.mp4", init + part + gap)
        _, ref = self.reference()
        with lib.open(path, layout="5.1", index_path=self.index) as audio:
            self.consume(audio, interval(ref, 60, 149))

        # Model a filesystem where successive writes share the same timestamps.
        # Copy only those four words from a fresh v3 index and update its CRC.
        # First keep the fragment in place to prove this index still loads.
        # A new origin also changes which samples the same elst selects,
        # without changing any payload offset, byte count or duration.
        shifted = fragment(1, (1, 17, self.units))
        for data, hit, start in ((init + part + gap, True, 60), (init + gap + part, False, 60),
                                 (init + gap + shifted, False, 43)):
            expected = interval(ref, start, start + 89)
            path.write_bytes(data)
            fresh = self.work / "fresh.idx"
            with lib.open(path, layout="5.1", index_path=fresh) as audio:
                self.consume(audio, expected)
            old = bytearray(self.index.read_bytes())
            marker = 16
            stamps = slice(marker + 4 * 8, marker + 8 * 8)
            old[stamps] = fresh.read_bytes()[stamps]
            checksum = zlib.crc32(old[marker:-4], 0xffffffff) ^ 0xffffffff
            old[-4:] = checksum.to_bytes(4, "little")
            self.index.write_bytes(old)
            with lib.open(path, layout="5.1", index_path=self.index) as audio:
                self.assertEqual(audio.stats.index_reused, hit)
                self.assertEqual(audio.stats.scan_bytes, 0 if hit else len(self.data))
                self.consume(audio, expected)

    def test_index_rebuild_and_file_ownership(self):
        def movie(start):
            data = mp4((self.units, 48000, start, 110))
            # Neither end of this file contains the edit list. The media
            # offsets stay unchanged because the mdat precedes the movie.
            moov = data.index(b"moov") - 4
            return data[:moov] + box("free", bytes(120000)) + data[moov:] + box("free", bytes(230000))

        path = self.source("edited.mp4", movie(60))
        _, ref = self.reference()

        def check(start, reused):
            with lib.open(path, layout="5.1", index_path=self.index) as audio:
                self.assertEqual(audio.stats.index_reused, reused)
                self.assertEqual(audio.stats.scan_bytes, 0 if reused else len(self.data))
                self.consume(audio, interval(ref, start, start + 110))

        check(60, False)
        damaged = bytearray(self.index.read_bytes())
        damaged[-1] ^= 1
        self.index.write_bytes(damaged)
        check(60, False)
        check(60, True)

        # Same byte count and mtime, different file identity and audible edit.
        stamp = path.stat()
        other = self.source("replacement.mp4", movie(181))
        self.assertEqual(other.stat().st_size, stamp.st_size)
        os.utime(other, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        other.replace(path)
        check(181, False)
        check(181, True)
        # Synchronizers can also replace the contents in place and restore the mtime.
        path.write_bytes(movie(60))
        os.utime(path, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        check(60, False)
        check(60, True)
        unrelated = self.source("existing.wav", b"unrelated user data")
        with self.assertRaises(ooa.Error):
            lib.open(path, layout="5.1", index_path=unrelated)
        self.assertEqual(unrelated.read_bytes(), b"unrelated user data")
        dst = self.work / "output.wav"
        with self.assertRaises(ooa.Error):
            lib.render_file(path, dst, layout="5.1", index_path=dst)
        self.assertFalse(dst.exists())
        if unrelated.with_suffix(".WAV").exists():
            with self.assertRaises(ooa.Error):
                lib.render_file(path, dst, layout="5.1", index_path=dst.with_suffix(".WAV"))
            self.assertFalse(dst.exists())


if __name__ == "__main__":
    binary, package, cli = sys.argv[1:4]
    preload_sanitizer(binary)
    sys.path.insert(0, package)
    import ooa

    lib = ooa.Library(binary)
    unittest.main(argv=[__file__, *sys.argv[4:]])
