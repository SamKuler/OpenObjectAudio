# SPDX-License-Identifier: Apache-2.0
"""Offline IEC 61937 reception, physical AU boundaries and clocks."""
import argparse
from array import array
from functools import reduce
import json
import os
from operator import xor
import select
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

from dts_ace_mp4 import pair
from dts_express import tonal, wrap
from dts_express_container import express
from dts_hd_mp4_cli import hd
from dts_mp4_fixture import track
from dts_standalone_xll_cli import standalone
from transport_uhd_receiver import reference
from cli_tests import ROOM_44100
from streams_cli import swap
from truehd_containers import access_units, interleave_ac3
from truehd_probe import SMPTE_TIMESTAMP, checked, major, restart, stereo, unit, word
from truehd_fourth import THREE, fourth
from truehd_render_clock import stream


def uneven(au, fefe, cuts=(1, 11, 13), *, period=4096):
    # Four periods with independent cuts, including inside a protected header.
    pc = 0x811 + 256 * (2048, 4096, 8192, 16384, 32768, 65536).index(period)
    wire = bytearray()
    for i, (first, end) in enumerate(zip((0, *cuts), (*cuts, len(au)))):
        data = au[first:end]
        header = pack('>B6xHH', 1, 0xfefe, len(data)) if fefe else b''
        payload = bytes([0x42 + 4 * i]) + header + data  # DelayFactor = 2
        wire.extend(pack('>4H', 0xf872, 0x4e1f, pc, len(payload)))
        wire.extend(payload.ljust(period - 8, b'\0'))
    words = array('H', wire)
    words.byteswap()
    return words.tobytes()


def interleave(primary, *services):
    """Insert complete auxiliary Type IV bursts on independent Pa grids."""
    wire = bytearray(primary)
    for number, offset, period, data in services:
        for at in range(0, len(data), period):
            size = int.from_bytes(data[at + 6:at + 8], 'little')
            start = at + offset
            end = start + 8 + size + size % 2
            assert end <= len(wire) and not any(wire[start:end])
            wire[start:end] = data[at:at + end - start]
            wire[start + 5] |= number << 5
    return bytes(wire)


def delay_input(data, delta):
    old = int.from_bytes(data[2:4], 'big')
    timing = (old + delta) % 65536
    change = old ^ timing
    parity = (change ^ (change >> 4) ^ (change >> 8) ^ (change >> 12)) & 15
    return bytes([data[0] ^ (parity << 4), data[1]]) + pack('>H', timing) + data[4:]


