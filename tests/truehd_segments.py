# SPDX-License-Identifier: Apache-2.0
"""Host-fed DASH segments of self-authored TrueHD: order, fetch failures and timeline breaks."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, words
from truehd_containers import access_units, edit_list, mp4
from truehd_fragmented import fragment, initialization
from truehd_pcm import FFMPEG
from truehd_render_clock import stream

SYNC = bytes.fromhex('f8726fba')
PER = 31  # AUs per segment. The fixture places a major sync on every 31st AU.
COUNT = 6
BRAND = box('styp', b'msdh' + words(0) + b'msdhmsix')


def sidx(parts, durations, start, scale):
    """One reference per fragment, each with its own duration."""
    rows = b''.join(words(len(part), duration, 0) for part, duration in zip(parts, durations))
    return box('sidx', words(1 << 24, 1, scale) + struct.pack('>QQ', start, 0) + words(len(parts)) + rows)


def ticks(scale, rate=48000):
    return [i * 40 * scale // rate for i in range(PER * COUNT + 1)]


class Script:
    """One host session: script lines in, one parsed JSON result per call out."""

    def __init__(self, init):
        self.files = {'init.mp4': init}
        self.lines = ['init init.mp4']

    def file(self, data):
        name = f'part-{len(self.files)}.m4s'
        self.files[name] = data
        return name

    def __call__(self, *words):
        self.lines.append(' '.join(map(str, words)))
        return self

    def deliver(self, ticket, data):
        return self('deliver', ticket, self.file(data))

    def chunk(self, ticket, data, final=False):
        return self('chunk', ticket, self.file(data), 'final' if final else '')

    def run(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            for name, data in self.files.items():
                (root / name).write_bytes(data)
            (root / 'script').write_text('\n'.join(self.lines) + '\n')
            out = subprocess.run([TOOL, root / 'script', root], capture_output=True, check=True, text=True)
            rows = [json.loads(line) for line in out.stdout.splitlines()]
            stretches = {int(p.stem.split('-')[1]): p.read_bytes() for p in root.glob('stretch-*.thd')}
        return rows, stretches


def decode(data):
    with tempfile.TemporaryDirectory() as root:
        source, output = Path(root) / 'in.thd', Path(root) / 'out.pcm'
        source.write_bytes(data)
        subprocess.run([DECODE, '--presentation', '3', source, output], check=True, capture_output=True)
        return output.read_bytes()


class SegmentFeed(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.raw = stream(40 * PER * COUNT)
        cls.units = access_units(cls.raw)
        assert all(cls.units[PER * s][4:8] == SYNC for s in range(COUNT))

    def build(self, scale=48000):
        init = initialization(mp4((self.units, scale, None, 0)))
        edges = ticks(scale)
        durations = [b - a for a, b in zip(edges, edges[1:])]
        segments, sequence = [], 1
        for s in range(COUNT):
            a, b = PER * s, PER * s + PER
            # The second segment holds two fragments, the later one with two runs.
            cuts = [(a, a + 16), (a + 16, b)] if s == 1 else [(a, b)]
            parts, spans = [], []
            for x, y in cuts:
                runs = [(1, edges[x], self.units[x:y])]
                if y - x > 20:
                    runs = [(1, edges[x], self.units[x:x + 9]), (1, None, self.units[x + 9:y])]
                parts.append(fragment(sequence, *runs, durations=durations[x:y], default_duration=durations[x]))
                spans.append(edges[y] - edges[x])
                sequence += 1
            index = sidx(parts, spans, edges[a], scale)
            segments.append(BRAND + index + b''.join(parts))
        return init, segments

    def segment(self, s, *, start, sequence, scale=48000):
        """Segment s alone, retimed to another tfdt and mfhd sequence."""
        edges = ticks(scale)
        units = self.units[PER * s:PER * s + PER]
        durations = [b - a for a, b in zip(edges[PER * s:], edges[PER * s + 1:PER * s + PER + 1])]
        return fragment(sequence, (1, start, units), durations=durations, default_duration=durations[0])

    def in_order(self, script, segments, first_ticket=1):
        for n, data in enumerate(segments):
            script('request').deliver(first_ticket + n, data)('drain')
        return script

    @staticmethod
    def drained(rows):
        return [unit for row in rows if row['command'] == 'drain' for unit in row['units']]

    @staticmethod
    def results(rows, command):
        return [row['result'] for row in rows if row['command'] == command]

    def test_in_order(self):
        for scale in (48000, 90000, 10000):
            with self.subTest(scale=scale):
                init, segments = self.build(scale)
                script = Script(init)
                for s in range(COUNT):
                    script('schedule', s)
                rows, stretches = self.in_order(script('end'), segments).run()
                self.assertEqual(rows[0]['timescale'], scale)
                self.assertEqual(rows[0]['frames_per_au'], 40)
                self.assertEqual(set(stretches), {0})
                self.assertEqual(stretches[0], self.raw)
                units = self.drained(rows)
                edges = ticks(scale)
                self.assertEqual([u[2] for u in units], edges[:-1])
                self.assertEqual([u[3] for u in units], [b - a for a, b in zip(edges, edges[1:])])
                self.assertEqual([u[0] for u in units], [i // PER for i in range(PER * COUNT)])
                self.assertEqual([i for i, u in enumerate(units) if u[5]], [0])
                self.assertEqual([i for i, u in enumerate(units) if u[6]], [PER * s for s in range(COUNT)])
                self.assertTrue(rows[-1]['finished'])
        self.assertEqual(decode(stretches[0]), decode(self.raw))

    def test_split_across_segments(self):
        # Start with a partial length. The next fragment's first run
        # finishes it and starts two AUs. The second ends inside a restart.
        u = self.units
        for scale in (48000, 90000, 10000):
            with self.subTest(scale=scale):
                init, _ = self.build(scale)
                t = ticks(scale)
                a = fragment(1, (1, 0, [u[0][:1]]), default_duration=t[1])
                b = fragment(2, (1, t[1], [u[0][1:] + u[1] + u[2][:5]]),
                             (1, None, [u[2][5:] + b''.join(u[3:PER]) + u[PER][:8]]),
                             durations=[t[3] - t[1], t[PER+1] - t[3]])
                c = fragment(3, (1, t[PER+1], [u[PER][8:] + b''.join(u[PER+1:2*PER])]),
                             default_duration=t[2*PER] - t[PER+1])
                d = fragment(4, (1, t[2*PER], [b''.join(u[2*PER:])]),
                             default_duration=t[-1] - t[2*PER])
                index = sidx([b, c], [t[PER+1] - t[1], t[2*PER] - t[PER+1]], t[1], scale)
                middle = BRAND + index + b + c
                script = Script(init)('schedule', 90)('schedule', 20)('schedule', 30)('end')
                script('request')('request')('request')
                script.chunk(3, d[:3]).chunk(2, middle[:1]).chunk(1, a[:10])
                script.chunk(3, d[3:], True).chunk(2, middle[1:-1])('drain')
                script.chunk(1, a[10:], True)('drain')
                script.chunk(2, middle[-1:], True)('drain')
                rows, stretches = script.run()
                drains = [r for r in rows if r['command'] == 'drain']
                self.assertEqual([len(r['units']) for r in drains], [0, 0, len(u)])
                self.assertTrue(drains[-1]['finished'])
                self.assertEqual(stretches, {0: self.raw})
                self.assertEqual(decode(stretches[0]), decode(self.raw))
                units = self.drained(rows)
                self.assertEqual([x[2] for x in units], t[:-1])
                self.assertEqual([x[3] for x in units], [y-x for x, y in zip(t, t[1:])])
                self.assertEqual([x[0] for x in units], [90] + [20] * (2*PER - 1) + [30] * (len(u) - 2*PER))
                self.assertEqual([i for i, x in enumerate(units) if x[5]], [0])
                self.assertEqual([i for i, x in enumerate(units) if x[6]], list(range(0, len(u), PER)))
                self.assertEqual([x[7] for x in units], list(map(len, u)))
                # Check each physical first-byte position, including the
                # two AUs whose headers end in the following fragment.
                pos = [len(a)-1]
                for data, start, end, skip in ((middle, 1, PER+1, len(u[0])-1),
                                               (middle, PER+1, 2*PER, len(u[PER])-8), (d, 2*PER, len(u), 0)):
                    base = data.rindex(b'mdat') if start == PER+1 else data.index(b'mdat')
                    offset = base + 4 + skip
                    for au in u[start:end]:
                        pos.append(offset)
                        offset += len(au)
                self.assertEqual([x[1] for x in units], pos)

    def test_timed_continuations(self):
        a, b, c, d = self.units[:4]
        for scale in (48000, 90000, 10000):
            with self.subTest(scale=scale):
                init, _ = self.build(scale)
                t = ticks(scale)
                # Three fragments of the first AU. The fourth sample
                # finishes its header and starts two more AUs. C ends in
                # a pure continuation. The first two segments arrive late.
                head = fragment(1, (1, 0, [a[:1]]), default_duration=1)
                middle = fragment(2, (1, 1, [a[1:5]]), (1, None, [a[5:8]]), durations=[1, t[1]-2])
                tail = fragment(3, (1, t[1], [a[8:] + b + c[:1]]), default_duration=t[2]-t[1]+1)
                end = fragment(4, (1, t[2]+1, [c[1:], d]), durations=[t[3]-t[2]-1, t[4]-t[3]])
                script = Script(init)
                for key in (31, 32, 33, 34):
                    script('schedule', key)
                script('end')('request')('request')('request')('request')
                script.deliver(4, end).deliver(3, tail).deliver(1, head)('drain')
                script.deliver(2, middle)('drain')
                rows, stretches = script.run()
                self.assertTrue(rows[-1]['finished'], rows)
                units = self.drained(rows)
                self.assertEqual([x[0] for x in units], [31, 33, 33, 34])
                self.assertEqual([x[1] for x in units], [len(head)-1, len(tail)-len(b)-1,
                                                        len(tail)-1, len(end)-len(d)])
                self.assertEqual([x[2] for x in units], t[:4])
                self.assertEqual([x[3] for x in units], [y-x for x, y in zip(t, t[1:5])])
                self.assertEqual([x[5:7] for x in units], [[1, 1]] + [[0, 0]] * 3)
                self.assertEqual(stretches, {0: a + b + c + d})
                self.assertEqual(decode(stretches[0]), decode(a + b + c + d))

    def test_continuation_rollback(self):
        init, _ = self.build()
        a, b = self.units[:2]
        head = fragment(1, (1, 0, [a[:1]]), default_duration=7)
        mid = fragment(2, (1, 7, [a[1:8]]), default_duration=14)
        bad = fragment(3, (1, 21, [a[8:], b]), durations=[20, 40])
        script = Script(init)('schedule', 1)('schedule', 2)('schedule', 3)('end')
        self.in_order(script, [head, mid, bad])
        # Rewind to the middle of an unreturned AU. Both the bytes and
        # the time of the replacement cut differ from the old prefix.
        mid2 = fragment(2, (1, 7, [a[1:9]]), default_duration=18)
        last = fragment(3, (1, 25, [a[9:], b]), durations=[15, 40])
        script('drop', 2).deliver(2, mid)('schedule', 2)('schedule', 3)('end')
        script('request').deliver(4, mid2)('drain')('request')('fail', 5)('request').deliver(6, last)('drain')
        rows, stretches = script.run()
        failed = [r for r in rows if r['command'] == 'drain'][2]
        self.assertEqual(failed['error']['segment'], 3)
        self.assertEqual(self.results(rows, 'drop')[0]['status'], 'ok')
        self.assertEqual(self.results(rows, 'deliver')[3]['status'], 'stale')
        self.assertTrue(rows[-1]['finished'], rows)
        self.assertEqual([(x[0], x[2], x[3]) for x in self.drained(rows)], [(1, 0, 40), (3, 40, 40)])
        self.assertEqual(stretches, {0: a + b})

    def test_continuation_duplicate_window_rollback(self):
        init, _ = self.build(90000)
        a = self.units[0]
        head = fragment(1, (1, 0, [a[:1]]), default_duration=1)
        # The following 64 fragments evict the head from duplicate
        # detection. Dropping their segment brings it back into range.
        middle = b''.join(fragment(i+1, (1, i, [a[i:i+1]]), default_duration=1) for i in range(1, 65))
        replacement = fragment(2, (1, 1, [a[1:]]), default_duration=74)
        script = Script(init)('schedule', 5)('schedule', 6)('schedule', 7)('end')
        self.in_order(script, [head, middle, head])
        script('drop', 6)('schedule', 6)('end')('request').deliver(4, head + replacement)('drain')
        rows, stretches = script.run()
        failed, repaired = [r for r in rows if r['command'] == 'drain'][-2:]
        self.assertEqual(failed['error']['segment'], 7)
        self.assertTrue(repaired['finished'], rows)
        self.assertEqual(repaired['duplicate_fragments'], 1)
        self.assertEqual(stretches, {0: a})

    def test_continuation_after_rounded_up_au(self):
        # Each AU takes 8.5 ticks. The opening AU rounds up. The two
        # inner boundaries can then round down to ticks 17 and 25.
        init, _ = self.build(10200)
        a, b, c, d = self.units[:4]
        first = fragment(1, (1, 0, [a, b+c+d[:1]]), durations=[9, 17])
        last = fragment(2, (1, 26, [d[1:]]), default_duration=8)
        script = Script(init)('schedule', 1)('schedule', 2)('end')
        rows, stretches = self.in_order(script, [first, last]).run()
        self.assertTrue(rows[-1]['finished'], rows)
        self.assertEqual([u[2:4] for u in self.drained(rows)], [[0, 9], [9, 8], [17, 8], [25, 9]])
        self.assertEqual(stretches, {0: a+b+c+d})

    def test_constant_size_continuations(self):
        init, _ = self.build()
        a, b = self.units[:2]
        # Eight one-byte samples share the first 40 ticks. Use the tfhd
        # size and duration defaults, keeping the data offset intact.
        data = fragment(1, (1, 0, [a[i:i+1] for i in range(8)]), default_duration=5)
        start = data.index(b'trun') - 4
        end = data.index(b'mdat') - 4
        run = box('trun', words(1, 8, end+8))
        head = data[:start] + run + box('free', bytes(end-start-len(run)-8)) + data[end:]
        last = fragment(2, (1, 40, [a[8:] + b]))
        script = Script(init)('schedule', 1)('schedule', 2)('end')
        rows, stretches = self.in_order(script, [head, last]).run()
        self.assertTrue(rows[-1]['finished'], rows)
        self.assertEqual(stretches, {0: a+b})

    def test_continuation_clock(self):
        init, _ = self.build(10000)
        a, b, c, d = self.units[:4]
        # Three 8 1/3-tick AUs end at exactly tick 25. Each cut must
        # leave a unique clock for the next AU and its preceding group.
        for label, pieces, durations in (
                ('ambiguous extra tick', [a[:1], a[1:], b], [8, 1, 8]),
                ('mixed sample before its first start', [a[:1], a[1:8], a[8:] + b], [3, 4, 10]),
                ('group too long', [a+b, c+d[:1], d[1:]], [16, 10, 8]),
                ('cumulative drift', [a+b, c[:1], c[1:], d], [16, 3, 5, 9]),
                ('starts earlier than prior AU', [a+b[:1], b[1:]], [8, 9])):
            with self.subTest(error=label):
                data = fragment(1, (1, 0, pieces), durations=durations)
                rows, stretches = Script(init)('schedule', 42)('end')('request').deliver(1, data)('drain').run()
                self.assertEqual(rows[-1]['error']['status'], 'invalid_data')
                self.assertEqual(stretches, {})

    def test_chunked_attempts(self):
        init, segments = self.build()
        data = segments[0]
        script = Script(init)('schedule', 81)('end')('request')
        script.chunk(1, data[:4])('fail', 1)('request').chunk(1, data[4:], True)
        script.chunk(2, data[:23])('cancel', 2)('request').chunk(2, data[23:], True)
        script.chunk(3, data[:8]).chunk(3, data[8:-2], True)('request')
        script.chunk(4, data).deliver(4, data)('drain').chunk(4, b'', True)
        script.chunk(4, b'late', True).deliver(4, data)('drain').deliver(4, data)
        rows, stretches = script.run()
        self.assertEqual([r['attempt'] for r in rows if r['command'] == 'request'], [1, 2, 2, 3])
        self.assertEqual([r['status'] for r in self.results(rows, 'chunk')],
                         ['ok', 'stale', 'ok', 'stale', 'ok', 'invalid_data', 'ok', 'ok', 'stale'])
        self.assertEqual([r['status'] for r in self.results(rows, 'deliver')],
                         ['invalid_call', 'duplicate', 'duplicate'])
        drains = [r for r in rows if r['command'] == 'drain']
        self.assertFalse(drains[0]['finished'])
        self.assertEqual(drains[0]['units'], [])
        self.assertTrue(drains[1]['finished'])
        self.assertEqual(stretches, {0: b''.join(self.units[:PER])})

    def test_chunk_limit(self):
        init, segments = self.build()
        script = Script(init)('schedule', 3)('end')('request')
        megabyte = script.file(bytes(1 << 20))
        for _ in range(16):
            script('chunk', 1, megabyte)
        script.chunk(1, b'x').chunk(1, b'', True)('request').deliver(2, segments[0])('drain')
        rows, stretches = script.run()
        chunks = self.results(rows, 'chunk')
        self.assertEqual([r['status'] for r in chunks], ['ok'] * 16 + ['unsupported', 'stale'])
        self.assertEqual(chunks[-2]['attempts_left'], 2)
        self.assertEqual(stretches, {0: b''.join(self.units[:PER])})

    def test_split_restart_and_partial_drain(self):
        init, _ = self.build()
        a, b, c = self.units[:3]
        old = fragment(9, (1, 120, [a]))
        head = fragment(1, (1, 0, [a[:5]]))
        tail = fragment(2, (1, 40, [a[5:] + b[:1], b[1:] + c]))
        script = Script(init)('schedule', 7)('schedule', 8, 'discontinuity')('schedule', 9)('end')
        script('request')('request')('request').deliver(3, tail).deliver(1, old).deliver(2, head)
        script('drain', 2)('drop', 9)('drain')
        rows, stretches = script.run()
        self.assertEqual(self.results(rows, 'drop')[0]['status'], 'invalid_call')
        self.assertEqual(stretches, {0: a, 1: a + b + c})
        self.assertEqual([(x[0], x[2], x[4], x[5]) for x in self.drained(rows)],
                         [(7, 120, 0, 1), (8, 0, 1, 1), (9, 40, 1, 0), (9, 80, 1, 0)])
        self.assertTrue(rows[-1]['finished'])

    def test_bad_split_header(self):
        init, _ = self.build()
        a = self.units[0]
        for head in (a[:8] + bytes([a[8] ^ 16]), self.units[1][:8]):
            data = fragment(1, (1, 0, [head]))
            script = Script(init)('schedule', 5)('request').deliver(1, data)('drain')
            script('drop', 5)('schedule', 5)('end')('request').deliver(2, fragment(1, (1, 0, [a])))('drain')
            rows, stretches = script.run()
            err = next(r for r in rows if r['command'] == 'drain')['error']
            self.assertEqual((err['status'], err['segment'], err['offset']), ('invalid_data', 5, len(data)-len(head)))
            self.assertEqual(stretches, {0: a})
            self.assertTrue(rows[-1]['finished'])

    def test_carried_au_on_retry(self):
        init, _ = self.build()
        a, b, c = self.units[:3]
        first = fragment(1, (1, 0, [a, b[:1]]))
        last = fragment(2, (1, 80, [b[1:] + c]))
        # A repeated fragment must neither complete nor restart the pending AU.
        script = Script(init)('schedule', 12)('request').deliver(1, first)('drain')
        script('schedule', 12)('schedule', 13)('request').deliver(2, first)('drain')
        script('schedule', 14)('end')('request').chunk(3, last[:8])('fail', 3)
        script('request').deliver(4, last[:-1])('request').deliver(5, first + last)('drain')
        rows, stretches = script.run()
        self.assertEqual(self.results(rows, 'schedule')[1]['status'], 'invalid_call')
        self.assertEqual(stretches, {0: a + b + c})
        self.assertEqual([(u[0], u[2]) for u in self.drained(rows)], [(12, 0), (12, 40), (14, 80)])
        self.assertTrue(rows[-1]['finished'])
        self.assertEqual(rows[-1]['duplicate_fragments'], 2)

    def test_rejected_continuation(self):
        init, _ = self.build()
        a, b, c = self.units[:3]
        head = fragment(1, (1, 0, [a[:8]]))
        valid = fragment(2, (1, 40, [a[8:] + b]))
        # Invalid continuations must leave both the clock and the first
        # eight bytes intact. A new ticket repairs the suffix.
        for reason, data, flag in (
                ('discontinuity', fragment(1, (1, 0, [a])), 'discontinuity'),
                ('gap', fragment(2, (1, 41, [a[8:] + b])), ''),
                ('without a TrueHD AU start', fragment(2, (1, 40, [a[8:], b])), ''),
                ('sample rate', fragment(2, (1, 40, [bytes([a[8] ^ 16]) + a[9:] + b])), ''),
                ('AU count', fragment(2, (1, 40, [a[8:] + b + c])), ''),
                ('AU length', fragment(2, (1, 40, [a[8:] + b, bytes(8)])), '')):
            with self.subTest(reason=reason):
                script = Script(init)('schedule', 5)('schedule', 6, flag)('end')
                script('request')('request').deliver(2, data).deliver(1, head)('drain')
                script('drop', 6)('schedule', 6)('end')('request').deliver(3, valid)('drain')
                rows, stretches = script.run()
                before, after = [r for r in rows if r['command'] == 'drain']
                self.assertEqual(before['units'], [])
                self.assertEqual(before['error']['segment'], 6)
                self.assertIn(reason, before['error']['message'])
                self.assertTrue(after['finished'])
                self.assertEqual(stretches, {0: a + b})
                self.assertEqual([x[:3] for x in after['units']], [[5, len(head)-8, 0], [6, len(valid)-len(b), 40]])

    def test_drop_unreturned_prefix(self):
        init, _ = self.build()
        a, b = self.units[:2]
        old = fragment(1, (1, 0, [a]))
        head = fragment(1, (1, 0, [a[:1]]))
        script = Script(init)('schedule', 8)('schedule', 9, 'discontinuity')('schedule', 10)('end')
        self.in_order(script, [old, head, head])
        # The pending restart is the only data in segment 9. Replace it and
        # its duplicate, continuing the previous stretch instead.
        script('drop', 9).deliver(2, head).deliver(3, head)('schedule', 9)('end')('request')
        script.deliver(4, fragment(2, (1, 40, [b])))('drain')
        rows, stretches = script.run()
        failed, repaired = [r for r in rows if r['command'] == 'drain'][-2:]
        self.assertEqual(failed['error']['segment'], 9)
        self.assertEqual(failed['duplicate_fragments'], 1)
        self.assertEqual(self.results(rows, 'drop')[0]['status'], 'ok')
        self.assertEqual([x['status'] for x in self.results(rows, 'deliver')][-3:], ['stale', 'stale', 'ok'])
        self.assertTrue(repaired['finished'])
        self.assertEqual(repaired['duplicate_fragments'], 0)
        self.assertEqual(stretches, {0: a + b})

    def test_split_at_eof(self):
        init, _ = self.build()
        a, b = self.units[:2]
        for n in (1, 7, len(b)-1):
            data = fragment(1, (1, 0, [a + b[:n]]), default_duration=80)
            for early in (False, True):
                with self.subTest(n=n, early=early):
                    script = Script(init)('schedule', 10)('request')
                    if early:
                        script('end')
                    script.deliver(1, data)('drain')
                    if not early:
                        script('end')('drain')
                    rows, stretches = script.run()
                    final = rows[-1]
                    self.assertFalse(final['finished'])
                    self.assertEqual(stretches, {0: a})
                    err = final['error']
                    self.assertEqual((err['status'], err['segment'], err['offset']), ('invalid_data', 10, len(data)-n))

    def test_out_of_order_returns(self):
        init, segments = self.build()
        script = Script(init)
        for s in range(COUNT):
            script('schedule', s)
        script('end')
        # The default window keeps four segments in flight or held.
        for _ in range(5):
            script('request')
        script.deliver(3, segments[2]).deliver(4, segments[3]).deliver(2, segments[1])('drain')
        script.deliver(1, segments[0])('drain')
        script('request')('request')('request')
        script.deliver(6, segments[5])('drain').deliver(5, segments[4])('drain')
        rows, stretches = script.run()
        requests = [row for row in rows if row['command'] == 'request']
        self.assertEqual([r.get('segment') for r in requests], [0, 1, 2, 3, None, 4, 5, None])
        drains = [row for row in rows if row['command'] == 'drain']
        self.assertEqual([len(d['units']) for d in drains], [0, 4 * PER, 0, 2 * PER])
        self.assertEqual(stretches[0], self.raw)
        self.assertTrue(drains[-1]['finished'])

    def test_retry_and_cancel(self):
        init, segments = self.build()
        damaged = segments[0][:-10]
        script = Script(init)('schedule', 0)('schedule', 1)('end')
        script('request')('request')  # tickets 1 (segment 0), 2 (segment 1)
        script('fail', 1)('request')  # ticket 3, attempt 2
        script.deliver(1, segments[0])  # the failed fetch answers late
        script('cancel', 3)('request')  # ticket 4, still attempt 2
        script.deliver(4, damaged)('request')  # rejected, ticket 5, attempt 3
        script('cancel', 2)('cancel', 2)('request')  # ticket 6 for segment 1
        script.deliver(5, segments[0]).deliver(6, segments[1])('drain')
        rows, stretches = script.run()
        requests = [(r['ticket'], r['segment'], r['attempt']) for r in rows if r['command'] == 'request']
        self.assertEqual(requests, [(1, 0, 1), (2, 1, 1), (3, 0, 2), (4, 0, 2), (5, 0, 3), (6, 1, 1)])
        fails = self.results(rows, 'fail')
        self.assertEqual((fails[0]['status'], fails[0]['attempts_left']), ('ok', 2))
        delivered = self.results(rows, 'deliver')
        self.assertEqual([d['status'] for d in delivered], ['stale', 'invalid_data', 'ok', 'ok'])
        self.assertEqual(delivered[1]['attempts_left'], 1)
        self.assertEqual([c['status'] for c in self.results(rows, 'cancel')], ['ok', 'ok', 'stale'])
        self.assertEqual(stretches[0], self.raw[:sum(map(len, self.units[:2 * PER]))])

    def test_old_tickets_cannot_replace_new_data(self):
        init, segments = self.build()
        script = Script(init)('schedule', 9)('request')
        script('init', 'init.mp4')('schedule', 0)('request')
        script.deliver(1, segments[1])('cancel', 2)('request')('fail', 3)('request')
        script.deliver(4, segments[0]).deliver(2, segments[1]).deliver(3, segments[0])('drain')
        script.deliver(2, segments[1]).deliver(3, segments[0]).deliver(4, segments[0])
        rows, stretches = script.run()
        self.assertEqual([d['status'] for d in self.results(rows, 'deliver')],
                         ['stale', 'ok', 'stale', 'stale', 'stale', 'stale', 'duplicate'])
        self.assertEqual(stretches, {0: b''.join(self.units[:PER])})

    def test_concurrent_failures(self):
        init, segments = self.build()
        for final in [(5, 6), (6, 5)]:
            with self.subTest(final=final):
                script = Script(init)('schedule', 10)('schedule', 20)
                script('request')('request')
                for n in (1, 2, 3, 4):
                    script('fail', n)('request')
                for ticket in final:
                    script.deliver(ticket, segments[0][:-1])
                script('drop', 20)('request')('drain')
                script('drop', 10)('schedule', 10)('end')('request').deliver(7, segments[0])('drain')
                rows, stretches = script.run()
                requests = [row.get('ticket') for row in rows if row['command'] == 'request']
                self.assertEqual(requests, [1, 2, 3, 4, 5, 6, None, 7])
                drains = [row for row in rows if row['command'] == 'drain']
                self.assertEqual(drains[0]['error']['segment'], 10)
                self.assertEqual(drains[0]['error']['status'], 'fetch_failed')
                self.assertTrue(drains[1]['finished'])
                self.assertEqual(stretches, {0: b''.join(self.units[:PER])})

    def test_attempts_run_out(self):
        init, segments = self.build()
        script = Script(init)('schedule', 0)('schedule', 1)('schedule', 2)
        script('request')('request')('request')
        script('fail', 2)('request')('fail', 4)('request')('fail', 5)('request')('drain')
        # Drop the lost segment and its successor, then try the data again under
        # a new number. Segment 8 starts a stretch at segment 3's major sync.
        script('drop', 1)('schedule', 7)('schedule', 8, 'discontinuity')('request')('request')
        script.deliver(1, segments[0]).deliver(3, segments[2]).deliver(6, segments[1]).deliver(7, segments[3])
        script('drain')
        rows, stretches = script.run()
        fails = self.results(rows, 'fail')
        self.assertEqual([(f['status'], f['attempts_left']) for f in fails],
                         [('ok', 2), ('ok', 1), ('fetch_failed', 0)])
        drains = [row for row in rows if row['command'] == 'drain']
        self.assertEqual(drains[0]['error']['status'], 'fetch_failed')
        self.assertEqual(drains[0]['error']['segment'], 1)
        requests = [r.get('segment') for r in rows if r['command'] == 'request']
        self.assertEqual(requests, [0, 1, 2, 1, 1, None, 7, 8])
        # The ticket of the dropped segment 2 no longer counts.
        self.assertEqual([d['status'] for d in self.results(rows, 'deliver')], ['ok', 'stale', 'ok', 'ok'])
        self.assertIsNone(drains[1]['error'])
        cut = lambda a, b: b''.join(self.units[PER * a:PER * b])
        self.assertEqual(stretches, {0: cut(0, 2), 1: cut(3, 4)})

    def test_duplicates(self):
        init, segments = self.build()
        # Segment 2 repeats the second fragment of segment 1 before its own.
        repeat = segments[1][segments[1].index(b'moof', 200) - 4:]
        changed = bytearray(repeat)
        changed[-1] ^= 1
        script = Script(init)('schedule', 0)('schedule', 1)('schedule', 2)('end')
        script('request').deliver(1, segments[0]).deliver(1, segments[0])
        script.deliver(1, segments[0][:-1] + b'\0')('drain')
        script.deliver(1, segments[0])  # after it was returned
        script('request').deliver(2, segments[1])('request').deliver(3, repeat + segments[2][len(BRAND):])('drain')
        rows, stretches = script.run()
        self.assertEqual([d['status'] for d in self.results(rows, 'deliver')],
                         ['ok', 'duplicate', 'invalid_data', 'duplicate', 'ok', 'ok'])
        self.assertEqual(rows[-1]['duplicate_fragments'], 1)
        self.assertEqual(stretches[0], b''.join(self.units[:3 * PER]))

        script = Script(init)('schedule', 0)('schedule', 1)('schedule', 2)
        self.in_order(script, [segments[0], segments[1], bytes(changed) + segments[2][len(BRAND):]])
        rows, _ = script.run()
        error = rows[-1]['error']
        self.assertEqual((error['status'], error['segment']), ('invalid_data', 2))
        self.assertIn('sequence number 3 does not follow 3', error['message'])

        # A whole segment fetched again under a new number adds nothing.
        script = Script(init)('schedule', 0)('schedule', 1)('schedule', 2)
        rows, stretches = self.in_order(script, [segments[0], segments[1], segments[1]]).run()
        self.assertIsNone(rows[-1]['error'])
        self.assertEqual(rows[-1]['duplicate_fragments'], 2)
        self.assertEqual(stretches[0], b''.join(self.units[:2 * PER]))

    def test_timeline_breaks(self):
        init, segments = self.build()
        cut = lambda a, b: b''.join(self.units[PER * a:PER * b])
        # Segment 4 after 1: a gap. Segment 1 again under a new mfhd: an overlap.
        overlap = self.segment(1, start=PER * 40, sequence=4)
        for later, word in ((segments[4], 'gap'), (overlap, 'overlap')):
            with self.subTest(word=word):
                script = Script(init)('schedule', 0)('schedule', 1)('schedule', 9)
                rows, stretches = self.in_order(script, [segments[0], segments[1], later]).run()
                error = rows[-1]['error']
                self.assertEqual((error['status'], error['segment']), ('invalid_data', 9))
                self.assertIn(word + ' in the timeline', error['message'])
                self.assertEqual(stretches[0], cut(0, 2))

        # Declared discontinuities: the same jump, then a period that restarts
        # tfdt and mfhd at zero and one. Each AU stream decodes on its own.
        script = Script(init)('schedule', 0)('schedule', 1)('schedule', 9)('end')
        self.in_order(script, [segments[0], segments[1], segments[4]])
        script('drop', 9)('schedule', 9, 'discontinuity')('schedule', 10)('schedule', 11, 'discontinuity')
        script('request').deliver(4, segments[4])('drain')
        script('request').deliver(5, segments[5])('drain')
        script('request').deliver(6, self.segment(2, start=0, sequence=1))('drain')
        rows, stretches = script.run()
        self.assertEqual([d['status'] for d in self.results(rows, 'drop')], ['ok'])
        self.assertEqual(stretches, {0: cut(0, 2), 1: cut(4, 6), 2: cut(2, 3)})
        units = self.drained(rows)
        starts = [(u[0], u[2], u[4]) for u in units if u[5]]
        self.assertEqual(starts, [(0, 0, 0), (9, 4 * PER * 40, 1), (11, 0, 2)])
        for n, (a, b) in enumerate(((0, 2), (4, 6), (2, 3))):
            self.assertEqual(decode(stretches[n]), decode(cut(a, b)))

        # A stretch needs a major sync on its first AU.
        late = fragment(1, (1, 40, self.units[1:PER]))
        script = Script(init)('schedule', 0, 'discontinuity')
        rows, _ = self.in_order(script, [late]).run()
        self.assertIn('major sync', rows[-1]['error']['message'])

    def test_clock(self):
        init, segments = self.build(10000)
        # At 10 kHz a 40-frame AU takes 8 1/3 ticks. Each segment keeps the
        # running phase. A sample of 8 ticks where 9 are due leaves it.
        row = words(9, len(self.units[PER * 2]))
        at = segments[2].index(row, segments[2].index(b'trun'))
        bad = segments[2][:at] + words(8) + segments[2][at + 4:]
        # The local sidx already disagrees. Without it the clock rule applies.
        bare = bad[bad.index(b'moof') - 4:]
        script = Script(init)('schedule', 0)('schedule', 1)('schedule', 2)
        script('request').deliver(1, segments[0])('request').deliver(2, segments[1])('request').deliver(3, bad)
        script('request').deliver(4, bare)('drain')
        rows, stretches = script.run()
        delivered = self.results(rows, 'deliver')
        self.assertEqual([d['status'] for d in delivered], ['ok', 'ok', 'invalid_data', 'ok'])
        self.assertIn('sidx', delivered[2]['message'])
        error = rows[-1]['error']
        self.assertEqual(error['segment'], 2)
        self.assertIn('AU clock', error['message'])
        self.assertEqual(stretches[0], b''.join(self.units[:2 * PER]))

    def test_initialization(self):
        init, segments = self.build()
        rate = bytearray(init)
        rate[rate.index(b'dmlp') + 4] |= 0x80
        no_mvex = init.replace(b'mvex', b'free')
        cases = {
            'unsupported': [no_mvex,
                            initialization(mp4((self.units, 48000, None, 0), elst=edit_list((40, 960))))],
            'invalid_data': [bytes(rate), init + init[init.index(b'moov') - 4:],
                             init[init.index(b'moov') - 4:], init[:init.index(b'moov') - 4] + init,
                             init.replace(words(18) + b'dmlp', words(34) + b'dmlp')],
        }
        for status, inits in cases.items():
            for data in inits:
                with self.subTest(status=status):
                    rows, _ = Script(data).run()
                    self.assertEqual(rows[0]['result']['status'], status)
        # Two mlpa tracks need an explicit track ID.
        both = initialization(mp4((self.units, 48000, None, 0), (self.units, 48000, None, 0)), tracks=2)
        rows, _ = Script(both).run()
        self.assertIn('choose one', rows[0]['result']['message'])
        script = Script(both)
        script.lines[0] += ' 2'
        rows, _ = script.run()
        self.assertEqual((rows[0]['result']['status'], rows[0]['track_id']), ('ok', 2))

    def test_interleaved_runs(self):
        init = initialization(mp4((self.units, 48000, None, 0), (self.units, 48000, None, 0)), tracks=2)
        # Track 2 is interleaved with another track's payload.
        data = fragment(1, (2, 0, self.units[:2]), (1, 0, [self.units[6]] * 2), (2, None, self.units[2:6]))

        def play(part):
            script = Script(init)
            script.lines[0] += ' 2'
            return script('schedule', 1)('end')('request').deliver(1, part)('drain').run()

        rows, stretches = play(data)
        self.assertTrue(rows[-1]['finished'])
        self.assertEqual(stretches, {0: b''.join(self.units[:6])})
        other = data.rindex(b'trun') + 12
        # Remove per-sample sizes, keeping the same physical data offsets.
        for count, status in ((2, 'ok'), (0xffffffff, 'invalid_data')):
            with self.subTest(default_size_count=count):
                run = box('trun', words(1, count) + data[other:other + 4]) + box('free', b'')
                rows, stretches = play(data[:other - 16] + run + data[other + 12:])
                self.assertEqual(rows[-2]['result']['status'], status)
                self.assertEqual(stretches, {0: b''.join(self.units[:6])} if status == 'ok' else {})
        for offset in (data.index(b'mdat') + 4, len(data) - 1):
            with self.subTest(offset=offset):
                shifted = data[:other] + words(offset) + data[other + 4:]
                rows, stretches = play(shifted)
                self.assertEqual(rows[-2]['result']['status'], 'invalid_data')
                self.assertEqual(stretches, {})

    def test_segment_rules(self):
        init, segments = self.build()
        first = segments[0]
        explicit = bytearray(first)
        explicit[explicit.index(b'tfhd') + 7] |= 1  # An explicit base data offset needs file positions.
        index = bytearray(first)
        at = index.index(b'sidx') + 4 + 32  # First referenced_size.
        index[at:at + 4] = words(struct.unpack_from('>I', index, at)[0] + 1)
        zero = fragment(1, (1, 0, [self.units[0][:100], self.units[0][100:]]), durations=[40, 0])
        bare = first[first.index(b'moof') - 4:]
        # The first four bytes of a v1 timestamp are zero. Reading an unknown
        # version as v0 would silently turn an arbitrary timestamp into zero.
        tfdt = bare.index(b'tfdt') + 4
        bad_time = bare[:tfdt] + words(2 << 24, 0, 10) + bare[tfdt + 12:]
        cases = [(bad_time, 'invalid_data', 'tfdt'), (explicit, 'unsupported', 'explicit base'),
                 (bytes(index), 'invalid_data', 'sidx'),
                 (zero, 'invalid_data', 'zero duration'),
                 (first + box('mdat', b''), 'invalid_data', 'mdat without'),
                 (first[:-10], 'invalid_data', 'box size'),
                 (first + box('uuid', bytes(16)), 'unsupported', 'box uuid'),
                 (first + words(8, 0xff010203), 'unsupported', 'box ')]
        for data, status, text in cases:
            with self.subTest(text=text):
                rows, _ = Script(init)('schedule', 0)('request').deliver(1, data).run()
                result = rows[-1]['result']
                self.assertEqual(result['status'], status)
                self.assertIn(text, result['message'])
                self.assertEqual(result['attempts_left'], 2)

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg DASH segments')
    def test_ffmpeg_dash_segments(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'input.thd'
            raw = stream(420 * 40)
            source.write_bytes(raw)
            subprocess.run([*FFMPEG, '-f', 'truehd', '-i', source, '-c:a', 'copy', '-strict', '-2',
                            '-f', 'dash', '-format_options', 'strict=-2', '-seg_duration', '0.050',
                            root / 'audio.mpd'], check=True)
            parts = sorted(root.glob('chunk*.m4s'))
            self.assertGreater(len(parts), 4)
            script = Script((root / 'init-stream0.m4s').read_bytes())
            for n in range(len(parts)):
                script('schedule', n)
            script('end')
            # Return each full or partial request window in reverse order.
            for first in range(0, len(parts), 4):
                window = range(first, min(first + 4, len(parts)))
                for _ in window:
                    script('request')
                for n in reversed(window):
                    script.deliver(n + 1, parts[n].read_bytes())
                script('drain')
            rows, stretches = script.run()
        self.assertEqual(len(parts), sum('ticket' in row for row in rows))
        self.assertTrue(rows[-1]['finished'])
        self.assertEqual(stretches, {0: raw})
        self.assertEqual(decode(stretches[0]), decode(raw))


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    DECODE = sys.argv.pop(1)
    if '--ffmpeg' in sys.argv:
        sys.argv.remove('--ffmpeg')
    unittest.main()
