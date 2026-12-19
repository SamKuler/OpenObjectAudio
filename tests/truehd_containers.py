# SPDX-License-Identifier: Apache-2.0
"""Self-authored TrueHD in Matroska and MP4, checked on the audible sample clock."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, ebml, full, matroska_tracks, mkv_audio, mkv_block, words
from truehd_eight import pcm, surround
from truehd_fourth import THREE, evolution, fourth, minor
from truehd_pcm import AU_FRAMES
from truehd_render import FRAME_BYTES_51, RAMP_64, RenderCase, points, timeline


def access_units(data):
    units = []
    while data:
        size = 2 * (int.from_bytes(data[:2], 'big') & 0xfff)
        assert 4 <= size <= len(data)
        units.append(data[:size])
        data = data[size:]
    return units


def edit_list(*edits, version=0):
    """Pairs of media start ticks and movie duration ticks, at unit speed."""
    fmt = '>QqI' if version else '>IiI'
    rows = b''.join(struct.pack(fmt, duration, start, 65536) for start, duration in edits)
    return box('elst', words(version << 24, len(edits)) + rows)


def mp4(*tracks, movie_clock=48000, elst=None, rate=48000, channels=8):
    """One chunk per mlpa track. Starts in PCM frames, extents in movie ticks."""
    ftyp = box('ftyp', b'isom' + words(0) + b'isomiso6dby1')
    matrix = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    duration = max(extent for _, _, _, extent in tracks)
    movie = full('mvhd', words(0, 0, movie_clock, duration, 65536) + b'\x01\x00' + bytes(10)
                 + matrix + bytes(24) + words(len(tracks) + 1))
    handler = full('hdlr', words(0) + b'soun' + bytes(12) + b'audio\0')
    dref = full('dref', words(1) + box('url ', words(1)))
    payload = bytearray()
    for index, (samples, clock, start, extent) in enumerate(tracks, 1):
        ticks = [round(i * AU_FRAMES[rate] * clock / rate) for i in range(len(samples) + 1)]
        tkhd = box('tkhd', words(7, 0, 0, index, 0, extent) + bytes(12)
                   + b'\x01\x00\x00\x00' + matrix + bytes(8))
        edit = elst if start is None else edit_list((start * clock // rate, extent))
        edits = box('edts', edit) if edit else b''
        mdhd = full('mdhd', words(0, 0, clock, ticks[-1], 0))
        # mlpa carries a 32-bit integer sample rate. dmlp copies format_info
        # and the 15-bit peak rate from the first major sync.
        head = samples[0]
        peak = int.from_bytes(head[18:20], 'big') & 0x7fff
        dmlp = box('dmlp', head[8:12] + struct.pack('>H', peak << 1) + bytes(4))
        entry = bytes(6) + b'\x00\x01' + bytes(8) + struct.pack('>HHII', channels, 16, 0, rate)
        stsd = full('stsd', words(1) + box('mlpa', entry + dmlp))
        sync = [i for i, au in enumerate(samples, 1) if au[4:8] == bytes.fromhex('f8726fba')]
        stss = full('stss', words(len(sync), *sync))
        stts = full('stts', words(len(samples)) + b''.join(words(1, b-a) for a, b in zip(ticks, ticks[1:])))
        stsc = full('stsc', words(1, 1, len(samples), 1))
        stsz = full('stsz', words(0, len(samples), *map(len, samples)))
        stco = full('stco', words(1, len(ftyp) + 8 + len(payload)))
        stbl = box('stbl', stsd + stts + stss + stsc + stsz + stco)
        minf = box('minf', full('smhd', words(0)) + box('dinf', dref) + stbl)
        movie += box('trak', tkhd + edits + box('mdia', mdhd + handler + minf))
        payload.extend(b''.join(samples))
    return ftyp + box('mdat', payload) + box('moov', movie)


def audible(raw, spans, stride):
    """Join source ranges (begin, end). An integer span is that many silent frames."""
    return b''.join(bytes(span * stride) if isinstance(span, int) else raw[span[0]*stride:span[1]*stride]
                    for span in spans)


def matroska(*blocks, delay=None):
    track = mkv_audio(b'A_TRUEHD', channels=8, codec_delay_ns=delay)
    return matroska_tracks([track], ((1, *block) for block in blocks))


def segmented_track(first):
    """Nine AUs with a short tail, a 41 ms PTS jump, then a new zero-origin stream."""
    # One millisecond per 40 frames accumulates 7/6 ticks by AU 7. The
    # duplicate timestamp on AU 8 brings the residual back to 2/6.
    blocks = [(min(i, 7), au, 0) for i, au in enumerate(first)]
    second = [fourth(THREE, 0, values=(32, 64, 16), steps=(14,) * 3,
                     extra=evolution(points('R', timing=RAMP_64), 0))]
    second += [minor(i, (32, 64 + i, 16)) for i in range(1, 14)]
    blocks += [(48, b''.join(second[:4]), -1_000_000), (51, second[4:10], 2_000_000, 'xiph', 5),
               (56, b''.join(second[10:]), 0)]
    return matroska(*blocks, delay=2_000_000), b''.join(second)


class ContainerTests(RenderCase):
    def setUp(self):
        self.raw = timeline(last_extra=evolution(points('L', timing=RAMP_64), 16))
        self.aus = access_units(self.raw)
        # The final AU carries seven samples of end padding. Reference the
        # authored slot values directly and compare the speaker mix bitwise
        # to the elementary stream whose ramps are tested in truehd_render.
        signals = pcm([(64 << 14, -96 << 14, (32 + i // 40) << 14) for i in range(353)])
        self.references = [
            ((self.exe, '--target', '5.1'), self.render(self.raw), FRAME_BYTES_51),
            ((self.decoder, '--presentation', '3'), signals, 9),
        ]

    def check_tool(self, data, command, expected):
        with tempfile.TemporaryDirectory() as tmp:
            source, output = Path(tmp) / 'input', Path(tmp) / 'output'
            source.write_bytes(data)
            result = subprocess.run([*command, source, output], capture_output=True, text=True)
            if expected is None:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(output.exists())
            else:
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output.read_bytes(), expected)

    def check(self, data, spans, *options):
        """Spans are half-open ranges on the original timeline, or counts of
        silent frames. None means rejection."""
        for command, raw, stride in self.references:
            with self.subTest(tool=command[0], options=options, spans=spans):
                expected = None if spans is None else audible(raw, spans, stride)
                self.check_tool(data, [*command, *options], expected)

    def test_probe_stream_coordinates(self):
        both = mp4((self.aus, 48000, 0, 353), (self.aus, 90000, 72, 264))
        mkv = matroska((0, self.aus[:6], -2_000_000, 'ebml', 5), (5, b''.join(self.aus[6:]), 0))
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'input'
            for data, index in ((both, 1), (mkv, 0)):
                source.write_bytes(data)
                lines = subprocess.check_output([self.probe, '--stream', str(index), '--units',
                                                 '--embedded-oamd', source])
                rows = [json.loads(line) for line in lines.splitlines()]
                summary = rows[-1]
                self.assertEqual((summary['stream'], summary['byte_coordinates']), (index, 'elementary'))
                self.assertEqual((summary['access_units'], summary['bytes'], summary['nominal_samples']),
                                 (9, len(self.raw), 360))
                self.assertEqual([r['begin_sample'] for r in rows if r['type'] == 'embedded_oamd_update'],
                                 [65520 + i for i in (55, 87, 336)])

    def test_matroska_packets(self):
        # Sub-millisecond AUs can have identical packet timestamps.
        units = self.aus
        self.check(matroska(*[(round(i * 40 / 48), au, 0) for i, au in enumerate(units)]), [(0, 353)])
        self.check(matroska((0, b''.join(units[:6]), 0), (5, b''.join(units[6:]), 0)), [(0, 353)])

    def test_matroska_clock_jump(self):
        # At AU 6, 6 ms is one full tick late. At AU 7, 7 ms is 7/6
        # ticks late even though each timestamp advances by at most one.
        for stamp, spans in ((6, [(0, 353)]), (7, None)):
            times = [0, 1, 2, 3, 4, 5, 6, stamp, 7]
            self.check(matroska(*[(t, au, 0) for t, au in zip(times, self.aus)]), spans)
        # A millisecond clock can map two AUs to one timestamp. A genuine
        # gap or reversal in a later Block cannot be concatenated silently.
        for jump in (40, -5):
            stamps = [round(i * 40 / 48) + (jump if i >= 6 else 0) for i in range(len(self.aus))]
            stream = matroska(*[(t, au, 0) for t, au in zip(stamps, self.aus)])
            self.check(stream, None, '--frames', '1')

    def test_matroska_segments(self):
        data, second = segmented_track(self.aus)
        # CodecDelay removes 96 frames from the track head only. The second
        # segment has its own leading cut and a 96-frame cut across three laces.
        self.check(data, None, '--frames', '1')
        self.check(data, [(96, 353)], '--segment', '0')
        self.check(data, None, '--segment', '2')
        slots = pcm([(32 << 14, (64 + i//40) << 14, 16 << 14) for i in range(560)])
        for command, raw, stride in [([self.exe, '--target', '5.1'], self.render(second), FRAME_BYTES_51),
                                     ([self.decoder, '--presentation', '3'], slots, 9)]:
            with self.subTest(tool=command[0]):
                selection = [*command, '--stream', '0', '--segment', '1']
                self.check_tool(data, selection, raw[48*stride:304*stride] + raw[400*stride:])
                self.check_tool(data, [*selection, '--start-sample', '253', '--frames', '6'],
                                raw[301*stride:304*stride] + raw[400*stride:403*stride])

    def test_matroska_segment_coordinates(self):
        data, second = segmented_track(self.aus)
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'segments.mkv'
            source.write_bytes(data)
            # The cluster starts at 125 ms. CodecDelay shifts both PTS
            # origins by two ticks. Each FBA byte coordinate starts at zero.
            for index, pts, raw, n, clock in ((0, 123, self.raw, 9, 65520), (1, 171, second, 14, 0)):
                lines = subprocess.check_output([self.probe, '--segment', str(index), '--units', source])
                rows = [json.loads(line) for line in lines.splitlines()]
                summary = rows[-1]
                self.assertEqual((summary['segment'], summary['segment_pts'], summary['time_base']),
                                 (index, pts, [1, 1000]))
                self.assertEqual((summary['bytes'], summary['access_units']), (len(raw), n))
                self.assertEqual((rows[0]['offset'], rows[0]['output_sample']), (0, clock))

    def test_invalid_segment_boundaries(self):
        values = (32, 64, 16)
        first = fourth(THREE, 0, values=values)
        cases = {
            'minor': (first, 41, minor(1, values)),
            'continuous major': (first, 41, fourth(THREE, 0, time=40)),
            'nonzero origin': (first, 41, fourth(THREE, 0, time=256)),
            'natural clock wrap': (fourth(THREE, 0, time=65536 - 40), 41, first),
            'previous check': (first, 41, fourth(THREE, 0, check=1)),
            'backwards timestamp': (first, -40, first),
        }
        for name, (head, ms, tail) in cases.items():
            with self.subTest(case=name):
                data = matroska((0, head, 0), (ms, tail, 0))
                self.check_tool(data, [self.decoder, '--presentation', '3', '--segment', '0'], None)
        self.check(mp4((self.aus, 48000, None, 360)), None, '--segment', '0')
        self.check(self.raw, None, '--segment', '0')

    def test_missing_au_at_clock_wrap(self):
        # After a dropped AU, the next major sync has zero timing and
        # zero previous checks. The PTS gap still fits the missing 40 frames.
        blocks = [(i, fourth(THREE, 0, time=t), 0) for i, t in enumerate((65456, 65496, 0))]
        command = [self.decoder, '--presentation', '3', '--segment', '0']
        self.check_tool(matroska(*blocks), command, pcm([(1, 2, 3)] * 120))
        # Five more wraps also align to whole 40-frame AUs. A 3 ms
        # timestamp lies outside both possible intervals.
        for ms in (2, 6828):
            self.check_tool(matroska(blocks[0], (ms, blocks[2][1], 0)), command, None)
        self.check_tool(matroska(blocks[0], (3, blocks[2][1], 0)), command, pcm([(1, 2, 3)] * 40))

    def test_segment_error_isolation(self):
        # The next segment's first AU establishes the boundary. Damage
        # after that AU affects only reads of the next segment.
        first = fourth(THREE, 0, values=(3, 7, 1))
        head = fourth(THREE, 0, values=(1, 2, 3))
        tail = minor(1, (11, 12, 13))
        broken = tail[:16]
        cases = {
            'later AU in packet': [(51, head + broken, 0)],
            'later lace': [(51, [head, broken], 0, 'xiph', 2)],
            'next Block': [(51, head, 0), (52, broken, 0)],
            'invalid padding': [(51, head, 2_000_000), (52, tail, 0)],
        }
        command = [self.decoder, '--presentation', '3', '--segment']
        for name, blocks in cases.items():
            with self.subTest(case=name):
                data = matroska((0, first, 0), *blocks)
                self.check_tool(data, [*command, '0'], pcm([(3, 7, 1)] * 40))
                self.check_tool(data, [*command, '1'], None)
        damaged = matroska((0, first, 0), (51, head[:-2], 0))
        self.check_tool(damaged, [*command, '0'], None)
        # The first block's impossible padding has no bearing on segment 1.
        earlier = matroska((0, first, 2_000_000), (51, head, 0), (52, tail, 0))
        self.check_tool(earlier, [*command, '0'], None)
        self.check_tool(earlier, [*command, '1'], pcm([(1, 2, 3)] * 40 + [(11, 12, 13)] * 40))

    def test_track_rate_disagrees_with_major_sync(self):
        # 44.1 and 48 kHz both use 40-frame AUs. Packet counts still match.
        audio = surround()
        movie = bytearray(mp4(([audio], 44100, None, 40), movie_clock=44100, rate=44100))
        movie[movie.index(b'dmlp') + 4] |= 0x80
        mkv = matroska((0, audio, 0)).replace(struct.pack('>d', 48000), struct.pack('>d', 44100), 1)
        for name, data in (('mp4', movie), ('mkv', mkv)):
            with self.subTest(container=name):
                self.check_tool(data, [self.decoder, '--presentation', '2', '--frames', '1'], None)

    def test_matroska_selection(self):
        video = ebml('83', b'\x01') + ebml('86', b'V_VP8') + ebml('e0', ebml('b0', b'\x10') + ebml('ba', b'\x10'))
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        self.check(matroska_tracks([mkv_audio(b'A_PCM/INT/LIT')], [(1, 0, bytes(720), 0)]), None)
        single = matroska_tracks([video, audio], [(2, 0, self.raw, 0)])
        self.check(single, [(0, 353)])
        both = matroska_tracks([video, audio, audio], [(2, 0, surround(), 0), (3, 0, self.raw, -2_000_000)])
        self.check(both, None)
        self.check(both, None, '--stream', '0')
        self.check(both, None, '--stream', '3')
        self.check(both, [(96, 353)], '--stream', '2')
        self.check_tool(both, [self.decoder, '--stream', '1'], pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 40))

    def test_unselected_track_lacing_error(self):
        # Change a fixed lace count from two to three after a valid prefix.
        # Its payload then cannot divide evenly. Track 2 remains intact.
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        pair = self.aus[3:5]
        blocks = [(1, 0, b''.join(self.aus[:3]), 0), (1, 3, pair, 0, 'fixed', 2), (2, 3, self.raw, 0)]
        data = bytearray(matroska_tracks([audio, audio], blocks))
        data[data.index(mkv_block(1, 3, pair, 'fixed')) + 4] = 2
        self.check(data, None, '--stream', '0')
        self.check(data, [(0, 353)], '--stream', '1')

    def test_matroska_laces(self):
        # 2 ms spans two full AUs and part of a third. Each BlockGroup
        # carries one cut, regardless of how many packets it produces.
        units = self.aus
        for mode in ('xiph', 'ebml'):
            with self.subTest(lacing=mode):
                for pad, spans in ((2, [(0, 144), (240, 353)]), (-2, [(96, 353)])):
                    data = matroska((0, units[:6], pad * 1_000_000, mode, 5), (5, b''.join(units[6:]), 0))
                    self.check(data, spans)
        for pad, spans in ((2, [(0, 224), (320, 353)]), (-2, [(0, 120), (216, 353)])):
            data = matroska((0, b''.join(units[:3]), 0), (3, units[3:8], pad * 1_000_000, 'fixed', 4),
                            (7, units[8], 0))
            self.check(data, spans)

    def test_matroska_delay_and_adjacent_cuts(self):
        # CodecDelay and negative DiscardPadding overlap at the head.
        units = self.aus
        data = matroska((0, units[:6], -1_000_000, 'ebml', 5), (5, b''.join(units[6:]), 0), delay=2_000_000)
        self.check(data, [(96, 353)])
        # The range crosses a hole between two blocks, while both ramps
        # continue advancing on the original audio clock.
        data = matroska((0, units[:3], 1_000_000, 'xiph', 3), (3, units[3:8], -2_000_000, 'fixed', 4),
                        (7, units[8], 0))
        self.check(data, [(0, 72), (216, 353)])
        self.check(data, [(63, 72), (216, 247)], '--start-sample', '63', '--frames', '40')

    def test_mp4_edit_and_range(self):
        # A 90 kHz edit starts at tick 135 in AU 1 and ends 16 frames
        # into the last AU. AU 0 still supplies the first active ramp.
        edit = (self.aus, 90000, 72, 264)
        data = mp4(edit)
        self.check(data, [(72, 336)])
        self.check(data, [(85, 115)], '--start-sample', '13', '--frames', '30')
        self.check(data, [(320, 336)], '--start-sample', '248')
        self.check(data, None, '--start-sample', '248', '--frames', '17')
        raw = (self.aus, 48000, None, 360)
        both = mp4(raw, edit)
        self.check(both, None)
        self.check(both, [(0, 353)], '--stream', '0')
        self.check(both, [(72, 336)], '--stream', '1')
        # A duplicate track_ID makes the selected stream's edit ambiguous.
        duplicate = bytearray(both)
        struct.pack_into('>I', duplicate, duplicate.rindex(b'tkhd') + 16, 1)
        self.check(duplicate, None, '--stream', '1')
        # At 10 kHz, six 8- or 9-tick packets span exactly 240 frames.
        # This prefix has no codec padding to hide a rounded-off tail.
        self.check(mp4((self.aus[:6], 10000, None, 240)), [(0, 240)])

    def test_mp4_short_edits(self):
        # FFmpeg 9.0.2 reports identical packet timestamps and padding for
        # these final-AU edits. A new ramp at 336 distinguishes their PCM.
        for start, extent, end in ((120, 80, 200), (328, 8, 336), (344, 8, 352), (352, 8, 353)):
            data = mp4((self.aus, 90000, start, extent))
            self.check(data, [(start, end)])
        wide = edit_list((645, 8), version=1)
        self.check(mp4((self.aus, 90000, None, 8), elst=wide), [(344, 352)])
        # [631, 633) ticks at 90 kHz maps to [336 + 8/15, 337 + 9/15).
        # Only frame 337 lies in this interval.
        fractional = edit_list((631, 2))
        self.check(mp4((self.aus, 90000, None, 2), movie_clock=90000, elst=fractional), [(337, 338)])

    def test_mp4_multiple_edits(self):
        # AU 2, which changes the ramp at frame 87, is wholly inaudible.
        # Two edits touch at 133 1/3 and end at 142 exactly. Rounding each
        # duration up would retain one extra frame. Tick 377 contributes none.
        edits = [(0, 61), (225, 5), (240, 8), (250, 13), (377, 1), (450, 8), (645, 7), (658, 13)]
        extent = sum(duration for _, duration in edits)
        for version in (0, 1):
            with self.subTest(version=version):
                data = mp4((self.aus, 90000, None, extent), movie_clock=72000,
                           elst=edit_list(*edits, version=version))
                self.check(data, [(0, 41), (120, 124), (128, 142), (240, 246), (344, 349), (351, 353)])
                self.check(data, [(40, 41), (120, 124), (128, 130)], '--start-sample', '40', '--frames', '7')
                self.check(data, [(352, 353)], '--start-sample', '71')
                self.check(data, None, '--start-sample', '71', '--frames', '2')

    def test_mp4_unsupported_edits(self):
        cases = {
            'later empty edit': edit_list((0, 40), (-1, 40), version=1),
            'second empty edit': edit_list((-1, 40), (-1, 40), (0, 40)),
            'empty edit alone': edit_list((-1, 40)),
            'zero empty edit': edit_list((-1, 0), (0, 40), version=1),
            # Only a fragmented movie can leave its last edit open-ended.
            'open edit': edit_list((-1, 40), (0, 0)),
            'non-unit empty edit': full('elst', words(2, 40, 0xffffffff, 65537, 40, 0, 65536)),
            'negative start': edit_list((0, 40), (-2, 40)),
            'zero duration': edit_list((0, 80), (150, 0)),
            'non-unit rate': full('elst', words(2, 40, 0, 65536, 40, 150, 65537)),
            # A negative rate plays an edit backwards. A zero rate dwells.
            'reverse playback': full('elst', words(2, 40, 0, 65536, 40, 150, 0xffff0000)),
            'dwell': full('elst', words(2, 40, 0, 65536, 40, 150, 0)),
            'truncated row': full('elst', words(2, 40, 0, 65536, 40, 150)),
            'trailing row': full('elst', words(1, 40, 0, 65536, 40, 150, 65536)),
            'duration overflow': edit_list((0, 40), (150, 1 << 63), version=1),
        }
        for name, edit in cases.items():
            with self.subTest(case=name):
                self.check(mp4((self.aus, 90000, None, 80), elst=edit), None, '--frames', '1')

    def test_mp4_replayed_edits(self):
        # Edit A spans the ramp change at 87, B the ramp from 336 or a
        # middle span. A later edit that starts before the previous one
        # ends decodes its AUs again. The reference is one continuous
        # decode of the elementary stream, sliced and joined.
        a, b, c = (40, 60), (200, 50), (300, 53)
        cases = [
            ([a, b, a], [(40, 100), (200, 250), (40, 100)], 48000),
            # B reaches the last sample, so the replay follows the drained worker.
            ([c, a], [(300, 353), (40, 100)], 48000),
            # The replay starts 5 frames into AU 2.
            ([(85, 30), (85, 30)], [(85, 115), (85, 115)], 48000),
            # Reversed order: each edit precedes the previous one.
            ([(280, 40), (160, 40), (40, 40)], [(280, 320), (160, 200), (40, 80)], 48000),
            # At 90 kHz: [80, 120) then [0, 40), and [0, 40) then [27, 67).
            ([(150, 40), (0, 40)], [(80, 120), (0, 40)], 90000),
            ([(0, 40), (50, 40)], [(0, 40), (27, 67)], 90000),
        ]
        for edits, spans, clock in cases:
            extent = sum(duration for _, duration in edits)
            for version in (0, 1):
                with self.subTest(edits=edits, version=version):
                    data = mp4((self.aus, clock, None, extent), elst=edit_list(*edits, version=version))
                    self.check(data, spans)
        # The edits share track tick 77 but no sample instant. Both
        # boundaries round up to 42, so nothing plays twice.
        self.check(mp4((self.aus, 90000, None, 80), elst=edit_list((3, 40), (77, 40), version=1)), [(2, 82)])
        # Ranges inside each pass and across both pass boundaries.
        data = mp4((self.aus, 48000, None, 170), elst=edit_list(a, b, a))
        self.check(data, [(90, 100), (200, 230)], '--start-sample', '50', '--frames', '40')
        self.check(data, [(240, 250), (40, 60)], '--start-sample', '100', '--frames', '30')
        self.check(data, [(95, 100)], '--start-sample', '165')
        self.check(data, None, '--start-sample', '165', '--frames', '6')
        # One saved state for the second A. It replays from AU 1 after
        # B ends in AU 6 at frame 280.
        for edits, stats in (([a, b, a], (1, 240, 0)), ([(85, 30), (85, 30)], (1, 40, 5))):
            with tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp) / 'input'
                extent = sum(duration for _, duration in edits)
                source.write_bytes(mp4((self.aus, 48000, None, extent), elst=edit_list(*edits)))
                result = subprocess.run([self.decoder, '--presentation', '3', source, Path(tmp) / 'out'],
                                        capture_output=True, text=True, check=True)
                self.assertIn('replay: %d saved states, %d frames back, %d frames preroll' % stats,
                              result.stdout)
        # Without repeated edits the tools print no replay line.
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'input'
            source.write_bytes(mp4((self.aus, 48000, 40, 60)))
            result = subprocess.run([self.decoder, '--presentation', '3', source, Path(tmp) / 'out'],
                                    capture_output=True, text=True, check=True)
            self.assertNotIn('replay', result.stdout)

    def test_mp4_leading_empty_edit(self):
        # 100 ticks at 44.1 kHz are 108 124/147 frames, so the media starts
        # at output frame 109. The media edit ends 7 frames into the final
        # AU's codec padding. Output stops at the last valid sample.
        for version in (0, 1):
            with self.subTest(version=version):
                edits = edit_list((-1, 100), (0, 330), version=version)
                data = mp4((self.aus, 90000, None, 430), movie_clock=44100, elst=edits)
                self.check(data, [109, (0, 353)])
                # Silence alone, the boundary, and a range that crosses it.
                self.check(data, [109], '--frames', '109')
                self.check(data, [20], '--start-sample', '50', '--frames', '20')
                self.check(data, [(0, 1)], '--start-sample', '109', '--frames', '1')
                self.check(data, [9, (0, 21)], '--start-sample', '100', '--frames', '30')
                self.check(data, [(350, 353)], '--start-sample', '459')
                self.check(data, None, '--start-sample', '459', '--frames', '4')
        # The movie lasts 469 frames. The output is 462: the final AU's
        # seven padding frames are the only shortfall.

        # Without the empty edit the media edit keeps its media-clock
        # output. So does a track with no edit list.
        self.check(mp4((self.aus, 90000, None, 330), movie_clock=44100, elst=edit_list((0, 330))), [(0, 353)])
        self.check(mp4((self.aus, 48000, None, 360)), [(0, 353)])

    def test_mp4_leading_empty_edit_rounding(self):
        # Separately, 108 124/147 and 272 16/147 frames round up to 382.
        # Their movie sum, 380 140/147, ends the output at frame 381.
        data = mp4((self.aus, 90000, None, 350), movie_clock=44100, elst=edit_list((-1, 100), (135, 250)))
        self.check(data, [109, (72, 344)])
        self.check(data, [(343, 344)], '--start-sample', '380')
        self.check(data, None, '--start-sample', '380', '--frames', '2')
        # The first media sample is the last one of AU 0. Its level differs
        # from AU 1, so a one-frame shift of either boundary is visible.
        data = mp4((self.aus, 90000, None, 140), movie_clock=44100, elst=edit_list((-1, 100), (73, 40)))
        self.check(data, [109, (39, 83)])
        self.check(data, [1, (39, 41)], '--start-sample', '108', '--frames', '3')

    def test_mp4_edits_after_leading_empty_edit(self):
        # At 72 kHz the movie boundaries 37, 98, 127 and 136 fall on output
        # frames 25, 66, 85 and 91. Each later edit takes that many frames
        # from its own first media sample: 0, 128 and 344.
        edits = [(-1, 37), (0, 61), (240, 29), (645, 9)]
        extent = sum(duration for _, duration in edits)
        for version in (0, 1):
            with self.subTest(version=version):
                data = mp4((self.aus, 90000, None, extent), movie_clock=72000,
                           elst=edit_list(*edits, version=version))
                self.check(data, [25, (0, 41), (128, 147), (344, 350)])
                self.check(data, [(35, 41), (128, 132)], '--start-sample', '60', '--frames', '10')
        # At 44.1 kHz the first media edit's 6 ticks span 7 output frames
        # from sample 2, but the next edit starts at sample 8. Sample 8
        # plays twice, from a second decode of AU 0.
        repeat = mp4((self.aus, 90000, None, 52), movie_clock=44100, elst=edit_list((-1, 6), (2, 6), (15, 40)))
        self.check(repeat, [7, (2, 9), (8, 51)])
        self.check(repeat, [(8, 9), (8, 10)], '--start-sample', '13', '--frames', '3')
        # The movie needs 361 media frames. The track has 360.
        late = edit_list((-1, 100), (0, 332))
        self.check(mp4((self.aus, 90000, None, 432), movie_clock=44100, elst=late), None, '--frames', '1')

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_delay_and_drain(self):
        # After delay compensation only the first 98 frames precede the
        # filter drain. Edits take effect on this same continuous mix.
        ears = self.render(self.raw, 'binaural')
        self.assertEqual(len(ears), 353 * 8)
        command = [self.exe, '--target', 'binaural']
        edit = mp4((self.aus, 90000, 72, 264))
        self.check_tool(edit, [*command, '--start-sample', '13', '--frames', '30'], ears[85*8:115*8])
        self.check_tool(mp4((self.aus, 90000, 344, 8)), command, ears[344*8:352*8])
        cuts = edit_list((61, 5), (122, 14), (347, 13))
        movie = mp4((self.aus, 48000, None, 32), elst=cuts)
        self.check_tool(movie, command, ears[61*8:66*8] + ears[122*8:136*8] + ears[347*8:])
        gap = matroska((0, self.aus[:6], 2_000_000, 'ebml', 5), (5, b''.join(self.aus[6:]), 0))
        self.check_tool(gap, command, ears[:144*8] + ears[240*8:])
        # Replays restore saved filter states and drain each pass.
        replay = mp4((self.aus, 48000, None, 170), elst=edit_list((40, 60), (200, 50), (40, 60)))
        self.check_tool(replay, command, ears[40*8:100*8] + ears[200*8:250*8] + ears[40*8:100*8])
        self.check_tool(replay, [*command, '--start-sample', '50', '--frames', '80'],
                        ears[90*8:100*8] + ears[200*8:250*8] + ears[40*8:60*8])
        back = mp4((self.aus, 48000, None, 113), elst=edit_list((300, 53), (40, 60)))
        self.check_tool(back, command, ears[300*8:] + ears[40*8:100*8])

    def test_invalid_tail_does_not_publish_a_prefix(self):
        units = self.aus
        broken = units[:-1] + [units[-1][:-2]]
        # The edit itself hides the damaged final AU.
        self.check(mp4((broken, 48000, 0, 80)), None, '--frames', '1')
        self.check(matroska((0, b''.join(units[:-1]), 0), (7, broken[-1], 0)), None, '--frames', '1')
        # A short read of the final SimpleBlock can also look like clean
        # demuxer EOF after the first eight complete AUs.
        complete = matroska((0, b''.join(units[:-1]), 0), (7, units[-1], 0))
        self.check(complete[:-1], None, '--frames', '1')
        with tempfile.TemporaryDirectory() as tmp:
            good, broken = Path(tmp) / 'complete.mkv', Path(tmp) / 'short.mkv'
            good.write_bytes(complete)
            broken.write_bytes(complete[:-1])
            subprocess.run([self.inputs, good, broken], check=True, capture_output=True)
        for sign in (-1, 1):
            # The middle block is only 200 samples. There are enough
            # samples in the entire track to hide a misplaced 240-frame cut.
            data = matroska((0, b''.join(units[:3]), 0), (3, units[3:8], sign * 5_000_000, 'fixed', 4),
                            (7, units[8], 0))
            self.check(data, None, '--frames', '1')


if __name__ == '__main__':
    ContainerTests.exe = sys.argv.pop(1)
    ContainerTests.decoder = sys.argv.pop(1)
    ContainerTests.probe = sys.argv.pop(1)
    ContainerTests.inputs = sys.argv.pop(1)
    if '--binaural' in sys.argv:
        sys.argv.remove('--binaural')
    unittest.main()
