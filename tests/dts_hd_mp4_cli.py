# SPDX-License-Identifier: Apache-2.0
"""DTS-HD object scenes in ordinary and fragmented MP4, on coded and edited clocks."""
from dataclasses import replace
import json
from pathlib import Path
from struct import pack, pack_into
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, wav_payload
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, mp4, pcm_track
from truehd_fragmented import fragment


OBJECTS = "--dts-hd-objects"
MODE1 = "--dts-hd-mode1"


def hd(path, *, channels=8, repeat=1, clock=48000, edits=(), edit_version=0):
    # The synthetic core + XLL fixtures have no embedded core sync words.
    sync = bytes.fromhex("7ffe8001")
    samples = tuple(sync + tail for tail in path.read_bytes().split(sync)[1:])
    # Reserve the 20-byte descriptor slot in the shared sample-table writer.
    return Track(samples * repeat, 512 * clock // 48000, 48000, pack(">B19x", channels),
                 clock, edits, edit_version)


def movie(*tracks, **settings):
    data, offsets = mp4(*tracks, sync=False, **settings)
    for t in tracks:
        if t.udts is None:
            continue
        # TS 102 114 E.3.3, construction 14. 512 samples per AU, a 192-byte
        # 5.1 core and an XLL extension carrying a 5.1 or 7.1 compatible mix.
        channels = t.udts[0]
        layout = 0x00f if channels == 6 else 0x84b
        rates = [len(s) * 8 * 48000 // 512 for s in t.samples]
        flags = 14 << 25 | 1 << 24 | 9 << 18 | 192 << 4
        ddts = pack(">IIIBIHB", 48000, max(rates), sum(rates) // len(rates), 24, flags, layout, 0)
        entry = box("dtsh", pack(">6xH8xHH4xI", 1, channels, 16, 48000 << 16) + box("ddts", ddts))
        start = data.index(box("udts", t.udts)) - 36  # AudioSampleEntry including its header.
        data[start:start+len(entry)] = entry
    return data, offsets


class DtsHdMp4Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        if not cls.caps["dts_hd_objects_v1"]:
            raise unittest.SkipTest("DTS-HD Objects v1 unavailable")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        subprocess.run([fixture, self.work], check=True)
        self.small = self.work / "d0-51.dts"
        self.mode1 = self.work / "d3.dts"
        self.source = self.work / "objects.mp4"
        self.wav = self.work / "out.wav"
        self.report = self.work / "out.wav.jsonl"
        self.schedule = self.work / "ranges.txt"

    def invoke(self, *args, reject=False):
        result = subprocess.run([cli, *args], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1 if reject else 0, (args, result.stderr))
        return result.stderr if reject else rows(result.stdout)

    def render(self, path, target, *options, profile=OBJECTS):
        self.invoke("render", path, profile, "--target", target, "-o", self.wav, "--overwrite", *options)
        return wav_payload(self.wav), rows(self.report.read_text(encoding="utf-8"))

    def test_native_residual_across_fragment_edits(self):
        if not self.caps["dts_native_hd_seek"] or not self.caps["features"]["scene_render"]:
            self.skipTest("Native DTS-HD speaker seek unavailable")
        raw = self.work / "d4-history.dts"
        # Two AUs per fragment. The first edit straddles the residual at AU 2.
        windows = [(1000, 1600), (3800, 4096)]
        # Starts use the track's 96 kHz clock and durations use the movie's 90 kHz clock.
        track = hd(raw, clock=96000, edits=tuple((a * 2, (b - a) * 15 // 8) for a, b in windows))
        self.source.write_bytes(movie(pcm_track(), track, fragmented=True, fragment_size=2)[0])
        cuts = [(880, 16), (20, 610), (0, 9), (20, 610)]
        self.schedule.write_text("".join(f"{s} {n}\n" for s, n in cuts), encoding="ascii")
        for target, channels in (("7.1.4", 12), ("binaural", 2)):
            if channels == 2 and not self.caps["dts_native_hd_binaural_seek"]:
                continue
            with self.subTest(target=target):
                full, _ = self.render(raw, target)
                edited = b"".join(clip(full, a, b, channels) for a, b in windows)
                pcm, report = self.render(self.source, target, "--stream", "1", "--ranges", self.schedule,
                                          "--interval", "512", profile="--dts-native-objects")
                self.assertEqual(report[0]["codec"], "dts_native_hd_objects_v1")
                self.assertEqual(pcm, b"".join(clip(edited, s, s+n, channels) for s, n in cuts))
                if self.caps["dts_native_clone"]:
                    requests = [r for r in report if r["type"] == "range"]
                    self.assertEqual([r["decoder_preroll_frames"] for r in requests], [0] * len(cuts))
                    # The second request joins [1020, 1600) to [3800, 3830).
                    # Restore at AUs 1 and 7, skipping the intervening gap.
                    crossing = requests[1]
                    delay = next(r["delay_samples"] for r in report if r["type"] == "segment")
                    end = (1600 + delay + 511) // 512
                    self.assertEqual((crossing["checkpoint_frame"], crossing["preroll_frames"],
                                      crossing["bytes_read"]),
                                     (512, 508 + 216, sum(map(len, track.samples[1:end])) + len(track.samples[7])))

    def test_absolute_streams_and_physical_offsets(self):
        tracks = pcm_track(), hd(self.small, channels=6), hd(self.mode1)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                data, offsets = movie(*tracks, fragmented=fragmented, fragment_size=1)
                self.source.write_bytes(data)
                catalog = self.invoke("tracks", self.source)
                self.assertEqual([r["stream"] for r in catalog if r["codec"] == "dts" and r["codec_supported"]],
                                 [1, 2])
                self.assertEqual([r["channels"] for r in catalog if r["codec"] == "dts"], [6, 8])
                for index, option, points in ((1, OBJECTS, 1), (2, MODE1, 4)):
                    report = self.invoke("inspect", self.source, option, "--stream", str(index))
                    header, end = report[0], report[-1]
                    codec = "dts_hd_objects_v1" if option == OBJECTS else "dts_hd_mode1_v1"
                    self.assertEqual((header["format"], header["codec"], header["byte_coordinates"],
                                      header["stream"]), ("mov", codec, "file", index))
                    self.assertEqual((end["packets"], end["frames"]), (2, 2))
                    frames = [r for r in report if r["type"] == "frame"]
                    self.assertEqual([(r["source_byte"], r["packet_position"], r["packet_offset"],
                                       r["access_unit_bytes"], r["start_sample"], r["sample_count"],
                                       r["dts_active_ids"]) for r in frames],
                                     [(pos, pos, 0, len(tracks[index].samples[n]), n * 512, 512, list(range(points)))
                                      for n, pos in enumerate(offsets[index])])
                for args in ((OBJECTS,), (OBJECTS, "--stream", "0"), (OBJECTS, "--stream", "3"),
                             (MODE1, "--stream", "1")):
                    self.invoke("inspect", self.source, *args, reject=True)

    def test_disjoint_edits_and_repeated_ranges(self):
        if not self.caps["features"]["scene_render"]:
            self.skipTest("scene renderer unavailable")
        # 90 kHz movie clock. Both lists select [2,59), [4612,4741) and
        # [8064,8192) at 48 kHz. The last window is in the binaural drain.
        cases = ((90000, ((3, 107), (8647, 241), (15120, 240)), (pcm_track(),), dict(co64=True)),
                 (96000, ((3, 107), (9223, 241), (16128, 240)), (pcm_track(), hd(self.mode1, repeat=8)),
                  dict(fragmented=True, fragment_size=2)))
        cuts = [(313, 1), (56, 143), (0, 1), (57, 1), (186, 128), (56, 143)]
        self.schedule.write_text("".join(f"{start} {n}\n" for start, n in cuts), encoding="ascii")
        raw = self.work / "continuous.dts"
        raw.write_bytes(self.small.read_bytes() * 8)
        targets = [("5.1", 6, "dts_hd_seek", ()), ("binaural", 2, "dts_hd_binaural_seek", ())]
        if self.caps["scene_adapt_bed"]:
            targets.append(("2.0", 2, "dts_hd_seek", ("--adapt-bed",)))
        for target, channels, seek, routing in targets:
            if target == "binaural" and not self.caps["features"]["scene_binaural"]:
                continue
            full, _ = self.render(raw, target, *routing)
            self.assertEqual(len(full), 8192 * channels * 4)
            expected = b"".join(clip(full, a, b, channels) for a, b in ((2, 59), (4612, 4741), (8064, 8192)))
            for version, (clock, edits, siblings, settings) in enumerate(cases):
                with self.subTest(clock=clock, target=target):
                    track = hd(self.small, channels=6, repeat=8, clock=clock, edits=edits, edit_version=version)
                    self.source.write_bytes(movie(*siblings, track, **settings)[0])
                    index = len(siblings)
                    select = ("--stream", str(index)) if index > 1 else ()
                    pcm, report = self.render(self.source, target, *routing, *select)
                    self.assertEqual((report[0]["stream"], report[0]["time_base"]), (index, [1, clock]))
                    self.assertEqual((report[-1]["packets"], report[-1]["exported_samples"]), (16, 314))
                    written = [w for r in report for w in r.get("written", ())]
                    self.assertEqual([(w["source_sample"], w["output_sample"], w["samples"]) for w in written],
                                     [(2, 0, 57), (4612, 57, 129), (8064, 186, 128)])
                    self.assertEqual(pcm, expected)
                    if not self.caps[seek]:
                        continue
                    actual, report = self.render(self.source, target, *routing, *select, "--ranges", self.schedule,
                                                 "--interval", "512", "--max-checkpoints", "16")
                    requests = [r for r in report if r["type"] == "range"]
                    self.assertEqual([(r["start"], r["count"]) for r in requests], cuts)
                    # Explicit D0 has no earlier position targets. The last
                    # sample needs one AU, including for the binaural tail.
                    last = requests[0]
                    self.assertEqual((last["checkpoint_frame"], last["preroll_frames"],
                                      last["decoder_preroll_frames"], last["bytes_read"]),
                                     (7680, 511, 0, len(track.samples[-1])))
                    offset = 0
                    for row, (start, count) in zip(requests, cuts):
                        self.assertEqual(row["output_sample"], offset)
                        self.assertEqual(clip(actual, offset, offset + count, channels),
                                         clip(expected, start, start + count, channels))
                        offset += count
                    end = report[-1]
                    self.assertEqual((end["ranges"], end["exported_samples"]), (len(cuts), offset))
                    self.assertEqual((end["checkpoints"], len(actual)), (16, offset * channels * 4))

    def test_first_au_probe_and_late_diagnostic(self):
        fixed = hd(self.work / "fixed.dts")
        valid = hd(self.mode1)
        late = replace(valid, samples=(valid.samples[0], fixed.samples[0]))
        data, offsets = movie(fixed, late, fragmented=True, fragment_size=2)
        self.source.write_bytes(data)
        catalog = self.invoke("tracks", self.source)
        self.assertEqual([r["codec_supported"] for r in catalog], [self.caps["dts_native_core"], True])
        if self.caps["dts_native_core"]:
            self.assertEqual((catalog[0]["dts_profile_option"], catalog[0]["channels"]),
                             ("--dts-native-fixed-heights", 12))
        self.report.write_bytes(b"previous report")
        err = self.invoke("inspect", self.source, OBJECTS, "--stream", "1", "--overwrite", "-o", self.report,
                          reject=True)
        diagnostic, = (json.loads(line) for line in err.splitlines() if line.startswith("{"))
        # The second AU carries the fixed-height envelope instead of a point scene.
        envelope = fixed.samples[0].index(bytes.fromhex("02000850284bfa71"))
        self.assertEqual((diagnostic["status"], diagnostic["au"], diagnostic["sample"], diagnostic["byte"]),
                         (-4, 1, 512, offsets[1][1] + envelope))
        self.assertEqual(self.report.read_bytes(), b"previous report")

    def test_edit_extent_and_movie_tick_rounding(self):
        # 1024 samples at 48 kHz last exactly 1920 ticks at 90 kHz, or
        # 21 1/3 ticks at 1 kHz. Only the latter needs a rounded-up tick.
        for fragmented in (False, True):
            for clock, start, duration, valid in ((90000, 0, 1920, True), (90000, 0, 1921, False),
                                                    (90000, 512, 1920, False), (90000, 1024, 960, False),
                                                    (1000, 0, 22, True), (1000, 0, 23, False)):
                with self.subTest(fragmented=fragmented, start=start, clock=clock, duration=duration):
                    t = hd(self.small, channels=6, edits=((start, duration),))
                    data, _ = movie(t, fragmented=fragmented, fragment_size=1)
                    pack_into(">I", data, data.index(b"mvhd") + 16, clock)
                    self.source.write_bytes(data)
                    self.invoke("inspect", self.source, OBJECTS, reject=not valid)
                    if not self.caps["features"]["scene_render"]:
                        continue
                    if valid:
                        pcm, _ = self.render(self.source, "5.1")
                        self.assertEqual(len(pcm), 1024 * 6 * 4)
                    else:
                        self.wav.write_bytes(b"previous audio")
                        self.report.write_bytes(b"previous report")
                        self.invoke("render", self.source, OBJECTS, "--target", "5.1", "--overwrite",
                                    "-o", self.wav, reject=True)
                        self.assertEqual(self.wav.read_bytes(), b"previous audio")
                        self.assertEqual(self.report.read_bytes(), b"previous report")

    def test_fractional_fragment_clock(self):
        if not self.caps["features"]["scene_render"]:
            self.skipTest("scene renderer unavailable")
        # 512 frames at 48 kHz span 106 2/3 ticks. A run of two samples
        # straddles the period where the three-AU phase repeats.
        origin = 4999
        t = hd(self.small, channels=6, repeat=4, clock=10000, edits=((origin + 103, 2600),))
        header, _ = movie(t, movie_clock=48000, fragmented=True)
        init = header[:header.index(b"moof") - 4]
        ticks = [i * 320 // 3 for i in range(len(t.samples) + 1)]
        body = bytes(init)
        for start in range(0, len(t.samples), 2):
            durations = [ticks[i+1] - ticks[i] for i in (start, start+1)]
            body += fragment(start // 2 + 1, (1, origin + ticks[start], t.samples[start:start+2]), durations=durations)
        self.source.write_bytes(body)
        raw = self.work / "clock.dts"
        raw.write_bytes(b"".join(t.samples))
        full, _ = self.render(raw, "5.1")
        expected = clip(full, 495, 3095, 6)
        actual, report = self.render(self.source, "5.1")
        self.assertEqual(report[0]["time_base"], [1, 10000])
        self.assertEqual(actual, expected)
        if self.caps["dts_hd_seek"]:
            cuts = [(2511, 89), (14, 540), (0, 495), (2511, 89)]
            self.schedule.write_text("".join(f"{s} {n}\n" for s, n in cuts), encoding="ascii")
            actual, _ = self.render(self.source, "5.1", "--ranges", self.schedule, "--interval", "512")
            self.assertEqual(actual, b"".join(clip(expected, a, a+n, 6) for a, n in cuts))

        # Rounding each duration down independently loses a full tick in AU 2.
        self.source.write_bytes(movie(t, movie_clock=48000, fragmented=True)[0])
        self.invoke("inspect", self.source, OBJECTS, reject=True)

    def test_packed_ordinary_samples(self):
        # Ordinary files can group complete AUs. The entry describes one
        # AU, stts the group. Edits cut across both kinds of boundary.
        track = hd(self.small, channels=6, repeat=2)
        edits = ((500, 25), (1000, 60), (1510, 35))
        pair = b"".join(track.samples[:2])
        packed = replace(track, samples=(pair, pair), ticks=1024, edits=edits)
        data, offsets = movie(packed, movie_clock=48000)
        self.source.write_bytes(data)
        report = self.invoke("inspect", self.source, OBJECTS)
        frames = [r for r in report if r["type"] == "frame"]
        self.assertEqual([(r["packet"], r["packet_offset"], r["source_byte"]) for r in frames],
                         [(i, off, pos + off) for i, pos in enumerate(offsets[0])
                          for off in (0, len(track.samples[0]))])
        if self.caps["features"]["scene_render"]:
            raw = self.work / "continuous.dts"
            raw.write_bytes(pair * 2)
            reference, _ = self.render(raw, "5.1")
            edited, _ = self.render(self.source, "5.1")
            self.assertEqual(edited, b"".join(clip(reference, start, start+n, 6) for start, n in edits))

        # A short nonterminal sample shifts the next AU. Fragmented
        # tracks require exactly one complete AU per sample.
        for ticks, fragmented in ((512, False), (512, True), (1024, True)):
            bad = replace(packed, ticks=ticks, edits=())
            self.source.write_bytes(movie(bad, fragmented=fragmented, fragment_size=1)[0])
            self.invoke("inspect", self.source, OBJECTS, reject=True)

    def test_reordered_media_and_final_packet_trim(self):
        # The first and last edits both use the end of the coded stream.
        # A rounded movie tick or a shorter mdhd must shorten each copy
        # before locating the following edit.
        t = hd(self.small, channels=6)
        edits = ((800, 5), (0, 11), (511, 4), (800, 5))
        for fragmented, end in ((False, 993), (True, 1024)):
            with self.subTest(fragmented=fragmented):
                data, _ = movie(replace(t, edits=edits), movie_clock=1000, fragmented=fragmented, fragment_size=1)
                if not fragmented:
                    pack_into(">I", data, data.index(b"mdhd") + 20, end)
                self.source.write_bytes(data)
                info = self.invoke("inspect", self.source, OBJECTS)
                self.assertEqual((info[-1]["frames"], info[-1]["packets"]), (2, 2))
                if not self.caps["features"]["scene_render"]:
                    continue
                for target, channels, capability in (("5.1", 6, "dts_hd_seek"), ("binaural", 2, "dts_hd_binaural_seek")):
                    if channels == 2 and not self.caps["features"]["scene_binaural"]:
                        continue
                    original, _ = self.render(self.small, target)
                    expected = b"".join(clip(original, a, min(end, a + n * 48), channels) for a, n in edits)
                    actual, report = self.render(self.source, target)
                    self.assertTrue(actual == expected)
                    length = len(expected) // (4 * channels)
                    self.assertEqual(report[-1]["exported_samples"], length)
                    if self.caps[capability]:
                        cuts = [(length - 1, 1), (end - 801, 2), (0, length)]
                        self.schedule.write_text("".join(f"{s} {n}\n" for s, n in cuts), encoding="ascii")
                        actual, report = self.render(self.source, target, "--ranges", self.schedule)
                        self.assertEqual((report[0]["decoded_samples"], report[0]["edited_samples"]), (1024, length))
                        self.assertTrue(actual == b"".join(clip(expected, s, s+n, channels) for s, n in cuts))

    def test_packed_replay_at_fractional_endpoint(self):
        if not self.caps["features"]["scene_render"]:
            self.skipTest("scene renderer unavailable")
        # One packet holds two AUs. At 10 kHz both 213 and 214 ticks can
        # represent 1024 frames, while 211 ticks is an actual cut.
        source = hd(self.small, channels=6, clock=10000)
        edits = ((208, 1), (0, 5), (208, 1))
        original, _ = self.render(self.small, "5.1")
        for ticks, end in ((213, 1024), (214, 1024), (211, 1013)):
            with self.subTest(ticks=ticks):
                track = replace(source, samples=(b"".join(source.samples),), ticks=ticks, edits=edits)
                self.source.write_bytes(movie(track, movie_clock=1000)[0])
                tail = clip(original, 999, end, 6)
                expected = tail + clip(original, 0, 240, 6) + tail
                pcm, _ = self.render(self.source, "5.1")
                self.assertEqual(pcm, expected)
                if self.caps["dts_hd_seek"]:
                    self.schedule.write_text(f"0 {len(expected) // 24}\n", encoding="ascii")
                    pcm, _ = self.render(self.source, "5.1", "--ranges", self.schedule)
                    self.assertEqual(pcm, expected)

    def test_invalid_clocks(self):
        t = hd(self.small, channels=6)
        # The first edit exceeds the stream by one whole movie tick.
        self.source.write_bytes(movie(replace(t, edits=((512, 961), (0, 960))))[0])
        self.invoke("inspect", self.source, OBJECTS, reject=True)
        # DTS-HD accepts positive-duration media intervals.
        for edits in (((-1, 960), (0, 960)), ((-1, 960), (0, 0))):
            for fragmented in (False, True):
                with self.subTest(edits=edits, fragmented=fragmented):
                    self.source.write_bytes(movie(replace(t, edits=edits), fragmented=fragmented)[0])
                    self.invoke("inspect", self.source, OBJECTS, reject=True)
        data, _ = movie(t, fragmented=True, fragment_size=1)
        pack_into(">Q", data, data.rindex(b"tfdt") + 8, 513)
        self.source.write_bytes(data)
        self.invoke("inspect", self.source, OBJECTS, reject=True)


if __name__ == "__main__":
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
