# SPDX-License-Identifier: Apache-2.0
"""Offline DTS Type IV capture entry, loss of lock and reacquisition."""
import argparse
from binascii import crc_hqx
import json
import os
from pathlib import Path
import select
from struct import pack
import subprocess
import tempfile
import unittest

from dts_ace_mp4 import pair
from dts_express import run as decode, tonal, wrap
from dts_express_presentations import multiplex as lbr_programmes
from dts_hd_mp4_cli import hd
from dts_standalone_xll_cli import standalone
from dts_mp4_fixture import track
from fixtures.dts_embedded import asset, multiplex, omit_static, split
from transport_receiver import xll_master
from transport_uhd_receiver import reference
from transport_unpack import interleave, uneven


# 12-byte sync FTOC, three metadata bytes and one opaque 65,504-byte
# ACE chunk. The 16-bit length tier includes offsets 512, 2048 and 8192.
LARGE_AU = bytes.fromhex('40411bf2 2e18033f5780 448d 010008') + bytes(65504)


def pause(hint, lanes=2, *, stop=False):
    return pack('<5H', 0xf872, 0x4e1f, 0x103 if stop else 3, 32, hint).ljust(6 * lanes, b'\0')


def change_xll_segments(lead, tail, start, *, same_duration=False):
    # The 16-byte XLL header is split evenly. At 48 kHz, changing both
    # exponents switches 2 × 256 to 1 × 512 with the same total duration.
    changed = bytearray(tail)
    changed[start + 1] ^= 0x88 if same_duration else 0x80
    crc = crc_hqx(lead[-4:] + changed[start:start + 6], 0xffff)
    changed[start + 6:start + 8] = pack('>H', crc)
    return bytes(changed)


def change_set_rate(au, start, code):
    # TS 102 114 Table 8-4, the two original waveforms in the ramp
    # fixtures put sFreqIndex at bit 26 of the channel-set subheader.
    end = start + 1 + (int.from_bytes(au[start:start + 2], 'big') >> 6)
    assert au[start + 1] & 63 == 7 and crc_hqx(au[start:end], 0xffff) == 0
    changed = bytearray(au)
    changed[start + 3] = (changed[start + 3] & 0xc3) | code << 2
    changed[end - 2:end] = pack('>H', crc_hqx(changed[start:end - 2], 0xffff))
    return bytes(changed)


