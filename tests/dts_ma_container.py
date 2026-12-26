# SPDX-License-Identifier: Apache-2.0
"""Core-backed XLL and fixed DTS:X heights on the selected presentation clock."""
from array import array
from dataclasses import replace
import json
from pathlib import Path
from struct import pack, pack_into, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from coded_mp4_fixture import movie as coded_movie
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track

MA = "--dts-native-xll-core"
HEIGHTS = "--dts-native-fixed-heights"
CORE = "--dts-native-core"
START = "--dts-start-at-xll"


def track(path, rate, channels, *, construction=14, count=512):
    """Table E-2. Each media sample spans 512 periods at the Core rate."""
    units = hd(path).samples
    low = units[0]
    size = 1 + (int.from_bytes(low[5:8], "big") >> 4 & 0x3fff)
    layout = int.from_bytes(low[7:9], "big") >> 6 & 63
    lfe = bool(low[10] & 6)
    flags = {512: 0, 1024: 1, 2048: 2}[count] << 30 | construction << 25 | lfe << 24 | layout << 18 | size << 4
    ddts = pack(">IIIBIHB", rate, 0, 0, 24, flags, {1: 1, 2: 2, 8: 0x84b}[channels], 0)
    return Track(units, 512, rate, ddts, rate * 512 // count, fourcc=b"dtsh", waveforms=channels)


def quicktime_description(version, rate, channels, frames):
    # Packet-indexed QuickTime SoundDescription after the data reference.
    if version == 1:
        return pack(">H6xHHhHIIIII", 1, channels, 16, -2, 0, rate << 16, frames, 0, 0, 2)
    return pack(">H6xHHhHIIdIIIIII", 2, 3, 16, -2, 0, 65536, 72, rate, channels,
                0x7f000000, 0, 0, 0, frames)


def quicktime(units, *, channels=8, rate=48000, frames=512, version=2, ticks=512, extra=b''):
    # The other track is PCM and the default edit omits the first coded access unit.
    description = quicktime_description(version, rate, channels, frames)
    data, _ = coded_movie(units, [ticks]*len(units), b"dtsc", bytes(len(description)-20) + extra, scale=48000)
    mov = bytearray(data)
    mov[8:12] = b"qt  "
    at = mov.index(b"dtsc") + 12
    mov[at:at+len(description)] = description
    return mov


class MasterAudio(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([fixture, cls.root], check=True)
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))

    def run_cli(self, *args, reject=False):
        p = subprocess.run([cli, *args], capture_output=True, text=True)
        self.assertEqual(p.returncode, int(reject), (args, p.stderr))
        return [] if reject else rows(p.stdout)

    def reference(self, src, mode="dts-xll-core"):
        out = self.root / "reference.f32"
        subprocess.run([streams, "decode", mode, src, out], capture_output=True, check=True)
        data = out.read_bytes()
        out.unlink()
        self.assertTrue(any(data))
        return data

    def render(self, src, option, channels, rate, *opts, ears=False):
        dest = self.root / "selected.wav"
        target = "binaural" if ears else {2: "2.0", 8: "7.1", 12: "7.1.4"}[channels]
        self.run_cli("render", src, option, "--target", target, *opts, "--overwrite", "-o", dest)
        raw = dest.read_bytes()
        self.assertEqual(unpack_from("<HI", raw, raw.index(b"fmt ") + 10), (channels, rate))
        return wav_payload(dest)

    def compare(self, src, option, channels, rate, expected, boundary, *opts, ears=False):
        full = self.render(src, option, channels, rate, *opts, ears=ears)
        self.assertTrue(array("f", full) == array("f", expected), "PCM differs from the selected bed")
        length = len(full) // (channels * 4)
        requests = [(length - 9, 9), (boundary - 7, 40), (0, 3), (boundary - 7, 40)]
        cuts = self.root / "cuts.txt"
        cuts.write_text("".join(f"{a} {n}\n" for a, n in requests), encoding="ascii")
        got = self.render(src, option, channels, rate, *opts, "--ranges", cuts, "--interval", "256", ears=ears)
        self.assertEqual(got, b"".join(clip(full, a, a + n, channels) for a, n in requests))
        report = rows((self.root / "selected.wav.jsonl").read_text(encoding="utf-8"))
        reads = [r for r in report if r["type"] == "range"]
        self.assertGreater(reads[0]["checkpoint_frame"], 0)
        self.assertEqual([r["decoder_preroll_frames"] for r in reads], [0] * len(requests))

    def test_fixed_heights_and_bed(self):
        src = self.root / "fixed.dts"
        bed = self.reference(src)
        full = self.reference(src, "dts-fixed-heights")
        self.assertEqual(len(full), 3 * 512 * 12 * 4)
        planes = array("f", full)
        for c in range(8, 12):
            self.assertTrue(any(planes[c::12]))
        self.assertNotEqual(bytes(planes[0::12]), bytes(array("f", bed)[0::8]))
        plain = self.root / "bed-only.dts"
        mkv = self.root / "choices.mkv"
        mkv.write_bytes(matroska_tracks([mkv_entry(8), mkv_entry(8)],
                        [(1, 0, plain.read_bytes(), 0), (2, 0, hd(src).samples, 0, "fixed", 32)]))
        a, b = self.run_cli("tracks", mkv)
        self.assertEqual([(x["dts_profile_option"], x["channels"]) for x in (a, b)], [(MA, 8), (HEIGHTS, 12)])
        self.run_cli("inspect", mkv, HEIGHTS, "--stream", "0", reject=True)
        self.run_cli("inspect", mkv, "--dts-native-objects", "--stream", "1", reject=True)
        for option, channels, ref in [(MA, 8, bed), (HEIGHTS, 12, full)]:
            frames = [f for f in self.run_cli("inspect", mkv, option, "--stream", "1") if f["type"] == "frame"]
            self.assertEqual([(len(f["signal_ids"]), f["standard_heights"], f["updates"]) for f in frames],
                             [(channels, channels == 12, [])] * 3)
            if self.caps["dts_native_fixed_heights_seek"]:
                self.compare(mkv, option, channels, 48000, ref, 512, "--stream", "1")
        if self.caps["dts_native_fixed_heights_binaural_seek"]:
            ears = self.render(src, HEIGHTS, 2, 48000, ears=True)
            self.compare(mkv, HEIGHTS, 2, 48000, ears, 512, "--stream", "1", ears=True)

    def test_delayed_bed(self):
        raw = self.root / "ma-split.dts"
        coded = hd(raw).samples
        reference = self.reference(raw)
        # The first four bytes are the sync word of AU 1. AU 0 delivers
        # Core, AU 2 needs Core filter history from the preceding AUs.
        base = self.reference(raw, "dts-core")
        full = self.reference(self.root / "ma-stereo.dts")
        self.assertEqual(reference, base[:4096] + full[4096:])
        mkv = self.root / "delayed.mkv"
        mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, (coded[0] + coded[1], *coded[2:]),
                                                              5_000_000, "ebml", 43)]))
        row, = self.run_cli("tracks", mkv)
        self.assertEqual((row["dts_profile_option"], row["probe"]), (MA, "first_lossless_access_unit"))
        frames = [f for f in self.run_cli("inspect", mkv, MA) if f["type"] == "frame"]
        self.assertEqual([f["compatibility_fallback"] for f in frames], [True, False, False, False])
        if self.caps["dts_native_xll_core_seek"]:
            self.compare(mkv, MA, 2, 48000, reference[:-240 * 8], 512)
            self.compare(mkv, MA, 2, 48000, reference[4096:-240 * 8], 512, START)
        prefix = self.root / "prefix.mkv"
        prefix.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, coded[0], 0)]))
        self.assertFalse(self.run_cli("tracks", prefix)[0]["codec_supported"])
        self.run_cli("inspect", prefix, MA, reject=True)
        self.run_cli("inspect", prefix, MA, START, reject=True)

    def test_lossless_origin(self):
        # AU 0 contributes only part of AU 1. At high rates the first
        # delivered residual needs the Core filters warmed by AU 0.
        cases = [("fixed", HEIGHTS, 48000, 512, 12)]
        if self.caps["dts_native_xll_core_double_rate"]:
            cases.extend((f"ma-{hz}", MA, hz, 1024 if hz <= 96000 else 2048, 2)
                         for hz in (64000, 88200, 96000, 128000, 176400, 192000))
        for name, option, hz, count, channels in cases:
            with self.subTest(stream=name):
                raw = self.root / (name + "-split.dts")
                original = self.root / (name + ".dts")
                frames = hd(raw).samples
                reference = self.reference(original, "dts-fixed-heights" if option == HEIGHTS else "dts-xll-core")
                expected = clip(reference, count, 3 * count, channels)
                mkv = self.root / "warmup.mkv"
                mkv.write_bytes(matroska_tracks([mkv_entry(8 if channels == 12 else 2, hz)],
                                [(1, 0, (frames[0] + frames[1], frames[2]), 0, "xiph", 32)]))
                row, = self.run_cli("tracks", mkv)
                self.assertEqual((row.get("dts_profile_option"), row.get("dts_start_option"),
                                  row.get("channels"), row.get("xll_preroll_samples")),
                                 (option, START, channels, count), row)
                for src in (mkv, raw):
                    self.run_cli("inspect", src, option, reject=True)
                    header, first, second, end = self.run_cli("inspect", src, option, START)
                    self.assertEqual((header["xll_preroll_aus"], header["xll_preroll_samples"]), (1, count))
                    self.assertEqual([(f["au"], f["source_byte"], f["start_sample"]) for f in (first, second)],
                                     [(1, len(frames[0]), count), (2, len(frames[0] + frames[1]), count * 2)])
                    self.assertEqual(end["frames"], 2)
                    if self.caps["dts_native_xll_core_seek"]:
                        self.compare(src, option, channels, hz, expected, count, START)
                if option == HEIGHTS and self.caps["dts_native_fixed_heights_binaural_seek"]:
                    ears = self.render(raw, option, 2, hz, START, ears=True)
                    self.assertEqual(len(ears), 2 * count * 8)
                    self.compare(mkv, option, 2, hz, ears, count, START, ears=True)

    def test_hidden_preroll(self):
        # Start within AU 1. Edits already removed the entire wait, so
        # selecting the requested profile alone must preserve all audible PCM.
        for name, option, hz, count, channels in [("fixed", HEIGHTS, 48000, 512, 12),
                                                   ("ma-192000", MA, 192000, 2048, 2)]:
            if hz > 48000 and not self.caps["dts_native_xll_core_double_rate"]:
                continue
            raw = self.root / (name + "-split.dts")
            ref = self.reference(self.root / (name + ".dts"),
                                 "dts-fixed-heights" if option == HEIGHTS else "dts-xll-core")
            t = track(raw, hz, 8 if channels == 12 else 2, count=count)
            scale = count // 512
            # CodecDelay covers AU 0 and the first 1/3 ms of AU 1.
            # Leading Block padding is shorter and overlaps the same cut.
            mkv = self.root / "delay.mkv"
            entry = mkv_entry(8 if channels == 12 else 2, hz, codec_delay_ns=11_000_000)
            mkv.write_bytes(matroska_tracks([entry], [(1, 0, t.samples, -8_000_000, "xiph", 32)]))
            row, = self.run_cli("tracks", mkv)
            self.assertEqual(row.get("dts_profile_option"), option, row)
            self.assertNotIn("dts_start_option", row)
            if self.caps["dts_native_xll_core_seek"]:
                self.compare(mkv, option, channels, hz, clip(ref, 528 * scale, 3 * count, channels),
                             496 * scale)
            src = self.root / "trimmed.mp4"
            for fragmented in (False, True):
                for begin in (511, 544):
                    edits = ((begin, 400), (1040, 464))
                    data, positions = movie(pcm_track(), replace(t, edits=edits), movie_clock=48000,
                                            fragmented=fragmented, fragment_size=1)
                    pack_into(">I", data, data.index(b"ddts") - 8, 48000 << 16)
                    src.write_bytes(data)
                    row = self.run_cli("tracks", src)[1]
                    self.assertEqual(row["probe"], "first_lossless_access_unit")
                    self.assertEqual(row.get("dts_start_option"), START if begin < 512 else None)
                    opts = ("--stream", "1")
                    if begin < 512:
                        self.run_cli("inspect", src, option, *opts, reject=True)
                        opts += (START,)
                    header, first, second, _ = self.run_cli("inspect", src, option, *opts)
                    self.assertEqual(header["xll_preroll_samples"], count)
                    self.assertEqual([first["source_byte"], second["source_byte"]], positions[1][1:])
                    if self.caps["dts_native_xll_core_seek"]:
                        length = (begin + 400) * scale
                        expected = clip(ref, max(begin, 512) * scale, length, channels) + clip(
                            ref, 1040 * scale, 1504 * scale, channels)
                        self.compare(src, option, channels, hz, expected, length - max(begin, 512) * scale, *opts)
        invalid = subprocess.run([cli, "inspect", self.root / "core.dts", CORE, START], capture_output=True)
        self.assertEqual(invalid.returncode, 2)

    def test_replayed_lossless_start(self):
        if not self.caps["dts_native_fixed_heights_seek"]:
            self.skipTest("fixed heights seek unavailable")
        coded = track(self.root / "fixed-split.dts", 48000, 8)
        original = self.reference(self.root / "fixed.dts", "dts-fixed-heights")
        src = self.root / "replayed.mp4"
        for fragmented in (False, True):
            # The first edit is lossless, the second selects one sample
            # before XLL acquisition, and the third lies entirely in preroll.
            edits = ((1040, 496), (511, 400), (32, 64), (1040, 496))
            src.write_bytes(movie(replace(coded, edits=edits), movie_clock=48000, fragmented=fragmented)[0])
            entry, = self.run_cli("tracks", src)
            self.assertEqual(entry.get("dts_start_option"), START)
            self.run_cli("inspect", src, HEIGHTS, reject=True)
            tail = clip(original, 1040, 1536, 12)
            self.compare(src, HEIGHTS, 12, 48000, tail + clip(original, 512, 911, 12) + tail, 496, START)
            # Explicitly omitting the entire programme gives an empty WAVE.
            hidden = replace(coded, edits=((32, 64), (32, 64)))
            src.write_bytes(movie(hidden, movie_clock=48000, fragmented=fragmented)[0])
            self.assertEqual(self.render(src, HEIGHTS, 12, 48000, START), b"")

    def test_ma_clocks_and_edits(self):
        cases = [("ma-stereo", 48000, 512, 14, 2), ("ma-xch", 48000, 512, 15, 8),
                 ("ma-x96", 96000, 1024, 16, 1), ("fixed", 48000, 512, 14, 8)]
        if self.caps["dts_native_xll_core_double_rate"]:
            cases.extend((f"ma-{hz}", hz, 1024 if hz <= 96000 else 2048, 14, 2)
                         for hz in (64000, 88200, 96000, 128000, 176400, 192000))
        for name, hz, count, construction, channels in cases:
            with self.subTest(stream=name):
                raw = self.root / (name + ".dts")
                option = HEIGHTS if name == "fixed" else MA
                t = track(raw, hz, channels, construction=construction, count=count)
                t = replace(t, edits=((32, 640), (1024, 320)))
                factor = count // 512
                output = 12 if option == HEIGHTS else channels
                expected = self.reference(raw, "dts-fixed-heights" if option == HEIGHTS else "dts-xll-core")
                self.assertEqual(len(expected), len(t.samples) * count * output * 4)
                for fragmented in (False, True):
                    path = self.root / "selection.mp4"
                    data, offsets = movie(pcm_track(), t, movie_clock=t.clock, fragmented=fragmented, fragment_size=2)
                    pack_into(">I", data, data.index(b"ddts") - 8, t.clock << 16)
                    path.write_bytes(data)
                    row = self.run_cli("tracks", path)[1]
                    self.assertEqual((row.get("dts_profile_option"), row["channels"], row["sample_rate"]),
                                     (option, output, hz), row)
                    opts = ("--stream", "1")
                    frames = [r for r in self.run_cli("inspect", path, option, *opts) if r["type"] == "frame"]
                    self.assertEqual([(r["source_byte"], r["start_sample"], r["sample_count"]) for r in frames],
                                     [(off, i * count, count) for i, off in enumerate(offsets[1])])
                    if not self.caps["dts_native_xll_core_seek"]:
                        continue
                    if output != 1:
                        edited = clip(expected, 32 * factor, 672 * factor, output) + clip(
                            expected, 1024 * factor, 1344 * factor, output)
                        self.compare(path, option, output, hz, edited, 640 * factor, *opts)
                    if factor > 1 and channels == 2:
                        base = self.reference(raw, "dts-core")
                        self.compare(path, CORE, 2, t.clock, clip(base, 32, 672, 2) + clip(base, 1024, 1344, 2),
                                     640, *opts)

    def test_quicktime_dts_packets(self):
        path = self.root / "selected.mov"
        options = ("--stream", "1")
        cases = [("ma-stereo", 1, 0, 48000, 2), ("ma-stereo", 1, 512, 48000, 2),
                 ("fixed", 2, 512, 48000, 8)]
        if self.caps["dts_native_xll_core_double_rate"]:
            cases.append(("ma-96000", 2, 1024, 96000, 2))
        for name, version, frames, rate, channels in cases:
            with self.subTest(name=name, version=version, frames=frames):
                raw = self.root / (name + ".dts")
                units = hd(raw).samples
                path.write_bytes(quicktime(units, version=version, rate=rate, frames=frames, channels=channels))
                option, mode, out = ((HEIGHTS, "dts-fixed-heights", 12) if name == "fixed" else
                                     (MA, "dts-xll-core", channels))
                row = self.run_cli("tracks", path)[1]
                self.assertEqual((row.get("dts_profile_option"), row["channels"], row["sample_rate"]),
                                 (option, out, rate), row)
                if not self.caps["dts_native_xll_core_seek"]:
                    continue
                count = 512 * rate // 48000
                expected = self.reference(raw, mode)[count * out * 4:]
                self.compare(path, option, out, rate, expected, count, *options)
                if rate != 48000:
                    core = self.reference(raw, "dts-core")
                    self.compare(path, CORE, 2, 48000, core[512 * 2 * 4:], 512, *options)

    def test_quicktime_description_conflicts(self):
        path = self.root / "bad.mov"
        units = hd(self.root / "fixed.dts").samples
        mov = quicktime(units)
        # A non-QuickTime major brand, invalid compression ID and a
        # conflicting fixed byte count must not authorize bare dtsc.
        at = mov.index(b"dtsc") - 4
        bad = [quicktime(units, channels=12), quicktime(units, rate=96000, frames=1024),
               quicktime(units, frames=1024), quicktime(units, extra=pack(">I4s", 8, b"ddts")),
               quicktime([units[0] + units[1]], frames=1024, ticks=1024)]
        for offset, field in [(8, b"isom"), (at + 28, bytes(2)), (at + 64, pack(">I", 4))]:
            changed = mov.copy()
            changed[offset:offset+len(field)] = field
            bad.append(changed)
        for index, data in enumerate(bad):
            with self.subTest(index=index):
                path.write_bytes(data)
                self.assertFalse(self.run_cli("tracks", path)[1]["codec_supported"])
                self.run_cli("inspect", path, HEIGHTS, "--stream", "1", reject=True)

    def test_exss_clock(self):
        first = hd(self.root / "ma-96000.dts").samples[0]
        mkv = self.root / "clock.mkv"
        for hz in (96000, 48000):
            mkv.write_bytes(matroska_tracks([mkv_entry(2, hz)], [(1, 0, first, 0)]))
            row, = self.run_cli("tracks", mkv)
            self.assertEqual(row["codec_supported"], hz == 96000, row)
            for option, rate in [(MA, 96000), (CORE, 48000)]:
                info = self.run_cli("inspect", mkv, option, reject=hz != 96000)
                if hz == 96000:
                    self.assertEqual(info[0]["sample_rate"], rate)

    def test_embedded_x96_clock(self):
        raw = self.root / "ma-x96-upper.dts"
        path = self.root / "three-clocks.mp4"
        t = track(raw, 192000, 2, construction=16, count=2048)
        data, _ = movie(t, movie_clock=t.clock, fragmented=True, fragment_size=2)
        pack_into(">I", data, data.index(b"ddts") - 8, t.clock << 16)
        path.write_bytes(data)
        # The XLL channels here are independent. Only the lossy
        # 96/24 output requires the X96 extension decoder.
        profiles = [(CORE, 48000), (MA, 192000)]
        if self.caps["dts_native_x96"]:
            profiles.append(("--dts-native-96-24", 96000))
        for option, rate in profiles:
            info = self.run_cli("inspect", path, option)
            self.assertEqual(info[0]["sample_rate"], rate)
            self.assertEqual([f["sample_count"] for f in info if f["type"] == "frame"], [512 * rate // 48000] * 3)
        if self.caps["dts_native_x96"] and self.caps["dts_native_core_seek"] and self.caps["scene_adapt_bed"]:
            expected = self.render(self.root / "x96.dts", "--dts-native-96-24", 2, 96000, "--adapt-bed")
            self.compare(path, "--dts-native-96-24", 2, 96000, expected, 1024, "--adapt-bed")

    def test_conflicts(self):
        src = self.root / "invalid.mp4"
        t = track(self.root / "fixed.dts", 48000, 8)
        data, _ = movie(t, movie_clock=48000)
        ddts = data.index(b"ddts") + 4
        for index in (ddts + 13, ddts + 18, data.index(bytes.fromhex("02000850284bfa71")) + 8):
            with self.subTest(index=index):
                changed = bytearray(data)
                changed[index] ^= 2
                src.write_bytes(changed)
                bad, = self.run_cli("tracks", src)
                self.assertFalse(bad["codec_supported"], bad)
                self.assertNotIn("dts_profile_option", bad)
                self.run_cli("inspect", src, HEIGHTS, reject=True)


if __name__ == "__main__":
    cli, streams, fixture = sys.argv[1:4]
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]])
