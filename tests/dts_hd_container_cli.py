# SPDX-License-Identifier: Apache-2.0
"""DTS-HD object scenes on the coded Matroska clock and the edited WAVE clock."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import ebml, matroska_tracks, mkv_audio, mkv_block, wav_payload
from dts_cli import lcr_rendered_sample
from dts_mp4_cli import clip, rows


OBJECTS = "--dts-hd-objects"
MODE1 = "--dts-hd-mode1"


def dts_track(delay=None):
    track = mkv_audio(b"A_DTS", channels=8, codec_delay_ns=delay)
    return track.replace(ebml("6264", b"\x10"), ebml("6264", b"\x18"))


def pair(path):
    data = path.read_bytes()
    offset = data.index(bytes.fromhex("7ffe8001"), 4)
    return [data[:offset], data[offset:]]


class DtsHdContainerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))
        if not cls.caps["dts_hd_expanded_sources"]:
            raise unittest.SkipTest("DTS-HD expanded sources unavailable")
        features = cls.caps["features"]
        cls.speakers = features["scene_render"] and (features["oamd_render"] or features["truehd_render"])

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        subprocess.run([fixture, self.work], check=True)
        self.d4 = pair(self.work / "d4-mixed.dts")
        self.raw = self.work / "input.dts"
        self.movie = self.work / "input.mkv"
        self.wav = self.work / "out.wav"
        self.report = self.work / "out.wav.jsonl"
        self.ranges = self.work / "ranges.tsv"

    def invoke(self, *args, reject=False):
        result = subprocess.run([cli, *args], text=True, capture_output=True)
        self.assertEqual(result.returncode, 1 if reject else 0, (args, result.stderr))
        if not reject:
            return rows(result.stdout)

    def render(self, path, target="7.1.4", *options):
        self.invoke("render", path, OBJECTS, "--target", target, *options, "--overwrite", "-o", self.wav)
        report = rows(self.report.read_text(encoding="utf-8"))
        segment, = (r for r in report if r["type"] == "segment")
        channels = 2 if target == "binaural" else 12
        self.assertEqual((segment["target"], segment["channels"], segment["rate"]), (target, channels, 48000))
        if target == "binaural":
            self.assertEqual((segment["delay_samples"], segment["delay_compensated"]), (255, True))
        pcm = wav_payload(self.wav)
        self.assertEqual(len(pcm), report[-1]["exported_samples"] * channels * 4)
        return pcm, report

    def test_absolute_track_selection_and_profile(self):
        pcm = mkv_audio(b"A_PCM/INT/LIT", channels=2)
        a, b = pair(self.work / "d3.dts")
        blocks = [(1, 0, bytes(32), 0), (2, 0, a, 0), (2, 11, b, 0)]
        self.movie.write_bytes(matroska_tracks([pcm, dts_track()], blocks))
        report = self.invoke("inspect", self.movie, MODE1)
        self.assertEqual((report[0]["stream"], report[0]["codec"]), (1, "dts_hd_mode1_v1"))
        self.assertEqual((report[-1]["packets"], report[-1]["frames"]), (2, 2))

        blocks.insert(2, (3, 0, self.d4, 0, "ebml", 21))
        # Stream 3 declares A_DTS but has no packet to establish its profile.
        self.movie.write_bytes(matroska_tracks([pcm, dts_track(), dts_track(), dts_track()], blocks))
        tracks = self.invoke("tracks", self.movie)
        self.assertEqual([(r["stream"], r["codec_supported"]) for r in tracks],
                         [(0, False), (1, True), (2, True), (3, False)])
        for selection in ((), ("--stream", "0"), ("--stream", "3"), ("--stream", "4")):
            self.invoke("inspect", self.movie, OBJECTS, *selection, reject=True)
        self.invoke("inspect", self.movie, MODE1, "--stream", "2", reject=True)
        for index, fold in ((1, "explicit"), (2, "mixed")):
            report = self.invoke("inspect", self.movie, OBJECTS, "--stream", str(index))
            self.assertEqual(report[0]["stream"], index)
            self.assertEqual([r["hd_fold"] for r in report if r["type"] == "frame"], [fold, fold])
        if self.speakers:
            selected, _ = self.render(self.movie, "7.1.4", "--stream", "2")
            self.assertEqual(selected, self.render(self.work / "d4-mixed.dts")[0])
        core = (self.work / "core.dts").read_bytes()
        self.movie.write_bytes(matroska_tracks([dts_track()], [(1, 0, core, 0)]))
        row, = self.invoke("tracks", self.movie)
        self.assertEqual(row["codec_supported"], self.caps["dts_native_core"])
        if row["codec_supported"]:
            self.assertEqual((row["channels"], row["dts_profile_option"]), (2, "--dts-native-core"))
        self.invoke("inspect", self.movie, OBJECTS, reject=True)

    def edited(self):
        # CodecDelay covers the first 576 frames, including the first
        # Block's 480-frame cut. The second Block loses its last 768.
        self.raw.write_bytes(b"".join(self.d4) * 5)
        blocks = [(1, 0, self.d4 * 2, -10_000_000, "ebml", 43),
                  (1, 43, self.d4 * 2, 16_000_000, "xiph", 42),
                  (1, 85, b"".join(self.d4), 0)]
        data = matroska_tracks([dts_track(12_000_000)], blocks)
        self.movie.write_bytes(data)
        return [data.index(mkv_block(track, ms, payload, lace[0] if lace else None))
                for track, ms, payload, _, *lace in blocks]

    def test_laces_and_packed_au_coordinates(self):
        first, second, last = self.edited()
        report = self.invoke("inspect", self.movie, OBJECTS)
        header = report[0]
        self.assertEqual((header["format"], header["byte_coordinates"], header["stream"], header["codec"]),
                         ("matroska", "elementary", 0, "dts_hd_objects_v1"))
        self.assertEqual((header["time_base"], header["sample_rate"]), ([1, 1000], 48000))
        self.assertEqual((report[-1]["frames"], report[-1]["packets"]), (10, 9))
        frames = [r for r in report if r["type"] == "frame"]
        self.assertEqual([r["packet"] for r in frames], list(range(9)) + [8])
        # The authored Cluster starts at 125 ms. CodecDelay shifts the
        # Block timestamps by 12 ticks without moving the coded AU clock.
        self.assertEqual([f["packet_pts"] for f in frames], [113, 123, 134, 145, 156, 166, 177, 187, 198, 198])
        self.assertEqual([r["packet_position"] for r in frames], [first] * 4 + [second] * 4 + [last] * 2)
        self.assertEqual([r["packet_offset"] for r in frames], [0] * 9 + [len(self.d4[0])])
        cursor = 0
        for i, (frame, au) in enumerate(zip(frames, self.d4 * 5)):
            self.assertEqual((frame["au"], frame["source_byte"], frame["access_unit_bytes"]), (i, cursor, len(au)))
            self.assertEqual((frame["start_sample"], frame["sample_count"]), (512 * i, 512))
            self.assertEqual(frame["hd_position_ids"], [1, 4])
            cursor += len(au)

    def test_lace_timestamps_without_block_duration(self):
        # DefaultDuration yields 42 whole ticks for four laces. With no
        # duration declaration only the Block's first timestamp is known.
        default = ebml("23e383", (10_666_667).to_bytes(4, "big"))
        for extra, expected in ((default, [113, 123, 134, 144]), (b"", [113, None, None, None])):
            track = dts_track(12_000_000) + extra
            self.movie.write_bytes(matroska_tracks([track], [(1, 0, self.d4 * 2, 0, "ebml", None)]))
            report = self.invoke("inspect", self.movie, OBJECTS)
            self.assertEqual([f["packet_pts"] for f in report if f["type"] == "frame"], expected)

    def test_discard_padding_applies_once_per_block(self):
        if not self.speakers:
            self.skipTest("7.1.4 renderer unavailable")
        self.raw.write_bytes(b"".join(self.d4) * 8)
        mixed, _ = self.render(self.raw)
        components = b"".join(struct.pack("<12f", *lcr_rendered_sample(i)) for i in range(1024)) * 8
        # Each Block has 2048 samples. Both cuts of 16 ms span two laces.
        for mode in ("fixed", "xiph", "ebml"):
            with self.subTest(lacing=mode):
                units = pair(self.work / "d0-lcr.dts") if mode == "fixed" else self.d4
                reference = components if mode == "fixed" else mixed
                blocks = [(1, ms, units * 2, pad * 1_000_000, mode, 43)
                          for ms, pad in ((0, 10), (43, -10), (85, 16), (128, -16))]
                self.movie.write_bytes(matroska_tracks([dts_track()], blocks))
                pcm, _ = self.render(self.movie)
                self.assertEqual(pcm, b"".join(clip(reference, a, b, 12)
                                               for a, b in ((0, 1568), (2528, 5376), (6912, 8192))))

    def check_ranges(self, source, target, reference, boundary, limit):
        channels = 2 if target == "binaural" else 12
        length = len(reference) // (4 * channels)
        # Seek backwards across the cut, replay it, and end in the filter drain.
        cuts = [(length - 1, 1), (boundary - 1, 2), (0, 1), (boundary, 513),
                (boundary - 1, 2), (length - 255, 255)]
        self.ranges.write_text("".join(f"{start}\t{count}\n" for start, count in cuts), encoding="ascii")
        actual, report = self.render(source, target, "--ranges", self.ranges,
                                     "--interval", "512", "--max-checkpoints", str(limit))
        requests = [r for r in report if r["type"] == "range"]
        self.assertEqual([(r["start"], r["count"]) for r in requests], cuts)
        self.assertEqual(report[-1]["ranges"], len(cuts))
        self.assertEqual(report[-1]["checkpoints"], min(limit, 10))
        output = 0
        for row, (start, count) in zip(requests, cuts):
            self.assertEqual(row["output_sample"], output)
            self.assertEqual(clip(actual, output, output + count, channels),
                             clip(reference, start, start + count, channels), f"range {start} + {count}")
            output += count
        self.assertEqual(report[-1]["exported_samples"], output)
        # The last coded sample is 511 frames past the last AU boundary.
        last = requests[0]
        checkpoint = 0 if limit == 1 else 4608
        self.assertEqual((last["checkpoint_frame"], last["preroll_frames"]), (checkpoint, 5119 - checkpoint))
        # The snapshot retains the preceding AU's position targets. Older
        # readers replay that AU when restoring a nonzero checkpoint.
        replay = 0 if limit == 1 or self.caps["dts_clone"] else 1
        self.assertEqual(last["decoder_preroll_frames"], replay * 512)
        self.assertEqual(last["bytes_read"], self.raw.stat().st_size if limit == 1
                         else sum(map(len, self.d4[1 - replay:])))

    def test_d4_ranges_and_filter_history(self):
        self.edited()
        for target, channels, enabled in (("7.1.4", 12, self.speakers and self.caps["dts_hd_seek"]),
                                          ("binaural", 2, self.caps["dts_hd_binaural_seek"])):
            with self.subTest(target=target):
                if not enabled:
                    self.skipTest(f"DTS-HD {target} seek unavailable")
                raw, _ = self.render(self.raw, target)
                self.assertEqual(len(raw), 5120 * channels * 4)
                self.assertNotEqual(clip(raw, 0, 512, channels), clip(raw, 1024, 1536, channels))
                edited = clip(raw, 576, 3328, channels) + clip(raw, 4096, 5120, channels)
                self.assertEqual(self.render(self.movie, target)[0], edited)
                for limit in (1, 16):
                    self.check_ranges(self.raw, target, raw, 512, limit)
                    self.check_ranges(self.movie, target, edited, 2752, limit)

    def test_inherited_mapping_and_core_history(self):
        path = self.work / "d4-history.dts"
        frames = [r for r in self.invoke("inspect", path, OBJECTS) if r["type"] == "frame"]
        self.assertEqual([(r["hd_static_fields"], r["hd_core_residual"]) for r in frames],
                         [(i != 1, i == 2) for i in range(8)])
        if not self.caps["dts_hd_binaural_seek"]:
            return
        # AU 3 inherits a position from the residual. Later checkpoints
        # can start after it.
        requests = [(3 * 512, 413), (7 * 512, 512), (4 * 512, 511)]
        self.ranges.write_text("".join(f"{start} {count}\n" for start, count in requests), encoding="ascii")
        full, _ = self.render(path, "binaural")
        partial, report = self.render(path, "binaural", "--ranges", self.ranges, "--interval", "512")
        self.assertEqual(partial, b"".join(clip(full, a, a + n, 2) for a, n in requests))
        self.assertEqual([r["decoder_preroll_frames"] for r in report if r["type"] == "range"],
                         [0, 0, 0] if self.caps["dts_clone"] else [1536, 512, 512])

    def test_position_ramp_checkpoint(self):
        if not (self.speakers and self.caps["dts_hd_seek"]):
            self.skipTest("7.1.4 seek unavailable")
        path = self.work / "d1-ramp.dts"
        full, report = self.render(path)
        third = next(r for r in report if r.get("au") == 2)
        self.ranges.write_text("1536 1\n", encoding="ascii")
        partial, rows = self.render(path, "7.1.4", "--ranges", self.ranges, "--interval", "512")
        self.assertEqual(partial, clip(full, 1536, 1537, 12))
        region, = (r for r in rows if r["type"] == "range")
        if self.caps["dts_clone"]:
            fourth = next(r for r in report if r.get("au") == 3)
            self.assertEqual(region["decoder_preroll_frames"], 0)
            self.assertEqual(region["bytes_read"], fourth["access_unit_bytes"])
        else:
            self.assertEqual(region["decoder_preroll_frames"], 4 * 512)
            self.assertEqual(region["bytes_read"], path.stat().st_size + third["access_unit_bytes"])

    def test_stripped_syncword_ranges(self):
        if not (self.speakers and self.caps["dts_hd_seek"]):
            self.skipTest("7.1.4 seek unavailable")
        a, b = self.d4
        compression = ebml("5034", ebml("4254", b"\x03") + ebml("4255", a[:4]))
        track = dts_track() + ebml("6d80", ebml("6240", compression))
        reference = self.render(self.work / "d4-mixed.dts")[0]
        for blocks in ([(1, 0, a[4:], 0), (1, 11, b[4:], 0)],
                       [(1, 0, [a[4:], b[4:]], 0, "xiph", 21)]):
            with self.subTest(packets=len(blocks)):
                self.movie.write_bytes(matroska_tracks([track], blocks))
                self.assertEqual(self.render(self.movie)[0], reference)
                self.ranges.write_text("512 512\n511 2\n0 10\n", encoding="ascii")
                actual, _ = self.render(self.movie, "7.1.4", "--ranges", self.ranges, "--interval", "512")
                self.assertEqual(actual, b"".join(clip(reference, a, b, 12)
                                                  for a, b in ((512, 1024), (511, 513), (0, 10))))

    def test_invalid_tails_and_edited_range_rollback(self):
        self.edited()
        good = self.movie.read_bytes()
        a, b = self.d4
        # Both physical truncation and a complete Block containing a
        # partial AU must fail after a valid first packet.
        broken = matroska_tracks([dts_track()], [(1, 0, a, 0), (1, 11, b[:-1], 0)])
        excessive = matroska_tracks([dts_track()], [(1, 0, self.d4, 22_000_000, "xiph", 21)])
        gap = matroska_tracks([dts_track()], [(1, 0, a, 0), (1, 17, b, 0)])
        previous = b"previous audio", b"previous report"
        self.wav.write_bytes(previous[0])
        self.report.write_bytes(previous[1])
        render = ("render", self.movie, OBJECTS, "--target", "7.1.4", "--overwrite", "-o", self.wav)
        for kind, data in (("truncated file", good[:-1]), ("truncated AU", broken),
                           ("padding", excessive), ("timestamp gap", gap)):
            with self.subTest(kind=kind):
                self.movie.write_bytes(data)
                self.invoke("inspect", self.movie, OBJECTS, reject=True)
                if self.speakers:
                    self.invoke(*render, reject=True)
                    self.assertEqual((self.wav.read_bytes(), self.report.read_bytes()), previous)
        if self.speakers and self.caps["dts_hd_seek"]:
            for data, schedule in ((broken, "0 1\n"), (good, "0 1\n3775 2\n")):
                self.movie.write_bytes(data)
                self.ranges.write_text(schedule, encoding="ascii")
                self.invoke(*render, "--ranges", self.ranges, reject=True)
                self.assertEqual((self.wav.read_bytes(), self.report.read_bytes()), previous)


if __name__ == "__main__":
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
