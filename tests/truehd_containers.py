# SPDX-License-Identifier: Apache-2.0
"""Self-authored TrueHD in Matroska and MP4, checked on the audible sample clock."""
from itertools import accumulate, chain, islice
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
from truehd_matrix import rate_vector
from truehd_pcm import AU_FRAMES
from truehd_probe import SMPTE_TIMESTAMP
from truehd_render import FRAME_BYTES_51, RAMP_64, points, timeline
from truehd_seek import SeekCase


def access_units(data):
    units = []
    while data:
        size = 2 * (int.from_bytes(data[:2], 'big') & 0xfff)
        assert 4 <= size <= len(data)
        units.append(data[:size])
        data = data[size:]
    return units


def interleave_ac3(data, phase=0):
    """AC-3 first. At 48 kHz the first AU trails its companion by phase ticks."""
    companion = Path(__file__).with_name('c_api_mono.ac3').read_bytes()
    return b''.join((companion if (i * 40 + phase) % 1536 < 40 else b'') + au
                    for i, au in enumerate(access_units(memoryview(data))))


def edit_list(*edits, version=0):
    """Pairs of media start ticks and movie duration ticks, at unit speed."""
    fmt = '>QqI' if version else '>IiI'
    rows = b''.join(struct.pack(fmt, duration, start, 65536) for start, duration in edits)
    return box('elst', words(version << 24, len(edits)) + rows)


