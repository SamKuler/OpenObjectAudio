# SPDX-License-Identifier: Apache-2.0
"""Offline IEC 61937 DTS Type IV reception, physical AU boundaries and clocks."""
import argparse
from array import array
import json
import os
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
