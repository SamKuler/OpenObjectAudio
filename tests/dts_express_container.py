# SPDX-License-Identifier: Apache-2.0
"""DTS Express channel beds on standalone, Matroska and edited ISO BMFF clocks."""
from array import array
from dataclasses import replace
import json
from pathlib import Path
from struct import iter_unpack, pack, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, ebml, matroska_tracks, mkv_audio, wav_payload
from dts_express import bitrate_units, content, ecs_signals, embedded_unit, run, subwoofer, tonal, wide_mix, wrap
from dts_express_presentations import multiplex, programme_units, reordered
from dts_lbr_short_grid import envelope
from fixtures.dts_hd_file import aupr, programmes
from fixtures.dts_lbr_downmix import coefficients, stereo_pairs
from fixtures.dts_lbr_residual import chunk, le
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, mp4, pcm_track


OPTION = "--dts-native-express"
STEREO = "--dts-native-express-stereo"


def selection(stream, presentation, lfe_bits=None):
    args = ["--stream", str(stream)]
    if presentation is not None:
        args += ["--presentation", str(presentation)]
    if lfe_bits is not None:
        args += ["--lbr-lfe-bits", str(lfe_bits)]
    return args


def mkv_entry(channels, rate=48000, *, codec_delay_ns=None):
    header = mkv_audio(b"A_DTS", channels=channels, codec_delay_ns=codec_delay_ns)
    header = header.replace(ebml("6264", b"\x10"), ebml("6264", b"\x18"))
    return header.replace(pack(">d", 48000), pack(">d", rate))


def express(rate=48000, *, channels=2, flags=0x14, edits=()):
    code = {8000: 0, 12000: 10, 16000: 1, 22050: 5, 24000: 11, 32000: 2, 44100: 6, 48000: 12}[rate]
    groups = 15 if channels == 6 else 2
    extended = flags in (0x04, 0x0c)
    body = subwoofer(96 if extended else 64) + tonal(5) if channels == 6 else tonal(2)
    # Only the first AU carries ExSS static fields and LBR initialization.
    samples = tuple(wrap(body, groups=groups, sample_code=code, flags=flags, static=i == 0,
                         init=2 if i == 0 else i % 2) for i in range(6))
    # TS 102 114 Table E-2, construction 18. LBRDurationMod expands
    # the nominal sample count independently of the track timescale.
    duration = 1 if rate < 16000 else 2 if rate < 32000 else 3
    count = (512 << duration) * (3 if extended else 2) // 2
    ddts = pack(">IIIBIHB", rate, 0, 0, 24, duration << 30 | 18 << 25 | 31 << 18,
                groups, 0x40 if extended else 0)
    return Track(samples, count, rate, ddts, rate, edits, fourcc=b"dtse", waveforms=channels)


def movie(*tracks, legacy=False, **kwargs):
    # Reuse the sample tables and replace the descriptor slot in place.
    data, offsets = mp4(*tracks, sync=False, **kwargs)
    for track in tracks:
        if not track.udts:
            continue
        base = 44100 if track.rate in (22050, 44100) else 32000 if track.rate in (16000, 32000) else 48000
        config = box("free" if legacy else "ddts", track.udts)
        entry = box(track.fourcc.decode("ascii"), pack(">6xH8xHH4xI", 1, track.waveforms, 16, base << 16) + config)
        start = data.index(box("udts", track.udts)) - 36
        data[start:start+len(entry)] = entry
    return data, offsets


