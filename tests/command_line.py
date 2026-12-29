# SPDX-License-Identifier: Apache-2.0
"""Exercise the installed command grammar without invoking any device queries."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import ebml, matroska_tracks, mkv_audio
from truehd_containers import access_units, mp4
from truehd_eight import surround
from truehd_render_clock import levels, stream
from fixtures.mpegh_bed import config, frames
from mpegh_bed import mhas


class CommandLine(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)

    def invoke(self, *args):
        return subprocess.check_output([tool, *args], cwd=self.work)

    def test_track_selection_and_elementary_extraction(self):
        title = '声道 "A"\n演示'
        audio = mkv_audio(b'A_TRUEHD', title=title, channels=8, language='zho')
        video = ebml('83', b'\x01') + ebml('86', b'V_VP8') + ebml('e0', ebml('b0', b'\x10') + ebml('ba', b'\x10'))
        units = [surround(time=i * 40) for i in (26, 27)]
        prefix = ebml('4254', b'\x03') + ebml('4255', units[0][:2])
        stripped = audio + ebml('6d80', ebml('6240', ebml('5034', prefix)))
        path = self.work / 'tracks.mkv'
        path.write_bytes(matroska_tracks([video, audio, stripped],
            [(2, 0, units[0], 0), (3, 0, [u[2:] for u in units], 1_000_000, 'fixed', 2)]))
        rows = [json.loads(row) for row in self.invoke('tracks', path).splitlines()]
        self.assertEqual([(t['stream'], t['codec'], t['title'], t['language']) for t in rows
                          if t['media_type'] == 'audio'], [(i, 'truehd', title, 'zho') for i in (1, 2)])
        dest = self.work / 'result.thd'
        for options in ([], ['--stream', '0'], ['--stream', '3']):
            with self.assertRaises(subprocess.CalledProcessError):
                self.invoke('extract', path, *options, '-o', dest)
            self.assertFalse(dest.exists())
        report = json.loads(self.invoke('extract', path, '--stream', '2', '-o', dest))
        self.assertEqual((report['packets'], report['bytes']), (2, sum(map(len, units))))
        with self.assertRaises(subprocess.CalledProcessError):
            self.invoke('extract', path, '--stream', '1', '-o', dest)
        self.assertEqual(dest.read_bytes(), b''.join(units))

    def test_extract_mp4_preserves_encoded_preroll(self):
        raw = stream(3200)
        (self.work / 'trimmed.mov').write_bytes(mp4((access_units(raw), 90000, 220, 2120)))
        self.invoke('extract', 'trimmed.mov', '-o', 'trimmed.thd')
        self.assertEqual((self.work / 'trimmed.thd').read_bytes(), raw)

    def test_carrier_roundtrip(self):
        source = Path(__file__).resolve().with_name("c_api_room.ec3")
        packed = json.loads(self.invoke("pack", "eac3", source, "room audio.iec", "--chunk-frames", "257"))
        self.invoke("streams", "pack", "eac3", source, "other.iec")
        path = self.work / "room audio.iec"
        self.assertEqual(path.read_bytes(), (self.work / "other.iec").read_bytes())
        report = json.loads(self.invoke("hdmi", "--inspect", path))["input"]
        self.assertEqual((report["source_channels"], report["source_rate_hz"]), (5, 48000))
        self.assertEqual((packed["bytes"], packed["bursts"]), (path.stat().st_size, report["periods"]))
        # The dispatcher must preserve the packer's exclusive-create failure.
        with self.assertRaises(subprocess.CalledProcessError):
            self.invoke("pack", "eac3", source, path)
        self.assertEqual(path.read_bytes(), (self.work / "other.iec").read_bytes())

    def test_stream_inspection(self):
        (self.work / "bed.mhas").write_bytes(mhas(config(19), *frames(19)))
        rows = [json.loads(line) for line in self.invoke("streams", "inspect", "mhas", "bed.mhas").splitlines()]
        self.assertEqual([row["type"] for row in rows], [6, 1, 2, 2])
        offset = 0
        for row in rows:
            self.assertEqual(row["offset"], offset)
            offset += row["bytes"]
        self.assertEqual(offset, (self.work / "bed.mhas").stat().st_size)

    def test_truehd_signals_and_indexed_reads(self):
        source = self.work / "signal file.thd"
        source.write_bytes(stream(3200))
        summary = json.loads(self.invoke("probe", source).splitlines()[-1])
        self.assertEqual((summary["nominal_samples"], summary["sample_rate"]), (3200, 48000))
        self.invoke("truehd", "decode", "--presentation", "3", source, "columns.s24le")
        expected = b"".join(b"".join((v << 14).to_bytes(3, "little", signed=True)
                                     for v in levels(i)) * 40 for i in range(80))
        self.assertEqual((self.work / "columns.s24le").read_bytes(), expected)
        (self.work / "ranges").write_text("3120 80\n35 72\n", encoding="ascii")
        self.invoke("truehd", "seek", "--presentation", "3", "--ranges", "ranges", source, "slice.f32le")
        selected = [*range(3120, 3200), *range(35, 107)]
        values = b"".join(struct.pack("<3f", *(v / 512 for v in levels(i // 40))) for i in selected)
        self.assertEqual((self.work / "slice.f32le").read_bytes(), values)

    def test_capabilities_and_render(self):
        caps = json.loads(self.invoke("capabilities", "--library-path"))
        self.assertTrue(Path(caps["library_path"]).is_file())
        self.assertTrue(caps["features"]["truehd_decode"])
        self.assertEqual(caps["truehd_fourth_rates"], [48000, 96000] if caps["abi_minor"] >= 110 else [48000])
        speaker_rates = [48000, 96000] if caps["abi_minor"] >= 111 else [48000]
        self.assertEqual(caps["truehd_speaker_rates"], speaker_rates if caps["features"]["truehd_render"] else [])
        self.assertIs(caps["truehd_binaural_head_poses"],
                      caps["abi_minor"] >= 106 and caps["features"]["truehd_binaural"])
        direct = caps["features"]["ac4_direct_objects"]
        self.assertIs(caps["features"]["ac4_direct_substreams"], caps["abi_minor"] >= 103 and direct)
        self.assertIs(caps["features"]["ac4_direct_slots"], caps["abi_minor"] >= 109 and direct)
        self.assertIs(caps["frame_render_query"], caps["abi_minor"] >= 135)
        self.assertIs(caps["scene_custom_array"], caps["abi_minor"] >= 135 and caps["features"]["scene_render"])
        self.assertIs(caps["ac4_main_dual_lfe"], caps["abi_minor"] >= 135 and caps["features"]["ac4_ajoc_main"])
        self.assertIs(caps["ac4_direct_dual_lfe"], caps["abi_minor"] >= 115 and direct)
        self.assertIs(caps["features"]["ac4_ajoc_slots"],
                      caps["abi_minor"] >= 109 and caps["features"]["ac4_ajoc_objects"])
        for family in ("direct", "ajoc"):
            self.assertIs(caps[f"ac4_{family}_wide_objects"],
                          caps["abi_minor"] >= 119 and caps["features"][f"ac4_{family}_slots"])
        self.assertIs(caps["features"]["ac4_distributed_beds"], caps["abi_minor"] >= 112 and direct)
        self.assertEqual("ac4_distributed_beds" in caps["unrecognized_features"], caps["abi_minor"] < 112)
        self.assertIs(caps["features"]["ac4_ajoc_substreams"],
                      caps["abi_minor"] >= 131 and caps["features"]["ac4_ajoc_group_timing"])
        self.assertEqual("ac4_ajoc_substreams" in caps["unrecognized_features"], caps["abi_minor"] < 131)
        self.assertIs(caps["features"]["ac4_main_groups"],
                      caps["abi_minor"] >= 133 and caps["features"]["ac4_ajoc_main"])
        self.assertEqual("ac4_main_groups" in caps["unrecognized_features"], caps["abi_minor"] < 133)
        self.assertIs(caps["truehd_external_filters"],
                      caps["abi_minor"] >= 134 and caps["features"]["truehd_binaural"])
        self.assertIs(caps["mpegh_fd_mae_hoa"], caps["abi_minor"] >= 133 and caps["features"]["mpegh_fd_hoa"])
        self.assertIs(caps["features"]["ac4_ajoc_main"],
                      caps["abi_minor"] >= 132 and caps["features"]["ac4_ajoc_substreams"])
        self.assertEqual("ac4_ajoc_main" in caps["unrecognized_features"], caps["abi_minor"] < 132)
        for feature in ("ac4_ajoc_slots", "ac4_direct_slots"):
            self.assertEqual(feature in caps["unrecognized_features"], caps["abi_minor"] < 109)
        self.assertEqual(caps["ac4_direct_object_substreams"],
                         "multiple" if caps["features"]["ac4_direct_substreams"] else "single" if direct else "unavailable")
        if caps["features"]["truehd_render"]:
            (self.work / "input.thd").write_bytes(stream(3200))
            self.invoke("truehd", "render", "--target", "5.1", "input.thd", "audio.f32le")
            raw = (self.work / "audio.f32le").read_bytes()
            self.assertEqual(len(raw), 3200 * 6 * 4)
            self.assertTrue(any(raw))


if __name__ == "__main__":
    tool = Path(sys.argv.pop(1)).resolve()
    unittest.main()
