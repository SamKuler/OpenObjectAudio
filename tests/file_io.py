# SPDX-License-Identifier: Apache-2.0
"""File cursors against independent CLI rendering of the authored JOC room signal."""
from array import array
from concurrent.futures import ThreadPoolExecutor
from fractions import Fraction
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from threading import Barrier
import unittest
from unittest.mock import patch

from coded_mp4_fixture import movie
from cli_tests import (ROOM_44100, eac3_crc, ec3_specific_box, ebml, matroska, matroska_tracks, mkv_audio, mkv_block,
                       mkv_headers, mp4_tracks, put_bits)
from python_wrapper_tests import concatenate, polar_outputs, preload_sanitizer, run_native, wav_planes
from truehd_containers import access_units
from truehd_render import timeline
from truehd_render_clock import stream as truehd_stream

ROOM = Path(__file__).with_name("c_api_room.ec3")
VP8 = ebml("83", b"\x01") + ebml("86", b"V_VP8") + ebml("e0", ebml("b0", b"\x10") + ebml("ba", b"\x10"))
AU = 1536
# The CLI keeps the full JOC filter response on raw input. Matroska addresses codec-valid samples.
LEAD, TAIL = 577, 575


def patch_frame(source, *fields):
    data = bytearray(source)
    for offset, width, value in fields:
        put_bits(data, offset, width, value)
    data[-2:] = eac3_crc(data).to_bytes(2, "big")
    return bytes(data)


def interval(planes, first, end):
    return [p[first:end] for p in planes]


class FileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        caps = lib.capabilities()
        if not (caps["joc"] and caps["oamd_render"]):
            raise unittest.SkipTest("requires native JOC rendering")
        cls.binaural = caps["oamd_binaural"]
        rows = run_native([cli, "inspect", ROOM], check=True, stdout=subprocess.PIPE).stdout.splitlines()
        frame, = (r for r in map(json.loads, rows) if r["type"] == "frame")
        cls.joc_bit = frame["inspect_joc_source"]["source_bit_offset"]
        sequence = cls.joc_bit + 20
        cls.oamd_bit = frame["inspect_oamd_source"]["source_bit_offset"]
        cls.bed_mask = cls.oamd_bit + 16
        trim, = (item for item in frame["controls"] if item["trim_present"])
        cls.warp_bit = cls.oamd_bit + trim["body_bit_offset"]
        room = ROOM.read_bytes()
        cls.units = [patch_frame(room, (sequence, 10, i)) for i in range(6)]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        self.raw = self.work / "continuous.ec3"
        self.raw.write_bytes(b"".join(self.units))

    def reference(self, layout, programme=0, *, native_profile=None):
        path = self.work / f"reference-{layout}.wav"
        profile = ["--native-profile", native_profile] if native_profile else []
        run_native([cli, "render", self.raw, "--target", layout, "--programme", str(programme), *profile, "-o", path],
                       check=True, stdout=subprocess.DEVNULL)
        rows = map(json.loads, path.with_suffix(".wav.jsonl").read_text().splitlines())
        segments = [r for r in rows if r["type"] == "segment"]
        names = [s["name"] for s in segments[0]["speakers"]]
        planes = wav_planes(path)
        for segment in segments[1:]:
            for channel, samples in zip(planes, wav_planes(self.work / segment["file"])):
                channel.extend(samples)
        self.assertTrue(any(map(any, planes)))
        return names, planes

    def read_block(self, audio, expected, pos, count):
        block = audio.read(count)
        self.assertIsNotNone(block, f"early EOF at sample {pos}")
        self.assertEqual(block.start_sample, pos)
        self.assertTrue(0 < block.sample_count <= count)
        self.assertEqual(len(block.planes), len(expected))
        for channel, (plane, ref) in enumerate(zip(block.planes, expected)):
            self.assertEqual(plane.typecode, "f")
            self.assertEqual(len(plane), block.sample_count)
            self.assertEqual(plane, ref[pos:pos + block.sample_count], f"channel {channel} at sample {pos}")
        return block

    def drain(self, audio, expected, pos=0, size=509):
        while pos < len(expected[0]):
            pos += self.read_block(audio, expected, pos, size).sample_count
        self.assertIsNone(audio.read(size))
        self.assertEqual(audio.frame_count, len(expected[0]))

    def check_failed_reads(self, audio, first):
        for _ in range(2):
            with self.assertRaises(ooa.Error) as retry:
                audio.read(4096)
            self.assertEqual(retry.exception.diagnostic, first.diagnostic)

    def test_raw_read_sizes_and_owned_blocks(self):
        for layout, size in (("2.0", 73), ("5.1", 509), ("5.1.2", 1536), ("5.1.4", 2047),
                             ("7.1", 1024), ("7.1.2", 127), ("7.1.4", 1024), ("7.1.6", 1025),
                             ("9.1.4", 511), ("9.1.6", 32768), ("5.1.2-top-front", 256),
                             ("5.1.6", 2048), ("9.1", 1023), ("9.1.2", 3072)):
            with self.subTest(layout=layout):
                names, ref = self.reference(layout)
                self.assertEqual(len(ref[0]), LEAD + AU * len(self.units) + TAIL)
                with lib.open(self.raw, layout=layout) as audio:
                    self.assertEqual((audio.stream, audio.programme, audio.sample_rate), (0, 0, 48000))
                    self.assertEqual([s.name for s in audio.speakers], names)
                    with self.assertRaises(ValueError):
                        audio.read(0)
                    held = self.read_block(audio, ref, 0, 1103)
                    self.drain(audio, ref, held.sample_count, size)
                    self.assertIsNone(audio.read(1))
                self.assertEqual(list(held.planes), interval(ref, 0, held.sample_count))
                audio.close()
                with self.assertRaises(ooa.ClosedError):
                    audio.read(1)

    def test_selected_profile_after_joc_splice_and_seek(self):
        if lib.io_abi < (1, 8):
            self.skipTest("requires file profile selection")
        # Warp moves each top side's two equal-power sends to the top rear.
        # Sequence 0 after 1 creates a new renderer and drains the old tail.
        pair = b"".join(patch_frame(u, (self.bed_mask, 10, 1 << 6), (self.warp_bit, 2, 1))
                        for u in self.units[:2])
        self.raw.write_bytes(pair * 2)
        options = dict(layout="5.1.4", native_profile="ooa-room-v1")
        _, expected = self.reference(**options)
        split = LEAD + 2 * AU + TAIL
        self.assertEqual(len(expected[0]), 2 * split)
        for begin in (0, split):
            self.assertEqual([i for i, p in enumerate(expected) if any(p[begin:begin+split])], [8, 9])
        with lib.open(self.raw, **options) as audio:
            self.drain(audio, expected)
            audio.seek(sample=split - 33)
            self.drain(audio, expected, split - 33)
        out = self.work / "warp.wav"
        lib.render_file(self.raw, out, start_sample=split - 512, frame_count=2048, **options)
        self.assertEqual(wav_planes(out), interval(expected, split - 512, split + 1536))

    def test_file_profile_negotiation(self):
        if lib.io_abi < (1, 8):
            self.skipTest("requires file profile selection")
        out = self.work / "export.wav"
        with self.assertRaises(ValueError):
            lib.open(self.raw, layout="2.0", native_profile="unknown")
        with self.assertRaises(ValueError):
            lib.render_file(self.raw, out, layout=polar_outputs(ooa.Speaker), native_profile="ooa-room-v1")
        # A 1.7 file library could silently use the default for a valid stream.
        with patch.object(lib._file_io, "abi", (1, 7)):
            with lib.open(self.raw, layout="5.1") as audio:
                self.assertEqual(audio.read(1).sample_count, 1)
            with self.assertRaises(ooa.Error) as opening:
                lib.open(self.raw, layout="5.1", native_profile="ooa-room-v1")
            with self.assertRaises(ooa.Error) as exporting:
                lib.render_file(self.raw, out, layout="5.1", native_profile="ooa-room-v1")
            self.assertEqual((opening.exception.status, exporting.exception.status), (-10, -10))
        self.assertFalse(out.exists())

    def test_binaural_profile_uses_the_virtual_layout(self):
        if not self.binaural or lib.io_abi < (1, 8):
            self.skipTest("requires native binaural file profile selection")
        # A 7.1.4 virtual room has no top-side speakers. The polar profile
        # spreads the unmatched pair by direction before binaural filtering.
        self.raw.write_bytes(b"".join(patch_frame(u, (self.bed_mask, 10, 1 << 6)) for u in self.units))
        options = dict(layout="binaural", native_profile="ooa-polar-v1")
        _, expected = self.reference(**options)
        with lib.open(self.raw, layout="binaural") as default:
            self.assertNotEqual(concatenate(iter(lambda: default.read(511), None)), expected)
        with lib.open(self.raw, **options) as audio:
            self.drain(audio, expected)
            audio.seek(sample=AU + 31)
            self.drain(audio, expected, AU + 31)

    def test_custom_speaker_seek_and_export(self):
        from ooa import render
        if not hasattr(render, "POLAR_PROFILE"):
            self.skipTest("installed Python package predates physical file and TrueHD targets")
        speakers = polar_outputs(ooa.Speaker)
        out = self.work / "custom.wav"
        if lib.io_abi < (1, 3):
            with self.assertRaises(ooa.Error) as opening:
                lib.open(self.raw, layout=speakers)
            with self.assertRaises(ooa.Error) as exporting:
                lib.render_file(self.raw, out, layout=speakers)
            self.assertEqual((opening.exception.status, exporting.exception.status), (-10, -10))
            self.assertFalse(out.exists())
            return
        with self.assertRaises(ValueError):
            lib.open(self.raw, layout=[])
        with self.assertRaises(ValueError):
            lib.render_file(self.raw, out, layout=(*speakers, ooa.Speaker(19, "custom", 66, (0, 0, 1))))
        self.assertFalse(out.exists())

        # Render the native frames directly. File playback must preserve
        # both ends of the JOC response, including the final filter block.
        with lib.decoder(intent="scene", native=True) as decoder:
            events = decoder.decode(ooa.read_chunks(self.raw, 31))
            config = next(events)
            with lib.renderer(speakers, profile="oamd", sample_rate=config.sample_rate, epoch=config.epoch) as renderer:
                blocks = []
                for frame in events:
                    with frame:
                        blocks.append(renderer.process(frame))
        expected = concatenate(blocks)
        self.assertEqual(len(expected[0]), LEAD + len(self.units) * AU + TAIL)
        self.assertEqual([i for i, p in enumerate(expected) if not any(p)], [0, 61])
        supplied = list(speakers)
        with lib.open(self.raw, layout=supplied) as audio:
            supplied.clear()
            self.assertEqual((audio.layout, audio.speakers), (speakers, speakers))
            held = self.read_block(audio, expected, 0, 8192)
            for start in (2 * AU + 37, 1, len(expected[0]) - 101):
                self.assertEqual(audio.seek(sample=start), start)
                self.read_block(audio, expected, start, 193)
            audio.seek(sample=0)
            self.drain(audio, expected)
        self.assertEqual(audio.speakers, speakers)
        self.assertEqual(list(held.planes), interval(expected, 0, held.sample_count))
        result = lib.render_file(self.raw, out, layout=speakers[::-1], start_sample=1551, frame_count=3101)
        self.assertEqual((result.speakers, result.frame_count), (speakers[::-1], 3101))
        self.assertEqual(wav_planes(out), interval(expected[::-1], 1551, 4652))

    def test_stream_and_programme_selection(self):
        # First programme maps to sides, second to top rears. Only track 3 carries both.
        tracks = [VP8, mkv_audio(language="eng"), mkv_audio(language="jpn", title="日本語", default=False)]
        blocks = []
        for i, frame in enumerate(self.units):
            sides = patch_frame(frame, (self.bed_mask, 10, 1 << 3))
            pair = sides + patch_frame(frame, (18, 3, 1))
            blocks.extend([(2, i * 32, sides, 0), (3, i * 32, pair, 0)])
        path = self.work / "tracks.mkv"
        path.write_bytes(matroska_tracks(tracks, blocks))
        directory = lib.probe(path)
        selected = lib.probe(path, stream=2)
        single = lib.probe(path, stream=2, programme=1)
        self.assertEqual([(s.index, s.codec, s.language, s.sample_rate) for s in directory.streams],
                         [(1, "eac3", "eng", 48000), (2, "eac3", "jpn", 48000)])
        self.assertEqual(directory.streams[1].title, "日本語")
        self.assertEqual(directory.programmes, ())
        self.assertEqual([(p.stream, p.programme, p.sample_rate) for p in selected.programmes],
                         [(2, 0, 48000), (2, 1, 48000)])
        self.assertEqual(single.programmes, selected.programmes[1:])
        for selection in ({}, {"stream": 0}, {"stream": 1, "programme": 1}):
            with self.subTest(selection=selection), self.assertRaises(ooa.Error):
                lib.open(path, layout="7.1.4", **selection)

        # Keep the native programme ID and encoded bytes identical to the selected track.
        self.raw.write_bytes(b"".join(payload for track, _, payload, _ in blocks if track == 3))
        _, ref = self.reference("7.1.4", programme=1)
        expected = interval(ref, LEAD, -TAIL)
        self.assertEqual([i for i, plane in enumerate(expected) if any(plane)], [10, 11])
        with lib.open(path, stream=2, programme=1, layout="7.1.4") as audio:
            self.assertEqual((audio.stream, audio.programme), (2, 1))
            self.drain(audio, expected)
        result = lib.render_file(path, self.work / "programme.wav", stream=2, programme=1, layout="7.1.4")
        self.assertEqual(result.frame_count, len(expected[0]))
        self.assertEqual(wav_planes(result.path), expected)

    def test_automatic_selection_skips_unsupported_audio(self):
        path = self.work / "single-candidate.mka"
        path.write_bytes(matroska_tracks(
            [mkv_audio(b"A_PCM/INT/LIT"), mkv_audio(default=False)],
            [(1, 0, bytes(32), 0), (2, 0, self.units, 0, "fixed", 192)]))
        with self.assertRaises(ooa.Error) as unsupported:
            lib.open(path, layout="2.0", stream=0)
        self.assertEqual(unsupported.exception.status_name, "unsupported")
        _, ref = self.reference("2.0")
        with lib.open(path, layout="2.0") as audio:
            self.assertEqual(audio.stream, 1)
            self.drain(audio, interval(ref, LEAD, -TAIL))

    def test_mp4_joc_directory_and_cli_edit(self):
        # The sample entry declares two channels. dec3 describes the encoded 5.0 programme.
        path = self.work / "room.mp4"
        path.write_bytes(mp4_tracks([(self.units, 192, 2880, 90000)]))
        track, = lib.probe(path).streams
        self.assertEqual((track.codec, track.channels, track.sample_rate), ("eac3", 5, 48000))
        row = json.loads(run_native([cli, "tracks", path], check=True, stdout=subprocess.PIPE).stdout)
        self.assertEqual((row["codec"], row["channels"], row["sample_rate"]), ("eac3", 5, 48000))
        self.assertEqual([p.programme for p in lib.probe(path, stream=0).programmes], [0])
        # The edit ends at AU 2. Flushing the JOC filters there would change
        # the final 512 samples compared with rendering the complete stream.
        _, ref = self.reference("5.1")
        out = self.work / "edit.wav"
        run_native([cli, "render", path, "--target", "5.1", "-o", out], check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(wav_planes(out), interval(ref, LEAD + 192, LEAD + 3072))

        for stream in (None, 0):
            with lib.open(path, stream=stream, layout="5.1") as audio:
                self.assertEqual(audio.frame_count, 2880)
                self.drain(audio, wav_planes(out), size=317)

    def test_movie_replays_gaps_and_seeks(self):
        # Both movie and media clock endpoints matter. Read backwards after
        # crossing several access units, then revisit the same source span.
        edits = [(13, -1), (2345, 8640), (11, -1), (888, 1), (2345, 8640), (17, -1)]
        size = sum(n for n, _ in edits)
        layouts = ["7.1.4", "binaural"] if self.binaural else ["7.1.4"]
        references = {layout: self.reference(layout)[1] for layout in layouts}
        for origin in (None, 0, (1 << 33) + 73, (1 << 63) - 1 - 2880 * len(self.units)):
            absolute = [(n, ticks + (origin or 0) if ticks >= 0 else ticks) for n, ticks in edits]
            data, _ = movie(self.units, [2880] * len(self.units), b"ec-3", ec3_specific_box(self.units),
                            scale=90000, channels=5, movie_scale=48000, edits=absolute,
                            start=origin, edit_version=1)
            src = self.work / f"replay-{origin}.mp4"
            src.write_bytes(data)
            for layout, planes in references.items():
                with self.subTest(layout=layout, origin=origin):
                    expected = []
                    for plane in planes:
                        late = plane[LEAD + 4608:LEAD + 4608 + 2345]
                        zero = array("f", [0.]) * 17
                        expected.append(zero[:13] + late + zero[:11] + plane[LEAD + 1:LEAD + 889] + late + zero)
                    with lib.open(src, layout=layout) as audio:
                        self.assertEqual((audio.stream, audio.frame_count), (1, size))
                        self.drain(audio, expected, size=203)
                        for pos in (size - 3, 12, 2358, 2369, 3257, 120, 0):
                            audio.seek(sample=pos)
                            self.read_block(audio, expected, pos, 57)
                        audio.seek(sample=2367)
                        with self.assertRaises(ooa.Error):
                            audio.seek(sample=size + 1)
                        self.drain(audio, expected, 2367)
                    out = self.work / f"excerpt-{layout}-{origin}.wav"
                    lib.render_file(src, out, stream=1, layout=layout, start_sample=2331, frame_count=1071)
                    self.assertEqual(wav_planes(out), interval(expected, 2331, 3402))

    def test_fragmented_movie_cli_clock(self):
        # A 577-sample filter offset cannot be expressed in whole 90 kHz
        # ticks. Absolute time at this origin exceeds int64 on a shared clock.
        origin = (1 << 63) - 1 - 2880 * len(self.units)
        data, _ = movie(self.units, [2880] * len(self.units), b"ec-3", ec3_specific_box(self.units),
                        scale=90000, channels=5, movie_scale=48000, edits=[], start=origin)
        src = self.work / "late.mp4"
        src.write_bytes(data)
        out = self.work / "late.wav"
        run_native([cli, "render", src, "--target", "5.1", "-o", out], check=True, stdout=subprocess.DEVNULL)
        _, ref = self.reference("5.1")
        self.assertEqual(wav_planes(out), interval(ref, LEAD, -TAIL))
        rows = [json.loads(r) for r in (self.work / "late.wav.jsonl").read_text().splitlines()]
        packets = [r for r in rows if r["type"] == "packet"]
        self.assertEqual([r["pts"]["ticks"] for r in packets], [origin + i * 2880 for i in range(len(self.units))])
        zero = Fraction(rows[0]["frame_origin_ticks"], 90000)
        for frame in (r for r in rows if r["type"] == "frame"):
            t = frame["pts"]
            self.assertEqual(zero + Fraction(t["ticks"] * t["num"], t["den"]),
                             Fraction(origin, 90000) + Fraction(frame["start_sample"], 48000))

    def test_mp4_stream_and_programme_are_independent(self):
        pairs = [patch_frame(unit, (self.bed_mask, 10, 1 << 3)) + patch_frame(unit, (18, 3, 1))
                 for unit in self.units]
        path = self.work / "two-tracks.m4a"
        path.write_bytes(mp4_tracks([(self.units, 0, 2880, 48000), (pairs, 127, 3017, 96000)]))
        with self.assertRaises(ooa.Error) as ambiguous:
            lib.open(path, layout="7.1.4")
        self.assertEqual(ambiguous.exception.status_name, "invalid_argument")
        programmes = lib.probe(path, stream=1).programmes
        self.assertEqual([(p.stream, p.programme) for p in programmes], [(1, 0), (1, 1)])
        self.raw.write_bytes(b"".join(pairs))
        _, ref = self.reference("7.1.4", programme=1)
        with lib.open(path, stream=1, programme=1, layout="7.1.4") as audio:
            self.assertEqual((audio.stream, audio.programme, audio.frame_count), (1, 1, 3017))
            self.drain(audio, interval(ref, LEAD + 127, LEAD + 3144))

    def test_mp4_first_access_unit_error_uses_file_offset(self):
        path = self.work / "bad-first.m4a"
        for start in (None, 0):
            data, offset = movie(self.units, [1536] * len(self.units), b"ec-3", ec3_specific_box(self.units),
                                 scale=48000, channels=5, movie_scale=48000, edits=[], start=start)
            damaged = bytearray(data)
            damaged[offset] ^= 1
            path.write_bytes(damaged)
            with self.assertRaises(ooa.Error) as probe:
                lib.probe(path, stream=1)
            with self.assertRaises(ooa.Error) as opening:
                lib.open(path, stream=1, layout="5.1")
            for error in (probe.exception, opening.exception):
                self.assertEqual(error.diagnostic["byte"], offset)

    def test_known_movie_bounds_precede_decoder_preroll(self):
        # A bad final AU must only matter if the requested range is valid.
        for edits in ([], [(768, 1536)], [(73, -1), (768, 1536)]):
            data, pos = movie(self.units, [AU] * len(self.units), b"ec-3", ec3_specific_box(self.units),
                              scale=48000, channels=5, movie_scale=48000, edits=edits)
            damaged = bytearray(data)
            damaged[pos + sum(map(len, self.units[:-1]))] ^= 1
            path = self.work / "tail.mp4"
            path.write_bytes(damaged)
            with lib.open(path, layout="2.0") as audio:
                end = audio.frame_count
                with self.assertRaises(ooa.Error) as seek:
                    audio.seek(sample=end + 1)
                self.assertEqual(seek.exception.status_name, "invalid_argument")
                self.assertEqual(audio.read(1).start_sample, 0)
            with self.assertRaises(ooa.Error) as export:
                lib.render_file(path, self.work / "too-long.wav", layout="2.0", start_sample=end - 1, frame_count=2)
            self.assertEqual(export.exception.status_name, "invalid_argument")
            self.assertFalse((self.work / "too-long.wav").exists())

    def test_mp4_edits_cannot_hide_broken_input(self):
        path = self.work / "bad.mp4"
        data, pos = movie(self.units, [1536] * len(self.units), b"ec-3", ec3_specific_box(self.units),
                          scale=48000, channels=5, movie_scale=48000, edits=[(24, 0), (80, -1), (49, 1560)])
        bad = bytearray(data)
        bad[pos + sum(map(len, self.units[:-1]))] ^= 1
        path.write_bytes(bad)
        with lib.open(path, layout="5.1") as audio:
            delivered = 0
            while delivered < 153:
                block = audio.read(509)
                self.assertIsNotNone(block)
                delivered += block.sample_count
            self.assertEqual(delivered, 153)
            with self.assertRaises(ooa.Error) as failed:
                audio.read(1)
            self.check_failed_reads(audio, failed.exception)
        for count in (None, 153):
            with self.assertRaises(ooa.Error):
                lib.render_file(path, self.work / "partial.wav", layout="5.1", frame_count=count)
            self.assertFalse((self.work / "partial.wav").exists())

    def test_mixed_matroska_directory_and_independent_cursors(self):
        if not lib.capabilities()["truehd_render"]:
            self.skipTest("requires TrueHD rendering")
        # Restore the track's shared E-AC-3 syncword at the start of each lace.
        compression = ebml("4254", b"\x03") + ebml("4255", self.units[0][:2])
        encoding = ebml("6d80", ebml("6240", ebml("5034", compression)))
        tracks = [VP8, mkv_audio(b"A_PCM/INT/LIT", title="Ref", language="eng", default=False),
                  mkv_audio(b"A_TRUEHD", channels=8, title="旁白", language="zho", default=False),
                  mkv_audio(channels=5, title="日本語", language="jpn", codec_delay_ns=2_000_000) + encoding]
        raw = self.work / "reference.thd"
        data = timeline()
        raw.write_bytes(data)
        units = access_units(data)
        path = self.work / "mixed.mkv"
        path.write_bytes(matroska_tracks(tracks, [
            (2, 0, bytes(32), 0), (3, 0, units[:6], 2_000_000, "ebml", 5),
            (4, 0, [u[2:] for u in self.units], -1_000_000, "fixed", 192), (3, 5, b"".join(units[6:]), 0)]))
        expected = [(1, "pcm_s16le", 1, "eng", "Ref", False), (2, "truehd", 8, "zho", "旁白", False),
                    (3, "eac3", 5, "jpn", "日本語", True)]
        streams = lib.probe(path).streams
        self.assertEqual([(s.index, s.codec, s.channels, s.language, s.title, s.is_default) for s in streams],
                         expected)
        rows = map(json.loads, run_native([cli, "tracks", path], check=True, stdout=subprocess.PIPE).stdout.splitlines())
        self.assertEqual([(r["stream"], r["codec"], r["channels"], r["language"], r["title"], r["default"])
                          for r in rows if r["media_type"] == "audio"], expected)
        for stream, status in ((None, "invalid_argument"), (0, "invalid_argument"),
                               (1, "unsupported"), (4, "not_found")):
            with self.subTest(stream=stream):
                with self.assertRaises(ooa.Error) as failure:
                    lib.open(path, stream=stream, layout="5.1")
                self.assertEqual((failure.exception.status_name, failure.exception.diagnostic["stage"]),
                                 (status, "select_stream"))

        # The first TrueHD Block loses 96 of 240 samples. The JOC Block loses
        # 96 at the head where CodecDelay overlaps its 48-sample trim.
        wave = raw.with_suffix(".wav")
        run_native([cli, "render", raw, "--target", "5.1", "-o", wave], check=True, stdout=subprocess.DEVNULL)
        thd = [p[:144] + p[240:] for p in wav_planes(wave)]
        _, ref = self.reference("5.1")
        joc = interval(ref, LEAD + 96, -TAIL)
        self.assertEqual((len(thd[0]), len(joc[0])), (257, 9120))
        with lib.open(path, layout="5.1", stream=2) as a, lib.open(path, layout="5.1", stream=3) as b:
            self.assertEqual((a.programme, b.programme), (3, 0))
            pos = self.read_block(b, joc, 0, 173).sample_count
            a.seek(sample=143)
            self.read_block(b, joc, pos, 53)
            b.seek(sample=6103)
            self.drain(a, thd, 143)
            self.drain(b, joc, 6103)

    def test_truehd_matroska_header_stripping_per_lace(self):
        caps = lib.capabilities()
        if not caps["truehd_render"]:
            self.skipTest("requires TrueHD rendering")
        # These four AU boundaries share their first byte. The first packet
        # exceeds 64 KiB and the second Block packs three unequal laces.
        starts = (0, 86, 103, 120, 137)
        data = truehd_stream(starts[-1] * 40)
        units = access_units(data)
        packets = [b"".join(units[a:b])[1:] for a, b in zip(starts, starts[1:])]
        compression = ebml("4254", b"\x03") + ebml("4255", data[:1])
        encoding = ebml("6d80", ebml("6240", ebml("5034", compression)))
        track = mkv_audio(b"A_TRUEHD", channels=8, codec_delay_ns=1_000_000) + encoding
        path = self.work / "stripped.mka"
        path.write_bytes(matroska_tracks([track], [
            (1, 0, packets[0], 1_000_000),
            (1, 72, packets[1:], -15_000_000, "ebml", 42)]))

        raw = self.work / "clock.thd"
        raw.write_bytes(data)
        boundary = starts[1] * 40
        layouts = ["5.1", "binaural"] if caps["truehd_binaural"] else ["5.1"]
        for layout in layouts:
            wave = self.work / f"clock-{layout}.wav"
            run_native([cli, "render", raw, "--target", layout, "-o", wave], check=True, stdout=subprocess.DEVNULL)
            # CodecDelay and the first Block's tail each remove 48 frames.
            # The second Block loses one whole 680-frame lace plus 40 frames.
            expected = [p[48:boundary - 48] + p[boundary + 720:] for p in wav_planes(wave)]
            index = self.work / f"clock-{layout}.idx"
            for reused in (False, True):
                with self.subTest(layout=layout, reused=reused), lib.open(
                        path, layout=layout, index_path=index) as audio:
                    self.assertEqual(audio.stats.index_reused, reused)
                    self.assertEqual(audio.stats.scan_bytes, 0 if reused else len(data))
                    self.assertEqual(audio.frame_count, 4664)
                    for pos in (4600, boundary - 96 - 1, 0):
                        audio.seek(sample=pos)
                        self.drain(audio, expected, pos, 157)

    def test_laced_block_edges_and_codec_delay(self):
        _, ref = self.reference("5.1")
        # Each 40 ms trim crosses a 32 ms packet. The 2 ms CodecDelay overlaps the head trim.
        kept = interval(ref, LEAD + 1920, -TAIL - 1920)
        for mode in ("fixed", "xiph", "ebml"):
            with self.subTest(mode=mode):
                path = self.work / f"{mode}.mka"
                path.write_bytes(matroska([(0, self.units[:3], -40_000_000, mode, 96),
                                           (96, self.units[3:], 40_000_000, mode, 96)],
                                          codec_delay_ns=2_000_000))
                with lib.open(path, layout="5.1") as audio:
                    self.drain(audio, kept)
                    self.assertEqual(audio.seek(sample=2679), 2679)
                    self.drain(audio, kept, 2679, 2048)

        path = self.work / "delay.mka"
        path.write_bytes(matroska([(0, self.units, -1_000_000, "fixed", 192)], codec_delay_ns=2_000_000))
        with lib.open(path, layout="5.1") as audio:
            self.drain(audio, interval(ref, LEAD + 96, -TAIL))

    def test_timed_continuations_keep_the_primary_sample_clock(self):
        _, ref = self.reference("5.1")
        # A timed lace completes the first AU. The final AU spans two Blocks.
        # Its syncword assigns all 1536 samples to the Block with the 2 ms crop.
        a, b, c, d, e, f = self.units
        blocks = [(0, [a[:3], a[3:]], 0, "ebml", 32),
                  (32, [b, c], 0, "fixed", 64),
                  (96, [d, e, f[:2]], 2_000_000, "xiph", 96),
                  (160, f[2:], 0)]
        path = self.work / "continuations.mka"
        path.write_bytes(matroska(blocks, codec_delay_ns=4_000_000))
        expected = interval(ref, LEAD + 192, -TAIL - 96)
        with lib.open(path, layout="5.1") as audio:
            self.drain(audio, expected)
            self.assertEqual(audio.seek(sample=7200), 7200)
            self.drain(audio, expected, 7200)

    def test_codec_delay_uses_decoded_rate(self):
        _, ref = self.reference("5.1")
        # 11 µs rounds to zero at the declared rate, one sample at the coded rate.
        for delay, padding, skip in ((60_000_000, -1_000_000, 2880), (11_000, 0, 1)):
            with self.subTest(delay_ns=delay):
                track = mkv_audio(codec_delay_ns=delay).replace(
                    ebml("b5", struct.pack(">d", 48000)), ebml("b5", struct.pack(">d", 44100)))
                path = self.work / "clock.mka"
                path.write_bytes(matroska_tracks([track], [(1, 0, self.units, padding, "fixed", 192)]))
                self.assertEqual(lib.probe(path).streams[0].sample_rate, 44100)
                with lib.open(path, layout="5.1") as audio:
                    self.assertEqual(audio.sample_rate, 48000)
                    self.drain(audio, interval(ref, LEAD + skip, -TAIL))

    def test_seek_rejects_replaced_source_and_retains_pending_pcm(self):
        _, ref = self.reference("7.1.4")
        # A different bed assignment with matching stream, rate, byte length and mtime.
        replacement = self.work / "sides.ec3"
        replacement.write_bytes(b"".join(patch_frame(u, (self.bed_mask, 10, 1 << 3)) for u in self.units))
        stamp = self.raw.stat()
        os.utime(replacement, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        with lib.open(self.raw, layout="7.1.4") as audio:
            pos = self.read_block(audio, ref, 0, 127).sample_count
            try:
                replacement.replace(self.raw)
            except PermissionError:
                if sys.platform == "win32":
                    self.skipTest("Windows denies replacing this open file")
                raise
            with self.assertRaises(ooa.Error):
                audio.seek(sample=256)
            self.drain(audio, ref, pos)

    def test_seek_preserves_unread_pcm_on_failure_and_cancellation(self):
        _, ref = self.reference("5.1")
        end = len(ref[0])
        with lib.open(self.raw, layout="5.1") as audio:
            pos = self.read_block(audio, ref, 0, 777).sample_count
            with self.assertRaises(ooa.Error):
                audio.seek(sample=end + 1)
            pos += self.read_block(audio, ref, pos, 17).sample_count
            with self.assertRaises(ooa.Error) as cancelled:
                audio.seek(sample=end - 1, cancel=lambda: True)
            self.assertEqual(cancelled.exception.status, -1000)
            calls = 0

            def after_preroll():
                nonlocal calls
                calls += 1
                return calls >= 8

            with self.assertRaises(ooa.Error) as interrupted:
                audio.seek(sample=end - 1, cancel=after_preroll)
            self.assertEqual(interrupted.exception.status, -1000)

            with self.assertRaises(RuntimeError) as reentrant:
                audio.seek(sample=end - 1, cancel=audio.close)
            self.assertIs(type(reentrant.exception), RuntimeError)
            self.drain(audio, ref, pos)
            self.assertEqual(audio.seek(sample=1), 1)
            self.assertEqual(audio.seek(sample=end), end)
            self.assertIsNone(audio.read(1024))
            self.assertEqual(audio.seek(seconds=3071.75 / 48000), 3071)
            self.drain(audio, ref, 3071, 4096)
            self.assertEqual(audio.seek(sample=0), 0)
            self.read_block(audio, ref, 0, 31)

    def test_configuration_boundary_and_fixed_rate(self):
        # Repeating the JOC sequence count starts a new configuration with its own filter tail.
        self.raw.write_bytes(ROOM.read_bytes() * 2)
        _, ref = self.reference("5.1")
        self.assertEqual(len(ref[0]), 2 * (LEAD + AU + TAIL))
        with lib.open(self.raw, layout="5.1") as audio:
            self.drain(audio, ref)

        with lib.open(ROOM_44100, layout="5.1") as other_rate:
            self.assertEqual(other_rate.sample_rate, 44100)
            self.assertTrue(other_rate.read(AU).sample_count)
        self.raw.write_bytes(ROOM.read_bytes() + ROOM_44100.read_bytes())
        with lib.open(self.raw, layout="5.1") as audio:
            pos = self.read_block(audio, ref, 0, 127).sample_count
            with self.assertRaises(ooa.Error):
                self.drain(audio, ref, pos)

    def test_binaural_delay_across_disjoint_cuts(self):
        if not self.binaural:
            self.skipTest("requires native JOC binaural rendering")
        names, ref = self.reference("binaural")
        path = self.work / "gap.mka"
        path.write_bytes(matroska([(0, self.units[0], 16_000_000), (32, self.units[1], -15_000_000),
                                    *[(32 * i, self.units[i], 0) for i in range(2, len(self.units))]]))
        expected = [p[LEAD:LEAD + 768] + p[LEAD + 2256:-TAIL] for p in ref]
        with lib.open(path, layout="binaural") as audio:
            self.assertEqual([s.name for s in audio.speakers], names)
            self.drain(audio, expected)
            self.assertEqual(audio.seek(sample=767), 767)
            self.drain(audio, expected, 767)

    def test_matroska_preserves_short_blocks_after_joc_splices(self):
        # Two phase changes and a sequence restart. Each new Block ends
        # inside the previous configuration's filter response.
        shifted = [patch_frame(unit, (self.joc_bit, 3, 3)) for unit in self.units[:2]]
        units = [self.units[0], shifted[1], shifted[0], self.units[1]]
        self.raw.write_bytes(b"".join(units))
        path = self.work / "splices.mka"
        path.write_bytes(matroska([(32 * i, unit, trim * 1_000_000)
                                  for i, (unit, trim) in enumerate(zip(units, (0, 24, 10, 28)))]))
        layouts = ["5.1", "binaural"] if self.binaural else ["5.1"]
        for layout in layouts:
            _, raw = self.reference(layout)
            # Raw segments include preroll and tail. Matroska keeps the
            # first 32, 8, 22 and 4 ms of the corresponding source AUs.
            expected = [array("f") for _ in raw]
            offset = 0
            for delay, tail, count in ((577, 1152, AU), (1217, 2432, 384),
                                       (1217, 2432, 1056), (577, 1152, 192)):
                start = offset + delay
                for dst, src in zip(expected, raw):
                    dst.extend(src[start:start + count])
                offset += AU + tail
            with self.subTest(layout=layout), lib.open(path, layout=layout) as audio:
                self.drain(audio, expected)
                for pos in (1920, 1921, 2976, 1535):
                    self.assertEqual(audio.seek(sample=pos), pos)
                    self.read_block(audio, expected, pos, 101)

    def test_movie_edit_ends_inside_previous_joc_tail(self):
        units = [self.units[0]] * 2
        self.raw.write_bytes(b"".join(units))
        _, raw = self.reference("5.1")
        # 2850 ticks at 90 kHz leaves 16 frames before the sequence restart.
        first = LEAD + AU - 16
        second = LEAD + AU + TAIL + LEAD
        expected = [p[first:first + 16] + p[second:second + 192] for p in raw]
        for origin in (None, (1 << 33) + 73):
            data, _ = movie(units, [2880, 2880], b"ec-3", ec3_specific_box(units),
                            scale=90000, channels=5, movie_scale=48000, start=origin,
                            edits=[(208, (origin or 0) + 2850)], edit_version=1)
            src = self.work / f"splice-{origin}.mp4"
            src.write_bytes(data)
            with self.subTest(origin=origin), lib.open(src, layout="5.1") as audio:
                self.assertEqual(audio.frame_count, 208)
                self.drain(audio, expected)
                audio.seek(sample=16)
                self.drain(audio, expected, 16)

    def test_failed_render_stays_failed_through_the_filter_tail(self):
        # The default 5.1.4 renderer rejects warp for beds. Neither its tail
        # nor a subsequent decoder EOF can turn that failure into clean EOF.
        self.raw.write_bytes(patch_frame(self.units[0], (self.warp_bit, 2, 1)))
        with lib.open(self.raw, layout="5.1.4") as audio:
            with self.assertRaises(ooa.Error) as failure:
                audio.read(4096)
            self.check_failed_reads(audio, failure.exception)
            self.assertEqual(failure.exception.status_name, "unsupported")
            diagnostic = failure.exception.diagnostic
            self.assertEqual((diagnostic["byte"], diagnostic["bit"]), (0, self.oamd_bit))
            # OOA_STAGE_OAMD_RENDER and OamdRenderError::unsupported_warp.
            self.assertEqual((diagnostic["core_stage"], diagnostic["detail"]), (10, 17))

    def test_elementary_error_locations_inside_matroska(self):
        for bad, payload, status in ((4, bytes(len(self.units[4])), -6), (5, self.units[5][:-20], -7)):
            with self.subTest(status=status):
                path = self.work / "broken-frame.mka"
                blocks = [(i * 32, u, 0) for i, u in enumerate(self.units)]
                blocks[bad] = (bad * 32, payload, 0)
                path.write_bytes(matroska(blocks))
                with lib.open(path, layout="2.0") as audio:
                    self.assertIsNotNone(audio.read(128))
                    with self.assertRaises(ooa.Error) as failure:
                        while audio.read(4096) is not None:
                            pass
                    self.assertEqual(failure.exception.status, status)
                    diagnostic = failure.exception.diagnostic
                    self.assertEqual(diagnostic["stage"], "framing")
                    self.assertEqual(diagnostic["byte"], sum(map(len, self.units[:bad])))
                    self.check_failed_reads(audio, failure.exception)

    def test_matroska_initial_demux_diagnostics(self):
        # Five equal laces cannot divide this two-frame payload.
        units = self.units[:2]
        bad = bytearray(matroska([(0, units, 0, "fixed", 64)]))
        block = bad.index(mkv_block(1, 0, units, "fixed"))
        bad[block + 4] = 4
        track = mkv_audio() + ebml("23314f", struct.pack(">d", 2.0))
        scaled = matroska_tracks([track], [(1, 0, units[0], 0)])
        entry = scaled.index(ebml("d7", b"\x01") + ebml("73c5", b"\x01") + track)
        path = self.work / "first.mka"
        for data, status, offset in ((bad, "corrupt", block), (scaled, "unsupported", entry)):
            path.write_bytes(data)
            for operation, options in ((lib.probe, {}), (lib.open, {"layout": "2.0"})):
                with self.subTest(status=status, operation=operation.__name__):
                    with self.assertRaises(ooa.Error) as failure:
                        operation(path, stream=0, **options)
                    d = failure.exception.diagnostic
                    self.assertEqual((failure.exception.status_name, d["stage"], d["byte"]),
                                     (status, "demux", offset))

    def test_unrepresentable_matroska_time_base(self):
        # This scale is coprime to 1 GHz and exceeds the signed 32-bit time-base numerator.
        header, _, tracks = mkv_headers([(1, mkv_audio())])
        scale = ebml("2ad7b1", (2**31 + 1).to_bytes(4, "big"))
        info = ebml("1549a966", scale + ebml("4d80", b"OOA") + ebml("5741", b"OOA"))
        cluster = ebml("1f43b675", ebml("e7", b"\x00") + ebml("a3", mkv_block(1, 0, self.units[0])))
        path = self.work / "scale.mka"
        path.write_bytes(header + ebml("18538067", info + tracks + cluster))
        with self.assertRaises(ooa.Error) as failure:
            lib.open(path, layout="2.0")
        self.assertEqual((failure.exception.status_name, failure.exception.diagnostic["stage"]),
                         ("unsupported", "demux"))

    def test_midstream_damage_is_local_to_selected_cursor(self):
        _, ref = self.reference("2.0")
        expected = interval(ref, LEAD, -TAIL)
        blocks = [(track, i * 32, unit, 0) for i, unit in enumerate(self.units[:-2]) for track in (1, 2)]
        blocks.extend((track, 128, self.units[-2:], 0, "fixed", 64) for track in (1, 2))
        data = bytearray(matroska_tracks([mkv_audio(), mkv_audio()], blocks))
        # The first track's last Block payload cannot divide into five equal laces.
        damaged = data.index(mkv_block(1, 128, self.units[-2:], "fixed"))
        data[damaged + 4] = 4
        path = self.work / "damaged.mka"
        path.write_bytes(data)
        # Probing the first AU succeeds. The malformed final Block must fail during playback.
        self.assertEqual(lib.probe(path, stream=0).programmes[0].programme, 0)
        ready = Barrier(2, timeout=15)

        def play(stream):
            with lib.open(path, layout="2.0", stream=stream) as audio:
                pos = self.read_block(audio, expected, 0, 127).sample_count
                ready.wait()
                if stream == 0:
                    with self.assertRaises(ooa.Error):
                        audio.seek(sample=len(expected[0]) - 1)
                    pos += self.read_block(audio, expected, pos, 129).sample_count
                    with self.assertRaises(ooa.Error) as failure:
                        self.drain(audio, expected, pos)
                    self.check_failed_reads(audio, failure.exception)
                    diagnostic = failure.exception.diagnostic
                    self.assertEqual((diagnostic["stage"], diagnostic["byte"]), ("demux", damaged))
                    self.assertEqual(audio.seek(sample=17), 17)
                    self.read_block(audio, expected, 17, 127)
                else:
                    self.drain(audio, expected, pos)

        with ThreadPoolExecutor(2) as pool:
            list(pool.map(play, (0, 1)))

        before = set(self.work.iterdir())
        with self.assertRaises(ooa.Error):
            lib.render_file(path, self.work / "broken.wav", layout="2.0", stream=0)
        self.assertEqual(set(self.work.iterdir()), before)

    def test_export_interval_is_independent_and_exclusive(self):
        names, ref = self.reference("7.1.4")
        self.raw = self.raw.rename(self.work / "房间 音轨.ec3")
        dst = self.work / "试听 片段.wav"
        with lib.open(self.raw, layout="7.1.4") as audio:
            pos = self.read_block(audio, ref, 0, 211).sample_count
            result = lib.render_file(self.raw, dst, layout="7.1.4", start_sample=1529, frame_count=3001)
            self.assertEqual((result.path, result.sample_rate, result.frame_count), (dst, 48000, 3001))
            self.assertEqual([s.name for s in result.speakers], names)
            self.assertEqual(wav_planes(dst), interval(ref, 1529, 4530))
            self.drain(audio, ref, pos)
        before = dst.read_bytes()
        with self.assertRaises(ooa.Error):
            lib.render_file(self.raw, dst, layout="2.0")
        self.assertEqual(dst.read_bytes(), before)
        files = set(self.work.iterdir())
        with self.assertRaises(ooa.Error):
            lib.render_file(self.raw, self.work / "overrun.wav", layout="7.1.4",
                            start_sample=len(ref[0]) - 31, frame_count=32)
        self.assertEqual(set(self.work.iterdir()), files)


if __name__ == "__main__":
    binary, package, cli = sys.argv[1:4]
    preload_sanitizer(binary)
    sys.path.insert(0, package)
    import ooa

    lib = ooa.Library(binary)
    unittest.main(argv=[__file__, *sys.argv[4:]])
