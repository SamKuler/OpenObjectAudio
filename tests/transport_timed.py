# SPDX-License-Identifier: Apache-2.0
"""DTS Type IV captures with independently stamped LE16 carrier buffers."""
import argparse
from dataclasses import replace
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from dts_ace_mp4 import pair
import dts_express
from dts_express_presentations import multiplex as lbr_programmes
from dts_hd_mp4_cli import hd
from dts_mp4_fixture import track
from dts_standalone_xll_cli import standalone
from transport_receiver import xll_master
from transport_resync import LARGE_AU, change_set_rate, change_xll_segments, pause, unit
from transport_uhd_receiver import reference
from transport_unpack import interleave, uneven


START = (1 << 32) + 57
N = 4096  # Carrier frames per 1024-tick full mix.
SYNC, PRED = pair()
A, B = (uneven(au, False) for au in (SYNC, PRED))


def stamped(au, at, segment=0, *, missing=0, skipped=0, mapping='raw', **kwargs):
    data, metadata = unit(au, mapping, segment, skipped, **kwargs)
    metadata.update(capture_first_carrier_frame=START + at, missing_carrier_frames=missing)
    return data, metadata


class TimedCapture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-timed-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)

    def receive(self, wire, schedule, *options, pipe=False, status=0):
        src, dst, clock = (self.root / name for name in ('capture.iec', 'out.dts', 'clock.txt'))
        clock.write_text(schedule, encoding='ascii')
        if not pipe:
            src.write_bytes(wire)
        command = [args.streams, 'unpack', 'dts-iv', '-' if pipe else src, dst, '--clock', clock, *options]
        result = subprocess.run(command, input=wire if pipe else None, capture_output=True)
        self.assertEqual(result.returncode, status, result.stderr)
        if status:
            self.assertFalse(dst.exists(), 'failed capture left partial compressed output')
            return
        data = dst.read_bytes()
        dst.unlink()
        return data, list(map(json.loads, result.stdout.splitlines()))

    def check(self, chunks, *units, pipe=False, tail=None):
        rate = units[0][1]['carrier_rate_hz']
        lanes = units[0][1]['carrier_channels']
        stride = 2 * lanes
        schedule = ''.join(f'{START + at} {rate} {lanes} {len(data) // stride}\n' for at, data in chunks)
        wire = b''.join(data for _, data in chunks)
        data, rows = self.receive(wire, schedule, pipe=pipe)
        self.assertTrue(data == b''.join(au for au, _ in units), 'wrong recovered AU bytes')
        if tail:
            self.assertEqual(rows.pop(), tail)
        self.assertEqual(len(rows), len(units))
        # The capture stamp jumps over missing hardware frames. Pa offsets
        # count only bytes physically present in the concatenated buffers.
        offset = 0
        origin = {}
        for i, (row, (_, expected)) in enumerate(zip(rows, units)):
            offset += expected['discarded_bytes'] + stride * expected['pause_carrier_frames']
            stamp = expected['capture_first_carrier_frame']
            first = origin.setdefault(expected['segment_index'], stamp)
            expected.update(au=i, byte_offset=offset, first_carrier_frame=stamp - first)
            self.assertEqual({key: row[key] for key in expected}, expected)
            offset += stride * expected['carrier_frames']
        return data, rows

    def test_whole_au_loss(self):
        # Drop the sync at 2N. The following prediction at 3N is orphaned.
        # Dropping only the prediction at 7N still restarts the frame clock.
        self.check([(0, A + B), (3 * N, B + A + B + A), (8 * N, A + B)],
                   stamped(SYNC, 0), stamped(PRED, N),
                   stamped(SYNC, 4 * N, 1, missing=N, skipped=len(B)), stamped(PRED, 5 * N, 1),
                   stamped(SYNC, 6 * N, 1), stamped(SYNC, 8 * N, 2, missing=N), stamped(PRED, 9 * N, 2))

    def test_gap_terminates_flagged_payload(self):
        # A flagged eight-lane payload contains a two-lane sync. It cannot
        # establish a conflicting clock. Capture resumes after a gap in Pd.
        short = track(self.root / 'objects-192000.dtsuhd').samples[0]
        first = reference([short], 4096, 8, 2, False)[0]
        bad = struct.pack('<4H', 0xf872, 0x4e1f, 0x0d91, 49153).ljust(128, b'\0') + A
        before = [(0, first + bad[:16]), (2049, bad[16:])]
        after = reference([SYNC, PRED], 8192, 8, 4, True)[0]
        self.check(before, stamped(short, 0, lanes=8, bursts=8, frames=2048),
                   tail=dict(type='trailing_discard', discarded_bytes=len(bad), missing_carrier_frames=0))
        self.check(before + [(6144, after)], stamped(short, 0, lanes=8, bursts=8, frames=2048),
                   stamped(SYNC, 6144, 1, lanes=8, bursts=8, factor=4, mapping='fefe',
                           skipped=len(bad), missing=4096 - len(bad) // 16),
                   stamped(PRED, 6144 + N, 1, lanes=8, bursts=8, factor=4, mapping='fefe'))

    def test_two_gaps_in_partial_aus(self):
        # Lose 3 frames of a prediction and 11 of a sync. No usable AU
        # separates those gaps. The next whole prediction also gets dropped.
        a, b = (reference([au], 16384, 4, 2, True)[0] for au in (SYNC, PRED))
        chunks = [(0, a[:16]), (1, a[16:] + b[:1026 * 16]),
                  (N + 1029, b[1029 * 16:] + a[:3 * 16]), (2 * N + 14, a[14 * 16:] + b + a + b)]
        self.check(chunks, stamped(SYNC, 0, mapping='fefe', lanes=8),
                   stamped(SYNC, 4 * N, 1, missing=14, skipped=(3 * N - 14) * 16, mapping='fefe', lanes=8),
                   stamped(PRED, 5 * N, 1, mapping='fefe', lanes=8), pipe=True)

    def test_pause_and_gap(self):
        # A real six-frame pause advances the segment. Six absent frames
        # at the next boundary start a new segment without consuming bytes.
        gap = pause(115) + pause(0)
        self.check([(0, A + gap[:4]), (N + 1, gap[4:] + B), (2 * N + 12, A + pause(17))],
                   stamped(SYNC, 0), stamped(PRED, N + 6, pauses=6, hint=115),
                   stamped(SYNC, 2 * N + 12, 1, missing=6),
                   tail=dict(type='trailing_pause', pause_carrier_frames=3, first_gap_samples=17))

    def test_interleaved_services_and_gap(self):
        # Pause, then lose the primary in the middle of an associated
        # payload. Its remaining bursts cannot initialize a new segment.
        aux = reference([SYNC], 4096, 4, 8, True)[0]
        a, b = (interleave(x, (3, 128, 4096, aux)) for x in (A, B))
        gap = pause(117)
        split = 128 + 4  # between the associated Pb and Pc
        self.check([(0, a[:split]), (split // 4, a[split:] + gap + b + a[:148]),
                    (2 * N + 3 + 38, a[152:] + b + a + b)],
                   stamped(SYNC, 0), stamped(PRED, N + 3, pauses=3, hint=117),
                   stamped(SYNC, 4 * N + 3, 1, missing=1, skipped=len(a + b) - 4),
                   stamped(PRED, 5 * N + 3, 1))

    def test_false_associated_hd_before_primary(self):
        # The Pa of a complete primary sequence immediately follows a
        # false HD preamble. Even an aligned Pd needs a matching wrapper.
        for pd in (1, 8, 12, 23, 24, 25, 16385, 32776):
            with self.subTest(pd=pd):
                false = struct.pack('<4H', 0xf872, 0x4e1f, 0x2511, pd)
                self.check([(0, false), (2, A + B)],
                           stamped(SYNC, 2, skipped=8), stamped(PRED, 2 + N))

    def test_split_associated_hd_wrapper(self):
        # Stop once before the FEFE marker, then again after the length.
        # The same envelope is valid both at acquisition and inside a burst.
        au = dts_express.wrap(dts_express.tonal(2), groups=2, component_bytes=255)
        aux = self.hd_carrier([au], 2)
        a = interleave(A, (3, 128, len(aux), aux))
        self.check([(0, a[:144]), (36, a[144:148]), (37, a[148:] + B)],
                   stamped(SYNC, 0), stamped(PRED, N))
        self.check([(0, a[128:144]), (4, a[144:148]), (5, a[148:] + A + B)],
                   stamped(SYNC, N - 32, skipped=len(a) - 128), stamped(PRED, 2 * N - 32))

    def test_false_associated_mbcontrol_before_xll(self):
        # The first XLL header is split between two physical AUs. Losing
        # even the first Pa to a false associated Pd prevents cold start.
        source = standalone(self.root / 'xll-delay.dts', 6)
        wire = self.hd_carrier(source.samples, 8)
        prefix = struct.pack('<5H', 0xf872, 0x4e1f, 0x2d11, 65520, 0x0440) + bytes(6)
        data, _ = self.check([(0, prefix), (1, wire)],
                             *(stamped(au, 1 + i * 2048, mapping='hd', frames=2048, lanes=8,
                                       skipped=0 if i else len(prefix)) for i, au in enumerate(source.samples)))
        meta, pcm = dts_express.run(args.streams, data, 'dts-xll')
        self.assertEqual(meta['xll_muted_units'], 1)
        self.assertTrue(pcm == xll_master('xll-delay', source), 'lost XLL acquisition or ramp samples')

    def test_startup_and_stop_clock(self):
        # A timed receiver knows the pause width before it sees an audio
        # header. STOP begins on the last stereo pair of the first frame.
        a, b = (reference([au], 16384, 4, 2, True)[0] for au in (SYNC, PRED))
        lead = pause(0) * 4
        end = pause(56) + pause(0, stop=True) * 2 + pause(0)
        parts = [lead[:16], lead[16:] + a, end[:16], end[16:32], end[32:] + a + b + end]
        chunks = []
        at = 0
        for part in parts:
            chunks.append((at, part))
            at += len(part) // 16
        self.check(chunks, stamped(SYNC, 3, lanes=8, mapping='fefe', pauses=3),
                   stamped(SYNC, N + 6, 1, lanes=8, mapping='fefe', pauses=3, hint=56),
                   stamped(PRED, 2 * N + 6, 1, lanes=8, mapping='fefe'),
                   tail=dict(type='trailing_pause', pause_carrier_frames=3, first_gap_samples=56))
        # A capture containing only pauses cannot establish any DTS clock.
        self.receive(lead, '0 192000 8 3\n', status=1)
        # An unmarked carrier frame breaks the startup train. Discard
        # the whole prefix instead of attributing its hint to the new AU.
        prefix = pause(56, 8) + bytes(16)
        self.check([(0, prefix + a)], stamped(SYNC, 4, lanes=8, mapping='fefe', skipped=len(prefix)))

    def test_stop_drops_prefetch(self):
        samples = track(self.root / 'objects-192000-pbr.dtsuhd').samples
        # AU 1 ends in the middle of the header for AU 3. A new stream
        # starts at AU 2, whose first playable frame is now AU 4.
        for mapping in ('raw', 'fefe'):
            with self.subTest(mapping=mapping):
                wire = [reference([au], 4096, 8, 2, mapping == 'fefe')[0] for au in samples]
                gap = pause(0, 8, stop=True)
                before = b''.join(wire[:2]) + gap
                after = b''.join(wire[2:])

                def expected(i):
                    return stamped(samples[i], i * 2048 + (3 if i >= 2 else 0), int(i >= 2),
                                   mapping=mapping, lanes=8, frames=2048, bursts=8, pauses=3 if i == 2 else 0)

                self.check([(0, before), (4099, after)], *(expected(i) for i in range(8)))
                # Stopping at AU 3 would be playable with stale history.
                # Either truncated acquisition must fail on drain.
                for cut in (before, before + after[:2 * 32768]):
                    self.receive(cut, f'0 192000 8 {len(cut) // 16}\n', status=1)

    def test_pause_before_pbr_switch(self):
        # AU 3 has prefetched part of AU 4's XLL header. A clean change
        # restarts from the new FTOC, split across four uneven bursts.
        first = track(self.root / 'objects-pbr.dtsuhd').samples
        other = track(self.root / 'objects-192000-pbr.dtsuhd').samples
        prefix = reference(first[:4], 4096, 8, 8, False)[0]
        lead = [stamped(au, i * 2048, lanes=8, frames=2048, bursts=8, factor=8)
                for i, au in enumerate(first[:4])]
        gap = pause(73) + pause(0) * 3
        stride = 8 * 2
        start = (len(prefix) + len(gap)) // stride
        period = 2048 * stride // 4
        cut = 3 * period + stride  # First carrier frame of the final burst.
        for mapping, samples in (('raw', other), ('fefe', first)):
            with self.subTest(mapping=mapping):
                fefe = mapping == 'fefe'
                sync = uneven(samples[4], fefe, (1, 3, 7), period=period)
                suffix = reference(samples[5:], 16384, 2, 4, fefe)[0]
                chunks = [(0, prefix + gap[:stride]), (start - 2, gap[stride:] + sync[:cut]),
                          (start + cut // stride, sync[cut:] + suffix)]
                self.check(chunks, *lead,
                           stamped(samples[4], start, 1, lanes=8, frames=2048, pauses=3, hint=73, mapping=mapping),
                           *(stamped(au, start + i * 2048, 1, lanes=8, frames=2048, bursts=2, factor=4, mapping=mapping)
                             for i, au in enumerate(samples[5:], 1)))
                # A prediction in place of the sync AU forces a search
                # past real bytes. Its preceding pause is part of the loss.
                self.check([(0, prefix + gap + suffix)], *lead,
                           *(stamped(au, start + i * 2048, 1, lanes=8, frames=2048, bursts=2, factor=4,
                                     mapping=mapping, skipped=len(gap) + 2048 * stride if i == 1 else 0)
                             for i, au in enumerate(samples[6:], 1)))

    def test_eight_lane_pause_train(self):
        # Two of the four 12-byte pauses cross capture boundaries.
        # Both compressed AUs occupy 4096 carrier frames.
        a = reference([SYNC], 8192, 8, 2, True)[0]
        b = reference([PRED], 65536, 1, 4, True)[0]
        gap = pause(73) + pause(0) * 3
        self.check([(0, a + gap[:16]), (N + 1, gap[16:32]), (N + 2, gap[32:] + b)],
                   stamped(SYNC, 0, mapping='fefe', lanes=8, bursts=8),
                   stamped(PRED, N + 3, mapping='fefe', lanes=8, bursts=1, factor=4, pauses=3, hint=73))
        # A wrong Pd in the third pause breaks synchronization. The
        # prediction cannot be used until an independent AU arrives.
        damaged = bytearray(gap)
        damaged[2 * 12 + 6] = 16
        self.check([(0, a + damaged + b + a)],
                   stamped(SYNC, 0, mapping='fefe', lanes=8, bursts=8),
                   stamped(SYNC, 2 * N + 3, 1, skipped=len(gap + b), mapping='fefe', lanes=8, bursts=8))

    def test_pause_spacing_inside_eight_lane_frame(self):
        # One IEC 60958 frame occupies four bytes, one carrier frame sixteen.
        # Pa for an intermediate pause may fall on any stereo pair.
        a, b = (reference([au], 16384, 4, 2, True)[0] for au in (SYNC, PRED))
        for spans in ((5, 3), (3, 4, 5), (5,) + (4,) * 37 + (3,)):
            gap = b''.join(pause(73 if i == 0 else 0) + bytes((n-3)*4) for i, n in enumerate(spans))
            frames = len(gap) // 16
            chunks = [(N + i, gap[16*i:16*i+16]) for i in range(frames)]
            with self.subTest(spans=spans):
                self.check([(0, a), *chunks, (N + frames, b + gap)],
                           stamped(SYNC, 0, mapping='fefe', lanes=8),
                           stamped(PRED, N + frames, mapping='fefe', lanes=8, pauses=frames, hint=73),
                           tail=dict(type='trailing_pause', pause_carrier_frames=frames, first_gap_samples=73))

    def test_partial_pause_groups_and_missing_preamble(self):
        # A gap may end with a zero remainder shorter than an IEC pause.
        # A whole missing pause loses history and orphans the prediction.
        for lanes in (2, 8):
            with self.subTest(lanes=lanes):
                stride = lanes * 2
                a, b = (reference([au], 2048 * lanes, 4, 2, True)[0] for au in (SYNC, PRED))
                gap = pause(73) + bytes(4)
                frames = len(gap) // stride
                malformed = pause(73) + bytes(12 if lanes == 2 else 20)
                recovery = 3 * N + frames + len(malformed) // stride
                chunks = [(0, a + gap), (N + frames, b[:stride]),
                          (N + frames + 1, b[stride:] + malformed + b + a)]
                self.check(chunks, stamped(SYNC, 0, mapping='fefe', lanes=lanes),
                           stamped(PRED, N + frames, mapping='fefe', lanes=lanes, pauses=frames, hint=73),
                           stamped(SYNC, recovery, 1, mapping='fefe', lanes=lanes, skipped=len(malformed + b)))

    def test_pbr_switch_and_loss(self):
        # The first XLL header starts in AU 1 and is due at AU 3.
        # A pause preserves it, losing AU 2 invalidates it. After that
        # gap the next sync AU is 4 and playback resumes at AU 5.
        samples = track(self.root / 'objects-192000-pbr.dtsuhd').samples
        counts = (8, 1, 4, 2, 8, 2, 1, 4)
        factors = (2, 4, 1, 8, 2, 1, 4, 8)
        gap = pause(208, 8) + pause(0, 8)
        for mapping in ('raw', 'fefe'):
            with self.subTest(mapping=mapping):
                wire = [reference([au], 32768 // n, n, factor, mapping == 'fefe')[0]
                        for au, n, factor in zip(samples, counts, factors)]
                prefix = wire[0] + wire[1] + gap

                def expected(i, segment=0):
                    return stamped(samples[i], i * 2048 + (6 if i >= 2 else 0), segment, mapping=mapping,
                                   lanes=8, frames=2048, bursts=counts[i], factor=factors[i],
                                   pauses=6 if i == 2 else 0, hint=208 if i == 2 else 0,
                                   missing=2048 if segment and i == 4 else 0,
                                   skipped=len(gap) + len(wire[3]) if segment and i == 4 else 0)

                self.check([(0, prefix + b''.join(wire[2:]))], *(expected(i) for i in range(8)))
                self.check([(0, prefix), (3 * 2048 + 6, b''.join(wire[3:]))],
                           expected(0), expected(1), *(expected(i, 1) for i in range(4, 8)))

    def test_pbr_clock_after_pause(self):
        # The header spanning AUs 1 and 2 describes the audio due at AU 3.
        # AU 2 carries the complete set header, but its 44.1 kHz clock
        # conflicts with the 48 kHz directory only when the frame is due.
        for fault in ('duration', 'segment', 'rate'):
            with self.subTest(fault=fault):
                self.check_pbr_clock_after_pause(fault)

    def check_pbr_clock_after_pause(self, fault):
        samples = list(track(self.root / 'objects-pbr.dtsuhd').samples)
        tail = len(samples[2]) - (512 - 8)
        if fault == 'rate':
            samples[2] = change_set_rate(samples[2], tail + 8, 6)
        else:
            samples[2] = change_xll_segments(samples[1], samples[2], tail, same_duration=fault == 'segment')
        counts = (8, 1, 4, 2, 8, 2, 1, 4)
        wire = [reference([au], 32768 // n, n, 2, True)[0] for au, n in zip(samples, counts)]
        gap = pause(73) + pause(0) * 3
        before = b''.join(wire[:3]) + gap
        after = b''.join(wire[3:])
        expected = [stamped(samples[i], i * 2048 + (3 if i >= 4 else 0), int(i >= 4), mapping='fefe',
                            lanes=8, frames=2048, bursts=counts[i], skipped=len(gap + wire[3]) if i == 4 else 0)
                    for i in (0, 1, 2, 4, 5, 6, 7)]
        self.check([(0, before), (len(before) // 16, after)], *expected, pipe=True)

    def test_pbr_loss_keeps_nested_preambles_inside_their_periods(self):
        # The prediction completes an XLL header begun in the sync AU.
        # Embed an entire shorter IEC sequence in each half of its audio.
        lead, tail = track(self.root / 'objects-192000-long-lead.dtsuhd').samples
        short = track(self.root / 'objects-pbr-reference.dtsuhd').samples[0]
        restart = track(self.root / 'objects-pbr.dtsuhd').samples[4:]
        stop = pause(93) + pause(0, stop=True)
        period = 32768
        for mapping in ('raw', 'fefe'):
            with self.subTest(mapping=mapping):
                fefe = mapping == 'fefe'
                nested = reference([short], 2048, 4, 1, fefe)[0]
                data = bytearray(tail)
                for i in range(2):
                    pos = i * (len(data) // 2) + 512 - (20 if fefe else 9)
                    data[pos:pos + len(nested):2] = nested[1::2]
                    data[pos + 1:pos + len(nested):2] = nested[::2]
                first, both = (reference([au], period, 2, 2, fefe)[0] for au in (lead, data))
                recovered = reference(restart, 2048, 4, 2, fefe)[0]
                initial = stamped(lead, 0, mapping=mapping, frames=16384, bursts=2)
                self.check([(0, first + both)], initial,
                           stamped(data, 16384, mapping=mapping, frames=16384, bursts=2))
                # Either the first or the second period survives. The same
                # sync AU follows a STOP on the original capture clock.
                for i in range(2):
                    part = both[i * period:(i + 1) * period]
                    at = 16384 + i * 8192
                    chunks = [(0, first), (at, part[:8]), (at + 2, part[8:512]),
                              (at + 128, part[512:]), (32768, stop + recovered)]
                    self.check(chunks, initial,
                               stamped(restart[0], 32774, 1, mapping=mapping, frames=2048,
                                       skipped=period, missing=8192, pauses=6, hint=93),
                               *(stamped(au, 32774 + j * 2048, 1, mapping=mapping, frames=2048)
                                 for j, au in enumerate(restart[1:], 1)))
                # At cold entry Pa can follow a partial carrier period.
                # A cut or broken stuffing reopens the tentative payload.
                final = both[period:]
                self.check([(0, bytes(12) + final + nested)],
                           stamped(short, 8195, skipped=period + 12, mapping=mapping, frames=2048, factor=1))
                trailing = dict(type='trailing_discard', discarded_bytes=period - 512 - len(nested),
                                missing_carrier_frames=0)
                for candidate in (final[:512 + len(nested)], final[:-1] + b'X'):
                    self.check([(0, candidate)],
                               stamped(short, 128, skipped=512, mapping=mapping, frames=2048, factor=1),
                               tail=trailing if len(candidate) == period else None)
                # One fewer missing frame places the claimed first Pa
                # inside the previous AU. Its interval rules out that claim.
                resume = 2048 + 8191
                self.check([(0, nested), (resume, final)],
                           stamped(short, 0, mapping=mapping, frames=2048, factor=1),
                           stamped(short, resume + 128, 1, mapping=mapping, frames=2048, factor=1,
                                   skipped=512, missing=8191), tail=trailing)

    def test_capture_continuation_requires_aligned_associated_pa(self):
        # Burst 1 of 4. Without burst 0 the 01 byte can be raw audio.
        short = track(self.root / 'objects-pbr-reference.dtsuhd').samples[0]
        nested = reference([short], 8192, 4, 2, False)[0]
        prefix = struct.pack('<5H', 0xf872, 0x4e1f, 0x0d11, 8 + len(nested), 0x4601) + bytes(6)
        part = (prefix + nested).ljust(65536, b'\0')
        at = len(prefix + nested) + 16
        auxiliary = reference([short], 4096, 8, 2, False)[0]
        aligned = interleave(part, (2, at, 4096, auxiliary))
        self.check([(0, aligned + nested)], stamped(short, 4096, lanes=8, frames=2048, skipped=len(part)))
        # Moving an associated Pa by one stereo pair contradicts the
        # captured eight-lane carrier. Search can recover the inner AU.
        shifted = interleave(part, (2, at + 4, 4096, auxiliary))
        self.check([(0, shifted + nested)], stamped(short, 1, lanes=8, frames=2048, skipped=16),
                   stamped(short, 4096, 1, lanes=8, frames=2048, skipped=len(part) - len(prefix + nested)))

    def test_gap_drains_earlier_candidates(self):
        # A false 65536-byte period conceals two valid sequences. Both
        # must be delivered on the old clock before applying the gap.
        prefix = reference([LARGE_AU], 65536, 1, 4, False)[0][:24]
        self.check([(0, prefix + A + B), (2 * N + 32, A)],
                   stamped(SYNC, 6, skipped=24), stamped(PRED, 6 + N),
                   stamped(SYNC, 2 * N + 32, 1, missing=26))

    def test_preamble_must_start_on_a_carrier_frame(self):
        # A valid sequence starting mid-frame cannot establish history
        # for a subsequent prediction, even when Pa fits a 16-bit word.
        for shift in (1, 2):
            with self.subTest(shift=shift):
                prefix = bytes(shift) + A + bytes(4 - shift) + B
                self.check([(0, prefix + A)], stamped(SYNC, 2 * N + 1, skipped=len(prefix)))

    def test_truncated_tail(self):
        # All recorded frames are present. The capture ends before the AU.
        for missing in (0, 29):
            with self.subTest(missing=missing):
                self.check([(0, A + B[:16]), (N + 4 + missing, B[16:100])], stamped(SYNC, 0),
                           tail=dict(type='trailing_discard', discarded_bytes=100, missing_carrier_frames=missing))

    def test_hd_clock(self):
        original = self.root / 'ma-88200.dts'
        samples = hd(original).samples
        carrier = self.root / 'ma.iec'
        subprocess.run([args.streams, 'pack', 'dts-hd-2ch', original, carrier], check=True, stdout=subprocess.DEVNULL)
        wire = carrier.read_bytes()
        # 88.2 kHz PCM uses a 176.4 kHz carrier. Contiguous buffers can
        # split even the preamble without a discontinuity.
        self.check([(0, wire[:4]), (1, wire[4:8196]), (2049, wire[8196:])],
                   *(stamped(au, i * 2048, mapping='hd', clock=44100, frames=2048) for i, au in enumerate(samples)))

    def hd_carrier(self, samples, lanes):
        source, dst = self.root / 'groups.dts', self.root / 'groups.iec'
        source.write_bytes(b''.join(samples))
        fmt = 'dts-hd' if lanes == 8 else 'dts-hd-2ch'
        subprocess.run([args.streams, 'pack', fmt, source, dst], check=True, stdout=subprocess.DEVNULL)
        wire = dst.read_bytes()
        dst.unlink()
        return wire

    def test_mixed_pause_restart_pcm(self):
        # Both tracks use eight 192 kHz lanes. The first XLL header spans
        # two AUs. Neither kind of pause should disturb this prefetch.
        first = standalone(self.root / 'xll-delay.dts', 6)
        second = standalone(self.root / 'xll-96.dts', 2, 96000)
        wire = self.hd_carrier(first.samples, 8)
        fresh = self.hd_carrier(second.samples, 8)
        frames = 2048
        period = frames * 16
        padded = pause(0, 8)
        packed = pause(73) + pause(41) + pause(0) * 2
        # The first hint is zero even though later hints are nonzero.
        prefix = wire[:period] + padded + packed + wire[period:2 * period]
        before = prefix + padded + packed[:16]
        after = packed[16:] + wire[2 * period:]
        split = len(before) // 16
        units = [stamped(first.samples[0], 0, mapping='hd', frames=frames, lanes=8),
                 stamped(first.samples[1], frames + 6, mapping='hd', frames=frames, lanes=8, pauses=6)]
        self.check([(0, before), (split, after)], *units,
                   stamped(first.samples[2], 2 * frames + 12, mapping='hd', frames=frames, lanes=8, pauses=6))

        # Same bytes, but a clock gap inside the packed group now orphans
        # the inherited third AU. Only the next declaration can restart.
        missing = 3
        resume = 3 * frames + 12 + missing
        skipped = len(padded + packed) + period
        units += [stamped(au, resume + i * frames, 1, mapping='hd', frames=frames, lanes=8,
                          missing=missing if not i else 0, skipped=skipped if not i else 0)
                  for i, au in enumerate(second.samples)]
        data, rows = self.check([(0, before), (split + missing, after + fresh)], *units)
        cut = sum(row['byte_count'] for row in rows if row['segment_index'] == 0)
        prefix_track = replace(first, samples=first.samples[:2])
        for name, source, recovered in (('xll-delay', prefix_track, data[:cut]), ('xll-96', second, data[cut:])):
            meta, pcm = dts_express.run(args.streams, recovered, 'dts-xll')
            self.assertEqual((meta['sample_rate'], meta['channels']), (source.rate, source.waveforms))
            self.assertTrue(pcm == xll_master(name, source), f'{name}: wrong XLL ramp after pause or restart')

    def restart_hd(self, samples, lanes, frames):
        # Lose the initial declaration of the middle group. A receiver
        # with stale history could consume the following continuations.
        wire = self.hd_carrier(samples, lanes)
        period = frames * 2 * lanes
        expected = [stamped(au, (2 * seg * len(samples) + i) * frames, seg,
                            mapping='hd', frames=frames, lanes=lanes,
                            skipped=len(wire) - period if seg and not i else 0,
                            missing=frames if seg and not i else 0)
                    for seg in range(2) for i, au in enumerate(samples)]
        data, rows = self.check([(0, wire), ((len(samples) + 1) * frames, wire[period:] + wire)], *expected)
        second = sum(r['byte_count'] for r in rows if r['segment_index'] == 0)
        return data[second:]

    def test_xll_restart_pcm(self):
        for name, lanes, order, length, muted in (('delay', 8, (2, 3, 1, 6, 4, 5), 512, 1),
                                                 ('96', 2, (1, 2), 1024, 0)):
            with self.subTest(source=name):
                samples = standalone(self.root / f'xll-{name}.dts', len(order), length * 48000 // 512).samples
                recovered = self.restart_hd(samples, lanes, 2048)
                meta, pcm = dts_express.run(args.streams, recovered, 'dts-xll')
                self.assertEqual(meta['xll_muted_units'], muted)
                self.assertEqual(meta['frames'], len(samples) * length)
                self.assertEqual(meta['sample_rate'], length * 48000 // 512)
                self.assertEqual(meta['channels'], len(order))
                # Signed 24-bit ramps, in output speaker order.
                expected = bytes(muted * length * len(order) * 4) + b''.join(
                    struct.pack('<f', (1 if i % 2 == 0 else -1) * (1301 * ch + 10000 * au + i) / 2**23)
                    for au in range(muted, len(samples)) for i in range(length) for ch in order)
                self.assertTrue(pcm == expected, 'recovered XLL waveform differs from its input ramp')

    def test_lbr_restart(self):
        sync = dts_express.wrap(dts_express.content(), init=1)
        inherited = dts_express.wrap(dts_express.content(), init=0, static=False)
        samples = [dts_express.access_unit()] + [sync, inherited] * 3
        recovered = self.restart_hd(samples, 2, 16384)
        if args.express:
            meta, pcm = dts_express.run(args.streams, recovered)
            self.assertEqual(meta['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'])
            self.assertEqual(meta['frames'], len(samples) * 4096)
            last = list(struct.iter_unpack('<6f', pcm[-4096 * 6 * 4:]))
            dts_express.check_planes(last, (32, 64, 160, 4, 96, 128))

    def test_lbr_programme_clocks(self):
        # Both programmes span 128 ms. The extended one produces 6144
        # samples, the other 4096. Swap clocks at a new decoder init.
        def stereo(rate, init, bitrate):
            return dts_express.wrap(dts_express.tonal(2), groups=2, sample_code=12 if rate == 48000 else 2,
                                    flags=4 if rate == 48000 else 20, component_bytes=512, init=init,
                                    sync_distance=2, bitrate=bitrate)

        def sequence(rates):
            signals = [[stereo(rate, init, bitrate) for init, bitrate in
                        ((2, 32000), (0, 32000), (2, 48000), (0, 48000))] for rate in rates]
            units = [lbr_programmes(assets, clock=0, masks=(1, 2), order=(i % 2, 1 - i % 2))
                     for i, assets in enumerate(zip(*signals))]
            return units, signals

        clocks = ((32000, 48000), (48000, 32000))
        groups = [sequence(rates) for rates in clocks]
        first, second = [self.hd_carrier(units, 2) for units, _ in groups]
        prefix = first + pause(37)
        frames = 16384
        start = len(prefix) // 4
        # Pause before the clock change, split the wrapper at the Pa and
        # just after the first component's decoder initialization.
        chunks = [(0, prefix + second[:4]), (start + 1, second[4:108]), (start + 27, second[108:])]
        expected = [stamped(au, segment * start + i * frames, segment, mapping='hd', clock=32000,
                            frames=frames, pauses=3 if segment and not i else 0, hint=37 if segment and not i else 0)
                    for segment, (units, _) in enumerate(groups) for i, au in enumerate(units)]
        data, rows = self.check(chunks, *expected)
        if args.express:
            at = 0
            for segment, (_, signals) in enumerate(groups):
                end = at + sum(r['byte_count'] for r in rows if r['segment_index'] == segment)
                for programme, original in enumerate(signals):
                    rate = clocks[segment][programme]
                    _, master = dts_express.run(args.streams, b''.join(original))
                    meta, pcm = dts_express.run(args.streams, data[at:end], options=('--presentation', str(programme)))
                    self.assertEqual((meta['sample_rate'], meta['frames']), (rate, len(original) * rate * 128 // 1000))
                    self.assertTrue(any(master) and pcm == master, 'wrong programme samples after an LBR clock switch')
                at = end

    def test_invalid_captures(self):
        full = '0 192000 2 4096\n'
        for name, wire, clock in (
                ('missing clock', A, ''), ('incomplete row', A, '0 192000 2\n'),
                ('extra column', A, '0 192000 2 4096 0\n'), ('negative start', A, '-1 192000 2 4096\n'),
                ('embedded NUL', A, '0 192000 2 4096\x00ignored\n'),
                ('byte count overflow', A, f'0 192000 2 {2**30 + N}\n'),
                ('end overflow', A, f'{2**64 - 1} 192000 2 4096\n'),
                ('overlap', A + B, full + '4095 192000 2 4096\n'),
                ('zero duration', A, full + '4096 192000 2 0\n'),
                ('wrong rate', A, '0 176400 2 4096\n'), ('wrong lanes', A, '0 192000 8 1024\n'),
                ('rate change', A + B, full + '4096 176400 2 4096\n'),
                ('lane change', A + B, full + '4096 192000 8 1024\n'),
                ('short input', A + B[:-1], full + '4096 192000 2 4096\n'),
                ('unstamped suffix', A + b'x', full), ('no sync', B, full)):
            with self.subTest(case=name):
                self.receive(wire, clock, status=1)
        self.receive(A, full, '--resync', status=2)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--express', type=int, choices=(0, 1), default=0)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
