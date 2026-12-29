# SPDX-License-Identifier: Apache-2.0
"""Headless file/ABI consumer tests with two edits of the same synthetic AC-3 family stream."""
import argparse
import json
import math
import os
from fractions import Fraction
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_audio import FloatWave  # noqa: E402


def native_profiles(abi_minor):
    profiles = {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3, "ooa-isf-916-approx-v1": 4}
    if abi_minor >= 93:
        profiles["ooa-isf-overlap-v1"] = 5
    profiles["ooa-polar-v1"] = 6
    return profiles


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


def mkv_audio(codec=b"A_EAC3", *, title=None, language=None, default=True, codec_delay_ns=None, channels=1, rate=48000):
    audio = ebml("e1", ebml("b5", struct.pack(">d", rate)) + ebml("9f", bytes([channels])) + ebml("6264", b"\x10"))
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
        return ebml_vint(track) + struct.pack(">hB", ms, 0) + payload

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
    return ebml_vint(track) + struct.pack(">hB", ms, flags) + header + b"".join(payload)


def mkv_headers(tracks):
    header = ebml("1a45dfa3", ebml("4282", b"matroska") + ebml("4287", bytes([4])) + ebml("4285", bytes([2])))
    info = ebml("1549a966", ebml("2ad7b1", bytes.fromhex("0f4240")) + ebml("4d80", b"OOA") + ebml("5741", b"OOA"))
    track_table = b""
    for number, track in tracks:
        value = number.to_bytes((number.bit_length() + 7) // 8, "big")
        track_table += ebml("ae", ebml("d7", value) + ebml("73c5", value) + track)
    return header, info, ebml("1654ae6b", track_table)


def mkv_document(tracks, clusters, *, unknown_size=False):
    header, info, table = mkv_headers(tracks)
    body = info + table + clusters
    return header + (bytes.fromhex("18538067ff") + body if unknown_size else ebml("18538067", body))


def matroska_tracks(tracks, blocks):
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
    return mkv_document(enumerate(tracks, start=1), ebml("1f43b675", cluster))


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


# First 5.0(side) frame encoded at 44.1 kHz / 128 kb/s, with 440 and 550 Hz
# on L/R. Replace CRC2 with one alignment byte and c_api_room.ec3's final
# 43 bytes of auxdata plus 4-byte trailer, then update frmsiz and CRC2.
ROOM_44100 = Path(__file__).with_name("fixtures") / "ffmpeg" / "room_44100.ec3"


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

    def assert_wave(self, path, channels, count, rate=48000):
        with FloatWave(path) as wave:
            self.assertEqual((wave.sample_format, wave.sample_rate, wave.channels, wave.frames),
                             ("float32", rate, channels, count))
            self.assertEqual(len(wave.read(count)), channels * count * 4)
            return wave.channel_mask or 0

    def catalog(self, path):
        return [json.loads(row) for row in self.run_cli("tracks", path).stdout.splitlines()]

    def test_capabilities_can_report_the_loaded_library(self):
        normal = json.loads(self.run_cli("capabilities").stdout)
        report = json.loads(self.run_cli("capabilities", "--library-path").stdout)
        loaded = Path(report.pop("library_path"))
        self.assertTrue(loaded.is_absolute() and loaded.is_file(), loaded)
        self.assertEqual(report, normal)

    def test_adm_capabilities(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        self.assertIs(caps["adm_transports"], caps["abi_minor"] >= 52 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_multi_transport"], caps["abi_minor"] >= 53 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_matrix"], caps["abi_minor"] >= 54 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_matrix_timing"], caps["abi_minor"] >= 55 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_matrix_chain"], caps["abi_minor"] >= 56 and caps["adm_matrix_timing"])
        self.assertIs(caps["adm_matrix_dynamic"], caps["abi_minor"] >= 57 and caps["adm_matrix_chain"])
        self.assertIs(caps["adm_object_controls"], caps["abi_minor"] >= 117 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_matrix_controls"], caps["abi_minor"] >= 58 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_matrix_fir"], caps["abi_minor"] >= 59 and caps["features"]["adm_read"])
        self.assertIs(caps["adm_allocentric"], caps["abi_minor"] >= 56 and caps["features"]["scene_render"])
        self.assertIs(caps["adm_allocentric_binaural"], caps["abi_minor"] >= 56 and caps["features"]["scene_binaural"])
        self.assertIs(caps["adm_allocentric_direct"], caps["abi_minor"] >= 57 and caps["features"]["scene_render"])
        self.assertIs(caps["adm_allocentric_direct_binaural"],
                      caps["abi_minor"] >= 57 and caps["features"]["scene_binaural"])
        self.assertIs(caps["hoa_nfc"], caps["abi_minor"] >= 54 and caps["features"]["scene_render"])
        self.assertIs(caps["hoa_nfc_binaural"], caps["abi_minor"] >= 54 and caps["features"]["scene_binaural"])

    def test_dts_capabilities(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        available = caps["abi_minor"] >= 8
        self.assertIs(caps["features"]["dts_decode"], available and args.dts)
        self.assertIs(caps["features"]["dts_fixed_heights"], available and args.dts)
        self.assertIs(caps["features"]["dts_uhd_objects"], available and args.dts_uhd)
        self.assertIs(caps["features"]["dts_uhd_sync"], caps["abi_minor"] >= 99 and args.dts_uhd)
        self.assertIs(caps["psr_5_1"], caps["abi_minor"] >= 54 and caps["features"]["scene_render"])
        self.assertIs(caps["psr_auto"], caps["abi_minor"] >= 55 and caps["features"]["scene_render"])
        self.assertIs(caps["psr_extent"], caps["abi_minor"] >= 56 and caps["features"]["scene_render"])
        seek = caps["abi_minor"] >= 10 and args.dts_uhd
        self.assertIs(caps["dts_uhd_seek"], seek and caps["features"]["scene_render"])
        self.assertIs(caps["dts_uhd_binaural_seek"], seek and caps["features"]["scene_binaural"])

    def test_mpegh_bed_matrix_capability(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        self.assertIs(caps["mpegh_fd_bed_22_2"],
                      caps["abi_minor"] >= 111 and caps["features"]["mpegh_fd_bed"])
        self.assertIs(caps["features"]["mpegh_fd_bed_downmix"],
                      caps["abi_minor"] >= 108 and caps["features"]["mpegh_fd_bed"])

    def test_ac4_slot_capabilities(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        self.assertIs(caps["features"]["ac4_ajoc_slots"],
                      caps["abi_minor"] >= 109 and caps["features"]["ac4_ajoc_adaptive_core"])
        self.assertIs(caps["features"]["ac4_direct_slots"],
                      caps["abi_minor"] >= 109 and caps["features"]["ac4_asf"])

    def test_mpegh_fdp_capability(self):
        # The JSON report and the C query agree with the OOA_MPEGH_FDP build option.
        caps = json.loads(self.run_cli("capabilities").stdout)
        self.assertIs(caps["features"]["mpegh_fd_fdp"], caps["abi_minor"] >= 105 and args.mpegh_fdp)
        if args.mpegh_fdp:
            self.assertTrue(caps["features"]["mpegh_fd"])

    def test_truehd_capabilities(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        features = caps["features"]
        available = caps["abi_minor"] >= 7
        self.assertEqual(features["truehd_decode"], available)
        self.assertEqual(caps["truehd_fourth_rates"],
                         [48000, 96000] if caps["abi_minor"] >= 110 else [48000] if available else [])
        self.assertEqual(features["truehd_render"], available and features["scene_render"])
        speaker_rates = [48000, 96000] if caps["abi_minor"] >= 111 else [48000]
        self.assertEqual(caps["truehd_speaker_rates"], speaker_rates if features["truehd_render"] else [])
        self.assertEqual(features["truehd_binaural"], available and features["scene_binaural"])
        self.assertIs(caps["truehd_binaural_head_poses"], caps["abi_minor"] >= 106 and features["truehd_binaural"])
        if features["oamd_render"]:
            self.assertEqual(features["truehd_isf"], available and features["isf"])
        self.assertEqual(caps["truehd_render_profile"], 1 if features["truehd_render"] else None)
        self.assertEqual(caps["truehd_render_profiles"],
                         native_profiles(caps["abi_minor"]) if features["truehd_render"] else {})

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

    def test_mov_box_size_can_start_with_ac3_sync(self):
        # Use a sparse leading free box. Both samples follow its end.
        size = 0x0b770000
        original = mp4(self.raw.read_bytes(), 0, 3072)
        start = int.from_bytes(original[:4], "big")
        body = bytearray(original[start:])
        position = body.index(b"stco") + 12
        for entry in (position, position + 4):
            offset, = struct.unpack_from(">I", body, entry)
            struct.pack_into(">I", body, entry, offset + size - start)
        movie = self.work / "leading-box.mov"
        with movie.open("wb") as data:
            data.write(struct.pack(">I4s", size, b"free"))
            data.seek(size)
            data.write(body)
        track, = self.catalog(movie)
        self.assertEqual((track["codec"], track["sample_rate"]), ("eac3", 48000))
        first, = self.catalogue(movie)
        self.assertEqual(first["programme"], 0)

    def test_raw_identification_and_offsets_across_word_orders(self):
        # Put a swapped syncframe first, use a misleading suffix and cross 64 KiB mid-frame.
        mono = Path(__file__).with_name("c_api_mono.ac3")
        for source, codec, kind, rate, channels, pairs in (
                (mono, "ac3", "ac3_core", 48000, 1, 1),
                (ROOM_44100, "eac3", "independent", 44100, 5, 55)):
            with self.subTest(codec=codec):
                count = pairs * 2
                frame = source.read_bytes()
                swapped = bytearray(frame)
                swapped[::2], swapped[1::2] = frame[1::2], frame[::2]
                raw = self.work / f"{codec}.mkv"
                raw.write_bytes((swapped + frame) * pairs)
                track, = self.catalog(raw)
                self.assertEqual((track["stream"], track["codec"], track["sample_rate"], track["channels"]),
                                 (0, codec, rate, channels))
                programme, = self.catalogue(raw, "--stream", 0)
                self.assertEqual((programme["programme"], programme["stream_type"], programme["sample_rate"]),
                                 (0, kind, rate))
                self.run_cli("programmes", raw, "--stream", 1, ok=False)

                rows = self.inspect(raw)
                offset = 0
                for packet in (r for r in rows if r["type"] == "packet"):
                    self.assertEqual((packet["file_position"], packet["elementary_offset"]), (offset, offset))
                    self.assertTrue(packet["source_offset_is_file"] and packet["file_position_is_payload"])
                    self.assertTrue(all(packet[k] is None for k in
                                        ("pts", "dts", "duration_ticks", "start_sample", "sample_count")))
                    offset += packet["bytes"]
                self.assertEqual(offset, count * len(frame))
                frames = [r for r in rows if r["type"] == "frame"]
                self.assertEqual([(f["source_byte"], f["start_sample"]) for f in frames],
                                 [(i * len(frame), i * 1536) for i in range(count)])
                if codec == "eac3":
                    self.assertEqual([f["inspect_joc_source"]["word_swapped"] for f in frames],
                                     [True, False] * pairs)

                normal = self.work / codec
                normal.write_bytes(frame * count)
                reference, output = normal.with_suffix(".wav"), raw.with_suffix(".mixed.wav")
                self.run_cli("decode", normal, "--base", "-o", reference)
                self.run_cli("decode", raw, "--stream", 0, "--base", "-o", output)
                pcm = memoryview(wav_payload(output))
                self.assertEqual(len(pcm), count * 1536 * channels * 4)
                self.assertTrue(any(pcm))
                self.assertEqual(pcm, memoryview(wav_payload(reference)))

    def test_raw_truncated_first_payload_reports_the_syncframe(self):
        raw = self.work / "fragment"
        for source in (Path(__file__).with_name("c_api_mono.ac3"), ROOM_44100):
            frame = source.read_bytes()
            swapped = b"".join(frame[i:i+2][::-1] for i in range(0, 6, 2))
            for data, expected in ((frame[:-1], "truncated_frame"), (frame[:5], "truncated_header"),
                                   (swapped[:5], "truncated_header"), (frame[:5] + b"\xff", "unsupported_bitstream_id")):
                with self.subTest(source=source.name, data=data[:6]):
                    raw.write_bytes(data)
                    error = self.catalogue_failure(raw)
                    self.assertEqual((error["error"], error["elementary_offset"]), (expected, 0))

    def test_programme_catalogue_stops_after_lookahead_within_a_packet(self):
        frame = Path(__file__).with_name("c_api_mono.ac3").read_bytes()
        fmt = struct.pack("<HHIIHHH", 0x2000, 1, 48000, 4000, 3840, 16, 0)
        source = self.work / "lookahead.wav"
        source.write_bytes(wave_with_fact(fmt, 3072, frame * 2 + b"broken"))
        self.assert_catalogue(self.catalogue(source), 0, [("ac3_core", 0)], time_groups=1, syncframes=1)
        self.run_cli("inspect", source, ok=False)

    def test_programme_catalogue_needs_only_the_next_primary_header(self):
        ac3 = Path(__file__).with_name("c_api_mono.ac3").read_bytes()
        eac3 = Path(__file__).with_name("c_api_room.ec3").read_bytes()
        fmt = struct.pack("<HHIIHHH", 0x2000, 1, 48000, 4000, 3840, 16, 0)
        swapped = b"".join(ac3[i:i+2][::-1] for i in range(0, 8, 2))
        for name, data, kind in (
                ("raw", ac3 + ac3[:7], "ac3_core"),
                ("swapped.wav", wave_with_fact(fmt, 3072, ac3 + swapped), "ac3_core"),
                ("split.mka", matroska([(0, eac3 + eac3[:2], 0), (32, eac3[2:6], 0)]), "independent")):
            with self.subTest(name=name):
                path = self.work / name
                path.write_bytes(data)
                self.assert_catalogue(self.catalogue(path), 0, [(kind, 0)], time_groups=1, syncframes=1)
                output = self.work / (name + "-pcm.wav")
                self.run_cli("decode", path, "--base", "-o", output, ok=False)
                self.assertFalse(output.exists())

        # Dependent and nonzero independent substreams still belong to the first AU.
        for stream in (0x40, 0x08):
            header = bytearray(eac3[:6])
            header[2] |= stream
            self.raw.write_bytes(eac3 + header)
            error = self.catalogue_failure(self.raw)
            self.assertEqual((error["error"], error["elementary_offset"]), ("truncated_frame", len(eac3)))
        self.raw.write_bytes(eac3 + eac3[:5])
        error = self.catalogue_failure(self.raw)
        self.assertEqual((error["error"], error["elementary_offset"]), ("truncated_header", len(eac3)))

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

    def test_check_selected_programme_and_strict_decode_failure(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        room = Path(__file__).with_name("c_api_room.ec3")
        if caps["abi_minor"] < 135:
            result = self.run_cli("check", room, "--target", "2.0", ok=False)
            self.assertEqual((result.returncode, result.stdout), (1, b""))
            return
        if not (caps["features"]["joc"] and caps["features"]["oamd_render"]):
            self.skipTest("native JOC rendering unavailable")
        selected = self.work / "room-id1.ec3"
        subprocess.run([fixture, "programme-scene", selected, room], check=True)
        subprocess.run([fixture, "donor", self.raw], check=True)
        base = programme_groups(self.raw.read_bytes())[0][0]
        group = base + selected.read_bytes()
        movie = self.work / "selections.mka"
        movie.write_bytes(matroska_tracks([mkv_audio(), mkv_audio()],
                                          [(1, 0, base, 0), (2, 0, group, 0), (2, 32, group, 0)]))
        args = ("check", movie, "--stream", 1, "--target", "7.1.4", "--native-profile", "ooa-room-v1")
        files = set(self.work.iterdir())
        rows = list(map(json.loads, self.run_cli(*args, "--programme", 1, "--prepare").stdout.splitlines()))
        self.assertEqual((rows[0]["stream"], rows[0]["programme"], rows[0]["render_mode"]), (1, 1, "prepare"))
        checks = [r for r in rows if r["type"] == "check"]
        self.assertEqual([(r["channels"], r["native_profile"], r["filter_tail"]) for r in checks],
                         [(12, 2, False), (12, 2, True)] * 2)
        self.assertEqual(len({r["config"] for r in checks}), 2)
        self.assertEqual(rows[-1]["yes"], 4)
        # Programme zero is decodable as a bed but carries no JOC scene.
        failed = self.run_cli(*args, ok=False)
        self.assertEqual(failed.returncode, 1)
        self.assertFalse(any(r["type"] in ("check", "end") for r in map(json.loads, failed.stdout.splitlines())))
        diagnostic, = (json.loads(line) for line in failed.stderr.splitlines() if line.startswith(b"{"))
        self.assertEqual((diagnostic["status"], diagnostic["stage"]), (-5, 3))  # missing JOC carrier
        # The next AU can lose the programme even after one successful check.
        self.raw.write_bytes(group + base)
        failed = self.run_cli("check", self.raw, "--programme", 1, "--target", "5.1", ok=False)
        self.assertEqual(failed.returncode, 1)
        self.assert_missing_programme(failed, au=1, sample=1536)
        rows = list(map(json.loads, failed.stdout.splitlines()))
        self.assertEqual((rows[-1]["type"], rows[-1]["support"]), ("check", "yes"))
        self.assertEqual(set(self.work.iterdir()), files)

    def test_check_routes_only_joc_and_never_writes_pcm(self):
        iamf = self.work / "other.iamf"
        subprocess.run([fixture, "iamf-presentations", iamf], check=True)
        output = self.work / "unused.wav"
        files = set(self.work.iterdir())
        rejected = self.run_cli("check", iamf, "--target", "5.1", ok=False)
        self.assertEqual((rejected.returncode, rejected.stdout), (1, b""))
        for options in ((), ("--target", "1.0"), ("--target", "2.0", "-o", output),
                        ("--target", "2.0", "--base")):
            self.assertEqual(self.run_cli("check", self.raw, *options, ok=False).returncode, 2)
        self.assertEqual(set(self.work.iterdir()), files)

    def test_check_binaural_process_and_speaker_plan(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if caps["abi_minor"] < 135 or not (caps["features"]["joc"] and caps["features"]["oamd_binaural"]):
            self.skipTest("native JOC binaural checks unavailable")
        args = ("check", Path(__file__).with_name("c_api_room.ec3"), "--target", "binaural")
        rows = list(map(json.loads, self.run_cli(*args).stdout.splitlines()))
        self.assertEqual([(r["channels"], r["delay_samples"]) for r in rows if r["type"] == "check"],
                         [(2, 255), (2, 255)])
        # Plan preparation accepts speaker output only, even when processing succeeds.
        refused = self.run_cli(*args, "--prepare", ok=False)
        self.assertEqual(refused.returncode, 3)
        rows = list(map(json.loads, refused.stdout.splitlines()))
        self.assertEqual([(r["status"], r["stage"]) for r in rows if r["type"] == "check"],
                         [(-4, 10), (-4, 10)])  # OOA_UNSUPPORTED at OOA_STAGE_OAMD_RENDER
        self.assertEqual(rows[-1]["no"], 2)

    def test_check_preserves_frame_specific_render_diagnostics(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if caps["abi_minor"] < 135 or not all(caps["features"][f] for f in ("oamd_render", "joc", "isf")):
            self.skipTest("native ISF checks unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        subprocess.run([fixture, "isf-scene", self.raw, room, "16"], check=True)
        self.raw.write_bytes(room.read_bytes() + self.raw.read_bytes())
        args = (self.raw, "--target", "5.1.4")
        refused = self.run_cli("check", *args, ok=False)
        self.assertEqual(refused.returncode, 3)
        rows = list(map(json.loads, refused.stdout.splitlines()))
        checks = [r for r in rows if r["type"] == "check"]
        self.assertEqual([r["support"] for r in checks], ["yes", "yes", "no", "no"])
        self.assertEqual((rows[-1]["yes"], rows[-1]["no"], rows[-1]["unknown"]), (2, 2, 0))
        actual = self.run_cli("render", *args, "-o", self.work / "refused.wav", ok=False)
        diagnostic, = (json.loads(line) for line in actual.stderr.splitlines() if line.startswith(b"{"))
        for key in ("status", "stage", "detail", "element", "slot", "native_issue"):
            self.assertEqual(checks[2][key], diagnostic[key], key)
        self.assertIsNone(checks[2]["channels"])
        accepted = self.run_cli("check", *args, "--native-profile", "ooa-isf-reference-v1")
        self.assertEqual([(r["native_profile"], r["channels"]) for r in map(json.loads, accepted.stdout.splitlines())
                          if r["type"] == "check"], [(3, 10)] * 4)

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
                track, = self.catalog(core)
                self.assertEqual(track["codec"], "eac3" if dependents else "ac3")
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
        profiles = native_profiles(caps["abi_minor"])
        self.assertEqual(caps["native_render_profiles"], profiles)
        if not caps["features"]["joc"]:
            return
        source = Path(__file__).with_name("c_api_room.ec3")
        waves = []
        for name, profile in ((None, 1), *profiles.items()):
            wav = self.work / f"{name}.wav"
            args = ("--native-profile", name) if name else ()
            self.run_cli("render", source, "--target", "5.1", *args, "-o", wav)
            self.assert_wave(wav, 6, 2688)
            frames = [r for r in self.rows(wav) if r["type"] == "frame"]
            self.assertEqual([r["render"]["native_profile"] for r in frames], [profile, profile])
            pcm = memoryview(wav_payload(wav)).cast("f")
            if name == "ooa-polar-v1":
                self.assertGreater(max(map(abs, pcm)), 0.01)
            else:
                waves.append(pcm)
        default, explicit_v2, room, *isf_profiles = waves
        self.assertEqual(default, explicit_v2)
        for wave in isf_profiles:
            self.assertEqual(wave, room)
        for ch in (4, 5):
            self.assertLess(min(room[ch::6]), -0.01)
            self.assertGreater(max(room[ch::6]), 0.01)
        self.assertLess(max(abs(a * 10 ** (-6 / 20) - b) for a, b in zip(default[4::6], room[4::6])), 1e-7)
        self.assertEqual(room[5::6], default[5::6])
        refused = self.work / "refused.wav"
        for args in (("--native-profile", "unknown"), ("--base", "--native-profile", "ooa-room-v1")):
            self.run_cli("render", source, "--target", "5.1", *args, "-o", refused, ok=False)
            self.assertFalse(refused.exists())

    def test_truehd_evolution_clock_scope(self):
        from truehd_render import timeline
        source = self.work / "timed.thd"
        source.write_bytes(timeline())
        output = self.work / "result.wav"
        for command, path, options in (
            ("render", source, ("--target", "5.1", "--evolution-clock", "auto")),
            ("render", source, ("--target", "binaural", "--evolution-clock", "pcm")),
            ("render", self.raw, ("--target", "5.1", "--evolution-clock", "pcm")),
            ("decode", source, ("--scene", "--evolution-clock", "metadata-48k")),
        ):
            with self.subTest(command=command, source=path.name, options=options):
                call = self.run_cli(command, path, *options, "-o", output, ok=False)
                self.assertEqual(call.returncode, 2, call.stderr)
                self.assertFalse(output.exists())
                self.assertFalse(output.with_suffix(".wav.jsonl").exists())

    def test_truehd_polar_output_order(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["truehd_render"]:
            self.skipTest("TrueHD rendering unavailable")
        from truehd_render import timeline
        source = self.work / "custom.thd"
        source.write_bytes(timeline())
        path = self.work / "physical.json"
        room = [{"id": i + 1, "azimuth": i * 360 / 64 - 180, "elevation": 0} for i in range(64)]

        def render(speakers, name, *args):
            path.write_text(json.dumps({"speakers": speakers}))
            output = self.work / (name + ".f32le")
            self.run_cli("truehd", "render", "--layout-file", path, *args, source, output)
            return list(struct.iter_unpack("<64f", output.read_bytes()))

        pcm = render(room, "full")
        self.assertEqual(len(pcm), 353)
        self.assertGreater(max(abs(x) for row in pcm for x in row), 0.01)
        reverse = render(room[::-1], "clip", "--start-sample", "41", "--frames", "286")
        self.assertEqual(reverse, [row[::-1] for row in pcm[41:327]])
        rejected = self.work / "rejected.f32le"
        for other in (("--target", "5.1"), ("--layout-file", path)):
            self.run_cli("truehd", "render", "--layout-file", path, *other, source, rejected, ok=False)
            self.assertFalse(rejected.exists())
        if caps["abi_minor"] < 107:
            self.run_cli("render", source, "--layout-file", path, "-o", rejected, ok=False)
            self.assertFalse(rejected.exists())
            return

        # The layout file now holds the reversed order. Compare the C ABI
        # export with the sequential C++ render, including a replay and gaps.
        from truehd_containers import access_units, audible, edit_list, mp4 as truehd_mp4
        reference = b"".join(struct.pack("<64f", *row[::-1]) for row in pcm)
        edits = edit_list((-1, 3), (300, 60), (-1, 5), (40, 60), (-1, 7))
        movie = self.work / "replay.mp4"
        movie.write_bytes(truehd_mp4((access_units(source.read_bytes()), 48000, None, 135), elst=edits))
        edited = audible(reference, [3, (300, 353), 5, (40, 100), 7], 64 * 4)
        for track, options, expected in ((source, (), reference),
                                         (movie, ("--native-profile", "ooa-polar-v1"), edited)):
            wav = track.with_suffix(".wav")
            self.run_cli("render", track, "--layout-file", path, *options, "-o", wav)
            self.assertEqual(self.assert_wave(wav, 64, len(expected) // 256), 0)
            self.assertEqual(wav_payload(wav), expected)
            origin, segment, end = self.rows(wav)
            self.assertEqual((origin["native_profile"], segment["target"], segment["wave_mask"]), (6, "custom", 0))
            self.assertEqual([s["custom_id"] for s in segment["channel_order"]], list(range(64, 0, -1)))
            self.assertEqual([s["polar"] for s in segment["channel_order"]],
                             [[s["azimuth"], 0, 1] for s in reversed(room)])
            self.assertEqual(end["exported_edit_silence"], 15 if track == movie else 0)

        before = path.read_bytes()
        self.run_cli("render", source, "--layout-file", path, "--overwrite", "-o", path, ok=False)
        self.assertEqual(path.read_bytes(), before)
        self.assertFalse(Path(str(path) + ".jsonl").exists())
        for other in (("--target", "2.0"), ("--native-profile", "ooa-room-v1"), ("--binaural-filters", "oar-direct")):
            self.run_cli("render", source, "--layout-file", path, *other, "-o", rejected, ok=False)
            self.assertFalse(rejected.exists() or Path(str(rejected) + ".jsonl").exists())

    def test_joc_polar_output_order(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["joc"] or "ooa-polar-v1" not in caps["native_render_profiles"]:
            self.skipTest("custom polar JOC rendering unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        layout = self.work / "room.json"

        def render(speakers, name, *options):
            layout.write_text(json.dumps({"speakers": speakers}))
            out = self.work / f"{name}.wav"
            self.run_cli("render", room, "--layout-file", layout, *options, "-o", out)
            self.assertEqual(self.assert_wave(out, len(speakers), 2688), 0)
            rows = self.rows(out)
            segment, = (r for r in rows if r["type"] == "segment")
            self.assertEqual((segment["target"], segment["wave_mask"], segment["channels"]),
                             ("custom", 0, len(speakers)))
            self.assertEqual([r["render"]["native_profile"] for r in rows if r["type"] == "frame"], [6, 6])
            self.assertEqual(len(segment["speakers"]), len(speakers))
            for given, actual in zip(speakers, segment["speakers"]):
                self.assertEqual(actual["custom_id"], given.get("id", 0))
                self.assertEqual(actual["name"], given.get("role", "custom").lower())
                polar = [given["azimuth"], given["elevation"], given.get("distance", 1)] if "azimuth" in given else None
                self.assertEqual(actual["polar"], polar)
            pcm = wave_planes(out)
            self.assertTrue(all(math.isfinite(x) for plane in pcm for x in plane))
            return pcm

        # The two active rows are top-back L/R. Put their directions in
        # the last two columns, beyond every named layout, then reverse.
        speakers = [{"id": 10, "azimuth": 45, "elevation": 15}, {"id": 11, "azimuth": -45, "elevation": 15}]
        speakers += [{"id": 100 + i, "azimuth": 18 * (i % 20) - 180, "elevation": (-30, 0, 55)[i // 20]}
                     for i in range(60)]
        speakers += [{"id": 4294967295, "azimuth": 135, "elevation": 30, "distance": 1.5},
                     {"id": 1, "azimuth": -135, "elevation": 30}]
        forward = render(speakers, "forward")
        reverse = render(speakers[::-1], "reverse", "--native-profile", "ooa-polar-v1")
        for plane in forward[-2:]:
            self.assertGreater(max(map(abs, plane)), 1e-3)
        self.assertNotEqual(forward[-2], forward[-1])
        for a, b in zip(forward, reversed(reverse)):
            self.assertLess(max(abs(x - y) for x, y in zip(a, b)), 1e-6)
        centre = {"id": 7, "azimuth": 0, "elevation": 0}
        mono, = render([centre], "mono")
        self.assertGreater(max(map(abs, mono)), 1e-3)
        lfe, full, lfe2 = render([{"role": "LFE"}, centre, {"role": "LFE2", "azimuth": 0, "elevation": -10}], "lfes")
        self.assertEqual(full, mono)
        self.assertFalse(any(lfe) or any(lfe2))

    def test_joc_polar_layout_errors_leave_inputs_intact(self):
        room = Path(__file__).with_name("c_api_room.ec3")
        out = self.work / "refused.wav"
        layout = self.work / "speakers.json"
        point = {"id": 1, "azimuth": 30, "elevation": 0}

        def reject(source, *args):
            result = self.run_cli("render", source, "--layout-file", layout, *args, "-o", out, ok=False)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertFalse(out.exists() or Path(str(out) + ".jsonl").exists())

        for speakers in ([], [dict(point, id=i + 1) for i in range(65)], [point, point], [{"role": "LFE2"}],
                         [dict(point, id=0)], [dict(point, id=2**32)], [dict(point, id=2.5)],
                         [dict(point, azimuth=181)], [dict(point, elevation=-91)], [dict(point, distance=0)],
                         [dict(point, role="LFE")], [point, {"role": "LFE", "azimuth": 30}]):
            with self.subTest(speakers=speakers):
                layout.write_text(json.dumps({"speakers": speakers}))
                reject(room)
        layout.write_text('{"speakers":[')
        reject(room)
        layout.write_text(json.dumps({"speakers": [point]}))
        for args in (("--target", "5.1"), ("--base",), ("--native-profile", "ooa-room-v1")):
            reject(room, *args)
        iamf = self.work / "other.iamf"
        subprocess.run([fixture, "iamf-presentations", iamf], check=True)
        reject(iamf)
        before = layout.read_bytes()
        self.run_cli("render", room, "--layout-file", layout, "--overwrite", "-o", layout, ok=False)
        self.assertEqual(layout.read_bytes(), before)
        self.assertFalse(Path(str(layout) + ".jsonl").exists())

    def test_sample_rate_flag_alone_invalidates_the_room_mantissas(self):
        # Changing only fscod shifts the bit allocation in block 1. In block 2
        # this produces an invalid three-level code (27), despite a valid CRC.
        frame = bytearray(Path(__file__).with_name("c_api_room.ec3").read_bytes())
        put_bits(frame, 32, 2, 1)
        frame[-2:] = eac3_crc(frame).to_bytes(2, "big")
        self.raw.write_bytes(frame)
        output = self.work / "bad-mantissa.wav"
        call = self.run_cli("decode", self.raw, "--base", "-o", output, ok=False)
        diagnostic, = (json.loads(row) for row in call.stderr.splitlines() if row.startswith(b"{"))
        self.assertEqual((diagnostic["status"], diagnostic["byte"], diagnostic["au"]), (-6, 0, 0))
        self.assertFalse(output.exists() or output.with_suffix(".wav.jsonl").exists())

    def test_phase_compensated_surrounds_follow_the_source_clock(self):
        caps = json.loads(self.run_cli("capabilities").stdout)
        if not caps["features"]["joc"]:
            self.skipTest("native JOC unavailable")
        room = Path(__file__).with_name("c_api_room.ec3")
        lead, content, tail = 1217, 4 * 1536, 2432
        reference = {}
        for downmix in (3, 4):
            for fscod, rate in enumerate((48000, 44100, 32000)):
                with self.subTest(downmix=downmix, rate=rate):
                    subprocess.run([fixture, "phase-scene", self.raw, room, str(downmix), str(fscod)], check=True)
                    scene = self.work / f"scene-{downmix}-{rate}.wav"
                    if rate != 48000 and caps["abi_minor"] < 116:
                        self.run_cli("decode", self.raw, "--scene", "-o", scene, ok=False)
                        self.assertFalse(scene.exists())
                        continue
                    self.run_cli("decode", self.raw, "--scene", "-o", scene)
                    self.assert_wave(scene, 2, content + tail, rate)
                    rows = self.rows(scene)
                    config, = (r for r in rows if r["type"] == "configuration")
                    self.assertEqual((config["downmix_config"], config["signal_profile"],
                                      config["delay_samples"], config["tail_samples"]),
                                     (downmix, 1 if rate == 48000 else 2, lead, tail))
                    position = 0
                    for frame in (r for r in rows if r["type"] == "frame"):
                        valid = frame["codec_valid"]
                        if valid["end"] > valid["begin"]:
                            self.assertEqual(frame["start_sample"] + valid["begin"], position)
                            position = frame["start_sample"] + valid["end"]
                    self.assertEqual(position, content)
                    pcm = memoryview(wav_payload(scene)).cast("f")[2 * lead:2 * (lead + content)]
                    for side in (0, 1):
                        self.assertGreater(max(map(abs, pcm[side::2])), 0.01)
                    self.assertGreater(max(abs(a - b) for a, b in zip(pcm[::2], pcm[1::2])), 1e-3)
                    # Both downmixes carry identical Ls/Rs. The two extra height
                    # columns have zero gain. Only the rate-specific phase response varies.
                    if downmix == 3:
                        for other in reference.values():
                            self.assertGreater(max(abs(a - b) for a, b in zip(pcm, other)), 1e-3)
                        reference[rate] = pcm
                    else:
                        self.assertEqual(pcm, reference[rate])
                    if caps["features"]["oamd_render"]:
                        render = self.work / f"render-{downmix}-{rate}.wav"
                        self.run_cli("render", self.raw, "--target", "7.1.4", "-o", render)
                        self.assert_wave(render, 12, content + tail, rate)
                        bed = memoryview(wav_payload(render)).cast("f")[12 * lead:12 * (lead + content)]
                        self.assertEqual([i for i in range(12) if any(bed[i::12])], [10, 11])
                        self.assertEqual(bed[10::12], pcm[::2])
                        self.assertEqual(bed[11::12], pcm[1::2])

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
        # The 44.1 kHz stream carries the same JOC data with its own bit allocation.
        self.raw.write_bytes(ROOM_44100.read_bytes())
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

    def test_render_fourteen_channel_rooms_by_speaker_role(self):
        base = ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left", "rear_right"]
        fronts = ["top_front_left", "top_front_right"]
        rears = ["top_rear_left", "top_rear_right"]
        self.check_bed_pairs("7.1.6", base + fronts + ["top_side_left", "top_side_right"] + rears,
                             ((5, (8, 9), (8, 9)), (6, (10, 11), (10, 11)), (7, (12, 13), (12, 13))))
        self.check_bed_pairs("9.1.4", base + ["wide_left", "wide_right"] + fronts + rears,
                             ((5, (8, 9), (10, 11)), (7, (12, 13), (12, 13)), (8, (14, 15), (8, 9))))

    def test_render_wide_and_height_bed_pairs(self):
        front = ["front_left", "front_right", "centre", "lfe"]
        surround = front + ["surround_left", "surround_right"]
        wide = front + ["side_left", "side_right", "rear_left", "rear_right", "wide_left", "wide_right"]
        top_front = ["top_front_left", "top_front_right"]
        top_side = ["top_side_left", "top_side_right"]
        top_rear = ["top_rear_left", "top_rear_right"]
        self.check_bed_pairs("5.1.2-top-front", surround + top_front, ((5, (8, 9), (6, 7)),))
        self.check_bed_pairs("5.1.6", surround + top_front + top_side + top_rear,
                             ((5, (8, 9), (6, 7)), (6, (10, 11), (8, 9)), (7, (12, 13), (10, 11))))
        self.check_bed_pairs("9.1", wide, ((8, (14, 15), (8, 9)),))
        self.check_bed_pairs("9.1.2", wide + top_side, ((8, (14, 15), (8, 9)), (6, (10, 11), (10, 11))))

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
        if caps["abi_minor"] < 92 and target in ("7.1.6", "9.1.4"):
            output = self.work / "unsupported.wav"
            self.run_cli("render", room, "--target", target, "-o", output, ok=False)
            self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
            return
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
            with self.subTest(target=target, bed_roles=bed_roles):
                data = bytearray(original)
                put_bits(data, mask_bit, 10, 1 << bit)
                data[-2:] = eac3_crc(data).to_bytes(2, "big")
                source = self.work / f"bed-{bit}-{target}.ec3"
                source.write_bytes(data)
                scene = self.work / f"bed-{bit}-{target}-scene.wav"
                self.run_cli("decode", source, "--scene", "-o", scene)
                elements = [e for r in self.rows(scene) if r["type"] == "frame" for e in r["elements"]]
                self.assertEqual({(e["bed_role"], e["joc_row"]) for e in elements},
                                 {(bed_roles[0], 0), (bed_roles[1], 1)})
                rows = memoryview(wav_payload(scene)).cast("f")
                signals = (rows[0::2], rows[1::2])

                wav = self.work / f"bed-{bit}-{target}.wav"
                self.run_cli("render", source, "--target", target, "-o", wav)
                # Preserve target order even when WAVE has no matching channel mask.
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
                    # A direct send must match its own row at unit gain.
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
        # target's ISF matrix in the native room profiles. The polar
        # projector starts on the 7.1.4 reference for all target geometries.
        profiles = native_profiles(caps["abi_minor"])
        outputs = []
        for name, profile in profiles.items():
            if name == "ooa-polar-v1":
                continue
            wav = self.work / f"neutral-{name}.wav"
            self.run_cli("render", neutral, "--target", "5.1.4", "--native-profile", name, "-o", wav)
            self.assert_wave(wav, 10, 2688)
            self.assertEqual([r["render"]["native_profile"] for r in self.rows(wav) if r["type"] == "frame"],
                             [profile, profile])
            outputs.append(wav_payload(wav))
        for output in outputs[1:]:
            self.assertEqual(output, outputs[0])
        neutral_pcm = memoryview(outputs[2]).cast("f")

        # One full-band destination receives the signed sum of the 7.1.4
        # matrix columns, including the movement of a non-neutral M ring.
        one = self.work / "single.json"
        one.write_text('{"speakers":[{"id":7,"azimuth":0,"elevation":0}]}')
        for source in (neutral, back):
            raw = self.work / f"{source.stem}-714.wav"
            polar = self.work / f"{source.stem}-polar.wav"
            self.run_cli("render", source, "--target", "7.1.4", "--native-profile", "ooa-isf-reference-v1",
                         "-o", raw)
            self.run_cli("render", source, "--layout-file", one, "-o", polar)
            planes = wave_planes(raw)
            result, = wave_planes(polar)
            self.assertEqual(len(result), len(planes[0]))
            self.assertGreater(max(map(abs, result)), 0.001)
            self.assertLess(max(abs(sum(row) - x) for row, x in zip(zip(*planes), result)), 2e-6)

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
        # top sides silent under ID 4.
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
        if caps["abi_minor"] >= 93:
            # Only M1/M2 carry audio. Adding top sides must leave the layer below unchanged.
            expanded = {}
            for layout, count in (("7.1.6", 14), ("9.1.4", 14), ("9.1.6", 16)):
                out = self.work / f"overlap-{layout}.wav"
                self.run_cli("render", neutral, "--target", layout, "--native-profile", "ooa-isf-overlap-v1",
                             "-o", out)
                self.assert_wave(out, count, 2688)
                records = self.rows(out)
                self.assertEqual([r["render"]["native_profile"] for r in records if r["type"] == "frame"], [5, 5])
                speakers = next(r["speakers"] for r in records if r["type"] == "segment")
                pcm = memoryview(wav_payload(out)).cast("f")
                expanded[layout] = {s["name"]: list(pcm[ch::count]) for ch, s in enumerate(speakers)}
            for role, samples in planes[seven].items():
                self.assertEqual(expanded["7.1.6"][role], samples)
            for role in ("wide_left", "wide_right"):
                self.assertGreater(max(map(abs, expanded["9.1.4"][role])), .001)
            for role, samples in expanded["9.1.4"].items():
                self.assertEqual(expanded["9.1.6"][role], samples)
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

    def test_matroska_open_clusters_and_native_track_clock(self):
        # 11 us is one sample at 48 kHz and zero on the declared 44.1 kHz clock.
        track = mkv_audio(codec_delay_ns=11_000).replace(
            ebml("b5", struct.pack(">d", 48000)), ebml("b5", struct.pack(">d", 44100)))
        tracks = [(7, mkv_audio(codec_delay_ns=10_000_000)), (300, track)]
        raw = self.raw.read_bytes()
        half = len(raw) // 2
        clusters = b""
        for ms, frame, padding in ((0, raw[:half], 11_000), (32, raw[half:], -11_000)):
            clusters += bytes.fromhex("1f43b675ff") + ebml("e7", bytes([ms]))
            clusters += ebml("a3", mkv_block(7, 0, frame))
            # A short signed field precedes its Block. Skip apparent fields in Void.
            group = ebml("75a2", struct.pack(">h", padding)) + ebml("a1", mkv_block(300, 0, frame))
            clusters += ebml("a0", group + ebml("ec", ebml("75a2", b"\x00")))
        container = self.work / "open.mka"
        container.write_bytes(mkv_document(tracks, clusters, unknown_size=True))
        wav, reference = self.work / "open.wav", self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        self.run_cli("decode", container, "--stream", 1, "--base", "-o", wav)
        source = wav_payload(reference)
        self.assertEqual(wav_payload(wav), source[4:1535*4] + source[1537*4:])
        packets = [r for r in self.rows(wav) if r["type"] == "packet"]
        self.assertEqual([(p["skip_samples"], p["discard_padding"]) for p in packets], [(1, 1), (1, 0)])

    def test_matroska_seekhead_locates_tracks_after_open_cluster(self):
        raw = self.raw.read_bytes()
        header, info, table = mkv_headers([(1, mkv_audio(codec_delay_ns=2_000_000))])
        cluster = bytes.fromhex("1f43b675ff") + ebml("e7", b"\x00") + ebml("a3", mkv_block(1, 0, raw))

        def seek_head(start):
            entries = b""
            for element in (info, cluster, table):
                entries += ebml("4dbb", ebml("53ab", element[:4]) + ebml("53ac", struct.pack(">I", start)))
                start += len(element)
            return ebml("114d9b74", entries)

        # Each SeekPosition is relative to the Segment payload. Tracks terminates
        # the open Cluster. A root Void can precede an ordinary Segment.
        body = seek_head(len(seek_head(0))) + info + cluster + table
        reference = self.work / "raw.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        for name, prefix in (("late", body), ("void", info + table + cluster)):
            with self.subTest(directory=name):
                path = self.work / f"{name}.mka"
                root = ebml("ec", b"pad") if name == "void" else b""
                path.write_bytes(header + root + bytes.fromhex("18538067ff") + prefix)
                wav = path.with_suffix(".wav")
                self.run_cli("decode", path, "--base", "-o", wav)
                self.assertEqual(wav_payload(wav), wav_payload(reference)[96*4:])

    def test_matroska_rejects_damaged_clocks_even_with_complete_audio(self):
        raw = self.raw.read_bytes()
        header, info, table = mkv_headers([(1, mkv_audio()), (2, mkv_audio(b"A_PCM/INT/LIT"))])
        other = ebml("a1", mkv_block(2, 0, bytes(24)))
        damaged = ebml("1f43b675", ebml("e7", b"\x00") + ebml("a0", other + ebml("9b", bytes(9))))
        clean = ebml("1f43b675", ebml("e7", b"\x20") + ebml("a3", mkv_block(1, 0, raw)))
        for kind, prefix in (
            ("TimestampScale", ebml("1549a966", ebml("2ad7b1", bytes(9))) + table),
            ("Duration", ebml("1549a966", ebml("4489", bytes(7))) + table),
            ("BlockDuration", info + table + damaged),
        ):
            with self.subTest(kind=kind):
                path = self.work / "damaged-clocks.mka"
                path.write_bytes(header + ebml("18538067", prefix + clean))
                wav = path.with_suffix(".wav")
                self.run_cli("decode", path, "--base", "-o", wav, ok=False)
                self.assertFalse(wav.exists())

    def test_matroska_rejects_ambiguous_timing_and_skipped_blocks(self):
        raw = self.raw.read_bytes()
        frame = raw[:len(raw) // 2]
        simple = ebml("a3", mkv_block(1, 0, frame))
        block = ebml("a1", mkv_block(1, 32, frame))
        pad = ebml("75a2", struct.pack(">i", 1_000_000))
        delay = ebml("56aa", struct.pack(">I", 1_000_000))
        # A damaged middle Block followed by a valid Cluster lets a permissive
        # demuxer resynchronise and return two apparently valid packets.
        damaged = mkv_block(1, 32, (frame, frame), "fixed")
        damaged = ebml("a3", damaged[:4] + b"\x02" + damaged[5:])
        tail = ebml("1f43b675", ebml("e7", b"\x60") + simple)
        for kind, extra, middle in (
            ("duplicate delay", delay * 2, b""),
            ("delay out of range", ebml("56aa", (1 << 63).to_bytes(8, "big")), b""),
            ("duplicate padding", b"", ebml("a0", pad + block + pad)),
            ("duplicate block", b"", ebml("a0", block + pad + block)),
            ("malformed lace", b"", damaged),
            ("oversized timestamp", b"", ebml("e7", bytes(9))),
        ):
            with self.subTest(kind=kind):
                container = self.work / "invalid.mka"
                cluster = ebml("1f43b675", ebml("e7", b"\x00") + simple + middle)
                container.write_bytes(mkv_document([(1, mkv_audio() + extra)], cluster + tail))
                wav = container.with_suffix(".wav")
                self.run_cli("decode", container, "--base", "-o", wav, ok=False)
                self.assertFalse(wav.exists())
                self.assertFalse(wav.with_suffix(".wav.jsonl").exists())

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
        self.assertEqual(rows[0]["duration"], {"ticks": 6144, "num": 1, "den": 48000})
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

    def test_pcm_track_reports_riff_byte_order_and_container_width(self):
        for signature, order, endian in ((b"RIFF", "<", "le"), (b"RIFX", ">", "be")):
            for tag, bits, codec in ((1, 20, "pcm_s24"), (3, 32, "pcm_f32")):
                with self.subTest(signature=signature, bits=bits):
                    align = (bits + 7) // 8
                    fmt = struct.pack(order + "HHIIHH", tag, 1, 48000, 48000 * align, align, bits)
                    body = b"WAVEfmt " + struct.pack(order + "I", len(fmt)) + fmt
                    body += b"data" + struct.pack(order + "I", 2 * align) + bytes(2 * align)
                    path = self.work / "pcm.wav"
                    path.write_bytes(signature + struct.pack(order + "I", len(body)) + body)
                    track, = self.catalog(path)
                    self.assertEqual((track["codec"], track["sample_rate"]), (codec + endian, 48000))

    def test_wave_64bit_extent_and_track_clock(self):
        frame = Path(__file__).with_name("c_api_room.ec3").read_bytes()
        payload = frame * 15
        self.raw.write_bytes(payload)
        reference = self.work / "reference.wav"
        self.run_cli("decode", self.raw, "--base", "-o", reference)
        fmt = struct.pack("<HHIIHHHHI", 0xfffe, 5, 48000, 13500, 2, 16, 22, 16, 0)
        fmt += bytes.fromhex("af87fba7022dfb42a4d405cd93843bdd")
        sentinel = 0xffffffff
        tail = b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"fact" + struct.pack("<II", 4, sentinel)
        tail += b"data" + struct.pack("<I", sentinel) + payload + b"JUNK\x03\0\0\0abc\0"
        ds64 = b"ds64" + struct.pack("<IQQQI", 28, 40 + len(tail), len(payload), 15 * 1536, 0)
        path = self.work / "wrapped"
        for form in (b"RF64", b"BW64"):
            with self.subTest(form=form):
                path.write_bytes(form + struct.pack("<I", sentinel) + b"WAVE" + ds64 + tail + frame)
                track, = self.catalog(path)
                self.assertEqual((track["codec"], track["sample_rate"], track["channels"]), ("eac3", 48000, 5))
                output = self.work / "decoded.wav"
                self.run_cli("decode", path, "--base", "-o", output, "--overwrite")
                self.assertEqual(wav_payload(output), wav_payload(reference))
                rows = self.rows(output)
                self.assertEqual(rows[0]["duration"], {"ticks": 15 * 1536, "num": 1, "den": 48000})
                packets = [r for r in rows if r["type"] == "packet"]
                self.assertEqual(sum(p["bytes"] for p in packets), len(payload))
                self.assertEqual(sum(p["sample_count"] for p in packets), 15 * 1536)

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
            track, = self.catalog(path)
            self.assertEqual((track["codec"], track["channels"], track["codec_supported"]),
                             ("pcm_f32le", channels, False))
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
                         ["1.0", "10.2.9.3", "2.0", "3.1.2", "5.1", "5.1.2", "5.1.4", "7.1", "7.1.2",
                          "7.1.4", "7.1.5.4", "9.1.6", "binaural", "system-e", "system-f", "system-g"])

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

    def test_oar_target_order_and_trim(self):
        # Presentation 2 has a single object at -30 degrees. In system F
        # centre comes first, and in system H the front pair follows M+135.
        for name, count, slot in (("1.0", 1, 0), ("3.1.2", 6, 1), ("5.1.2", 8, 1), ("7.1.2", 10, 1),
                                  ("7.1.5.4", 17, 1), ("10.2.9.3", 24, 7), ("system-e", 11, 1),
                                  ("system-f", 12, 2), ("system-g", 14, 1)):
            with self.subTest(target=name):
                output, rows = self.render(2, name)
                channels = next(r for r in rows if r["type"] == "segment")["speakers"]
                self.assertEqual(channels[slot]["label"], "M+000" if name == "1.0" else "M-030")
                if name == "7.1.5.4":
                    self.assertEqual([c["custom_id"] for c in channels[-2:]], [0x4274424c, 0x42744252])
                planes = self.planes(output, count)
                self.assertEqual(len(planes[slot]), 4 * 480 - 80)
                for i, plane in enumerate(planes):
                    if i == slot:
                        self.assertLess(max(abs(x - iamf_tone(0, n)) for n, x in enumerate(plane)), 2e-5)
                    else:
                        self.assertLess(max(map(abs, plane)), 2e-5)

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
        presentation, = self.lines(self.run_cli("programmes", source))
        self.assertTrue(presentation["renderable"])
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
        # Indices are the native OAR destinations of coded impulses.
        # Bottom-4 binds its two bottom rear speakers by custom identity.
        for code, streams, target, count, outputs in (
            (1, 1, "5.1.4", 10, (4, 5)),           # Stereo-S
            (9, 1, "9.1.6", 16, (0, 1)),           # Stereo-F at +/-60
            (12, 3, "9.1.6", 16, (10, 11, 14, 15, 12, 13)),  # Top-6
            (17, 2, "7.1.4", 12, (0, 1, 6, 7)),    # Bottom-4
        ):
            source = self.work / f"expanded-{code}.iamf"
            subprocess.run([fixture, "iamf-expanded", source, str(code), str(streams), str(streams)], check=True)
            presentation, = self.lines(self.run_cli("programmes", source))
            self.assertTrue(presentation["renderable"])
            track, = self.lines(self.run_cli("tracks", source))
            self.assertTrue(track["codec_supported"])
            rows = self.lines(self.run_cli("inspect", source))
            element, = [r for r in rows if r["type"] == "audio_element"]
            self.assertEqual((element["loudspeaker_layout"], element["expanded_loudspeaker_layout"]), (15, code))
            units = [u for u in rows if u["type"] == "unit"]
            self.assertEqual(len(units), 2)
            for unit in units:
                self.assertEqual(unit["binding"], "bound")
                self.assertEqual(unit["elements"][0]["signal_ids"], [(1 << 40) | (20 << 8) | k for k in range(len(outputs))])
            output = self.work / f"expanded-{code}.wav"
            self.run_cli("render", source, "--target", target, "-o", output)
            planes = self.planes(output, count)
            self.assertEqual(len(planes[0]), 2 * 480)
            impulses = {(o, 3 + 7 * c): (-1) ** c * (4096 + 1024 * c) for c, o in enumerate(outputs)}
            for c, plane in enumerate(planes):
                for i, sample in enumerate(plane):
                    u, n = divmod(i, 480)
                    expected = impulses.get((c, n - u), 0)
                    self.assertAlmostEqual(sample, expected * gain / 32768, delta=1e-6)

        reserved = self.work / "reserved.iamf"
        subprocess.run([fixture, "iamf-expanded", reserved, "20", "1", "1"], check=True)
        presentation, = self.lines(self.run_cli("programmes", reserved))
        self.assertFalse(presentation["renderable"])
        track, = self.lines(self.run_cli("tracks", reserved))
        self.assertFalse(track["codec_supported"])
        self.assertEqual((track["diagnostic"]["stage"], track["diagnostic"]["element_id"]), ("element", 20))
        self.assertEqual(track["diagnostic"]["message"], presentation["reason"])
        refused = self.work / "reserved.wav"
        call = self.run_cli("render", reserved, "--target", "7.1.4", "-o", refused, code=1)
        diagnostic = [json.loads(l) for l in call.stderr.splitlines() if l.startswith(b"{")][-1]
        self.assertEqual((diagnostic["operation"], diagnostic["stage"], diagnostic["element_id"]),
                         ("render", "element", 20))
        self.assertEqual(diagnostic["message"], presentation["reason"])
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

    def test_raw_sequences_keep_the_mix_across_trim_and_layout_changes(self):
        middle = self.work / "middle.iamf"
        subprocess.run([fixture, "iamf-movie", middle, "raw", "48000", "surround"], check=True)
        a, b = self.iamf.read_bytes(), middle.read_bytes()
        source, output = self.work / "chain.iamf", self.work / "chain.wav"
        source.write_bytes(a + b + a)
        self.assertEqual(self.lines(self.run_cli("programmes", source)), self.lines(self.run_cli("programmes", self.iamf)))
        for presentation in (1, 2):
            # The middle sequence lists ID 2 first. Its 64-sample units
            # trim eight samples at either end of the sequence.
            choice = () if presentation == 1 else ("--presentation", 2)
            inspect = self.lines(self.run_cli("inspect", source, *choice))
            for target in ("5.1", "binaural"):
                with self.subTest(presentation=presentation, target=target):
                    opts = ("--presentation", presentation, "--target", target, "-o", output, "--overwrite")
                    self.run_cli("render", self.iamf, *opts)
                    x = wav_payload(output)
                    self.run_cli("render", middle, *opts)
                    y = wav_payload(output)
                    self.run_cli("render", source, *choice, "--target", target, "-o", output, "--overwrite")
                    expected = x + y + x if target == "5.1" else self.overlap_binaural((1840, x), (240, y), (1840, x))
                    self.assertEqual(wav_payload(output), expected)
                    rendered = self.rows(output)
                    for rows in (inspect, rendered):
                        self.assertEqual([r["descriptor_offset"] for r in rows if r["type"] == "sequence"],
                                         [0, len(a), len(a + b)])
                        self.assertEqual([r["presentation"] for r in rows if r["type"] == "presentation"],
                                         [1, 2, 2, 1, 1, 2])
                        self.assertEqual([r["presentation"] for r in rows if r["type"] == "configuration"],
                                         [presentation] * 3)
                        changes = [r["type"] for r in rows if r["type"] in ("sequence", "configuration", "unit")]
                        self.assertEqual(changes, (["sequence", "configuration"] + ["unit"] * 4) * 3)
                        units = [r for r in rows if r["type"] == "unit"]
                        self.assertEqual([r["unit"] for r in units], list(range(4)) * 3)
                        self.assertEqual([r["start_sample"] for r in units],
                                         [0, 480, 960, 1440, 1840, 1904, 1968, 2032, 2088, 2568, 3048, 3528])
                        self.assertEqual(rows[-1]["units"], 12)
                        self.assertEqual([r["source_byte_offset"] for r in units[8:]],
                                         [len(a + b) + r["source_byte_offset"] for r in units[:4]])
                        if presentation == 1:
                            position = units[8]["elements"][0]["position"]["subblocks"][0]
                            self.assertEqual((position["begin_sample"], position["values"][0][0][0]), (2088, 30))
                    written = [r["written"] for r in rendered if r["type"] == "unit"]
                    self.assertEqual(written[4], [{"source_sample": 1848, "output_sample": 1840, "samples": 56}])
                    self.assertEqual(written[8][0]["output_sample"], 2080)

    def test_raw_sequence_selects_the_target_layer_after_a_stereo_bed(self):
        bed, layers = self.work / "bed.iamf", self.work / "layers.iamf"
        subprocess.run([fixture, "iamf-rate", bed, "48000"], check=True)
        subprocess.run([fixture, "iamf-scalable", layers], check=True)
        source, output = self.work / "layers-chain.iamf", self.work / "layers.wav"
        source.write_bytes(bed.read_bytes() + layers.read_bytes() + bed.read_bytes())
        # Substream 0 carries the authored stereo pair before the output gain
        # used when reconstructing higher layers. Headphone mode 0 uses it too.
        base = b"".join(obu[-480 * 6:] for obu in self.raw_obus(layers.read_bytes()) if obu[0] >> 3 == 6)
        for target, layout, channels in (("2.0", 1, 2), ("binaural", 1, 2), ("3.1.2", 8, 6),
                                         ("5.1.2", 3, 8), ("7.1.4", 7, 12)):
            with self.subTest(target=target):
                self.run_cli("render", source, "--target", target, "--presentation", 100, "-o", output, "--overwrite")
                rows = self.rows(output)
                self.assertEqual([r["layer_layouts"] for r in rows if r["type"] == "audio_element"],
                                 [[1], [1, 8, 3, 7], [1]])
                self.assertEqual([r["elements"][0]["loudspeaker_layout"] for r in rows if r["type"] == "configuration"],
                                 [1, layout, 1])
                planes = self.planes(output, channels)
                for c, samples in enumerate(planes):
                    self.assertEqual(len(samples), 5760)
                    self.assertEqual(samples[:1440], samples[4320:])
                    if layout == 1:
                        expected = tuple(int.from_bytes(base[i:i + 3], "little", signed=True) / 2**23
                                         for i in range(c * 3, len(base), 6))
                        self.assertEqual(samples[1440:4320], expected)
                    if layout == 7:
                        # The upper layer reconstructs all 12 original signals
                        # from the transmitted 24-bit channel groups.
                        freq = 50 if c == 3 else 220 + 97 * c
                        error = max(abs(x - .2 * math.sin(2 * math.pi * freq * n / 48000 + .3 * c))
                                    for n, x in enumerate(samples[1440:4320]))
                        self.assertLess(error, 1e-6)

    @staticmethod
    def raw_obus(data):
        # Split authored fixtures by OBU lengths for reassembly.
        i = 0
        while i < len(data):
            start, size = i, 0
            i += 1
            while True:
                size |= (data[i] & 127) << (7 * (i - start - 1))
                i += 1
                if data[i - 1] < 128:
                    break
            i += size
            yield data[start:i]

    def test_raw_sequence_boundary_straddles_reads_and_ignores_copies_and_payloads(self):
        obus = list(self.raw_obus(self.iamf.read_bytes()))
        # An impulse on the very first object sample distinguishes a new
        # sequence from continued panning at the old sequence's last angle.
        index = next(i for i, obu in enumerate(obus) if obu[0] >> 3 == 6)
        signal = bytearray(obus[index])
        struct.pack_into("<h", signal, len(signal) - 480 * 2, 12345)
        obus[index] = bytes(signal)
        original = b"".join(obus)
        self.iamf.write_bytes(original)
        starts = [i for i, obu in enumerate(obus) if obu[0] >> 3 == 4]
        copy = b"".join(bytes([obu[0] | 4]) + obu[1:] for obu in obus[:starts[0]])
        first = b"".join(obus[:starts[2]]) + copy + b"".join(obus[starts[2]:])
        # A reserved OBU carries an entire false sequence. Only one byte
        # of the genuine extended header fits in the first 1 MiB read.
        payload = original.ljust((1 << 20) - 1 - len(first) - 4, b"\0")
        first += bytes([25 << 3]) + self.leb128(len(payload)) + payload
        header = self.leb128(200) + bytes(200) + obus[0][2:]
        second = bytes([0xf9]) + self.leb128(len(header)) + header
        second += b"".join(obu for obu in obus[1:] if obu[0] >> 3 != 4)
        source, output = self.work / "extended.iamf", self.work / "extended.wav"
        source.write_bytes(first + second)
        raw, rows = self.render(1, "5.1")
        self.run_cli("render", source, "--target", "5.1", "-o", output)
        self.assertEqual(wav_payload(output), wav_payload(raw) * 2)
        chain = self.rows(output)
        self.assertEqual([r["descriptor_offset"] for r in chain if r["type"] == "sequence"], [0, (1 << 20) - 1])
        offsets = [r["source_byte_offset"] for r in rows if r["type"] == "unit"]
        shift = len(first) + len(header) + 1 + len(self.leb128(len(header))) - len(obus[0])
        self.assertEqual([r["source_byte_offset"] for r in chain if r["type"] == "unit"],
                         offsets[:2] + [x + len(copy) for x in offsets[2:]] +
                         [x + shift - 2 * i for i, x in enumerate(offsets)])

    def test_raw_sequence_failures_keep_file_coordinates_and_retract_output(self):
        a = self.iamf.read_bytes()
        obus = list(self.raw_obus(a))
        source, output = self.work / "bad.iamf", self.work / "bad.wav"
        selected = self.work / "rate.iamf"

        def bed(rate):
            subprocess.run([fixture, "iamf-rate", selected, str(rate)], check=True)
            return selected.read_bytes()

        rate48 = bed(48000)
        last = next(i for i in reversed(range(len(obus))) if obus[i][0] >> 3 == 4)
        bad_config = obus[0] + bytes([obus[1][0] | 4]) + a[len(obus[0]) + 1:]
        for status, data, offset in (
            ("invalid_data", a + obus[0][:3], len(a)),
            ("invalid_data", a + b"\xf8\x06!amf\x04\x04" + a[8:], len(a)),
            ("invalid_data", a + bad_config, len(a) + len(obus[0])),
            ("invalid_data", a + b"".join(obus[:-1]) + a, len(a) + len(b"".join(obus[:last]))),
            ("invalid_data", a + obus[last] + a, len(a)),
            ("not_found", a + rate48, len(a)),
            ("unsupported", rate48 + bed(44100), len(rate48)),
        ):
            source.write_bytes(data)
            for command, options in (("inspect", ()), ("render", ("--target", "5.1"))):
                with self.subTest(status=status, offset=offset, size=len(data), command=command):
                    call = self.run_cli(command, source, *options, "-o", output, code=1)
                    d = json.loads(call.stderr.splitlines()[0])
                    self.assertEqual((d["status"], d["byte_offset"]), (status, offset))
                    self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def test_raw_sequence_requires_one_delimiter_per_selected_unit_when_present(self):
        original = self.iamf.read_bytes()
        obus = list(self.raw_obus(original))
        markers = [i for i, obu in enumerate(obus) if obu[0] >> 3 == 4]
        source, output = self.work / "units.iamf", self.work / "units.wav"
        second = markers[1]
        boundary = len(b"".join(obus[:second]))
        implicit = [obu for obu in obus if obu[0] >> 3 != 4]
        tail = len(b"".join(implicit[:-3]))
        # The first two edits preserve the total delimiter count. The
        # others leave a parameter or unselected audio in an implicit TU.
        for parts, offset in (
            (obus[:second] + obus[second + 1:] + [obus[second]], boundary),
            (obus[:second] + [obus[second + 1], obus[second]] + obus[second + 2:], boundary),
            (implicit[:-2], tail),
            (implicit[:-2] + implicit[-1:], tail),
        ):
            source.write_bytes(original + b"".join(parts) + original)
            for command, opts in (("inspect", ()), ("render", ("--target", "5.1"))):
                with self.subTest(command=command, offset=offset, count=len(parts)):
                    call = self.run_cli(command, source, "--presentation", 2, *opts, "-o", output, code=1)
                    d = json.loads(call.stderr.splitlines()[0])
                    self.assertEqual((d["status"], d["byte_offset"]), ("invalid_data", len(original) + offset))
                    self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

        # ID 2 needs the object alone. The last bed frame is either
        # absent or carries a different end trim. ID 1 requires both.
        expected = wav_payload(self.render(2, "5.1")[0]) * 2
        for parts in (obus, implicit):
            for bed in (b"", obus[second - 1]):
                source.write_bytes(b"".join(parts[:-1]) + bed + original)
                self.run_cli("render", source, "--presentation", 2, "--target", "5.1", "-o", output, "--overwrite")
                self.assertEqual(wav_payload(output), expected)
                call = self.run_cli("inspect", source, "--presentation", 1, code=1)
                self.assertEqual(json.loads(call.stderr.splitlines()[0])["status"], "invalid_data")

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

    def test_mp4_samples_must_deliver_one_complete_temporal_unit(self):
        source, output = self.work / "sample.mp4", self.work / "sample.wav"
        for case in ("split", "double", "unselected", "delimiter"):
            subprocess.run([fixture, "iamf-presentations", source, case], check=True)
            for command, options in (("inspect", ()), ("render", ()), ("render", ("--timeline", "movie"))):
                with self.subTest(case=case, command=command, options=options):
                    args = () if command == "inspect" else ("--target", "5.1", "-o", output, *options)
                    result = self.run_cli(command, source, "--presentation", 2, *args, code=1)
                    error = next(json.loads(l) for l in result.stderr.splitlines() if l.startswith(b"{"))
                    self.assertEqual((error["stage"], error["status"]), ("obu", "invalid_data"))
                    self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

        # A reserved OBU can precede the first unit or trail its audio.
        # In either position the next unit begins in the second sample.
        reference, _ = self.render(2, "5.1")
        for case, prefix in (("reserved", 5), ("reserved-tail", 0)):
            subprocess.run([fixture, "iamf-presentations", source, case], check=True)
            self.run_cli("render", source, "--target", "5.1", "--presentation", 2, "-o", output, "--overwrite")
            self.assertEqual(wav_payload(output), wav_payload(reference))
            data = source.read_bytes()
            offsets = struct.unpack_from(">4I", data, data.index(b"stco") + 12)
            units = [r for r in self.rows(output) if r["type"] == "unit"]
            self.assertEqual([r["source_byte_offset"] for r in units], [offsets[0] + prefix, *offsets[1:]])

    def test_movie_edits_follow_media_samples_across_entries(self):
        source, output = self.work / "replay.mp4", self.work / "movie.wav"
        pcm = [struct.pack("<ff", n / 32768, -n / 32768) for n in range(1, 513)]
        media = pcm[:248] + pcm[256:504]  # End trim reduces media time, start trim stays in it.
        valid = b"".join(media[8:248] + media[256:496])
        for layout in ("mp4", "fragmented"):
            for clock in (48000, 90000, 44100):
                # Repeated and overlapping intervals, a backward jump, empty
                # edits on three distinct movie clocks.
                edits = [(17, -1), (65, 306), (42, -1), (40, 121), (50, 100), (40, 121), (28, 410), (11, -1)]
                subprocess.run([fixture, "iamf-movie", source, layout, str(clock), "ok",
                                *(str(v) for pair in edits for v in pair)], check=True)
                opts = ("--target", "binaural", "--presentation", 27, "-o", output, "--overwrite")
                self.run_cli("render", source, *opts)
                self.assertEqual(wav_payload(output), valid)
                self.run_cli("render", source, *opts, "--timeline", "movie")
                rows = self.rows(output)
                self.assertEqual(rows[0]["export_extent"], "movie_edits")
                expected = bytearray()
                destinations = {}
                total = previous = 0
                for duration, at in edits:
                    total += duration
                    now = math.ceil(Fraction(total * 48000, clock))
                    count = now - previous
                    if at < 0:
                        expected.extend(bytes(count * 8))
                    else:
                        first = math.ceil(Fraction(at * 48000, clock))
                        destinations.update((previous + i, first + i) for i in range(count))
                        expected.extend(b"".join(media[first:first + count]))
                    previous = now
                self.assertEqual(wav_payload(output), expected)
                placed = {cut["output_sample"] + n: cut["source_sample"] + n
                          for row in rows if row["type"] == "unit"
                          for cut in row["written"] for n in range(cut["samples"])}
                self.assertEqual(placed, destinations)
                self.assertEqual(rows[-2]["silence_samples"], previous - len(destinations))
                self.assertEqual(rows[-1]["exported_samples"], previous)
                self.assertEqual(rows[-1]["container"]["timeline_mismatches"], 0)

    def test_movie_extent_includes_only_scheduled_binaural_audio(self):
        source, dest = self.work / "objects.mp4", self.work / "cut.wav"
        for layout in ("mp4", "fragmented"):
            subprocess.run([fixture, "iamf-presentations", source, layout], check=True)
            opts = ("--target", "binaural", "--presentation", 2, "-o", dest, "--overwrite")
            self.run_cli("render", source, *opts)
            full = wav_payload(dest)
            tail = struct.iter_unpack("<f", full[1840 * 8:])
            self.assertGreater(max(abs(x) for x, in tail), 1e-4)
            self.run_cli("render", source, *opts, "--timeline", "movie")
            self.assertEqual(wav_payload(dest), full[:1840 * 8])
            # The same previously filtered samples play both times, even
            # when their source history lies outside the movie interval.
            subprocess.run([fixture, "iamf-movie", source, layout, "48000", "objects",
                            "440", "1400", "88", "13", "440", "1400"], check=True)
            self.run_cli("render", source, *opts, "--timeline", "movie")
            final = full[1400 * 8:1840 * 8]
            self.assertEqual(wav_payload(dest), final + full[13 * 8:101 * 8] + final)

    def test_movie_uses_initial_fragment_time_and_open_edit(self):
        source, dest = self.work / "offset.mp4", self.work / "cut.wav"
        # tfdt=317 at 90 kHz. The edit starts 15 ticks later, after exactly
        # eight priming samples. An open edit runs through the end trim.
        subprocess.run([fixture, "iamf-movie", source, "fragmented", "90000", "offset", "0", "332"], check=True)
        self.run_cli("render", source, "--target", "binaural", "--timeline", "movie", "-o", dest)
        expected = b"".join(struct.pack("<ff", n / 32768, -n / 32768) for n in range(9, 249))
        self.assertEqual(wav_payload(dest), expected)
        self.assertTrue(self.rows(dest)[-1]["container"]["edit_consistent"])

    def test_single_edit_covers_one_continuous_valid_interval(self):
        source = self.work / "one-cut.mp4"
        default = self.work / "valid.wav"
        for layout, clock, scenario, length, first, matches, playable in (
            # The length equals the valid sample count, but the interval
            # includes the second sequence's pre-skip and omits the end.
            ("mp4", 48000, "switch", 3920, 0, False, False),
            ("mp4", 48000, "ok", 480, 8, False, False),
            ("mp4", 48000, "offset", 240, 8, True, True),
            ("mp4", 48000, "offset", 239, 9, False, True),
            ("mp4", 48000, "offset", 0, 8, False, False),
            # tfdt=317. The 44.1 kHz endpoints project to [8, 248) at 48 kHz.
            ("fragmented", 48000, "offset", 240, 8, False, False),
            ("fragmented", 48000, "offset", 240, 325, True, True),
            ("fragmented", 90000, "offset", 0, 332, True, True),
            ("fragmented", 44100, "offset", 220, 324, True, True),
        ):
            with self.subTest(layout=layout, clock=clock, scenario=scenario, edit=(length, first)):
                movie = self.work / f"movie-{layout}-{clock}-{scenario}-{length}-{first}.wav"
                subprocess.run([fixture, "iamf-movie", source, layout, str(clock), scenario,
                                str(length), str(first)], check=True)
                inspected = self.lines(self.run_cli("inspect", source))[-1]["container"]
                self.run_cli("render", source, "--target", "binaural", "-o", default, "--overwrite")
                self.assertEqual(self.rows(default)[-1]["container"], inspected)
                self.assertIs(inspected["edit_consistent"], matches)
                if layout == "fragmented":
                    self.assertEqual(inspected["timeline_mismatches"], 4)
                self.run_cli("render", source, "--target", "binaural", "--timeline", "movie", "-o", movie,
                             code=0 if playable else 1)
                if playable:
                    self.assertIs(self.rows(movie)[-1]["container"]["edit_consistent"], matches)
                    self.assertEqual(wav_payload(movie), wav_payload(default)[0 if matches else 8:])
                else:
                    self.assertFalse(movie.exists() or Path(str(movie) + ".jsonl").exists())

    def test_single_edit_cannot_cover_audio_beyond_a_fragment_gap(self):
        source, output = self.work / "gap.mp4", self.work / "gap.wav"
        # The edit covers the first 480 samples and a 480-sample gap.
        subprocess.run([fixture, "iamf-movie", source, "fragmented", "48000", "gap", "960", "0"], check=True)
        summary = self.lines(self.run_cli("inspect", source))[-1]["container"]
        self.assertIs(summary["edit_consistent"], False)
        self.run_cli("render", source, "--target", "2.0", "-o", output)
        self.assertEqual(self.rows(output)[-1]["container"], summary)
        self.assertEqual(len(wav_payload(output)), 960 * 8)
        self.run_cli("render", source, "--target", "2.0", "--timeline", "movie", "-o", self.work / "movie.wav", code=1)

    def test_absolute_fragment_time_cannot_wrap_to_a_relative_pcm_position(self):
        source, output = self.work / "long.mp4", self.work / "long.wav"
        subprocess.run([fixture, "iamf-movie", source, "fragmented", "48000", "offset"], check=True)
        data = bytearray(source.read_bytes())
        for origin in (1 << 57, 1 << 63):
            struct.pack_into(">Q", data, data.index(b"tfdt") + 8, origin)
            source.write_bytes(data)
            inspected = self.lines(self.run_cli("inspect", source))
            self.assertEqual(inspected[-1]["container"]["timeline_mismatches"], 4)
            self.run_cli("render", source, "--target", "binaural", "--timeline", "movie",
                         "-o", output, "--overwrite")
            self.assertEqual(self.rows(output)[-1]["container"]["timeline_mismatches"], 0)
            self.assertEqual(len(wav_payload(output)), 240 * 8)

    def test_movie_rejects_priming_outside_media_and_clock_drift(self):
        source, output = self.work / "bad.mp4", self.work / "bad.wav"
        opts = ("--target", "binaural", "--timeline", "movie", "-o", output)
        self.run_cli("render", self.iamf, *opts, code=2)
        for case, edits in (("ok", [64, 0]), ("ok", [12, 246]), ("ok", [22, 490]), ("drift", [100, 8]),
                            ("zero-movie-clock", [100, 8])):
            subprocess.run([fixture, "iamf-movie", source, "mp4", "48000", case, *map(str, edits)], check=True)
            if case == "zero-movie-clock":
                data = bytearray(source.read_bytes())
                struct.pack_into(">I", data, data.index(b"mvhd") + 16, 0)
                source.write_bytes(data)
            self.run_cli("render", source, *opts, code=1)
            self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def test_sample_entries_continue_the_render(self):
        """A track whose samples change to a second sample entry, the same elements with the bed at -6 dB,
        reads as two IA sequences on one clock: inspect reports a configuration for each entry and each
        unit's entry and decode time, and the render goes on into one file, where the bed of the second
        run is 6 dB lower. With just the bed in the second entry the object stops at the switch."""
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
        self.run_cli("render", other, "--presentation", 1, "--target", "5.1", "-o", output)
        first, _ = self.render(1, "5.1")
        self.assertEqual(wav_payload(output)[:1840 * 24], wav_payload(first))
        bed = self.planes(output, 6)
        self.assertEqual(len(bed[0]), 1840 + 1440)
        for c, plane in enumerate(bed):
            for n, sample in enumerate(plane[1840:]):
                self.assertAlmostEqual(sample, iamf_tone(3 + c, n) if c < 2 else 0, delta=1e-6)

    def test_movie_switches_input_layout_and_frame_size_by_presentation_id(self):
        source, output = self.work / "switch.mp4", self.work / "switch.wav"
        for presentation in (1, 2):
            raw, _ = self.render(presentation, "5.1")
            # Presentation 1 is first only in the opening sample entry.
            select = () if presentation == 1 else ("--presentation", 2)
            gain = 1 if presentation == 1 else 10 ** (-6 / 20)
            for layout, origin in (("mp4", 0), ("fragmented", 317)):
                with self.subTest(presentation=presentation, layout=layout):
                    subprocess.run([fixture, "iamf-movie", source, layout, "48000", "switch",
                                    "1840", str(origin), "2080", str(origin + 1848)], check=True)
                    self.run_cli("render", source, *select, "--target", "5.1", "--timeline", "movie",
                                 "-o", output, "--overwrite")
                    data = wav_payload(output)
                    self.assertEqual(len(data), (1840 + 240 + 1840) * 24)
                    self.assertEqual(data[:1840 * 24], wav_payload(raw))
                    self.assertEqual(data[2080 * 24:], wav_payload(raw))
                    # The middle entry codes L R | Ls Rs | C | LFE, with
                    # eight samples trimmed from the beginning and end.
                    planes = self.planes(output, 6)
                    for c, signal in enumerate((3, 4, 7, 8, 5, 6)):
                        for n, sample in enumerate(planes[c][1840:2080]):
                            self.assertAlmostEqual(sample, iamf_tone(signal, n + 8) * gain, delta=1e-6)
                    rows = self.rows(output)
                    changes = [(r["sample_entry"], r["presentation"]) for r in rows if r["type"] == "configuration"]
                    self.assertEqual(changes, [(0, presentation), (1, presentation), (0, presentation)])
                    current = None
                    for r in rows:
                        if r["type"] == "configuration":
                            current = r["sample_entry"]
                        if r["type"] == "unit":
                            self.assertEqual(r["container"]["sample_entry"], current)
                            self.assertEqual(r["container"]["decode_time"], origin + r["start_sample"])
                    self.assertEqual(rows[-1]["container"]["timeline_mismatches"], 0)

    @staticmethod
    def overlap_binaural(*runs):
        # Place independent stereo renders at cumulative valid lengths,
        # retaining the response past the last valid input of each one.
        samples, at = [], 0
        for valid, pcm in runs:
            samples.extend([0.] * max(0, at + len(pcm) // 4 - len(samples)))
            for i, (value,) in enumerate(struct.iter_unpack("<f", pcm), at):
                samples[i] += value
            at += 2 * valid
        return struct.pack(f"<{len(samples)}f", *samples)

    def test_binaural_tail_starts_at_the_trimmed_boundary(self):
        source, output = self.work / "two.mp4", self.work / "two.wav"
        # Unchanged object, then a different entry containing only unfiltered
        # stereo. The earlier tail can outlast the whole second entry.
        raw = {p: wav_payload(self.render(p, "binaural")[0]) for p in (1, 2)}
        for variant, presentation in (("entries", 2), ("entries-bed", 1), ("entries-bed-priming", 1)):
            subprocess.run([fixture, "iamf-presentations", source, variant], check=True)
            a = raw[presentation]
            b = a if presentation == 2 else b"".join(struct.pack("<ff", iamf_tone(3, n), iamf_tone(4, n))
                                                     for n in range(1440))
            duration = 1840 if presentation == 2 else 1440
            expected = self.overlap_binaural((1840, a), (duration, b))
            opts = ("--presentation", presentation, "--target", "binaural", "-o", output, "--overwrite")
            self.run_cli("render", source, *opts)
            self.assertEqual(wav_payload(output), expected)
            self.assertEqual(self.rows(output)[-2]["exported_tail_samples"], len(expected) // 8 - 1840 - duration)
            self.run_cli("render", source, *opts, "--timeline", "movie")
            self.assertEqual(wav_payload(output), expected[:(1840 + duration) * 8])
            self.assertEqual(self.rows(output)[-2]["exported_tail_samples"], 0)

    def test_movie_replays_the_same_binaural_history_across_layout_changes(self):
        source, output = self.work / "replay.mp4", self.work / "play.wav"
        middle = self.work / "surround.iamf"
        subprocess.run([fixture, "iamf-movie", middle, "raw", "48000", "surround"], check=True)
        # tfdt = 317. Jump back, skip codec priming, repeat an interval
        # spanning the second switch and play to the trimmed end.
        edits = [(300, 2000), (17, -1), (80, 1760), (90, 1848), (300, 2000), (0, 3898)]
        subprocess.run([fixture, "iamf-movie", source, "fragmented", "48000", "switch",
                        *(str(v) for size, at in edits for v in (size, at + 317 if at >= 0 else -1))], check=True)
        for filters, tail in (("oar-direct", 255), ("oar-ambient", 8191)):
            opts = ("--presentation", 2, "--target", "binaural", "--binaural-filters", filters,
                    "-o", output, "--overwrite")
            self.run_cli("render", self.iamf, *opts)
            a = wav_payload(output)
            self.run_cli("render", middle, *opts)
            b = wav_payload(output)
            full = self.overlap_binaural((1840, a), (240, b), (1840, a))
            self.run_cli("render", source, *opts)
            self.assertEqual(wav_payload(output), full)
            self.run_cli("render", source, *opts, "--timeline", "movie")
            # Media coordinates include eight pre-skip samples at 1840.
            expected = bytearray()
            for size, at in edits:
                if at < 0:
                    expected.extend(bytes(size * 8))
                else:
                    first = at - (8 if at >= 1848 else 0)
                    expected.extend(full[first * 8:(first + (size or 3928 - at)) * 8])
            self.assertEqual(wav_payload(output), expected)
            rows = self.rows(output)
            self.assertEqual([(r["tail_samples"], r["position_update_samples"])
                              for r in rows if r["type"] == "configuration"], [(tail, 480), (0, 64), (tail, 480)])
            self.assertEqual(sum(r["render"]["overlap_samples"] for r in rows if r["type"] == "unit"),
                             min(tail, 240 + 1840))
            self.assertEqual(rows[-1]["exported_samples"], len(expected) // 8)

    def test_fully_trimmed_entry_gain_cannot_change_an_earlier_response(self):
        source, output = self.work / "end.mp4", self.work / "end.wav"
        for scenario in ("impulse", "empty-end"):
            subprocess.run([fixture, "iamf-movie", source, "mp4", "48000", scenario, "64", "0"], check=True)
            self.run_cli("render", source, "--target", "binaural", "-o", output, "--overwrite")
            if scenario == "impulse":
                reference = wav_payload(output)
                self.assertGreater(max(abs(v) for v, in struct.iter_unpack("<f", reference[64 * 8:])), 1e-3)
            else:
                self.assertEqual(wav_payload(output), reference)
                self.assertTrue(self.rows(output)[-1]["container"]["edit_consistent"])

    def test_movie_skips_a_zero_duration_entry_inside_one_edit(self):
        source, output = self.work / "middle.mp4", self.work / "middle.wav"
        subprocess.run([fixture, "iamf-movie", source, "mp4", "48000", "empty-middle", "128", "0"], check=True)
        self.run_cli("render", source, "--target", "5.1", "--timeline", "movie", "-o", output)
        rows = self.rows(output)
        self.assertEqual([r["written"] for r in rows if r["type"] == "unit"], [
            [{"source_sample": 0, "output_sample": 0, "samples": 64}], [],
            [{"source_sample": 64, "output_sample": 64, "samples": 64}]])
        pcm = wav_payload(output)
        self.assertEqual(len(pcm), 128 * 24)
        self.assertEqual(pcm[:64 * 24], pcm[64 * 24:])

    def test_entry_without_selected_presentation_or_output_rate_stops_publication(self):
        source, output = self.work / "bad.mp4", self.work / "bad.wav"
        for status in ("not_found", "unsupported"):
            if status == "not_found":
                subprocess.run([fixture, "iamf-presentations", source, "entries-bed-priming"], check=True)
            else:
                subprocess.run([fixture, "iamf-movie", source, "mp4", "48000", "rate-change",
                                "1840", "0", "2080", "1848"], check=True)
            for timeline in ((), ("--timeline", "movie")):
                call = self.run_cli("render", source, "--presentation", 2, "--target", "5.1", *timeline,
                                    "-o", output, code=1)
                d = next(json.loads(line) for line in call.stderr.splitlines() if line.startswith(b"{"))
                self.assertEqual(d["status"], status)
                if status == "not_found":
                    self.assertEqual(d["byte_offset"], source.read_bytes().rindex(b"\xf8\x06iamf"))
                self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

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
        self.run_cli("render", Path(__file__).with_name("c_api_room.ec3"), "--target", "system-f",
                     "-o", output, code=2)
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
        for args in (("--programme", 1, "--target", "5.1"), ("--target", "5.1.6"), ("--target", "9.1.2"),
                     ("--stream", 1, "--target", "5.1"),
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
        cls.sxml = caps.get("adm_sxml", False)
        cls.gzip = caps.get("adm_xml_gzip", False)
        cls.transports = caps["adm_transports"]
        cls.multi_transport = caps["adm_multi_transport"]
        cls.hoa = caps["abi_minor"] >= 53
        cls.matrix = caps["adm_matrix"]
        cls.matrix_timing = caps["adm_matrix_timing"]
        cls.matrix_chain = caps["adm_matrix_chain"]
        cls.matrix_dynamic = caps["adm_matrix_dynamic"]
        cls.object_controls = caps["adm_object_controls"]
        cls.matrix_controls = caps["adm_matrix_controls"]
        cls.matrix_fir = caps["adm_matrix_fir"]
        cls.allocentric = caps["adm_allocentric"]
        cls.allocentric_direct = caps["adm_allocentric_direct"]
        cls.cartesian_bounds = caps["abi_minor"] >= 57
        cls.nfc = caps["abi_minor"] >= 54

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

    def test_serial_catalogue_preserves_readable_alternative(self):
        if not self.sxml:
            self.skipTest("requires SXML file input")
        from fixtures.adm_sxml import wave

        def unsupported_frequency(xml):
            return xml.replace(b'<audioBlockFormat audioBlockFormatID="AB_00031001_00000001"',
                               b'<frequency typeDefinition="lowPass">150</frequency>'
                               b'<audioBlockFormat audioBlockFormatID="AB_00031001_00000001"')

        path = self.work / "divided.wav"
        path.write_bytes(wave(divided=True, edit_xml=unsupported_frequency))
        fixed, moving = self.rows("programmes", path)
        self.assertEqual((fixed["id"], fixed["readable_frames"]), ("APR_1002", 144))
        self.assertEqual((moving["id"], moving["default"], moving["readable"]), ("APR_1001", True, False))
        left, right, failed = self.rows("tracks", path)
        self.assertEqual((left["bindings"][0]["programme"], right["bindings"], failed["programme"]),
                         ("APR_1002", [], "APR_1001"))
        self.assertEqual(self.rows("inspect", path, "--programme", "APR_1002")[-1]["samples"], 144)

    @staticmethod
    def interactive_objects(xml):
        return xml.replace(b'audioObjectName="Moving">', b'''audioObjectName="Moving" interact="1">
          <audioObjectInteraction onOffInteract="1" gainInteract="1" positionInteract="1">
            <gainInteractionRange bound="min">0.25</gainInteractionRange>
            <gainInteractionRange bound="max">0.75</gainInteractionRange>
            <positionInteractionRange coordinate="azimuth" bound="min">-30</positionInteractionRange>
            <positionInteractionRange coordinate="azimuth" bound="max">30</positionInteractionRange>
          </audioObjectInteraction>''').replace(
            b'audioObjectName="Fixed">', b'audioObjectName="Fixed" interact="1">'
            b'<audioObjectInteraction onOffInteract="0" gainInteract="1"/>')

    def test_adm_control_syntax_and_reader_negotiation(self):
        source = self.work / "common-stereo.wav"
        for item in ("gain=1", ":gain=1", "AO_1001:=1", "AO_1001:volume=2", "AO_1001:mute=2",
                     "AO_1001:gain=-1", "AO_1001:gain=", "AO_1001:gain=nan", "AO_1001:X=0.25dB"):
            self.run_cli("inspect", source, "--adm-control", item, code=2)
        options = ("--adm-control", "AO_1001:gain=0.5")
        for extra in (options, ("--dts-uhd",), ("--stream", 0), ("--presentation", 0)):
            self.run_cli("inspect", source, *options, *extra, code=2)
        plain = self.work / "plain.wav"
        plain.write_bytes(pcm_wave(2, 4))
        self.run_cli("inspect", plain, *options, code=2)
        self.run_cli("tracks", source, *options, code=2)
        if not self.object_controls:
            output = self.work / "unsupported.wav"
            for args in (("inspect", source), ("render", source, "--target", "2.0", "-o", output)):
                refused = self.run_cli(*args, *options, code=1)
                self.assertIn(b"ABI 1.117", refused.stderr)
            self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def test_adm_controls_follow_programme_and_object_permissions(self):
        if not self.object_controls:
            self.skipTest("requires ADM object controls")
        from fixtures.adm_sxml import wave
        source = self.work / "objects.wav"
        source.write_bytes(wave(carrier="axml", edit_xml=self.interactive_objects))
        rows = self.rows("inspect", source, "--adm-control", "AO_1001:gain=1",
                         "--adm-control", "AO_1001:azimuth=-50")
        binding, = [r for r in rows if r["type"] == "binding"]
        path, = binding["object_path"]
        self.assertEqual((path["id"], binding["physical_track"]), ("AO_1001", 2))
        self.assertEqual(path["parameters"], {
            "gain": dict(value=.75, minimum=.25, maximum=.75), "mute": dict(value=0, minimum=0, maximum=1),
            "azimuth": dict(value=-30, minimum=-30, maximum=30)})
        start = next(r for r in rows if r["type"] == "frame")["updates"][0]["first"]
        self.assertEqual((start["position"], start["gain"]), ([0, 0, 1], .75))
        for unavailable in ("AO_1001:distance=0.2", "AO_1002:gain=0.125", "AO_9999:mute=1"):
            failure = self.diagnostic(self.run_cli("inspect", source, "--adm-control", unavailable, code=1))
            self.assertEqual((failure["stage"], failure["status_name"]), ("binding", "invalid_argument"))
        rows = self.rows("inspect", source, "--programme", "APR_1002", "--adm-control", "AO_1002:gain=0.125")
        fixed, = [r for r in rows if r["type"] == "binding"]
        self.assertEqual(fixed["object_path"][0]["parameters"], {"gain": dict(value=.125, minimum=0, maximum=None)})

    def test_adm_control_offsets_use_the_object_coordinate_system(self):
        if not self.object_controls:
            self.skipTest("requires ADM object controls")
        from xml.etree import ElementTree as ET
        from fixtures.adm_sxml import wave

        def enable_position(xml):
            root = ET.fromstring(xml)
            obj = root.find("audioObject[@audioObjectID='AO_1002']")
            obj.set("interact", "1")
            ET.SubElement(obj, "audioObjectInteraction", onOffInteract="0", positionInteract="1")
            if cartesian:
                for block in root.findall("audioChannelFormat[@audioChannelFormatID='AC_00031002']/audioBlockFormat"):
                    for position in block.findall("position"):
                        block.remove(position)
                    ET.SubElement(block, "cartesian").text = "1"
                    for axis in "XYZ":
                        ET.SubElement(block, "position", coordinate=axis).text = "0"
            return ET.tostring(root)

        source = self.work / "offsets.wav"
        for cartesian, offsets, expected in (
            (False, dict(azimuth=-15, elevation=30, distance=-.25), [15, 30, .75]),
            (True, dict(X=.125, Y=-.25, Z=.5), [.125, -.25, .5]),
        ):
            source.write_bytes(wave(carrier="axml", edit_xml=enable_position))
            args = [s for k, v in offsets.items() for s in ("--adm-control", f"AO_1002:{k}={v}")]
            rows = self.rows("inspect", source, "--programme", "APR_1002", *args)
            binding, = [r for r in rows if r["type"] == "binding"]
            parameters = binding["object_path"][0]["parameters"]
            for axis, offset in offsets.items():
                self.assertEqual(parameters[axis], dict(value=offset, minimum=None, maximum=None))
            self.assertEqual(next(r for r in rows if r["type"] == "frame")["updates"][0]["first"]["position"], expected)

    def test_adm_control_render_applies_gain_and_mute_to_the_selected_track(self):
        if not self.object_controls:
            self.skipTest("requires ADM object controls")
        self.require_renderer()
        from fixtures.adm_sxml import sample, wave
        source = self.work / "objects.wav"
        source.write_bytes(wave(carrier="axml", edit_xml=self.interactive_objects))
        for n, gain, mute in ((1, .5, False), (2, .125, False), (1, .5, True)):
            output = self.work / f"object-{n}-{mute}.wav"
            args = ["--adm-control", f"AO_100{n}:gain={gain}"]
            if mute:
                args += ["--adm-control", "AO_1001:mute=1"]
            self.run_cli("render", source, "--programme", f"APR_100{n}", *args, "--target", "5.1", "-o", output)
            # Programme 1 follows PCM track 2 across L, R, C. Programme 2 holds track 1 at L.
            expected = [[0.] * 144 for _ in range(6)]
            if not mute:
                for i in range(144):
                    expected[i // 48 if n == 1 else 0][i] = sample(3 - n, i) * gain
            self.assertEqual(wave_planes(output), expected)
            rows = [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()]
            binding, = [r for r in rows if r["type"] == "binding"]
            self.assertEqual(binding["object_path"][0]["parameters"]["gain"]["value"], gain)

    def test_serial_adm_reports_control_changes_on_the_active_snapshot(self):
        if not (self.object_controls and self.sxml):
            self.skipTest("requires serial ADM object controls")
        from fixtures.adm_sxml import wave
        path = self.work / "controls.wav"
        options = ("--adm-control", "AO_1001:gain=0.5")
        for enabled_at_end, expected in ((False, [.5, .5, 1]), (True, [1, 1, .5])):
            def change(xml):
                last = b"FF_00000003" in xml
                return self.interactive_objects(xml) if last == enabled_at_end else xml

            path.write_bytes(wave(edit_xml=change))
            rows = self.rows("inspect", path, *options)
            frames = [r for r in rows if r["type"] == "frame"]
            self.assertEqual([r["updates"][0]["last"]["gain"] for r in frames], expected)
            changed, = [r for r in frames if "object_bindings" in r]
            self.assertEqual((changed["start_sample"], changed["serial_document"]), (96, 3))
            obj = changed["object_bindings"][0]["object_path"][0]
            if enabled_at_end:
                self.assertEqual(obj["parameters"]["gain"]["value"], .5)
            else:
                self.assertNotIn("parameters", obj)

        # The gain becomes available, but no snapshot permits a distance offset.
        output = self.work / "denied.jsonl"
        refused = self.run_cli("inspect", path, *options, "--adm-control", "AO_1001:distance=0.2", "-o", output, code=1)
        failure = self.diagnostic(refused)
        self.assertEqual((failure["stage"], failure["status_name"]), ("binding", "invalid_argument"))
        self.assertFalse(output.exists())

    def test_serial_file_matches_static_adm_render(self):
        if not self.sxml:
            self.skipTest("requires SXML file input")
        from fixtures.adm_sxml import wave

        reference = {}
        for carrier in ("axml", "bxml", "sxml"):
            path = self.work / (carrier + ".wav")
            compressed = self.gzip and carrier != "axml"
            path.write_bytes(wave(carrier=carrier, compressed=compressed))
            rows = self.rows("inspect", path)
            self.assertEqual((rows[0]["xml_carrier"], rows[0]["xml_compressed"], rows[0]["serial_documents"]),
                             (carrier, compressed, 3 if carrier == "sxml" else 0))
            self.assertEqual(rows[-1]["samples"], 144)
            if not self.renders:
                continue
            for target in (("5.1", "binaural") if self.binaural else ("5.1",)):
                output = self.work / f"{carrier}-{target}.wav"
                self.run_cli("render", path, "--target", target, "-o", output)
                planes = wave_planes(output)
                self.assertGreaterEqual(len(planes[0]), 144)
                self.assertTrue(any(any(plane) for plane in planes))
                self.assertEqual(planes, reference.setdefault(target, planes))

    def test_adm_xml_selects_catalogue_bindings_and_motion(self):
        if not self.sxml:
            self.skipTest("requires SXML file input")
        from fixtures.adm_sxml import sample, wave

        path, output = self.work / "dual.wav", self.work / "selected.wav"
        for static in ("axml", "bxml"):
            # Only the serial catalogue binds track 1 to APR_1003. Track 2
            # uses the same UID but a different trajectory in each carrier.
            path.write_bytes(wave(static=static, edit_xml=lambda xml: xml.replace(b"APR_1002", b"APR_1003")))
            for choice in (None, static, "sxml"):
                with self.subTest(static=static, choice=choice):
                    options = ("--adm-xml", choice) if choice else ()
                    serial = choice == "sxml"
                    fixed_id = "APR_1003" if serial else "APR_1002"
                    fixed, point = self.rows("programmes", path, *options)
                    self.assertEqual((fixed["id"], point["name"]), (fixed_id, "Moving" if serial else "Archive"))
                    self.assertTrue(fixed["readable"] and point["readable"])
                    first, second = self.rows("tracks", path, *options)
                    self.assertEqual([t["bindings"][0]["programme"] for t in (first, second)], [fixed_id, "APR_1001"])
                    report = self.rows("inspect", path, *options, "--programme", "APR_1001")
                    self.assertEqual(report[0]["xml_carrier"], choice or static)
                    if self.renders:
                        self.run_cli("render", path, *options, "--programme", "APR_1001",
                                     "--target", "5.1", "--overwrite", "-o", output)
                        # Each serial block routes 48 samples to L, R, C in
                        # sequence. The static object stays at the left speaker.
                        channels = [i // 48 if serial else 0 for i in range(144)]
                        self.assertEqual(wave_planes(output),
                                         [[sample(2, i) if c == destination else 0.0
                                           for i, destination in enumerate(channels)] for c in range(6)])

    def test_adm_xml_requires_selected_chunk(self):
        if not self.sxml:
            self.skipTest("requires SXML file input")
        from fixtures.adm_sxml import wave

        path, output = self.work / "static.wav", self.work / "missing.wav"
        path.write_bytes(wave(carrier="axml"))
        for command in ("programmes", "tracks", "inspect", "render"):
            if command == "render" and not self.renders:
                continue
            with self.subTest(command=command):
                options = ("--target", "5.1", "-o", output) if command == "render" else ()
                refused = self.run_cli(command, path, "--adm-xml", "sxml", *options, code=1)
                self.assertEqual(self.diagnostic(refused)["status_name"], "unsupported")
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
        self.run_cli("inspect", path, "--adm-xml", "serial", code=2)
        self.run_cli("inspect", path, "--adm-xml", "axml", "--dts-uhd", code=2)
        plain = self.work / "plain.wav"
        plain.write_bytes(pcm_wave(2, 4))
        self.run_cli("tracks", plain, "--adm-xml", "axml", code=2)

    def test_adm_transports_list_declarations_before_binding(self):
        from fixtures.adm_sxml import multi_transport, wave

        path = self.work / "transports.wav"
        path.write_bytes(wave())
        if not self.transports:
            self.run_cli("transports", path, code=1)
            self.run_cli("inspect", path, "--adm-transport", "TP_0001", code=1)
            return
        only, = self.rows("transports", path)
        self.assertEqual((only["id"], only["name"]), ("TP_0001", None))
        self.assertEqual(self.rows("inspect", path)[0]["transport_id"], "TP_0001")

        path.write_bytes(multi_transport(static="axml", chna=True))
        self.assertEqual(self.rows("transports", path), [
            dict(type="transport", format="adm", id="TP_0002", name="Alternate", track_count=2, uid_count=2),
            dict(type="transport", format="adm", id="TP_0001", name="Main", track_count=2, uid_count=2)])
        default = self.rows("inspect", path)[0]
        self.assertEqual((default["xml_carrier"], default["transport_id"]), ("axml", None))
        # Report the spelling in the selected header even when the query differs in case.
        choice = ("--adm-transport", "tp_0001")
        self.assertEqual(self.rows("programmes", path, *choice)[1]["name"], "Moving")
        selected = self.rows("inspect", path, *choice)[0]
        self.assertEqual((selected["xml_carrier"], selected["transport_id"]), ("sxml", "TP_0001"))
        # The alternate order contradicts CHNA but remains visible in the header.
        conflict = self.diagnostic(self.run_cli("inspect", path, "--adm-transport", "TP_0002", code=1))
        self.assertEqual((conflict["stage"], conflict["status_name"]), ("binding", "corrupt"))

        path.write_bytes(wave(carrier="axml"))
        missing = self.diagnostic(self.run_cli("transports", path, code=1))
        self.assertEqual((missing["operation"], missing["status_name"]), ("adm_file_transports", "unsupported"))
        self.assertEqual(self.diagnostic(self.run_cli("inspect", path, *choice, code=1))["status_name"], "unsupported")

    def test_adm_transport_selects_physical_pcm_across_serial_frames(self):
        if not self.transports:
            self.skipTest("requires SXML transport selection")
        from fixtures.adm_sxml import multi_transport, sample

        path = self.work / "multi.wav"
        path.write_bytes(multi_transport(divided=True, compressed=self.gzip))
        self.assertEqual([r["id"] for r in self.rows("transports", path)], ["TP_0002", "TP_0001"])
        for identifier, track in (("TP_0002", 1), ("TP_0001", 2)):
            with self.subTest(transport=identifier):
                options = ("--adm-transport", identifier)
                if track == 2:
                    options += ("--adm-xml", "sxml")
                programmes = self.rows("programmes", path, *options)
                self.assertEqual([(p["id"], p["transport_id"], p["readable_frames"]) for p in programmes],
                                 [("APR_1002", identifier, 144), ("APR_1001", identifier, 144)])
                tracks = self.rows("tracks", path, *options)
                self.assertEqual([(r["track"], r["transport_id"], r["bindings"][0]["programme"]) for r in tracks],
                                 [(i, identifier, "APR_1001" if i == track else "APR_1002") for i in (1, 2)])
                options += ("--programme", "APR_1001")
                report = self.rows("inspect", path, *options)
                self.assertEqual(report[0]["transport_id"], identifier)
                binding, = [r for r in report if r["type"] == "binding"]
                self.assertEqual((binding["track_uid"], binding["physical_track"]), ("ATU_00000001", track))
                if self.renders:
                    output = self.work / f"{identifier}.wav"
                    self.run_cli("render", path, *options, "--target", "5.1", "-o", output)
                    source = json.loads(Path(str(output) + ".jsonl").read_text().splitlines()[0])
                    self.assertEqual(source["transport_id"], identifier)
                    self.assertEqual(wave_planes(output), [[sample(track, i) if i // 48 == c else 0.0
                                                            for i in range(144)] for c in range(6)])

    def test_adm_transport_rejects_ambiguous_missing_and_incompatible_choices(self):
        if not self.transports:
            self.skipTest("requires SXML transport selection")
        from fixtures.adm_sxml import multi_transport

        path, output = self.work / "ambiguous.wav", self.work / "missing.wav"
        path.write_bytes(multi_transport())
        for command in ("programmes", "tracks", "inspect", "render"):
            if command == "render" and not self.renders:
                continue
            with self.subTest(command=command):
                options = ("--target", "5.1", "-o", output) if command == "render" else ()
                ambiguous = self.diagnostic(self.run_cli(command, path, *options, code=1))
                self.assertEqual((ambiguous["stage"], ambiguous["status_name"]), ("xml", "unsupported"))
                missing = self.diagnostic(self.run_cli(command, path, *options, "--adm-transport", "TP_9999", code=1))
                self.assertEqual((missing["stage"], missing["status_name"]), ("binding", "not_found"))
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
        self.run_cli("inspect", path, "--adm-transport", "", code=2)
        for incompatible in (("--adm-xml", "axml"), ("--adm-xml", "bxml"), ("--stream", 0),
                             ("--presentation", 0), ("--dts-uhd",)):
            self.run_cli("inspect", path, "--adm-transport", "TP_0001", *incompatible, code=2)
        self.run_cli("transports", path, "--adm-transport", "TP_0001", code=2)
        path.write_bytes(pcm_wave(2, 4))
        self.run_cli("tracks", path, "--adm-transport", "TP_0001", code=2)

    def adm_files(self, **options):
        from fixtures.adm_multi import waves

        paths = (self.work / "first.wav", self.work / "second = B.wav", self.work / "reference.wav")
        for path, content in zip(paths, waves(**options)):
            path.write_bytes(content)
        return paths

    def test_adm_inputs_bind_each_transport_to_its_local_track(self):
        from fixtures.adm_multi import waves

        def add_spare(xml):
            if b"<transportTrackFormat " not in xml:
                return xml
            return xml.replace(b"</frameHeader>", b'<transportTrackFormat transportID="TP_0003">'
                               b'<audioTrack trackID="1"/></transportTrackFormat></frameHeader>')

        main, second, _ = self.adm_files(divided=True, compressed=self.gzip, second_track=2, edit_xml=add_spare)
        # TP_0003 comes last in XML but before TP_0002 in physical file order.
        spare = self.work / "spare.wav"
        spare.write_bytes(waves(chna=False)[1])
        args = (main, "--adm-transport", "tp_0001", "--adm-input", f"TP_0003={spare}", "--adm-input", f"TP_0002={second}")
        if not self.multi_transport:
            output = self.work / "rejected.wav"
            for command in ("programmes", "tracks", "inspect", "render"):
                options = ("--target", "5.1", "-o", output) if command == "render" else ()
                refused = self.run_cli(command, *args, *options, code=1)
                self.assertIn(b"ABI 1.53", refused.stderr)
            self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
            return
        programme, = self.rows("programmes", *args)
        self.assertEqual((programme["id"], programme["readable"], programme["readable_frames"], programme["elements"]),
                         ("APR_1001", True, 144, 2))
        tracks = self.rows("tracks", *args)
        self.assertEqual([(t["track"], t["transport_id"], t["transport_track"]) for t in tracks],
                         [(1, "TP_0001", 1), (2, None, None), (3, None, None), (4, "TP_0002", 2)])
        self.assertEqual(tracks[1]["bindings"] + tracks[2]["bindings"], [])
        rows = self.rows("inspect", *args, "--adm-xml", "sxml", "--programme", "APR_1001")
        self.assertEqual((rows[0]["xml_carrier"], rows[0]["channels"], rows[0]["transport_id"], rows[-1]["samples"]),
                         ("sxml", 4, None, 144))
        for bindings in ([b for t in tracks for b in t["bindings"]], [r for r in rows if r["type"] == "binding"]):
            self.assertEqual(sorted((b["track_uid"], b["physical_track"], b["transport_id"], b["transport_track"])
                                    for b in bindings),
                             [("ATU_00000001", 1, "TP_0001", 1), ("ATU_00000002", 4, "TP_0002", 2)])

    def test_adm_inputs_match_merged_axml_pcm(self):
        self.require_renderer()
        if not self.multi_transport:
            self.skipTest("requires synchronised SXML input")
        from fixtures.adm_multi import sample

        main, second, reference = self.adm_files(chna=False)
        args = (main, "--adm-transport", "TP_0001", "--adm-input", f"TP_0002={second}")
        for target, channels in (("2.0", 2), ("5.1", 6), ("7.1", 8), ("5.1.4", 10)):
            with self.subTest(target=target):
                merged = self.work / f"merged-{target}.wav"
                output = self.work / f"pair-{target}.wav"
                self.run_cli("render", reference, "--target", target, "-o", merged)
                self.run_cli("render", *args, "--target", target, "-o", output)
                planes = wave_planes(output)
                self.assertEqual((len(planes), len(planes[0])), (channels, 144))
                self.assertEqual(planes, wave_planes(merged))
                if target == "5.1":
                    self.assertEqual(planes[:2], [[sample(t, i) for i in range(144)] for t in (1, 2)])

    def test_adm_inputs_reject_conflicting_or_incomplete_mappings(self):
        main, second, _ = self.adm_files()
        primary = ("--adm-transport", "TP_0001")
        extra = ("--adm-input", f"TP_0002={second}")
        mapping = primary + extra
        for invalid in (extra, (*primary, "--adm-input", "TP_0002"), (*primary, "--adm-input", "TP_0002="),
                        (*primary, "--adm-input", f" ={second}"), (*primary, "--adm-input", f" tp_0001 ={second}"),
                        (*mapping, "--adm-input", f"tp_0002={second}"),
                        (*mapping, "--adm-xml", "axml"), (*mapping, "--stream", 0)):
            with self.subTest(invalid=invalid):
                self.run_cli("inspect", main, *invalid, code=2)
        self.run_cli("transports", main, *mapping, code=2)
        if self.multi_transport:
            self.adm_files(second_frames=143)
            for command in ("programmes", "tracks", "inspect"):
                diagnostic = self.diagnostic(self.run_cli(command, main, *mapping, code=1))
                self.assertEqual((diagnostic["stage"], diagnostic["status_name"]), ("container", "corrupt"))
                self.assertTrue(diagnostic["message"].startswith("TP_0002: "), diagnostic)
                if command == "inspect":
                    self.assertEqual(diagnostic["operation"], "adm_reader_open_multi")

    def test_adm_inputs_protect_all_files_from_report_and_wave_overwrite(self):
        if not self.multi_transport:
            self.skipTest("requires synchronised SXML input")
        main, second, _ = self.adm_files()
        args = (main, "--adm-transport", "TP_0001", "--adm-input", f"TP_0002={second}")
        for source in (main, second):
            content = source.read_bytes()
            self.run_cli("inspect", *args, "--overwrite", "-o", source, code=1)
            if self.renders:
                self.run_cli("render", *args, "--overwrite", "--target", "5.1", "-o", source, code=1)
                self.assertFalse(Path(str(source) + ".jsonl").exists())
            self.assertEqual(source.read_bytes(), content)
        output = self.work / "alias.wav"
        report = Path(str(output) + ".jsonl")
        os.link(second, report)
        self.run_cli("inspect", *args, "--overwrite", "-o", report, code=1)
        if self.renders:
            self.run_cli("render", *args, "--overwrite", "--target", "5.1", "-o", output, code=1)
        self.assertTrue(report.samefile(second))
        self.assertFalse(output.exists())

    def test_adm_matrix_terms_and_track_bindings(self):
        if not self.matrix:
            self.skipTest("requires ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        source = self.work / "matrix.wav"
        source.write_bytes(mix.wave(mix.document()))
        rows = self.rows("inspect", source)
        bindings = [r for r in rows if r["type"] == "binding"]
        frame, = [r for r in rows if r["type"] == "frame"]
        self.assertEqual([r["signal_id"] for r in bindings], frame["signals"])
        self.assertEqual([(r["channel_id"], r["matrix_channel_id"], r["physical_track"]) for r in bindings],
                         [(mix.INPUTS[k], mix.MATRIX[k], None) for k in (0, 1)])
        expected = (((4, -.25), (2, .5), (0, 1)), ((1, 1), (2, -.25), (5, .75)))
        for row, terms in zip(bindings, expected):
            self.assertNotIn("matrix_encode_pack_id", row)
            inputs = [
                dict(channel_id=mix.INPUTS[k], track_uid=mix.UIDS[k], physical_track=mix.TRACKS.index(k) + 1,
                     chna_row=mix.ROWS.index(k), transport_id=None, transport_track=None, gain=gain)
                for k, gain in terms]
            if self.matrix_timing:
                self.assertEqual(row["matrix_blocks"], [])
                for term in inputs:
                    term.update(delay_samples=0, coefficient_gain=term["gain"], start_coefficient_gain=term["gain"])
            self.assertEqual(row["matrix_terms"], inputs)
        # Centre feeds both outputs. LFE feeds neither.
        tracks = self.rows("tracks", source)
        self.assertEqual(len(tracks), len(mix.TRACKS))
        for index, track in enumerate(tracks):
            k = mix.TRACKS[index]
            self.assertEqual([(b["physical_track"], b["track_uid"], b["chna_row"], b["input_channel_id"],
                               b["matrix_channel_id"], b["channel_id"], b["gain"]) for b in track["bindings"]],
                             [(index + 1, mix.UIDS[k], mix.ROWS.index(k), mix.INPUTS[k],
                               mix.MATRIX[j], mix.INPUTS[j], gain)
                              for j, terms in enumerate(expected) for source_id, gain in terms if source_id == k])
        if self.renders:
            output = self.work / "stereo.wav"
            self.run_cli("render", source, "--target", "2.0", "-o", output)
            report = [json.loads(row) for row in Path(str(output) + ".jsonl").read_text().splitlines()]
            self.assertEqual([r for r in report if r["type"] == "binding"], bindings)
            self.assertEqual(tuple(zip(*wave_planes(output))), mix.expected())

    def check_matrix_render(self, args, expected, rows):
        if not self.renders:
            return
        output = self.work / f"{args[0].stem}-stereo.wav"
        self.run_cli("render", *args, "--target", "2.0", "-o", output)
        report = [json.loads(row) for row in Path(str(output) + ".jsonl").read_text().splitlines()]
        self.assertEqual([r for r in report if r["type"] == "binding"], [r for r in rows if r["type"] == "binding"])
        self.assertEqual([r["matrix_bindings"] for r in report if "matrix_bindings" in r],
                         [r["matrix_bindings"] for r in rows if "matrix_bindings" in r])
        left, right = wave_planes(output)
        self.assertEqual(len(left), len(expected))
        for actual, reference in zip(zip(left, right), expected):
            for sample, target in zip(actual, reference):
                self.assertAlmostEqual(sample, target, delta=1e-7)

    @staticmethod
    def matrix_with_centre(**controls):
        from fixtures import adm_matrix as mix

        scene = mix.document()
        left = scene.find(f"audioChannelFormat[@audioChannelFormatID='{mix.MATRIX[0]}']")
        left.find(f"audioBlockFormat/matrix/coefficient[.='{mix.INPUTS[2]}']").attrib = controls
        return scene

    def test_adm_matrix_controls_require_adm_and_a_capable_reader(self):
        source = self.work / "common-stereo.wav"
        plain = self.work / "plain.wav"
        plain.write_bytes(pcm_wave(2, 4))
        for malformed in ("gain", "=1", "gain=", " gain=1", "gain =1", "-gain=1", "+gain=1"):
            self.run_cli("inspect", source, "--adm-matrix-var", malformed, code=2)
        self.run_cli("tracks", source, "--adm-matrix-var", "c=1", "--adm-matrix-var", "c=2", code=2)
        requests = (
            (("--adm-matrix-controls",), self.matrix_controls, b"ABI 1.58"),
            (("--adm-matrix-var", "gain=1"), self.matrix_controls, b"ABI 1.58"),
            (("--adm-matrix-fir",), self.matrix_fir, b"ABI 1.59"),
        )
        for options, available, required in requests:
            self.run_cli("tracks", plain, *options, code=2)
            self.run_cli("inspect", source, "--dts-uhd", *options, code=2)
            self.run_cli("transports", source, *options, code=2)
            if not available:
                # An older reader could otherwise silently accept the ordinary stereo source.
                output = self.work / "legacy.wav"
                for command in ("programmes", "tracks", "inspect", "render"):
                    target = ("--target", "2.0", "-o", output) if command == "render" else ()
                    refused = self.run_cli(command, source, *options, *target, code=1)
                    self.assertIn(required, refused.stderr)
                self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def test_adm_matrix_phase_requires_opt_in_and_inverts_the_centre(self):
        if not self.matrix:
            self.skipTest("requires ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        source = self.work / "phase.wav"
        source.write_bytes(mix.wave(self.matrix_with_centre(gain="0.5", phase="180")))
        refusal = self.diagnostic(self.run_cli("inspect", source, code=1))
        self.assertEqual((refusal["stage"], refusal["status_name"]), ("binding", "unsupported"))
        if not self.matrix_controls:
            return
        args = (source, "--adm-matrix-controls", "--adm-xml", "axml")
        rows = self.rows("inspect", *args)
        left, right = [r for r in rows if r["type"] == "binding"]
        self.assertEqual([row["matrix_terms"][1]["coefficient_gain"] for row in (left, right)], [-.5, -.25])
        expected = [(lo - sample[2], ro) for (lo, ro), sample in zip(mix.expected(), mix.SAMPLES)]
        self.check_matrix_render(args, expected, rows)

    def test_adm_matrix_fir_quarter_turn(self):
        if not self.matrix_fir:
            self.skipTest("requires ADM Matrix FIR")
        from fixtures import adm_matrix as mix

        source = self.work / "quarter-turn.wav"
        scene = self.matrix_with_centre(gain="0.5", phase="90")
        offsets = range(-4, 5)
        samples = [(0, 0, .25 if k == 0 else 0, 0, 0, 0) for k in offsets]
        source.write_bytes(mix._bw64(scene, 24, mix.TRACKS, mix.ROWS, samples))
        for options in ((), ("--adm-matrix-controls",)):
            refusal = self.diagnostic(self.run_cli("inspect", source, *options, code=1))
            self.assertEqual((refusal["stage"], refusal["status_name"]), ("binding", "unsupported"))
        args = (source, "--adm-matrix-fir")
        programme, = self.rows("programmes", *args)
        self.assertEqual((programme["readable"], programme["readable_frames"]), (True, len(samples)))
        track = self.rows("tracks", *args)[mix.TRACKS.index(2)]
        self.assertEqual([(b["matrix_channel_id"], b.get("phase_degrees")) for b in track["bindings"]],
                         [(mix.MATRIX[0], 90), (mix.MATRIX[1], None)])
        rows = self.rows("inspect", *args)
        left, right = [r for r in rows if r["type"] == "binding"]
        self.assertEqual(left["matrix_terms"][1]["phase_degrees"], 90)
        self.assertNotIn("phase_degrees", right["matrix_terms"][1])
        # A positive quarter turn advances the cosine. Lo has positive taps before the
        # impulse and negative taps after it. Ro retains its unfiltered -1/4 centre mix.
        expected = []
        for k in offsets:
            angle = math.pi * k / 3600  # Blackman radius at 48 kHz.
            window = .42 + .5 * math.cos(angle) + .08 * math.cos(2 * angle)
            expected.append((-.25 * window / (math.pi * k) if k % 2 else 0, -.0625 if k == 0 else 0))
        self.check_matrix_render(args, expected, rows)

    def test_adm_matrix_fir_reports_phase_only_updates_across_transports(self):
        if not self.matrix_fir:
            self.skipTest("requires ADM Matrix FIR")
        from fixtures import adm_matrix as mix

        scenes = [self.matrix_with_centre(gain="0.5", phaseVar=ref) for ref in ("phi", "-phi")]
        for key, data in mix.split_scenes(*scenes).items():
            (self.work / key).write_bytes(data)
        args = (self.work / "TP_0002", "--adm-transport", "TP_0002", "--adm-input", f"TP_0001={self.work / 'TP_0001'}",
                "--adm-matrix-controls", "--adm-matrix-fir", "--adm-matrix-var", "phi=135")
        rows = self.rows("inspect", *args)
        left = next(r for r in rows if r["type"] == "binding")
        change, = [r for r in rows if "matrix_bindings" in r]
        update, = change["matrix_bindings"]
        self.assertEqual((change["serial_document"], change["start_sample"]), (2, len(mix.SAMPLES)))
        taps = [row["matrix_terms"][1] for row in (left, update)]
        self.assertEqual([(t["transport_id"], t["gain"], t["phase_degrees"]) for t in taps],
                         [("TP_0002", -.5, -45), ("TP_0002", -.5, 45)])

    def test_adm_matrix_variables_follow_both_sxml_snapshots(self):
        if not self.matrix_controls:
            self.skipTest("requires ADM Matrix controls")
        from fixtures import adm_matrix as mix

        scenes = [self.matrix_with_centre(gainVar=name, phaseVar="phase", delayVar="tap")
                  for name in ("mix=L centre", "-mix=L centre")]
        for key, data in mix.split_scenes(*scenes).items():
            (self.work / key).write_bytes(data)
        # This delay is just above 1.5 samples. A round-trip through double gives exactly 1.5.
        args = (self.work / "TP_0002", "--adm-transport", "TP_0002", "--adm-input", f"TP_0001={self.work / 'TP_0001'}",
                "--adm-matrix-var", "mix=L centre=0.75", "--adm-matrix-var", "phase=-180",
                "--adm-matrix-var", "tap=0.031250000000000001")
        programme, = self.rows("programmes", *args)
        self.assertTrue(programme["readable"])
        track = self.rows("tracks", *args)[0]
        tap, = [b for b in track["bindings"] if b["matrix_channel_id"] == mix.MATRIX[0]]
        self.assertEqual((tap["track_uid"], tap["gain"], tap["delay_samples"]), (mix.UIDS[2], -.75, 2))
        rows = self.rows("inspect", *args)
        left = next(r for r in rows if r["type"] == "binding")
        update, = [binding for r in rows for binding in r.get("matrix_bindings", [])]
        for row, gain in ((left, -.75), (update, .75)):
            term = row["matrix_terms"][1]
            self.assertEqual((term["start_coefficient_gain"], term["coefficient_gain"], term["delay_samples"]),
                             (gain, gain, 2))
        samples = mix.SAMPLES * 2
        expected = []
        for i, (left, right, centre, _, ls, rs) in enumerate(samples):
            gain = -.75 if i < len(mix.SAMPLES) else .75
            delayed = samples[i - 2][2] if i >= 2 else 0
            expected.append((left - ls / 4 + gain * delayed, right - centre / 4 + .75 * rs))
        self.check_matrix_render(args, expected, rows)

    def test_adm_matrix_variable_errors_leave_no_output(self):
        if not self.matrix_controls:
            self.skipTest("requires ADM Matrix controls")
        from fixtures import adm_matrix as mix

        source = self.work / "variable.wav"
        source.write_bytes(mix.wave(self.matrix_with_centre(phaseVar="angle")))
        output = self.work / "rejected.wav"
        command = ("render", source, "--target", "2.0") if self.renders else ("inspect", source)
        for binding, status in (("Angle=180", "unsupported"), ("angle=90", "unsupported"),
                                ("angle=NaN", "invalid_argument")):
            with self.subTest(binding=binding):
                call = self.run_cli(*command, "--adm-matrix-controls", "--adm-matrix-var", binding,
                                    "-o", output, code=1)
                self.assertEqual(self.diagnostic(call)["status_name"], status)
                self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def test_adm_matrix_chain_keeps_both_centre_paths_and_skips_pre_applied_stages(self):
        if not self.matrix_chain:
            self.skipTest("requires linked ADM matrices")
        from fixtures import adm_matrix as mix, adm_matrix_chain as chain

        # C reaches Lo via both buses. Each delay rounds at its own stage.
        expected = [
            (-.140625, 9, dict(channel_id=chain.BUSES[1], decode_term_index=0, coefficient_gain=-.25,
                               block_gain=1.5, delay_samples=6, decode_coefficient_gain=.5,
                               start_decode_coefficient_gain=.5, decode_delay_samples=3)),
            (.1875, 2, dict(channel_id=chain.BUSES[0], decode_term_index=1, coefficient_gain=.5,
                            block_gain=.5, delay_samples=1, decode_coefficient_gain=1,
                            start_decode_coefficient_gain=1, decode_delay_samples=1))]
        for form, count in (("raw", 7), ("encoded", 2), ("applied", 0)):
            with self.subTest(form=form):
                source = self.work / f"{form}.wav"
                source.write_bytes(chain.wave(form))
                rows = self.rows("inspect", source)
                left, right = [r for r in rows if r["type"] == "binding"]
                tracks = self.rows("tracks", source)
                bindings = [b for track in tracks for b in track["bindings"]]
                self.assertEqual(len(bindings), 2 * max(1, count))
                for row in (left, right, *bindings):
                    self.assertEqual(row["matrix_encode_pack_id"], chain.ENCODE)
                for row in (left, right):
                    self.assertEqual(len(row["matrix_terms"]), count)
                    self.assertNotIn("matrix_buses", row)
                if form == "raw":
                    centre = [t for t in left["matrix_terms"] if t["channel_id"] == mix.INPUTS[2]]
                    track = tracks[mix.TRACKS.index(2)]
                    inputs = [b for b in track["bindings"] if b["matrix_channel_id"] == mix.MATRIX[0]]
                    for paths in (centre, inputs):
                        self.assertEqual([(t["gain"], t["delay_samples"], t["encoding"]) for t in paths], expected)
                else:
                    for term in (*left["matrix_terms"], *right["matrix_terms"], *bindings):
                        self.assertNotIn("encoding", term)
                self.check_matrix_render((source,), chain.STEREO, rows)

    def test_adm_matrix_chain_keeps_decode_ramps_when_terms_change_order(self):
        if not self.matrix_chain:
            self.skipTest("requires linked ADM matrices")
        from fixtures import adm_matrix as mix, adm_matrix_chain as chain

        source = self.work / "timed-pair.wav"
        source.write_bytes(chain.timed_pair())
        # The left surround reaches Lo through bus A, which moves from second to first.
        surround = self.rows("tracks", source)[mix.TRACKS.index(4)]
        terms = [b for b in surround["bindings"] if b["matrix_channel_id"] == mix.MATRIX[0]]
        self.assertEqual([(b["matrix_block"]["begin_sample"], b["encoding"]["decode_term_index"],
                           b["encoding"]["start_decode_coefficient_gain"], b["encoding"]["decode_coefficient_gain"])
                          for b in terms], [(0, 1, 1, 1), (15, 0, 1, .25)])
        raw, _, encoded, _ = [r for r in self.rows("inspect", source) if r["type"] == "binding"]
        self.assertEqual([row["encoding"] for row in raw["matrix_terms"] if row["channel_id"] == mix.INPUTS[4]],
                         [b["encoding"] for b in terms])
        self.assertFalse(any("encoding" in row for row in encoded["matrix_terms"]))

    def test_adm_dynamic_matrix_preserves_both_timelines_and_input_tracks(self):
        if not self.matrix_dynamic:
            self.skipTest("requires timed encoding matrices")
        from fixtures import adm_matrix as mix, adm_matrix_chain as chain, adm_matrix_dynamic as dynamic

        source = self.work / "timed-buses.wav"
        source.write_bytes(dynamic.wave())
        rows = self.rows("inspect", source)
        left, right = [r for r in rows if r["type"] == "binding"]
        # A switches encoder blocks a sample before Lo changes its taps.
        bus_a, = [b for b in left["matrix_buses"] if b["channel_id"] == chain.BUSES[0]]
        self.assertEqual([(b["begin_sample"], b["begin_fraction"], b["first_term"], b["term_count"])
                          for b in bus_a["matrix_blocks"]],
                         [(0, None, 0, 3), (9, [1, 2], 3, 3), (21, [3, 4], 6, 2), (27, [3, 4], 8, 2)])
        self.assertEqual([(b["begin_sample"], b["begin_fraction"]) for b in left["matrix_blocks"]],
                         [(0, None), (10, [1, 2]), (19, None)])
        # Both Ro taps read A, at different delays. Bus indices are local to each output.
        a, b = chain.BUSES
        for row, channels in ((left, [b, a, a, b, a, b]), (right, [a, b, a])):
            buses = row["matrix_buses"]
            self.assertEqual(len(buses), 2)
            self.assertEqual([buses[t["bus_index"]]["channel_id"] for t in row["matrix_terms"]], channels)
            self.assertTrue(all(t["physical_track"] is None for t in row["matrix_terms"]))
        self.assertEqual([t["delay_samples"] for t in right["matrix_terms"]], [6, 0, 0])
        catalogue = self.rows("tracks", source)
        tracks = [r for r in catalogue if r["type"] == "track"]
        self.assertEqual([r for r in catalogue if r["type"] == "binding"],
                         [dict(r, programme="APR_1001") for r in (left, right)])
        # Centre reaches A through four distinct encoder blocks. Each appears once per output.
        centre = tracks[mix.TRACKS.index(2)]
        taps = [t for t in centre["bindings"] if t["bus_channel_id"] == a]
        self.assertEqual([(t["matrix_channel_id"], t["matrix_block"]["begin_sample"], t["delay_samples"],
                           t["start_coefficient_gain"], t["coefficient_gain"]) for t in taps],
                         [(ac, *row) for ac in mix.MATRIX for row in
                          [(0, 1, .5, .5), (9, 6, .5, -.5), (21, 1, -.75, -.75), (27, 0, .5, .5)]])
        for tap in taps:
            output = (left, right)[mix.MATRIX.index(tap["matrix_channel_id"])]
            self.assertEqual(output["matrix_buses"][tap["bus_index"]], bus_a)
            self.assertEqual((tap["input_channel_id"], tap["track_uid"]), (mix.INPUTS[2], mix.UIDS[2]))
        self.check_matrix_render((source,), dynamic.STEREO, rows)

    def test_adm_matrix_static_coefficient_delay(self):
        if not self.matrix:
            self.skipTest("requires ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        source = self.work / "delay.wav"
        source.write_bytes(mix.wave(mix.document(delayed=True)))
        if not self.matrix_timing:
            self.assertEqual(self.diagnostic(self.run_cli("inspect", source, code=1))["status_name"], "unsupported")
            return
        rows = self.rows("inspect", source)
        left, right = [r for r in rows if r["type"] == "binding"]
        self.assertEqual(left["matrix_blocks"], [])
        self.assertEqual([t["delay_samples"] for t in left["matrix_terms"]], [0, 1, 0])
        self.assertEqual([t["delay_samples"] for t in right["matrix_terms"]], [0, 0, 0])
        self.check_matrix_render((source,), mix.expected(delayed=True), rows)

    def test_adm_matrix_timed_blocks_and_coefficient_endpoints(self):
        if not self.matrix:
            self.skipTest("requires ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        source = self.work / "timed.wav"
        source.write_bytes(mix.wave(mix.timed()))
        if not self.matrix_timing:
            self.assertEqual(self.diagnostic(self.run_cli("inspect", source, code=1))["status_name"], "unsupported")
            return
        rows = self.rows("inspect", source)
        left, right = [r for r in rows if r["type"] == "binding"]
        self.assertEqual(right["matrix_blocks"], [])
        blocks = left["matrix_blocks"]
        # Block times are sample ceilings minus exact fractions. The third
        # interpolation ends at 17.75 samples, before its block ends at 23.
        self.assertEqual([(b["first_term"], b["term_count"], b["begin_sample"], b["begin_fraction"],
                           b["end_sample"], b["end_fraction"], b["interpolation_end_sample"],
                           b["interpolation_end_fraction"], b["start_gain"], b["gain"]) for b in blocks],
                         [(0, 3, 0, None, 9, [1, 2], 0, None, 1, 1),
                          (3, 3, 9, [1, 2], 16, [3, 4], 16, [3, 4], 1, 2),
                          (6, 3, 16, [3, 4], 23, None, 18, [1, 4], 2, .5),
                          (9, 3, 23, None, 31, None, 23, None, 1, 1)])
        centre = [t for t in left["matrix_terms"] if t["channel_id"] == mix.INPUTS[2]]
        self.assertEqual([(t["delay_samples"], t["start_coefficient_gain"], t["coefficient_gain"], t["gain"])
                          for t in centre],
                         [(1, .5, .5, .5), (6, .5, -.5, -1), (1, -.5, .75, .375), (1, .25, .25, .25)])
        track = self.rows("tracks", source)[mix.TRACKS.index(2)]
        entries = [b for b in track["bindings"] if b["matrix_channel_id"] == mix.MATRIX[0]]
        self.assertEqual([b["matrix_block"] for b in entries], blocks)
        self.assertEqual([(b["delay_samples"], b["gain"]) for b in entries],
                         [(t["delay_samples"], t["gain"]) for t in centre])
        self.check_matrix_render((source,), mix.timed_expected(), rows)

    def test_adm_matrix_gain_change_applies_to_delayed_input_across_sxml_frames(self):
        if not self.matrix_timing:
            self.skipTest("requires timed ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        for key, data in mix.split_waves(change=True, delayed=True).items():
            (self.work / key).write_bytes(data)
        args = (self.work / "TP_0002", "--adm-transport", "TP_0002", "--adm-input", f"TP_0001={self.work / 'TP_0001'}")
        rows = self.rows("inspect", *args)
        first, second = [r for r in rows if r["type"] == "frame"]
        self.assertNotIn("matrix_bindings", first)
        self.assertEqual((second["serial_document"], second["start_sample"]), (2, len(mix.SAMPLES)))
        update, = second["matrix_bindings"]
        self.assertEqual(update["matrix_channel_id"], mix.MATRIX[0])
        term = update["matrix_terms"][1]
        self.assertEqual((term["track_uid"], term["delay_samples"], term["transport_id"]), (mix.UIDS[2], 1, "TP_0002"))
        self.assertAlmostEqual(term["gain"], 10 ** (-6 / 20))
        original = mix.expected(delayed=True)
        changed = mix.expected(samples=mix.SAMPLES * 2, delayed=True, db=True)
        self.check_matrix_render(args, original + changed[len(original):], rows)

    def test_adm_matrix_transport_tracks_are_local_to_each_file(self):
        if not self.matrix:
            self.skipTest("requires ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        for key, data in mix.split_waves().items():
            (self.work / key).write_bytes(data)
        args = (self.work / "TP_0002", "--adm-transport", "TP_0002", "--adm-input", f"TP_0001={self.work / 'TP_0001'}")
        tracks = self.rows("tracks", *args)
        rows = self.rows("inspect", *args)
        self.assertFalse(any("matrix_bindings" in r for r in rows))
        terms = [term for r in rows if r["type"] == "binding" for term in r["matrix_terms"]]
        self.assertEqual(len(terms), 6)
        for term in terms:
            k = mix.UIDS.index(term["track_uid"])
            key, local = next((key, indices) for key, indices in mix.TRANSPORTS.items() if k in indices)
            chna = [i for i in mix.ROWS if i in local].index(k)
            physical = mix.TRACKS.index(k) + 1
            track = tracks[physical - 1]
            self.assertEqual((term["physical_track"], term["transport_id"], term["transport_track"], term["chna_row"]),
                             (physical, key, local.index(k) + 1, chna))
            self.assertEqual((track["transport_id"], track["transport_track"]), (key, local.index(k) + 1))
            self.assertIn((term["track_uid"], term["gain"]), [(b["track_uid"], b["gain"]) for b in track["bindings"]])

    def test_adm_pre_applied_matrix_uses_original_tracks(self):
        if not self.matrix:
            self.skipTest("requires ADM Direct Matrix")
        from fixtures import adm_matrix as mix

        source = self.work / "pre-applied.wav"
        source.write_bytes(mix.wave(mix.document(applied=True)))
        bindings = [r for r in self.rows("inspect", source) if r["type"] == "binding"]
        self.assertEqual([(r["matrix_channel_id"], r["matrix_terms"], r["track_uid"], r["physical_track"])
                          for r in bindings], [(mix.MATRIX[k], [], mix.UIDS[k], 2 - k) for k in (0, 1)])
        self.assertEqual([[b["matrix_channel_id"] for b in t["bindings"]] for t in self.rows("tracks", source)],
                         [[mix.MATRIX[1]], [mix.MATRIX[0]]])
        if self.renders:
            output = self.work / "stereo.wav"
            self.run_cli("render", source, "--target", "2.0", "-o", output)
            self.assertEqual(tuple(zip(*wave_planes(output))), mix.expected())

    def test_adm_hoa_components_follow_signals_and_share_the_pack_element(self):
        if not self.hoa:
            self.skipTest("requires ADM HOA scene binding")
        from fixtures import adm_hoa as hoa
        from xml.etree import ElementTree as ET

        source = self.work / "soundfield.wav"
        harmonics = ((0, 0), (1, -1), (1, 0), (1, 1))
        for normalization, instances in (("sn3d", 1), ("n3d", 2)):
            with self.subTest(normalization=normalization):
                document = hoa.document(shared=instances == 2)
                if normalization == "n3d":
                    ET.SubElement(document.find("audioPackFormat"), "normalization").text = "N3D"
                source.write_bytes(hoa.wave(document))
                rows = self.rows("inspect", source)
                bindings = [r for r in rows if r["type"] == "binding"]
                frame, = [r for r in rows if r["type"] == "frame"]
                self.assertEqual((len(bindings), len(frame["signals"]), len(frame["elements"])),
                                 (4 * instances, 4, instances))
                self.assertEqual({b["element_id"] for b in bindings}, {e["id"] for e in frame["elements"]})
                for element in frame["elements"]:
                    self.assertEqual((element["kind"], element["hoa_normalization"]), (6, normalization))
                    components = element["hoa_components"]
                    self.assertEqual([c["signal_id"] for c in components], element["signals"])
                    bound = {b["signal_id"]: b for b in bindings if b["element_id"] == element["id"]}
                    self.assertEqual(set(bound), set(frame["signals"]))
                    self.assertCountEqual(element["signals"], bound.keys())
                    for component in components:
                        binding = bound[component["signal_id"]]
                        acn = hoa.TRACKS[binding["physical_track"] - 1]
                        self.assertEqual((component["acn"], component["order"], component["degree"]),
                                         (acn, *harmonics[acn]))
                if self.renders:
                    output = self.work / f"{normalization}.wav"
                    self.run_cli("render", source, "--target", "5.1", "-o", output)
                    report = [json.loads(row) for row in Path(str(output) + ".jsonl").read_text().splitlines()]
                    self.assertEqual([r["elements"] for r in report if r["type"] == "frame"], [frame["elements"]])
                    planes = wave_planes(output)
                    self.assertEqual([len(p) for p in planes], [len(hoa.SAMPLES)] * 6)
                    self.assertGreater(planes[0][1], 0)
                    self.assertLess(planes[1][1], 0)

    def test_adm_hoa_playback_distance_requires_adm_render_and_supported_radius(self):
        source = self.work / "common-stereo.wav"
        plain = self.work / "plain.wav"
        plain.write_bytes(pcm_wave(2, 4))
        output = self.work / "rejected.wav"
        options = ("--target", "5.1", "-o", output, "--hoa-playback-distance")
        self.run_cli("inspect", source, "--hoa-playback-distance", 2, code=2)
        self.run_cli("render", plain, *options, 2, code=2)
        self.run_cli("render", source, *options, 2, "--dts-uhd", code=2)
        for radius in (0, .099, 100.01, "inf", "nan"):
            with self.subTest(radius=radius):
                self.run_cli("render", source, *options, radius, code=2)
        if not self.nfc:
            refused = self.run_cli("render", source, *options, 2, code=1)
            self.assertIn(b"ABI 1.54", refused.stderr)
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def test_adm_hoa_reference_and_playback_radii(self):
        if not self.nfc:
            self.skipTest("requires ADM HOA near-field compensation")
        from fixtures import adm_hoa as hoa
        from xml.etree import ElementTree as ET

        radius = 1.25
        plain = self.work / "plain-hoa.wav"
        source = self.work / "nfc.wav"
        root = hoa.document()
        plain.write_bytes(hoa.wave(root))
        ET.SubElement(root.find("audioPackFormat"), "nfcRefDist").text = str(radius)
        source.write_bytes(hoa.wave(root))
        for path, expected in ((plain, 0), (source, radius)):
            frame, = [r for r in self.rows("inspect", path) if r["type"] == "frame"]
            self.assertEqual(frame["elements"][0]["nfc_ref_dist"], expected)
        if not self.renders:
            return
        refused = self.work / "unspecified.wav"
        error = self.run_cli("render", source, "--target", "5.1", "-o", refused, code=1)
        diagnostic = self.diagnostic(error)
        self.assertEqual((diagnostic["operation"], diagnostic["status"]), ("renderer_process", -4))
        self.assertIn("--hoa-playback-distance", diagnostic["hint"])
        self.assertFalse(refused.exists() or Path(str(refused) + ".jsonl").exists())

        def render(path, target, distance):
            output = self.work / f"{path.stem}-{target}-{distance}.wav"
            args = ("--hoa-playback-distance", distance) if distance else ()
            self.run_cli("render", path, "--target", target, "-o", output, *args)
            report = [json.loads(row) for row in Path(str(output) + ".jsonl").read_text().splitlines()]
            segment, = [r for r in report if r["type"] == "segment"]
            self.assertEqual(segment["hoa_playback_distance_m"], distance)
            return wave_planes(output)

        control = render(plain, "5.1", None)
        self.assertEqual(render(plain, "5.1", 100), control)
        self.assertEqual(render(source, "5.1", radius), control)
        playback = .1
        corrected = render(source, "5.1", playback)
        self.assertEqual([len(p) for p in corrected], [len(hoa.SAMPLES)] * 6)
        # The first impulse isolates W. The remaining directional mix obeys
        # the first-order bilinear transfer (s + c/Rref)/(s + c/Rplay).
        a, b = (343 / (2 * 48000 * r) for r in (radius, playback))
        for before, after in zip(control, corrected):
            x = y = 0
            for row, original, actual in zip(hoa.SAMPLES, before, after):
                w = before[0] * row[0]
                signal = original - w
                y = ((1 + a) * signal + (a - 1) * x + (1 - b) * y) / (1 + b)
                self.assertAlmostEqual(actual, w + y, delta=1e-6)
                x = signal
        if self.binaural:
            ears = render(plain, "binaural", None)
            self.assertEqual(render(source, "binaural", radius), ears)
            self.assertNotEqual(render(source, "binaural", playback), ears)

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

    def test_adm_cartesian_requires_an_adm_render(self):
        source = self.work / "cartesian.wav"
        plain = self.work / "plain.wav"
        plain.write_bytes(pcm_wave(1, 4))
        output = self.work / "rejected.wav"
        options = ("--target", "7.1.4", "-o", output, "--adm-cartesian")
        self.run_cli("inspect", source, "--adm-cartesian", "allocentric", code=2)
        self.run_cli("render", source, *options, "unknown", code=2)
        self.run_cli("render", source, *options, "polar", "--dts-uhd", code=2)
        for mode in ("polar", "allocentric", "direct", "all"):
            self.run_cli("render", plain, *options, mode, code=2)
        if self.renders and not self.allocentric:
            refused = self.run_cli("render", source, *options, "allocentric", code=1)
            self.assertIn(b"ABI 1.56", refused.stderr)
        if self.renders and not self.allocentric_direct:
            for mode in ("direct", "all"):
                refused = self.run_cli("render", source, *options, mode, code=1)
                self.assertIn(b"ABI 1.57", refused.stderr)
        self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())

    def render_cartesian(self, source, target, mode=None):
        output = self.work / f"{source.stem}-{target}-{mode}.wav"
        options = ("--adm-cartesian", mode) if mode else ()
        self.run_cli("render", source, "--target", target, "-o", output, *options)
        rows = [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()]
        segment, = [r for r in rows if r["type"] == "segment"]
        self.assertEqual(segment["adm_cartesian"], mode or "polar")
        planes = wave_planes(output)
        self.assertEqual(rows[-1]["exported_samples"], len(planes[0]))
        return planes

    def test_adm_cartesian_panner_selects_speaker_and_binaural_pcm(self):
        self.require_renderer()
        from fixtures import adm_allocentric as room

        source = self.work / "room.wav"
        source.write_bytes(room.wave())

        default = self.render_cartesian(source, "7.1.4")
        self.assertEqual(self.render_cartesian(source, "7.1.4", "polar"), default)
        if not self.allocentric:
            return
        speakers = self.render_cartesian(source, "7.1.4", "allocentric")
        self.assertEqual(len(speakers), 12)
        self.assertEqual(len(speakers[0]), len(room.SAMPLES))
        # Rear-left corner, then room centre between the two side speakers.
        for c, plane in enumerate(speakers):
            self.assertAlmostEqual(plane[0], room.SAMPLES[0] if c == 6 else 0, delta=1e-6)
            centre = room.SAMPLES[room.LENGTH] / math.sqrt(2) if c in (4, 5) else 0
            self.assertAlmostEqual(plane[room.LENGTH], centre, delta=1e-6)
        self.assertNotEqual(speakers, default)
        if self.allocentric_direct:
            self.assertEqual(self.render_cartesian(source, "7.1.4", "direct"), default)
            self.assertEqual(self.render_cartesian(source, "7.1.4", "all"), speakers)
        if self.binaural:
            ears = self.render_cartesian(source, "binaural", "allocentric")
            polar = self.render_cartesian(source, "binaural")
            self.assertEqual(len(ears), 2)
            self.assertEqual(len(ears[0]), len(polar[0]))
            for actual, reference in zip(ears, polar):
                self.assertGreater(max(map(abs, actual)), 1e-5)
                self.assertGreater(max(abs(x - y) for x, y in zip(actual, reference)), 1e-5)

    def test_adm_cartesian_direct_bounds_and_screen_edges(self):
        if not self.cartesian_bounds:
            self.skipTest("requires Cartesian DirectSpeakers bounds")
        from fixtures import adm_cartesian_direct as room

        source = self.work / "bounded.wav"
        source.write_bytes(room.wave((room.BOUNDS[0], room.SCREEN[0])))
        rows = self.rows("inspect", source)
        bounded, locked = [d for row in rows if row["type"] == "frame" for d in row["direct_speakers"]]
        axes = ("x_min", "x_max", "y_min", "y_max", "z_min", "z_max")
        self.assertEqual([bounded[k] for k in axes], [-1, 1, -1, 1, 0, 1])
        self.assertEqual([locked[k] for k in axes], [None] * 6)
        self.assertEqual(locked["screen_edge_lock"], ["left", "top"])
        if self.allocentric_direct:
            output = self.work / "polar-rejected.wav"
            for mode in ("polar", "allocentric"):
                failure = self.run_cli("render", source, "--target", "7.1.4", "--adm-cartesian", mode,
                                       "-o", output, code=1)
                self.assertEqual(self.diagnostic(failure)["status"], -4)  # OOA_UNSUPPORTED
                self.assertFalse(output.exists() or Path(str(output) + ".jsonl").exists())
            planes = self.render_cartesian(source, "7.1.4", "direct")
            # Nearest speaker for the bounded block, then top-left screen lock
            # gains from EAR 5bb17b4 on 4+7+0.
            self.assertEqual(planes[4][:room.LENGTH], [room.sample(n) * room.OBJECT_GAIN for n in range(room.LENGTH)])
            gains = {0: .69369307028, 2: .19974347971, 8: .68523253125, 9: .09668942384}
            for c, plane in enumerate(planes):
                expected = room.sample(room.LENGTH) * room.OBJECT_GAIN * gains.get(c, 0)
                self.assertAlmostEqual(plane[room.LENGTH], expected, delta=1e-7)

    def test_adm_cartesian_direct_and_all_route_the_rear_corner(self):
        if not self.allocentric_direct:
            self.skipTest("requires Cartesian DirectSpeakers routing")
        from fixtures import adm_cartesian_direct as room

        source = self.work / "rear.wav"
        source.write_bytes(room.wave((room.Block((-1, -1, 0)),)))
        for target in (("7.1.4", "binaural") if self.binaural else ("7.1.4",)):
            default = self.render_cartesian(source, target)
            self.assertEqual(self.render_cartesian(source, target, "allocentric"), default)
            direct = self.render_cartesian(source, target, "direct")
            self.assertEqual(self.render_cartesian(source, target, "all"), direct)
            self.assertNotEqual(direct, default)
            if target == "7.1.4":
                reference = [[0] * room.LENGTH for _ in range(12)]
                reference[6] = [room.sample(n) * room.OBJECT_GAIN for n in range(room.LENGTH)]
                self.assertEqual(direct, reference)
            else:
                # The virtual rear-left speaker and its full filter tail also
                # have an independent label route through the default mode.
                labelled = self.work / "labelled.wav"
                labelled.write_bytes(room.wave((room.Block((1, 1, 0), ("M+135",)),)))
                self.assertEqual(direct, self.render_cartesian(labelled, target))
                self.assertEqual(len(direct), 2)
                for plane in direct:
                    self.assertGreater(max(map(abs, plane)), 1e-5)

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

    def test_late_serial_diffuse_preserves_earlier_direct_sound_delay(self):
        self.require_renderer()
        if not self.sxml:
            self.skipTest("requires SXML file input")
        from fixtures.adm_sxml import sample, wave

        def diffuse_centre(xml):
            if b"FF_00000003" in xml:
                return xml.replace(b"<jumpPosition>", b"<diffuse>0.5</diffuse><jumpPosition>", 1)
            return xml

        path, output = self.work / "late.wav", self.work / "late-51.wav"
        path.write_bytes(wave(edit_xml=diffuse_centre, compressed=self.gzip))
        self.run_cli("render", path, "--target", "5.1", "-o", output)
        left, right, centre, *rest = wave_planes(output)
        self.assertEqual(len(left), 144 + 511)
        # The last interval requires decorrelation. The two preceding point
        # sources already have the matching direct-path delay at sample 0.
        self.assertEqual(left[255:303], [sample(2, i) for i in range(48)])
        self.assertEqual(right[303:351], [sample(2, i) for i in range(48, 96)])
        self.assertTrue(any(centre[255 + 144:]))
        self.assertFalse(any(any(plane) for plane in rest))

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
    parser.add_argument("--mpegh-fdp", action="store_true", help="expect local MPEG-H FDP tables in ABI 1.105+")
    parser.add_argument("--adm-fixture", type=Path, help="ooa_adm_c_api_fixture, which writes the ADM test files")
    args = parser.parse_args()
    cli, fixture, adm_fixture = args.cli, args.fixture, args.adm_fixture
    unittest.main(argv=[__file__])
