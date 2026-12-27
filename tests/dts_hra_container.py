# SPDX-License-Identifier: Apache-2.0
"""DTS-HD HRA XXCH carriers on coded and edited MP4 and Matroska timelines."""
from array import array
from dataclasses import replace
import json
from pathlib import Path
from struct import iter_unpack, pack, pack_into, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import ebml, matroska_tracks, mkv_audio, wav_payload
from dts_hd_container_cli import dts_track
from dts_hd_mp4_cli import hd, movie
from dts_mp4_cli import clip, rows
from dts_xxch_reference_extensions import UNITS, WIDE, unit, wide_unit


OPTION = "--dts-native-hra"
HRA = ["FL", "FR", "FC", "LFE", "Lss", "Rss", "Lsr", "Rsr"]
CORE = ["FL", "FR", "FC", "LFE", "Ls", "Rs"]
STRIDE = len(HRA) * 4  # Interleaved float32.
# Starts are in Core ticks. Durations are in movie ticks.
EDITS = ((128, 576), (1080, 408))
PADDING_NS = 13_000_000


def rate(code, base=48000):
    return 2 * base if code in (12, 13) else base


def block_frames(hz):
    return 1024 if hz in (88200, 96000) else 512


def hra_movie(paths, fragmented, base=48000, movie_clock=48000, *, channels=8, decoded_rate=None):
    # Set the Core size, StreamConstruction and decoded AU clock (TS 102 114 E.2).
    tracks = [replace(hd(path, channels=channels, edits=EDITS), clock=base, rate=decoded_rate or rate(code, base))
              for code, path in paths.items()]
    data, _ = movie(*tracks, movie_clock=movie_clock, fragmented=fragmented, fragment_size=2)
    cursor = data.index(b"moov")
    for code, track in zip(paths, tracks):
        cursor = data.index(b"ddts", cursor) + 4
        core_bytes = ((int.from_bytes(track.samples[0][5:8], "big") >> 4) & 0x3fff) + 1
        duration = int(track.rate != base)
        layout = 31 if code == 0 else 9  # Table E-3: unlisted combinations use ChannelLayout.
        flags = duration << 30 | code << 25 | 1 << 24 | layout << 18 | core_bytes << 4
        bitrates = [len(sample) * 8 * base // 512 for sample in track.samples]
        # E.2.2. The AudioSampleEntry signals the base, ddts the full PCM clock.
        pack_into(">I", data, cursor - 12, base << 16)
        pack_into(">III", data, cursor, track.rate, max(bitrates), sum(bitrates) // len(bitrates))
        pack_into(">I", data, cursor + 13, flags)
        if channels == 7:
            pack_into(">H", data, cursor + 17, 0x1f)  # 5.1 plus rear centre.
        elif channels in WIDE:
            pack_into(">H", data, cursor + 17, WIDE[channels][1])
    return data


def hra_matroska(paths, base=48000):
    headers = [dts_track().replace(pack(">d", 48000), pack(">d", rate(code, base))) for code in paths]
    # Trim across two laces, once per Block. At 88.2 kHz the nearest
    # sample to 13 ms differs from doubling the rounded Core trim.
    block_ms = round(3 * 512 * 1000 / base)
    blocks = [(i, 0, hd(path).samples, pad, "ebml", block_ms)
              for i, (path, pad) in enumerate(zip(paths.values(), (PADDING_NS, -PADDING_NS)), 1)]
    return matroska_tracks(headers, blocks)


class HraContainers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        subprocess.run([fixture, cls.work], check=True)

    def invoke(self, *args):
        result = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def decode(self, mode, path, *options):
        dst = path.with_suffix(".f32le")
        report = json.loads(self.invoke(streams, "decode", mode, path, dst, *options))
        pcm = dst.read_bytes()
        dst.unlink()
        return report, pcm

    def inspect(self, path, hz, *options):
        report = rows(self.invoke(cli, "inspect", path, OPTION, *options))
        frames = [r for r in report if r["type"] == "frame"]
        block = block_frames(hz)
        self.assertEqual([(f["start_sample"], f["sample_count"], f["sample_rate"]) for f in frames],
                         [(i * block, block, hz) for i in range(3)])
        for frame in frames:
            self.assertEqual(len(frame["signal_ids"]), len(HRA))
            self.assertFalse(frame["compatibility_fallback"])
        return [(f["dts_profile"], f["access_unit_bytes"], f["elements"]) for f in frames]

    def render(self, path, hz, *options, channels=8):
        wav = path.with_suffix(".wav")
        target = "5.1" if channels == 6 else "7.1"
        adapt = ("--adapt-bed",) if channels == 7 else ()
        self.invoke(cli, "render", path, OPTION, "--target", target, *adapt, *options, "--overwrite", "-o", wav)
        content = wav.read_bytes()
        self.assertEqual(unpack_from("<HI", content, content.index(b"fmt ") + 10), (6 if channels == 6 else 8, hz))
        return wav_payload(wav)

    def check_ranges(self, src, hz, select, expected, boundary):
        # Backwards seek, cross a cut or AU boundary, then replay the same span.
        cuts = [(len(expected) // STRIDE - 1, 1), (boundary - 3, 12), (0, 15), (boundary - 3, 12)]
        schedule = src.with_suffix(".tsv")
        schedule.write_text("".join(f"{start} {count}\n" for start, count in cuts), encoding="ascii")
        pcm = self.render(src, hz, *select, "--ranges", schedule, "--interval", str(block_frames(hz)))
        self.assertEqual(pcm, b"".join(clip(expected, a, a + n) for a, n in cuts))

    def check_carriers(self, base, prefix, movie_clock):
        # Each construction in Table E-2 occurs once. Pair an embedded XXCH
        # with an external one and include both AU clocks in the last two files.
        for name, codes in (("ordinary.mp4", (3, 9)), ("fragmented.mp4", (5, 12)), ("laced.mkv", (8, 13))):
            source = self.work / name
            paths = {c: self.work / f"{prefix}xxch-{c}.dts" for c in codes}
            mkv = source.suffix == ".mkv"
            data = hra_matroska(paths, base) if mkv else hra_movie(paths, name == "fragmented.mp4", base, movie_clock)
            source.write_bytes(data)
            catalogue = rows(self.invoke(cli, "tracks", source))
            self.assertEqual(len(catalogue), len(paths))
            for i, (code, raw) in enumerate(paths.items()):
                with self.subTest(container=name, construction=code):
                    hz = rate(code, base)
                    factor = hz // base
                    row = catalogue[i]
                    self.assertTrue(row["codec_supported"], row)
                    self.assertEqual((row["stream"], row["channels"], row["sample_rate"]), (i, 8, hz))
                    self.assertEqual(row["dts_profile_option"], OPTION)
                    full = self.render(raw, hz)
                    for mode, clock, speakers in (("dts-hra", hz, HRA), ("dts-core", base, CORE)):
                        info, pcm = self.decode(mode, raw)
                        self.assertEqual((info["sample_rate"], info["speakers"]), (clock, speakers))
                        self.assertEqual((info["access_units"], info["frames"]), (3, 3 * block_frames(clock)))
                        packed, coded = self.decode(mode, source, "--coded-stream", str(i))
                        self.assertEqual(packed, info)
                        self.assertTrue(coded == pcm, f"{mode} PCM differs from the elementary stream")
                        if mode == "dts-hra":
                            self.assertTrue(array("f", full) == array("f", pcm), "7.1 render changed the HRA samples")

                    select = ("--stream", str(i))
                    self.assertEqual(self.inspect(source, hz, *select), self.inspect(raw, hz))
                    block = 512 * factor
                    self.assertEqual(len(full), 3 * block * STRIDE)
                    self.assertTrue(all(any(ch) for ch in zip(*iter_unpack("<8f", full))))
                    if mkv:
                        trim = round(PADDING_NS * hz / 1_000_000_000)
                        start = 0 if i == 0 else trim
                        expected = clip(full, start, start + 3 * block - trim)
                        boundary = block - start % block
                    else:
                        # Each end rounds up on the decoded grid, including
                        # the 90 kHz movie clock with 44.1/88.2 kHz audio.
                        windows = [(a * factor, a * factor + (n * hz + movie_clock - 1) // movie_clock)
                                   for a, n in EDITS]
                        expected = b"".join(clip(full, a, b) for a, b in windows)
                        boundary = windows[0][1] - windows[0][0]
                    self.assertTrue(self.render(source, hz, *select) == expected, "edited PCM mismatch")
                    self.check_ranges(source, hz, select, expected, boundary)

    def test_carriers(self):
        self.check_carriers(48000, "", 48000)

    def test_carriers_44100(self):
        self.check_carriers(44100, "44100-", 90000)

    def test_external_xxch_height_bed(self):
        # In a 7.1.4 target all twelve named feeds have a direct destination.
        # Check an MP4 edit spanning a change of XXCH partition, then seek
        # across the edit with predictor and filter history restored.
        raw, movie, wave = (self.work / f"height-bed.{ext}" for ext in ("dts", "mp4", "wav"))
        schedule = raw.with_suffix(".tsv")
        for doubled in (False, True):
            scale, code = (2, 0) if doubled else (1, 9)
            rate = 48000 * scale
            raw.write_bytes(b"".join(wide_unit(12, i, doubled) for i in range(UNITS)))
            info, pcm = self.decode("dts-hra", raw)
            self.assertEqual(info["speakers"], HRA + ["TFL", "TFR", "TBL", "TBR"])
            self.assertEqual((info["height_units"], info["fallback_units"]), (0, 0))
            expected = b"".join(clip(pcm, a * scale, (a + n) * scale, 12) for a, n in EDITS)
            boundary = EDITS[0][1] * scale
            cuts = [(boundary + 1, 49), (boundary - 8, 16), (0, 1), (boundary + 1, 49)]
            schedule.write_text("".join(f"{a} {n}\n" for a, n in cuts), encoding="ascii")
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    movie.write_bytes(hra_movie({code: raw}, fragmented, channels=12, decoded_rate=rate))
                    track, = rows(self.invoke(cli, "tracks", movie))
                    self.assertEqual((track["channels"], track["sample_rate"], track["dts_profile_option"]),
                                     (12, rate, OPTION))
                    args = (cli, "render", movie, OPTION, "--target", "7.1.4", "--overwrite", "-o", wave)
                    self.invoke(*args)
                    self.assertTrue(wav_payload(wave) == expected)
                    self.invoke(*args, "--ranges", schedule, "--interval", str(512 * scale))
                    self.assertTrue(wav_payload(wave) == b"".join(clip(expected, a, a + n, 12) for a, n in cuts))

    def test_baseband_clocks(self):
        # A 512-sample AU spans 2,048 ExSS ticks at 8 kHz. At 11.025 kHz
        # the only source of the XXCH clock is the enclosing Core.
        for hz, layer in ((8000, "xbr"), (11025, "none"), (32000, "xbr")):
            with self.subTest(rate=hz):
                raw = self.work / "baseband.dts"
                raw.write_bytes(b"".join(unit(i, 7, layer, hz, external=False, es=False) for i in range(3)))
                self.inspect(raw, hz)
                _, reference = self.decode("dts-hra", raw)
                self.check_ranges(raw, hz, (), reference, 512)

    def test_unsupported_x96_clock_preserves_compatible_core(self):
        raw = self.work / "x96-64000.dts"
        raw.write_bytes(unit(0, 7, "x96", 32000, external=True, es=False))
        info, _ = self.decode("dts-core", raw)
        self.assertEqual((info["sample_rate"], info["frames"]), (32000, 512))
        result = subprocess.run([cli, "inspect", raw, OPTION], capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(json.loads(result.stderr.splitlines()[0])["status"], -4)  # OOA_UNSUPPORTED

    def test_combined_corrections(self):
        # Table E-2 has no construction number for XBR with X96. The
        # component mask determines the clock even with X96 in the Core.
        for base in (44100, 48000):
            hz = 2 * base
            for count, external in ((5, False), (5, True), (6, False), (7, False), (7, True)):
                channels = count + 1
                raw = self.work / "combined.dts"
                raw.write_bytes(b"".join(unit(i, count, "xbr+x96", base, external=external, es=True)
                                         for i in range(3)))
                info, reference = self.decode("dts-hra", raw)
                self.assertEqual((info["channels"], info["sample_rate"], info["frames"]), (channels, hz, 3072))
                full = self.render(raw, hz, channels=channels)
                output = 6 if channels == 6 else 8
                for fmt in ("ordinary", "fragmented", "laced"):
                    with self.subTest(base=base, channels=channels, external=external, container=fmt):
                        if fmt == "laced":
                            source = self.work / "combined.mkv"
                            track = mkv_audio(b"A_DTS", channels=channels).replace(pack(">d", 48000), pack(">d", hz))
                            source.write_bytes(matroska_tracks([track], [(1, 0, hd(raw).samples, PADDING_NS,
                                                                           "ebml", round(1536000 / base))]))
                            expected = clip(full, 0, 3072 - round(hz * PADDING_NS / 1e9), output)
                        else:
                            source = self.work / "combined.mp4"
                            source.write_bytes(hra_movie({0: raw}, fmt == "fragmented", base, 90000,
                                                         channels=channels, decoded_rate=hz))
                            expected = b"".join(clip(full, a * 2, a * 2 + (n * hz + 89999) // 90000, output)
                                                for a, n in EDITS)
                        track, = rows(self.invoke(cli, "tracks", source))
                        self.assertTrue(track["codec_supported"], track)
                        self.assertEqual((track["sample_rate"], track["channels"]), (hz, channels))
                        packed, actual = self.decode("dts-hra", source, "--coded-stream", "0")
                        self.assertEqual(packed, info)
                        self.assertTrue(actual == reference)
                        self.assertTrue(self.render(source, hz, "--stream", "0", channels=channels) == expected)

    def test_stereo_xbr_track_clocks(self):
        # Equal AU sizes, different clocks. The third header mislabels
        # 44.1 kHz as 48 kHz. The two valid tracks remain selectable.
        raw = self.work / "44100-hra.dts"
        a, b = hd(raw).samples, hd(self.work / "hra.dts").samples
        stereo = mkv_audio(b"A_DTS", channels=2).replace(ebml("6264", b"\x10"), ebml("6264", b"\x18"))
        source = self.work / "xbr.mkv"
        source.write_bytes(matroska_tracks(
            [stereo.replace(pack(">d", 48000), pack(">d", 44100)), stereo, stereo],
            [(1, 0, a, 0, "fixed", 35), (2, 0, b, 0, "fixed", 32), (3, 0, a, 0, "fixed", 35)]))
        catalogue = rows(self.invoke(cli, "tracks", source))
        self.assertEqual([t["codec_supported"] for t in catalogue], [True, True, False])
        self.assertEqual([(t["sample_rate"], t["channels"]) for t in catalogue[:2]], [(44100, 2), (48000, 2)])
        _, reference = self.decode("dts-hra", raw)
        schedule = source.with_suffix(".tsv")
        schedule.write_text("1018 32\n12 517\n", encoding="ascii")
        wave = source.with_suffix(".wav")
        self.invoke(cli, "render", source, OPTION, "--stream", "0", "--target", "2.0", "-o", wave,
                    "--ranges", schedule, "--interval", "512")
        data = wave.read_bytes()
        self.assertEqual(unpack_from("<HI", data, data.index(b"fmt ") + 10), (2, 44100))
        expected = clip(reference, 1018, 1050, 2) + clip(reference, 12, 529, 2)
        self.assertTrue(array("f", wav_payload(wave)) == array("f", expected))

    def test_stereo_ranges(self):
        caps = json.loads(self.invoke(cli, "capabilities"))
        plans = []
        if caps["scene_adapt_bed"] and caps["dts_native_hra_seek"]:
            plans.append(("2.0", 12, "--adapt-bed"))
        if caps["dts_native_hra_binaural_seek"]:
            plans.append(("binaural", 3))
        for target, code, *options in plans:
            with self.subTest(target=target):
                src = self.work / f"xxch-{code}.dts"
                wave = src.with_suffix(".wav")
                schedule = src.with_suffix(".tsv")
                frames = 3 * block_frames(rate(code))
                args = [cli, "render", src, OPTION, "--target", target, *options, "--overwrite", "-o", wave]
                self.invoke(*args)
                full = wav_payload(wave)
                self.assertEqual(len(full), frames * 8)
                self.assertTrue(any(full))
                schedule.write_text(f"{frames - 17} 17\n300 800\n", encoding="ascii")
                self.invoke(*args, "--ranges", schedule, "--interval", "512")
                self.assertEqual(wav_payload(wave), full[-17 * 8:] + clip(full, 300, 1100, channels=2))

    def test_binaural_requires_48000(self):
        if not json.loads(self.invoke(cli, "capabilities"))["dts_native_hra_binaural_seek"]:
            self.skipTest("DTS-HD HRA binaural seek unavailable")
        schedule = self.work / "one.tsv"
        schedule.write_text("0 12\n", encoding="ascii")
        wave = self.work / "rejected.wav"
        for code in (3, 12):
            raw = self.work / f"44100-xxch-{code}.dts"
            for options in ((), ("--ranges", schedule)):
                with self.subTest(rate=rate(code, 44100), indexed=bool(options)):
                    result = subprocess.run([cli, "render", raw, OPTION, "--target", "binaural",
                                             *options, "-o", wave], capture_output=True)
                    self.assertEqual(result.returncode, 1)
                    self.assertFalse(wave.exists())

    def test_wrong_clock_only_rejects_the_affected_track(self):
        paths = {c: self.work / f"xxch-{c}.dts" for c in (8, 13)}
        for name in ("laced.mkv", "ordinary.mp4", "fragmented.mp4"):
            with self.subTest(container=name):
                # Keep both AUs intact. Change only the X96 track's declared clock.
                source = self.work / name
                if source.suffix == ".mkv":
                    data = hra_matroska(paths).replace(pack(">d", 96000), pack(">d", 48000), 1)
                else:
                    data = hra_movie(paths, name == "fragmented.mp4")
                    second = data.index(b"ddts", data.index(b"ddts") + 4)
                    pack_into(">I", data, second + 4, 48000)
                source.write_bytes(data)
                good, bad = rows(self.invoke(cli, "tracks", source))
                self.assertTrue(good["codec_supported"])
                self.assertEqual(good["channels"], 8)
                self.assertFalse(bad["codec_supported"])
                self.assertEqual(bad["channels"], 8 if source.suffix == ".mkv" else None)
                result = subprocess.run([cli, "inspect", source, OPTION, "--stream", "1"],
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 1)
                self.assertEqual(bad["diagnostic"]["message"], result.stderr.splitlines()[-1])


if __name__ == "__main__":
    cli, streams, fixture = sys.argv[1:4]
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]])