def unit(payload, mapping, segment=0, skipped=0, *, lanes=2, clock=48000, frames=4096, pauses=0, hint=0,
         bursts=4, factor=2):
    multi = mapping != 'hd'
    return payload, dict(type='au', mapping=mapping, byte_count=len(payload), segment_index=segment,
                         discarded_bytes=skipped, pause_carrier_frames=pauses, first_gap_samples=hint,
                         carrier_rate_hz=4 * clock, carrier_channels=lanes, carrier_frames=frames,
                         bursts_per_au=bursts if multi else 1, delay_factor=factor if multi else 0,
                         nominal_delay_frames=frames + frames // factor if multi else 0)


class Resync(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='ooa-resync-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)

    def receive(self, wire, *, strict=False, reject=False):
        with tempfile.TemporaryDirectory(dir=self.root) as tmp:
            src, dst = Path(tmp) / 'input.iec', Path(tmp) / 'recovered.dts'
            src.write_bytes(wire)
            options = () if strict else ('--resync',)
            result = subprocess.run([args.streams, 'unpack', 'dts-iv', src, dst, *options], capture_output=True)
            self.assertEqual(result.returncode, int(reject), result.stderr)
            if reject:
                self.assertFalse(dst.exists())
                return
            return dst.read_bytes(), list(map(json.loads, result.stdout.splitlines()))

    def check(self, wire, *units, tail=None):
        data, records = self.receive(wire)
        self.assertTrue(data == b''.join(payload for payload, _ in units), 'incorrect compressed AU sequence')
        if tail:
            self.assertEqual(records.pop(), tail)
        self.assertEqual(len(records), len(units))
        # Pa offsets are absolute. Only the frame clock restarts after loss.
        offset = frame = 0
        segment = stride = 0
        for i, ((_, expected), row) in enumerate(zip(units, records)):
            # A pause belongs to the previous carrier. A newly acquired
            # segment starts at its own first audio Pa.
            frame += expected['pause_carrier_frames']
            offset += expected['discarded_bytes'] + stride * expected['pause_carrier_frames']
            if expected['segment_index'] != segment:
                segment, frame = expected['segment_index'], 0
            stride = 2 * expected['carrier_channels']
            expected.update(au=i, byte_offset=offset, first_carrier_frame=frame)
            self.assertEqual({k: row[k] for k in expected}, expected)
            frame += expected['carrier_frames']
            offset += stride * expected['carrier_frames']
        if tail:
            offset += tail.get('discarded_bytes', 0) + stride * tail.get('pause_carrier_frames', 0)
        self.assertEqual(offset, len(wire))

    def test_orphans_and_damaged_sequence(self):
        sync, predicted = pair()
        for mapping in ('raw', 'fefe'):
            with self.subTest(mapping=mapping):
                a, b = (uneven(au, mapping == 'fefe') for au in (sync, predicted))
                # Enter mid-fragment. The next complete predictive AU needs
                # the unobserved synchronization frame and is also skipped.
                orphan = a[13:] + b
                self.receive(orphan, reject=True)
                self.receive(orphan + a, strict=True, reject=True)
                bad = bytearray(a)
                bad[4096 + 9] ^= 4  # Duplicate BurstIndex zero in fragment 1.
                gap = bad + b
                # Lose the final burst. The next index zero is already a
                # valid new AU, so the search must retry its first Pa.
                short = a[:-4096]
                capture = orphan + a + gap + a + short + a + b
                self.check(capture, unit(sync, mapping, 0, len(orphan)),
                           unit(sync, mapping, 1, len(gap)), unit(sync, mapping, 2, len(short)),
                           unit(predicted, mapping, 2))

    def test_false_period_at_eof(self):
        sync, predicted = pair()
        # The false Pa straddles a 32 KiB file read. Its declared 65536-byte
        # period never completes, but two valid AUs remain at EOF.
        decoy = reference([LARGE_AU], 65536, 1, 4, False)[0][:43]
        prefix = bytes(32765) + decoy + b'x'
        wire = reference([sync, predicted], 4096, 4, 2, True)[0]
        tail = wire[:4099]
        self.receive(prefix + tail, reject=True)
        self.check(prefix + wire + tail, unit(sync, 'fefe', 0, len(prefix)), unit(predicted, 'fefe'),
                   tail=dict(type='trailing_discard', discarded_bytes=len(tail)))

    def test_error_flag_excludes_the_payload(self):
        # A complete short sequence fits inside either half of this long
        # frame. An explicit IEC error flag invalidates all of its Pd bytes.
        long = track(self.root / 'objects-192000-long.dtsuhd').samples[0]
        sync, predicted = pair()
        inner = reference([sync], 2048, 8, 4, True)[0]
        for fefe in (False, True):
            outer = reference([long], 32768, 2, 2, fefe)[0]
            mapping = 'fefe' if fefe else 'raw'
            orphan, recovered = (reference([au], 4096, 4, 2, fefe)[0] for au in (predicted, sync))
            for at in (0, 32768):
                with self.subTest(fefe=fefe, at=at):
                    damaged = bytearray(outer)
                    damaged[at + 4] |= 0x80
                    damaged[at + 128:at + 128 + len(inner)] = inner
                    self.receive(outer + damaged, strict=True, reject=True)
                    lost = damaged + orphan
                    self.check(outer + lost + recovered + orphan, unit(long, mapping, frames=16384, bursts=2),
                               unit(sync, mapping, 1, len(lost)), unit(predicted, mapping, 1))

    def test_error_flag_word_boundary(self):
        # At odd Pd the last byte occupies the high byte of the LE word.
        # Rescan immediately after that word, even before a full period.
        sync = pair()[0]
        audio = uneven(sync, False)
        damaged = pack('<4H', 0xf872, 0x4e1f, 0x0d91, 17) + bytes(17)
        self.check(damaged + audio + audio, unit(sync, 'raw', skipped=len(damaged + audio)))
        self.check(damaged + b'x' + audio, unit(sync, 'raw', skipped=len(damaged) + 1))
        # An out-of-period Pd cannot establish an exclusion range.
        bad_length = pack('<4H', 0xf872, 0x4e1f, 0x0d91, 65535)
        self.check(bad_length + audio, unit(sync, 'raw', skipped=len(bad_length)))

    def test_error_flag_drops_lbr_history(self):
        init = wrap(tonal(2), groups=2, component_bytes=12000)
        tail = wrap(tonal(2), groups=2, init=1, static=False)
        wire = self.hd_carrier(init, tail)
        inner = self.hd_carrier(standalone(self.root / 'xll-stereo.dts', 2).samples[0])
        lost = bytearray(wire)
        lost[4] |= 0x80
        lost[128:128 + len(inner)] = inner
        # Both the shorter XLL burst in the flagged LBR packet and the
        # following, unflagged continuation lack a usable start here.
        self.check(wire + lost + wire, unit(init, 'hd', frames=16384), unit(tail, 'hd', frames=16384),
                   unit(init, 'hd', 1, len(lost), frames=16384), unit(tail, 'hd', 1, frames=16384))

    def test_capture_starts_in_associated_service(self):
        # An associated payload is opaque even when it contains all
        # the bytes of a shorter stream-zero sequence.
        payload = wrap(tonal(2), groups=2, component_bytes=12000)
        foreign = bytearray(self.hd_carrier(payload))
        foreign[5] |= 0xe0
        au = standalone(self.root / 'xll-stereo.dts', 2).samples[0]
        nested = self.hd_carrier(au)
        foreign[128:128 + len(nested)] = nested
        sync = pair()[0]
        self.receive(foreign, reject=True)
        self.check(foreign + uneven(sync, False), unit(sync, 'raw', skipped=len(foreign)))
        # A plausible Pd alone cannot hide the inner Pa when the HD
        # marker, AU size or alignment padding contradicts the envelope.
        for at in (9, 12, 16, 18, 20 + len(payload)):
            with self.subTest(at=at):
                bad = bytearray(foreign)
                bad[at] ^= 0x40
                self.check(bad, unit(au, 'hd', skipped=128, frames=2048),
                           tail=dict(type='trailing_discard', discarded_bytes=len(bad) - 128 - len(nested)))
                bad[4] |= 0x80
                self.receive(bad, reject=True)

    def test_associated_continuation_word_boundary(self):
        # Fragment 1 of 2 starts with 01. Without its first fragment
        # this can be raw data, and even a complete inner Pa stays hidden.
        sync = pair()[0]
        audio = uneven(sync, False)
        prefix = pack('<5H', 0xf872, 0x4e1f, 0x2c11, 9 + len(audio), 0x2601) + bytes(6)
        self.receive(prefix + audio + b'\0Z', reject=True)
        # Odd Pd puts the last byte in the high half of the final word.
        # A nonzero low half invalidates this candidate, unless flagged.
        self.check(prefix + audio + b'XZ', unit(sync, 'raw', skipped=16),
                   tail=dict(type='trailing_discard', discarded_bytes=2))
        bad = bytearray(prefix + audio + b'XZ')
        bad[4] |= 0x80
        self.receive(bad, reject=True)

    def pipe_relock(self, sync, initial, lost, *, initial_au=None, follow=None):
        if initial_au is None:
            initial_au = sync
        recovered = reference([sync], 2048, 8, 4, True)[0]
        continuation = reference([follow], 8192, 2, 8, True)[0] if follow else b''
        offset = len(initial + lost)
        clock = self.root / 'live.clock'
        clock.write_text(f'71 192000 2 {(offset + len(recovered + continuation)) // 4}\n', encoding='ascii')
        for options in (('--resync',), ('--clock', clock)):
            with self.subTest(mode=options[0]):
                dst = self.root / 'live.dts'
                cmd = [args.streams, 'unpack', 'dts-iv', '-', dst, *options]
                with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
                    for i, data in enumerate((initial, lost + recovered)):
                        proc.stdin.write(data)
                        proc.stdin.flush()
                        self.assertTrue(select.select([proc.stdout], [], [], 5)[0], 'AU blocked on further input')
                        row = json.loads(proc.stdout.readline())
                        self.assertEqual((row['segment_index'], row['first_carrier_frame']), (i, 0))
                        self.assertEqual(dst.read_bytes(), initial_au + sync * i)
                    self.assertEqual((row['byte_offset'], row['discarded_bytes']), (offset, len(lost)))
                    self.assertEqual((row['mapping'], row['bursts_per_au'], row['nominal_delay_frames']),
                                     ('fefe', 8, 5120))
                    if options[0] == '--clock':
                        self.assertEqual(row['capture_first_carrier_frame'], 71 + offset // 4)
                        self.assertEqual(row['missing_carrier_frames'], 0)
                    if follow:
                        proc.stdin.write(continuation)
                        proc.stdin.flush()
                        self.assertTrue(select.select([proc.stdout], [], [], 5)[0], 'prediction blocked')
                        row = json.loads(proc.stdout.readline())
                        self.assertEqual((row['segment_index'], row['first_carrier_frame']), (1, 4096))
                        self.assertEqual((row['bursts_per_au'], row['delay_factor']), (2, 8))
                        self.assertEqual((row['byte_offset'], row['discarded_bytes']), (offset + len(recovered), 0))
                        if options[0] == '--clock':
                            self.assertEqual(row['capture_first_carrier_frame'], 71 + offset // 4 + 4096)
                        self.assertEqual(dst.read_bytes(), initial_au + sync + follow)
                    self.assertEqual(proc.communicate(timeout=5)[0], b'')
                    self.assertEqual(proc.returncode, 0)
                dst.unlink()

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_associated_hd_wrapper(self):
        sync, predicted = pair()
        # Pd is aligned and within the 65536-byte period. A zero marker
        # or a length of four bytes rules out the entire claimed payload.
        header = pack('<4H', 0xf872, 0x4e1f, 0x2511, 65512)
        for body in (bytes(12), pack('<6H', 0x100, 0, 0, 0, 0xfefe, 4)):
            self.pipe_relock(sync, uneven(sync, False), header + body, follow=predicted)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_before_eof(self):
        sync, prediction = pair()
        a, b = (uneven(au, False) for au in (sync, prediction))
        # The second burst changes period mid-AU. Even a cold retry must
        # reject its nonzero index. The next prediction has lost its sync.
        bad = b[4096:4100] + pack('<HH', 0x0d11, 65520) + b[4104:4108]
        self.pipe_relock(sync, a, b[:4096] + bad + b)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_exss_length(self):
        # The ExSS header declares a 4096-byte frame. The wrapper and Pd
        # claim enough room to hide the next complete multi-burst sequence.
        init = wrap(tonal(2), groups=2)
        inherited = wrap(tonal(2), groups=2, init=0, static=False)
        wire = self.hd_carrier(init, inherited)
        initial = wire[:65536]
        for offset in (0, len(initial)):
            with self.subTest(static=offset == 0):
                prefix = bytearray(wire[offset:offset + 64])
                prefix[6:8] = pack('<H', 30024)
                prefix[18:20] = pack('<H', 30000)
                self.pipe_relock(pair()[0], initial, pause(22) + pause(0) + prefix, initial_au=init)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_lbr_interval(self):
        # The second physical asset starts well before the end of the
        # 65536-byte period. Its 16-byte LBR initialization alone can
        # contradict the protected 4096-tick ExSS clock.
        first = wrap(tonal(2), groups=2, component_bytes=256)
        long = wrap(tonal(2), groups=2, component_bytes=16384)
        multi = lbr_programmes((long, first, long), masks=(1, 2, 4), order=(1, 0, 2))
        inherited = wrap(tonal(2), groups=2, component_bytes=16384, static=False)
        sync, prediction = pair()
        for packet, start in ((multi, 92 + 256), (inherited, 36)):
            with self.subTest(offset=start):
                original = self.hd_carrier(first, packet)
                initial, tail = original[:65536], original[65536:]
                self.assertEqual(self.receive(original, strict=True)[0], first + packet)
                damaged = bytearray(tail[:20 + start + 16])
                damaged[20 + ((start + 10) ^ 1)] ^= 0x10  # 4096 -> 6144 LBR samples.
                self.pipe_relock(sync, initial, pause(22) + damaged, initial_au=first, follow=prediction)

        # A cold receiver can reject a sync-only component even when
        # the wrapper and all component sizes are internally consistent.
        second = lbr_programmes((wrap(tonal(2), groups=2, init=1, component_bytes=16384),
                                 long, long), masks=(1, 2, 4), order=(0, 1, 2))
        original = self.hd_carrier(multi, second)
        self.assertEqual(self.receive(original, strict=True)[0], multi + second)
        self.pipe_relock(sync, original[:65536], pause(0, stop=True) + original[65536:65536 + 128],
                         initial_au=multi, follow=prediction)

        # The AU fits in 32768 bytes, but neither carrier can fit its
        # 4096 ticks in that period. Only the ExSS directory is available.
        period = self.hd_carrier(long)
        prefix = bytearray(period[:20 + 36])
        prefix[5] = 4
        self.pipe_relock(sync, period, prefix, initial_au=long, follow=prediction)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_associated_alignment(self):
        # The 18-byte FTOC straddles two 65536-byte periods. The second
        # fragment alone could hide both following AUs in its payload.
        long, = track(self.root / 'objects-192000-long.dtsuhd').samples
        sync, prediction = pair()
        auxiliary = reference([sync], 65536, 1, 1, True)[0]
        for fefe in (False, True):
            main = uneven(long, fefe, (9, len(long) - 2, len(long) - 1), period=65536)
            valid = interleave(main, (1, 128, 65536, auxiliary))
            self.assertEqual(self.receive(valid, strict=True)[0], long)
            shifted = interleave(main, (1, 132, 65536, auxiliary))
            self.pipe_relock(sync, uneven(sync, fefe), shifted[:65536 + 256], follow=prediction)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_after_split_ftoc(self):
        sync = pair()[0]
        # Six FTOC bytes in the first fragment. The second has a valid
        # wrapper, a bad CRC and room to hide the next complete sequence.
        tail = bytearray(sync[6:])
        tail[4] ^= 1
        for fefe in (False, True):
            with self.subTest(fefe=fefe):
                first = reference([sync[:12]], 32768, 2, 2, fefe)[0][:32768]
                large = bytes(24000) + tail.ljust(24000, b'\0')
                second = reference([large], 32768, 2, 2, fefe)[0][32768:32768 + 48]
                self.pipe_relock(sync, uneven(sync, fefe), first + second)

    def check_protected_prefix(self, samples, damage):
        sync = pair()[0]
        embedded = reference([sync], 2048, 8, 4, True)[0]
        for fefe in (False, True):
            with self.subTest(fefe=fefe):
                # A complete second sequence fits inside the first
                # fragment. A valid header keeps it opaque.
                outer = bytearray(samples[-1])
                start = 128 - (20 if fefe else 9)
                outer[start:start + len(embedded):2] = embedded[1::2]
                outer[start + 1:start + len(embedded):2] = embedded[::2]
                units = [*samples[:-1], bytes(outer)]
                valid = reference(units, 32768, 2, 4, fefe)[0]
                nested = len(valid) - 65536 + 128
                self.assertTrue(valid[nested:nested + len(embedded)] == embedded)
                self.check(valid, *(unit(au, 'fefe' if fefe else 'raw', frames=16384, bursts=2, factor=4)
                                    for au in units))
                for at in damage:
                    outer[at] ^= 1
                    broken = reference([outer], 32768, 2, 4, fefe)[0]
                    outer[at] ^= 1
                    self.pipe_relock(sync, valid[:65536], broken[:128], initial_au=units[0])

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_metadata_crc(self):
        large = track(self.root / 'objects-192000-long.dtsuhd').samples[0]
        self.assertEqual(crc_hqx(large[:18], 0xffff), 0)
        self.assertEqual(crc_hqx(large[18:44], 0xffff), 0)
        self.check_protected_prefix([large], [43])

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_xll_common_header(self):
        # FTOC and metadata CRCs remain intact. Damage the XLL sync
        # or header CRC, including one split across two physical AUs.
        direct, = track(self.root / 'objects-192000-long.dtsuhd').samples
        whole, = track(self.root / 'objects-192000-long-pbr.dtsuhd').samples
        lead, rest = track(self.root / 'objects-192000-long-lead.dtsuhd').samples
        self.assertEqual(direct[44:60], whole[52:68])
        self.assertEqual(whole[52:68], lead[-8:] + rest[20:28])
        self.assertEqual(crc_hqx(whole[56:68], 0xffff), 0)
        self.check_protected_prefix([direct], [44, 59])
        self.check_protected_prefix([whole], [52, 67])
        self.check_protected_prefix([lead, rest], [27])

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_xll_set_clock(self):
        sync, prediction = pair()
        direct, = track(self.root / 'objects-192000-long.dtsuhd').samples
        whole, = track(self.root / 'objects-192000-long-pbr.dtsuhd').samples
        lead, rest = track(self.root / 'objects-192000-long-lead.dtsuhd').samples
        # All three variants contain the same 192 kHz waveform. Change
        # only the protected set clock to 176.4 kHz. The next eight-burst
        # AU fits entirely in the abandoned 65536-byte period.
        for fefe in (False, True):
            for first, candidate, offset in ((direct, direct, 60), (whole, whole, 68), (lead, rest, 28)):
                with self.subTest(fefe=fefe, offset=offset):
                    prefix = reference([first], 32768, 2, 2, fefe)[0]
                    broken = change_set_rate(candidate, offset, 8)
                    wire = reference([broken], 65536, 1, 2, fefe)[0]
                    self.pipe_relock(sync, prefix, wire[:112], initial_au=first, follow=prediction)

    def test_direct_xll_split_header(self):
        # The second AU inherits both chunk IDs. Split the sync word and
        # the protected header CRC across three IEC periods of that AU.
        sync, prediction = track(self.root / 'objects-pbr-reference.dtsuhd').samples[:2]
        start = prediction.index(bytes.fromhex('41a29547'))
        cuts = (start + 3, start + 15, 1024)
        corrupted = bytearray(prediction)
        corrupted[start + 15] ^= 1
        for mapping in ('raw', 'fefe'):
            with self.subTest(mapping=mapping):
                good, update, broken = (uneven(au, mapping == 'fefe', cuts, period=2048)
                                        for au in (sync, prediction, corrupted))
                self.assertEqual(self.receive(good + update, strict=True)[0], sync + prediction)
                self.receive(good + broken, strict=True, reject=True)
                # Discard the entire bad sequence and its orphaned prediction.
                self.check(good + broken + update + good + update, unit(sync, mapping, frames=2048),
                           unit(sync, mapping, 1, len(broken + update), frames=2048),
                           unit(prediction, mapping, 1, frames=2048))

    def test_set_header_across_bursts(self):
        sync, prediction = track(self.root / 'objects-pbr-reference.dtsuhd').samples[:2]
        start = prediction.index(bytes.fromhex('41a29547')) + 16
        # Split inside the 10-bit length and the CRC. The valid control
        # has identical FTOC, common header and segment count.
        cuts = (start + 1, start + 7, 1024)
        bad_crc = bytearray(prediction)
        bad_crc[start + 7] ^= 1
        for fefe in (False, True):
            good, update, wrong, corrupt = (uneven(au, fefe, cuts, period=2048)
                                            for au in (sync, prediction, change_set_rate(prediction, start, 6), bad_crc))
            self.assertEqual(self.receive(good + update, strict=True)[0], sync + prediction)
            for invalid in (wrong, corrupt):
                self.receive(good + invalid, strict=True, reject=True)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_missing_prefetch(self):
        sync, prediction = pair()
        steady, = track(self.root / 'objects-192000-long-pbr.dtsuhd').samples
        lead, tail = track(self.root / 'objects-192000-long-lead.dtsuhd').samples
        # The protected XLL frame length exceeds the logical audio by
        # four bytes. This fixture uses a 16-bit field at bit 49.
        longer = bytearray(steady)
        field = int.from_bytes(steady[58:61], 'big') + (4 << 7)
        longer[58:61] = field.to_bytes(3, 'big')
        longer[66:68] = pack('>H', crc_hqx(longer[56:66], 0xffff))
        for fefe in (False, True):
            with self.subTest(fefe=fefe):
                # The same tail is exactly on time after eight prefetched
                # bytes. A full preceding frame leaves no such credit.
                complete = reference([lead, tail], 32768, 2, 2, fefe)[0]
                self.assertEqual(self.receive(complete, strict=True)[0], lead + tail)
                initial = reference([steady], 32768, 2, 2, fefe)[0]
                self.pipe_relock(sync, initial, complete[len(initial):len(initial) + 64],
                                 initial_au=steady, follow=prediction)
                bad = reference([longer], 32768, 2, 2, fefe)[0]
                self.pipe_relock(sync, initial, bad[:96], initial_au=steady, follow=prediction)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_pbr_clock(self):
        sync, prediction = pair()
        lead, tail = track(self.root / 'objects-192000-long-lead.dtsuhd').samples
        # Eight bytes of the XLL header precede the pause. Change the
        # segment count from 16 to 32 while preserving all byte lengths.
        bad = change_xll_segments(lead, tail, 20)
        gap = pause(73) + pause(0)
        for fefe in (False, True):
            with self.subTest(fefe=fefe):
                initial = reference([lead], 32768, 2, 2, fefe)[0]
                good, broken = (reference([au], 65536, 1, 4, fefe)[0] for au in (tail, bad))
                self.assertEqual(self.receive(initial + gap + good, strict=True)[0], lead + tail)
                self.receive(initial + gap + broken, strict=True, reject=True)
                self.pipe_relock(sync, initial, gap + broken[:96], initial_au=lead, follow=prediction)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_impossible_extent(self):
        # The controls, wrapper and FTOC have valid syntax and checksums.
        # The current fragment alone exceeds the full AU, or the final
        # fragment is too small to contain the declared audio chunk.
        sync, prediction = pair()
        first = track(self.root / 'objects-192000-pbr.dtsuhd').samples[0]
        for fefe in (False, True):
            for name, au, count in (('sync', sync, 2), ('prediction', prediction, 1),
                                    ('short', LARGE_AU, 1), ('prefetch', first, 1)):
                with self.subTest(fefe=fefe, case=name):
                    data = au[:24000 * count].ljust(24000 * count, b'\0')
                    bad = reference([data], 32768, count, 2, fefe)[0][:48]
                    self.pipe_relock(sync, uneven(sync, fefe), pause(93) + pause(0) + bad)

    @unittest.skipUnless(os.name == 'posix', 'pipe polling requires POSIX')
    def test_pipe_relock_on_incompatible_period(self):
        # Pd and FTOC lengths agree. Two 65536-byte periods would need
        # 16 lanes for ACE or four for a 4096-tick general mix. A single
        # such period fits eight lanes, but an ACE prediction cannot
        # reinitialize the two-lane stream after a carrier change.
        sync = pair()[0]
        general = track(self.root / 'objects-192000-long.dtsuhd').samples[0]
        prediction = bytes.fromhex('71c442e8 1fe03000') + bytes(60000)
        for fefe in (False, True):
            for name, au, count in (('ace', LARGE_AU, 2), ('general', general, 2), ('switch', prediction, 1)):
                with self.subTest(fefe=fefe, case=name):
                    lost = reference([au], 65536, count, 2, fefe)[0][:48]
                    self.pipe_relock(sync, uneven(sync, fefe), pause(22) + pause(0) + lost)

    def test_new_duration_at_sync(self):
        # Same eight-lane carrier and MBControl throughout. Each sync
        # sets its own duration. The prediction inherits 512 ticks on
        # either side of the 4096-tick frame.
        short, update = track(self.root / 'objects-192000.dtsuhd').samples
        long = track(self.root / 'objects-192000-long.dtsuhd').samples[0]
        small = reference([short, update], 8192, 4, 2, True)[0]
        large = reference([long], 65536, 4, 2, True)[0]
        pair_units = [unit(au, 'fefe', lanes=8, frames=2048) for au in (short, update)]
        self.check(small + pause(22, 8) + large + small, *pair_units,
                   unit(long, 'fefe', lanes=8, frames=16384, pauses=3, hint=22), *pair_units)

    def test_pause_and_clean_switches(self):
        sync, predicted = pair()
        other = pair(rate=44100)[0]
        gap = pause(117) + pause(0)
        wide = reference([other], 16384, 4, 2, True)[0]
        packed = pause(75) + bytes(8) + pause(0)
        wire = (uneven(sync, False) + gap + uneven(predicted, False) + pause(89) + uneven(sync, True) +
                pause(90) + uneven(other, True) + gap + wide + packed + uneven(other, True) + pause(11))
        self.check(wire, unit(sync, 'raw'), unit(predicted, 'raw', pauses=6, hint=117),
                   unit(sync, 'fefe', 1, pauses=3, hint=89),
                   unit(other, 'fefe', 2, clock=44100, pauses=3, hint=90),
                   unit(other, 'fefe', 3, clock=44100, lanes=8, pauses=6, hint=117),
                   unit(other, 'fefe', 4, clock=44100, pauses=2, hint=75),
                   tail=dict(type='trailing_pause', pause_carrier_frames=3, first_gap_samples=11))

    def test_pause_followed_by_loss(self):
        sync = pair()[0]
        a = uneven(sync, False)
        gap = pause(220) + pause(0) + b'lost'
        self.check(a + gap + a + gap, unit(sync, 'raw'), unit(sync, 'raw', 1, len(gap)),
                   tail=dict(type='trailing_discard', discarded_bytes=len(gap)))

    def test_stop_and_restart(self):
        sync, prediction = pair()
        a, b = (uneven(au, False) for au in (sync, prediction))
        stop = pause(0, stop=True)
        gap = pause(81) + stop
        # Strict input is one stream. STOP cleanly closes the last AU.
        data, (_, tail) = self.receive(a + gap, strict=True)
        self.assertEqual(data, sync)
        self.assertEqual(tail, dict(type='trailing_pause', pause_carrier_frames=6, first_gap_samples=81))
        self.receive(a + gap + a, strict=True, reject=True)
        self.receive(a[:4096] + stop + a[4096:], strict=True, reject=True)
        self.receive(a + stop[:-1], strict=True, reject=True)
        self.receive(a + stop[:5] + b'\x02' + stop[6:], strict=True, reject=True)
        # An orphan after STOP has no prediction history. It and the
        # undelivered pause train count towards the next discarded prefix.
        self.check(a + gap + b + a, unit(sync, 'raw'), unit(sync, 'raw', 1, len(gap + b)))

        # Count both pauses on the old stereo clock. The eight-lane
        # clock starts at the next audio Pa.
        wide = reference([sync, prediction], 8192, 8, 4, True)[0]
        self.check(a + gap + wide, unit(sync, 'raw'),
                   unit(sync, 'fefe', 1, lanes=8, bursts=8, factor=4, pauses=6, hint=81),
                   unit(prediction, 'fefe', 1, lanes=8, bursts=8, factor=4))

    def hd_carrier(self, *samples, lanes=2):
        src, dst = self.root / 'input.dts', self.root / 'source.iec'
        src.write_bytes(b''.join(samples))
        mode = 'dts-hd-2ch' if lanes == 2 else 'dts-hd'
        subprocess.run([args.streams, 'pack', mode, src, dst], check=True, stdout=subprocess.DEVNULL)
        data = dst.read_bytes()
        dst.unlink()
        return data

    def test_xll_continuation(self):
        # Restate the ExSS clock on the tail of a split XLL frame. A
        # stand-alone directory still cannot recover its missing header.
        first, tail, _ = standalone(self.root / 'xll-delay.dts', 6).samples
        continuation = asset(b'', kind=17, channels=6, extra=split(tail)[1], offset=None)
        part = multiplex([continuation], order=(0,), masks=(1,), links=(None,))
        fresh = standalone(self.root / 'xll-stereo.dts', 2).samples[0]
        wire = self.hd_carrier(first, part, fresh, lanes=8)
        period = 32768
        self.check(wire, *(unit(x, 'hd', lanes=8, frames=2048) for x in (first, part, fresh)))
        self.assertEqual(self.receive(wire, strict=True)[0], first + part + fresh)
        self.receive(wire[period:], strict=True, reject=True)
        self.check(wire[period:], unit(fresh, 'hd', skipped=period, lanes=8, frames=2048))

    def test_lost_xll_header(self):
        fresh = standalone(self.root / 'xll-stereo.dts', 2).samples[0]
        missing = asset(b'', kind=17, channels=2, extra=split(fresh)[1][8:], offset=None)
        part = multiplex([missing], order=(0,), masks=(1,), links=(None,))
        wire = self.hd_carrier(fresh, part, fresh)
        self.check(wire, unit(fresh, 'hd', frames=2048), unit(fresh, 'hd', 1, 8192, frames=2048))
        # Without a delay, a short header cannot provide this AU's frame.
        short = (self.root / 'xll-short.dts').read_bytes()
        wire = self.hd_carrier(short)
        self.receive(wire, strict=True, reject=True)
        self.receive(wire, reject=True)
        self.check(self.hd_carrier(short, fresh), unit(fresh, 'hd', skipped=8192, frames=2048))
        first = standalone(self.root / 'xll-delay.dts', 6).samples[0]
        waiting = self.hd_carrier(first)
        for suffix in (b'', pause(93), b'x', waiting[:100]):
            self.receive(waiting + suffix, reject=True)
            self.receive(waiting + suffix, strict=True, reject=True)

    def test_split_xll_needs_independent_pcm(self):
        # The residual mask is in the channel-set header. A split before
        # that header must not hide a dependency on a missing Core.
        for residual in (False, True):
            name = "xll-residual.dts" if residual else "xll-stereo.dts"
            payload = split(standalone(self.root / name, 2).samples[0])[1]
            packets = [multiplex([part], order=(0,), masks=(1,), links=(None,)) for part in
                       (asset(b'', kind=17, extra=payload[:8], delay=1),
                        asset(b'', kind=17, extra=payload[8:], offset=None))]
            wire = self.hd_carrier(*packets, lanes=8)
            for strict in (False, True):
                with self.subTest(residual=residual, strict=strict):
                    result = self.receive(wire, strict=strict, reject=residual)
                    if not residual:
                        self.assertEqual(result[0], b''.join(packets))

    def test_prefetched_xll_dependency(self):
        # A complete first frame hides the next frame's channel-set
        # header from the per-packet inspector. At the next AU the decoder
        # must validate the due frame, not the new leading header.
        independent = split(standalone(self.root / 'xll-stereo.dts', 2).samples[0])[1]
        residual = split((self.root / 'xll-residual.dts').read_bytes())[1]
        for next_frame in (independent, residual):
            packets = [multiplex([asset(b'', kind=17, extra=data)], order=(0,), masks=(1,), links=(None,))
                       for data in (independent + next_frame, independent)]
            wire = self.hd_carrier(*packets, lanes=8)
            result = self.receive(wire, strict=True, reject=next_frame == residual)
            if next_frame == independent:
                self.assertEqual(result[0], b''.join(packets))

    def test_independent_asset_cannot_borrow_other_programmes_core(self):
        base = split((self.root / 'core.dts').read_bytes())[0]
        residual = split((self.root / 'xll-residual.dts').read_bytes())[1]
        linked = asset(b'', kind=14, extra=residual)
        independent = split((self.root / 'xll-stereo.dts').read_bytes())[1]

        def packet(part, order):
            return base + multiplex([linked, part], order=order, masks=(1, 2), links=(0, None))

        source, dest = self.root / 'unbound.dts', self.root / 'unbound.iec'
        source.write_bytes(packet(asset(b'', kind=17, extra=residual), (0, 1)))
        result = subprocess.run([args.streams, 'pack', 'dts-hd', source, dest], capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertFalse(dest.exists())

        for payload, reject in ((independent, False), (residual, True)):
            start = packet(asset(b'', kind=17, extra=payload[:8], delay=1), (0, 1))
            end = packet(asset(b'', kind=17, extra=payload[8:], offset=None), (1, 0))
            wire = self.hd_carrier(start, end, lanes=8)
            for strict in (True, False):
                with self.subTest(residual=reject, strict=strict):
                    result = self.receive(wire, strict=strict, reject=reject)
                    if not reject:
                        self.assertEqual(result[0], start + end)

    def test_xll_reordered_prefetch(self):
        # Two independent presentations. Asset 0 is already playable
        # when asset 1 starts its first frame. Its tail moves to slot 0.
        data = split(standalone(self.root / 'xll-stereo.dts', 2).samples[0])[1]
        ready = asset(b'', kind=17, extra=data)
        lead = asset(b'', kind=17, extra=data[:8], delay=1)
        tail = asset(b'', kind=17, extra=data[8:], offset=None)
        a = multiplex((ready, lead), order=(0, 1), masks=(1, 2), links=(None, None))
        b = multiplex((ready, tail), order=(1, 0), masks=(1, 2), links=(None, None))
        wire = self.hd_carrier(a, b, lanes=8)
        for strict in (False, True):
            self.receive(wire[:32768], strict=strict, reject=True)
            self.assertEqual(self.receive(wire, strict=strict)[0], a + b)

    def test_xll_pause_during_prefetch(self):
        # A pause advances the carrier but supplies no XLL bytes. The
        # replacement stream splits its first header across three AUs.
        period = 32768
        gap = pause(93, 8) + pause(0, 8)
        for name, channels, cut in (('delay', 6, 1), ('switch', 8, 5)):
            with self.subTest(name=name):
                source = standalone(self.root / f'xll-{name}.dts', channels)
                wire = self.hd_carrier(*source.samples, lanes=8)
                prefix = wire[:cut * period] + gap
                result, rows = self.receive(prefix + wire[cut * period:], strict=True)
                self.assertEqual(result, b''.join(source.samples))
                _, pcm = decode(args.streams, result, 'dts-xll')
                self.assertTrue(pcm == xll_master('xll-' + name, source), 'wrong XLL ramp or transition')
                self.assertEqual([r['first_carrier_frame'] for r in rows],
                                 [i * 2048 + 6 * (i >= cut) for i in range(len(source.samples))])
                self.assertEqual((rows[cut]['pause_carrier_frames'], rows[cut]['first_gap_samples']), (6, 93))

    def test_cold_hra_layout(self):
        full = hd(self.root / 'hra.dts').samples[0]
        core, _ = split(full)
        inherited = core + omit_static(full[len(core):])
        wire = self.hd_carrier(full, inherited, full)
        self.check(wire, *(unit(x, 'hd', frames=2048) for x in (full, inherited, full)))
        self.check(wire[8192:], unit(full, 'hd', skipped=8192, frames=2048))

    def test_incomplete_pbr(self):
        # A discarded suffix cannot turn an interrupted initial XLL wait
        # into a successful final drain.
        first = track(self.root / 'objects-192000-pbr.dtsuhd').samples[0]
        wire = reference([first], 8192, 4, 2, True)[0]
        for suffix in (b'', b'x', b'garbage after the last period'):
            self.receive(wire + suffix, reject=True)

    def test_hd_initialization(self):
        # A complete ExSS declaration with an LBR sync-only header needs
        # the previous LBR initialization, just like the fully inherited AU.
        init, sync, inherited = (wrap(tonal(2), groups=2, init=i, static=i != 0) for i in (2, 1, 0))
        wire = self.hd_carrier(init, sync, inherited)
        ma = hd(self.root / 'ma-88200.dts').samples[0]
        following = wire[:65536] + self.hd_carrier(ma)
        for interruption in (b'x', pause(0, stop=True)):
            gap = interruption + wire[65536:]
            self.receive(gap, reject=True)
            self.check(wire + gap + following, unit(init, 'hd', frames=16384), unit(sync, 'hd', frames=16384),
                       unit(inherited, 'hd', frames=16384), unit(init, 'hd', 1, len(gap), frames=16384),
                       unit(ma, 'hd', 2, clock=44100, frames=2048))

    def test_lbr_independent_programme_changes(self):
        mono = wrap(tonal(1), groups=1)
        stereo = wrap(tonal(2), groups=2)
        continued = wrap(tonal(2), groups=2, init=1)
        # Joining programme 1 leaves programme 0 intact. A routing change
        # only provides a common restart when both assets carry fresh setup.
        pair = (mono, stereo)
        units = (mono, lbr_programmes(pair, masks=(1, 2)),
                 lbr_programmes((mono, continued), masks=(2, 1)),
                 lbr_programmes(pair, masks=(2, 1)), lbr_programmes(pair, masks=(1, 2)), stereo)
        wire = self.hd_carrier(*units)
        self.assertEqual(self.receive(wire, strict=True)[0], b''.join(units))
        self.check(wire, *(unit(au, 'hd', segment, frames=16384)
                           for au, segment in zip(units, (0, 0, 0, 1, 2, 3))))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
