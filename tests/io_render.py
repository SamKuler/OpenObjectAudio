# SPDX-License-Identifier: Apache-2.0
"""Compare synchronous libooa_io renderers to the CLI on authored programmes."""
import argparse
from array import array
from functools import partial
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from ac4_mp4 import movie
from cli_tests import wav_payload
from dts_exss_external_mix import at_rate, output_length
from dts_hd_file import wrap
from dts_hd_markers import branch_points
from dts_hd_mp4_cli import hd
from dts_mix_host_cli import mp4 as mix_movie
from fixtures.ac4_associated import frame, mix_dsi
from fixtures.dts_embedded import alignment_parts, split
from fixtures.dts_hd_file import aupr, programmes
from fixtures.dts_mix import Direct, mix_au, stereo_mix, with_timecode
from python_wrapper_tests import preload_sanitizer


class FileRender(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        if args.fixture:
            cls.run_tool(args.fixture, cls.root)

    @classmethod
    def run_tool(cls, tool, *args):
        # Windows narrow argv uses the active code page. Keep fixture names relative
        # and pass the temporary directory through the wide process API.
        argv = [arg.relative_to(cls.root) if isinstance(arg, Path) else arg for arg in args]
        return subprocess.check_output([Path(tool).absolute(), *argv], cwd=cls.root)

    def decode(self, codec, source, *options):
        output = source.with_suffix(".f32")
        report = json.loads(self.run_tool(*streams, "decode", codec, source, output, *options))
        pcm = output.read_bytes()
        self.assertEqual(len(pcm), report["frames"] * report["channels"] * 4)
        return report, pcm

    def compare(self, kind, source, render, reference, roles, *external):
        output = self.root / f"{kind}-host.f32"
        self.run_tool(args.host, kind, source, output, *external)
        self.assertTrue(output.read_bytes() == reference, f"{kind} C callback PCM differs from CLI")

        # A retained block must still contain its original samples after the next callback and return.
        blocks = []
        self.assertIsNone(render(on_block=blocks.append))
        stride = len(roles) * 4
        start = 0
        for block in blocks:
            self.assertEqual((block.start_sample, block.sample_rate, block.roles), (start, 48000, roles))
            self.assertGreater(block.frames, 0)
            stop = start + block.frames
            self.assertTrue(block.pcm.tobytes() == reference[start * stride:stop * stride],
                            f"{kind} Python callback PCM differs at block starting {start}")
            start = stop
        self.assertEqual(start * stride, len(reference))

        def cancel(block):
            calls.append(block.start_sample)
            return False

        calls = []
        with self.assertRaises(ooa.Error) as caught:
            render(on_block=cancel)
        self.assertEqual((caught.exception.status, calls), (-1000, [0]))

    def test_ac4_switches_and_truncated_tail(self):
        if not args.ac4:
            self.skipTest("needs AC-4 ASF")
        source = self.root / "associated.ac4"
        units = [frame(i, main_mode=4, identifier=7, independent=i % 3 == 0, swap_slots=i >= 3)
                 for i in range(6)]
        source.write_bytes(b"".join(units))
        report, pcm = self.decode("ac4-mix", source, "--presentation-id", "7", "--preroll", "1",
                                  "--mix", "main", "--mix-switch", "2:associated,4:combined",
                                  "--associated-gain", "-6")
        self.assertEqual(report["speakers"], ["L", "R", "C", "Ls", "Rs", "LFE"])
        self.assertEqual(report["frames"], 5 * 2048)
        # The mono commentary alone occupies centre on transmission AUs 2 and 3.
        solo = array("f", pcm)[2048 * 6:3 * 2048 * 6]
        self.assertEqual([i for i in range(6) if any(solo[i::6])], [2])
        render = partial(lib.ac4_mix, source, presentation_id=7, preroll=1, mode="main",
                         switches=((2, "associated"), (4, "combined")), associated_gain_db=-6)
        self.compare("ac4", source, render, pcm, (0, 1, 2, 4, 5, 3))

        source.write_bytes(b"".join(units)[:-1])
        prefix = []
        with self.assertRaises(ooa.Error) as caught:
            render(on_block=prefix.append)
        self.assertEqual((caught.exception.status, caught.exception.diagnostic["byte"]),
                         (-7, sum(map(len, units[:-1]))))
        delivered = b"".join(block.pcm.tobytes() for block in prefix)
        self.assertTrue(delivered == pcm[:-2048 * 6 * 4], "truncation changed a complete AC-4 interval")

    def test_ac4_movie_edit_and_callback_exception(self):
        if not args.ac4:
            self.skipTest("needs AC-4 ASF")
        # Twenty samples spanning the transition to commentary at 30000/1001 fps.
        packets = [frame(i, index=3, identifier=7, swap_slots=i == 1)[4:] for i in range(2)]
        source = self.root / "movie.mp4"
        cut = (100, 7990)
        source.write_bytes(movie(packets, [8008] * 2, dsi=mix_dsi(3), edits=[cut])[0])
        options = ("--presentation", "0", "--coded-stream", "1", "--timeline", "movie",
                   "--mix-switch", "1:associated")
        _, pcm = self.decode("ac4-mix", source, *options)
        render = partial(lib.ac4_mix, source, presentation_index=0, stream=1, movie_time=True,
                         switches=((1, "associated"),))
        result = render()
        self.assertEqual((result.start_sample, result.frames, result.roles), (0, 20, (0, 1)))
        self.assertEqual(result.pcm.tobytes(), pcm)
        failure = RuntimeError("sink")

        def fail(block):
            raise failure

        with self.assertRaises(RuntimeError) as caught:
            render(on_block=fail)
        self.assertIs(caught.exception, failure)

        # A seekable CLI output can repeat the interval. A sequential sink rejects the
        # whole schedule before the first block, including the intervening empty edit.
        repeated = self.root / "repeat-edit.mp4"
        repeated.write_bytes(movie(packets, [8008] * 2, dsi=mix_dsi(3), edits=[cut, (15, -1), cut])[0])
        _, twice = self.decode("ac4-mix", repeated, *options)
        self.assertEqual(twice, pcm + bytes(3 * 2 * 4) + pcm)
        blocks = []
        with self.assertRaises(ooa.Error) as caught:
            lib.ac4_mix(repeated, stream=1, movie_time=True, on_block=blocks.append)
        self.assertEqual((caught.exception.status, blocks), (-4, []))

    def test_dts_external(self):
        if not args.fixture:
            self.skipTest("needs DTS mix")
        cores = hd(self.root / "core-varying.dts").samples
        surround = [split(au)[0] for au in hd(self.root / "fixed.dts").samples]
        source, external = self.root / "main.dts", self.root / "extra.dts"
        source.write_bytes(b"".join(mix_au(pair, (None, Direct(61)), channels=(6, 2), layouts=(2, 15),
                                           drc=(103, 139)) for pair in zip(surround, cores)) * 2)
        extra = [at_rate(core, 44100) for core in cores]
        external.write_bytes(b"".join(mix_au(pair, (None, Direct(61)), clock=44100, masks=(1, 3))
                                     for pair in zip(extra, reversed(extra))))
        report, pcm = self.decode("dts-mix", source, "--presentation", "0", "--preroll", "1",
                                  "--mix-drc", "37", "--external", external, "--external-presentation", "1")
        self.assertEqual(report["speakers"], ["FL", "FR", "FC", "LFE", "Ls", "Rs"])
        render = partial(lib.dts_mix, source, preroll=1, drc_percent=37)
        combined = partial(render, external_path=external, external_presentation=1)
        self.compare("dts", source, combined, pcm, (0, 1, 2, 3, 4, 5), external)

        # Three 512-sample AUs at 44.1 kHz run out during the third audible 48 kHz AU.
        end = output_length(3 * 512, 44100, 48000) - 512
        mixed, main = array("f", pcm), render().pcm
        self.assertEqual(len(mixed), 5 * 512 * 6)
        self.assertEqual([i for i in range(6) if mixed[i::6] != main[i::6]], [0, 1])
        self.assertTrue(mixed[end * 6:] == main[end * 6:])
        self.assertNotEqual(mixed[(end - 1) * 6:end * 6], main[(end - 1) * 6:end * 6])

        broken = self.root / "extra.dtshd"
        broken.write_bytes(b"DTSHDHDR")
        blocks = []
        with self.assertRaises(ooa.Error) as caught:
            combined(external_path=broken, on_block=blocks.append)
        self.assertEqual((caught.exception.status, caught.exception.diagnostic["byte"], blocks), (-7, 8, []))

    def test_dts_coded_track(self):
        if not args.fixture:
            self.skipTest("needs DTS mix")
        # File dts_mix selects the coded stream. An edit that replays the
        # final AU and visits preroll must leave this sequence unchanged.
        units = stereo_mix(hd(self.root / "core-varying.dts").samples)
        source, track = self.root / "coded.dts", self.root / "coded.mp4"
        source.write_bytes(b"".join(units))
        track.write_bytes(mix_movie(units, ((1024, 512), (300, 400), (1024, 512)), fragmented=True)[0])
        report, pcm = self.decode("dts-mix", source, "--presentation", "0", "--preroll", "1")
        self.assertEqual(report["frames"], (len(units) - 1) * 512)
        render = partial(lib.dts_mix, track, stream=1, preroll=1)
        self.compare("dts-track", track, render, pcm, (0, 1))

    def test_dts_branch(self):
        if not (args.cli and args.fixture):
            self.skipTest("needs DTS branch rendering")
        # BRANCHPT entries 0 and 1 are in reverse time order. Play the tail, then jump back.
        raw = self.root / "repeat.dts"
        raw.write_bytes((self.root / "ma-96000.dts").read_bytes() * 2)
        source = self.root / "edited.dtshd"
        # The 96 kHz MA edit [1073, 5473) maps to [537, 2737) on the selected Core clock.
        data, _ = wrap(raw.read_bytes(), rate=96000, block=1024, length=4400, delay=1073)
        source.write_bytes(data + branch_points([4, 2]))
        path, wav = self.root / "segments.txt", self.root / "branch.wav"
        path.write_text("0 end\nstart 1\n1 0\n", encoding="ascii")
        self.run_tool(args.cli, "render", source, "--dts-native-core", "--target", "2.0",
                      "--branch-path", path, "-o", wav)
        pcm = wav_payload(wav)
        _, coded = self.decode("dts-core", raw)
        cut = 4 * 512
        self.assertTrue(any(pcm) and pcm == coded[cut * 8:2737 * 8] + coded[537 * 8:cut * 8])
        render = partial(lib.dts_branch, source, profile="native_core_v1", layout="2.0")
        sequence = ((0, "end"), ("start", 1), (1, 0))
        self.compare("branch", source, partial(render, branches=sequence), pcm, (0, 1))

        # Invalid second segment: the first segment must not have been delivered.
        blocks = []
        with self.assertRaises(ooa.Error) as caught:
            render(branches=(("start", 1), (1, 2)), on_block=blocks.append)
        self.assertEqual((caught.exception.status, blocks), (-2, []))

    def test_dts_branch_core_return(self):
        if not (args.cli and args.fixture):
            self.skipTest("needs DTS branch rendering")
        # ID 0 is a continuous, split Core. Play its return twice, with
        # the earlier portion in between. Each visit starts on the same
        # sample of the original coded timeline, including the QMF tail.
        cores = hd(self.root / "core-varying.dts", repeat=2).samples
        other = cores[1:] + cores[:1]
        parts = alignment_parts(cores, 2, kind=19, mix=True)
        masks = (5, 5, 6, 6, 5, 5)
        source = self.root / "return.dtshd"
        delay = 17
        n = len(cores) * 512 - 39

        def write(parts, *, last_stamp=5 * 512):
            units = [mix_au((stem, b, b), (None, None, Direct(0, secondary=False)),
                            masks=(mask,)) for stem, b, mask in zip(parts, other, masks)]
            units[4] = with_timecode(units[4], 4 * 512)
            units[5] = with_timecode(units[5], last_stamp)
            header = aupr(0, len(cores), 48000, 512, delay, n)
            data, start = programmes(b"".join(units), [header], metadata=branch_points([4]))
            source.write_bytes(data)
            return start + sum(map(len, units[:4]))

        def reference(name, units):
            path = self.root / name
            path.write_bytes(b"".join(units))
            return self.decode("dts-core", path)[1]

        write(parts)
        render = partial(lib.dts_branch, source, layout="2.0", profile="native_exss_mix_v1")
        a, b = reference("first.dts", cores), reference("second.dts", other)
        cut = 2 * 512 * 8
        full = a[:cut] + b[cut:2 * cut] + a[2 * cut:(delay + n) * 8]
        expected = full[2 * cut:] + full[delay * 8:]
        result = render(branches=((0, "end"), ("start", 0), (0, "end")))
        self.assertEqual((result.sample_rate, result.frames, result.roles), (48000, len(expected) // 8, (0, 1)))
        self.assertTrue(result.pcm.tobytes() == expected)

        # Lose the inactive frame's continuation, or skip one interval
        # during the resumed frame. Neither path can publish a prefix.
        for stems, last in (((*parts[:3], parts[2], *parts[4:]), 5 * 512), (parts, 6 * 512)):
            reentry = write(stems, last_stamp=last)
            blocks = []
            with self.assertRaises(ooa.Error) as caught:
                render(branches=(("start", 0), (0, "end")), on_block=blocks.append)
            self.assertEqual((caught.exception.status, caught.exception.diagnostic["byte"], blocks), (-4, reentry, []))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("library")
    parser.add_argument("python_dir")
    parser.add_argument("host")
    parser.add_argument("streams")
    parser.add_argument("--ac4", action="store_true")
    parser.add_argument("--fixture")
    parser.add_argument("--cli")
    args, rest = parser.parse_known_args()
    streams = [args.streams]
    if Path(args.streams).stem.lower() == "ooa":
        streams.append("streams")
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa

    lib = ooa.Library(args.library)
    unittest.main(argv=[__file__, *rest])
