# SPDX-License-Identifier: Apache-2.0
"""Headless file/ABI consumer tests with two edits of the same synthetic AC-3 family stream."""
import argparse
import json
import math
from fractions import Fraction
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


def box(kind, content):
    return struct.pack(">I4s", 8 + len(content), kind.encode()) + content


def full(kind, content):
    return box(kind, bytes(4) + content)


def words(*items):
    return struct.pack(">" + "I" * len(items), *items)


def programme_groups(payload):
    """Split authored E-AC-3 frames at each independent substream-zero syncframe."""
    groups = []
    offset = 0
    while offset < len(payload):
        sync, header = struct.unpack_from(">HH", payload, offset)
        end = offset + 2 * ((header & 0x7ff) + 1)
        assert sync == 0x0b77 and end <= len(payload)
        if header >> 11 == 0:
            groups.append([])
        groups[-1].append(payload[offset:end])
        offset = end
    return groups


def ec3_specific_box(samples):
    """Describe authored 48 kHz independent E-AC-3 streams without dependents."""
    groups = [group for sample in samples for group in programme_groups(sample)]
    peak_kbps = 0
    for group in groups:
        blocks = (1, 2, 3, 6)[(group[0][4] >> 4) & 3]
        peak_kbps = max(peak_kbps, sum(map(len, group)) * 8 * 48 // (blocks * 256))
    first_group = groups[0]
    substreams = bytearray()
    for frame in first_group:
        fscod = frame[4] >> 6
        bsid = frame[5] >> 3
        acmod_and_lfe = frame[4] & 0x0f
        substreams.extend((fscod << 6 | bsid << 1, acmod_and_lfe, 0))
    return box("dec3", struct.pack(">H", peak_kbps << 3 | (len(first_group) - 1)) + substreams)


def mp4(payload, skip, extent, faststart=False):
    """Two equal-sized six-block samples, with a one-entry track edit at 48 kHz."""
    half = len(payload) // 2
    return mp4_tracks([([payload[:half], payload[half:]], skip, extent, 48000)], faststart)


def mp4_tracks(tracks, faststart=False, *, itun_smpb=None):
    """Interleave one-sample chunks from tracks with independent edits and time bases."""
    ftyp = box("ftyp", b"isom" + words(0) + b"isomiso6")
    extent = max(track[2] for track in tracks)
    offsets = [[] for _ in tracks]
    payload = bytearray()
    for sample_index in range(max(len(track[0]) for track in tracks)):
        for track_index, (samples, _, _, _) in enumerate(tracks):
            if sample_index < len(samples):
                offsets[track_index].append(len(payload))
                payload.extend(samples[sample_index])

    matrix = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    mvhd = full("mvhd", words(0, 0, 48000, extent, 65536) + b"\x01\x00" + bytes(10)
                + matrix + bytes(24) + words(len(tracks) + 1))
    hdlr = full("hdlr", words(0) + b"soun" + bytes(12) + b"audio\0")
    entry = bytes(6) + b"\x00\x01" + bytes(8) + struct.pack(">HHII", 2, 16, 0, 48000 << 16)
    descriptions = [full("stsd", words(1) + box("ec-3", entry + ec3_specific_box(samples)))
                    for samples, _, _, _ in tracks]
    metadata = b""
    if itun_smpb is not None:
        custom = box("----", full("mean", b"com.apple.iTunes") + full("name", b"iTunSMPB")
                     + full("data", words(0) + itun_smpb))
        handler = full("hdlr", words(0) + b"mdirappl" + bytes(9))
        metadata = box("udta", full("meta", handler + box("ilst", custom)))

    def movie(first_chunk):
        track_boxes = []
        for index, (samples, skip, extent, clock) in enumerate(tracks):
            step = 1536 * clock // 48000
            tkhd = box("tkhd", words(7, 0, 0, index + 1, 0, extent) + bytes(12)
                       + b"\x01\x00\x00\x00" + matrix + bytes(8))
            edits = b"" if skip is None else box("edts", full("elst", words(1, extent, skip * clock // 48000, 65536)))
            mdhd = full("mdhd", words(0, 0, clock, len(samples) * step, 0))
            stts = full("stts", words(1, len(samples), step))
            stsc = full("stsc", words(1, 1, 1, 1))
            stsz = full("stsz", words(0, len(samples), *(len(sample) for sample in samples)))
            stco = full("stco", words(len(samples), *(first_chunk + offset for offset in offsets[index])))
            stbl = box("stbl", descriptions[index] + stts + stsc + stsz + stco)
            dref = full("dref", words(1) + box("url ", words(1)))
            minf = box("minf", full("smhd", words(0)) + box("dinf", dref) + stbl)
            track_boxes.append(box("trak", tkhd + edits + box("mdia", mdhd + hdlr + minf)))
        return box("moov", mvhd + b"".join(track_boxes) + metadata)

    if faststart:
        return ftyp + movie(len(ftyp) + len(movie(0)) + 8) + box("mdat", payload)
    return ftyp + box("mdat", payload) + movie(len(ftyp) + 8)


def ebml_vint(value, width=None):
    if width is None:
        width = next(n for n in range(1, 9) if value < (1 << (7 * n)) - 1)
    return ((1 << (7 * width)) | value).to_bytes(width, "big")


def ebml(tag, data):
    return bytes.fromhex(tag) + ebml_vint(len(data)) + data


def matroska(blocks, *, codec_delay_ns=None):
    return matroska_tracks([mkv_audio(codec_delay_ns=codec_delay_ns)], ((1, *block) for block in blocks))


def mkv_audio(codec=b"A_EAC3", *, title=None, language=None, default=True, codec_delay_ns=None, channels=1):
    audio = ebml("e1", ebml("b5", struct.pack(">d", 48000)) + ebml("9f", bytes([channels])) + ebml("6264", b"\x10"))
    track = ebml("83", b"\x02") + ebml("86", codec) + ebml("88", bytes([default])) + audio
    if title is not None:
        track += ebml("536e", title.encode())
    if language is not None:
        track += ebml("22b59c", language.encode())
    if codec_delay_ns is not None:
        track += ebml("56aa", codec_delay_ns.to_bytes(4, "big"))
    return track


def mkv_block(track, ms, payload, lacing=None):
    if lacing is None:
        return bytes([0x80 | track]) + struct.pack(">hB", ms, 0) + payload

    flags = {"xiph": 0x02, "fixed": 0x04, "ebml": 0x06}[lacing]
    sizes = list(map(len, payload))
    header = bytes([len(payload) - 1])
    if lacing == "fixed":
        assert len(set(sizes)) == 1
    elif lacing == "xiph":
        for size in sizes[:-1]:
            header += b"\xff" * (size // 255) + bytes([size % 255])
    else:
        header += ebml_vint(sizes[0])
        for previous, current in zip(sizes[:-2], sizes[1:-1]):
            delta = current - previous
            width = next(n for n in range(1, 9) if abs(delta) < (1 << (7 * n - 1)))
            bias = (1 << (7 * width - 1)) - 1
            header += ebml_vint(delta + bias, width)
    return bytes([0x80 | track]) + struct.pack(">hB", ms, flags) + header + b"".join(payload)


def matroska_tracks(tracks, blocks):
    header = ebml("1a45dfa3", ebml("4282", b"matroska") + ebml("4287", bytes([4])) + ebml("4285", bytes([2])))
    info = ebml("1549a966", ebml("2ad7b1", bytes.fromhex("0f4240")) + ebml("4d80", b"OOA") + ebml("5741", b"OOA"))
    track_table = b"".join(ebml("ae", ebml("d7", bytes([index])) + ebml("73c5", bytes([index])) + track)
                           for index, track in enumerate(tracks, start=1))
    cluster = ebml("e7", bytes([125]))
    for track, ms, block, padding_ns, *lacing in blocks:
        mode, duration_ms = lacing or (None, None)
        data = mkv_block(track, ms, block, mode)
        if padding_ns or duration_ms is not None:
            group = ebml("a1", data)
            if duration_ms is not None:
                group += ebml("9b", duration_ms.to_bytes(2, "big"))
            if padding_ns is not None:
                group += ebml("75a2", padding_ns.to_bytes(8, "big", signed=True))
            cluster += ebml("a0", group)
        else:
            cluster += ebml("a3", data)
    return header + ebml("18538067", info + ebml("1654ae6b", track_table) + ebml("1f43b675", cluster))


def wave_with_fact(fmt, samples, payload, extra=b""):
    chunks = b"fmt " + struct.pack("<I", len(fmt)) + fmt
    chunks += b"fact" + struct.pack("<II", 4, samples)
    chunks += b"data" + struct.pack("<I", len(payload)) + payload + extra
    return b"RIFF" + struct.pack("<I", len(chunks) + 4) + b"WAVE" + chunks


def put_bits(data, offset, width, value):
    for i in range(width):
        mask = 0x80 >> ((offset + i) % 8)
        if value >> (width - 1 - i) & 1:
            data[(offset + i) // 8] |= mask
        else:
            data[(offset + i) // 8] &= ~mask & 0xff


def get_bits(data, offset, width):
    value = 0
    for i in range(offset, offset + width):
        value = value << 1 | (data[i // 8] >> (7 - i % 8)) & 1
    return value


def eac3_crc(frame):
    """CRC-16 (x^16 + x^15 + x^2 + 1) over a syncframe after its syncword, excluding the stored CRC."""
    crc = 0
    for byte in frame[2:-2]:
        crc ^= byte << 8
        for _ in range(8):
            crc = (crc << 1 ^ (0x8005 if crc & 0x8000 else 0)) & 0xffff
    return crc


def wav_payload(path):
    content = path.read_bytes()
    offset = 12
    while offset + 8 <= len(content):
        tag, size = struct.unpack_from("<4sI", content, offset)
        offset += 8
        if tag == b"data":
            return content[offset:offset+size]
        offset += size + size % 2
    raise AssertionError("missing PCM data")


class FileConsumerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.work = Path(self.directory.name)
        self.raw = self.work / "two.ec3"
        subprocess.run([fixture, "complete", self.raw], check=True)

    def run_cli(self, *args, ok=True):
        call = subprocess.run([cli, *map(str, args)], capture_output=True)
        if ok:
            self.assertEqual(call.returncode, 0, call.stderr.decode())
        else:
            self.assertNotEqual(call.returncode, 0)
        return call

    def rows(self, path):
        return [json.loads(row) for row in Path(str(path) + ".jsonl").read_text().splitlines()]

    def assert_wave(self, path, channels, count):
        fields = subprocess.check_output([fixture, "wave", path], text=True).split()
        self.assertEqual(list(map(int, fields[:3])), [48000, channels, count])
        return int(fields[3])

    def catalog(self, path):
        return [json.loads(row) for row in self.run_cli("tracks", path).stdout.splitlines()]

    def test_capabilities_can_report_the_loaded_library(self):
        normal = json.loads(self.run_cli("capabilities").stdout)
        report = json.loads(self.run_cli("capabilities", "--library-path").stdout)
        loaded = Path(report.pop("library_path"))
        self.assertTrue(loaded.is_absolute() and loaded.is_file(), loaded)
        self.assertEqual(report, normal)

    def test_dts_capabilities(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        available = caps["abi_minor"] >= 8
        self.assertIs(caps["features"]["dts_decode"], available and args.dts)
        self.assertIs(caps["features"]["dts_fixed_heights"], available and args.dts)
        self.assertIs(caps["features"]["dts_uhd_objects"], available and args.dts_uhd)
        seek = caps["abi_minor"] >= 10 and args.dts_uhd
        self.assertIs(caps["dts_uhd_seek"], seek and caps["features"]["scene_render"])
        self.assertIs(caps["dts_uhd_binaural_seek"], seek and caps["features"]["scene_binaural"])

    def test_truehd_capabilities(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        features = caps["features"]
        available = caps["abi_minor"] >= 7
        self.assertEqual(features["truehd_decode"], available)
        self.assertEqual(features["truehd_render"], available and features["scene_render"])
        self.assertEqual(features["truehd_binaural"], available and features["scene_binaural"])
        if features["oamd_render"]:
            self.assertEqual(features["truehd_isf"], available and features["isf"])
        self.assertEqual(caps["truehd_render_profile"], 1 if features["truehd_render"] else None)
        self.assertEqual(caps["truehd_render_profiles"],
                         {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3,
                          "ooa-isf-916-approx-v1": 4} if features["truehd_render"] else {})

    def programmes(self):
        path = self.work / "programmes.ec3"
        subprocess.run([fixture, "programmes", path], check=True)
        return path, programme_groups(path.read_bytes())

    def inspect(self, path, *args):
        return [json.loads(row) for row in self.run_cli("inspect", path, *args).stdout.splitlines()]

    def assert_programme(self, rows, programme, *, stream=0):
        self.assertEqual((rows[0]["stream"], rows[0]["programme"]), (stream, programme))
        for kind in ("configuration", "frame"):
            identity = [(r["presentation_source_id"], r["presentation_id"])
                        for r in rows if r["type"] == kind]
            self.assertTrue(identity)
            self.assertEqual(set(identity), {(programme, programme + 1)})

    def assert_missing_programme(self, result, *, au, sample):
        diagnostic, = (json.loads(row) for row in result.stderr.splitlines() if row.startswith(b"{"))
        self.assertEqual((diagnostic["status"], diagnostic["au"], diagnostic["sample"]), (-4, au, sample))

    def test_raw_programmes_select_distinct_pcm_and_source_offsets(self):
        path, groups = self.programmes()
        primary = self.work / "primary-only.ec3"
        primary.write_bytes(b"".join(group[0] for group in groups))
        reference = self.work / "primary-only.wav"
        self.run_cli("decode", primary, "--base", "-o", reference)
        expected = memoryview(wav_payload(reference)).cast("f")
        self.assertGreater(max(map(abs, expected)), 0.01)
        for programme, scale in ((None, 1), (0, 1), (1, 4), (7, 8)):
            with self.subTest(programme=programme):
                args = () if programme is None else ("--programme", programme)
                wav = self.work / f"programme-{programme}.wav"
                self.run_cli("decode", path, *args, "--base", "-o", wav)
                self.assert_wave(wav, 1, 3072)
                pcm = memoryview(wav_payload(wav)).cast("f")
                self.assertEqual(list(pcm), [scale * p for p in expected])

                selected = programme or 0
                rows = self.inspect(path, *args)
                self.assert_programme(rows, selected)
                self.assert_programme(self.rows(wav), selected)
                frames = [r for r in rows if r["type"] == "frame"]
                self.assertEqual([r["au"] for r in frames], [0, 0, 0, 1, 1, 1])
                self.assertEqual([r["start_sample"] for r in frames], [0, 256, 768, 1536, 1792, 2304])
                offsets = []
                offset = 0
                for group in groups:
                    offsets.append(offset + sum(map(len, group[:selected])))
                    offset += sum(map(len, group))
                self.assertEqual([r["source_byte"] for r in frames], offsets)
                config, = (r for r in rows if r["type"] == "configuration")
                self.assertEqual(config["source_byte"], offsets[0])

    def test_mp4_track_and_programme_keep_edit_and_group_clock(self):
        path, groups = self.programmes()
        reference = self.work / "raw.wav"
        self.run_cli("decode", path, "--programme", 1, "--base", "-o", reference)
        source = wav_payload(reference)
        sizes = [sum(map(len, group[:2])) for group in groups]
        samples = [b"".join(frame for group in units for frame in group[:2])
                   for units in (groups[:3], groups[3:])]
        other = self.raw.read_bytes()
        half = len(other) // 2
        track = samples, 43, 2517, 96000
        container = self.work / "programmes.mp4"
        container.write_bytes(mp4_tracks([track, ([other[:half], other[half:]], 127, 2441, 48000)]))
        self.assertEqual([r["stream"] for r in self.catalog(container)], [0, 1])
        wav = container.with_suffix(".wav")
        self.run_cli("decode", container, "--stream", 0, "--programme", 1, "--base", "-o", wav)
        self.assert_wave(wav, 1, 2517)
        self.assertEqual(wav_payload(wav), source[43 * 4:(43 + 2517) * 4])
        rows = self.rows(wav)
        self.assert_programme(rows, 1, stream=0)
        self.assertEqual(rows[0]["time_base"], [1, 96000])
        packets = [r for r in rows if r["type"] == "packet"]
        self.assertEqual([r["pts"]["ticks"] for r in packets], [-86, 2986])
        self.assertEqual([r["skip_samples"] for r in packets], [43, 0])
        self.assertEqual([r["sample_count"] for r in packets], [1536, 1536])
        frames = [r for r in rows if r["type"] == "frame"]
        offsets = []
        for index, packet in enumerate(packets):
            for i in range(index * 3, index * 3 + 3):
                offsets.append(packet["file_position"] + sum(sizes[index * 3:i]) + len(groups[i][0]))
        self.assertEqual([r["source_byte"] for r in frames], offsets)
        for index, frame in enumerate(frames):
            self.assertEqual(frame["source_pts"], packets[index // 3]["pts"])
            time = frame["pts"]
            self.assertEqual(Fraction(time["ticks"] * time["num"], time["den"]),
                             Fraction(frame["start_sample"] - 43, 48000))
        config, = (r for r in rows if r["type"] == "configuration")
        self.assertEqual((config["source_byte"], config["pts"]), (offsets[0], packets[0]["pts"]))
        error = self.run_cli("inspect", container, "--stream", 1, "--programme", 1, ok=False)
        self.assert_missing_programme(error, au=0, sample=0)

    def test_matroska_nonfirst_programme_keeps_pts_and_discards_padding_once(self):
        path, groups = self.programmes()
        reference = self.work / "raw.wav"
        self.run_cli("decode", path, "--programme", 1, "--base", "-o", reference)
        source = wav_payload(reference)
        payload = [b"".join(group[:2]) for group in groups]
        ticks = [0, 5, 23, 39, 44, 55]
        padding = [0, -1_000_000, 0, 0, 0, 2_000_000]
        container = self.work / "programmes.mka"
        container.write_bytes(matroska(zip(ticks, payload, padding)))
        wav = container.with_suffix(".wav")
        self.run_cli("decode", container, "--programme", 1, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072 - 48 - 96)
        self.assertEqual(wav_payload(wav), source[:256 * 4] + source[304 * 4:(3072 - 96) * 4])
        rows = self.rows(wav)
        self.assert_programme(rows, 1)
        packets = [r for r in rows if r["type"] == "packet"]
        self.assertEqual([r["sample_count"] for r in packets], [256, 512, 768] * 2)
        self.assertEqual([r["skip_samples"] for r in packets], [0, 48, 0, 0, 0, 0])
        self.assertEqual([r["discard_padding"] for r in packets], [0, 0, 0, 0, 0, 96])
        frames = [r for r in rows if r["type"] == "frame"]
        offsets = [sum(map(len, payload[:i])) + len(group[0]) for i, group in enumerate(groups)]
        times = [{"ticks": 125 + t, "num": 1, "den": 1000} for t in ticks]
        self.assertEqual([r["source_byte"] for r in frames], offsets)
        self.assertEqual([r["pts"] for r in frames], times)
        self.assertEqual([r["source_pts"] for r in frames], times)

    def test_selected_programme_scene_and_native_render(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["oamd_render"] or not caps["features"]["joc"]:
            self.skipTest("native JOC rendering unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        selected = self.work / "room-id1.ec3"
        subprocess.run([fixture, "programme-scene", selected, room], check=True)
        selected_data = selected.read_bytes()
        cores = []
        for mode in ("donor", "native"):
            core = self.work / f"{mode}.ec3"
            subprocess.run([fixture, mode, core], check=True)
            data = core.read_bytes()
            cores.append(data[:len(data) // 4])
        main, alternate = (self.work / f"room-{i}.ec3" for i in range(2))
        for path, core in zip((main, alternate), cores):
            path.write_bytes(core + selected_data)

        unselected, = (r for r in self.inspect(main) if r["type"] == "frame")
        self.assertFalse(unselected["joc_decoded"])
        self.assertFalse(unselected["oamd_decoded"])
        alternate_primary, = (r for r in self.inspect(alternate) if r["type"] == "frame")
        self.assertTrue(alternate_primary["joc_decoded"] and alternate_primary["oamd_decoded"])
        rows = self.inspect(main, "--programme", 1)
        self.assert_programme(rows, 1)
        frame, = (r for r in rows if r["type"] == "frame")
        self.assertTrue(frame["joc_decoded"] and frame["oamd_decoded"])
        for key in ("source_byte", "inspect_joc_source", "inspect_oamd_source"):
            offset = frame[key] if key == "source_byte" else frame[key]["source_byte_offset"]
            self.assertEqual(offset, len(cores[0]))

        commands = [("decode", ("--scene",), 2), ("render", ("--target", "5.1"), 6)]
        if caps["features"]["oamd_binaural"]:
            commands.append(("render", ("--target", "binaural"), 2))
        for command, args, channels in commands:
            with self.subTest(command=command, target=args[-1]):
                outputs = []
                for path in (main, alternate):
                    wav = self.work / f"{command}-{args[-1]}-{path.stem}.wav"
                    self.run_cli(command, path, "--programme", 1, *args, "-o", wav)
                    self.assert_wave(wav, channels, 2688)
                    rows = self.rows(wav)
                    self.assert_programme(rows, 1)
                    frames = [r for r in rows if r["type"] == "frame"]
                    self.assertEqual([r["filter_tail"] for r in frames], [False, True])
                    self.assertTrue(all(r["signals_reconstructed"] and r["scene_bound"] for r in frames))
                    if command == "render":
                        self.assertEqual([r["render"]["native_profile"] for r in frames], [1, 1])
                    pcm = wav_payload(wav)
                    samples = memoryview(pcm).cast("f")
                    # Both reconstructed rows reach the surround pair in 5.1.
                    for ch in (0, 1) if channels == 2 else (4, 5):
                        self.assertGreater(max(map(abs, samples[ch::channels])), 0.01)
                    outputs.append(pcm)
                self.assertEqual(outputs[0], outputs[1])

    def test_missing_programme_rolls_back_after_a_valid_access_unit(self):
        path, groups = self.programmes()
        wav = self.work / "selected.wav"
        sidecar = self.work / "selected.wav.jsonl"
        self.run_cli("decode", path, "--programme", 1, "--base", "-o", wav)
        before = wav.read_bytes(), sidecar.read_bytes()
        complete = b"".join(frame for group in groups[:3] for frame in group)
        path.write_bytes(complete + b"".join(group[0] for group in groups[3:]))
        result = self.run_cli("inspect", path, "--programme", 1, ok=False)
        self.assert_missing_programme(result, au=1, sample=1536)
        frames = [r for r in map(json.loads, result.stdout.splitlines()) if r["type"] == "frame"]
        self.assertEqual([r["au"] for r in frames], [0, 0, 0])

        absent = self.work / "absent.wav"
        directory = set(self.work.iterdir())
        for output, args in ((absent, ()), (wav, ("--overwrite",))):
            result = self.run_cli("decode", path, "--programme", 1, "--base", "-o", output, *args, ok=False)
            self.assert_missing_programme(result, au=1, sample=1536)
            self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), before)
            self.assertEqual(set(self.work.iterdir()), directory)

    def test_invalid_programmes_are_rejected_before_media_io(self):
        missing = self.work / "does-not-exist.ec3"
        wav = self.work / "existing.wav"
        sidecar = self.work / "existing.wav.jsonl"
        self.run_cli("decode", self.raw, "--base", "-o", wav)
        before = wav.read_bytes(), sidecar.read_bytes()
        directory = set(self.work.iterdir())
        for selection in ((-1,), (8,), ("999999999999999999999",), ("1.5",), ("five",), (1, 1), (1, 0)):
            with self.subTest(selection=selection):
                args = [arg for n in selection for arg in ("--programme", n)]
                result = self.run_cli("decode", missing, "--base", "-o", wav, "--overwrite", *args, ok=False)
                self.assertIn(b"programme", result.stderr)
                self.assertNotIn(b"does-not-exist", result.stderr)
                self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), before)
                self.assertEqual(set(self.work.iterdir()), directory)
        for command in (("tracks", self.raw), ("capabilities",)):
            result = self.run_cli(*command, "--programme", 0, ok=False)
            self.assertIn(b"programme", result.stderr)
            self.assertFalse(result.stdout)

    def catalogue(self, path, *args):
        return [json.loads(row) for row in self.run_cli("programmes", path, *args).stdout.splitlines()]

    def assert_catalogue(self, rows, stream, programmes, *, time_groups, syncframes):
        """programmes: (stream_type, dependents) for IDs 0, 1, ..."""
        expected = [{"type": "programme", "stream": stream, "programme": id, "stream_type": kind,
                     "dependents": dependents, "sample_rate": 48000, "observation": "first_access_unit",
                     "time_groups": time_groups, "syncframes": syncframes}
                    for id, (kind, dependents) in enumerate(programmes)]
        self.assertEqual(rows, expected)

    def catalogue_failure(self, path, *args):
        result = self.run_cli("programmes", path, *args, ok=False)
        self.assertEqual(result.returncode, 1, result.stderr)
        diagnostic, = (json.loads(row) for row in result.stderr.splitlines() if row.startswith(b"{"))
        self.assertEqual((diagnostic["operation"], diagnostic["stage"]), ("programmes", "framing"))
        return diagnostic

    def test_programme_catalogue_reports_first_access_unit(self):
        self.assert_catalogue(self.catalogue(self.raw), 0, [("independent", 0)], time_groups=2, syncframes=2)

        # Eight programmes, IDs 0...7, in one-, two- and three-block groups.
        path, groups = self.programmes()
        rows = self.catalogue(path)
        self.assert_catalogue(rows, 0, [("independent", 0)] * 8, time_groups=3, syncframes=24)
        for row in rows:
            listed = self.inspect(path, "--programme", row["programme"])
            self.assert_programme(listed, row["programme"])

        # Programme 1 carries D0...D7; programme 0 has none.
        multi = self.work / "multi-dependent.ec3"
        subprocess.run([fixture, "multi-dependent", multi], check=True)
        self.assert_catalogue(self.catalogue(multi), 0, [("independent", 0), ("independent", 8)],
                              time_groups=2, syncframes=20)

        # An AC-3 core supplies programme 0 for its E-AC-3 dependent.
        for mode, dependents in (("ac3", 0), ("dependent", 1)):
            with self.subTest(mode=mode):
                core = self.work / f"{mode}.ac3"
                subprocess.run([fixture, mode, core], check=True)
                self.assert_catalogue(self.catalogue(core), 0, [("ac3_core", dependents)],
                                      time_groups=1, syncframes=1 + dependents)

        # The selection is the container stream; programme IDs stay native to that stream.
        other = self.raw.read_bytes()
        midpoint = len(other) // 2
        multi_groups = programme_groups(multi.read_bytes())
        units = [b"".join(f for group in multi_groups[first:first + 2] for f in group) for first in (0, 2)]
        container = self.work / "two-tracks.mka"
        container.write_bytes(matroska_tracks([mkv_audio(), mkv_audio(channels=16)], [
            (1, 0, other[:midpoint], 0), (2, 0, units[0], 0),
            (1, 32, other[midpoint:], 0), (2, 32, units[1], 0)]))
        self.assert_catalogue(self.catalogue(container, "--stream", 1), 1,
                              [("independent", 0), ("independent", 8)], time_groups=2, syncframes=20)
        self.assert_catalogue(self.catalogue(container, "--stream", 0), 0, [("independent", 0)],
                              time_groups=2, syncframes=2)
        self.run_cli("programmes", container, ok=False)

        samples = [b"".join(frame for group in unit for frame in group[:2]) for unit in (groups[:3], groups[3:])]
        mp4_file = self.work / "programmes.mp4"
        mp4_file.write_bytes(mp4_tracks([(samples, None, 3072, 48000)]))
        self.assert_catalogue(self.catalogue(mp4_file), 0, [("independent", 0)] * 2, time_groups=3, syncframes=6)

        core = (self.work / "ac3.ac3").read_bytes()
        fmt = struct.pack("<HHIIHHH", 0x2000, 1, 48000, 4000, 3840, 16, 0)
        wrapped = self.work / "core.wav"
        wrapped.write_bytes(wave_with_fact(fmt, 6144, core))
        self.assert_catalogue(self.catalogue(wrapped), 0, [("ac3_core", 0)], time_groups=1, syncframes=1)

    def test_programme_catalogue_rejects_incomplete_or_inconsistent_units(self):
        path, groups = self.programmes()
        first_unit = b"".join(frame for group in groups[:3] for frame in group)
        truncated = self.work / "truncated.ec3"
        truncated.write_bytes(first_unit[:-1])
        self.assertEqual(self.catalogue_failure(truncated)["error"], "truncated_frame")

        # The second time group lacks programme 7.
        inconsistent = self.work / "inconsistent.ec3"
        inconsistent.write_bytes(b"".join(b"".join(group[:7] if index == 1 else group)
                                          for index, group in enumerate(groups)))
        diagnostic = self.catalogue_failure(inconsistent)
        self.assertEqual(diagnostic["error"], "inconsistent_substream_configuration")

        # A dependent cannot open an access unit.
        multi = self.work / "multi-dependent.ec3"
        subprocess.run([fixture, "multi-dependent", multi], check=True)
        frames = [frame for group in programme_groups(multi.read_bytes()) for frame in group]
        orphan = self.work / "orphan.ec3"
        orphan.write_bytes(b"".join(frames[2:]))
        self.assertEqual(self.catalogue_failure(orphan)["error"], "invalid_substream_order")

        empty = self.work / "empty.ec3"
        empty.write_bytes(b"")
        self.run_cli("programmes", empty, ok=False)
        self.run_cli("programmes", path, "--programme", 1, ok=False)
        self.run_cli("programmes", path, "--output", self.work / "x.jsonl", ok=False)

    def assert_selected_decode(self, container, single, index, count, *, explicit=True):
        wav = self.work / f"{container.stem}-{index}.wav"
        reference = self.work / f"{container.stem}-{index}-reference.wav"
        self.run_cli("decode", single, "--base", "-o", reference)
        args = ("--stream", str(index)) if explicit else ()
        self.run_cli("decode", container, *args, "--base", "-o", wav)
        self.assert_wave(wav, 1, count)
        self.assertEqual(wav_payload(wav), wav_payload(reference))
        actual, expected = self.rows(wav), self.rows(reference)
        self.assertEqual(actual[0]["stream"], index)
        for key in ("time_base", "start", "duration", "initial_padding", "trailing_padding"):
            self.assertEqual(actual[0][key], expected[0][key])
        packet_keys = ("pts", "dts", "duration_ticks", "start_sample", "sample_count",
                       "skip_samples", "discard_padding", "bytes", "elementary_offset")
        frame_keys = ("pts", "source_pts", "start_sample", "sample_count", "written")
        for kind, keys in (("packet", packet_keys), ("frame", frame_keys)):
            self.assertEqual([tuple(row[k] for k in keys) for row in actual if row["type"] == kind],
                             [tuple(row[k] for k in keys) for row in expected if row["type"] == kind])
        return wav

    def test_mkv_corrupt_lacing_is_local_to_selected_track(self):
        raw = self.raw.read_bytes()
        pair = [raw[:len(raw) // 2]] * 2
        blocks = [(1, 0, pair[0], 0), (1, 32, pair, 0, "fixed", 64), (2, 32, raw, 0)]
        data = bytearray(matroska_tracks([mkv_audio(), mkv_audio()], blocks))
        # The first track's two equal frames cannot divide into three laces.
        data[data.index(mkv_block(1, 32, pair, "fixed")) + 4] = 2
        path = self.work / "bad-lace.mka"
        path.write_bytes(data)
        self.run_cli("inspect", path, "--stream", "0", ok=False)
        reference = self.work / "selected.mka"
        reference.write_bytes(matroska([(32, raw, 0)]))
        self.assert_selected_decode(path, reference, 1, 3072)

    def test_mkv_catalog_selects_absolute_indexes_and_track_padding(self):
        path = self.work / "languages.mka"
        a = self.raw.read_bytes()
        donor = self.work / "donor.ec3"
        subprocess.run([fixture, "donor", donor], check=True)
        b = donor.read_bytes()
        first = [(0, a[:len(a)//2], 0), (32, a[len(a)//2:], 2_000_000)]
        second = [(ms, b[i*len(b)//4:(i+1)*len(b)//4], -1_000_000 if i == 0 else 0)
                  for i, ms in enumerate((6, 38, 70, 102))]
        video = ebml("83", b"\x01") + ebml("86", b"V_VP8") + ebml("e0", ebml("b0", b"\x10") + ebml("ba", b"\x10"))
        pcm = mkv_audio(b"A_PCM/INT/LIT", title="Reference", default=False)
        english = mkv_audio(title="English", language="eng", default=False)
        japanese = mkv_audio(title="日本語", language="jpn")
        blocks = [(1, 0, bytes(32), 0)]
        for index, entries in ((3, first), (4, second)):
            blocks += [(index, *entry) for entry in entries]
        blocks.sort(key=lambda row: row[1])
        path.write_bytes(matroska_tracks([pcm, video, english, japanese], blocks))

        rows = self.catalog(path)
        self.assertEqual([r["stream"] for r in rows], [0, 1, 2, 3])
        self.assertEqual([r["media_type"] for r in rows], ["audio", "video", "audio", "audio"])
        self.assertEqual([r["codec"] for r in rows], ["pcm_s16le", "vp8", "eac3", "eac3"])
        self.assertEqual([r["codec_supported"] for r in rows], [False, False, True, True])
        self.assertEqual([r["sample_rate"] for r in rows], [48000, None, 48000, 48000])
        self.assertEqual([r["channels"] for r in rows], [1, None, 1, 1])
        self.assertEqual([r["title"] for r in rows], ["Reference", None, "English", "日本語"])
        self.assertEqual([r["language"] for r in rows[2:]], ["eng", "jpn"])
        self.assertEqual([rows[i]["default"] for i in (0, 2, 3)], [False, False, True])

        refs = [self.work / "english.mka", self.work / "japanese.mka"]
        refs[0].write_bytes(matroska(first))
        refs[1].write_bytes(matroska(second))
        a_wav = self.assert_selected_decode(path, refs[0], 2, 3072 - 96)
        b_wav = self.assert_selected_decode(path, refs[1], 3, 6144 - 48)
        self.assertNotEqual(wav_payload(a_wav)[:1024], wav_payload(b_wav)[:1024])
        inspected = [json.loads(row) for row in self.run_cli("inspect", path, "--stream", "3").stdout.splitlines()]
        self.assertEqual(inspected[0]["stream"], 3)
        self.assertEqual([r for r in inspected if r["type"] == "packet"],
                         [r for r in self.rows(b_wav) if r["type"] == "packet"])
        error = self.run_cli("inspect", path, ok=False)
        self.assertIn(b"--stream", error.stderr)
        for args in (("--stream", "-1"), ("--stream", "4"), ("--stream", "1"), ("--stream", "0"),
                     ("--stream", "99999999999999999999999"), ("--stream", "bad"), ("--stream",)):
            with self.subTest(args=args):
                sidecar = Path(str(a_wav) + ".jsonl")
                before = a_wav.read_bytes(), sidecar.read_bytes()
                self.run_cli("decode", path, "--base", "-o", a_wav, "--overwrite", *args, ok=False)
                self.assertEqual((a_wav.read_bytes(), sidecar.read_bytes()), before)

        lone = self.work / "single-candidate.mka"
        lone.write_bytes(matroska_tracks([pcm, english], [(1, 0, bytes(32), 0),
                                                         *((2, *entry) for entry in first)]))
        self.assert_selected_decode(lone, refs[0], 1, 3072 - 96, explicit=False)
        unsupported = self.work / "pcm.mka"
        unsupported.write_bytes(matroska_tracks([pcm], [(1, 0, bytes(32), 0)]))
        row, = self.catalog(unsupported)
        self.assertFalse(row["codec_supported"])
        self.run_cli("inspect", unsupported, ok=False)

    def test_track_catalog_stays_utf8_with_invalid_header_metadata(self):
        path = self.work / "invalid-title.mka"
        path.write_bytes(matroska_tracks([mkv_audio() + ebml("536e", b"\xff")], []))
        row, = self.catalog(path)
        self.assertIsNone(row["title"])
        self.assertTrue(row["codec_supported"])

    def test_mp4_selected_track_preserves_its_edit_and_clock(self):
        a = self.raw.read_bytes()
        donor = self.work / "donor.ec3"
        subprocess.run([fixture, "donor", donor], check=True)
        b = donor.read_bytes()
        tracks = [([a[:len(a)//2], a[len(a)//2:]], 127, 2441, 48000),
                  ([b[i*len(b)//4:(i+1)*len(b)//4] for i in range(4)], 43, 5711, 96000)]
        both = self.work / "two.mp4"
        both.write_bytes(mp4_tracks(tracks))
        for i, (_, skip, extent, clock) in enumerate(tracks):
            reference = self.work / f"ref-{i}.mp4"
            reference.write_bytes(mp4_tracks([tracks[i]]))
            wav = self.assert_selected_decode(both, reference, i, extent)
            rows = self.rows(wav)
            self.assertEqual(rows[0]["time_base"], [1, clock])
            packets = [row for row in rows if row["type"] == "packet"]
            self.assertEqual(packets[0]["pts"]["ticks"], -skip * clock // 48000)
            self.assertEqual(sum(row["skip_samples"] for row in packets), skip)
            raw = self.raw if i == 0 else donor
            raw_wave = self.work / f"raw-{i}.wav"
            self.run_cli("decode", raw, "--base", "-o", raw_wave)
            self.assertEqual(wav_payload(wav), wav_payload(raw_wave)[skip*4:(skip+extent)*4])

    def test_selected_scene_is_independent_from_base_track(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["oamd_render"] or not caps["features"]["joc"]:
            self.skipTest("native JOC rendering unavailable")
        base = self.raw.read_bytes()
        scene = Path(__file__).with_name("c_api_room.ec3").read_bytes()
        base_blocks = [(0, base[:len(base)//2], 0), (32, base[len(base)//2:], 0)]
        scene_blocks = [(0, scene, 0)]
        path = self.work / "scene.mka"
        path.write_bytes(matroska_tracks([mkv_audio(), mkv_audio()],
                                        [(1, *base_blocks[0]), (2, *scene_blocks[0]), (1, *base_blocks[1])]))
        self.assertEqual([r["codec_supported"] for r in self.catalog(path)], [True, True])
        reference = self.work / "scene-reference.mka"
        reference.write_bytes(matroska(scene_blocks))
        commands = [("decode", ("--scene",)), ("render", ("--target", "5.1"))]
        if caps["features"]["oamd_binaural"]:
            commands.append(("render", ("--target", "binaural")))
        for command, args in commands:
            wav = self.work / f"{command}-{args[-1]}.wav"
            ref = self.work / f"{command}-{args[-1]}-reference.wav"
            self.run_cli(command, reference, *args, "-o", ref)
            self.run_cli(command, path, "--stream", "1", *args, "-o", wav)
            pcm = wav_payload(wav)
            self.assertTrue(any(memoryview(pcm).cast("f")))
            self.assertEqual(pcm, wav_payload(ref))
            self.assertEqual(self.rows(wav)[0]["stream"], 1)
            sidecar = Path(str(wav) + ".jsonl")
            before = wav.read_bytes(), sidecar.read_bytes()
            self.run_cli(command, path, "--stream", "0", *args, "-o", wav, "--overwrite", ok=False)
            self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), before)

    def test_mp4_metadata_padding_is_separate_from_edit_list_packet_trim(self):
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        units = [payload[:half], payload[half:]]
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        # FFmpeg exposes iTunSMPB priming in the header. With an edit list it
        # still injects the leading trim from the edit in the packet separately.
        priming = b" 00000000 00000060 00000000 00000000000017A0"
        for skip, extent in ((None, 3072), (43, 2517)):
            path = self.work / f"priming-{skip}.mp4"
            path.write_bytes(mp4_tracks([(units, skip, extent, 96000)], itun_smpb=priming))
            wav = path.with_suffix(".wav")
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, 1, extent)
            rows = self.rows(wav)
            self.assertEqual(rows[0]["initial_padding"], 48)
            packets = [row for row in rows if row["type"] == "packet"]
            start = skip or 0
            self.assertEqual(sum(row["skip_samples"] for row in packets), start)
            self.assertEqual(wav_payload(wav), wav_payload(reference)[start*4:(start+extent)*4])

    def test_raw_short_groups_and_overwrite(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        wav = self.work / "short.wav"
        self.run_cli("decode", self.raw, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072)
        rows = self.rows(wav)
        self.assertEqual([r["start_sample"] for r in rows if r["type"] == "frame"], [0, 256, 768, 1536, 1792, 2304])
        self.assertEqual(rows[0]["author_content_extent"], "unknown")
        self.assertTrue(any(wav_payload(wav)))
        before = wav.read_bytes()
        self.run_cli("decode", self.raw, "--base", "-o", wav, ok=False)
        self.assertEqual(wav.read_bytes(), before)
        self.run_cli("decode", self.raw, "--base", "-o", wav, "--overwrite")
        self.assertEqual(wav.read_bytes(), before)
        self.run_cli("decode", self.raw, "--base", "-o", self.raw, "--overwrite", ok=False)

    def test_native_profiles(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        # The C API's own answer for every profile ID 0…255, independent of the CLI's names.
        listing = self.work / "profiles.txt"
        subprocess.run([fixture, "native-profiles", listing], check=True)
        self.assertEqual(sorted(caps["native_render_profiles"].values()),
                         [int(line) for line in listing.read_text().split()])
        if not caps["features"]["oamd_render"]:
            self.assertEqual(caps["native_render_profiles"], {})
            return
        self.assertEqual(caps["native_render_profile"], 1)
        self.assertEqual(caps["native_render_profiles"],
                         {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3, "ooa-isf-916-approx-v1": 4})
        if not caps["features"]["joc"]:
            return
        source = Path(__file__).with_name("c_api_room.ec3")
        waves = []
        for name, profile in ((None, 1), ("s420-s448-v2", 1), ("ooa-room-v1", 2), ("ooa-isf-reference-v1", 3),
                              ("ooa-isf-916-approx-v1", 4)):
            wav = self.work / f"{name}.wav"
            args = ("--native-profile", name) if name else ()
            self.run_cli("render", source, "--target", "5.1", *args, "-o", wav)
            self.assert_wave(wav, 6, 2688)
            frames = [r for r in self.rows(wav) if r["type"] == "frame"]
            self.assertEqual([r["render"]["native_profile"] for r in frames], [profile, profile])
            waves.append(memoryview(wav_payload(wav)).cast("f"))
        default, explicit_v2, room, isf_reference, isf_916 = waves
        self.assertEqual(default, explicit_v2)
        # ISF reference v1 renders beds by the room-v1 rules, and so does its 9.1.6 variant.
        self.assertEqual(isf_reference, room)
        self.assertEqual(isf_916, room)
        for ch in (4, 5):
            self.assertLess(min(room[ch::6]), -0.01)
            self.assertGreater(max(room[ch::6]), 0.01)
        self.assertLess(max(abs(a * 10 ** (-6 / 20) - b) for a, b in zip(default[4::6], room[4::6])), 1e-7)
        self.assertEqual(room[5::6], default[5::6])
        refused = self.work / "refused.wav"
        for args in (("--native-profile", "unknown"), ("--base", "--native-profile", "ooa-room-v1")):
            self.run_cli("render", source, "--target", "5.1", *args, "-o", refused, ok=False)
            self.assertFalse(refused.exists())

    def test_joc_binaural_filters_and_configuration_boundaries(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        features = caps["features"]
        self.assertEqual(features["oamd_prepare"], caps["abi_minor"] >= 6 and features["oamd_render"])
        self.assertEqual(features["oamd_binaural"], caps["abi_minor"] >= 6 and features["oamd_render"]
                         and features["scene_binaural"])
        room = Path(__file__).with_name("c_api_room.ec3")
        out = self.work / "ears.wav"
        args = ("--target", "binaural", "-o", out)
        self.assertEqual(self.run_cli("render", room, *args, "--base", ok=False).returncode, 2)
        self.assertEqual(self.run_cli("render", self.raw, *args, ok=False).returncode, 1)
        if not (features["oamd_binaural"] and features["joc"]):
            self.assertEqual(self.run_cli("render", room, *args, ok=False).returncode, 1)
            self.assertFalse(out.exists() or out.with_suffix(".wav.jsonl").exists())
            return
        self.assertEqual(self.run_cli("render", room, *args, "--binaural-filters", "missing", ok=False).returncode, 2)
        # Change fscod to 44.1 kHz. The same JOC stream remains renderable on loudspeakers.
        other_rate = bytearray(room.read_bytes())
        put_bits(other_rate, 32, 2, 1)
        other_rate[-2:] = eac3_crc(other_rate).to_bytes(2, "big")
        self.raw.write_bytes(other_rate)
        speakers = self.work / "speakers.wav"
        self.run_cli("render", self.raw, "--target", "7.1.4", "-o", speakers)
        self.assertEqual([r["rate"] for r in self.rows(speakers) if r["type"] == "segment"], [44100])
        self.assertEqual(self.run_cli("render", self.raw, *args, ok=False).returncode, 1)
        self.assertFalse(out.exists() or out.with_suffix(".wav.jsonl").exists())

        # Repeating the JOC sequence count starts a new configuration. Each
        # segment has its own renderer delay, decoder tail and WAVE sample clock.
        self.raw.write_bytes(room.read_bytes() * 2)
        for name, length in (("oar-ambient", 8192), ("oar-direct", 256)):
            filters = () if name == "oar-ambient" else ("--binaural-filters", name)
            self.run_cli("render", self.raw, *args, "--native-profile", "ooa-room-v1", *filters, "--overwrite")
            rows = self.rows(out)
            segments = [r for r in rows if r["type"] == "segment"]
            tails = [r for r in rows if r["type"] == "tail"]
            self.assertEqual((len(segments), len(tails), rows[-1]["exported_samples"]), (2, 2, 5376))
            self.assertEqual([r["render"]["native_profile"] for r in rows if r["type"] == "frame"], [2] * 4)
            for index, (segment, tail) in enumerate(zip(segments, tails)):
                path = self.work / segment["file"]
                self.assertEqual(self.assert_wave(path, 2, 2688), 0)
                self.assertEqual((segment["target"], segment["wave_mask"], segment["binaural_filters"]),
                                 ("binaural", 0, name))
                self.assertEqual([(s["name"], s["role"]) for s in segment["speakers"]],
                                 [("left_ear", None), ("right_ear", None)])
                self.assertEqual((segment["render_profile"], segment["virtual_layout"]), ("oamd", "7.1.4"))
                self.assertEqual((segment["delay_samples"], segment["delay_compensated"]), (255, True))
                self.assertEqual((tail["start_sample"], tail["samples"], tail["delay_samples"]),
                                 (2111 + index * 1536, length - 1 + 255, 255))
                self.assertEqual(tail["written"], [{"source_sample": tail["start_sample"] - 255,
                                                     "output_sample": 2688 - 255, "samples": 255}])
                left, right = wave_planes(path)
                self.assertTrue(any(left) and any(right) and left != right)
            if name == "oar-ambient":
                ambient = wav_payload(out)
            else:
                self.assertNotEqual(wav_payload(out), ambient)

    def test_joc_binaural_alignment_and_container_edits(self):
        features = json.loads(self.run_cli("capabilities").stdout)["features"]
        if not (features["oamd_binaural"] and features["joc"]):
            self.skipTest("native JOC binaural rendering unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        frame, = (r for r in self.inspect(room) if r["type"] == "frame")
        # Advance the 10-bit JOC sequence count for continuous decoding.
        data = bytearray(room.read_bytes())
        put_bits(data, frame["inspect_joc_source"]["source_bit_offset"] + 20, 10, 1)
        data[-2:] = eac3_crc(data).to_bytes(2, "big")
        units = [room.read_bytes(), bytes(data)]
        self.raw.write_bytes(b"".join(units))
        out = self.work / "raw.wav"
        self.run_cli("render", self.raw, "--target", "binaural", "-o", out)
        self.assert_wave(out, 2, 4224)
        raw = wav_payload(out)
        frames = [r for r in self.rows(out) if r["type"] == "frame"]
        self.assertEqual([f["start_sample"] for f in frames], [-577, 959, 2495])
        for f in frames:
            self.assertEqual((f["render"]["start_sample"], f["render"]["codec_valid"], f["render"]["delay_samples"]),
                             (f["start_sample"], f["codec_valid"], 255))

        if features["adm_read"] and features["scene_binaural"]:
            # Independent file path: the 7.1.4 render, silenced outside
            # codec validity, becomes the ADM common 4+7+0 bed.
            # ADM writes its entire delayed response. Align that response once.
            bed = self.work / "bed.wav"
            self.run_cli("render", self.raw, "--target", "7.1.4", "-o", bed)
            self.assert_wave(bed, 12, 4224)
            pcm = bytes(48 * 577) + wav_payload(bed)[48 * 577:48 * (577 + 3072)] + bytes(48 * 575)
            fmt = struct.pack("<HHIIHH", 3, 12, 48000, 48000 * 48, 48, 32)
            channel_ids = (1, 2, 3, 4, 10, 11, 28, 29, 34, 35, 30, 31)
            chna = chna_chunk([(i, f"ATU_{i:08x}", f"AC_000100{c:02x}", "AP_00010017")
                               for i, c in enumerate(channel_ids, 1)])
            tagged, reference = self.work / "adm.wav", self.work / "reference.wav"
            tagged.write_bytes(wave_with_fact(fmt, 4224, pcm, chna))
            self.run_cli("render", tagged, "--target", "binaural", "-o", reference)
            for actual, delayed in zip(wave_planes(out), wave_planes(reference)):
                self.assertGreater(max(map(abs, actual[-255:])), 1e-6)
                self.assertLess(max(abs(a - b) for a, b in zip(actual, delayed[255:])), 1e-6)

        # MOV edits use a 90 kHz time base. The two Matroska cuts land inside
        # portions of the preceding frame that the next render call delivers.
        for name, payload, keep in (
                ("edit.m4a", mp4_tracks([(units, 192, 2760, 90000)]), [(192, 2952)]),
                ("gap.mka", matroska([(0, units[0], 16_000_000), (32, units[1], -15_000_000)]),
                 [(0, 768), (2256, 3072)])):
            with self.subTest(name=name):
                container = self.work / name
                container.write_bytes(payload)
                output = container.with_suffix(".wav")
                self.run_cli("render", container, "--target", "binaural", "-o", output)
                expected = b"".join(raw[(a + 577) * 8:(b + 577) * 8] for a, b in keep)
                self.assertEqual(wav_payload(output), expected)
                rows = self.rows(output)
                self.assertEqual(rows[-1]["exported_samples"], len(expected) // 8)
                offsets = []
                for r in rows:
                    for s in r.get("written", []):
                        self.assertEqual(s["output_sample"], len(offsets))
                        offsets.extend(range(s["source_sample"], s["source_sample"] + s["samples"]))
                self.assertEqual(offsets, [n for a, b in keep for n in range(a, b)])

    def test_render_7_1_4_keeps_side_rear_and_height_pairs_apart(self):
        names = ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left",
                 "rear_right", "top_front_left", "top_front_right", "top_rear_left", "top_rear_right"]
        # Standard bed mask bit, the bed roles it assigns, and the 7.1.4 speakers they feed.
        self.check_bed_pairs("7.1.4", names, ((3, (4, 5), (4, 5)), (4, (6, 7), (6, 7)),
                                              (5, (8, 9), (8, 9)), (7, (12, 13), (10, 11))))

    def test_render_9_1_6_feeds_every_bed_pair_its_own_speakers(self):
        names = ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left",
                 "rear_right", "wide_left", "wide_right", "top_front_left", "top_front_right", "top_side_left",
                 "top_side_right", "top_rear_left", "top_rear_right"]
        # S448 Table 6 configuration 7: the top-side and wide pairs, which 7.1.4
        # splits or folds, reach their own 9.1.6 speakers.
        self.check_bed_pairs("9.1.6", names, ((3, (4, 5), (4, 5)), (4, (6, 7), (6, 7)), (5, (8, 9), (10, 11)),
                                              (6, (10, 11), (12, 13)), (7, (12, 13), (14, 15)),
                                              (8, (14, 15), (8, 9))))

    def check_bed_pairs(self, target, names, cases):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["oamd_render"] or not caps["features"]["joc"]:
            self.skipTest("native JOC rendering unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        original = bytearray(room.read_bytes())
        self.assertEqual(eac3_crc(original), int.from_bytes(original[-2:], "big"))
        frame, = (r for r in self.inspect(room) if r["type"] == "frame")
        # The OAMD payload opens with the version, object count, program flags and
        # bed flags (16 bits). The 10-bit standard bed mask follows; this source
        # assigns its two JOC rows to the top-back pair.
        mask_bit = frame["inspect_oamd_source"]["source_bit_offset"] + 16
        self.assertEqual(get_bits(original, mask_bit, 10), 1 << 7)

        def residual(channel, signal):
            """Least-squares gain of signal in channel and the energy left over, relative to the channel."""
            gain = sum(a * b for a, b in zip(channel, signal)) / sum(b * b for b in signal)
            rest = sum((a - gain * b) ** 2 for a, b in zip(channel, signal))
            return gain, rest / sum(a * a for a in channel)

        for bit, bed_roles, speakers in cases:
            with self.subTest(bed_roles=bed_roles):
                data = bytearray(original)
                put_bits(data, mask_bit, 10, 1 << bit)
                data[-2:] = eac3_crc(data).to_bytes(2, "big")
                source = self.work / f"bed-{bit}.ec3"
                source.write_bytes(data)
                scene = self.work / f"bed-{bit}-scene.wav"
                self.run_cli("decode", source, "--scene", "-o", scene)
                elements = [e for r in self.rows(scene) if r["type"] == "frame" for e in r["elements"]]
                self.assertEqual({(e["bed_role"], e["joc_row"]) for e in elements},
                                 {(bed_roles[0], 0), (bed_roles[1], 1)})
                rows = memoryview(wav_payload(scene)).cast("f")
                signals = (rows[0::2], rows[1::2])

                wav = self.work / f"bed-{bit}-{target}.wav"
                self.run_cli("render", source, "--target", target, "-o", wav)
                # Side speakers precede rear ones, an order WAVE channel masks cannot express.
                self.assertEqual(self.assert_wave(wav, len(names), 2688), 0)
                rows = self.rows(wav)
                segment, = (r for r in rows if r["type"] == "segment")
                self.assertEqual((segment["target"], [s["name"] for s in segment["speakers"]]), (target, names))
                self.assertEqual([r["render"]["native_profile"] for r in rows if r["type"] == "frame"], [1, 1])
                pcm = memoryview(wav_payload(wav)).cast("f")
                for ch, name in enumerate(names):
                    channel = pcm[ch::len(names)]
                    if ch not in speakers:
                        self.assertFalse(any(channel), name)
                        continue
                    # S448 Table 6 routes each bed channel directly to its speaker:
                    # its own row fits at unit gain, the other row does not.
                    own = speakers.index(ch)
                    gain, rest = residual(channel, signals[own])
                    self.assertAlmostEqual(gain, 1, delta=1e-3, msg=name)
                    self.assertLess(rest, 1e-6, name)
                    gain, rest = residual(channel, signals[1 - own])
                    self.assertTrue(abs(gain - 1) > 0.05 or rest > 1e-3, name)

    def test_isf_reference_renders_the_listener_balance_other_profiles_refuse(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not all(caps["features"][f] for f in ("oamd_render", "joc", "isf")):
            self.skipTest("native ISF rendering unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        # SR3.1.0.0 ISF (M1, M2, M3, U1) on the room source's two JOC rows plus two
        # zero-matrix rows; "16" sets every trim configuration's listener balance to +1.
        neutral, back = self.work / "isf-neutral.ec3", self.work / "isf-back.ec3"
        subprocess.run([fixture, "isf-scene", neutral, room, "neutral"], check=True)
        subprocess.run([fixture, "isf-scene", back, room, "16"], check=True)

        scene = self.work / "isf-scene.wav"
        self.run_cli("decode", back, "--scene", "-o", scene)
        elements = [e for r in self.rows(scene) if r["type"] == "frame" for e in r["elements"]]
        self.assertEqual([(e["isf_format"], e["isf_number"], e["joc_row"]) for e in elements[:4]],
                         [(0, 1, 0), (0, 2, 1), (0, 3, 2), (0, 1, 3)])
        self.assertEqual(len({e["isf_ring"] for e in elements[:3]}), 1)
        self.assertNotEqual(elements[3]["isf_ring"], elements[0]["isf_ring"])
        rows = memoryview(wav_payload(scene)).cast("f")
        self.assertGreater(min(max(map(abs, rows[0::4])), max(map(abs, rows[1::4]))), 0.01)
        self.assertNotEqual(list(rows[0::4]), list(rows[1::4]))
        for row in (2, 3):
            self.assertFalse(any(rows[row::4]))

        # 5.1.4: L, R, C, LFE, Ls, Rs, Tfl, Tfr, Tbl, Tbr. Neutral controls reuse the
        # target's ISF matrix in every profile.
        profiles = {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3, "ooa-isf-916-approx-v1": 4}
        outputs = []
        for name, profile in profiles.items():
            wav = self.work / f"neutral-{name}.wav"
            self.run_cli("render", neutral, "--target", "5.1.4", "--native-profile", name, "-o", wav)
            self.assert_wave(wav, 10, 2688)
            self.assertEqual([r["render"]["native_profile"] for r in self.rows(wav) if r["type"] == "frame"],
                             [profile, profile])
            outputs.append(wav_payload(wav))
        self.assertEqual(outputs[0], outputs[1])
        self.assertEqual(outputs[0], outputs[2])
        self.assertEqual(outputs[0], outputs[3])
        neutral_pcm = memoryview(outputs[2]).cast("f")

        # A listener balance on the M ring is refused by v2 and room v1 ...
        refused = self.work / "refused.wav"
        for name in ("s420-s448-v2", "ooa-room-v1"):
            with self.subTest(profile=name):
                error = self.run_cli("render", back, "--target", "5.1.4", "--native-profile", name, "-o", refused,
                                     ok=False)
                diagnostic = [json.loads(l) for l in error.stderr.splitlines() if l.startswith(b"{")][-1]
                self.assertEqual(diagnostic["detail"], 16)  # OamdRenderError::unsupported_balance
                self.assertFalse(refused.exists())
        # ... and moved to the back by ISF reference v1: at +1 every reference send of
        # the M ring lands on the rear wall, so the front speakers fall silent.
        wav = self.work / "back.wav"
        self.run_cli("render", back, "--target", "5.1.4", "--native-profile", "ooa-isf-reference-v1", "-o", wav)
        self.assertEqual([r["render"]["native_profile"] for r in self.rows(wav) if r["type"] == "frame"], [3, 3])
        pcm = memoryview(wav_payload(wav)).cast("f")
        self.assertTrue(all(math.isfinite(v) for v in pcm))
        energy = lambda samples, ch: sum(v * v for v in samples[ch::10])
        for ch in (0, 1, 2):
            self.assertGreater(max(map(abs, neutral_pcm[ch::10])), 0.01)
            self.assertLess(max(map(abs, pcm[ch::10])), 1e-6)
        self.assertGreater(energy(pcm, 4) + energy(pcm, 5), energy(neutral_pcm, 4) + energy(neutral_pcm, 5))

        # TS 103 190-2 defines no 9.1.6 ISF matrix. The approximate profile renders
        # the 7.1.4 matrix's speakers where 9.1.6 has them and leaves the wides and
        # top sides silent; the other profiles refuse.
        seven = self.work / "isf-7.1.4.wav"
        self.run_cli("render", neutral, "--target", "7.1.4", "--native-profile", "ooa-isf-reference-v1", "-o", seven)
        wide = self.work / "isf-9.1.6.wav"
        self.run_cli("render", neutral, "--target", "9.1.6", "--native-profile", "ooa-isf-916-approx-v1", "-o", wide)
        self.assert_wave(wide, 16, 2688)
        planes = {}
        for wav in (seven, wide):
            rows = self.rows(wav)
            self.assertEqual([r["render"]["native_profile"] for r in rows if r["type"] == "frame"],
                             [4, 4] if wav == wide else [3, 3])
            names = [s["name"] for s in next(r for r in rows if r["type"] == "segment")["speakers"]]
            pcm = memoryview(wav_payload(wav)).cast("f")
            planes[wav] = {name: list(pcm[ch::len(names)]) for ch, name in enumerate(names)}
        self.assertEqual(len(planes[wide]), 16)
        for name, samples in planes[wide].items():
            with self.subTest(speaker=name):
                if name in planes[seven]:
                    self.assertEqual(samples, planes[seven][name])
                else:
                    self.assertIn(name, ("wide_left", "wide_right", "top_side_left", "top_side_right"))
                    self.assertFalse(any(samples))
        self.assertGreater(max(max(map(abs, s)) for n, s in planes[seven].items() if n != "lfe"), 0.01)
        # v2 and room v1 reject the listener balance before looking up the matrix.
        missing_matrix, unsupported_balance = 15, 16
        for name in ("s420-s448-v2", "ooa-room-v1", "ooa-isf-reference-v1"):
            for source in (neutral, back):
                with self.subTest(profile=name, source=source.name):
                    error = self.run_cli("render", source, "--target", "9.1.6", "--native-profile", name,
                                         "-o", refused, ok=False)
                    diagnostic = [json.loads(l) for l in error.stderr.splitlines() if l.startswith(b"{")][-1]
                    balance_first = source == back and name != "ooa-isf-reference-v1"
                    self.assertEqual(diagnostic["detail"], unsupported_balance if balance_first else missing_matrix)
                    self.assertFalse(refused.exists())

    def test_ac3_core_and_dependent_keep_both_signals(self):
        pcm = {}
        for mode in ["ac3", "donor", "dependent"]:
            path = self.work / (mode + ".ec3")
            wav = path.with_suffix(".wav")
            subprocess.run([fixture, mode, path], check=True)
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, 2 if mode == "dependent" else 1, 6144)
            pcm[mode] = wav_payload(wav)
        a = memoryview(pcm["ac3"]).cast("f")
        b = memoryview(pcm["donor"]).cast("f")
        stereo = memoryview(pcm["dependent"]).cast("f")
        self.assertNotEqual(a, b)
        self.assertEqual(stereo[::2], a)
        self.assertEqual(stereo[1::2], b)
        segment = next(row for row in self.rows(self.work / "dependent.wav") if row["type"] == "segment")
        self.assertEqual([s["name"] for s in segment["speakers"]], ["centre", "surround_left"])

    def test_multi_dependent_programme_exports_sixteen_named_signals(self):
        raw = self.work / "multi-dependent.ec3"
        subprocess.run([fixture, "multi-dependent", raw], check=True)
        groups = programme_groups(raw.read_bytes())
        # The PCM references are independent encodings of I1 and D0…D7 with the same coefficients.
        donors = []
        for source, channels in enumerate((6, 1, 1, 2, 2, 1, 1, 2, 2)):
            path = self.work / f"source-{source}.ec3"
            wav = path.with_suffix(".wav")
            subprocess.run([fixture, "multi-dependent-donor", path, str(source)], check=True)
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, channels, 3072)
            pcm = memoryview(wav_payload(wav)).cast("f")
            donors.append([pcm[ch::channels] for ch in range(channels)])

        expected = [
            ("front_left", 1, 0), ("front_right", 2, 0), ("centre", 0, 2), ("lfe", 0, 3),
            ("rear_left", 3, 0), ("rear_right", 3, 1),
            ("front_left_of_centre", 4, 0), ("front_right_of_centre", 4, 1), ("back_centre", 5, 0),
            ("surround_left", 0, 4), ("surround_right", 0, 5), ("top_centre", 6, 0),
            ("top_front_left", 7, 0), ("top_front_right", 7, 1),
            ("top_surround_left", 8, 0), ("top_surround_right", 8, 1),
        ]
        roles = [role for role, _, _ in expected]
        wav = raw.with_suffix(".wav")
        self.run_cli("decode", raw, "--programme", 1, "--base", "-o", wav)
        self.assertEqual(self.assert_wave(wav, 16, 3072), 0)
        payload = wav_payload(wav)
        pcm = memoryview(payload).cast("f")
        for index, (role, source, channel) in enumerate(expected):
            with self.subTest(speaker=role):
                output = pcm[index::16]
                self.assertGreater(max(map(abs, output)), 0.01)
                self.assertEqual(output.tobytes(), donors[source][channel].tobytes())

        def check_rows(rows, stream):
            self.assert_programme(rows, 1, stream=stream)
            configuration, = (row for row in rows if row["type"] == "configuration")
            segment, = (row for row in rows if row["type"] == "segment")
            self.assertEqual((configuration["signals"], segment["channels"], segment["wave_mask"]), (16, 16, 0))
            for row in (configuration, segment):
                self.assertEqual([speaker["name"] for speaker in row["speakers"]], roles)
            frames = [row for row in rows if row["type"] == "frame"]
            self.assertEqual([(r["au"], r["start_sample"], r["sample_count"]) for r in frames],
                             [(0, 0, 768), (0, 768, 768), (1, 1536, 768), (1, 2304, 768)])
            self.assertEqual(len(set(segment["signal_ids"])), 16)
            for frame in frames:
                bed, = frame["elements"]
                self.assertEqual([speaker["name"] for speaker in bed["speakers"]], roles)
                self.assertEqual(frame["signal_ids"], segment["signal_ids"])
                self.assertEqual(bed["signals"], segment["signal_ids"])
            return frames

        frames = check_rows(self.rows(wav), 0)
        group_sizes = [sum(map(len, group)) for group in groups]
        self.assertEqual([frame["source_byte"] for frame in frames],
                         [sum(group_sizes[:index]) + len(group[0]) for index, group in enumerate(groups)])

        container = self.work / "multi-dependent.mka"
        other = self.raw.read_bytes()
        midpoint = len(other) // 2
        units = [b"".join(frame for group in groups[first:first + 2] for frame in group) for first in (0, 2)]
        container.write_bytes(matroska_tracks([mkv_audio(), mkv_audio(channels=16)], [
            (1, 0, other[:midpoint], 0), (2, 0, units[0], 0),
            (1, 32, other[midpoint:], 0), (2, 32, units[1], 0),
        ]))
        container_wav = self.work / "container.wav"
        self.run_cli("decode", container, "--stream", 1, "--programme", 1, "--base", "-o", container_wav)
        self.assertEqual(self.assert_wave(container_wav, 16, 3072), 0)
        self.assertEqual(wav_payload(container_wav), payload)
        check_rows(self.rows(container_wav), 1)

    def test_container_edits_apply_once(self):
        output = self.work / "reference.wav"
        self.run_cli("decode", self.raw, "--base", "-o", output)
        ref = wav_payload(output)
        for skip, length in [(0, 3072), (127, 2441)]:
            path = self.work / f"view-{skip}.mp4"
            path.write_bytes(mp4(self.raw.read_bytes(), skip, length))
            wav = path.with_suffix(".wav")
            self.run_cli("decode", path, "--base", "-o", wav)
            self.assert_wave(wav, 1, length)
            self.assertEqual(wav_payload(wav), ref[skip*4:(skip+length)*4])
            rows = self.rows(wav)
            packets = [r for r in rows if r["type"] == "packet"]
            self.assertEqual([r["pts"]["ticks"] for r in packets], [-skip, 1536-skip])
            self.assertEqual([r["file_position"] for r in packets], [32, 32+self.raw.stat().st_size//2])
            self.assertEqual(sum(r["skip_samples"] for r in packets), skip)

    def test_missing_indexed_packet_keeps_complete_export(self):
        payload = self.raw.read_bytes()
        path = self.work / "faststart.mp4"
        path.write_bytes(mp4(payload, 0, 3072, faststart=True))
        wav = path.with_suffix(".wav")
        self.run_cli("decode", path, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072)
        sidecar = Path(str(wav) + ".jsonl")
        original = wav.read_bytes(), sidecar.read_bytes()
        with path.open("r+b") as f:
            f.truncate(path.stat().st_size - len(payload) // 2)
        self.run_cli("decode", path, "--base", "-o", wav, "--overwrite", ok=False)
        self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), original)

    def test_source_marker_at_frame_info_prefix_boundary(self):
        path = self.work / "prefixes.jsonl"
        subprocess.run([fixture, "marker-prefixes", path], check=True)
        shorter, complete = (json.loads(line) for line in path.read_text().splitlines())
        self.assertEqual((shorter["au"], complete["au"]), (0, 0))
        self.assertIsNone(shorter["eac3_extension_type_a"])
        self.assertIs(complete["eac3_extension_type_a"], True)

    def test_update_fields_match_motion_kind(self):
        subprocess.run([fixture, "native", self.raw], check=True)
        rows = [json.loads(line) for line in self.run_cli("inspect", self.raw).stdout.splitlines()]
        frame, joc, oamd, standalone = (r for r in rows if r["type"] == "frame")
        has_joc = json.loads(self.run_cli("capabilities").stdout)["features"]["joc"]
        for decoded in (frame, standalone):
            self.assertEqual(decoded["joc_decoded"], has_joc)
            if not has_joc:
                self.assertFalse(any(g["kind"] == 0 for g in decoded["gains"]))
                continue
            clip, = (g for g in decoded["gains"] if g["kind"] == 0)
            self.assertEqual((clip["raw_x"], clip["raw_y"], clip["policy"]), (5, 17, 0))
            self.assertFalse(clip["applied"])
            self.assertTrue(all(clip[k] is None for k in ("linear", "start_linear", "begin_sample", "end_sample")))
        self.assertFalse(standalone["oamd_decoded"])
        self.assertFalse(any(g["kind"] == 0 for g in joc["gains"]))
        joc_location = {"blob_index": 0, "source_byte_offset": 0, "source_bit_offset": 6013,
                        "bit_count": 72, "word_swapped": False, "error_bit": None}
        oamd_location = {**joc_location, "source_bit_offset": 5853, "bit_count": 120}
        self.assertEqual(frame["inspect_joc_source"], joc_location)
        self.assertEqual(frame["inspect_oamd_source"], oamd_location)
        self.assertEqual(joc["inspect_joc_source"],
                         {**joc_location, "source_byte_offset": 768, "word_swapped": True,
                          "error_bit": 6013 if has_joc else None})
        self.assertEqual(joc["joc_error"] is not None, has_joc)
        self.assertIsNone(joc["inspect_oamd_source"])
        self.assertEqual(oamd["inspect_oamd_source"],
                         {**oamd_location, "source_byte_offset": 1536, "error_bit": 5853})
        self.assertIsNotNone(oamd["oamd_error"])
        self.assertIsNone(oamd["inspect_joc_source"])
        self.assertTrue(frame["oamd_decoded"])
        self.assertEqual(len(frame["updates"]), 2)
        for update in frame["updates"]:
            self.assertEqual(update["kind"], 2)  # OOA_OAMD_NATIVE
            self.assertIsNone(update.get("first"))
            self.assertIsNone(update.get("last"))
            self.assertIsNotNone(update["native"]["position"])
            self.assertIsNone(update["effective"])
        motion_path = self.work / "motion.json"
        subprocess.run([fixture, "motion", motion_path], check=True)
        portable = json.loads(motion_path.read_text())
        update, = portable["updates"]
        self.assertEqual(update["kind"], 0)  # OOA_PHYSICAL_LINEAR
        self.assertEqual(update["first"], {"position": [-1, 1, 0], "gain": 0.25})
        self.assertEqual(update["last"], {"position": [1, 1, 0], "gain": 0.75})
        self.assertNotIn("native", update)

    def test_matroska_millisecond_timestamps(self):
        path = self.work / "blocks.mka"
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        path.write_bytes(matroska([(0, payload[:half], 0), (32, payload[half:], 0)]))
        wav = self.work / "blocks.wav"
        self.run_cli("decode", path, "--base", "-o", wav)
        self.assert_wave(wav, 1, 3072)
        rows = self.rows(wav)
        packets = [r for r in rows if r["type"] == "packet"]
        self.assertEqual([r["pts"] for r in packets], [{"ticks": ticks, "num": 1, "den": 1000}
                                                      for ticks in [125, 157]])
        self.assertTrue(all(not r["source_offset_is_file"] and r["file_position"] > 0 for r in packets))
        self.assertEqual([r["elementary_offset"] for r in packets], [0, self.raw.stat().st_size//2])

    def test_matroska_short_packets_and_padding(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        payload = self.raw.read_bytes()
        groups = []
        pos = 0
        for size in [274, 420, 566] * 2:
            groups.append(payload[pos:pos + size])
            pos += size
        self.assertEqual(pos, len(payload))
        # The third packet starts 7 ms after the expected continuous time.
        ticks = [0, 5, 23, 39, 44, 55]
        path = self.work / "short.mka"
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        source = wav_payload(reference)
        for padding in ([0] * 6, [0, -1000000, 0, 0, 0, 2000000]):
            path.write_bytes(matroska(zip(ticks, groups, padding)))
            wav = self.work / "short.wav"
            self.run_cli("decode", path, "--base", "-o", wav, "--overwrite")
            rows = self.rows(wav)
            frames = [r for r in rows if r["type"] == "frame"]
            self.assertEqual([r["au"] for r in frames], [0, 0, 0, 1, 1, 1])
            self.assertEqual([r["source_byte"] for r in frames], [0, 274, 694, 1260, 1534, 1954])
            times = [{"ticks": 125+t, "num": 1, "den": 1000} for t in ticks]
            self.assertEqual([r["pts"] for r in frames], times)
            self.assertEqual([r["source_pts"] for r in frames], times)
            if any(padding):
                self.assertEqual(wav_payload(wav), source[:256*4] + source[304*4:(3072-96)*4])
                self.assertEqual(frames[1]["written"], [{"source_sample": 304, "output_sample": 256, "samples": 464}])
            else:
                self.assertEqual(wav_payload(wav), source)

    def test_matroska_fixed_laces_trim_once_and_keep_selected_programme_clock(self):
        path, groups = self.programmes()
        reference = self.work / "programme.wav"
        self.run_cli("decode", path, "--programme", 1, "--base", "-o", reference)
        source = wav_payload(reference)
        payload = [b"".join(group[:2]) for group in groups]
        laces = [b"".join(payload[:3]), b"".join(payload[3:])]
        container = self.work / "fixed.mka"
        wav = container.with_suffix(".wav")
        cases = (
            (None, 0, 3072, [0, 0], [0, 0]),
            (1, 0, 3024, [0, 0], [0, 48]),
            (-1, 48, 3072, [48, 0], [0, 0]),
            (33, 0, 1488, [0, 0], [48, 1536]),
            (-33, 1584, 3072, [1536, 48], [0, 0]),
        )
        for padding_ms, begin, end, skip, discard in cases:
            with self.subTest(padding_ms=padding_ms):
                padding_ns = None if padding_ms is None else padding_ms * 1_000_000
                container.write_bytes(matroska([(0, laces, padding_ns, "fixed", 64)]))
                self.run_cli("decode", container, "--programme", 1, "--base", "-o", wav, "--overwrite")
                self.assert_wave(wav, 1, end - begin)
                self.assertEqual(wav_payload(wav), source[begin * 4:end * 4])

                rows = self.rows(wav)
                self.assert_programme(rows, 1)
                packets = [r for r in rows if r["type"] == "packet"]
                self.assertEqual([(r["start_sample"], r["sample_count"]) for r in packets],
                                 [(0, 1536), (1536, 1536)])
                self.assertGreater(packets[0]["file_position"], 0)
                self.assertEqual(packets[0]["file_position"], packets[1]["file_position"])
                self.assertEqual([r["skip_samples"] for r in packets], skip)
                self.assertEqual([r["discard_padding"] for r in packets], discard)
                times = [{"ticks": ticks, "num": 1, "den": 1000} for ticks in (125, 157)]
                self.assertEqual([r["pts"] for r in packets], times)
                frames = [r for r in rows if r["type"] == "frame"]
                self.assertEqual([r["source_pts"] for r in frames], [t for t in times for _ in range(3)])
                offsets = [sum(map(len, payload[:i])) + len(group[0]) for i, group in enumerate(groups)]
                self.assertEqual([r["source_byte"] for r in frames], offsets)
                for frame in frames:
                    time = frame["pts"]
                    self.assertEqual(Fraction(time["ticks"] * time["num"], time["den"]),
                                     Fraction(125, 1000) + Fraction(frame["start_sample"], 48000))
                writes = [span for frame in frames for span in frame["written"]]
                self.assertEqual([span["source_sample"] - span["output_sample"] for span in writes],
                                 [begin] * len(writes))
                self.assertEqual(sum(span["samples"] for span in writes), end - begin)
                self.assertEqual(rows[-1]["exported_samples"], end - begin)

    def test_matroska_variable_laces_trim_across_unequal_payload_sizes(self):
        short = self.work / "short.ec3"
        subprocess.run([fixture, "short", short], check=True)
        complete = self.raw.read_bytes()
        half = len(complete) // 2
        short_au = short.read_bytes()[:short.stat().st_size // 2]
        laces = [short_au, complete[:half], complete[half:]]
        self.assertGreater(len(laces[0]), len(laces[1]))
        self.raw.write_bytes(b"".join(laces))
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        source = wav_payload(reference)
        container = self.work / "variable.mka"
        wav = container.with_suffix(".wav")
        for mode in ("xiph", "ebml"):
            for padding_ms, begin, end in ((0, 0, 4608), (33, 0, 3024), (-33, 1584, 4608)):
                with self.subTest(mode=mode, padding_ms=padding_ms):
                    container.write_bytes(matroska([(0, laces, padding_ms * 1_000_000, mode, 96)]))
                    self.run_cli("decode", container, "--base", "-o", wav, "--overwrite")
                    self.assert_wave(wav, 1, end - begin)
                    self.assertEqual(wav_payload(wav), source[begin * 4:end * 4])

    def test_matroska_adjacent_laced_blocks_have_independent_trim(self):
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        laces = [payload[:half], payload[half:]]
        self.raw.write_bytes(payload * 2)
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        source = wav_payload(reference)
        container = self.work / "adjacent.mka"
        wav = container.with_suffix(".wav")
        cases = (
            (1, 1, [(0, 3024), (3072, 6096)]),
            (-1, -1, [(48, 3072), (3120, 6144)]),
            (-64, None, [(3072, 6144)]),
            (None, 64, [(0, 3072)]),
        )
        for first, second, slices in cases:
            with self.subTest(first=first, second=second):
                blocks = [(ms, laces, None if pad is None else pad * 1_000_000, "fixed", 64)
                          for ms, pad in ((0, first), (64, second))]
                container.write_bytes(matroska(blocks))
                self.run_cli("decode", container, "--base", "-o", wav, "--overwrite")
                self.assert_wave(wav, 1, sum(end - begin for begin, end in slices))
                self.assertEqual(wav_payload(wav), b"".join(source[begin * 4:end * 4] for begin, end in slices))
                packets = [r for r in self.rows(wav) if r["type"] == "packet"]
                positions = [r["file_position"] for r in packets]
                self.assertEqual(positions, [positions[0], positions[0], positions[2], positions[2]])
                self.assertLess(positions[0], positions[2])

    def test_matroska_laced_padding_beyond_block_does_not_publish(self):
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        laces = [payload[:half], payload[half:]]
        container = self.work / "excess-padding.mka"
        # The old FFmpeg packet trim field narrows this to 48 samples.
        wrapped_ns = (1 << 32) * 1_000_000_000 // 48_000 + 1_000_000
        for padding_ns in (65_000_000, -65_000_000, wrapped_ns, -wrapped_ns):
            with self.subTest(padding_ns=padding_ns):
                wav = self.work / f"excess-{padding_ns}.wav"
                sidecar = wav.with_suffix(".wav.jsonl")
                container.write_bytes(matroska([
                    (0, laces, None, "fixed", 64),
                    (64, laces, padding_ns, "fixed", 64),
                    (128, laces, None, "fixed", 64),
                ]))
                result = self.run_cli("decode", container, "--base", "-o", wav, ok=False)
                self.assertIn(b"DiscardPadding", result.stderr)
                self.assertFalse(wav.exists())
                self.assertFalse(sidecar.exists())

        wav = self.work / "existing.wav"
        sidecar = wav.with_suffix(".wav.jsonl")
        self.run_cli("decode", self.raw, "--base", "-o", wav)
        original = wav.read_bytes(), sidecar.read_bytes()
        self.run_cli("decode", container, "--base", "-o", wav, "--overwrite", ok=False)
        self.assertEqual((wav.read_bytes(), sidecar.read_bytes()), original)

    def test_matroska_codec_delay_intersects_first_block_padding(self):
        payload = self.raw.read_bytes()
        half = len(payload) // 2
        laces = [payload[:half], payload[half:]]
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        source = wav_payload(reference)
        container = self.work / "codec-delay.mka"
        wav = container.with_suffix(".wav")
        for laced in (False, True):
            for padding_ms, begin, end in ((0, 96, 3072), (1, 96, 3024), (-1, 96, 3072), (-3, 144, 3072)):
                with self.subTest(laced=laced, padding_ms=padding_ms):
                    padding_ns = padding_ms * 1_000_000
                    block = (0, laces, padding_ns, "fixed", 64) if laced else (0, payload, padding_ns)
                    container.write_bytes(matroska([block], codec_delay_ns=2_000_000))
                    self.run_cli("decode", container, "--base", "-o", wav, "--overwrite")
                    self.assert_wave(wav, 1, end - begin)
                    self.assertEqual(wav_payload(wav), source[begin * 4:end * 4])
                    rows = self.rows(wav)
                    self.assertEqual(rows[0]["initial_padding"], 96)
                    packets = [r for r in rows if r["type"] == "packet"]
                    times = [{"ticks": ticks, "num": 1, "den": 1000} for ticks in ((123, 155) if laced else (123,))]
                    self.assertEqual([r["pts"] for r in packets], times)

    def test_multi_au_wave_packets(self):
        src = self.work / "core.ac3"
        subprocess.run([fixture, "ac3", src], check=True)
        payload = src.read_bytes()
        fmt = struct.pack("<HHIIHHH", 0x2000, 1, 48000, 4000, 3840, 16, 0)
        wrapped = self.work / "multi.wav"
        wrapped.write_bytes(wave_with_fact(fmt, 6144, payload))
        a, b = self.work / "a.wav", self.work / "b.wav"
        for path, out in ((src, a), (wrapped, b)):
            self.run_cli("decode", path, "--base", "-o", out)
        self.assertEqual(wav_payload(a), wav_payload(b))
        rows = self.rows(b)
        packet, = (r for r in rows if r["type"] == "packet")
        self.assertEqual(packet["sample_count"], 6144)
        self.assertTrue(packet["file_position_is_payload"])
        self.assertEqual(wrapped.read_bytes()[packet["file_position"]:], payload)
        frames = [r for r in rows if r["type"] == "frame"]
        self.assertEqual([r["start_sample"] for r in frames], list(range(0, 6144, 1536)))
        self.assertEqual([r["source_byte"] for r in frames], list(range(0, len(payload), 128)))
        self.assertEqual(frames[-1]["written"][0]["source_sample"] + 1536, 6144)

    def test_wave_ends_packet_inside_syncframe(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        payload = self.raw.read_bytes() * 3
        self.raw.write_bytes(payload)
        # WAVEFORMATEXTENSIBLE with the Dolby Digital Plus media subtype.
        fmt = struct.pack("<HHIIHHHHI", 0xfffe, 1, 48000, 39375, 2, 16, 22, 16, 4)
        fmt += bytes.fromhex("af87fba7022dfb42a4d405cd93843bdd")
        path = self.work / "fragments.wav"
        path.write_bytes(wave_with_fact(fmt, 9216, payload))
        a, b = self.work / "a.wav", self.work / "b.wav"
        for inp, out in ((self.raw, a), (path, b)):
            self.run_cli("decode", inp, "--base", "-o", out)
        self.assertEqual(wav_payload(a), wav_payload(b))
        rows = self.rows(b)
        frames = [r for r in rows if r["type"] == "frame"]
        packets = [r for r in rows if r["type"] == "packet"]
        starts = {r["source_byte"] for r in frames}
        self.assertTrue(any(p["elementary_offset"] not in starts for p in packets))
        for packet in packets:
            pos, size = packet["elementary_offset"], packet["bytes"]
            owners = [r for r in frames if pos <= r["source_byte"] < pos + size]
            self.assertEqual(packet["sample_count"], sum(r["sample_count"] for r in owners))
            self.assertEqual(packet["start_sample"], owners[0]["start_sample"])
            file_pos = packet["file_position"]
            self.assertEqual(path.read_bytes()[file_pos:file_pos+size], payload[pos:pos+size])

    def test_timestamped_packet_spans_aus(self):
        subprocess.run([fixture, "short", self.raw], check=True)
        payload = self.raw.read_bytes()
        path = self.work / "large-block.mka"
        path.write_bytes(matroska([(0, payload, 0)]))
        rows = [json.loads(line) for line in self.run_cli("inspect", path).stdout.splitlines()]
        packet, = (r for r in rows if r["type"] == "packet")
        self.assertEqual((packet["start_sample"], packet["sample_count"]), (0, 3072))
        frames = [r for r in rows if r["type"] == "frame"]
        self.assertEqual([r["au"] for r in frames], [0, 0, 0, 1, 1, 1])
        for frame in frames:
            time = frame["pts"]
            self.assertEqual(Fraction(time["ticks"] * time["num"], time["den"]),
                             Fraction(125, 1000) + Fraction(frame["start_sample"], 48000))

    def test_configuration_change_starts_new_wave(self):
        core = self.work / "first.ac3"
        subprocess.run([fixture, "ac3", core], check=True)
        self.raw.write_bytes(core.read_bytes() + self.raw.read_bytes())
        wav = self.work / "changed.wav"
        self.run_cli("decode", self.raw, "--base", "-o", wav)
        rows = self.rows(wav)
        segs = [r for r in rows if r["type"] == "segment"]
        self.assertEqual(len(segs), 2)
        self.assert_wave(self.work / segs[0]["file"], 1, 6144)
        self.assert_wave(self.work / segs[1]["file"], 1, 3072)
        self.assertNotEqual(segs[0]["config"], segs[1]["config"])
        configurations = {(r["id"], r["epoch"]) for r in rows if r["type"] == "configuration"}
        frames = {(r["config"], r["epoch"]) for r in rows if r["type"] == "frame"}
        self.assertEqual(configurations, frames)
        self.assertEqual(len({epoch for _, epoch in configurations}), 2)

    def test_wave_channel_order_round_trip(self):
        for channels in [2, 6, 8, 10]:
            path = self.work / f"signed-{channels}.wav"
            subprocess.run([fixture, f"signed-{channels}", path], check=True)
            mask = self.assert_wave(path, channels, 11)
            expected = [(1 if channel % 2 == 0 else -1) * (32 * channel + sample)
                        for sample in range(1, 12) for channel in range(channels)]
            self.assertEqual(wav_payload(path), struct.pack("<" + "f" * len(expected), *expected))
            self.assertEqual(mask, 0x60f if channels == 6 else 0)

    def test_failure_does_not_publish(self):
        output = self.work / "refused.wav"
        self.run_cli("decode", self.raw, "--scene", "-o", output, ok=False)
        self.assertFalse(output.exists())
        self.assertFalse(Path(str(output) + ".jsonl").exists())
        self.raw.write_bytes(self.raw.read_bytes()[:-1])
        error = self.run_cli("decode", self.raw, "--base", "-o", output, ok=False)
        rows = [json.loads(l) for l in error.stderr.splitlines() if l.startswith(b"{")]
        self.assertEqual(rows[-1]["status"], -7)
        self.assertFalse(output.exists())
        self.raw.write_bytes(b"unsupported media")
        self.run_cli("inspect", self.raw, ok=False)


def iamf_tone(signal, sample):
    """The fixture's tone (tests/fixtures/iamf_stream.hpp) as the float the decoder delivers."""
    value = (-1.0 if signal % 2 else 1.0) * 0.5 * math.sin(2 * math.pi * 250.0 * (signal + 1) * sample / 48000.0)
    scaled = value * 32767
    rounded = math.floor(scaled + 0.5) if scaled >= 0 else -math.floor(-scaled + 0.5)
    return rounded / 32768.0


class IamfFileTests(unittest.TestCase):
    """Raw IAMF files: catalogue, inspect and render of a chosen mix presentation."""

    @classmethod
    def setUpClass(cls):
        caps = json.loads(subprocess.run([cli, "capabilities"], capture_output=True, check=True).stdout)
        if not caps.get("iamf"):
            raise unittest.SkipTest("this CLI was built without IAMF support")
        cls.capabilities = caps["iamf"]

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.work = Path(self.directory.name)
        self.iamf = self.work / "two.iamf"
        subprocess.run([fixture, "iamf-presentations", self.iamf], check=True)

    def run_cli(self, *args, code=0):
        call = subprocess.run([cli, *map(str, args)], capture_output=True)
        self.assertEqual(call.returncode, code, call.stderr.decode(errors="replace"))
        return call

    def lines(self, call):
        return [json.loads(row) for row in call.stdout.splitlines()]

    def rows(self, path):
        return [json.loads(row) for row in Path(str(path) + ".jsonl").read_text().splitlines()]

    def planes(self, path, channels):
        data = wav_payload(path)
        values = struct.unpack("<%df" % (len(data) // 4), data)
        return [values[c::channels] for c in range(channels)]

    def render(self, presentation, target):
        output = self.work / f"p{presentation}-{target}.wav"
        self.run_cli("render", self.iamf, "--presentation", presentation, "--target", target, "-o", output)
        return output, self.rows(output)

    def test_capabilities_report_iamf_rendering(self):
        rates = {"ipcm": [16000, 32000, 44100, 48000, 96000], "Opus": [48000],
                 "fLaC": [8000, 16000, 22050, 24000, 32000, 44100, 48000, 88200, 96000, 176400, 192000]}
        if args.iamf_aac:
            rates["mp4a"] = [7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000,
                             64000, 88200, 96000]
        self.assertEqual(self.capabilities["codecs"], list(rates))
        self.assertEqual(self.capabilities["sample_rates"], rates)
        self.assertEqual(sorted(self.capabilities["targets"]),
                         ["2.0", "5.1", "5.1.4", "7.1", "7.1.4", "9.1.6", "binaural"])

    def test_catalogue_and_inspect_list_presentations_elements_and_codecs(self):
        presentations = self.lines(self.run_cli("programmes", self.iamf))
        self.assertEqual([r["presentation"] for r in presentations], [1, 2])
        self.assertEqual(presentations[0]["annotations"], [{"language": "en-us", "text": "object and bed"}])
        self.assertEqual([[e["element_id"] for e in r["sub_mixes"][0]["elements"]] for r in presentations], [[10, 20], [10]])
        self.assertTrue(all(r["renderable"] for r in presentations))
        track, = self.lines(self.run_cli("tracks", self.iamf))
        self.assertEqual((track["codec"], track["codec_supported"], track["sample_rate"]), ("iamf", True, 48000))

        rows = self.lines(self.run_cli("inspect", self.iamf, "--presentation", 2))
        kinds = [r["type"] for r in rows]
        self.assertEqual(kinds[:7], ["input", "sequence", "codec_config", "audio_element", "audio_element",
                                     "presentation", "presentation"])
        self.assertEqual((rows[0]["presentation"], rows[0]["presentation_selected"]), (2, True))
        codec = rows[2]
        self.assertEqual((codec["codec"], codec["sample_rate"], codec["sample_size"], codec["samples_per_frame"]),
                         ("ipcm", 48000, 16, 480))
        obj, bed = rows[3], rows[4]
        self.assertEqual((obj["element_id"], obj["element_type"], obj["channels"], obj["substreams"]),
                         (10, "object_based", 1, [0]))
        self.assertEqual((bed["element_id"], bed["element_type"], bed["channels"], bed["layers"], bed["loudspeaker_layout"]),
                         (20, "channel_based", 2, 1, 1))
        configuration = rows[7]
        self.assertEqual((configuration["type"], configuration["presentation"]), ("configuration", 2))
        self.assertEqual([(e["element_id"], e["position_parameter_id"]) for e in configuration["elements"]], [(10, 41)])
        units = [r for r in rows if r["type"] == "unit"]
        self.assertEqual([u["start_sample"] for u in units], [0, 480, 960, 1440])
        self.assertEqual(units[-1]["codec_valid"], {"begin": 0, "end": 400})
        position = units[0]["elements"][0]["position"]
        self.assertEqual((position["id"], position["defaulted"], position["subblocks"][0]["values"][0][0][0]), (41, True, -30))
        self.assertEqual(rows[-1], {"type": "end", "units": 4, "exported_samples": 0})
        # Without a choice the first mix presentation is used.
        default = self.lines(self.run_cli("inspect", self.iamf))
        self.assertEqual((default[0]["presentation"], default[0]["presentation_selected"]), (1, False))

    def test_each_presentation_renders_its_own_elements(self):
        first, rows = self.render(1, "5.1")
        segment = next(r for r in rows if r["type"] == "segment")
        self.assertEqual([s["name"] for s in segment["speakers"]],
                         ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"])
        self.assertEqual((segment["channels"], segment["tail_samples"], segment["delay_samples"]), (6, 0, 0))
        length = 4 * 480 - 80
        left, right, centre, lfe, ls, rs = self.planes(first, 6)
        self.assertEqual(len(left), length)
        for n in list(range(1, 959)) + list(range(962, length)):
            obj, bed_l, bed_r = iamf_tone(0, n), iamf_tone(1, n), iamf_tone(2, n)
            # The object sits at +30 degrees for units 0 and 1, at +110 from unit 2.
            self.assertAlmostEqual(left[n], bed_l + (obj if n < 960 else 0), delta=2e-5)
            self.assertAlmostEqual(ls[n], obj if n > 961 else 0, delta=2e-5)
            self.assertAlmostEqual(right[n], bed_r, delta=2e-5)
            self.assertEqual((centre[n], lfe[n], rs[n]), (0, 0, 0))
        second, _ = self.render(2, "5.1")
        left2, right2, centre2, lfe2, ls2, rs2 = self.planes(second, 6)
        for n in range(1, length):
            self.assertAlmostEqual(right2[n], iamf_tone(0, n), delta=2e-5)
            self.assertEqual((left2[n], centre2[n], ls2[n]), (0, 0, 0))
        written = sum(s["samples"] for r in rows if r["type"] == "unit" for s in r["written"])
        self.assertEqual((written, rows[-1]["exported_samples"]), (length, length))

    def test_9_1_6_output_keeps_sixteen_named_outputs(self):
        output, rows = self.render(1, "9.1.6")
        segment = next(r for r in rows if r["type"] == "segment")
        self.assertEqual([(s["label"], s["name"]) for s in segment["speakers"]], [
            ("M+060", "wide_left"), ("M-060", "wide_right"), ("M+000", "centre"), ("LFE1", "lfe"),
            ("M+135", "rear_left"), ("M-135", "rear_right"), ("M+030", "front_left"), ("M-030", "front_right"),
            ("M+090", "side_left"), ("M-090", "side_right"), ("U+045", "top_front_left"), ("U-045", "top_front_right"),
            ("U+135", "top_rear_left"), ("U-135", "top_rear_right"), ("U+090", "top_side_left"), ("U-090", "top_side_right")])
        self.assertEqual([s["polar"][:2] for s in segment["speakers"] if s["polar"]][:3], [[60, 0], [-60, 0], [0, 0]])
        # No WAVE channel mask can express this order; the sidecar carries it.
        self.assertEqual((segment["channels"], segment["wave_mask"]), (16, 0))
        planes = self.planes(output, 16)
        self.assertEqual(len(planes[0]), 4 * 480 - 80)
        for n in list(range(1, 959)) + list(range(962, 1840)):
            obj, bed_l, bed_r = iamf_tone(0, n), iamf_tone(1, n), iamf_tone(2, n)
            # The bed and the object at +30 land on the +-30 pair; at +110 the
            # object pans between the side and rear left outputs, power preserved.
            self.assertAlmostEqual(planes[6][n], bed_l + (obj if n < 960 else 0), delta=2e-5)
            self.assertAlmostEqual(planes[7][n], bed_r, delta=2e-5)
            if n > 961:
                self.assertAlmostEqual(planes[8][n] ** 2 + planes[4][n] ** 2, obj * obj, delta=2e-5)
                self.assertGreater(planes[8][n] * obj, -1e-9)
                self.assertGreater(planes[4][n] * obj, -1e-9)
            for c in (0, 1, 2, 3, 5, 9, 10, 11, 12, 13, 14, 15):
                self.assertEqual(planes[c][n], 0)

    def test_expanded_9_1_6_element_is_named_and_reaches_its_loudspeakers(self):
        """IAMF's expanded loudspeaker layout 8 (9.1.6): each coded channel c an impulse at sample
        3 + 7c + u of unit u, (4096 + 1024c) / 32768 in size and negative for odd c, at -6 dB."""
        source = self.work / "expanded916.iamf"
        subprocess.run([fixture, "iamf-expanded", source, "8", "9", "7"], check=True)
        rows = self.lines(self.run_cli("inspect", source))
        element, = [r for r in rows if r["type"] == "audio_element"]
        self.assertEqual((element["channels"], element["layers"], element["layer_layouts"], element["loudspeaker_layout"],
                          element["expanded_loudspeaker_layout"]), (16, 1, [15], 15, 8))
        configuration, = [r for r in rows if r["type"] == "configuration"]
        self.assertEqual((configuration["elements"][0]["loudspeaker_layout"],
                          configuration["elements"][0]["expanded_loudspeaker_layout"]), (15, 8))
        self.assertEqual([u["binding"] for u in rows if u["type"] == "unit"], ["bound", "bound"])
        output = self.work / "expanded916.wav"
        self.run_cli("render", source, "--target", "9.1.6", "-o", output)
        # The 9.1.6 outputs are the element's planes one to one, in liboar's order of the coded channels.
        coded = (2, 3, 14, 15, 6, 7, 0, 1, 4, 5, 8, 9, 12, 13, 10, 11)
        gain = 10 ** (-6 / 20)
        planes = self.planes(output, 16)
        self.assertEqual(len(planes[0]), 2 * 480)
        for o, c in enumerate(coded):
            impulse = (-1 if c % 2 else 1) * (4096 + 1024 * c) / 32768
            for u in range(2):
                for n in range(480):
                    expected = impulse * gain if n == 3 + 7 * c + u else 0
                    self.assertAlmostEqual(planes[o][u * 480 + n], expected, delta=1e-6)
        # Stereo-S (expanded code 1) decodes but names no loudspeakers, so neither binds nor renders.
        stereo_s = self.work / "stereo-s.iamf"
        subprocess.run([fixture, "iamf-expanded", stereo_s, "1", "1", "1"], check=True)
        rows = self.lines(self.run_cli("inspect", stereo_s))
        element, = [r for r in rows if r["type"] == "audio_element"]
        self.assertEqual((element["loudspeaker_layout"], element["expanded_loudspeaker_layout"]), (15, 1))
        units = [u for u in rows if u["type"] == "unit"]
        self.assertEqual(len(units), 2)
        for unit in units:
            self.assertEqual(unit["binding"], "expanded loudspeaker layout 1 has no named loudspeakers in the scene model")
        refused = self.work / "stereo-s.wav"
        call = self.run_cli("render", stereo_s, "--target", "7.1.4", "-o", refused, code=1)
        diagnostic = [json.loads(l) for l in call.stderr.splitlines() if l.startswith(b"{")][-1]
        self.assertEqual((diagnostic["operation"], diagnostic["element_id"]), ("renderer_create", 20))
        self.assertFalse(refused.exists())

    def test_binaural_output_runs_the_tail_past_the_trimmed_end(self):
        output, rows = self.render(2, "binaural")
        segment = next(r for r in rows if r["type"] == "segment")
        self.assertEqual([s["name"] for s in segment["speakers"]], ["left_ear", "right_ear"])
        tail = segment["tail_samples"]
        self.assertEqual(tail, 8191)
        left, right = self.planes(output, 2)
        self.assertEqual(len(left), 1840 + tail)
        self.assertGreater(sum(v * v for v in left[1840:]) + sum(v * v for v in right[1840:]), 0)
        units = [r for r in rows if r["type"] == "unit"]
        self.assertEqual([u["render"]["last"] for u in units], [False, False, False, True])
        # A filter set by name in place of the element's own.
        self.assertIsNone(segment["binaural_filters"])
        output = self.work / "direct.wav"
        self.run_cli("render", self.iamf, "--presentation", 2, "--target", "binaural", "--binaural-filters", "oar-direct",
                     "-o", output)
        segment, = [r for r in self.rows(output) if r["type"] == "segment"]
        self.assertEqual((segment["binaural_filters"], segment["tail_samples"]), ("oar-direct", 255))
        self.assertEqual(len(self.planes(output, 2)[0]), 1840 + 255)
        for args in (("--target", "binaural", "--binaural-filters", "direct"),
                     ("--target", "2.0", "--binaural-filters", "oar-direct")):
            with self.subTest(args=args):
                self.run_cli("render", self.iamf, *args, "-o", output, "--overwrite", code=2)

    def test_renders_lpcm_at_its_own_sample_rate(self):
        """44.1 kHz LPCM in 441-sample units renders at 44.1 kHz: the catalogue, the WAVE header and the
        sidecar give the rate, and the bed alone reaches the 2.0 loudspeakers under its -6 dB mix gain
        while the output mix gain holds 0 dB (the first 132 samples of each unit)."""
        source = self.work / "rate.iamf"
        subprocess.run([fixture, "iamf-rate", source, "44100"], check=True)
        track, = self.lines(self.run_cli("tracks", source))
        self.assertEqual(track["sample_rate"], 44100)
        output = self.work / "rate.wav"
        self.run_cli("render", source, "--target", "2.0", "-o", output)
        content = output.read_bytes()
        self.assertEqual(struct.unpack_from("<HI", content, content.index(b"fmt ") + 10), (2, 44100))
        rows = self.rows(output)
        segment, = [r for r in rows if r["type"] == "segment"]
        self.assertEqual(segment["rate"], 44100)
        units = [r for r in rows if r["type"] == "unit"]
        self.assertEqual([u["start_sample"] for u in units], [0, 441, 882])
        left, right = self.planes(output, 2)
        self.assertEqual(len(left), 3 * 441)
        gain = 10 ** (-6 / 20)
        for u in range(3):
            for n in range(441 * u + 1, 441 * u + 132):
                self.assertAlmostEqual(left[n], iamf_tone(1, n) * gain, delta=2e-6)
                self.assertAlmostEqual(right[n], iamf_tone(2, n) * gain, delta=2e-6)

    def test_catalogue_and_reading_agree_presentation_by_presentation(self):
        """In one file, presentation 1 is 48 kHz LPCM; 2 to 5 use a codec IAMF does not define, a 44.1 kHz codec config beside the
        48 kHz one, a stereo layer under a 5.1 layer and a codec config with another frame size, both
        beyond the profile's limits. The catalogue lists 1 and 4 as renderable and each other one with the
        reason rendering gives; rendering 1 (also by default) works, the refused ones fail with that
        reason. Presentation 4 renders the layer of the target: its stereo layer to 2.0, its 5.1 layer,
        whose L5/R5, centre and LFE arrive as sent, to 5.1."""
        mixed = self.work / "mixed.iamf"
        subprocess.run([fixture, "iamf-mixed", mixed], check=True)
        rows = {row["presentation"]: row for row in self.lines(self.run_cli("programmes", mixed))}
        self.assertEqual(sorted(rows), [1, 2, 3, 4, 5])
        self.assertEqual([rows[p]["renderable"] for p in sorted(rows)], [True, False, False, True, False])
        self.assertIsNone(rows[1]["reason"])
        for text, p in (("codec zzzz", 2), ("codec config 3", 3), ("codec config 5", 5)):
            self.assertIn(text, rows[p]["reason"])
        for args in ((), ("--presentation", 1)):
            output = self.work / f"mixed{len(args)}.wav"
            self.run_cli("render", mixed, *args, "--target", "2.0", "-o", output)
            first = [r for r in self.rows(output) if r["type"] == "input"][0]
            self.assertEqual(first["presentation"], 1)
            left, right = self.planes(output, 2)
            self.assertEqual(len(left), 3 * 480)
        for p in (2, 3, 5):
            with self.subTest(presentation=p):
                output = self.work / f"refused{p}.wav"
                call = self.run_cli("render", mixed, "--presentation", p, "--target", "2.0", "-o", output, code=1)
                diagnostic = [json.loads(l) for l in call.stderr.splitlines() if l.startswith(b"{")][-1]
                self.assertEqual(diagnostic["status"], "unsupported")
                self.assertEqual(diagnostic["message"], rows[p]["reason"])
                self.assertFalse(output.exists())
        for target, layout, expected in (("2.0", 1, (2, 3)), ("5.1", 2, (4, 5, 6, 7))):
            with self.subTest(target=target):
                output = self.work / f"layered-{target}.wav"
                self.run_cli("render", mixed, "--presentation", 4, "--target", target, "-o", output)
                configuration, = [r for r in self.rows(output) if r["type"] == "configuration"]
                self.assertEqual(configuration["elements"][0]["loudspeaker_layout"], layout)
                planes = self.planes(output, 2 if target == "2.0" else 6)
                for channel, tone in enumerate(expected):
                    for n in range(1, 3 * 480):
                        self.assertAlmostEqual(planes[channel][n], iamf_tone(tone, n), delta=2e-5)

    @staticmethod
    def leb128(value):
        out = bytearray()
        while True:
            out.append(value & 0x7f | (0x80 if value > 0x7f else 0))
            value >>= 7
            if not value:
                return bytes(out)

    def test_detection_reads_the_sequence_header_as_the_reader_does(self):
        """An IA sequence header with a 200-byte extension header is IAMF and renders as without it;
        a file cut inside the header reports the truncation on the IAMF path; broken sizes, an
        extension past obu_size, another code and an MPEG audio frame header are not IAMF."""
        data = self.iamf.read_bytes()
        self.assertEqual(data[0] >> 3, 31)
        size, i = 0, 1
        while True:
            size |= (data[i] & 0x7f) << (7 * (i - 1))
            i += 1
            if not data[i - 1] & 0x80:
                break
        payload, rest = data[i:i + size], data[i + size:]
        inner = self.leb128(200) + bytes(200) + payload
        extended = self.work / "extended.iamf"
        extended.write_bytes(bytes([data[0] | 1]) + self.leb128(len(inner)) + inner + rest)
        self.assertEqual(self.lines(self.run_cli("programmes", extended)), self.lines(self.run_cli("programmes", self.iamf)))
        renders = []
        for source in (self.iamf, extended):
            output = self.work / f"{source.stem}.wav"
            self.run_cli("render", source, "--presentation", 1, "--target", "5.1", "-o", output)
            renders.append(wav_payload(output))
        self.assertEqual(renders[0], renders[1])

        truncated = self.work / "truncated.iamf"
        truncated.write_bytes(data[:i + 3])
        call = self.run_cli("programmes", truncated, code=1)
        diagnostic = [json.loads(l) for l in call.stderr.splitlines() if l.startswith(b"{")][-1]
        self.assertEqual((diagnostic["format"], diagnostic["stage"], diagnostic["status"]), ("iamf", "obu", "invalid_data"))
        self.assertIn("truncated", diagnostic["message"])

        for name, head in (("size.bin", bytes([0xf8] + [0x80] * 8 + [0x01]) + bytes(16)),
                           ("extension.bin", bytes([0xf9, 0x02, 0x05]) + b"iamf"),
                           ("huge-extension.bin", bytes([0xf9, 0x40] + [0x80] * 7 + [0x40]) + bytes(64)),
                           ("code.bin", bytes([0xf8, 0x06]) + b"iamx" + bytes([4, 4])),
                           ("mpeg.bin", bytes([0xff, 0xfb, 0x90, 0x64, 0x00]) + bytes(400))):
            with self.subTest(name=name):
                path = self.work / name
                path.write_bytes(head)
                call = self.run_cli("programmes", path, code=1)
                self.assertNotIn(b'"format":"iamf"', call.stderr)
                self.assertIn(b"open input", call.stderr)
    def test_mp4_tracks_render_like_the_raw_file(self):
        raw, raw_rows = self.render(1, "5.1.4")
        raw_units = [r for r in raw_rows if r["type"] == "unit"]
        for layout, stream in (("mp4", 0), ("fragmented", 0), ("leading", 1), ("stz2", 0)):
            with self.subTest(layout=layout):
                source = self.work / f"two-{layout}.mp4"
                subprocess.run([fixture, "iamf-presentations", source, layout], check=True)
                output = self.work / f"{layout}.wav"
                self.run_cli("render", source, "--presentation", 1, "--target", "5.1.4", "-o", output)
                # The same descriptors and temporal units give the same PCM and the same timeline.
                self.assertEqual(wav_payload(output), wav_payload(raw))
                rows = self.rows(output)
                first = rows[0]
                self.assertEqual((first["type"], first["format"], first["stream"], first["presentation"]),
                                 ("input", "iamf-mp4", stream, 1))
                container = next(r for r in rows if r["type"] == "container")
                self.assertEqual((container["container"], container["timescale"], container["samples"],
                                  container["fragmented"], container["edits"], container["roll_distance"],
                                  container["roll_samples"], container["roll_implied"]),
                                 ("mp4", 48000, 4, layout == "fragmented", [], None, 0, False))
                units = [r for r in rows if r["type"] == "unit"]
                self.assertEqual(len(units), len(raw_units))
                data = source.read_bytes()
                time = 0
                for i, (unit, reference) in enumerate(zip(units, raw_units)):
                    for key in ("start_sample", "sample_count", "codec_valid", "elements", "written"):
                        self.assertEqual(unit[key], reference[key], key)
                    duration = 400 if i == 3 else 480
                    self.assertEqual(unit["container"], {"sample": i, "sample_entry": 0, "decode_time": time,
                                                         "duration": duration, "consistent": True})
                    time += duration
                    # Offsets are file coordinates: each unit starts with its parameter block OBU.
                    self.assertEqual(data[unit["source_byte_offset"]] >> 3, 3)
                end = rows[-1]
                self.assertEqual(end["container"], {"units": 4, "timeline_mismatches": 0, "edit_consistent": None})

    def test_sample_entries_continue_the_render(self):
        """A track whose samples change to a second sample entry, the same elements with the bed at -6 dB,
        reads as two IA sequences on one clock: inspect reports a configuration for each entry and each
        unit's entry and decode time, and the render goes on into one file, where the bed of the second
        run is 6 dB lower. A second entry with other elements stops the render with the reason; inspect
        reads through it."""
        track = self.work / "entries.mp4"
        subprocess.run([fixture, "iamf-presentations", track, "entries"], check=True)
        rows = self.lines(self.run_cli("inspect", track, "--presentation", 1))
        container = next(r for r in rows if r["type"] == "container")
        self.assertEqual((container["samples"], container["sample_entries"]), (8, 2))
        self.assertEqual([r["sample_entry"] for r in rows if r["type"] == "configuration"], [0, 1])
        units = [r for r in rows if r["type"] == "unit"]
        self.assertEqual([u["container"]["sample_entry"] for u in units], [0] * 4 + [1] * 4)
        self.assertEqual([u["start_sample"] for u in units], [0, 480, 960, 1440, 1840, 2320, 2800, 3280])
        self.assertTrue(all(u["container"]["consistent"] for u in units))
        self.assertEqual(rows[-1]["container"]["timeline_mismatches"], 0)
        output = self.work / "entries.wav"
        self.run_cli("render", track, "--presentation", 1, "--target", "5.1", "-o", output)
        left, right = self.planes(output, 6)[:2]
        self.assertEqual(len(right), 2 * 1840)
        gain = 10 ** (-6 / 20)
        for n in range(1, 1840):
            self.assertAlmostEqual(right[n], iamf_tone(2, n), delta=2e-5)
            self.assertAlmostEqual(right[1840 + n], iamf_tone(2, n) * gain, delta=2e-5)

        other = self.work / "entries-bed.mp4"
        subprocess.run([fixture, "iamf-presentations", other, "entries-bed"], check=True)
        rows = self.lines(self.run_cli("inspect", other, "--presentation", 1))
        self.assertEqual([len(r["elements"]) for r in rows if r["type"] == "configuration"], [2, 1])
        self.assertEqual(sum(r["type"] == "unit" for r in rows), 7)
        output = self.work / "entries-bed.wav"
        call = self.run_cli("render", other, "--presentation", 1, "--target", "5.1", "-o", output, code=1)
        diagnostic = [json.loads(l) for l in call.stderr.splitlines() if l.startswith(b"{")][-1]
        self.assertEqual((diagnostic["status"], diagnostic["message"]),
                         ("unsupported", "sample entry 1 changes the elements of mix presentation 1; "
                                         "the render cannot go on"))
        self.assertFalse(output.exists())

    def initial_entry_fixture(self, layout, scenario):
        source = self.work / f"{layout}-{scenario}.mp4"
        subprocess.run([fixture, "iamf-initial-entry", source, layout, scenario], check=True)
        return source

    def test_mp4_initial_catalogues_follow_the_first_sample(self):
        raw, _ = self.render(1, "5.1.4")
        for layout in ("mp4", "fragmented"):
            source = self.initial_entry_fixture(layout, "samples")
            with self.subTest(layout=layout, command="programmes"):
                rows = self.lines(self.run_cli("programmes", source))
                self.assertEqual([(r["presentation"], r["renderable"]) for r in rows], [(1, True), (2, True)])
            with self.subTest(layout=layout, command="tracks"):
                row, = self.lines(self.run_cli("tracks", source))
                self.assertEqual((row["sample_rate"], row["codec_supported"], row["diagnostic"]), (48000, True, None))
            for selection in ((), ("--presentation", 1)):
                with self.subTest(layout=layout, command="inspect", selection=selection):
                    rows = self.lines(self.run_cli("inspect", source, *selection))
                    self.assertEqual((rows[0]["presentation"], rows[0]["presentation_selected"]), (1, bool(selection)))
                    container = next(r for r in rows if r["type"] == "container")
                    data = source.read_bytes()
                    self.assertEqual((container["sample_entries"], container["descriptor_offset"]),
                                     (2, data.index(b"\xf8\x06iamf")))
                    self.assertEqual([r["sample_entry"] for r in rows if r["type"] == "configuration"], [1])
                    units = [r for r in rows if r["type"] == "unit"]
                    self.assertEqual([(r["container"]["sample"], r["container"]["sample_entry"]) for r in units],
                                     [(i, 1) for i in range(4)])
                    self.assertTrue(all(data[r["source_byte_offset"]] >> 3 == 3 for r in units))
                with self.subTest(layout=layout, command="render", selection=selection):
                    output = self.work / f"{layout}-{bool(selection)}.wav"
                    self.run_cli("render", source, *selection, "--target", "5.1.4", "-o", output)
                    self.assertEqual(wav_payload(output), wav_payload(raw))

    def test_mp4_switches_entries_after_an_unused_first_entry(self):
        for layout in ("mp4", "fragmented"):
            with self.subTest(layout=layout):
                source = self.initial_entry_fixture(layout, "switch")
                output = self.work / f"{layout}-switch.wav"
                self.run_cli("render", source, "--target", "5.1", "-o", output)
                rows = self.rows(output)
                self.assertEqual([r["sample_entry"] for r in rows if r["type"] == "configuration"], [1, 2, 1])
                units = [r for r in rows if r["type"] == "unit"]
                self.assertEqual([(r["container"]["sample"], r["container"]["sample_entry"], r["start_sample"])
                                  for r in units],
                                 [(4 * run + i, entry, 1840 * run + 480 * i)
                                  for run, entry in enumerate((1, 2, 1)) for i in range(4)])
                self.assertTrue(all(r["container"]["consistent"] for r in units))
                right = self.planes(output, 6)[1]
                self.assertEqual(len(right), 3 * 1840)
                for run, gain in enumerate((1, 10 ** (-6 / 20), 1)):
                    for n in range(1840):
                        self.assertAlmostEqual(right[1840 * run + n], iamf_tone(2, n) * gain, delta=2e-5)

    def test_mp4_initial_diagnostics_use_file_coordinates(self):
        for layout in ("mp4", "fragmented"):
            for scenario, status in (("refused", "unsupported"), ("invalid", "invalid_data"),
                                     ("no-presentation", "invalid_data")):
                with self.subTest(layout=layout, scenario=scenario):
                    source = self.initial_entry_fixture(layout, scenario)
                    data = source.read_bytes()
                    header = b"\xf8\x06iamf"
                    if scenario == "invalid":
                        offset = data.index(b"\xf8\x06!amf")
                        catalogue = self.run_cli("programmes", source, code=1)
                        refusal = json.loads(catalogue.stderr.splitlines()[0])
                        self.assertEqual((refusal["status"], refusal["byte_offset"]), (status, offset))
                    elif scenario == "no-presentation":
                        offset = data.rindex(b"mdat") + 4
                        self.assertEqual(self.lines(self.run_cli("programmes", source)), [])
                    else:
                        offset = data.index(header, data.index(header) + len(header))
                        row, = self.lines(self.run_cli("programmes", source))
                        self.assertEqual((row["presentation"], row["renderable"]), (1, False))
                    track, = self.lines(self.run_cli("tracks", source))
                    self.assertFalse(track["codec_supported"])
                    diagnostic = track["diagnostic"]
                    self.assertEqual((diagnostic["status"], diagnostic["byte_offset"]), (status, offset))
                    call = self.run_cli("inspect", source, code=1)
                    refusal = json.loads(call.stderr.splitlines()[0])
                    self.assertEqual((refusal["status"], refusal["byte_offset"]), (status, offset))

    def test_mp4_empty_track_uses_first_table_entry(self):
        for layout in ("mp4", "fragmented"):
            with self.subTest(layout=layout):
                source = self.initial_entry_fixture(layout, "empty")
                programme, = self.lines(self.run_cli("programmes", source))
                self.assertEqual((programme["presentation"], programme["renderable"]), (9, True))
                track, = self.lines(self.run_cli("tracks", source))
                self.assertEqual((track["sample_rate"], track["codec_supported"]), (44100, True))
                report = self.work / f"{layout}-empty.jsonl"
                self.run_cli("inspect", source, "-o", report, code=1)
                output = self.work / f"{layout}-empty.wav"
                self.run_cli("render", source, "--target", "2.0", "-o", output, code=1)
                self.assertFalse(report.exists() or output.exists() or Path(f"{output}.jsonl").exists())

    def test_mp4_stream_selection(self):
        source = self.work / "leading.mp4"
        subprocess.run([fixture, "iamf-presentations", source, "leading"], check=True)
        rows = self.lines(self.run_cli("tracks", source))
        self.assertEqual([(r["stream"], r["codec"], r["default"]) for r in rows], [(0, "mp4a", False), (1, "iamf", True)])
        self.assertEqual([r["presentation"] for r in self.lines(self.run_cli("programmes", source, "--stream", 1))],
                         [1, 2])
        call = self.run_cli("programmes", source, "--stream", 0, code=2)
        self.assertIn("stream 0 is not an IAMF track; IAMF tracks: 1", call.stderr.decode())
        self.run_cli("inspect", source, "--stream", 7, code=2)
        rows = self.lines(self.run_cli("inspect", source, "--stream", 1, "--presentation", 2))
        self.assertEqual((rows[0]["format"], rows[0]["stream"]), ("iamf-mp4", 1))
        self.assertEqual(sum(r["type"] == "unit" for r in rows), 4)

    def test_mp4_iamf_and_dts_uhd_selection(self):
        if not args.dts_fixture:
            self.skipTest("DTS-UHD fixture unavailable")
        from dts_mp4_fixture import mp4 as dts_mp4, track

        def boxes(data):
            # Both plain fixtures use 32-bit box sizes.
            while data:
                size, = struct.unpack_from(">I", data)
                yield data[:size]
                data = data[size:]

        source = self.work / "mixed.mp4"
        subprocess.run([fixture, "iamf-presentations", source, "tracks"], check=True)
        subprocess.run([args.dts_fixture, self.work], check=True)
        ftyp, media, movie = boxes(source.read_bytes())
        header, _, _, *iamf = boxes(movie[8:])
        # Replace the two leading tracks with DTS-UHD, preserving the IAMF
        # offsets. Give the second DTS-UHD track a higher decoder profile.
        dts = track(self.work / "double-rate.dtsuhd")
        data, offsets = dts_mp4(dts, dts, movie_clock=48000)
        prefix, extra, movie = boxes(data)
        _, first, second = boxes(movie[8:])
        shift = len(ftyp) + len(media) - len(prefix)
        for entry, positions in zip((first, second), offsets):
            struct.pack_into(f">{len(positions)}I", entry, entry.index(b"stco") + 12, *(p + shift for p in positions))
        second[second.index(b"udts") + 4] += 1 << 2  # Six-bit DecoderProfileCode precedes FrameDurationCode.
        source.write_bytes(ftyp + media + extra + box("moov", header + first + second + b"".join(iamf)))

        rows = self.lines(self.run_cli("tracks", source))
        self.assertEqual([(r["stream"], r["codec"], r["codec_supported"], r["default"]) for r in rows],
                         [(0, "dts_uhd", True, False), (1, "dts_uhd", False, False),
                          (2, "iamf", True, True), (3, "iamf", True, False), (4, "iamf", False, False)])
        self.assertEqual([r["diagnostic"] and r["diagnostic"]["status"] for r in rows],
                         [None, "unsupported", None, None, "unsupported"])
        default = self.lines(self.run_cli("inspect", source))
        self.assertEqual((default[0]["format"], default[0]["stream"]), ("iamf-mp4", 2))
        selected = self.lines(self.run_cli("inspect", source, "--stream", 0))
        self.assertEqual((selected[0]["codec"], selected[0]["stream"], selected[-1]["frames"]), ("dts_uhd", 0, 2))
        self.run_cli("inspect", source, "--stream", 1, code=1)

    def test_mp4_tracks_lists_every_track(self):
        """tracks lists every track by its index in 'moov': the non-IAMF audio and the video track
        (with composition offsets) are not read on the IAMF path, the two IAMF tracks are, the first
        by default, and the track whose iacb version 2 is unsupported carries its diagnostic in file
        coordinates. Each listed IAMF index selects its track for programmes and render; the others
        are refused."""
        source = self.work / "tracks.mp4"
        subprocess.run([fixture, "iamf-presentations", source, "tracks"], check=True)
        rows = self.lines(self.run_cli("tracks", source))
        self.assertEqual([(r["stream"], r["track_id"], r["media_type"], r["codec"], r["codec_supported"], r["default"])
                          for r in rows],
                         [(0, 1, "audio", "mp4a", False, False), (1, 2, "video", "avc1", False, False),
                          (2, 3, "audio", "iamf", True, True), (3, 4, "audio", "iamf", True, False),
                          (4, 5, "audio", "iamf", False, False)])
        self.assertEqual([r["diagnostic"] is None for r in rows], [False, False, True, True, False])
        refused = rows[4]["diagnostic"]
        self.assertEqual((refused["format"], refused["status"]), ("iamf-mp4", "unsupported"))
        self.assertIn("configurationVersion 2", refused["message"])
        data = source.read_bytes()
        self.assertEqual(data[refused["byte_offset"] + 4:refused["byte_offset"] + 8], b"iacb")
        raw, _ = self.render(1, "2.0")
        for row in rows:
            stream = row["stream"]
            with self.subTest(stream=stream):
                if row["codec_supported"]:
                    programmes = self.lines(self.run_cli("programmes", source, "--stream", stream))
                    self.assertEqual([p["presentation"] for p in programmes], [1, 2])
                    output = self.work / f"track-{stream}.wav"
                    self.run_cli("render", source, "--stream", stream, "--presentation", 1, "--target", "2.0",
                                 "-o", output)
                    self.assertEqual(wav_payload(output), wav_payload(raw))
                    first = self.rows(output)[0]
                    self.assertEqual((first["format"], first["stream"]), ("iamf-mp4", stream))
                elif row["codec"] == "iamf":
                    call = self.run_cli("programmes", source, "--stream", stream, code=1)
                    self.assertIn(b"configurationVersion 2", call.stderr)
                else:
                    call = self.run_cli("programmes", source, "--stream", stream, code=2)
                    self.assertIn(f"stream {stream} is not an IAMF track; IAMF tracks: 2, 3", call.stderr.decode())

    def test_selection_errors(self):
        output = self.work / "refused.wav"
        missing = self.run_cli("render", self.iamf, "--presentation", 9, "--target", "5.1", "-o", output, code=1)
        diagnostic = [json.loads(l) for l in missing.stderr.splitlines() if l.startswith(b"{")][-1]
        self.assertEqual(diagnostic["status"], "not_found")
        self.assertIn("the stream has 1, 2", diagnostic["message"])
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
        self.run_cli("inspect", self.iamf, "--presentation", 9, code=1)
        for args in (("--programme", 1, "--target", "5.1"), ("--target", "5.1.2"), ("--stream", 1, "--target", "5.1"),
                     ("--target", "5.1", "--base"), ("--target", "5.1", "--native-profile", "ooa-room-v1")):
            with self.subTest(args=args):
                self.run_cli("render", self.iamf, *args, "-o", output, code=2)
        self.run_cli("decode", self.iamf, "--base", "-o", output, code=2)
        eac3 = self.work / "two.ec3"
        subprocess.run([fixture, "complete", eac3], check=True)
        self.run_cli("render", eac3, "--presentation", 1, "--target", "5.1", "-o", output, code=2)


def pcm_wave(channels, frames, chunks=b"", form=b"RIFF"):
    """16-bit PCM WAVE whose sample k of channel c is 256 * (c + 1) * (k + 1), then further chunks."""
    data = b"".join(struct.pack("<h", 256 * (c + 1) * (k + 1)) for k in range(frames) for c in range(channels))
    fmt = struct.pack("<HHIIHH", 1, channels, 48000, 48000 * 2 * channels, 2 * channels, 16)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + data
    body += chunks
    return form + struct.pack("<I", len(body)) + body


def chna_chunk(rows):
    """A CHNA chunk of (one-based track, TrackUID, channel format, pack format) rows."""
    payload = struct.pack("<HH", len(rows), len(rows))
    for track, uid, channel, pack in rows:
        payload += struct.pack("<H", track) + uid.encode() + channel.encode() + b"_00" + pack.encode() + b"\0"
    return b"chna" + struct.pack("<I", len(payload)) + payload


def wave_planes(path):
    """The float32 planes of a WAVE file the CLI wrote."""
    content = path.read_bytes()
    channels = struct.unpack_from("<H", content, content.index(b"fmt ") + 10)[0]
    data = wav_payload(path)
    values = struct.unpack("<%df" % (len(data) // 4), data)
    return [list(values[c::channels]) for c in range(channels)]


class AdmFileTests(unittest.TestCase):
    """ADM/BW64 directory, track bindings, programme inspection and rendering."""

    @classmethod
    def setUpClass(cls):
        if adm_fixture is None:
            raise unittest.SkipTest("the build has no ADM fixture writer")
        caps = json.loads(subprocess.run([cli, "capabilities"], capture_output=True, check=True).stdout)
        if not caps["features"]["adm_read"]:
            raise unittest.SkipTest("this libooa has no ADM reader")
        cls.renders = caps["features"]["scene_render"]
        cls.binaural = caps["features"]["scene_binaural"]

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        subprocess.run([adm_fixture, self.work], check=True)

    def run_cli(self, *args, code=0):
        call = subprocess.run([cli, *map(str, args)], capture_output=True)
        self.assertEqual(call.returncode, code, call.stderr.decode(errors="replace"))
        return call

    def rows(self, *args):
        return [json.loads(line) for line in self.run_cli(*args).stdout.splitlines()]

    def diagnostic(self, call):
        return [json.loads(line) for line in call.stderr.splitlines() if line.startswith(b"{")][-1]

    def require_renderer(self):
        if not self.renders:
            self.skipTest("this libooa has no scene renderer")

    def test_plain_wave_stays_with_the_container_path(self):
        plain = self.work / "plain.wav"
        plain.write_bytes(pcm_wave(2, 4))
        track, = self.rows("tracks", plain)
        self.assertEqual((track["codec"], track["codec_supported"], track["channels"]), ("pcm_s16le", False, 2))
        self.assertNotIn("format", track)
        refused = subprocess.run([cli, "programmes", plain], capture_output=True)
        self.assertNotEqual(refused.returncode, 0)
        self.assertNotIn(b"adm", refused.stderr.lower())
        # The same PCM with a CHNA chunk of common definitions is ADM, in RIFF form too.
        tagged = self.work / "chna.wav"
        tagged.write_bytes(pcm_wave(2, 4, chna_chunk([(1, "ATU_00000001", "AC_00010001", "AP_00010002"),
                                                      (2, "ATU_00000002", "AC_00010002", "AP_00010002")])))
        programme, = self.rows("programmes", tagged)
        self.assertEqual((programme["format"], programme["id"], programme["default"], programme["readable"]),
                         ("adm", None, True, True))
        self.assertEqual((programme["elements"], programme["readable_frames"]), (2, 4))
        left, right = self.rows("tracks", tagged)
        self.assertEqual([b["track_uid"] for b in left["bindings"] + right["bindings"]],
                         ["ATU_00000001", "ATU_00000002"])

    def test_programmes_are_listed_and_each_is_checked(self):
        rows = self.rows("programmes", self.work / "programmes.wav")
        self.assertEqual([(r["id"], r["name"], r["default"]) for r in rows],
                         [("APR_1002", "Bed", False), ("APR_1001", "Point", True)])
        self.assertEqual([(r["readable"], r["readable_frames"], r["declared_programme_frames"]) for r in rows],
                         [(True, 2, 2), (True, 4, 8)])
        self.assertTrue(all(isinstance(r["start"], str) and isinstance(r["end"], str) for r in rows))
        self.assertTrue(all(r["diagnostic"] is None for r in rows))

    def test_tracks_list_trackuids_and_chna_rows_of_every_programme(self):
        first, second = self.rows("tracks", self.work / "programmes.wav")
        self.assertEqual((first["track"], first["frames"], first["bits_per_sample"]), (1, 4, 16))
        bed, = first["bindings"]
        self.assertEqual((bed["programme"], bed["track_uid"], bed["chna_row"], bed["channel_id"]),
                         ("APR_1002", "ATU_00000001", 2, "AC_00011001"))
        # Two occurrences of one object share physical track 2 and its CHNA row 0.
        self.assertEqual([(b["programme"], b["track_uid"], b["chna_row"], b["object_path"])
                          for b in second["bindings"]],
                         [("APR_1001", "ATU_00000002", 0,
                           [{"id": "AO_1001", "occurrence": i, "alternative_value_set": None}]) for i in range(2)])

    def test_unreadable_default_keeps_other_programmes_and_tracks(self):
        path = self.work / "unreadable-default.wav"
        bed, point = self.rows("programmes", path)
        self.assertEqual([(r["id"], r["default"], r["readable"], r["readable_frames"]) for r in (bed, point)],
                         [("APR_1002", False, True, 2), ("APR_1001", True, False, None)])
        self.assertEqual((point["diagnostic"]["stage"], point["diagnostic"]["status_name"]),
                         ("timeline", "unsupported"))
        self.assertIsNotNone(point["diagnostic"]["xml_line"])
        first, second, unreadable = self.rows("tracks", path)
        binding, = first["bindings"]
        self.assertEqual((first["track"], binding["programme"], binding["track_uid"], binding["chna_row"]),
                         (1, "APR_1002", "ATU_00000001", 2))
        self.assertEqual((second["track"], second["bindings"]), (2, []))
        self.assertEqual((unreadable["type"], unreadable["programme"], unreadable["diagnostic"]),
                         ("programme_unreadable", "APR_1001", point["diagnostic"]))
        inspected = self.rows("inspect", path, "--programme", "APR_1002")
        self.assertEqual((inspected[0]["programme"], inspected[-1]["samples"]), ("APR_1002", 2))

    def test_catalogue_keeps_tracks_when_every_presentation_is_unreadable(self):
        for fixture_name, ids in (("unreadable-programmes.wav", ["APR_1002", "APR_1001"]),
                                  ("unreadable-root.wav", [None])):
            with self.subTest(fixture=fixture_name):
                path = self.work / fixture_name
                programmes = self.rows("programmes", path)
                self.assertEqual([(r["id"], r["default"], r["readable"]) for r in programmes],
                                 [(identifier, i == len(ids) - 1, False) for i, identifier in enumerate(ids)])
                self.assertTrue(all(r["diagnostic"]["status_name"] == "unsupported" for r in programmes))
                first, second, *unreadable = self.rows("tracks", path)
                self.assertEqual([(r["track"], r["sample_rate"], r["frames"], r["bindings"]) for r in (first, second)],
                                 [(1, 48000, 4, []), (2, 48000, 4, [])])
                self.assertEqual([(r["type"], r["programme"], r["diagnostic"]) for r in unreadable],
                                 [("programme_unreadable", r["id"], r["diagnostic"]) for r in programmes])

    def test_unreadable_default_render_leaves_no_output(self):
        self.require_renderer()
        path = self.work / "unreadable-default.wav"
        output = self.work / "unreadable-render.wav"
        refused = self.run_cli("render", path, "--target", "2.0", "-o", output, code=1)
        diagnostic = self.diagnostic(refused)
        self.assertEqual((diagnostic["operation"], diagnostic["stage"], diagnostic["status_name"]),
                         ("adm_reader_open", "timeline", "unsupported"))
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
        self.run_cli("render", path, "--programme", "APR_1002", "--target", "2.0", "-o", output)
        self.assertEqual(wave_planes(output), [[0.25, 0.125], [0.0, 0.0]])

    def test_inspect_reports_lengths_paths_and_exact_motion_times(self):
        rows = self.rows("inspect", self.work / "programmes.wav")
        source = rows[0]
        self.assertEqual((source["format"], source["profile"], source["programme"], source["programme_selected"]),
                         ("adm", "adm_direct_polar_v1", "APR_1001", False))
        self.assertEqual((source["source_frames"], source["declared_programme_frames"], source["readable_frames"]),
                         (4, 8, 4))
        self.assertEqual([r["id"] for r in rows if r["type"] == "programme" and r["selected"]], ["APR_1001"])
        bindings = [r for r in rows if r["type"] == "binding"]
        self.assertEqual([(b["physical_track"], b["pack_path"], b["content_id"]) for b in bindings],
                         [(2, ["AP_00031001"], "ACO_1001")] * 2)
        frames = [r for r in rows if r["type"] == "frame"]
        self.assertEqual(sum(f["sample_count"] for f in frames), 4)
        # The point moves between source samples 1.25 and 3.75: active over [2, 4), fractions kept.
        moving = [u for f in frames for u in f["updates"] if (u["begin_sample"], u["end_sample"]) == (2, 4)]
        self.assertEqual(len(moving), 2)
        self.assertTrue(all(u["begin_fraction"] and u["end_fraction"] for u in moving))
        self.assertEqual(rows[-1], {"type": "end", "frames": len(frames), "samples": 4, "exported_samples": 0})
        bed = self.rows("inspect", self.work / "programmes.wav", "--programme", "APR_1002")
        self.assertEqual((bed[0]["programme"], bed[0]["programme_selected"], bed[0]["readable_frames"]),
                         ("APR_1002", True, 2))
        silent = [r for r in bed if r["type"] == "binding" and r["slot"] == 1]
        self.assertEqual([(s["track_uid"], s["physical_track"], s["chna_row"]) for s in silent], [(None, None, None)])
        direct = [d for f in bed if f["type"] == "frame" for d in f["direct_speakers"]]
        self.assertEqual(direct[0]["speaker_labels"], ["private:unmapped", "M+030", "private:unmapped"])
        self.assertEqual((direct[0]["azimuth_min"], direct[0]["azimuth_max"], direct[0]["high_pass"]), (15, 45, 160))

    def test_render_keeps_speaker_identity_valid_length_and_profile(self):
        self.require_renderer()
        output = self.work / "bed.wav"
        self.run_cli("render", self.work / "height-bed.wav", "--target", "7.1.2", "-o", output)
        rows = [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()]
        segment, = [r for r in rows if r["type"] == "segment"]
        self.assertEqual([s["name"] for s in segment["speakers"]],
                         ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left",
                          "rear_right", "top_side_left", "top_side_right"])
        self.assertEqual((segment["render_profile"], segment["input_profile"], segment["channels"]),
                         ("scene", "adm_direct_polar_v1", 10))
        # Each labelled source channel plays on its own speaker, and only there.
        self.assertEqual(wave_planes(output), [[(c + 1) / 32, -(c + 1) / 32] for c in range(10)])
        self.assertEqual(rows[-1]["exported_samples"], 2)
        # On 9.1.6 the same bed keeps every speaker: U+090/U-090 are its top sides.
        wide = self.work / "bed-916.wav"
        self.run_cli("render", self.work / "height-bed.wav", "--target", "9.1.6", "-o", wide)
        segment, = [json.loads(line) for line in Path(str(wide) + ".jsonl").read_text().splitlines()
                    if json.loads(line)["type"] == "segment"]
        names = [s["name"] for s in segment["speakers"]]
        self.assertEqual(len(names), 16)
        order = ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left", "rear_right",
                 "top_side_left", "top_side_right"]
        planes = wave_planes(wide)
        for c, name in enumerate(names):
            k = order.index(name) if name in order else None
            self.assertEqual(planes[c], [(k + 1) / 32, -(k + 1) / 32] if k is not None else [0, 0], name)
        # A programme shorter than its PCM exports its declared length.
        stereo = self.work / "point.wav"
        self.run_cli("render", self.work / "programmes.wav", "--programme", "APR_1002", "--target", "2.0", "-o", stereo)
        self.assertEqual([len(p) for p in wave_planes(stereo)], [2, 2])
        left = self.work / "left.wav"
        self.run_cli("render", self.work / "common-stereo.wav", "--target", "2.0", "-o", left)
        self.assertEqual(wave_planes(left), [[0.25, 0.125, -0.25, -0.125], [-0.5, -0.25, 0.5, 0.25]])

    def test_cartesian_positions_are_reported_as_authored_and_rendered(self):
        rows = self.rows("inspect", self.work / "cartesian.wav")
        frame, = [r for r in rows if r["type"] == "frame"]
        update, = frame["updates"]
        self.assertEqual((update["kind"], update["begin_sample"], update["end_sample"]), (3, 0, 4))  # ADM_CARTESIAN
        self.assertEqual((update["first"]["position"], update["last"]["position"]), ([-1, 1, 0], [1, 1, 0]))
        self.assertEqual((update["begin_fraction"], update["end_fraction"]), (None, None))
        direct = sorted(frame["direct_speakers"], key=lambda d: d["speaker_labels"])
        self.assertEqual([(d["speaker_labels"], d["cartesian"], d["azimuth_min"]) for d in direct],
                         [([], [-1, -1, 0], None), (["M+030"], [-1, 1, 0], None)])
        self.require_renderer()
        output = self.work / "cartesian-51.wav"
        self.run_cli("render", self.work / "cartesian.wav", "--target", "5.1", "-o", output)
        segment, = [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()
                    if json.loads(line)["type"] == "segment"]
        # Corner to corner the object pans from left to right; the labelled channel
        # joins the left speaker and the rear-left corner is the left surround.
        expected = {"front_left": [.25 * (1 - n / 4) + .125 for n in range(4)],
                    "front_right": [.25 * n / 4 for n in range(4)], "surround_left": [-.125] * 4}
        for speaker, plane in zip(segment["speakers"], wave_planes(output)):
            for got, want in zip(plane, expected.get(speaker["name"], [0] * 4)):
                self.assertAlmostEqual(got, want, delta=1e-6, msg=speaker["name"])

    def test_object_sizes_are_reported_and_spread_the_source(self):
        frame, = [r for r in self.rows("inspect", self.work / "extent.wav") if r["type"] == "frame"]
        update, = frame["updates"]
        self.assertEqual((update["first"]["extent"], update["last"]["extent"]), ([0, 0, 0], [60, 20, 0.25]))
        self.require_renderer()
        output = self.work / "extent-714.wav"
        self.run_cli("render", self.work / "extent.wav", "--target", "7.1.4", "-o", output)
        planes = wave_planes(output)
        # The point plays on one speaker; the grown source on several, at no more power.
        self.assertEqual(sum(1 for p in planes if abs(p[0]) > 1e-3), 1)
        self.assertGreater(sum(1 for p in planes if abs(p[3]) > 1e-3), 3)
        for n in range(4):
            self.assertLessEqual(sum(p[n] ** 2 for p in planes), 0.0625 + 1e-6)

    def test_channel_lock_is_reported_and_moves_the_source(self):
        frame, = [r for r in self.rows("inspect", self.work / "channel-lock.wav") if r["type"] == "frame"]
        update, = frame["updates"]
        self.assertEqual(update["first"]["channel_lock"], {"max_distance": None})
        self.assertAlmostEqual(update["last"]["channel_lock"]["max_distance"], 0.1, places=6)
        self.require_renderer()
        output = self.work / "lock-51.wav"
        self.run_cli("render", self.work / "channel-lock.wav", "--target", "5.1", "-o", output)
        planes = wave_planes(output)
        # Locked, the source starts on the centre alone; released, it pans towards the left.
        self.assertEqual([p[0] for p in planes], [0, 0, 0.25, 0, 0, 0])
        self.assertGreater(planes[0][3], 0.1)

    def test_divergence_is_reported_and_splits_the_source(self):
        frame, = [r for r in self.rows("inspect", self.work / "divergence.wav") if r["type"] == "frame"]
        update, = frame["updates"]
        self.assertEqual((update["first"]["divergence"], update["last"]["divergence"]), ([1, 30], [1, 30]))
        self.require_renderer()
        output = self.work / "divergence-51.wav"
        self.run_cli("render", self.work / "divergence.wav", "--target", "5.1", "-o", output)
        self.assertEqual([round(p[0], 6) for p in wave_planes(output)], [0.176777, 0.176777, 0, 0, 0, 0])

    def test_zones_are_reported_and_exclude_loudspeakers(self):
        frame, = [r for r in self.rows("inspect", self.work / "zones.wav") if r["type"] == "frame"]
        update, = frame["updates"]
        self.assertEqual(update["last"]["zone_exclusion"], [
            {"min_elevation": -10, "max_elevation": 10, "min_azimuth": 20, "max_azimuth": 40},
            {"min_x": -1, "max_x": 1, "min_y": -1, "max_y": -0.5, "min_z": -1, "max_z": 1}])
        self.require_renderer()
        output = self.work / "zones-51.wav"
        self.run_cli("render", self.work / "zones.wav", "--target", "5.1", "-o", output)
        self.assertEqual([p[0] for p in wave_planes(output)], [0, 0, 0.25, 0, 0, 0])

    def test_screen_reference_and_edge_locks_are_reported(self):
        frame, = [r for r in self.rows("inspect", self.work / "screen.wav") if r["type"] == "frame"]
        on_screen, right = frame["updates"][:2]
        self.assertEqual(on_screen["last"]["screen_ref"], {"aspect_ratio": 1.33, "azimuth": 0, "elevation": 0,
                                                           "distance": 1, "width_azimuth": 40})
        self.assertEqual((on_screen["last"]["screen_edge_lock"], right["last"]["screen_ref"],
                          right["last"]["screen_edge_lock"]), ([None, None], None, ["right", None]))
        self.assertEqual(frame["direct_speakers"][0]["screen_edge_lock"], ["left", None])
        self.require_renderer()
        # The default reproduction screen puts the left-edge sources at +29 and the locked one at -29 degrees.
        output = self.work / "screen-51.wav"
        self.run_cli("render", self.work / "screen.wav", "--target", "5.1", "-o", output)
        left, right_channel = wave_planes(output)[:2]
        self.assertGreater(right_channel[0], 0.1)
        self.assertAlmostEqual(left[0], right_channel[0], places=6)

    def test_diffuse_programmes_render_with_decorrelation(self):
        rows = self.rows("inspect", self.work / "diffuse.wav")
        self.assertEqual((rows[0]["diffuse"], rows[0]["export_extent"]), (True, "readable_frames_then_renderer_tail"))
        update, = [r for r in rows if r["type"] == "frame"][0]["updates"]
        self.assertEqual((update["first"]["diffuse"], update["last"]["diffuse"]), (0.5, 0.5))
        self.require_renderer()
        output = self.work / "diffuse-51.wav"
        self.run_cli("render", self.work / "diffuse.wav", "--target", "5.1", "-o", output)
        planes = wave_planes(output)
        # The four readable frames' output, delayed by 255 samples, then the 511-sample tail.
        self.assertEqual(len(planes[0]), 4 + 511)
        self.assertTrue(all(v == 0 for plane in planes[1:] for v in plane))
        self.assertGreater(sum(v * v for v in planes[0]), 0.125)

    def test_binaural_output_is_two_ears_with_the_renderer_tail(self):
        output = self.work / "binaural.wav"
        if not self.binaural:
            refused = self.run_cli("render", self.work / "parents.wav", "--target", "binaural", "-o", output, code=1)
            self.assertIn(b"configure with", refused.stderr)
            self.assertFalse(output.exists())
            return
        # One object at +30 degrees; the diffuse programme adds the decorrelators' delay and tail.
        for name, delay, tail in (("parents.wav", 255, 8191 + 255), ("diffuse.wav", 510, 8191 + 511 + 255)):
            with self.subTest(name=name):
                self.run_cli("render", self.work / name, "--target", "binaural", "-o", output, "--overwrite")
                planes = wave_planes(output)
                self.assertEqual([len(p) for p in planes], [4 + tail] * 2)
                left, right = (sum(v * v for v in p) for p in planes)
                self.assertGreater(right, 0)
                self.assertGreater(left, 2 * right)
                self.assertTrue(all(abs(v) < 1e-5 for p in planes for v in p[:255]))
                rows = [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()]
                segment, = [r for r in rows if r["type"] == "segment"]
                self.assertEqual([s["name"] for s in segment["speakers"]], ["left_ear", "right_ear"])
                self.assertEqual((segment["channels"], segment["wave_mask"], segment["target"]), (2, 0, "binaural"))
                self.assertEqual(rows[0]["export_extent"], "readable_frames_then_renderer_tail")
                self.assertEqual({r["render"]["delay_samples"] for r in rows if r["type"] == "frame"}, {delay})
                end, = [r for r in rows if r["type"] == "tail"]
                self.assertEqual((end["start_sample"], end["samples"], end["delay_samples"]), (4, tail, delay))
                self.assertEqual(segment["binaural_filters"], "oar-ambient")
        # The anechoic set has shorter filters.
        self.run_cli("render", self.work / "parents.wav", "--target", "binaural", "--binaural-filters", "oar-direct",
                     "-o", output, "--overwrite")
        self.assertEqual([len(p) for p in wave_planes(output)], [4 + 255 + 255] * 2)
        rows = [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()]
        self.assertEqual([r["binaural_filters"] for r in rows if r["type"] == "segment"], ["oar-direct"])
        for args in (("--target", "binaural", "--binaural-filters", "direct"),
                     ("--target", "5.1", "--binaural-filters", "oar-direct")):
            with self.subTest(args=args):
                self.run_cli("render", self.work / "parents.wav", *args, "-o", output, "--overwrite", code=2)

    def test_complementary_choice_and_alternative_values(self):
        rows = self.rows("inspect", self.work / "selection.wav", "--complementary", "AO_1002")
        self.assertEqual(rows[0]["complementary_groups"], [{"members": ["AO_1001", "AO_1002"], "selected": "AO_1002"}])
        bindings = [r for r in rows if r["type"] == "binding"]
        self.assertEqual([(b["object_path"][0]["id"], b["object_path"][0]["alternative_value_set"]) for b in bindings],
                         [("AO_1002", None), ("AO_1003", "AVS_1003_0001")])
        call = self.run_cli("inspect", self.work / "selection.wav", "--complementary", "AO_1003", code=1)
        self.assertIn("complementary group", self.diagnostic(call)["message"])
        self.require_renderer()
        output = self.work / "selection-51.wav"
        self.run_cli("render", self.work / "selection.wav", "--target", "5.1", "-o", output)
        self.assertEqual(wave_planes(output)[2], [0.1875] * 4)

    def test_float_pcm_is_reported_and_read(self):
        source = self.rows("inspect", self.work / "float64.wav")[0]
        self.assertEqual((source["sample_format"], source["bits_per_sample"], source["valid_bits_per_sample"]),
                         ("float", 64, 64))
        narrow = self.rows("inspect", self.work / "pcm20in24.wav")[0]
        self.assertEqual((narrow["sample_format"], narrow["bits_per_sample"], narrow["valid_bits_per_sample"]),
                         ("integer", 24, 20))
        self.require_renderer()
        output = self.work / "float64-20.wav"
        self.run_cli("render", self.work / "float64.wav", "--target", "2.0", "-o", output)
        left, right = wave_planes(output)
        self.assertEqual(right[1:], [-0.75, 3.0, 1.0])  # Beyond full scale is kept.

    def test_parent_gain_and_mute_reach_the_child_once(self):
        self.require_renderer()
        output = self.work / "parents-20.wav"
        self.run_cli("render", self.work / "parents.wav", "--target", "2.0", "-o", output)
        self.assertEqual(wave_planes(output), [[0.125] * 4, [0.0] * 4])

    def test_direct_speaker_gain_ramp(self):
        rows = self.rows("inspect", self.work / "ds-gain.wav")
        direct = [d for r in rows if r["type"] == "frame" for d in r["direct_speakers"]]
        self.assertIsNone(direct[0]["gain_ramp"])
        self.assertEqual(direct[-1]["gain_ramp"], {"begin_sample": 1, "end_sample": 4, "begin_fraction": None,
                                                   "end_fraction": None, "first_gain": 1})
        self.require_renderer()
        output = self.work / "ds-gain-51.wav"
        self.run_cli("render", self.work / "ds-gain.wav", "--target", "5.1", "-o", output)
        self.assertEqual(wave_planes(output)[2], [0.25, 0.25, 0.1875, 0.125])

    def test_failures_report_the_adm_diagnostic_and_leave_no_output(self):
        output = self.work / "refused.wav"
        missing = self.run_cli("inspect", self.work / "programmes.wav", "--programme", "APR_10AA", "-o", output, code=1)
        diagnostic = self.diagnostic(missing)
        self.assertEqual((diagnostic["format"], diagnostic["stage"], diagnostic["status_name"]),
                         ("adm", "binding", "not_found"))
        broken = self.work / "broken.wav"
        content = bytearray((self.work / "programmes.wav").read_bytes())
        at = content.index(b'azimuth">30') + len(b'azimuth">')
        content[at:at + 2] = b"xx"
        broken.write_bytes(bytes(content))
        diagnostic = self.diagnostic(self.run_cli("inspect", broken, code=1))
        self.assertEqual((diagnostic["stage"], diagnostic["status_name"]), ("xml", "corrupt"))
        self.assertGreater(diagnostic["xml_line"], 1)
        self.assertIsNotNone(diagnostic["xml_column"])
        self.assertFalse(diagnostic["message"] == "")
        for command in ("programmes", "tracks"):
            catalogue_error = self.diagnostic(self.run_cli(command, broken, code=1))
            self.assertEqual({k: v for k, v in catalogue_error.items() if k != "operation"},
                             {k: v for k, v in diagnostic.items() if k != "operation"})
        if not self.renders:
            self.assertIn(b"scene renderer", self.run_cli("render", self.work / "height-bed.wav", "--target", "2.0",
                                                          "-o", output, code=1).stderr)
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
        for args in (("--stream", 0), ("--presentation", 1), ("--base",), ("--native-profile", "ooa-room-v1")):
            with self.subTest(args=args):
                self.run_cli("render", self.work / "common-stereo.wav", *args, "--target", "2.0", "-o", output, code=2)
        self.run_cli("decode", self.work / "common-stereo.wav", "--base", "-o", output, code=2)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--dts", action="store_true", help="expect DTS decoding and fixed heights in ABI 1.8+")
    parser.add_argument("--dts-uhd", action="store_true", help="expect DTS-UHD XLL objects in ABI 1.8+")
    parser.add_argument("--dts-fixture", type=Path, help="ooa_dts_host_fixture for mixed IAMF and DTS-UHD tracks")
    parser.add_argument("--iamf-aac", action="store_true")
    parser.add_argument("--adm-fixture", type=Path, help="ooa_adm_c_api_fixture, which writes the ADM test files")
    args = parser.parse_args()
    cli, fixture, adm_fixture = args.cli, args.fixture, args.adm_fixture
    unittest.main(argv=[__file__])