def extra_with_restart(gap, hidden):
    # Check nibble, word count and XOR parity of FBA EXTRA_DATA.
    body = bytes(gap - 2) + hidden
    return checked(word(len(body) // 2)) + bytes([reduce(xor, body, 0xa9)]) + body[1:]


def mat_crossings():
    """Move two FBA units within the FIFO window without changing their audio."""
    units = access_units(stream(73 * 40))
    # AU 11 starts 116 bytes before the divider, AU 23 starts 32 bytes
    # before the trailer. Leave enough room for each displaced successor.
    for index, delta in ((11, 38), (12, 18), (23, 39), (24, 18)):
        units[index] = delay_input(units[index], delta)
    return units


class FixedPeriods(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.dest = self.root / 'compressed.bin'

    def capture(self, fmt, source):
        src, wire = self.root / 'source', self.root / 'wire'
        src.write_bytes(source)
        subprocess.run([args.streams, 'pack', fmt, src, wire, '--chunk-frames', '257'], check=True,
                       stdout=subprocess.DEVNULL)
        data = wire.read_bytes()
        wire.unlink()
        return data

    def receive(self, fmt, wire, expected=None, *, stdin=False, resync=False, clock=None):
        src = self.root / 'capture'
        if not stdin:
            src.write_bytes(wire)
        options = ['--resync'] if resync else []
        if clock is not None:
            path = self.root / 'captured.clock'
            path.write_text(clock)
            options = ['--clock', path]
        proc = subprocess.run([args.streams, 'unpack', fmt, '-' if stdin else src, self.dest, *options],
                              input=wire if stdin else None, capture_output=True, timeout=10)
        self.assertEqual(proc.returncode, int(expected is None), proc.stderr)
        if expected is None:
            self.assertFalse(self.dest.exists())
        else:
            self.assertTrue(self.dest.read_bytes() == expected, 'recovered compressed stream differs')
            self.dest.unlink()
        return list(map(json.loads, proc.stdout.splitlines()))

    @staticmethod
    def pulse(pairs, hint=0, stop=False):
        return pack('<6H', 0xf872, 0x4e1f, 0x103 if stop else 3, 32, hint, 0).ljust(4 * pairs, b'\0')

    def test_syncframes(self):
        for fmt, filename, frames, rate, pairs in (
                ('ac3', 'c_api_mono.ac3', 1536, 48000, 3), ('eac3', 'c_api_room.ec3', 6144, 192000, 4)):
            with self.subTest(fmt=fmt):
                raw = Path(__file__).with_name(filename).read_bytes()
                pc, pd = (1 | (raw[5] & 7) << 8, 8 * len(raw)) if fmt == 'ac3' else (21, len(raw))
                wire = (pack('<4H', 0xf872, 0x4e1f, pc, pd) + swap(raw)).ljust(4 * frames, b'\0')
                self.assertEqual(self.capture(fmt, raw + swap(raw)), wire * 2)
                lead = self.pulse(pairs, 301)
                gap = self.pulse(pairs, 12) + self.pulse(pairs + 1)
                stop = self.pulse(pairs, 21, True)
                a, b, c, tail = self.receive(fmt, lead + wire + gap + wire + stop + wire + stop, raw * 3)
                for i, (row, start, paused, hint) in enumerate((
                        (a, pairs, pairs, 301), (b, 3*pairs + 1 + frames, 2*pairs + 1, 12),
                        (c, 4*pairs + 1 + 2*frames, pairs, 21))):
                    self.assertEqual(row, dict(type='period', period=i, byte_offset=4*start, first_au=i,
                        byte_count=len(raw), access_units=1, capture_first_carrier_frame=start, carrier_rate_hz=rate,
                        first_carrier_frame=frames + 2*pairs + 1 if i == 1 else 0,
                        carrier_channels=2, carrier_frames=frames, source_rate_hz=48000,
                        pause_carrier_frames=paused, first_gap_length=hint, segment_index=int(i == 2), stop=i == 2))
                self.assertEqual(tail, dict(type='trailing_pause', pause_carrier_frames=pairs,
                                            first_gap_length=21, stop=True))
                for offset in (4, 6, 8, len(wire)-1):
                    bad = bytearray(wire)
                    bad[offset] ^= 1
                    self.receive(fmt, wire + bad)
                for offset in (6, 10):
                    bad = bytearray(lead)
                    bad[offset] ^= 1
                    self.receive(fmt, wire + bad + wire)
                self.receive(fmt, lead)
                self.receive(fmt, wire + lead + bytes(len(lead)) + wire)
                self.receive(fmt, wire + lead[:-1])
                self.receive(fmt, wire + wire[:-1])
                self.receive('ac3' if fmt == 'eac3' else 'eac3', wire)

    def test_stop_starts_new_clock(self):
        high = Path(__file__).with_name('c_api_room.ec3').read_bytes()
        low = ROOM_44100.read_bytes()
        first, second = self.capture('eac3', high), self.capture('eac3', low)
        self.receive('eac3', first + self.pulse(4) + second)
        _, row = self.receive('eac3', first + self.pulse(4, stop=True) * 2 + second, high + low, stdin=True)
        self.assertEqual((row['segment_index'], row['source_rate_hz'], row['carrier_rate_hz']), (1, 44100, 176400))

    def test_stop_across_lost_carrier(self):
        au = Path(__file__).with_name('c_api_mono.ac3').read_bytes()
        wire = self.capture('ac3', au)
        pause = self.pulse(3, 33, True)
        torn = wire[:-1] + b'1'
        _, resumed = self.receive('ac3', wire + pause + torn + wire, au * 2, resync=True)
        self.assertEqual((resumed['segment_index'], resumed['first_carrier_frame']), (1, 0))
        self.assertEqual((resumed['stop'], resumed['first_gap_length'], resumed['pause_carrier_frames'],
                          resumed['discarded_bytes']), (True, 33, 3, len(torn)))

    def test_mat_crossings(self):
        units = mat_crossings()[:72]
        raw = b''.join(units)
        wire = self.capture('truehd', interleave_ac3(raw, 24))
        self.assertEqual(wire, self.capture('truehd', SMPTE_TIMESTAMP + raw))
        self.assertEqual(wire[30600:30716] + wire[30728:30728+len(units[11])-116], swap(units[11]))
        self.assertEqual(wire[61384:61416] + wire[61468:61468+len(units[23])-32], swap(units[23]))
        a, b = wire[:61440], wire[61440:]
        pause = self.pulse(4, 17)
        stop = self.pulse(4, 0, True)
        rows = self.receive('truehd', a + pause + b + stop + wire, raw * 2, stdin=True)
        self.assertEqual(len(rows), 6)
        for i, row in enumerate(rows):
            begin, end = (0, 23, 48)[i % 3], (23, 48, 72)[i % 3]
            start = i * 3840 + int(i > 0) + int(i >= 3)
            self.assertEqual(row, dict(type='period', period=i, segment_index=i // 3, byte_offset=start * 16,
                byte_count=sum(map(len, units[begin:end])), first_au=72 * (i // 3) + begin, access_units=end-begin,
                capture_first_carrier_frame=start, first_carrier_frame=start if i < 3 else (i - 3) * 3840,
                carrier_rate_hz=192000, carrier_channels=8, carrier_frames=3840,
                source_rate_hz=48000, pause_carrier_frames=int(i in (1, 3)), first_gap_length=17 if i == 1 else 0,
                stop=i == 3))
        for bad in (a, a + stop + b, a + self.pulse(3) + b, wire + pause + wire, wire + stop + b,
                    wire + pause[:-1], wire[:-1]):
            self.receive('truehd', bad)
        for offset in (5, 6, 8, 30716, 61416, 61439):
            bad = bytearray(wire)
            bad[offset] ^= 1
            self.receive('truehd', bad)
        # Move a fully protected major unit to another legal grid point,
        # preserving all marker bytes and the contents of the FBA payload.
        shifted = bytearray(wire)
        shifted[28:28 + len(units[0]) + 64] = bytes(64) + swap(units[0])
        self.receive('truehd', shifted)

    def test_mat_reacquisition(self):
        # A major can be displaced by integral FIFO ticks. Starts inside
        # a trailer or prefix all land at byte 20, so only a later AU
        # disambiguates those phases after a missing period.
        for rate, delta in ((0, 1), (1, -1), (1, 1), (2, -2), (2, -1), (2, 1), (2, 2)):
            with self.subTest(rate=rate, delta=delta):
                if rate == 2:
                    units = [delay_input(stereo(i * 160, rate), i * 160) for i in range(72)]
                else:
                    units = [fourth(THREE, 0, time=i * (40 << rate), rate=rate) for i in range(72)]
                units[48:] = [delay_input(au, delta) for au in units[48:]]
                raw = b''.join(units)
                wire = self.capture('truehd', raw)
                self.assertEqual(len(wire), 3 * 61440)
                self.receive('truehd', wire, raw)
                third = wire[-61440:]
                expected = b''.join(units[48:])
                if delta > 0:
                    self.receive('truehd', third)
                row, = self.receive('truehd', third, expected, resync=True)
                self.assertEqual((row['access_units'], row['byte_offset']), (24, 0))
                self.assertEqual(row.get('acquisition_skip', 0), max(0, delta * (64 >> rate) - 20))
                first, resumed = self.receive('truehd', wire[:61440] + third, b''.join(units[:24]) + expected,
                    clock='0 192000 8 3840\n7680 192000 8 3840\n')
                self.assertEqual((first['segment_index'], resumed['segment_index']), (0, 1))
                self.assertEqual((resumed['capture_first_carrier_frame'], resumed['first_carrier_frame'],
                                  resumed['missing_carrier_frames'], resumed['discarded_bytes']), (7680, 0, 3840, 0))

    def test_mat_restart_inside_period(self):
        # AU 23 straddles the first trailer. AU 31 is the next restart,
        # seven nominal AU intervals after the second period's origin.
        units = mat_crossings()[:72]
        wire = self.capture('truehd', b''.join(units))[61440:]
        self.receive('truehd', wire)
        joined, following = self.receive('truehd', wire, b''.join(units[31:]), resync=True, stdin=True)
        self.assertEqual((joined['byte_offset'], joined['access_units'], joined['acquisition_skip']),
                         (0, 17, 7 * 2560 - 20))
        self.assertEqual((following['segment_index'], following['first_au'], following['access_units']),
                         (0, 17, 24))

    def test_mat_restart_after_bad_au(self):
        # The major at AU 12 has just four bytes before the divider. AU 11
        # claims to cover it. AU 22 claims to extend into the next period.
        units = [delay_input(stereo(i * 160, 2), i * 160 - (i == 12)) for i in range(24)]
        clean = self.capture('truehd', b''.join(units))
        self.assertEqual(clean[30712:30716] + clean[30728:30732], swap(units[12][:8]))
        for fault, first in (('crc', 1), ('divider', 12), ('tail', 23)):
            with self.subTest(fault=fault):
                wire = bytearray(clean)
                if fault == 'crc':
                    wire[28 + 30] ^= 1
                else:
                    start = 8 + (first - 1) * 2560
                    if fault == 'tail':
                        wire[28:30716] = bytes(30716 - 28)
                        wire[30728:start] = bytes(start - 30728)
                    wire[start:start + 2] = b'\xff\x0f'
                self.receive('truehd', wire)
                row, = self.receive('truehd', wire, b''.join(units[first:]), resync=True)
                offset = first * 2560 - 16 * (first == 12)
                self.assertEqual((row['acquisition_skip'], row['access_units'], row['first_au']),
                                 (offset - 20, 24 - first, 0))

    def test_mat_restart_respects_valid_au_extent(self):
        # An independently valid FBA at payload byte 128 is actually part
        # of the first AU's protected EXTRA_DATA. Its clock would match
        # the second AU exactly if the receiver started inside that field.
        hidden = delay_input(stereo(), 2)
        extra = extra_with_restart(96 - len(stereo()), hidden)
        outer = unit(major('', 0x14, 0, 1), [restart(0, 0, 2)], extra=extra)
        second = delay_input(stereo(40), 40)
        wire = bytearray(self.capture('truehd', outer + second))
        # Move the containing AU to byte 32, off the 48 kHz FIFO grid.
        wire[28:40 + len(outer)] = bytes(12) + swap(outer)
        self.receive('truehd', wire)
        row, = self.receive('truehd', wire, second, resync=True)
        self.assertEqual(row['acquisition_skip'], 2560 - 20)
        # Without the enclosing AU, both restarts are available.
        wire[40:136] = bytes(96)
        row, = self.receive('truehd', wire, hidden + second, resync=True)
        self.assertEqual(row['acquisition_skip'], 128 - 20)

    def test_mat_restart_after_minor_clock_conflict(self):
        # A minor cannot rebase the FIFO clock. Even with a clock error
        # its complete, checked contents are still part of the same AU.
        for index, start, gap, delta in ((1, 2560, 64, 1), (24, 20, 108, 2)):
            with self.subTest(index=index):
                tick = 40 * index
                prefix = b''.join(delay_input(stereo(t), t) for t in range(0, tick, 40))
                hidden = delay_input(stereo(tick), tick + delta)
                extra = extra_with_restart(gap - len(unit(b'', [bytes(8)])), hidden)
                timing = int.from_bytes(prefix[2:4], 'big') + tick
                minor = unit(b'', [bytes(8)], extra, input_timing=timing)
                next_au = delay_input(stereo(tick + 40), tick + 40)
                wire = bytearray(self.capture('truehd', prefix + minor + next_au))
                at = (index // 24) * 61440 + 8 + start
                wire[at:at + 4] = swap(delay_input(minor, 1)[:4])
                self.receive('truehd', wire)
                expected = prefix + next_au if index == 24 else next_au
                rows = self.receive('truehd', wire, expected, resync=True)
                self.assertEqual((rows[-1]['access_units'], rows[-1]['acquisition_skip']),
                                 (1, (1 + index % 24) * 2560 - 20))

    def test_mat_clock_conflict_in_split_major(self):
        # Clock validation of AU 23 completes in the next period. Its
        # first 32 bytes arrived before the trailer. The embedded AU at
        # byte 128 of the new payload would also match AU 24's clock.
        prefix = b''.join(delay_input(stereo(t), t) for t in range(0, 920, 40))
        hidden = delay_input(stereo(920), 962)
        extra = extra_with_restart(32 + 108 - len(stereo()), hidden)
        timing = int.from_bytes(prefix[2:4], 'big') + 959
        split = unit(major('', 0x14, 0, 1), [restart(0, 920, 2)], extra=extra, input_timing=timing)
        last = delay_input(stereo(960), 1000)
        wire = bytearray(self.capture('truehd', prefix + split + last))
        self.receive('truehd', wire, prefix + split + last)
        wire[61384:61388] = swap(delay_input(split, -1)[:4])
        self.receive('truehd', wire)
        _, row = self.receive('truehd', wire, prefix + last, resync=True)
        self.assertEqual((row['acquisition_skip'], row['abandoned_bytes'], row['access_units']),
                         (2560 - 20, 32, 1))

    def test_mat_rebase_at_clock_change(self):
        units = [delay_input(stereo(i * 40), i * 40) for i in range(24)]
        wire = bytearray(self.capture('truehd', b''.join(units)))
        # Change the FIFO clock from AU 8 onwards, with correct parity and
        # uninterrupted restart times. AU 8 itself can initialize a new clock.
        for i in range(8, len(units)):
            units[i] = delay_input(units[i], 1)
            start = 8 + 2560 * i
            wire[start:start + 4] = swap(units[i][:4])
        self.receive('truehd', wire)
        row, = self.receive('truehd', wire, b''.join(units[8:]), resync=True)
        self.assertEqual((row['acquisition_skip'], row['access_units']), (8 * 2560 - 20, 16))

    def test_mat_restart_search_ends_at_trailer(self):
        # No later major follows the damaged last unit in period 1.
        # Period 2 must be searched from the start again.
        units = [delay_input(stereo(t), t) for t in range(0, 72 * 40, 40)]
        wire = bytearray(self.capture('truehd', b''.join(units)))
        wire[61440 + 8 + 23 * 2560 + 30] ^= 1
        _, resumed = self.receive('truehd', wire, b''.join(units[:24] + units[48:]), resync=True)
        self.assertEqual((resumed['byte_offset'], resumed['discarded_bytes'], resumed['access_units']),
                         (2 * 61440, 61440, 24))
        self.assertEqual((resumed['segment_index'], resumed['first_carrier_frame']), (1, 0))

    def test_mat_restart_after_broken_continuation(self):
        # The previous period contributed 32 bytes of AU 23. A false
        # restart in its suffix must not mask the real restart at AU 31.
        units = mat_crossings()[:72]
        wire = bytearray(self.capture('truehd', b''.join(units)))
        at = 61440 + 8 + 64
        wire[at:at + 8] = swap(units[0][:8])
        pause = self.pulse(4, 37)
        capture = wire[:61440] + pause + wire[61440:]
        self.receive('truehd', capture)
        first, joined, last = self.receive('truehd', capture, b''.join(units[:23] + units[31:]),
            clock='71 192000 8 3841\n3912 192000 8 7680\n')
        self.assertEqual((first['access_units'], joined['first_au'], joined['access_units']), (23, 23, 17))
        self.assertEqual((joined['byte_offset'], joined['acquisition_skip'], joined['abandoned_bytes']),
                         (61456, 7 * 2560 - 20, 32))
        self.assertEqual((joined['capture_first_carrier_frame'], joined['pause_carrier_frames'],
                          joined['first_gap_length'], joined['segment_index'], joined['first_carrier_frame']),
                         (3912, 1, 37, 1, 0))
        self.assertEqual((last['first_au'], last['access_units'], last['first_carrier_frame']), (40, 24, 3840))

    def test_mat_partial_only_period(self):
        # An AU starting 32 bytes before the second trailer is delivered
        # in the third period, even if it is the only data in the second.
        major, minor = access_units(stream(80))
        late = delay_input(minor, 1879)
        wire = self.capture('truehd', major + late)
        train = self.pulse(3, 37) + self.pulse(5)
        rows = self.receive('truehd', wire[:122880] + train + wire[122880:], major + late)
        self.assertEqual([(r['first_au'], r['access_units'], r['byte_count']) for r in rows],
                         [(0, 1, len(major)), (1, 0, 0), (1, 1, len(late))])
        self.assertEqual(rows[2]['first_carrier_frame'], 2 * 3840 + 2)
        # A wholly empty second period cannot convey that prefix.
        empty = bytearray(wire)
        empty[122824:122856] = bytes(32)
        self.receive('truehd', empty)
        stop = self.pulse(4, 12, True)
        partial = wire[:2 * 61440]
        self.receive('truehd', partial + stop)
        _, _, pause, loss = self.receive('truehd', partial + stop, major, resync=True)
        self.assertTrue(pause['stop'])
        self.assertEqual(loss, dict(type='trailing_discard', discarded_bytes=0, abandoned_bytes=32))
        first, _, new, _, _ = self.receive('truehd', partial + wire, major + major + late,
            clock='0 192000 8 7680\n9000 192000 8 11520\n')
        self.assertEqual((first['segment_index'], new['segment_index'], new['abandoned_bytes'],
                          new['missing_carrier_frames']), (0, 1, 32, 1320))

    @unittest.skipIf(os.name == 'nt', 'select on anonymous pipes requires POSIX')
    def test_live_period_delivery(self):
        raw = stream(48 * 40)
        wire = self.capture('truehd', raw)
        with subprocess.Popen([args.streams, 'unpack', 'truehd', '-', self.dest],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                for i in range(2):
                    for part in (wire[i*61440:i*61440+3], wire[i*61440+3:(i+1)*61440]):
                        proc.stdin.write(part)
                        proc.stdin.flush()
                    self.assertTrue(select.select([proc.stdout], [], [], 5)[0], 'waiting for a later MAT period')
                    row = json.loads(proc.stdout.readline())
                    self.assertEqual((row['period'], row['access_units']), (i, 24))
                    self.assertEqual(self.dest.read_bytes(), b''.join(access_units(raw)[:24*(i+1)]))
                proc.stdin.close()
                self.assertEqual(proc.wait(5), 0)
            finally:
                if proc.poll() is None:
                    proc.kill()


class TypeIV(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-type-iv-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.dest = cls.root / 'received'
        cls.dest.mkdir()
        cls.pbr = track(cls.root / 'objects-192000-pbr.dtsuhd').samples

    def carrier(self, samples, mode, *options):
        src, dst = self.root / 'source.dts', self.root / 'packed.iec'
        src.write_bytes(b''.join(samples))
        subprocess.run([args.streams, 'pack', mode, src, dst, *options], check=True, stdout=subprocess.DEVNULL)
        wire = dst.read_bytes()
        dst.unlink()
        return wire

    def receive(self, wire, *, reject=False, stdin=False):
        src, dst = self.root / 'capture.iec', self.dest / 'out.dts'
        if not stdin:
            src.write_bytes(wire)
        proc = subprocess.run([args.streams, 'unpack', 'dts-iv', '-' if stdin else src, dst],
                              input=wire if stdin else None, capture_output=True)
        self.assertEqual(proc.returncode, int(reject), proc.stderr)
        records = list(map(json.loads, proc.stdout.splitlines()))
        if reject:
            self.assertEqual(list(self.dest.iterdir()), [], 'failed reception left partial output')
            return records
        data = dst.read_bytes()
        dst.unlink()
        return data, records

    def check(self, wire, samples, mapping, clock, channels, schedule, *, stdin=False):
        # byte_offset refers to Pa in the capture, byte_count to the AU.
        data, records = self.receive(wire, stdin=stdin)
        self.assertTrue(data == b''.join(samples), 'recovered physical AUs differ from the source')
        self.assertEqual(len(records), len(samples))
        self.assertEqual(len(schedule), len(samples))
        first = 0
        for i, (au, (ticks, bursts, factor), row) in enumerate(zip(samples, schedule, records)):
            frames = ticks * 4
            expected = dict(type='au', au=i, mapping=mapping, byte_offset=first * channels * 2,
                            byte_count=len(au), first_carrier_frame=first, carrier_rate_hz=clock * 4,
                            carrier_channels=channels, carrier_frames=frames, bursts_per_au=bursts,
                            delay_factor=factor, nominal_delay_frames=frames + frames // factor if factor else 0)
            self.assertEqual({k: row[k] for k in expected}, expected)
            first += frames
        self.assertEqual(first * channels * 2, len(wire))

    def test_hd(self):
        # Both inherited LBR clocks and partial XLL frames are carried as
        # individual physical AUs, including the acquisition interval.
        for name, samples, clock, lanes, ticks in (
                ('LBR', express(48000, flags=4).samples, 32000, 2, 4096),
                ('XLL', standalone(self.root / 'xll-delay.dts', 6).samples, 48000, 8, 512),
                ('MA', hd(self.root / 'ma-88200.dts').samples, 44100, 2, 512)):
            with self.subTest(codec=name):
                wire = self.carrier(samples, 'dts-hd' if lanes == 8 else 'dts-hd-2ch')
                self.check(wire, samples, 'hd', clock, lanes, [(ticks, 1, 0)] * len(samples))

    def test_hd_period_changes(self):
        # The lane count and base rate stay fixed while the AU durations
        # grow and shrink. A 65536-byte period spans several stdin reads.
        ticks = (512, 4096, 1024, 2048)
        samples = [hd(self.root / f'ma-ticks-{n}.dts').samples[0] for n in ticks]
        wire = self.carrier(samples, 'dts-hd-2ch')
        self.check(wire, samples, 'hd', 48000, 2, [(n, 1, 0) for n in ticks], stdin=True)

    def test_interleaved_services(self):
        # IEC 61937-1 §§6.1.6 and 6.1.8.6. Each service has its own
        # period, ordinal and delay. Only number zero supplies output.
        samples = pair()
        for lanes in (2, 8):
            period = 2048 * lanes
            offset = 132 if lanes == 2 else 128
            for fefe in (False, True):
                with self.subTest(lanes=lanes, fefe=fefe):
                    main = reference(samples, period, 4, 2, fefe)[0]
                    fast = reference([samples[0]] * 2, period // 2, 8, 8, not fefe)[0]
                    slow = reference(samples, 2 * period, 2, 1, fefe)[0]
                    wire = interleave(main, (1, offset, period // 2, fast), (7, 512, 2 * period, slow))
                    self.check(wire, samples, 'fefe' if fefe else 'raw', 48000, lanes, [(1024, 4, 2)] * 2)
                    # An extra main Pa, another data type, an invalid Pd
                    # or an unaligned secondary Pa still breaks framing.
                    for field, mask in ((5, 0x20), (4, 1), (7, 0x80)):
                        bad = bytearray(wire)
                        bad[offset + field] ^= mask
                        self.receive(bad, reject=True)
                    shifted = offset + (2 if lanes == 2 else 4)
                    self.receive(interleave(main, (1, shifted, period // 2, fast)), reject=True)

    def test_associated_spacing(self):
        # FEFE occupies 48 bytes including its odd final word. Raw
        # occupies 36 bytes. Leave exactly four zero words in each gap.
        sync = pair()[0]
        main = reference([sync], 16384, 1, 2, True)[0]
        other = reference([sync], 16384, 1, 4, False)[0]
        def mix(first, second, last):
            return interleave(main, (1, first, 16384, other), (2, second, 16384, other), (3, last, 16384, other))
        self.check(mix(56, 100, 16340), [sync], 'fefe', 48000, 2, [(1024, 1, 2)])
        for offsets in ((52, 100, 16340), (56, 96, 16340), (56, 100, 16344)):
            self.receive(mix(*offsets), reject=True)
        odd = bytearray(interleave(other, (4, 128, 16384, main)))
        odd[128 + 46] = 1
        self.receive(odd, reject=True)
        for unknown in (b'\x72', b'\x72\xf8\x1f\x4e', b'\x01\x02\x03\x04'):
            damaged = bytearray(main)
            damaged[128:128 + len(unknown)] = unknown
            self.receive(damaged, reject=True)

    def test_associated_hd_wrapper(self):
        sync = pair()[0]
        main = reference([sync], 16384, 1, 2, False)[0]
        au = wrap(tonal(2), groups=2, component_bytes=255)
        other = self.carrier([au], 'dts-hd-2ch')
        wire = interleave(main, (3, 128, 65536, other))
        self.check(wire, [sync], 'raw', 48000, 2, [(1024, 1, 2)])
        # The next Pa may follow the end of Pd plus eight zero bytes.
        # Zeros inside the 320-byte aligned packet cannot pay that gap.
        follow = interleave(wire, (4, 128 + 320 + 8, 16384, main))
        self.check(follow, [sync], 'raw', 48000, 2, [(1024, 1, 2)])
        self.receive(interleave(wire, (4, 128 + 320, 16384, main)), reject=True)
        # The AU ends in the high byte of the final carrier word. Check
        # both its unused low byte and the extra 16-byte alignment fill.
        for field in (9, 10, 16, 18, 20 + len(au) - 1, 20 + len(au) + 1):
            bad = bytearray(wire)
            bad[128 + field] ^= 0x40
            self.receive(bad, reject=True)
            bad[128 + 4] |= 0x80
            self.check(bad, [sync], 'raw', 48000, 2, [(1024, 1, 2)])
        for pd in (1, 8, 12, 23, 24, 25):
            bad = bytearray(main)
            bad[128:136] = pack('<4H', 0xf872, 0x4e1f, 0x2511, pd)
            self.receive(bad, reject=True)
        # Pd = 24 is reachable, but the AU still needs space for a sync word.
        bad = bytearray(main)
        bad[128:148] = pack('<10H', 0xf872, 0x4e1f, 0x2511, 24, 0x100, 0, 0, 0, 0xfefe, 2)
        self.receive(bad, reject=True)

    def test_associated_mbcontrol(self):
        sync = pair()[0]
        main = reference([sync], 16384, 1, 2, False)[0]
        # Raw fragment 2 starts with 01, which only identifies FEFE
        # when seen at the beginning of the sequence.
        wire = interleave(main, (1, 128, 4096, uneven(sync, False)),
                          (2, 256, 16384, reference([sync], 16384, 1, 8, True)[0]))
        self.check(wire, [sync], 'raw', 48000, 2, [(1024, 1, 2)])
        # Reserved bit, index past the end, damaged marker and size.
        for field, mask in ((9, 0x80), (9, 4), (16, 1), (18, 1)):
            bad = bytearray(wire)
            bad[256 + field] ^= mask
            self.receive(bad, reject=True)
            bad[256 + 4] |= 0x80
            self.check(bad, [sync], 'raw', 48000, 2, [(1024, 1, 2)])

    def test_associated_alignment_before_ftoc(self):
        # Only the first fragment has an associated Pa off the eight-lane
        # grid. At that point only the compressed sync word is available.
        sync = pair()[0]
        main = reference([sync], 8192, 8, 4, False)[0]
        extra = reference([sync], 8192, 8, 8, True)[0]
        wire = interleave(main, (2, 128, 8192, extra))
        self.check(wire, [sync], 'raw', 48000, 8, [(1024, 8, 4)])
        shifted = interleave(main[:8192], (2, 132, 8192, extra[:8192]))
        self.receive(shifted + wire[8192:], reject=True)

    def test_uhd_boundaries(self):
        # Independent Profile 2 full mixes. Exercise all MBControl settings
        # across both sync and prediction-only units, including all Pc periods.
        samples = pair() * 8
        schedule = [(1024, count, factor) for factor in (8, 4, 2, 1) for count in (1, 2, 4, 8)]
        for mapping in ('raw', 'fefe'):
            fefe = mapping == 'fefe'
            for lanes in (2, 8):
                with self.subTest(mapping=mapping, lanes=lanes):
                    wire = b''.join(reference([au], ticks * 8 * lanes // n, n, factor, fefe)[0]
                                    for au, (ticks, n, factor) in zip(samples, schedule))
                    self.check(wire, samples, mapping, 48000, lanes, schedule)
            # The third fragment starts with 01 even in raw mode. Infer
            # the mapping from the first fragment of the AU only.
            self.check(uneven(samples[0], fefe), samples[:1], mapping, 48000, 2, [(1024, 4, 2)])

    def test_uhd_general_mix(self):
        # Profile 3 XLL at four times the base clock. PBR prefetch can
        # transmit several XLL frames in one physical AU and only a tail in another.
        for samples, clock, ticks, lanes, count in (
                (self.pbr, 48000, 512, 8, 8),
                (track(self.root / 'objects-176400.dtsuhd').samples, 44100, 512, 8, 4),
                (track(self.root / 'objects-192000-long.dtsuhd').samples, 48000, 4096, 2, 1)):
            for mapping in ('raw', 'fefe'):
                with self.subTest(clock=clock, ticks=ticks, mapping=mapping):
                    wire = self.carrier(samples, 'dts-uhd', '--uhd-payload', mapping, '--delay-factor', '2',
                                        '--carrier-channels', str(lanes), '--bursts-per-au', str(count))
                    self.check(wire, samples, mapping, clock, lanes, [(ticks, count, 2)] * len(samples))

    def test_pause_clock(self):
        # Four 12-byte IEC pauses span the same three eight-lane
        # carrier frames as one 48-byte Kodi pause.
        samples = pair()
        for lanes, spacing in ((2, 12), (8, 48), (8, 12)):
            period = 2048 * lanes
            for fefe in (False, True):
                with self.subTest(lanes=lanes, spacing=spacing, fefe=fefe):
                    def pause(hint):
                        return pack('<5H', 0xf872, 0x4e1f, 3, 32, hint).ljust(spacing, b'\0')

                    first, second = (reference([au], period, 4, 2, fefe)[0] for au in samples)
                    count = 6 * lanes // spacing
                    gap = pause(1104) + pause(0) * (1280 * count - 1)
                    capture = first + gap + second + pause(7) + pause(0) * (count - 1)
                    coded, (a, b, tail) = self.receive(capture)
                    self.assertEqual(coded, b''.join(samples))
                    self.assertEqual((a['pause_carrier_frames'], a['first_gap_samples']), (0, 0))
                    self.assertEqual((b['pause_carrier_frames'], b['first_gap_samples']), (3840, 1104))
                    self.assertEqual((b['first_carrier_frame'], b['byte_offset']), (4096 + 3840, len(first + gap)))
                    self.assertEqual(tail, dict(type='trailing_pause', pause_carrier_frames=3, first_gap_samples=7))
                    self.receive(gap + first, reject=True)
                    self.receive(first[:period] + gap + first[period:], reject=True)
                    self.receive(first + gap[:-1], reject=True)
                    self.receive(first + gap[:-1] + b'X' + second, reject=True)

    def test_intermediate_pause_is_pair_aligned(self):
        samples = pair()
        a, b = (reference([au], 16384, 4, 2, False)[0] for au in samples)
        pulse = pack('<6H', 0xf872, 0x4e1f, 3, 32, 73, 0)
        gap = pulse + bytes(8) + pulse
        data, (_, row, tail) = self.receive(a + gap + b + gap, stdin=True)
        self.assertEqual(data, b''.join(samples))
        self.assertEqual((row['first_carrier_frame'], row['pause_carrier_frames']), (4098, 2))
        self.assertEqual(tail, dict(type='trailing_pause', pause_carrier_frames=2, first_gap_samples=73))
        # The next audio AU and the final clock must still be carrier-aligned.
        self.receive(a + gap[:20] + b, reject=True)
        self.receive(a + gap[:20], reject=True)

    def test_exact_pause_boundaries(self):
        # Use as many complete 12-byte IEC pauses as fit, then finish on
        # a carrier frame. The last gap has no following Pa to mark its end.
        samples = pair()
        pulse = pack('<6H', 0xf872, 0x4e1f, 3, 32, 73, 0)
        for lanes, frames in ((2, 4), (2, 5), (8, 1), (8, 2)):
            with self.subTest(lanes=lanes, frames=frames):
                first, second = (reference([au], 2048 * lanes, 4, 2, False)[0] for au in samples)
                n, padding = divmod(frames * 2 * lanes, len(pulse))
                gap = pulse * n + bytes(padding)
                data, (_, row, tail) = self.receive(first + gap + second + gap, stdin=True)
                self.assertEqual(data, b''.join(samples))
                self.assertEqual((row['byte_offset'], row['first_carrier_frame'], row['pause_carrier_frames']),
                                 (len(first + gap), 4096 + frames, frames))
                self.assertEqual(tail, dict(type='trailing_pause', pause_carrier_frames=frames, first_gap_samples=73))
                self.receive(first + gap[:-1], reject=True)
                self.receive(first + gap[:-1] + b'X' + second, reject=True)
                self.receive(first[:2048 * lanes] + gap + first[2048 * lanes:], reject=True)

    @unittest.skipUnless(os.name == 'posix', 'POSIX broken pipe')
    def test_closed_report_pipe(self):
        dst = self.dest / 'interrupted.dts'
        wire = uneven(pair()[0], False)
        read, write = os.pipe()
        os.close(read)
        with os.fdopen(write, 'wb') as report:
            p = subprocess.run([args.streams, 'unpack', 'dts-iv', '-', dst],
                               input=wire, stdout=report, stderr=subprocess.PIPE)
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertFalse(dst.exists())

    def test_hd_rejection(self):
        # Validate the HD wrapper as well as its nested AU. A continuation
        # lacks a usable LBR clock until the initial declaration is received.
        samples = express(48000).samples[:2]
        wire = self.carrier(samples, 'dts-hd-2ch')
        period = 65536
        for label, position in (('Pd', 6), ('wrapper', 9), ('size', 18), ('ExSS sync', 21),
                                ('stuffing', period - 1)):
            with self.subTest(case=label):
                bad = bytearray(wire)
                bad[period + position] ^= 1
                self.receive(bad, reject=True)
        self.receive(wire[period:], reject=True)

    def test_inconsistent_bursts(self):
        sync, predicted = pair()
        period = 4096
        raw = reference([sync], period, 4, 2, False)[0]
        fefe = reference([sync], period, 4, 2, True)[0]
        # Corrupt a later AU after a complete one has reached the receiver.
        for label, source, position, bit in (
                ('Pa', raw, 0, 1), ('reserved Pc', raw, 5, 6), ('oversized Pd', raw, 7, 16),
                ('reserved control', raw, 9, 128), ('index', raw, period + 9, 4),
                ('count', raw, period + 9, 32), ('factor', raw, period + 9, 1),
                ('chunk marker', fefe, period + 16, 1), ('chunk size', fefe, period + 18, 1),
                ('reserved chunk field', fefe, period + 12, 1), ('odd word pad', fefe, 26, 1),
                ('stuffing', raw, 2 * period - 1, 1)):
            with self.subTest(case=label):
                bad = bytearray(source)
                bad[position] ^= bit
                accepted, = self.receive(source + bad, reject=True)
                self.assertEqual((accepted['au'], accepted['byte_count']), (0, len(sync)))

        hd_wire = self.carrier(standalone(self.root / 'xll-stereo.dts', 2).samples, 'dts-hd-2ch')
        wide = reference([sync], 16384, 4, 2, False)[0]
        for label, wire in (
                ('empty', b''), ('short preamble', raw + raw[:7]), ('short period', raw[:-1]),
                ('missing burst', raw + raw[:-period]), ('missing initial sync', uneven(predicted, False)),
                ('empty fragment', uneven(sync, True, (1, 1, 13))),
                ('empty raw fragment', uneven(sync, False, (1, 1, 13))),
                ('wrong total duration', reference([sync], 2048, 4, 2, False)[0]),
                ('two AUs in one sequence', uneven(sync + predicted, False)),
                ('mapping change', raw + fefe), ('profile change', raw + hd_wire),
                ('period change inside AU', raw[:period] + wide[16384:]), ('lane change', raw + wide),
                ('clock change', raw + uneven(pair(rate=44100)[0], False)),
                ('unfinished XLL acquisition', reference(self.pbr[:1], 8192, 4, 2, True)[0])):
            with self.subTest(case=label):
                self.receive(wire, reject=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
