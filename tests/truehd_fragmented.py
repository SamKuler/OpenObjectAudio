# SPDX-License-Identifier: Apache-2.0
"""Local mlpa fragments over self-authored TrueHD signals. Add --ffmpeg for muxer interop."""
from itertools import accumulate, product
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, full, words
from truehd_containers import access_units, audible, cut, edit_list, mp4
from truehd_eight import pcm, surround
from truehd_pcm import AU_FRAMES, FFMPEG, encode
from truehd_fourth import THREE, audio_unit, evolution, fourth, plain_block
from truehd_render import FRAME_BYTES_51, points, ramp, timeline
from truehd_render_clock import levels, stream


def initialization(data, tracks=1):
    """Reuse the mlpa description and leave sample tables for the fragments."""
    out = bytearray()
    while data:
        size, kind = struct.unpack_from('>I4s', data)
        body, data = data[8:size], data[size:]
        if kind in (b'mdat', b'stss'):
            continue
        if kind in (b'moov', b'trak', b'mdia', b'minf', b'stbl'):
            body = initialization(body)
            if kind == b'moov':
                body += box('mvex', b''.join(full('trex', words(i + 1, 1, 0, 0, 0)) for i in range(tracks)))
        elif kind == b'mdhd':
            body = body[:16] + words(0) + body[20:]  # Keep the track clock, clear the duration.
        elif kind in (b'stts', b'stsc', b'stco'):
            body = words(0, 0)
        elif kind == b'stsz':
            body = words(0, 0, 0)
        out.extend(box(kind.decode(), body))
    return bytes(out)


def fragment(number, *runs, durations=None, default_duration=40):
    """Runs in mdat order. Each track supplies its decode time on the first run."""
    head = full('mfhd', words(number))

    def moof(offset):
        tracks = {}
        ticks = iter(durations) if durations is not None else None
        for track_id, start, units in runs:
            if start is not None:
                track = box('tfhd', words(0x020038, track_id, default_duration, len(units[0]), 0x01010000))
                tracks[track_id] = track + box('tfdt', words(1 << 24) + start.to_bytes(8, "big"))
            if ticks is None:
                run = box('trun', words(0x201, len(units), offset, *map(len, units)))
            else:
                rows = b''.join(words(next(ticks), len(au)) for au in units)
                run = box('trun', words(0x301, len(units), offset) + rows)
            tracks[track_id] += run
            offset += sum(map(len, units))
        return box('moof', head + b''.join(box('traf', track) for track in tracks.values()))

    media = b''.join(au for _, _, units in runs for au in units)
    return moof(len(moof(0)) + 8) + box('mdat', media)


def sidx(parts, start=0, *, track=1, offset=0, duration=120, version=1, scale=48000):
    rows = b''.join(words(len(part), duration, 0) for part in parts)
    clock = struct.pack('>QQ' if version else '>II', start, offset)
    return box('sidx', words(version << 24, track, scale) + clock + words(len(parts)) + rows)


def index(entries, *, version=1, flags=0, widths=(1, 1, 1), sample=1):
    fmt = '>QQ' if version else '>II'
    sizes = sum((width - 1) << shift for width, shift in zip(widths, (4, 2, 0)))
    numbers = b''.join(n.to_bytes(width, 'big') for n, width in zip((1, 1, sample), widths))
    rows = b''.join(struct.pack(fmt, start, offset) + numbers for start, offset in entries)
    table = box('tfra', words(version << 24 | flags, 1, sizes, len(entries)) + rows)
    return box('mfra', table + full('mfro', words(8 + len(table) + 16)))