class ExpressContainers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        cls.caps = json.loads(subprocess.check_output([cli, "capabilities"]))

    def invoke(self, *args):
        out = subprocess.run(args, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, (args, out.stderr))
        return rows(out.stdout)

    def inspect(self, path, track, stream, offsets, *, presentation=None, lfe_bits=None):
        report = self.invoke(cli, "inspect", path, OPTION, *selection(stream, presentation, lfe_bits))
        self.assertEqual(report[0].get("lbr_lfe_bits_override"), lfe_bits)
        self.assertEqual((report[0]["stream"], report[0]["sample_rate"]), (stream, track.rate))
        self.assertEqual(report[0]["codec"], "dts_native_express_v1")
        frames = [row for row in report if row["type"] == "frame"]
        self.assertEqual([r["source_byte"] for r in frames], offsets)
        count = track.ticks * track.rate // track.clock
        for i, row in enumerate(frames):
            self.assertEqual((row["start_sample"], row["sample_count"]), (i * count, count))
            self.assertEqual((row["dts_profile"], row["compatibility_fallback"]), (8, False))
            self.assertEqual(row["signal_ids"], list(range(1, track.waveforms + 1)))
        if presentation is not None:
            self.assertEqual(report[0]["presentation"], presentation)
        return report[0]

    def render(self, path, target, rate, channels, *options, profile=OPTION):
        wave = self.work / "out.wav"
        self.invoke(cli, "render", path, profile, "--target", target, *options, "-o", wave, "--overwrite")
        data = wave.read_bytes()
        self.assertEqual(unpack_from("<HI", data, data.index(b"fmt ") + 10), (channels, rate))
        return wav_payload(wave)

    def compare(self, path, track, stream, windows, binaural=False, *, presentation=None, profile=OPTION,
                lfe_bits=None):
        raw = self.work / "source.dts"
        raw.write_bytes(b"".join(track.samples))
        channels = 2 if binaural else track.waveforms
        target = "binaural" if binaural else "5.1" if channels == 6 else "2.0"
        if binaural:
            full = self.render(raw, target, track.rate, channels)
        else:
            dest = self.work / "source.f32"
            self.invoke(streams, "decode", "dts-express", raw, dest)
            full = dest.read_bytes()
            dest.unlink()
        self.assertTrue(any(array("f", full)))
        self.assertEqual(len(full), len(track.samples) * track.ticks * track.rate // track.clock * 4 * channels)
        expected = b"".join(clip(full, a, b, channels) for a, b in windows)
        selected = selection(stream, presentation, lfe_bits)
        rendered = self.render(path, target, track.rate, channels, *selected, profile=profile)
        # An identity speaker mix can turn -0 into +0. Check every float,
        # then use the exact rendered bytes for random access.
        self.assertTrue(array("f", rendered) == array("f", expected),
                        "rendered PCM differs from the edited elementary stream")

        # Read backward across a cut twice, with a final partial AU.
        boundary = windows[0][1] - windows[0][0]
        cuts = [(len(expected) // (4 * channels) - 9, 9), (boundary - 20, 48), (0, 257), (boundary - 20, 48)]
        schedule = self.work / "slices.txt"
        schedule.write_text("".join(f"{start} {n}\n" for start, n in cuts), encoding="ascii")
        slices = self.render(path, target, track.rate, channels, *selected,
                             "--ranges", schedule, "--interval", "1024", profile=profile)
        self.assertEqual(slices, b"".join(clip(rendered, a, a + n, channels) for a, n in cuts))

    def test_lfe_precision(self):
        # The two assets have opposite declaration errors. A programme
        # selects one logical asset even as the ExSS descriptors swap.
        base = express(channels=6)
        payloads = [chunk(10, le(4096 | ((i % 2) << 15), 16) + le(52, 8) + le(4, 4) * 64) + tonal(5)
                    for i in range(6)]
        narrow = tuple(wrap(payload) for payload in payloads)
        frame = bytearray(wrap(content()))
        frame[36 + 10] &= ~1  # LBR 16, ExSS ceiling 24.
        wide = (bytes(frame),) * len(payloads)
        correct = (replace(base, samples=(wrap(content()),) * len(payloads)),
                   replace(base, samples=tuple(wrap(payload, depth=16) for payload in payloads)))

        def verify(path, index, stream, offsets, windows, *, binaural=False):
            bits = 16 if index == 1 else 24
            reference = correct[index or 0]
            self.reject_selection(path, stream, index)
            self.inspect(path, reference, stream, offsets, presentation=index, lfe_bits=bits)
            if self.caps["features"]["scene_render"]:
                self.compare(path, reference, stream, windows, presentation=index, lfe_bits=bits)
                if binaural and self.caps["dts_native_express_binaural_seek"]:
                    self.compare(path, reference, stream, windows, True, presentation=index, lfe_bits=bits)

        raw = self.work / "precision.dts"
        raw.write_bytes(b"".join(wide))
        verify(raw, None, 0, [i * len(wide[0]) for i in range(6)], [(0, 4096), (4096, 24576)])

        frames = tuple(multiplex(pair, order=(0, 1) if i % 2 else (1, 0))
                       for i, pair in enumerate(zip(narrow, wide)))
        offsets = [i * len(frames[0]) for i in range(6)]
        hd = self.work / "precision.dtshd"
        data, origin = programmes(b"".join(frames), [aupr(i, 6, 48000, 4096, 97, 23000, 15) for i in range(2)])
        hd.write_bytes(data)
        verify(hd, 1, 0, [origin + i for i in offsets], [(97, 4096), (4096, 23097)])

        mkv = self.work / "precision.mkv"
        mkv.write_bytes(matroska_tracks(
            [mkv_entry(1), mkv_entry(6, codec_delay_ns=125000)],
            [(1, 0, wrap(tonal(1), groups=1), 0),
             (2, 0, frames[:3], 120000000, "fixed", 256),
             (2, 256, frames[3:], -130000000, "ebml", 256)]))
        for index in (0, 1):
            verify(mkv, index, 1, offsets, [(6, 6528), (18528, 24576)])

        multi = replace(base, samples=frames, fourcc=b"dtsh", udts=base.udts[:-1] + b"\x80",
                        clock=90000, ticks=7680, edits=((361, 7201), (21304, 9803)))
        mp4 = self.work / "precision.mp4"
        for fragmented in (False, True):
            data, positions = movie(pcm_track(), multi, movie_clock=48000, fragmented=fragmented, fragment_size=2)
            mp4.write_bytes(data)
            verify(mp4, 1, 1, positions[1], [(193, 7394), (11363, 21166)], binaural=fragmented)

    def test_lfe_precision_scope(self):
        raw = self.work / "lfe-errors.dts"
        frame = wrap(content())
        raw.write_bytes(frame)
        for mode in ((), (STEREO,), ("--dts-native-auto",), (OPTION, "--segment", "0"),
                     (OPTION, "--segment", "all")):
            result = subprocess.run([cli, "inspect", raw, *mode, "--lbr-lfe-bits", "24"], capture_output=True)
            self.assertEqual(result.returncode, 2, (mode, result.stderr))
        self.reject_selection(raw, 0, None, 2, lfe_bits=20)
        self.reject_selection(raw, 0, None, lfe_bits=16)

        # A fixed width must survive a continuation without a sync header.
        # Even a range before a malformed AU requires a valid seek index.
        bad = bytes((10, 35, 0, 16, 52)) + bytes(32)
        first = bytearray(frame)
        first[36 + 10] &= ~1
        raw.write_bytes(first + wrap(bad + tonal(5), init=0, static=False))
        result = subprocess.run([cli, "inspect", raw, OPTION, "--lbr-lfe-bits", "24"], capture_output=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        diagnostic = json.loads(result.stderr.splitlines()[0])
        self.assertEqual((diagnostic["au"], diagnostic["sample"], diagnostic["byte"]), (1, 4096, len(first) + 36))
        if self.caps["features"]["scene_render"]:
            schedule = self.work / "before-error.txt"
            schedule.write_text("0 10\n", encoding="ascii")
            dest = self.work / "before-error.wav"
            result = subprocess.run([cli, "render", raw, OPTION, "--lbr-lfe-bits", "24",
                                     "--target", "5.1", "--ranges", schedule, "-o", dest], capture_output=True)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertFalse(dest.exists())

    def test_elementary_clocks(self):
        path = self.work / "stereo.dts"
        for rate in (8000, 12000, 16000, 22050, 24000, 32000, 44100, 48000):
            with self.subTest(rate=rate):
                track = express(rate)
                path.write_bytes(b"".join(track.samples))
                self.inspect(path, track, 0, [i * len(track.samples[0]) for i in range(len(track.samples))])
                if self.caps["features"]["scene_render"]:
                    self.compare(path, track, 0, [(0, track.ticks), (track.ticks, len(track.samples) * track.ticks)])

    def test_mp4_tracks_and_ranges(self):
        # Both use a 48 kHz movie clock. Only the second uses a 90 kHz media clock.
        full = express(channels=6, edits=((192, 7200), (9000, 14000)))
        longer = replace(express(flags=0x04), ticks=11520, clock=90000, edits=((600, 11700), (36000, 12500)))
        for fragmented in (False, True):
            data, positions = movie(pcm_track(), full, longer, movie_clock=48000, fragmented=fragmented, fragment_size=2)
            path = self.work / "multiple.mp4"
            path.write_bytes(data)
            catalog = self.invoke(cli, "tracks", path)
            for i, track, windows in ((1, full, [(192, 7392), (9000, 23000)]),
                                      (2, longer, [(320, 12020), (19200, 31700)])):
                with self.subTest(fragmented=fragmented, stream=i):
                    row = catalog[i]
                    self.assertTrue(row["codec_supported"], row)
                    self.assertEqual((row["stream"], row["channels"], row["dts_profile_option"]),
                                     (i, track.waveforms, OPTION))
                    self.inspect(path, track, i, positions[i])
                    if self.caps["features"]["scene_render"]:
                        self.compare(path, track, i, windows)
                    if fragmented and i == 2 and self.caps["dts_native_express_binaural_seek"]:
                        self.compare(path, track, i, windows, binaural=True)

    def test_legacy_dtse_base_clock(self):
        # Without ddts the sample entry can still carry the E.2.2.2 base
        # rate. Both edit starts fall halfway between decoded PCM samples.
        path = self.work / "legacy.mp4"
        edits = ((361, 7201), (9217, 9803))
        for reference, ends in ((express(16000), (2581, 7877)),
                                (express(22050, flags=0x08), (3489, 9112)),
                                (express(24000, flags=0x0c), (3781, 9510))):
            base = 2 * reference.rate
            track = replace(reference, clock=base, ticks=2 * reference.ticks, edits=edits)
            for fragmented in (False, True):
                with self.subTest(rate=reference.rate, fragmented=fragmented):
                    data, positions = movie(track, legacy=True, movie_clock=48000, fragmented=fragmented,
                                            fragment_size=2)
                    path.write_bytes(data)
                    row, = self.invoke(cli, "tracks", path)
                    self.assertTrue(row["codec_supported"], row)
                    self.assertEqual(row["sample_rate"], reference.rate)
                    head = self.inspect(path, reference, 0, positions[0])
                    self.assertEqual(head["time_base"], [1, base])
                    if self.caps["features"]["scene_render"]:
                        self.compare(path, reference, 0, [(181, ends[0]), (4609, ends[1])])

    def test_legacy_dtse_shared_asset(self):
        # Two presentations select one 24 kHz asset. Its 32 kHz ExSS
        # reference, 48 kHz sample entry and 96 kHz media clock differ.
        reference = express(24000, flags=0x0c)
        unit = multiplex((reference.samples[0],), masks=(1, 1), order=(0,), clock=0)
        track = replace(reference, samples=(unit,) * 6, clock=96000, ticks=12288,
                        edits=((361, 7201), (18433, 9803)))
        data, positions = movie(track, legacy=True, movie_clock=48000, fragmented=True, fragment_size=2)
        path = self.work / "shared.mp4"
        path.write_bytes(data)
        cuts = [(91, 3691), (4609, 9510)]
        self.check_programmes(path, (reference, reference), positions[0], (cuts, cuts), clock=96000)

    def test_legacy_dtse_clock_conflicts(self):
        # 3072 frames at 24 kHz span 4096 ExSS ticks at 32 kHz. The
        # sample entry uses 48 kHz, the ddts box would specify 24 kHz.
        path = self.work / "conflict.mp4"
        track = replace(express(24000, flags=0x0c), clock=48000, ticks=6144)
        for bad, legacy in ((replace(track, rate=32000), True),
                            (replace(track, ticks=3072), True),
                            (replace(track, udts=express(48000, flags=0x0c).udts), False)):
            with self.subTest(rate=bad.rate, ticks=bad.ticks, legacy=legacy):
                data, _ = movie(bad, legacy=legacy, fragmented=True, fragment_size=2)
                path.write_bytes(data)
                self.reject_selection(path, 0, None)

        mkv = self.work / "conflict.mkv"
        mkv.write_bytes(matroska_tracks([mkv_entry(2, 48000)], [(1, 0, track.samples, 0, "fixed", 768)]))
        self.reject_selection(mkv, 0, None)

    def test_type_iv_coded_tracks(self):
        # LBRDurationMod: 6144 samples at 48 kHz span 4096 ExSS ticks
        # at 32 kHz. Both the movie clock and the PCM clock differ.
        for track, carrier in ((express(44100), 176400), (express(48000, flags=0x04), 128000)):
            raw = self.work / "coded.dts"
            raw.write_bytes(b"".join(track.samples))
            mkv = self.work / "coded.mkv"
            mkv.write_bytes(matroska_tracks([mkv_entry(2, track.rate)], [
                (1, 0, track.samples, -3_000_000, "fixed", round(6000 * track.ticks / track.rate))]))
            choices = [(raw, ()), (mkv, ("--coded-stream", "0"))]
            for frag in (False, True):
                path = self.work / ("fragments.mp4" if frag else "edited.mp4")
                edited = replace(track, edits=((track.ticks, 200),))
                data, _ = movie(pcm_track(), edited, movie_clock=1000, fragmented=frag, fragment_size=2)
                path.write_bytes(data)
                choices.append((path, ("--coded-stream", "1")))
            for src, options in choices:
                dest = self.work / "coded.iec"
                report, = self.invoke(streams, "pack", "dts-hd-2ch", src, dest, *options, "--chunk-frames", "257")
                self.assertEqual((report["carrier_rate_hz"], report["carrier_frames"], report["access_units"]),
                                 (carrier, 16384 * len(track.samples), len(track.samples)))
                data = dest.read_bytes()
                dest.unlink()
                if src == raw:
                    expected = data
                else:
                    self.assertTrue(data == expected, src.name)

    def test_embedded_stereo_history(self):
        # Seek in extended and shared-band 5.1 streams and compare with direct coding
        # of each original channel, including the predictor at each cut.
        def units(data):
            return tuple(data[i:i + 4096] for i in range(0, len(data), 4096))

        for flags, profile, shared in ((0x0c, 0xc0, False), (0x10, 0xe0, True)):
            track = express(channels=6, flags=flags)
            ecs, direct = stereo_pairs(15, flags, wrap, subwoofer(track.ticks // 64),
                                       profile=profile, joint=True, shared=shared)
            path = self.work / "embedded.mp4"
            coded = replace(track, samples=units(ecs))
            data, offsets = movie(coded, movie_clock=48000, fragmented=True, fragment_size=2)
            path.write_bytes(data)
            self.inspect(path, coded, 0, offsets[0])
            if self.caps["features"]["scene_render"]:
                reference = replace(track, samples=units(direct))
                self.compare(path, reference, 0, [(0, track.ticks), (track.ticks, 3 * track.ticks)])

    def test_residual_profile_edits(self):
        samples = bitrate_units()
        edits = ((24573, 17000), (8187, 9600), (24573, 17000))
        track = replace(express(channels=6), samples=samples, edits=edits)
        path = self.work / "profiles.mp4"
        data, offsets = movie(track, movie_clock=48000, fragmented=True, fragment_size=2)
        path.write_bytes(data)
        self.inspect(path, track, 0, offsets[0])
        if self.caps["features"]["scene_render"]:
            reference = replace(track, samples=(samples[0],) * len(samples))
            self.compare(path, reference, 0, [(start, start + length) for start, length in edits])

    def test_authored_stereo_selection(self):
        self.assertTrue(self.caps["dts_native_express_stereo"])
        mix = embedded_unit()
        reference = express()
        selected = replace(express(channels=6, edits=((192, 7200), (9000, 14000))), samples=(mix,) * 6)
        for fragmented in (False, True):
            path = self.work / "authored.mp4"
            data, _ = movie(selected, movie_clock=48000, fragmented=fragmented, fragment_size=2)
            path.write_bytes(data)
            row, = self.invoke(cli, "tracks", path)
            self.assertEqual((row["channels"], row["dts_profile_option"], row["dts_embedded_stereo_option"]),
                             (6, OPTION, STEREO))
            info, *records = self.invoke(cli, "inspect", path, STEREO)
            self.assertEqual(info["codec"], "dts_native_express_stereo_v1")
            self.assertEqual([r["signal_ids"] for r in records if r["type"] == "frame"], [[1, 2]] * 6)
            windows = [(192, 7392), (9000, 23000)]
            if self.caps["features"]["scene_render"]:
                self.compare(path, reference, 0, windows, profile=STEREO)
            if fragmented and self.caps["dts_native_express_stereo_binaural_seek"]:
                self.compare(path, reference, 0, windows, binaural=True, profile=STEREO)

        # Only the second presentation carries the mix. The physical asset
        # order changes inside a single Matroska Block.
        frames = reordered((mix, wrap(content())))
        path = self.work / "authored.mkv"
        path.write_bytes(matroska_tracks([mkv_entry(6)], [(1, 0, frames, 10000000, "fixed", 256)]))
        row, = self.invoke(cli, "tracks", path)
        a, b = row["dts_presentations"]
        self.assertNotIn("dts_embedded_stereo_option", a)
        self.assertEqual(b["dts_embedded_stereo_option"], STEREO)
        if self.caps["features"]["scene_render"]:
            self.compare(path, replace(reference, samples=reference.samples[:3]), 0,
                         [(0, 4096), (4096, 12288 - 480)], presentation=1, profile=STEREO)
        result = subprocess.run([cli, "inspect", path, STEREO, "--presentation", "0"], capture_output=True)
        self.assertEqual(result.returncode, 1)

    def test_substitution_history(self):
        # V1.3.1 §9.5.7. Grid1-only pairs share the same noise before
        # scaling. Two scale steps halve the level, four quarter it.
        def grid(pair, scale):
            return chunk(48 + pair, envelope(scale) * 9 + "11" * 28)

        data = chunk(11, le(0, 7) * 2) + subwoofer() + grid(1, 42) + grid(2, 40) + grid(3, 38)
        samples = tuple(wrap(data, flags=0x34, init=i, static=i == 2) for i in (2, 1, 0, 1, 0, 1))
        reference = wrap(subwoofer() + grid(0, 42), groups=9)
        mono, lfe = zip(*iter_unpack("<2f", run(streams, reference * len(samples))[1]))
        bed = list(zip(*iter_unpack("<6f", run(streams, b"".join(samples))[1])))
        self.assertTrue(any(mono) and any(lfe))
        self.assertNotEqual(mono[:4096], mono[4096:8192])
        self.assertTrue(bed[3] == lfe)
        for channel, gain in ((0, 1), (1, 1), (2, 0.25), (4, 0.5), (5, 0.5)):
            self.assertTrue(bed[channel] == tuple(v * gain for v in mono), channel)

        if self.caps["features"]["scene_render"]:
            track = replace(express(channels=6), samples=samples, edits=((192, 7200), (9000, 14000)))
            path = self.work / "substitution.mp4"
            path.write_bytes(movie(track, movie_clock=48000, fragmented=True, fragment_size=2)[0])
            self.compare(path, track, 0, [(192, 7392), (9000, 23000)])

    def test_authored_stereo_only_usable_mix(self):
        path = self.work / "independent.mkv"
        mix = embedded_unit(surround=chunk(81, "0" * 8))
        path.write_bytes(matroska_tracks([mkv_entry(6)], [(1, 0, (mix,) * 3, 0, "fixed", 256)]))
        row, = self.invoke(cli, "tracks", path)
        self.assertTrue(row["codec_supported"])
        self.assertEqual((row["channels"], row["dts_profile_option"], row["dts_embedded_stereo_option"]),
                         (2, STEREO, STEREO))
        self.invoke(cli, "inspect", path, row["dts_profile_option"])
        self.assertEqual(subprocess.run([cli, "inspect", path, OPTION], capture_output=True).returncode, 1)

        damaged = mix[:-1] + bytes([mix[-1] ^ 1])
        path.write_bytes(matroska_tracks([mkv_entry(6)], [(1, 0, (damaged, mix, mix), 0, "fixed", 256)]))
        row, = self.invoke(cli, "tracks", path)
        self.assertFalse(row["codec_supported"])
        self.assertNotIn("dts_embedded_stereo_option", row)

    def test_wide_bed_authored_stereo(self):
        path = self.work / "wide.mkv"
        samples = tuple(wide_mix(0x84b, 7, init=i) for i in (2, 1, 0, 1, 0, 1))
        path.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, samples, -10000000, "fixed", 512)]))
        row, = self.invoke(cli, "tracks", path)
        self.assertEqual((row["channels"], row["dts_profile_option"], row["dts_embedded_stereo_option"]),
                         (2, STEREO, STEREO))
        self.reject_selection(path, 0, None)
        windows = [(480, 4096), (4096, 24576)]
        if self.caps["features"]["scene_render"]:
            self.compare(path, express(), 0, windows, profile=STEREO)
        if self.caps["dts_native_express_stereo_binaural_seek"]:
            self.compare(path, express(), 0, windows, binaural=True, profile=STEREO)

    def test_multichannel_ecs_presentation(self):
        data, bed, _ = ecs_signals()
        ecs = coefficients(5, 2, (7, 13, 41, 55), (8,))
        wide = wrap(ecs + data, groups=0x84b, flags=0x54, bitrate=512000)
        # Keep asset 1 across a descriptor reorder and a skipped AU.
        samples = reordered((wrap(content()), wide))
        path = self.work / "ecs.mkv"
        path.write_bytes(matroska_tracks([mkv_entry(8)], [(1, 0, samples, 0, "fixed", 256)]))
        dest = self.work / "ecs.f32"
        report, = self.invoke(streams, "decode", "dts-express", path, dest, "--presentation", "0",
                              "--coded-stream", "0", "--preroll", "1", "--lbr-source-order", "FL,FR,Lss,Rss,_,_,FC")
        self.assertEqual(report["asset_index"], 1)
        self.assertTrue(dest.read_bytes() == run(streams, bed * 3, preroll=1)[1])

    def test_laced_matroska(self):
        # 24 kHz / 3072 PCM samples per AU. The first lace holds two AUs.
        # Both 130 ms trims cross AU boundaries, once per Block.
        track = express(24000, flags=0x0c)
        a = track.samples
        blocks = [(1, 0, (a[0] + a[1], a[2]), -130000000, "ebml", 384),
                  (1, 384, a[3:], 130000000, "fixed", 384)]
        path = self.work / "laced.mkv"
        path.write_bytes(matroska_tracks([mkv_entry(2, track.rate)], blocks))
        row, = self.invoke(cli, "tracks", path)
        self.assertEqual((row["channels"], row["sample_rate"], row["dts_profile_option"]), (2, 24000, OPTION))
        self.inspect(path, track, 0, [i * len(a[0]) for i in range(6)])
        if self.caps["features"]["scene_render"]:
            self.compare(path, track, 0, [(3120, 9216), (9216, 15312)])

    def test_track_and_presentation_are_independent(self):
        stereo, surround = track = programme_units()
        frames = reordered(track)
        path = self.work / "programmes.mkv"
        path.write_bytes(matroska_tracks(
            [mkv_entry(1), mkv_entry(6)],
            [(1, 0, wrap(tonal(1), groups=1), 0), (2, 0, frames, 0, "fixed", 256)]))
        for index, unit in enumerate((surround, stereo)):
            output = self.work / f"mix{index}.f32"
            report, = self.invoke(streams, "decode", "dts-express", path, output,
                                  "--presentation", str(index), "--coded-stream", "1", "--preroll", "1")
            ref, pcm = run(streams, unit * 3, preroll=1)
            self.assertEqual(report["speakers"], ref["speakers"])
            self.assertEqual(output.read_bytes(), pcm)

    def reject_selection(self, path, stream, index, status=1, *, lfe_bits=None):
        args = [path, OPTION, *selection(stream, index, lfe_bits)]
        result = subprocess.run([cli, "inspect", *args], capture_output=True)
        self.assertEqual(result.returncode, status, (args, result.stderr))
        if self.caps["features"]["scene_render"]:
            target = self.work / "rejected.wav"
            result = subprocess.run([cli, "render", *args, "--target", "5.1", "-o", target],
                                    capture_output=True)
            self.assertEqual(result.returncode, status, (args, result.stderr))
            self.assertFalse(target.exists())

    def check_programmes(self, path, references, offsets, cuts, *, stream=0, clock=None, container_rate=48000):
        if clock:
            row = self.invoke(cli, "tracks", path)[stream]
            self.assertTrue(row["codec_supported"] and row["dts_presentation_required"], row)
            self.assertEqual((row["stream"], row["dts_profile_option"], row["channels"], row["sample_rate"]),
                             (stream, OPTION, None, container_rate))
            self.assertEqual([(p["presentation"], p["codec_supported"], p["sample_rate"], p["channels"], p["probe"])
                              for p in row["dts_presentations"]],
                             [(i, True, r.rate, r.waveforms, "first_access_unit") for i, r in enumerate(references)])
        self.reject_selection(path, stream, None)
        for index, (reference, windows) in enumerate(zip(references, cuts)):
            with self.subTest(path=path.name, presentation=index):
                head = self.inspect(path, reference, stream, offsets, presentation=index)
                self.assertEqual(head["time_base"], [1, clock or reference.rate])
                if clock:
                    self.assertEqual(head["container_sample_rate"], container_rate)
                if self.caps["features"]["scene_render"]:
                    self.compare(path, reference, stream, windows, presentation=index)

    def test_multirate_presentations(self):
        # The same 4096 ExSS ticks carry either 4096 or 2048 PCM frames.
        # Distinct gains expose whole-AU displacements in the PCM comparison.
        def scaled(channels, level):
            scales = chunk(14, le(level, 6) * 6)
            return scales + tonal(channels)[len(scales):]

        high = replace(express(channels=6), samples=tuple(
            wrap(subwoofer() + scaled(5, 37 - i)) for i in range(6)))
        low = replace(express(24000), samples=tuple(
            wrap(scaled(2, 32 + i), groups=2, sample_code=11) for i in range(6)))

        # Physical order flips on every AU. The programme IDs stay fixed.
        def frames_for(order):
            return tuple(multiplex(units, order=order if i % 2 == 0 else order[::-1])
                         for i, units in enumerate(zip(low.samples, high.samples)))

        frames = frames_for((1, 0))
        offsets = [i * len(frames[0]) for i in range(len(frames))]

        raw = self.work / "programmes.dts"
        raw.write_bytes(b"".join(frames))
        self.check_programmes(raw, (high, low), offsets,
                              ([(0, 4096), (4096, 24576)], [(0, 2048), (2048, 12288)]))
        self.reject_selection(raw, 0, 2)
        self.reject_selection(raw, 0, 8, status=2)

        # The track delay is six 48 kHz samples or three 24 kHz samples.
        # Both Block trims span more than one AU of their lace.
        mkv = self.work / "programmes.mkv"
        mkv.write_bytes(matroska_tracks(
            [mkv_entry(1), mkv_entry(6, codec_delay_ns=125000)],
            [(1, 0, wrap(tonal(1), groups=1), 0),
             (2, 0, frames[:3], 120000000, "fixed", 256),
             (2, 256, frames[3:], -130000000, "ebml", 256)]))
        self.check_programmes(mkv, (high, low), offsets,
                              ([(6, 6528), (18528, 24576)], [(3, 3264), (9264, 12288)]), stream=1, clock=1000)

        # TS 102 114 E.2.2.3.2. A multi-asset dtsh entry describes the first
        # physical asset. Edit starts use 90 kHz, durations use 48 kHz.
        cuts = ([(193, 7394), (11363, 21166)], [(97, 3697), (5682, 10583)])
        for fragmented, first, sequence in ((False, high, frames), (True, low, frames_for((0, 1)))):
            multi = replace(first, samples=sequence, fourcc=b"dtsh", udts=first.udts[:-1] + b"\x80",
                            clock=90000, ticks=7680, edits=((361, 7201), (21304, 9803)))
            path = self.work / ("fragmented.mp4" if fragmented else "programmes.mp4")
            data, positions = movie(pcm_track(), multi, movie_clock=48000, fragmented=fragmented, fragment_size=2)
            path.write_bytes(data)
            self.check_programmes(path, (high, low), positions[1], cuts,
                                  stream=1, clock=90000, container_rate=first.rate)
            if fragmented and self.caps["dts_native_express_binaural_seek"]:
                self.compare(path, high, 1, cuts[0], binaural=True, presentation=0)

            # Reject missing multi-asset signalling or a description of
            # the selected asset when it differs from the first on disk.
            invalid = first.udts if not fragmented else high.udts[:17] + multi.udts[17:]
            data, _ = movie(replace(multi, udts=invalid), movie_clock=48000, fragmented=fragmented)
            path.write_bytes(data)
            self.reject_selection(path, 0, 0)

    def test_presentation_failures_are_local(self):
        stereo, surround = programme_units()
        damaged = bytearray(surround)
        damaged[-1] ^= 1
        # 44.1 kHz would give the first asset a different AU duration.
        wrong_rate = wrap(content(), sample_code=6)
        path = self.work / "damaged.mkv"
        header = mkv_entry(6)
        for reason, bad in (("checksum", multiplex((stereo, damaged))),
                            ("first asset clock", multiplex((stereo, wrong_rate))),
                            ("mixed assets", multiplex((stereo, surround), masks=(3, 1)))):
            with self.subTest(reason=reason):
                path.write_bytes(matroska_tracks([header], [(1, 0, (bad,) * 3, 0, "fixed", 256)]))
                row, = self.invoke(cli, "tracks", path)
                self.assertTrue(row["codec_supported"] and row["dts_presentation_required"], row)
                invalid, valid = row["dts_presentations"]
                self.assertFalse(invalid["codec_supported"])
                self.assertTrue(invalid["diagnostic"]["message"])
                self.assertTrue(valid["codec_supported"])
                self.reject_selection(path, 0, 0)
                reference = replace(express(), samples=(stereo,) * 3)
                self.inspect(path, reference, 0, [0, len(bad), 2 * len(bad)], presentation=1)
                if self.caps["features"]["scene_render"]:
                    self.compare(path, reference, 0, [(0, 4096), (4096, 12288)], presentation=1)

        # A track clock matching neither asset cannot describe this stream.
        path.write_bytes(matroska_tracks([mkv_entry(6, 32000)], [(1, 0, reordered((stereo, surround)), 0, "fixed", 256)]))
        row, = self.invoke(cli, "tracks", path)
        self.assertFalse(row["codec_supported"])
        self.reject_selection(path, 0, 0)

        # Both assets have identical PCM and the first descriptor still
        # supplies presentation zero. A change of logical ID breaks continuity.
        raw = self.work / "changed.dts"
        pair = (surround, surround)
        raw.write_bytes(multiplex(pair) + multiplex(pair, masks=(1, 2), order=(0, 1)))
        self.reject_selection(raw, 0, 0)
        self.reject_selection(raw, 0, 0, lfe_bits=24)

    def test_rejects_misdeclared_tracks(self):
        track = express()
        path = self.work / "clocks.mp4"

        def flip(offset, mask):
            ddts = bytearray(track.udts)
            ddts[offset] ^= mask
            return replace(track, udts=bytes(ddts))

        # A valid ExSS directory alone cannot establish decoder support.
        corrupt = bytearray(track.samples[0])
        corrupt[-1] ^= 1
        variants = {
            "initialization": replace(track, samples=track.samples[1:]),
            "checksum": replace(track, samples=(bytes(corrupt), *track.samples[1:])),
            "fragment": replace(track, ticks=512),
            "rate": replace(track, udts=pack(">I", 24000) + track.udts[4:]),
            "duration": flip(13, 0x40),
            "construction": flip(13, 2),
            "lbr_modifier": flip(19, 0x40),
        }
        for fault, bad in variants.items():
            with self.subTest(fault=fault):
                data, _ = movie(track, bad, movie_clock=48000, fragmented=True, fragment_size=2)
                # The valid track has no ddts. Its clock comes from the ExSS.
                first = data.index(b"ddts")
                data[first:first+4] = b"free"
                path.write_bytes(data)
                good, invalid = self.invoke(cli, "tracks", path)
                self.assertTrue(good["codec_supported"], good)
                self.assertFalse(invalid["codec_supported"], invalid)
                self.assertNotIn("dts_profile_option", invalid)
                result = subprocess.run([cli, "inspect", path, OPTION, "--stream", "1"], capture_output=True)
                self.assertEqual(result.returncode, 1)


if __name__ == "__main__":
    cli, streams = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