def mp4(*tracks, movie_clock=48000, elst=None, rate=48000, channels=8, group=1):
    """One chunk per mlpa track. Starts in PCM frames, extents in movie ticks.
    An optional fifth item gives the PCM frames of each sample, if a sample
    does not hold exactly one AU."""
    ftyp = box('ftyp', b'isom' + words(0) + b'isomiso6dby1')
    matrix = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    duration = max(track[3] for track in tracks)
    movie = full('mvhd', words(0, 0, movie_clock, duration, 65536) + b'\x01\x00' + bytes(10)
                 + matrix + bytes(24) + words(len(tracks) + 1))
    handler = full('hdlr', words(0) + b'soun' + bytes(12) + b'audio\0')
    dref = full('dref', words(1) + box('url ', words(1)))
    payload = bytearray()
    for index, (samples, clock, start, extent, *frames) in enumerate(tracks, 1):
        counts = frames[0] if frames else [AU_FRAMES[rate]] * len(samples)
        ticks = [round(n * clock / rate) for n in accumulate(counts, initial=0)]
        if group > 1:
            samples = [b''.join(samples[i:i+group]) for i in range(0, len(samples), group)]
            ticks = ticks[:-1:group] + ticks[-1:]
        tkhd = box('tkhd', words(7, 0, 0, index, 0, extent) + bytes(12)
                   + b'\x01\x00\x00\x00' + matrix + bytes(8))
        edit = elst if start is None else edit_list((start * clock // rate, extent))
        edits = box('edts', edit) if edit else b''
        mdhd = full('mdhd', words(0, 0, clock, ticks[-1], 0))
        # mlpa carries a 32-bit integer sample rate. dmlp copies format_info
        # and the 15-bit peak rate from the first major sync.
        head = bytes(islice(chain.from_iterable(samples), 20))
        peak = int.from_bytes(head[18:20], 'big') & 0x7fff
        dmlp = box('dmlp', head[8:12] + struct.pack('>H', peak << 1) + bytes(4))
        entry = bytes(6) + b'\x00\x01' + bytes(8) + struct.pack('>HHII', channels, 16, 0, rate)
        stsd = full('stsd', words(1) + box('mlpa', entry + dmlp))
        sync = [i for i, au in enumerate(chain([head], samples[1:]), 1) if au[4:8] == bytes.fromhex('f8726fba')]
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


def cut(raw, *offsets, rate=48000):
    """Split an elementary stream at byte offsets, irrespective of AUs. Also
    give the PCM frames counted for each piece: those of the AUs whose first
    byte it holds."""
    edges = [0, *offsets, len(raw)]
    starts, at = [], 0
    while at < len(raw):
        starts.append(at)
        at += 2 * (int.from_bytes(raw[at:at + 2], 'big') & 0xfff)
    pieces = [raw[a:b] for a, b in zip(edges, edges[1:])]
    frames = [AU_FRAMES[rate] * sum(a <= x < b for x in starts) for a, b in zip(edges, edges[1:])]
    return pieces, frames


def clock(frames, rate=48000, scale=1000):
    """Timestamps of the pieces from cut(): the first AU that starts in each,
    or the next one after a piece holding only the middle of an AU."""
    return [round(n * scale / rate) for n in accumulate(frames[:-1], initial=0)]


def audible(raw, spans, stride):
    """Join source ranges (begin, end). An integer span is that many silent frames."""
    return b''.join(bytes(span * stride) if isinstance(span, int) else raw[span[0]*stride:span[1]*stride]
                    for span in spans)


def matroska(*blocks, delay=None):
    track = mkv_audio(b'A_TRUEHD', channels=8, codec_delay_ns=delay)
    return matroska_tracks([track], ((1, *block) for block in blocks))


def fourth_96k_cases(*, extra=None):
    """Three 80-frame AUs with first-AU metadata and 17 samples of encoder padding."""
    from truehd_fragmented import fragment, initialization

    levels = ((64, -96, 32), (50, -65, 35), (-21, 32, -69))
    if extra is None:
        extra = evolution(points('L', lfe=True), 63)
    units = [fourth(THREE, 0, rate=1, values=levels[0], steps=(14,) * 3, extra=extra),
             minor(1, levels[1], size=80), minor(2, levels[2], size=80, pad=17)]
    signals = [tuple(x << 14 for x in levels[i // 80]) for i in range(223)]
    yield 'fourth.thd', b''.join(units), signals, None

    # 90 kHz media ticks, 48 kHz movie ticks. The third edit intersects
    # the short last AU. The fourth replays across the first AU boundary.
    edits = edit_list((15, 44), (-1, 3), (165, 30), (60, 14))
    edited = signals[16:104] + [(0, 0, 0)] * 6 + signals[176:] + signals[64:92]
    movie = mp4((units, 90000, None, 91), elst=edits, rate=96000)
    yield 'fourth.mp4', movie, edited, 90000
    # The rate nibble starts the second fragment.
    first = fragment(1, (1, 0, [units[0][:8]]), default_duration=75)
    last = fragment(2, (1, 75, [units[0][8:] + units[1], units[2]]), default_duration=75)
    yield 'split.mp4', initialization(movie) + first + last, edited, 90000

    # CodecDelay removes 12 samples. DiscardPadding applies once to all
    # three laces and spans 96 samples including the encoder padding.
    track = mkv_audio(b'A_TRUEHD', channels=8, rate=96000, codec_delay_ns=125000)
    laced = matroska_tracks([track], [(1, 0, units, 1_000_000, 'ebml', None)])
    yield 'fourth.mkv', laced, signals[12:144], 1000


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


class ContainerTests(SeekCase):
    def setUp(self):
        self.raw = timeline(last_extra=evolution(points('L', timing=RAMP_64), 16))
        self.aus = access_units(self.raw)
        # The final AU carries seven samples of end padding. Reference the
        # authored slot values directly and compare the speaker mix bitwise
        # to the elementary stream whose ramps are tested in truehd_render.
        signals = pcm([(64 << 14, -96 << 14, (32 + i // 40) << 14) for i in range(353)])
        self.references = list(self.outputs(self.raw, signals))

    def outputs(self, raw, signals):
        yield (self.decoder, '--presentation', '3'), signals, 9
        if self.exe:
            yield (self.exe, '--target', '5.1'), self.render(raw), FRAME_BYTES_51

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

    @unittest.skipUnless('--core' in sys.argv, 'render builds run truehd_seek_container')
    def test_core_indexed_audio(self):
        from truehd_fragmented import split_fragments

        # Cross a lace cut or a backwards edit after jumping to the tail.
        raw = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(353))
        laced = matroska((0, self.aus[:6], 2_000_000, 'ebml', 5), (5, b''.join(self.aus[6:]), 0))
        edits = edit_list((300, 53), (-1, 4), (40, 60))
        movie = mp4((self.aus, 48000, None, 117), elst=edits, group=3)
        fragments = split_fragments(self.aus, edits=edits)
        for data, spans, boundary in ((laced, [(0, 144), (240, 353)], 144),
                                      (movie, [(300, 353), 4, (40, 100)], 53),
                                      (fragments, [(300, 353), 4, (40, 100)], 53)):
            expected = audible(raw, spans, 12)
            cuts = [(len(expected)//12 - 1, 1), (boundary - 3, 12), (0, 6), (boundary - 3, 12)]
            self.check_ranges(data, expected, 3, cuts, '--presentation', '3', '--interval', '40')

    def test_smpte_file_header(self):
        data = SMPTE_TIMESTAMP + self.raw
        self.check(data, [(0, 353)])
        self.check(data, [(315, 353)], '--start-sample', '315', '--frames', '38')
        # A timestamp belongs to the file, never to an AU inside a Block.
        self.check(matroska((0, data, 0)), None)
        for invalid in (SMPTE_TIMESTAMP[:13], SMPTE_TIMESTAMP * 2 + self.raw, data[:-1]):
            self.check(invalid, None)

    def test_ac3_companion(self):
        from truehd_fragmented import covered_movie96
        from truehd_render_clock import levels

        raw, _ = covered_movie96('pcm')
        paired = interleave_ac3(raw)
        # The second AC-3 frame precedes a restarting AU that still
        # belongs to the previous Evolution interval. Only 17 samples remain.
        self.check_tool(paired, [self.decoder, '--presentation', '3'],
                        pcm([tuple(v << 14 for v in levels(i // 80)) for i in range(3137)]))
        if self.exe:
            self.check_tool(paired, [self.exe, '--target', '5.1', '--evolution-clock', 'pcm'],
                            self.render(raw, '5.1', '--evolution-clock', 'pcm'))
            # A duration error from AU 28 surfaces only when the final
            # companion has already been consumed. Point to its original AU.
            invalid, _ = covered_movie96('pcm', tail_delta=1)
            offset = sum(map(len, access_units(invalid)[:28]))
            self.render(interleave_ac3(invalid), '5.1', '--evolution-clock', 'pcm',
                        error=f'elementary byte {offset}: unsupported_oamd_duration')
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'paired.bin'
            source.write_bytes(paired)
            lines = subprocess.check_output([self.probe, '--units', '--embedded-oamd',
                                             '--evolution-clock', 'pcm', source])
            rows = [json.loads(line) for line in lines.splitlines()]
            summary = rows[-1]
            self.assertEqual((summary['bytes'], summary['elementary_bytes'], summary['companion_frames']),
                             (len(paired), len(raw), 2))
            self.assertEqual([r['begin_sample'] for r in rows if r['type'] == 'embedded_oamd_update'],
                             [65521 + i for i in (7, 893, 2249)])
            units = [r for r in rows if r['type'] in ('major', 'minor')]
            self.assertEqual([paired[r['offset']:r['offset'] + r['bytes']] for r in units], access_units(raw))

    def test_ac3_syncword_as_truehd_length(self):
        # 0x0b77 words is also a valid FBA length. At AU 38 the
        # interleaver could be expecting either FBA or AC-3.
        values = (3, 7, 1)
        prefix = fourth(THREE, 0, values=values) + b''.join(minor(i, values) for i in range(1, 38))
        for head, make in ((b'', lambda extra: fourth(THREE, 0, values=values, extra=extra)),
                           (prefix, lambda extra: minor(38, values, extra=extra))):
            au = bytearray(make(bytes(2 * 0xb77 - len(make(b'')))))
            # Adjust the FIFO timing nibble to get a zero check nibble.
            au[3] ^= au[0] >> 4
            au[0] &= 15
            self.assertEqual(au[:2], bytes.fromhex('0b77'))
            raw = head + au
            expected = pcm([values] * (40 * len(access_units(raw))))
            for data in (raw, interleave_ac3(raw)):
                self.check_tool(data, [self.decoder, '--stream', '0', '--presentation', '3'], expected)

    def test_companion_restart_phase(self):
        from truehd_render_clock import levels

        # At a cut the AC-3 frame and the FBA major can both be present
        # even when the cut falls partway through a 192-AU cadence.
        starts = (0, 39, 77, 116, 154, 192, 231, 269, 308, 346, 384)
        units = []
        for i in range(385):
            if i in starts:
                units.append(fourth(THREE, 0, rate=1, time=(65520 + 80*i) % 65536,
                                    values=levels(i), steps=(14,) * 3, pad=63 if i == 384 else 0))
            else:
                units.append(minor(65520//80 + i, levels(i), size=80))
        companion = Path(__file__).with_name('c_api_mono.ac3').read_bytes()
        paired = interleave_ac3(b''.join(units))
        expected = b''.join(pcm([tuple(v << 14 for v in levels(i))]) * 80 for i in range(385))[:-63*9]
        command = [self.decoder, '--presentation', '3']
        for group, start in enumerate(starts[:5]):
            cut = sum(map(len, units[:start])) + group * len(companion)
            with self.subTest(first=start):
                self.check_tool(paired[cut:], command, expected[start*80*9:])

        # Each interval is individually plausible. A run of two 39s,
        # three 38s or six alternating lengths rules out every phase.
        for invalid in ((0, 39, 78), (0, 38, 76, 114), (0, 38, 77, 115, 154, 192, 231)):
            stream = b''.join((companion if i in invalid else b'') + unit
                              for i, unit in enumerate(units[:invalid[-1]+1]))
            self.check_tool(stream, command, None)

    def test_companion_corruption(self):
        from truehd_render_clock import stream

        companion = Path(__file__).with_name('c_api_mono.ac3').read_bytes()
        first = companion + stream(39 * 40)
        last = minor(39, (1, 2, 3))
        # Even a short export validates every companion and the final AU.
        command = [self.decoder, '--presentation', '3', '--frames', '1']
        self.check_tool(first + companion + last, command, pcm([(16 << 14, -32 << 14, 16 << 14)]))
        for name, data in [('missing', first + last), ('orphan', first + companion),
                           ('truncated', first + companion[:-1]), ('partial AU', first + companion + last[:-1]),
                           ('extra', first + companion * 2 + last),
                           ('enhanced', first + Path(__file__).with_name('c_api_room.ec3').read_bytes() + last),
                           ('44.1 kHz', companion + rate_vector(8, 40)[0])]:
            with self.subTest(case=name):
                self.check_tool(data, command, None)
        for byte in (12, 100, len(first) + 12, len(first) + 100):
            damaged = bytearray(first + companion + last)
            damaged[byte] ^= 1
            self.check_tool(damaged, command, None)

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

    def test_matroska_submillisecond_clock(self):
        # A 500 us tick puts the second Block ten ticks after the first.
        # 740 us of CodecDelay is one timestamp tick but 36 PCM frames.
        data = matroska((0, self.aus[:6], 0, 'xiph', 10), (10, b''.join(self.aus[6:]), 0),
                        delay=740000)
        data = data.replace(ebml('2ad7b1', (1000000).to_bytes(3, 'big')),
                            ebml('2ad7b1', (500000).to_bytes(3, 'big')), 1)
        self.check(data, [(36, 353)], '--segment', '0')
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'track.mkv'
            source.write_bytes(data)
            result = subprocess.check_output([self.probe, '--segment', '0', source])
            summary = json.loads(result.splitlines()[-1])
            self.assertEqual((summary['segment_pts'], summary['time_base']), (124, [1, 2000]))

    def test_matroska_lace_access_unit_boundary(self):
        # The first lace ends two bytes before the end of AU 0. The second
        # lace completes it and holds the remaining AUs.
        split = len(self.aus[0]) - 2
        self.check(matroska((0, [self.raw[:split], self.raw[split:]], 0, 'xiph', 8)), [(0, 353)])

    def test_matroska_header_stripping_per_lace(self):
        # These consecutive major syncs have identical two-byte AU headers.
        # Restore both before applying the one 48-sample cut to the Block.
        units = [surround(time=i * 40) for i in (26, 27)]
        compression = ebml('4254', b'\x03') + ebml('4255', units[0][:2])
        encoding = ebml('6d80', ebml('6240', ebml('5034', compression)))
        track = mkv_audio(b'A_TRUEHD', channels=8) + encoding
        data = matroska_tracks([track], [(1, 0, [u[2:] for u in units], 1000000, 'fixed', 2)])
        self.check_tool(data, [self.decoder], pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 32))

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
        for command, raw, stride in self.outputs(second, slots):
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

    @unittest.skipUnless('--binaural' in sys.argv, 'requires the headphone renderer')
    def test_binaural_96k_container_grid(self):
        from truehd_fragmented import fragment, initialization

        # The last AU has a single valid sample, delivered during drain.
        extra = evolution(points('L', 'R', lfe=True, snap=True), 0)
        units = [fourth(THREE, 0, rate=1, values=(64, -96, 32), steps=(14,) * 3, extra=extra)]
        units += [minor(i, (50 - i, -90 + i, 20 + i), size=80, pad=79 if i == 15 else 0)
                  for i in range(1, 16)]
        command = (self.exe, '--target', 'binaural', '--binaural-96k')
        raw = self.render(b''.join(units), 'binaural', '--binaural-96k')
        self.assertEqual(len(raw), 601 * 8)

        def movie(*edits):
            return mp4((units, 96000, None, sum(n for _, n in edits)), movie_clock=96000,
                       elst=edit_list(*edits), rate=96000)

        # A single even-indexed sample survives. The odd one disappears.
        # On the cumulative movie clock the gaps yield 1, 1, 1 and 0 frames.
        plain = movie((1, 2), (-1, 1), (80, 1), (-1, 1), (79, 1),
                      (1200, 1), (-1, 3), (1200, 1), (1, 160), (-1, 1))
        first = fragment(1, (1, 0, [units[0][:8]]), default_duration=80)
        rest = fragment(2, (1, 80, [units[0][8:] + units[1], *units[2:]]), default_duration=80)
        expected = audible(raw, [(1, 2), 1, (40, 41), 1, (600, 601), 1, (600, 601), (1, 81)], 8)
        for data in (plain, initialization(plain) + first + rest):
            self.check_tool(data, command, expected)
            self.check_tool(data, [*command, '--start-sample', '4', '--frames', '4'], expected[32:64])
        self.check_tool(movie((1, 1), (-1, 2)), command, bytes(8))
        self.check_tool(movie((0, 1), (1279, 2)), command, None)

        # mdhd ends inside the penultimate AU, after source frame 1196.
        short = bytearray(movie((1175, 26), (1, 4), (1175, 26)))
        struct.pack_into('>I', short, short.index(b'mdhd') + 20, 1197)
        self.check_tool(short, command, audible(raw, [(588, 599), (1, 3), (588, 599)], 8))

        # At 96 kHz CodecDelay rounds to one sample. Removing the last
        # sample of the first Block keeps every even instant in that Block.
        track = mkv_audio(b'A_TRUEHD', channels=8, rate=96000, codec_delay_ns=7000)
        laced = matroska_tracks([track], [(1, 0, units[:6], 10417, 'xiph', None),
                                          (1, 5, units[6:12], -31250, 'ebml', None),
                                          (1, 10, b''.join(units[12:]), 0)])
        self.check_tool(laced, command, audible(raw, [(1, 240), (242, 601)], 8))

    def test_fourth_96k(self):
        for name, data, samples, _ in fourth_96k_cases():
            with self.subTest(container=name):
                command = [self.decoder, '--presentation', '3']
                self.check_tool(data, command, pcm(samples))
                self.check_tool(data, [*command, '--start-sample', '62', '--frames', '19'], pcm(samples[62:81]))

    def test_fragmented_split_major_sync(self):
        from truehd_fragmented import fragment, initialization

        # The rate nibble begins the second mdat. Prediction continues into
        # the last AU, of which the terminator leaves just one valid frame.
        for code, rate in ((8, 44100), (0, 48000), (9, 88200), (1, 96000), (10, 176400), (2, 192000)):
            with self.subTest(rate=rate):
                size = AU_FRAMES[rate]
                raw, samples = rate_vector(code, size)
                init = initialization(mp4((access_units(raw), rate, None, 0), rate=rate, channels=6))
                first = fragment(1, (1, 0, [raw[:8]]), default_duration=size)
                last = fragment(2, (1, size, [raw[8:]]), default_duration=size)
                command = [self.decoder, '--presentation', '1']
                self.check_tool(init + first + last, command, pcm(samples))
                if rate == 48000:
                    # 44.1 kHz has the same AU frame count. Only the major
                    # sync disagrees with the sample entry and dmlp.
                    other = initialization(mp4((access_units(rate_vector(8, size)[0]), 44100, None, 0),
                                               rate=44100, channels=6))
                    self.check_tool(other + first + last, command, None)

    def test_track_rate_disagrees_with_major_sync(self):
        # 44.1 and 48 kHz both use 40-frame AUs. Packet counts still match.
        audio = surround()
        movie = bytearray(mp4(([audio], 44100, None, 40), movie_clock=44100, rate=44100))
        movie[movie.index(b'dmlp') + 4] |= 0x80
        mkv = matroska((0, audio, 0)).replace(struct.pack('>d', 48000), struct.pack('>d', 44100), 1)
        # The rate nibble itself starts the next Block.
        split = matroska((0, audio[:8], 0), (1, audio[8:], 0))
        split = split.replace(struct.pack('>d', 48000), struct.pack('>d', 44100), 1)
        for name, data in (('mp4', movie), ('mkv', mkv), ('split', split)):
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

    def test_mp4_grouped_access_units(self):
        # The packet clock follows all AUs in a sample, including a partial
        # final group. The second edit revisits the first packet.
        edits = edit_list((300, 60), (40, 60))
        for group in (3, 4, 9):
            for scale in (48000, 10000):
                with self.subTest(group=group, scale=scale):
                    data = mp4((self.aus, scale, None, 360), group=group)
                    self.check(data, [(0, 353)])
            data = mp4((self.aus, 48000, None, 120), elst=edits, group=group)
            self.check(data, [(300, 353), (40, 100)])
        # Displace the second packet by one tick without changing the end.
        bad = bytearray(mp4((self.aus, 48000, None, 360), group=3))
        struct.pack_into('>III', bad, bad.index(b'stts') + 16, 121, 1, 119)
        self.check(bad, None, '--frames', '1')

    def test_mp4_media_end(self):
        # mdhd and the final stts row can shorten the nominal interval.
        # The final AU itself has seven padding samples.
        def shortened(scale, mdhd, last_duration, edits=None):
            data = bytearray(mp4((self.aus, scale, None, 360), elst=edits))
            struct.pack_into('>I', data, data.index(b'mdhd') + 20, mdhd)
            struct.pack_into('>I', data, data.index(b'stts') + 16 + 8 * (len(self.aus) - 1), last_duration)
            return data

        for mdhd, tail in ((340, 40), (340, 20), (360, 20)):
            with self.subTest(mdhd=mdhd, tail=tail):
                self.check(shortened(48000, mdhd, tail), [(0, 340)])
        # Tick 638 at 90 kHz falls between PCM instants 340 and 341.
        self.check(shortened(90000, 638, 38), [(0, 341)])
        # Replaying the end repeats only the part before the same cut.
        edits = edit_list((300, 60), (0, 10), (300, 60))
        self.check(shortened(48000, 340, 40, edits), [(300, 340), (0, 10), (300, 340)])

    def test_prefixed_fragments(self):
        from truehd_fragmented import fragment, initialization

        movie = mp4((self.aus, 48000, 72, 264))
        parts = b''.join(fragment(i + 1, (1, i * 120, self.aus[i*3:i*3+3])) for i in range(3))
        self.check(box('zzzz', bytes(4096)) + initialization(movie) + parts, [(72, 336)])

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
            'empty edit alone': edit_list((-1, 40)),
            'only empty edits': edit_list((-1, 40), (-1, 40)),
            'zero empty edit': edit_list((-1, 0), (0, 40), version=1),
            'zero trailing empty edit': edit_list((0, 40), (-1, 0)),
            'movie clock overflow': edit_list((0, 40), (-1, (1 << 63) - 41), (-1, 1), version=1),
            # Only a fragmented movie can leave its last edit open-ended.
            'open edit': edit_list((-1, 40), (0, 0)),
            'non-unit empty edit': full('elst', words(2, 40, 0xffffffff, 65537, 40, 0, 65536)),
            'trailing dwell': full('elst', words(2, 40, 0, 65536, 40, 0xffffffff, 0)),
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

    def test_mp4_wide_empty_edit_ranges(self):
        # A version-1 duration can dwarf the media. Read only two frames
        # at the head and across the transition to sample 80.
        gap = 1 << 61
        data = mp4((self.aus, 48000, None, 0), elst=edit_list((-1, gap), (80, 3), version=1))
        self.check(data, [2], '--frames', '2')
        self.check(data, [1, (80, 81)], '--start-sample', str(gap - 1), '--frames', '2')
        edits = edit_list((80, 3), (-1, gap), (-1, 2), (82, 2), (-1, gap), version=1)
        data = mp4((self.aus, 48000, None, 0), elst=edits)
        self.check(data, [(82, 83), 3], '--start-sample', '2', '--frames', '4')
        self.check(data, [2, (82, 84), 1], '--start-sample', str(gap + 3), '--frames', '5')
        self.check(data, [1], '--start-sample', str(2 * gap + 6))
        self.check(data, None, '--start-sample', str(2 * gap + 7))
        self.check(data, [65537, (82, 84)], '--start-sample', str(gap + 5 - 65537), '--frames', '65539')

    def test_mp4_empty_edits_at_fractional_media_end(self):
        # The 90 kHz media interval [582, 600) starts at 310.4 and ends
        # at sample 320. Its movie clock requests ten frames. The track
        # can supply nine. [585, 602) is two ticks beyond that same end.
        for units, start, first, end in [(self.aus[:8], 582, 311, 320), (self.aus, 657, 351, 353)]:
            with self.subTest(start=start):
                cuts = edit_list((start, 18), (-1, 15))
                data = mp4((units, 90000, None, 33), movie_clock=90000, elst=cuts)
                self.check(data, [(first, end), 8])
                self.check(data, [(end - 1, end), 2], '--start-sample', str(end - first - 1), '--frames', '3')
                cuts = edit_list((-1, 2), (start + 3, 17), version=1)
                data = mp4((units, 90000, None, 19), movie_clock=90000, elst=cuts)
                self.check(data, None, '--frames', '1')

    def test_mp4_empty_edit_ranges_after_padding(self):
        edits = edit_list((-1, 2), (355, 2), (-1, 3), (40, 6), (-1, 5))
        data = mp4((self.aus, 48000, None, 18), elst=edits)
        self.check(data, [3], '--start-sample', '2', '--frames', '3')
        self.check(data, [1, (40, 46), 1], '--start-sample', '4', '--frames', '8')
        self.check(data, [3], '--start-sample', '13')
        self.check(data, None, '--start-sample', '16')

    def test_mp4_interleaved_empty_edits(self):
        # At 72 kHz the first media edit covers two output frames even
        # though its track-clock interval contains only sample 39. The
        # next two single-tick gaps occupy zero and one frame. The tail
        # loses seven encoder padding samples before the replay starts.
        edits = [(72, 2), (-1, 1), (-1, 1), (77, 7), (-1, 8), (645, 24),
                 (-1, 7), (72, 9), (-1, 4), (-1, 1)]
        spans = [(39, 41), 1, (42, 47), 5, (344, 353), 5, (39, 45), 3]
        for version in (0, 1):
            data = mp4((self.aus, 90000, None, 64), movie_clock=72000, elst=edit_list(*edits, version=version))
            self.check(data, spans)
            self.check(data, [(351, 353), 5, (39, 41)], '--start-sample', '20', '--frames', '9')
            self.check(data, [(44, 45), 3], '--start-sample', '32')
            self.check(data, None, '--start-sample', '32', '--frames', '5')

        # Adjacent samples inside one AU must stay separated by the gap.
        cuts = edit_list((80, 6), (-1, 4), (86, 5), (-1, 7))
        self.check(mp4((self.aus, 48000, None, 22), elst=cuts), [(80, 86), 4, (86, 91), 7])

        # A media edit entirely inside the codec padding contributes no
        # samples. Both surrounding empty edits still play once.
        cuts = edit_list((347, 13), (-1, 7), (356, 2), (-1, 3), (40, 6), (-1, 5))
        self.check(mp4((self.aus, 48000, None, 36), elst=cuts), [(347, 353), 10, (40, 46), 5])

    def test_mp4_192khz_empty_edits(self):
        # Each source sample has a distinct predictor value. At 192 kHz,
        # movie ticks 5, 6, 7, 11 and 12 end on frames 14, 16, 19, 30, 32.
        # Only the first sample of the second AU survives the terminator.
        raw, samples = rate_vector(2, 160)
        edits = edit_list((151, 5), (-1, 1), (-1, 1), (20, 4), (-1, 1))
        data = mp4((access_units(raw), 192000, None, 12), movie_clock=72000, elst=edits,
                   rate=192000, channels=6)
        expected = audible(pcm(samples), [(151, 161), 5, (20, 31), 2], 18)
        self.check_tool(data, [self.decoder, '--presentation', '1'], expected)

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
        edits = edit_list((300, 60), (-1, 5), (40, 60), (-1, 2), (300, 60), (-1, 7))
        data = mp4((self.aus, 48000, None, 194), elst=edits)
        expected = audible(ears, [(300, 353), 5, (40, 100), 2, (300, 353), 7], 8)
        self.check_tool(data, command, expected)
        self.check_tool(data, [*command, '--start-sample', '172', '--frames', '8'], expected[172*8:])

    def starts(self):
        """First byte of each AU in the elementary stream. AU 8 restarts."""
        return [sum(map(len, self.aus[:i])) for i in range(len(self.aus))]

    def test_split_access_units(self):
        o = self.starts()
        cases = {
            # The first byte alone starts the initial major sync.
            'one-byte first packet': (1,),
            # The 12-bit length of AU 1 straddles two Blocks.
            'one AU over four packets': (o[1] + 1, o[1] + 300, o[1] + 700),
            # Splits inside the major sync word and before its rate nibble.
            'restart header': (o[8] + 5, o[8] + 8, o[8] + 9),
            'tail, three AUs and a head': (o[2] + 400, o[6] + 10),
            'packet ends on an AU boundary': (o[3], o[5] + 2),
        }
        for name, offsets in cases.items():
            pieces, frames = cut(self.raw, *offsets)
            with self.subTest(case=name):
                self.check(matroska(*[(ms, piece, 0) for ms, piece in zip(clock(frames), pieces)]), [(0, 353)])
                # AU-start counting alone gives continuations zero duration.
                # Explicitly timed continuations are exercised below.
                whole = all(frames)
                self.check(mp4((pieces, 48000, None, 360, frames)), [(0, 353)] if whole else None)
                self.check(mp4((pieces, 90000, 72, 264, frames)), [(72, 336)] if whole else None)
        # The shared 48-frame crop applies once to both fixed-size laces.
        half = len(self.raw) // 2
        self.check(matroska((0, [self.raw[:half], self.raw[half:]], 1_000_000, 'fixed', 8)), [(0, 312)])
        # Laces of one Block can also split AUs. A range starts in AU 1.
        pieces, frames = cut(self.raw, o[1] + 10, o[1] + 500, o[3] + 7, o[6] + 300)
        ms = clock(frames)
        for mode in ('xiph', 'ebml'):
            with self.subTest(lacing=mode):
                data = matroska((0, pieces[:3], 0, mode, None), (ms[3], b''.join(pieces[3:]), 0))
                self.check(data, [(0, 353)])
                self.check(data, [(45, 75)], '--start-sample', '45', '--frames', '30')

    def test_split_mp4_timed_continuations(self):
        # Two complete AUs precede the split header. The first AU of the
        # following packet starts after the last seven bytes of AU 2.
        o = self.starts()
        pieces, _ = cut(self.raw, o[2]+1, o[2]+8, o[3]-7, o[8]+1, o[8]+5)
        for scale in (48000, 90000, 10000):
            with self.subTest(scale=scale):
                timed = [90, 10, 20, 210, 10, 20]
                self.check(mp4((pieces, scale, None, 360, timed)), [(0, 353)])
                self.check(mp4((pieces, scale, 72, 264, timed)), [(72, 336)])
        # A short final sample with no new AU cannot claim a track crop.
        self.check(mp4((pieces, 48000, None, 360, [90, 10, 20, 210, 10, 19])), None)

    def test_split_mp4_rounded_prefix(self):
        from truehd_fragmented import fragment, initialization

        a, b, c, *rest = self.aus
        init = initialization(mp4((self.aus, 10000, None, 0)))

        def plain(pieces, ticks):
            data = bytearray(mp4((pieces, 10000, None, 360)))
            struct.pack_into('>I', data, data.index(b'mdhd') + 20, sum(ticks))
            for i, value in enumerate(ticks):
                struct.pack_into('>I', data, data.index(b'stts') + 16 + 8*i, value)
            return data

        # The first 9 ticks allow both 16 and 17 as cumulative endpoints
        # of B. Only 17 gives B its own 8 ticks when it has a pure suffix.
        pieces = [a, b[:1], b[1:], c, *rest]
        for prefix in ([9, 7, 1, 8], [9, 6, 2, 8], [8, 7, 2, 8]):
            with self.subTest(prefix=prefix):
                ticks = prefix + [8, 8, 9] * 2
                self.check(plain(pieces, ticks), [(0, 353)])
                self.check(init + fragment(1, (1, 0, pieces), durations=ticks), [(0, 353)])

        # An ordinary movie can use the original cumulative-only rule
        # when a mixed sample at 16 starts C immediately after B's tail.
        mixed = [a, b[:1], b[1:]+c, *rest]
        ticks = [9, 7, 9] + [8, 8, 9] * 2
        self.check(plain(mixed, ticks), [(0, 353)])
        self.check(init + fragment(1, (1, 0, mixed), durations=ticks), None)

    def test_split_mp4_rejects_ambiguous_rounding(self):
        # At 10 kHz, 80 frames end at tick 16 2/3. Both 16 and 17 are
        # individually plausible endpoints, even though the one-tick sample
        # between them has no AU start.
        o = self.starts()
        pieces, _ = cut(self.raw, o[1] + 100, o[1] + 500)
        self.check(mp4((pieces, 10000, None, 360, [79, 1, 280])), None)

    def test_split_access_unit_cuts(self):
        # Block 0 holds the first bytes of AUs 0 to 3, Block 1 those of AUs
        # 4 to 6 and Block 2 those of AUs 7 and 8. Each Block's padding cuts
        # only its own AUs, never the AU it completes.
        o = self.starts()
        (head, middle, tail), frames = cut(self.raw, o[3] + 100, o[6] + 50)
        self.assertEqual(frames, [160, 120, 80])
        ms = clock(frames)
        for pads, spans in (((0, 1, 0), [(0, 232), (280, 353)]), ((0, -1, 0), [(0, 160), (208, 353)]),
                            ((-2, 0, 0), [(96, 353)]), ((0, 0, 2), None)):
            with self.subTest(padding=pads):
                blocks = [(t, piece, pad * 1_000_000) for t, piece, pad in zip(ms, (head, middle, tail), pads)]
                self.check(matroska(*blocks), spans)
        # A packet with no AU start has no samples for its padding.
        pieces, frames = cut(self.raw, o[1] + 100, o[1] + 500)
        self.assertEqual(frames[1], 0)
        ms = clock(frames)
        for pad in (1_000_000, -1_000_000, 1):
            with self.subTest(continuation_ns=pad):
                blocks = [(ms[0], pieces[0], 0), (ms[1], pieces[1], pad), (ms[2], pieces[2], 0)]
                self.check(matroska(*blocks), None, '--frames', '1')

    def test_split_access_unit_timestamps(self):
        # At 10 µs per tick, one AU is 83 1/3 ticks, beyond the one-tick
        # tolerance. A Block's time is that of the first AU starting in it.
        o = self.starts()
        pieces, frames = cut(self.raw, o[1] + 300, o[1] + 600, o[2] + 10)
        self.assertEqual(frames, [80, 0, 40, 240])
        scale = ebml('2ad7b1', bytes.fromhex('0f4240')), ebml('2ad7b1', (10_000).to_bytes(3, 'big'))
        for ticks, spans in (([0, 167, 167, 250], [(0, 353)]),
                             # Stamped with the AU that the piece continues.
                             ([0, 83, 167, 250], None), ([0, 167, 167, 167], None)):
            with self.subTest(ticks=ticks):
                data = matroska(*[(t, piece, 0) for t, piece in zip(ticks, pieces)]).replace(*scale)
                self.check(data, spans, '--frames', '1' if spans is None else '353')

    def test_segment_continuation_clock(self):
        # At 10 us per tick, each AU advances by 83 1/3 ticks. All the
        # Blocks continuing it describe the same nominal endpoint.
        scale = ebml('2ad7b1', bytes.fromhex('0f4240')), ebml('2ad7b1', (10_000).to_bytes(3, 'big'))
        command = [self.decoder, '--presentation', '3', '--segment']
        a, b, c = (3, 7, 1), (1, 2, 3), (11, 12, 13)
        head, middle, tail = fourth(THREE, 0, values=a), minor(1, b), minor(2, c)
        last = minor(3, a)
        expected = pcm([a] * 40 + [b] * 40 + [c] * 40 + [a] * 40)

        def programme(prefix, split, suffix, ticks):
            x, y, z = (5100 + t for t in ticks)
            # The Block finishing the split also starts one or two AUs.
            # Its own clock governs the following Block.
            end = z + (84 if prefix else 167)
            return matroska((0, head, 0), (5100, prefix + split[:1], 0),
                            (x, [split[1:2], split[2:8]], 0, 'xiph', None),
                            (y, split[8:31], 0), (z, split[31:] + suffix, 0), (end, last, 0)).replace(*scale)

        # The previous programme also probes the new restart. A later
        # split is checked by playback after the first AU was accepted.
        for prefix, split, suffix, low in ((b'', head, middle + tail, 83), (head, middle, tail, 166)):
            with self.subTest(ticks=low):
                good = programme(prefix, split, suffix, (low + 1, low, low + 1))
                self.check_tool(good, [*command, '1'], expected)
                for ticks in ((low, low + 1, low + 2), (low + 1, low, low - 1)):
                    bad = programme(prefix, split, suffix, ticks)
                    self.check_tool(bad, [*command, '1'], None)
                    self.check_tool(bad, [*command, '0'], pcm([a] * 40) if prefix else None)

        # A continuation-only Block completes a restart at sample 65536-40.
        # A lost AU can then explain a zero clock at tick 166 from the
        # original Block, or at 168 from the last continuation at tick 84.
        restart = fourth(THREE, 0, time=65536 - 80, values=a)
        for tick in (166, 168, 169):
            data = matroska((0, restart[:1], 0), (84, restart[1:], 0), (tick, head, 0)).replace(*scale)
            self.check_tool(data, [*command, '1'], pcm([a] * 40) if tick == 169 else None)

    def test_split_access_unit_ends(self):
        o = self.starts()
        pieces, frames = cut(self.raw, o[8] + 500)
        ms = clock(frames)
        for name, tail in (('short tail', pieces[1][:-2]), ('missing tail', b'')):
            stream = [pieces[0]] + ([tail] if tail else [])
            with self.subTest(case=name):
                self.check(matroska(*[(t, piece, 0) for t, piece in zip(ms, stream)]), None, '--frames', '1')
                self.check(mp4((stream, 48000, 0, 80, frames[:len(stream)])), None, '--frames', '1')
        # Programme boundaries must be between complete AUs.
        first = fourth(THREE, 0, values=(3, 7, 1)) + minor(1, (5, 6, 7))
        head = fourth(THREE, 0, values=(1, 2, 3))
        tail = minor(1, (11, 12, 13))
        command = [self.decoder, '--presentation', '3', '--segment']
        joined = matroska((0, first[:-100], 0), (1, first[-100:], 0), (51, head + tail[:9], 0), (52, tail[9:], 0))
        self.check_tool(joined, [*command, '0'], pcm([(3, 7, 1)] * 40 + [(5, 6, 7)] * 40))
        self.check_tool(joined, [*command, '1'], pcm([(1, 2, 3)] * 40 + [(11, 12, 13)] * 40))
        # The boundary probe can use the whole first Block, including
        # a restart AU split between its laces.
        laced = matroska((0, first, 0), (51, [head[:1], head[1:] + tail], 0, 'xiph', None))
        self.check_tool(laced, [*command, '1'], pcm([(1, 2, 3)] * 40 + [(11, 12, 13)] * 40))
        # Split the length of the initial restart and the major sync of the
        # next. Only the Block containing each AU start owns its padding.
        split = matroska((0, first[:1], -20833), (1, first[1:], 0), (51, head[:5], 20833),
                         (52, [head[5:7], head[7:11]], 0, 'xiph', None), (52, head[11:]+tail, -41667))
        self.check_tool(split, [*command, '0'], pcm([(3, 7, 1)] * 39 + [(5, 6, 7)] * 40))
        self.check_tool(split, [*command, '1'], pcm([(1, 2, 3)] * 39 + [(11, 12, 13)] * 38))
        # The final substream's previous-check byte is only visible
        # after reading past the Block containing the major sync.
        chained = fourth(THREE, 0, check=1)
        for name, blocks in (('unfinished programme', [(0, first[:-100], 0), (51, head, 0)]),
                             ('previous check', [(0, first, 0), (51, chained[:100], 0), (52, chained[100:], 0)]),
                             ('incomplete restart', [(0, first, 0), (51, head[:100], 0), (52, head[100:-1], 0)]),
                             ('gap inside restart', [(0, first, 0), (51, head[:100], 0), (92, head[100:], 0)]),
                             ('reversed timestamp', [(0, first, 0), (51, head[:100], 0), (42, head[100:], 0)])):
            with self.subTest(case=name):
                for segment in ('0', '1'):
                    self.check_tool(matroska(*blocks), [*command, segment], None)

    def test_split_mp4_replays(self):
        # Edit starts 40 and 200 fall in AUs whose last bytes are in the
        # next sample, so each replay restores a state before that AU.
        o = self.starts()
        pieces, frames = cut(self.raw, o[1] + 300, o[5] + 100, o[7] + 10)
        for edits, spans in ((((40, 60), (200, 50), (40, 60)), [(40, 100), (200, 250), (40, 100)]),
                             (((300, 53), (40, 60)), [(300, 353), (40, 100)])):
            extent = sum(duration for _, duration in edits)
            with self.subTest(edits=edits):
                self.check(mp4((pieces, 48000, None, extent, frames), elst=edit_list(*edits)), spans)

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
        # Interleave independent cursors while rejecting the truncated file.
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
    if '--core' in sys.argv:
        sys.argv.remove('--core')
        ContainerTests.exe = None
        ContainerTests.probe = sys.argv.pop(1)
        ContainerTests.decoder = sys.argv.pop(1)
        ContainerTests.seek = sys.argv.pop(1)
    else:
        ContainerTests.exe = sys.argv.pop(1)
        ContainerTests.decoder = sys.argv.pop(1)
        ContainerTests.probe = sys.argv.pop(1)
    ContainerTests.inputs = sys.argv.pop(1)
    if '--binaural' in sys.argv:
        sys.argv.remove('--binaural')
    unittest.main()