def retimed(units, scale, *, rate=48000, channels=8, edits=None, movie_clock=48000, frames=None, origin=0):
    """Absolute sample boundaries in media ticks, with an independent movie clock."""
    if frames is None:
        frames = [AU_FRAMES[rate]] * len(units)
    init = initialization(mp4((units, scale, None, 0, frames), rate=rate, channels=channels,
                              elst=edits, movie_clock=movie_clock))
    ticks = [origin + n * scale // rate for n in accumulate(frames, initial=0)]
    durations = [b - a for a, b in zip(ticks, ticks[1:])]
    entries, output = [], bytearray(init)
    # Split at non-integral boundaries. Use tfhd defaults for the first
    # sample, then explicit trun durations including a second run.
    for n, (a, b) in enumerate(zip((0, 1, 5), (1, 5, len(units))), 1):
        runs = [(1, ticks[a], units[a:b])]
        if n == 2:
            runs = [(1, ticks[a], units[a:a+2]), (1, None, units[a+2:b])]
        part = fragment(n, *runs, durations=None if n == 1 else durations[a:b],
                        default_duration=durations[a])
        output += sidx([part], ticks[a], duration=ticks[b] - ticks[a], scale=scale)
        entries.append((ticks[a], len(output)))
        output += part
    return bytes(output) + index(entries)


# Each media start rounds up after removing the 90 kHz origin. Clip the
# fourth window at 3137, then retain even instants for headphones. Gaps
# use cumulative movie intervals [0,5), [1321,1328) and [2104,2105).
COVERED_RUNS = {
    '5.1': [5, (2349, 3099), (14, 580), 7, (856, 1209), (2749, 3137), 1, (1335, 1652)],
    'binaural': [3, (1175, 1550), (7, 290), 3, (428, 605), (1375, 1569), 1, (668, 826)],
}


def covered_movie96(clock, *, tail_delta=0, repeat=False):
    """Two object swaps with finite coverage on a 96 kHz source and a 90 kHz track."""
    # The three activations are 7, 893, 2249 or 14, 906, 2258. Each
    # duration reaches the next activation, the last one reaches 3200.
    first, second, last = (886, 1356, 951) if clock == 'pcm' else (446, 676, 471)
    direct = points('L', 'R', lfe=True, snap=True, timing=ramp(64))
    swapped = points('R', 'L', lfe=True, snap=True, timing=ramp(64))
    events = {0: evolution(direct, 7, duration=first), 11: evolution(swapped, 13, duration=second),
              28: evolution(direct, 9, duration=last + tail_delta)}
    if repeat:
        # Announce both swaps ahead of time. The second crosses two restarts.
        ticks = 80 if clock == 'pcm' else 40
        events[1] = evolution(swapped, 10*ticks + 13, duration=second)
        events[12] = evolution(direct, 16*ticks + 9, duration=last + tail_delta)
    lower = [plain_block([0] * n, size=80) for n in (2, 6, 8)]
    units = []
    for au in range(40):
        time = (65521 + au * 80) % 65536
        extra = events.get(au, b'')
        if au % 13 == 0:
            units.append(fourth(THREE, 0, rate=1, time=time, values=levels(au), steps=(14,) * 3,
                                extra=extra, pad=63 if au == 39 else 0))
        else:
            units.append(audio_unit(b'', lower + [plain_block(levels(au), size=80)], extra, time - 80, 0))
    raw = b''.join(units)
    # The first length word crosses a moof. Subsequent cuts split the
    # activation AUs and a restart. The odd absolute tfdt exceeds 2**53.
    offsets = list(accumulate(map(len, units), initial=0))
    pieces, frames = cut(raw, 1, *(offsets[i] + 1 for i in (4, 11, 13, 28, 38)), rate=96000)
    origin = (1 << 54) + 13
    edits = edit_list((-1, 5), (origin + 2202, 750), (origin + 13, 566), (-1, 7),
                      (origin + 802, 353), (origin + 2577, 423), (-1, 1), (origin + 1251, 317), version=1)
    movie = retimed(pieces, 90000, rate=96000, edits=edits, movie_clock=96000, frames=frames, origin=origin)
    return raw, movie


def split_fragments(units, *, edits=None, movie_clock=48000, scale=48000):
    """Cross the first moof with just one byte, then straddle trun and moof boundaries."""
    starts = list(accumulate(map(len, units), initial=0))
    pieces, frames = cut(b''.join(units), 1, starts[1] + 5, starts[3] + 2, starts[5] + 6, starts[7] + 1)
    return retimed(pieces, scale, frames=frames, edits=edits, movie_clock=movie_clock)


class FragmentedTruehd(unittest.TestCase):
    def setUp(self):
        self.raw = timeline()
        self.units = access_units(self.raw)
        self.init = initialization(mp4((self.units, 48000, 0, 0)))
        self.parts = [fragment(i + 1, (1, 120 * i, self.units[3*i:3*i+3])) for i in range(3)]
        self.entries = [(120 * i, len(self.init) + sum(map(len, self.parts[:i]))) for i in range(3)]
        self.body = self.init + b''.join(self.parts)
        self.end = index(self.entries)
        self.slots = pcm([(64 << 14, -96 << 14, (32 + i // 40) << 14) for i in range(353)])

    def run_tool(self, command, data, *options, valid=True):
        with tempfile.TemporaryDirectory() as root:
            source, output = Path(root) / 'input', Path(root) / 'output'
            source.write_bytes(data)
            result = subprocess.run([*command, *options, source, output], capture_output=True)
            self.assertEqual(result.returncode, 0 if valid else 1, result.stderr)
            if valid:
                return output.read_bytes()
            self.assertFalse(output.exists())

    def test_covered_movie_source_signals(self):
        # The coded projection has the same three PCM columns under
        # either timing convention. Rendering also validates coverage.
        slots = pcm(tuple(v << 14 for v in levels(i // 80)) for i in range(3137))
        expected = audible(slots, COVERED_RUNS['5.1'], 9)
        for clock, other in [('pcm', 'metadata-48k'), ('metadata-48k', 'pcm')]:
            _, movie = covered_movie96(clock)
            self.assertEqual(self.run_tool(self.decode, movie), expected)
            self.run_tool(self.render, movie, valid=False)
            self.run_tool(self.render, movie, '--evolution-clock', other, valid=False)

    def test_segment_headers(self):
        # Local concatenation of init + (styp, sidx, moof, mdat) segments.
        brand = box("styp", b"msdh" + words(0) + b"msdhmsix")
        pieces = [brand + sidx([part], 120 * i) + part for i, part in enumerate(self.parts)]
        data = self.init + b"".join(pieces)
        self.assertEqual(self.run_tool(self.decode, data), self.slots)
        self.assertEqual(self.run_tool(self.render, data), self.run_tool(self.render, self.raw))
        for damaged in (data + brand, self.init + pieces[0] + pieces[-1],
                        self.init + box("styp", b"msdh" + words(0) + b"bad") + self.parts[0]):
            self.run_tool(self.decode, damaged, valid=False)

    def test_fragment_origin_and_navigation(self):
        origin = (1 << 33) + 9
        times = [origin + i * 120 for i in range(3)]
        parts = [fragment(i + 1, (1, ts, self.units[3*i:3*i+3])) for i, ts in enumerate(times)]
        directory = sidx(parts, origin)
        entries = [(ts, pos + len(directory)) for ts, (_, pos) in zip(times, self.entries)]
        # Absolute tfdt, sidx and tfra coexist with a zero-based PCM cursor.
        media = self.init + directory + b''.join(parts)
        self.assertEqual(self.run_tool(self.decode, media + index(entries)), self.slots)
        elst = edit_list((origin + 16, 187), version=1)
        init = initialization(mp4((self.units, 48000, None, 187), elst=elst))
        self.assertEqual(self.run_tool(self.decode, init + directory + b''.join(parts)),
                         self.slots[16*9:203*9])
        before = initialization(mp4((self.units, 48000, None, 40), elst=edit_list((origin - 1, 40), version=1)))
        for invalid in (before + b''.join(parts), self.init + sidx(parts, origin + 1) + b''.join(parts),
                        media + index([(ts - 1, pos) for ts, pos in entries]),
                        self.init + fragment(1, (1, (1 << 63) - 1, self.units))):
            self.run_tool(self.decode, invalid, valid=False)

    def test_media_timebase(self):
        for tool in (self.decode, self.render):
            raw = self.run_tool(tool, self.raw)
            for scale in (90000, 10000, 44100):
                with self.subTest(scale=scale, tool=tool[0]):
                    self.assertEqual(self.run_tool(tool, retimed(self.units, scale)), raw)

    def test_split_access_units(self):
        # Each sample owns one AU. Its last ten bytes move to the next sample.
        cuts = [n - 10 for n in accumulate(map(len, self.units[:-1]))]
        single = self.init + fragment(1, (1, 0, cut(self.raw, *cuts)[0]))
        self.assertEqual(self.run_tool(self.decode, single), self.slots)
        # The first and last fragment breaks are inside AU length fields.
        # Middle samples start two AUs apiece. The last AU has 33 valid frames.
        edits = edit_list((315, 45), (-1, 5), (40, 60), (200, 50), (40, 60))
        replay = split_fragments(self.units, edits=edits)
        for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
            raw = self.slots if command == self.decode else self.run_tool(command, self.raw)
            for scale in (10000, 90000):
                with self.subTest(scale=scale, tool=command[0]):
                    self.assertEqual(self.run_tool(command, split_fragments(self.units, scale=scale)), raw)
            expected = audible(raw, [(315, 353), 5, (40, 100), (200, 250), (40, 100)], stride)
            self.assertEqual(self.run_tool(command, replay), expected)
            excerpt = self.run_tool(command, replay, '--start-sample', '35', '--frames', '12')
            self.assertEqual(excerpt, expected[35*stride:47*stride])

    def test_timed_continuations(self):
        # A's rate nibble and B's first byte are in the same sample.
        # The final restart crosses a moof, ending with a pure continuation.
        a, b, *rest = self.units
        pieces = [a[:1], a[1:5], a[5:8], a[8:] + b, b''.join(rest[:-1]) + rest[-1][:1], rest[-1][1:]]
        for scale in (48000, 90000, 10000):
            with self.subTest(scale=scale):
                movie = retimed(pieces, scale, frames=[10, 10, 20, 40, 250, 30])
                self.assertEqual(self.run_tool(self.decode, movie), self.slots)
                self.assertEqual(self.run_tool(self.render, movie), self.run_tool(self.render, self.raw))

    def test_split_sample_clocks(self):
        # At 10 kHz the first two packets each own two AU starts. The
        # cumulative endpoints round to 16 or 17, then 33 or 34 ticks.
        init = initialization(mp4((self.units, 10000, None, 0)))
        starts = list(accumulate(map(len, self.units), initial=0))
        pieces, _ = cut(self.raw, starts[1] + 1, starts[3] + 1)

        def movie(durations):
            first = fragment(1, (1, 0, pieces[:1]), durations=durations[:1])
            second = fragment(2, (1, durations[0], pieces[1:]), durations=durations[1:])
            return init + first + second

        self.assertEqual(self.run_tool(self.decode, movie([16, 17, 42])), self.slots)
        for label, durations in (
                ('duration outside one tick', [16, 18, 41]),
                ('phase drifts across moof', [16, 16, 42]),
                ('last sample uses audible duration', [16, 17, 41])):
            with self.subTest(error=label):
                self.run_tool(self.decode, movie(durations), '--frames', '1', valid=False)
        # A one-tick continuation can hide between the rounded endpoints.
        tail, _ = cut(self.raw, starts[1] + 1, starts[1] + 7)
        for duration in (0, 1):
            part = fragment(1, (1, 0, tail), durations=[16, duration, 59 - duration])
            self.run_tool(self.decode, init + part, '--frames', '1', valid=False)
        # Packing several AUs cannot turn a sub-tick AU clock into a valid one.
        coarse = initialization(mp4((self.units, 1000, None, 0)))
        part = fragment(1, (1, 0, pieces), durations=[1, 2, 4])
        self.run_tool(self.decode, coarse + part, valid=False)

    def test_inconsistent_fragment_ticks(self):
        init = initialization(mp4((self.units, 10000, None, 0)))
        # Every 40 samples occupy 8 1/3 ticks. Boundary 3 must land at
        # tick 25 even if all the individual durations look plausible.
        for ticks in ([8, 8, 8, 9, 9, 8, 8, 8, 9], [9, 7, 9, 8, 8, 9, 8, 8, 9],
                      [8, 8, 9, 8, 8, 9, 8, 8, 8]):
            part = fragment(1, (1, 0, self.units), durations=ticks)
            self.run_tool(self.decode, init + part, '--frames', '1', valid=False)
        self.run_tool(self.decode, init + fragment(1, (1, 0, self.units), default_duration=8), valid=False)

    def test_continuous_fragments(self):
        global_index = sidx(self.parts, version=0)
        shifted = [(time, pos + len(global_index)) for time, pos in self.entries]
        local = b''.join(sidx([part], 120 * i) + part for i, part in enumerate(self.parts))
        files = {
            'mfra': self.body + self.end,
            'no index': self.body,
            'per-fragment sidx': self.init + local,
            'v0 global sidx and tfra': self.init + global_index + b''.join(self.parts) + index(shifted, version=0),
        }
        for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
            expected = self.run_tool(command, self.raw)
            self.assertEqual(len(expected), 353 * stride)
            if command == self.decode:
                self.assertEqual(expected, self.slots)
            for name, data in files.items():
                with self.subTest(tool=command[0], index=name):
                    self.assertEqual(self.run_tool(command, data), expected)
                    # Both transitions occur between minor AUs, before the terminal padding.
                    excerpt = self.run_tool(command, data, '--start-sample', '117', '--frames', '126')
                    self.assertEqual(excerpt, expected[117*stride:243*stride])

    def test_fragmented_edit(self):
        # 451 ticks at 90 kHz retain 241 sample instants across two fragment boundaries.
        init = initialization(mp4((self.units, 48000, 73, 451), movie_clock=90000))
        data = init + sidx(self.parts) + b''.join(self.parts)
        for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
            expected = self.run_tool(command, self.raw)
            self.assertEqual(self.run_tool(command, data), expected[73*stride:314*stride])
            excerpt = self.run_tool(command, data, '--start-sample', '44', '--frames', '126')
            self.assertEqual(excerpt, expected[117*stride:243*stride])
            self.run_tool(command, data, '--start-sample', '240', '--frames', '2', valid=False)
        fast = full('elst', words(1, 120, 0, 2 << 16))
        invalid = initialization(mp4((self.units, 48000, None, 120), elst=fast))
        self.run_tool(self.decode, invalid + b''.join(self.parts), valid=False)

    def test_multiple_edits_across_fragments(self):
        # The first gap hides the event at 87. The next two spans both
        # fall in AU 3 and the fourth straddles the last moof boundary.
        edits = [(0, 76), (120, 7), (128, 26), (233, 36), (344, 8), (351, 16)]
        spans = [(0, 41), (120, 124), (128, 142), (233, 253), (344, 349), (351, 353)]
        extent = sum(duration for _, duration in edits)
        payload = sidx(self.parts) + b''.join(self.parts)
        for version in (0, 1):
            data = initialization(mp4((self.units, 48000, None, extent), movie_clock=90000,
                                      elst=edit_list(*edits, version=version))) + payload
            for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
                with self.subTest(version=version, tool=command[0]):
                    raw = self.slots if command == self.decode else self.run_tool(command, self.raw)
                    audible = b''.join(raw[a*stride:b*stride] for a, b in spans)
                    self.assertEqual(self.run_tool(command, data), audible)
                    excerpt = self.run_tool(command, data, '--start-sample', '40', '--frames', '8')
                    self.assertEqual(excerpt, audible[40*stride:48*stride])
        # A 0/0 delay_moov placeholder is meaningful only as a single row.
        invalid = initialization(mp4((self.units, 48000, None, 40), elst=edit_list((0, 0), (120, 40))))
        self.run_tool(self.decode, invalid + payload, '--frames', '1', valid=False)

    def test_replayed_edits_across_fragments(self):
        # A starts in the first fragment and ends in the second, B crosses
        # the last moof boundary. The second A replays from a state saved
        # in the first fragment. The overlap repeats sample 134 in AU 3.
        payload = sidx(self.parts) + b''.join(self.parts)
        # Each excerpt crosses the first pass boundary.
        cases = (([(100, 40), (230, 60), (100, 40)], [(100, 140), (230, 290), (100, 140)], (30, 50)),
                 ([(230, 60), (100, 40)], [(230, 290), (100, 140)], (50, 20)),
                 ([(115, 20), (134, 20)], [(115, 135), (134, 154)], (15, 10)))
        for (edits, spans, (start, count)), version in product(cases, (0, 1)):
            extent = sum(duration for _, duration in edits)
            data = initialization(mp4((self.units, 48000, None, extent),
                                      elst=edit_list(*edits, version=version))) + payload
            for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
                with self.subTest(edits=edits, version=version, tool=command[0]):
                    raw = self.slots if command == self.decode else self.run_tool(command, self.raw)
                    expected = audible(raw, spans, stride)
                    self.assertEqual(self.run_tool(command, data), expected)
                    excerpt = self.run_tool(command, data, '--start-sample', str(start), '--frames', str(count))
                    self.assertEqual(excerpt, expected[start*stride:(start+count)*stride])

    def test_leading_empty_edit(self):
        # 1001 ticks at 90 kHz are 533 13/15 frames, so media sample 73
        # plays at output frame 534. FFmpeg's fragmented muxer leaves the
        # media edit open-ended. A positive duration ends on the movie clock.
        payload = sidx(self.parts) + b''.join(self.parts)
        cases = (((-1, 1001), (73, 0)), [534, (73, 353)]), (((-1, 1001), (73, 451)), [534, (73, 314)])
        for (edits, spans), version in product(cases, (0, 1)):
            init = initialization(mp4((self.units, 48000, None, 1452), movie_clock=90000,
                                      elst=edit_list(*edits, version=version)))
            for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
                with self.subTest(edits=edits, version=version, tool=command[0]):
                    raw = self.slots if command == self.decode else self.run_tool(command, self.raw)
                    expected = audible(raw, spans, stride)
                    self.assertEqual(self.run_tool(command, init + payload), expected)
                    # Both fragment boundaries follow the first media sample.
                    excerpt = self.run_tool(command, init + payload, '--start-sample', '520', '--frames', '200')
                    self.assertEqual(excerpt, audible(raw, [14, (73, 259)], stride))
                    self.assertEqual(self.run_tool(command, init + payload, '--frames', '534'), bytes(534 * stride))
        # Only a final media edit following an empty edit can be open-ended.
        for bad in (edit_list((73, 0)), edit_list((-1, 1001), (73, 0), (200, 40)),
                    edit_list((-1, 1001), (-1, 0))):
            invalid = initialization(mp4((self.units, 48000, None, 1001), movie_clock=90000, elst=bad))
            self.run_tool(self.decode, invalid + payload, '--frames', '1', valid=False)

    def test_interleaved_empty_edits(self):
        # At 72 kHz, ticks 61, 62, 63 and 123 end at frames 41, 42, 42
        # and 82. The open-ended replay runs to the actual 353-frame end.
        payload = sidx(self.parts) + b''.join(self.parts)
        for version in (0, 1):
            for last, spans in [([(77, 0)], [(110, 151), 1, (77, 353)]),
                                ([(311, 60), (-1, 9)], [(110, 151), 1, (311, 351), 6])]:
                edits = edit_list((110, 61), (-1, 1), (-1, 1), *last, version=version)
                init = initialization(mp4((self.units, 48000, None, 0), movie_clock=72000, elst=edits))
                for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
                    raw = self.slots if command == self.decode else self.run_tool(command, self.raw)
                    self.assertEqual(self.run_tool(command, init + payload), audible(raw, spans, stride))

    def test_variable_index_numbers(self):
        for widths in [(2, 4, 3), (3, 1, 2), (4, 3, 1)]:
            with self.subTest(widths=widths):
                data = self.body + index(self.entries, widths=widths)
                self.assertEqual(self.run_tool(self.decode, data), self.slots)
        wrong = self.body + index(self.entries, widths=(1, 2, 4), sample=65537)
        self.run_tool(self.decode, wrong, valid=False)

    def test_sparse_companion_index(self):
        # The second track skips the middle fragment. Its global sidx
        # counts only its two fragments, so its last reference starts early.
        u = self.units
        init = initialization(mp4((u, 48000, 0, 0), (u, 48000, 0, 0)), tracks=2)
        first = fragment(1, (1, 0, u[:3]), (2, 0, u[:3]))
        middle = fragment(2, (1, 120, u[3:6]))
        last = fragment(3, (1, 240, u[6:]), (2, 120, u[3:6]))
        companion = sidx([first, last], track=2)
        audio = sidx([first, middle, last], offset=len(companion))
        data = init + audio + companion + first + middle + last
        self.assertEqual(self.run_tool(self.decode, data, '--stream', '0'), self.slots)
        self.run_tool(self.decode, data, '--stream', '1', valid=False)

    def test_interleaved_runs(self):
        u, short = self.units, [surround()]
        init = initialization(mp4((u, 48000, 0, 0), (short, 48000, None, 0)), tracks=2)
        runs = [(1, 0, u[:3]), (1, None, u[3:4]), (2, 0, short), (1, None, u[4:5]), (1, None, u[5:])]
        part = fragment(1, *runs, durations=[40] * 10)
        head = init + sidx([part], duration=360)
        self.assertEqual(self.run_tool(self.decode, head + part, '--stream', '0'), self.slots)
        self.assertEqual(self.run_tool([self.decoder], head + part, '--stream', '1'),
                         pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 40))
        # The final AU retains 33 frames but occupies 40 on the coded clock.
        bad = fragment(1, *runs, durations=[40] * 9 + [33])
        self.run_tool(self.decode, head + bad, '--stream', '0', '--frames', '1', valid=False)
        # Exchange two equal-sized runs. Coverage is still complete, but the
        # track now goes backwards in the mdat. Stream 1 remains untouched.
        second = part.index(b'trun', part.index(b'trun') + 4) + 12
        third = part.index(b'trun', second + 4) + 12
        reversed_runs = bytearray(part)
        reversed_runs[second:second+4], reversed_runs[third:third+4] = part[third:third+4], part[second:second+4]
        self.run_tool([self.decoder], head + reversed_runs, '--stream', '1', valid=False)
        overlap = bytearray(part)
        struct.pack_into('>I', overlap, third, struct.unpack_from('>I', part, third)[0] - 1)
        self.run_tool([self.decoder], head + overlap, '--stream', '1', valid=False)

    def test_track_selection(self):
        short = [surround()]
        init = initialization(mp4((short, 48000, None, 0), (self.units, 48000, 0, 0)), tracks=2)
        first = fragment(1, (1, 0, short), (2, 0, self.units[:3]))
        second_index = sidx([first], track=2)
        first_index = sidx([first], offset=len(second_index), duration=40)
        rest = fragment(2, (2, 120, self.units[3:]))
        data = init + first_index + second_index + first + sidx([rest], 120, track=2, duration=240) + rest
        self.run_tool([self.decoder], data, valid=False)
        self.assertEqual(self.run_tool([self.decoder], data, '--stream', '0'),
                         pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 40))
        self.assertEqual(self.run_tool(self.decode, data, '--stream', '1'), self.slots)
        self.assertEqual(self.run_tool(self.render, data, '--stream', '1'), self.run_tool(self.render, self.raw))
        # Shift the unselected run into the selected track's first byte.
        overlap = bytearray(data)
        pos = overlap.index(b'trun') + 12
        struct.pack_into('>I', overlap, pos, struct.unpack_from('>I', overlap, pos)[0] + 1)
        self.run_tool(self.decode, overlap, '--stream', '1', '--frames', '1', valid=False)
        # A second trex and traf can claim bytes even when the movie has
        # only one track. The selected stream still demuxes in full.
        orphan = initialization(mp4((self.units, 48000, 0, 0)), tracks=2)
        self.run_tool(self.decode, orphan + fragment(1, (1, 0, self.units), (2, 0, short)), valid=False)

    def test_inconsistent_segment_index(self):
        first, middle, last = self.parts
        head = sidx([first]) + first
        mid = sidx([middle], 120) + middle
        tail = sidx([last], 240) + last
        cases = {
            'offset': sidx([first], offset=1) + first + mid + tail,
            'length': sidx([first[:-1]]) + first + mid + tail,
            'time': head + sidx([middle], 121) + middle + tail,
            'duration': head + mid + sidx([last], 240, duration=113) + last,
            'missing reference': sidx(self.parts) + first + middle,
            'dangling sidx': head + mid + sidx([last], 240),
        }
        for name, payload in cases.items():
            with self.subTest(name=name):
                self.run_tool(self.decode, self.init + payload, '--frames', '1', valid=False)

    def test_incomplete_or_inconsistent_fragments(self):
        first, middle, last = self.parts
        units = self.units[3:6]
        wrong_clock = fragment(2, (1, 121, units))
        wrong_sequence = fragment(4, (1, 120, units))
        bad_offset = self.entries.copy()
        bad_offset[1] = (120, bad_offset[1][1] + 1)
        # A sample table can expose a clean set of AUs while leaving
        # extra bytes at the end of the final mdat.
        extra = bytearray(last + b'\0')
        size_at = extra.index(b'mdat') - 4
        struct.pack_into('>I', extra, size_at, len(extra) - size_at)
        cases = {
            'missing first': self.init + middle + last + self.end,
            'missing middle': self.init + first + last + self.end,
            'missing tail': self.init + first + middle + self.end,
            'short final payload': self.body[:-1] + self.end,
            'short unindexed payload': self.body[:-1],
            'short footer': self.body + self.end[:-1],
            # The final mdat and trun describe all stored bytes, but the
            # last packet begins an AU whose length field never finishes.
            'missing continuation': self.init + first + middle +
                fragment(3, (1, 240, self.units[6:8] + [self.units[-1][:1]])),
            'short AU in complete mdat': self.init + first + middle +
                fragment(3, (1, 240, self.units[6:8] + [self.units[-1][:-2]])),
            'unindexed payload': self.init + first + middle + extra + self.end,
            'sequence': self.init + first + wrong_sequence + last + self.end,
            'decode time': self.init + first + wrong_clock + last + self.end,
            'index position': self.body + index(bad_offset),
            'reserved tfra flags': self.body + index(self.entries, flags=1),
        }
        for name, data in cases.items():
            with self.subTest(name=name):
                self.run_tool(self.decode, data, '--frames', '1', valid=False)

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg compatibility tracks')
    def test_ffmpeg_track_rates(self):
        # For multichannel inputs presentation 2 copies presentation 1.
        # Every input has seven padding frames in its final AU.
        variants = [('mkv', ()), ('plain.mp4', ()),
                    ('fragments.mp4', ('-movflags', 'delay_moov+dash', '-frag_duration', '3000'))]
        layouts = ((2, 'stereo'), (4, '4.0'), (5, '4.1'), (6, '5.1(side)'))
        for rate, (channels, layout) in product(AU_FRAMES, layouts):
            with self.subTest(rate=rate, layout=layout), tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp) / 'audio.thd'
                expected = encode(source, channels, 'tones', 22 * AU_FRAMES[rate] - 7, 8, rate, layout=layout)
                presentations = (0,) if channels == 2 else (1, 2)
                units = access_units(source.read_bytes())
                for scale in (90000, 10000):
                    fragments = retimed(units, scale, rate=rate, channels=channels)
                    for index in presentations:
                        with self.subTest(container="retimed", scale=scale, presentation=index):
                            command = [self.decoder, '--presentation', str(index)]
                            self.assertEqual(self.run_tool(command, fragments), expected)
                for name, flags in variants:
                    with self.subTest(container=name):
                        path = Path(tmp) / f'audio.{name}'
                        subprocess.run([*FFMPEG, '-f', 'truehd', '-i', source, '-c', 'copy',
                                        '-strict', '-2', *flags, path], check=True)
                        data = path.read_bytes()
                        for index in presentations:
                            with self.subTest(presentation=index):
                                command = [self.decoder, '--presentation', str(index)]
                                self.assertEqual(self.run_tool(command, data), expected)

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional local DASH media segments')
    def test_ffmpeg_dash_segments(self):
        for objects in (False, True):
            with self.subTest(objects=objects), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                source = root / 'input.thd'
                if objects:
                    source.write_bytes(stream(240 * 40))
                    tool = self.render
                    expected = self.run_tool(tool, source.read_bytes())
                else:
                    tool = [self.decoder, '--presentation', '0']
                    expected = encode(source, 2, 'tones', 240 * 40 - 7, 8)
                subprocess.run([*FFMPEG, '-f', 'truehd', '-i', source, '-c:a', 'copy', '-strict', '-2',
                                '-f', 'dash', '-format_options', 'strict=-2', '-seg_duration', '0.050',
                                root / 'audio.mpd'], check=True)
                parts = sorted(root.glob('chunk*.m4s'))
                self.assertGreater(len(parts), 1)
                data = (root / 'init-stream0.m4s').read_bytes() + b''.join(p.read_bytes() for p in parts)
                self.assertEqual(self.run_tool(tool, data), expected)

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg prediction history')
    def test_44100_fractional_edits(self):
        # The second and third edits start inside restart intervals. Exact
        # endpoints on the 44.1 kHz clock include [532.63, 612.8675).
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'stereo.thd'
            expected = encode(source, 2, 'tones', 873, 8, 44100)
            units = access_units(source.read_bytes())
            spans = [(4, 38), (203, 281), (533, 613), (858, 873)]
            audible = b''.join(expected[a*6:b*6] for a, b in spans)
            # The track has 880 coded frames, 873 audible. The last edit
            # begins at 857.5. An extra movie tick is 0.6125 frames.
            for length in (36, 37, 38, 40):
                edits = edit_list((7, 55), (413, 127), (1087, 131), (1750, length), version=1)
                movie = mp4((units, 90000, None, 313 + length),
                            rate=44100, channels=2, movie_clock=72000, elst=edits)
                fragments = retimed(units, 90000, rate=44100, channels=2, edits=edits, movie_clock=72000)
                for data in (movie, fragments):
                    if length <= 37:  # Ends at 879.55 or 880.1625.
                        self.assertEqual(self.run_tool([self.decoder], data), audible)
                    else:
                        self.run_tool([self.decoder], data, valid=False)

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg fragmented MP4 interop')
    def test_ffmpeg_remux(self):
        with tempfile.TemporaryDirectory() as tmp:
            stereo, objects = Path(tmp) / 'stereo.thd', Path(tmp) / 'objects.thd'
            tones = encode(stereo, 2, 'tones', 1681, 8)
            objects.write_bytes(self.raw)
            mix = self.run_tool(self.render, self.raw)
            # The object track ends first. Its final AU retains 33 frames,
            # while the stereo encoder's final AU retains just one.
            variants = [('delay_moov', 0), ('delay_moov+default_base_moof+skip_trailer', 0),
                        ('delay_moov+dash', 0), ('delay_moov+dash+global_sidx', 0),
                        ('delay_moov+dash+separate_moof', 0), ('delay_moov+dash+skip_trailer', 0),
                        ('delay_moov+dash', 2)]
            for flags, interleave in variants:
                with self.subTest(flags=flags, interleave=interleave):
                    path = Path(tmp) / f'{flags}-{interleave}.mp4'
                    subprocess.run([*FFMPEG, '-f', 'truehd', '-i', stereo, '-f', 'truehd', '-i', objects,
                                    '-map', '0:a', '-map', '1:a', '-c', 'copy', '-strict', '-2',
                                    '-movflags', flags, '-frag_interleave', str(interleave),
                                    '-frag_duration', '3000', path], check=True)
                    data = path.read_bytes()
                    self.assertEqual(self.run_tool([self.decoder], data, '--stream', '0'), tones)
                    self.assertEqual(self.run_tool(self.decode, data, '--stream', '1'), self.slots)
                    excerpt = self.run_tool(self.render, data, '--stream', '1', '--start-sample', '153')
                    self.assertEqual(excerpt, mix[153 * FRAME_BYTES_51:])
            for flags in ('delay_moov+dash', 'delay_moov+dash+separate_moof'):
                with self.subTest(video=flags):
                    path = Path(tmp) / f'video-{flags}.mp4'
                    subprocess.run([*FFMPEG, '-f', 'lavfi', '-i', 'color=s=32x32:r=25:d=0.12',
                                    '-f', 'truehd', '-i', objects, '-map', '0:v', '-map', '1:a',
                                    '-c:v', 'mpeg4', '-g', '1', '-c:a', 'copy', '-strict', '-2',
                                    '-movflags', flags, '-frag_duration', '3000', path], check=True)
                    data = path.read_bytes()
                    self.assertEqual(self.run_tool(self.render, data), mix)
                    self.run_tool(self.decode, data, '--stream', '0', valid=False)


if __name__ == '__main__':
    FragmentedTruehd.render = [sys.argv.pop(1), '--target', '5.1']
    FragmentedTruehd.decoder = sys.argv.pop(1)
    FragmentedTruehd.decode = [FragmentedTruehd.decoder, '--presentation', '3']
    if '--ffmpeg' in sys.argv:
        sys.argv.remove('--ffmpeg')
    unittest.main()
