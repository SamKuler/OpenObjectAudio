# SPDX-License-Identifier: Apache-2.0
"""End-to-end carrier clock and offline WASAPI format tests. No device calls."""
from binascii import crc_hqx
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from uuid import UUID

from dts_ace import frame, spectral
from dts_ace_mp4 import pair, track as ace_track
from dts_exss_chain import substream
from dts_express import tonal, wrap
from dts_express_container import express
from dts_express_presentations import multiplex as lbr_programmes
from dts_hd_mp4_cli import hd as core_track
from dts_mp4_fixture import Track, mp4, pcm_track, track
from fixtures.dts_embedded import (asset, bits, core_parts, embedded, joined_core, multiplex, omit_static,
                                   packet, split, split_core)
from fixtures.dts_mix import Direct, Matrix, mix_au
from transport_resync import change_set_rate
from transport_unpack import interleave, reference
from truehd_containers import access_units, interleave_ac3, matroska as truehd_mkv
from truehd_eight import surround
from truehd_probe import SMPTE_TIMESTAMP, stereo
from truehd_render_clock import stream


HERE = Path(__file__).parent
SYNC = bytes.fromhex('02b09261')  # Embedded Core sync, TS 102 114 §7.5.3.4.


def lower(core, *, channels=2, pad=False):
    """ExSS 0 with one Core asset. Programme 1 of the upper directory selects it."""
    data = mix_au((core,), (None,), channels=[channels], masks=(1,), links=(0,))
    return data + bytes(-len(data) % 4 if pad else 0)


def upper(parts, programmes, links, **kwargs):
    """ExSS 1. Every substream numbers its assets from 0, links use 8 * substream + asset."""
    return substream(parts, (Direct(61),) * len(parts), *programmes, links=links, **kwargs)


def chain(low, high, links=(0, 0, 8), **kwargs):
    # Programme 0 mixes both voices. 1 and 2 each select one substream.
    return lower(low) + upper((high,), ((1, 1), (1, 0), (0, 1)), links, **kwargs)


class Delivery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        subprocess.run([fixture, cls.root], check=True)

    def run_tool(self, *args, reject=False):
        result = subprocess.run(args, capture_output=True, timeout=20)
        if reject:
            self.assertIn(result.returncode, (1, 2), result.stderr)
            self.assertFalse(result.stdout)
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def carrier(self, name, data, *opts, physical_aus=None):
        source = self.root / 'raw.bin'
        source.write_bytes(data)
        direct = self.root / 'direct.iec'
        chunked = self.root / 'chunked.iec'
        direct.unlink(missing_ok=True)
        info = self.run_tool(streams, 'pack', name, source, direct, *opts)
        reference = direct.read_bytes()
        for frames in (1, 257, 8191):
            result = self.run_tool(streams, 'pack', name, source, chunked, *opts, '--chunk-frames', str(frames))
            self.assertEqual(chunked.read_bytes(), reference)
            chunked.unlink()
            self.assertEqual(result.pop('chunk_frames'), frames)
            count = result.pop('carrier_frames')
            self.assertEqual(count * info['carrier_channels'] * 2, len(reference))
            self.assertGreaterEqual(result.pop('output_reads') * frames, count)
            self.assertEqual(result, info)
        report = self.run_tool(hdmi, '--inspect', direct)
        self.assertEqual(report['passthrough'], 'untested')
        self.assertNotIn('devices', report)
        self.assertNotIn('endpoints', report)
        actual = report['input']
        self.assertEqual(actual.get('uhd_payload'), info.get('uhd_payload'))
        self.assertEqual(actual['periods'], info['bursts'])
        self.assertEqual(actual['carrier_frames'], count)
        # Extracting compatible Core may consume several ExSS AUs per period.
        self.assertEqual(info['access_units'], actual['access_units'] if physical_aus is None else physical_aus)
        for key in ('format', 'bytes', 'carrier_rate_hz', 'carrier_channels'):
            self.assertEqual(actual[key], info[key])
        return direct, actual

    def descriptor(self, path, subtype, rate, lanes, content_rate, mask, channels, avg=0, *options):
        extra = () if avg is None else (str(avg),)
        report = self.run_tool(hdmi, '--wasapi-format', path, str(content_rate), hex(mask), *extra, *options)
        self.assertEqual(report['passthrough'], 'untested')
        self.assertNotIn('endpoints', report)
        raw = bytes.fromhex(report['requested']['wave_format_hex'])
        guid = UUID(subtype + '-0010-8000-00aa00389b71')
        # The encoded programme and the carrier intentionally differ.
        expected = (0xfffe, lanes, rate, rate * lanes * 2, lanes * 2, 16, 34, 16, mask,
                    guid.bytes_le, content_rate, channels, avg or 0)
        self.assertEqual(struct.unpack('<HHIIHHHHI16sIII', raw), expected)
        return report

    def test_ac3_and_eac3(self):
        path, a = self.carrier('ac3', (HERE / 'c_api_mono.ac3').read_bytes() * 5)
        self.assertEqual(a['source_channels'], 1)
        self.descriptor(path, '00000092-0000', 48000, 2, 48000, 4, 1, 4000)
        self.run_tool(hdmi, '--wasapi-format', path, '48000', '4', '--eac3-atmos', reject=True)
        path, a = self.carrier('eac3', (HERE / 'c_api_room.ec3').read_bytes() * 5)
        self.assertEqual((a['source_rate_hz'], a['source_channels']), (48000, 5))
        base = self.descriptor(path, '0000000a-0cea', 192000, 2, 48000, 0x37, 5)
        self.assertEqual(base['requested']['eac3_subformat'], 'ddplus')
        request = self.descriptor(path, '0000010a-0cea', 192000, 2, 48000, 0x37, 5, None, '--eac3-atmos')
        self.assertEqual(request['requested']['eac3_subformat'], 'ddplus_atmos')
        self.assertEqual(request['input'], a)
        # One six-block 3/2 + LFE syncframe with an opaque payload.
        packet = bytearray.fromhex('0b77001f3f80') + bytes(58)
        path, a = self.carrier('eac3', packet)
        self.descriptor(path, '0000000a-0cea', 192000, 2, 48000, 0x3f, 6)
        self.descriptor(path, '0000010a-0cea', 192000, 2, 48000, 0x3f, 6, 2000, '--eac3-atmos')
        for opts in ((), ('--eac3-atmos',)):
            for rate, mask in ((44100, 0x3f), (48000, 3), (48000, 0), (48000, 0x8000003f)):
                self.run_tool(hdmi, '--wasapi-format', path, str(rate), hex(mask), *opts, reject=True)
        packet[4] |= 0x80
        path, a = self.carrier('eac3', packet)
        self.assertEqual(a['carrier_rate_hz'], 128000)
        for opts in ((), ('--eac3-atmos',)):
            self.run_tool(hdmi, '--wasapi-format', path, '32000', '0x3f', *opts, reject=True)

    def test_eac3_dependent_locations(self):
        primary = bytes.fromhex('0b77001f3f80') + bytes(58)  # 5.1
        rear = bytes.fromhex('0b77401f34801020') + bytes(56)  # Lrs/Rrs
        front = bytes.fromhex('0b77481f3480') + bytes(58)  # ID 1, implicit L/R
        path, info = self.carrier('eac3', (primary + rear + front) * 2)
        self.assertEqual(info['source_channels'], 8)
        self.descriptor(path, '0000000a-0cea', 192000, 2, 48000, 0x63f, 8)
        self.run_tool(hdmi, '--wasapi-format', path, '48000', '0x3f', reject=True)

        overlap = bytes.fromhex('0b77481f34801020') + bytes(56)
        other = bytes.fromhex('0b77081f3480') + bytes(58)  # Second programme
        for suffix in (overlap, other):
            _, info = self.carrier('eac3', primary + rear + suffix)
            self.assertIsNone(info['source_channels'])

        # TS 102 366 E.2.8.2 limits one programme to 16 channels.
        ten = (bytes.fromhex('0b77401f3e801070') + bytes(56) +   # Lc/Rc, Lrs/Rrs, Cs
               bytes.fromhex('0b77481f3e80100e') + bytes(56))    # Ts, Lsd/Rsd, Lw/Rw
        height = bytes.fromhex('0b77501f3280100080') + bytes(55)  # Vhc
        _, info = self.carrier('eac3', primary + ten)
        self.assertEqual(info['source_channels'], 16)
        _, info = self.carrier('eac3', primary + ten + height)
        self.assertIsNone(info['source_channels'])

    def test_variable_dts_periods(self):
        core = bytearray.fromhex('7ffe8001fc3c3ff0b5e00138') + bytes(1012)
        data = bytearray()
        for n in [512, 2048, 1024, 512, 1024]:
            core[5] = (n // 32 - 1) << 2
            data.extend(core)
        path, a = self.carrier('dts', data)
        self.assertEqual((a['carrier_frames'], a['min_carrier_frames'], a['max_carrier_frames']),
                         (5120, 512, 2048))
        self.assertEqual((a['source_rate_hz'], a['source_channels']), (48000, 2))
        self.descriptor(path, '00000008-0000', 48000, 2, 48000, 3, 2)
        for rate, mask in ((123, 3), (48000, 4), (48000, 0x3f)):
            self.run_tool(hdmi, '--wasapi-format', path, str(rate), hex(mask), reject=True)
        core[10] |= 4  # LFF=2 still describes a single LFE.
        path, a = self.carrier('dts', core)
        self.assertEqual(a['source_channels'], 3)
        core[10] |= 0x10  # XCH changes the layout at the same rate.
        path, a = self.carrier('dts', data + core)
        self.assertIsNone(a['source_channels'])
        self.assertEqual(a['source_rate_hz'], 48000)
        core[10] |= 0x40  # X96 can be decoded at the extended clock.
        path, a = self.carrier('dts', core)
        self.assertIsNone(a['source_rate_hz'])
        self.descriptor(path, '00000008-0000', 48000, 2, 96000, 0xb, 3)
        self.run_tool(hdmi, '--wasapi-format', path, '44100', '0xb', reject=True)
        path, a = self.carrier('dts-hd', (self.root / 'd4-mixed.dts').read_bytes() * 3)
        self.assertEqual(a['carrier_frames'], 6 * 2048)
        self.descriptor(path, '0000000b-0cea', 192000, 8, 48000, 0x63f, 8)
        self.run_tool(hdmi, '--wasapi-format', path, '123', '0x63f', reject=True)

    def test_mat_clock(self):
        raw = stream(123 * 40)
        path, a = self.carrier('truehd', raw)
        self.assertEqual((a['access_units'], a['periods'], a['carrier_frames']), (123, 6, 6 * 3840))
        reference = path.read_bytes()
        stamped, report = self.carrier('truehd', SMPTE_TIMESTAMP + raw)
        self.assertEqual((report, stamped.read_bytes()), (a, reference))
        self.reject_pack('truehd', SMPTE_TIMESTAMP)
        self.reject_pack('truehd', SMPTE_TIMESTAMP[:13])
        self.reject_pack('truehd', SMPTE_TIMESTAMP + SMPTE_TIMESTAMP + raw)
        path, a = self.carrier('truehd', surround(rate=1))
        self.descriptor(path, '0000000c-0cea', 192000, 8, 96000, 0x63f, 8)
        for code, rate in ((0, 48000), (1, 96000), (2, 192000), (8, 44100), (9, 88200), (10, 176400)):
            path, a = self.carrier('truehd', stereo(rate=code))
            self.assertEqual(a['source_rate_hz'], rate)
            self.descriptor(path, '0000000c-0cea', 176400 if code >= 8 else 192000, 8, rate, 3, 2)
            self.run_tool(hdmi, '--wasapi-format', path, str(rate + 1), '3', reject=True)

    def test_mat_interleaved_ac3(self):
        # One complete 5-frame cadence plus the first AU of the next group.
        # This crosses the FIFO clock wrap and includes sparse OAMD updates.
        raw = stream(193 * 40)
        path, expected = self.carrier('truehd', raw)
        reference = path.read_bytes()
        for phase in range(0, 40, 8):
            paired = interleave_ac3(raw, phase)
            source, target = self.root / 'input.bin', self.root / f'paired-{phase}.iec'
            source.write_bytes(paired)
            summary = self.run_tool(streams, 'pack', 'truehd', source, target, '--chunk-frames', '257')
            self.assertEqual((summary['companion_frames'], summary['companion_bytes']), (6, len(paired) - len(raw)))
            self.assertEqual((summary['access_units'], summary['carrier_frames']), (193, 9 * 3840))
            self.assertEqual(target.read_bytes(), reference)
            self.assertEqual(self.run_tool(hdmi, '--inspect', target)['input'], expected)

        # Demuxed packets carry only FBA, even when a length word spans two packets.
        def movie(data):
            return truehd_mkv((0, data[:1], 0), (1, data[1:], 0))

        path, report = self.carrier('truehd', movie(raw), '--coded-stream', '0')
        self.assertEqual((path.read_bytes(), report), (reference, expected))
        self.reject_pack('truehd', movie(interleave_ac3(raw)), '--coded-stream', '0')

    def test_mat_file_offsets(self):
        companion = (HERE / 'c_api_mono.ac3').read_bytes()
        units = access_units(stream(63 * 40))
        first = companion + b''.join(units[:39])
        second = first + companion
        damaged = bytearray(companion)
        damaged[-3] ^= 1
        major = bytearray(units[-1])
        major[12] ^= 1
        before_major = second + b''.join(units[39:-1])
        source, target = self.root / 'broken.bin', self.root / 'partial.iec'
        for data, error in (
                (first + damaged + units[39], f'AC-3 companion CRC error at byte {len(first)}'),
                (first + units[39], f'expected AC-3 companion at byte {len(first)}'),
                (second + companion + units[39], f'unexpected AC-3 companion at byte {len(second)}'),
                (second, f'missing TrueHD AU at byte {len(second)}'),
                (second + units[38], f'byte {len(second)}: mat_timing_overlap'),
                (before_major + major, f'byte {len(before_major)}: major_crc')):
            with self.subTest(error=error):
                source.write_bytes(data)
                process = subprocess.run([streams, 'pack', 'truehd', source, target], capture_output=True, text=True)
                self.assertEqual(process.returncode, 1)
                self.assertEqual(process.stderr.strip(), error)
                self.assertFalse(process.stdout)
                self.assertFalse(target.exists())

    def test_type_iv_clocks(self):
        for rate in (32000, 44100, 48000):
            for multiple in (2, 4):
                data = (self.root / f'ma-{rate * multiple}.dts').read_bytes()
                with self.subTest(rate=rate, multiple=multiple):
                    path, a = self.carrier('dts-hd', data)
                    self.assertEqual((a['carrier_rate_hz'], a['carrier_channels'], a['carrier_frames']),
                                     (4 * rate, 8, 3 * 2048))
                    self.check_type_iv(path, data, 4, 3)
                    if rate == 32000:
                        self.run_tool(hdmi, '--wasapi-format', path, str(rate * multiple), '3', reject=True)
                    else:
                        self.descriptor(path, '0000000b-0cea', 4 * rate, 8, rate * multiple, 3, 2)
                        other = 48000 if rate == 44100 else 44100
                        self.run_tool(hdmi, '--wasapi-format', path, str(other), '3', reject=True)
                    if multiple == 2:
                        path, a = self.carrier('dts-hd-2ch', data)
                        self.assertEqual((a['carrier_rate_hz'], a['carrier_channels'], a['carrier_frames']),
                                         (4 * rate, 2, 3 * 2048))
                        self.check_type_iv(path, data, 2, 3)
                    else:
                        # A smaller carrier cannot silently replace XLL with Core.
                        self.reject_pack('dts-hd-2ch', data)

    def check_type_iv(self, path, data, code, count):
        wire = path.read_bytes()
        period = 2048 << code
        self.assertEqual(len(wire), count * period)
        restored = bytearray()
        for at in range(0, len(wire), period):
            pa, pb, pc, pd = struct.unpack_from('<4H', wire, at)
            self.assertEqual((pa, pb, pc), (0xf872, 0x4e1f, 0x11 | code << 8))
            size, = struct.unpack_from('<H', wire, at + 18)
            self.assertEqual(pd, ((size + 35) // 16) * 16 - 8)
            payload = bytearray(wire[at + 20:at + period])
            payload[::2], payload[1::2] = payload[1::2], payload[::2]
            self.assertFalse(any(payload[size:]))
            restored.extend(payload[:size])
        self.assertTrue(restored == data)

    def reject_pack(self, mode, data, *opts):
        source, dst = self.root / 'bad.dts', self.root / 'bad.iec'
        source.write_bytes(data)
        self.run_tool(streams, 'pack', mode, source, dst, *opts, reject=True)
        self.assertFalse(dst.exists())

    def check_multi(self, samples, clock, ticks, rate, lanes, count, factor):
        path, info = self.carrier('dts-uhd', b''.join(samples), '--carrier-channels', str(lanes),
                                  '--bursts-per-au', str(count), '--delay-factor', str(factor))
        self.assertEqual((info['source_rate_hz'], info['carrier_rate_hz'], info['carrier_channels']),
                         (rate, clock * 4, lanes))
        self.assertEqual((info['access_units'], info['periods'], info['bursts_per_au'], info['delay_factor']),
                         (len(samples), len(samples) * count, count, factor))
        wire = path.read_bytes()
        # Table 6 counts two-word frames, independent of the number of lanes.
        period = ticks * 4 * lanes * 2 // count
        code = (2048, 4096, 8192, 16384, 32768, 65536).index(period)
        control = (1, 2, 4, 8).index(count) * 32 + (8, 4, 2, 1).index(factor)
        self.assertEqual(len(wire), period * count * len(samples))
        for n, sample in enumerate(samples):
            restored = bytearray()
            for i in range(count):
                at = (n * count + i) * period
                pa, pb, pc, pd = struct.unpack_from('<4H', wire, at)
                self.assertEqual((pa, pb, pc), (0xf872, 0x4e1f, 0x811 + 256 * code))
                self.assertEqual(pd, 1 + len(sample) // count + (i < len(sample) % count))
                payload = bytearray(wire[at + 8:at + period])
                payload[::2], payload[1::2] = payload[1::2], payload[::2]
                self.assertEqual(payload[0], control + 4 * i)
                self.assertFalse(any(payload[pd:]))
                restored.extend(payload[1:pd])
            self.assertTrue(restored == sample)
        self.run_tool(hdmi, '--wasapi-format', path, str(rate), '3', reject=True)

    def test_multi_burst(self):
        for count, factor in ((1, 2), (2, 1), (4, 8), (8, 4)):
            samples = tuple(frame(spectral(True, i), True, sync=not i, rate=44100) for i in (False, True))
            self.check_multi(samples, 44100, 1024, 44100, 2, count, factor)
        for name, rate, clock in (('pbr', 48000, 48000), ('192000-pbr', 192000, 48000),
                                  ('176400', 176400, 44100), ('192000-long', 192000, 48000)):
            audio = track(self.root / f'objects-{name}.dtsuhd')
            self.check_multi(audio.samples, clock, audio.ticks, rate, 8, 4, 2)
        data = (self.root / 'objects-128000.dtsuhd').read_bytes()
        _, info = self.carrier('dts-uhd', data, '--delay-factor', '1')
        self.assertEqual((info['carrier_rate_hz'], info['carrier_frames']), (128000, 4096))

    def test_multi_fefe(self):
        data = b''.join(pair())
        opts = ('--delay-factor', '2', '--bursts-per-au', '4')
        path, info = self.carrier('dts-uhd', data, *opts, '--uhd-payload', 'fefe')
        self.assertEqual((info['uhd_payload'], info['access_units']), ('fefe', 2))
        wire = path.read_bytes()
        period = len(wire) // info['periods']
        # A later piece cannot change wrapper, reserved bytes, marker or length.
        for index in (8, 12, 16, 18):
            changed = bytearray(wire)
            changed[period + index] ^= 1
            path.write_bytes(changed)
            self.run_tool(hdmi, '--inspect', path, reject=True)
        raw, _ = self.carrier('dts-uhd', data, *opts)
        reference = raw.read_bytes()
        result, _ = self.carrier('dts-uhd', data, *opts, '--uhd-payload', 'raw')
        self.assertEqual(reference, result.read_bytes())
        self.reject_pack('dts-uhd', data, *opts, '--uhd-payload', 'auto')
        self.reject_pack('dts-uhd', data, *opts, '--uhd-payload', 'raw', '--uhd-payload', 'fefe')

    def test_multi_pbr_capacity(self):
        # Four 512-frame periods on two lanes hold 4 * (2048 - 8 - 8 - 1)
        # AU bytes. Prefetch pushes the fifth physical AU over that budget.
        plain = track(self.root / 'objects-192000-pbr-reference.dtsuhd')
        prefetch = track(self.root / 'objects-192000-pbr.dtsuhd')
        self.check_multi(plain.samples, 48000, plain.ticks, plain.rate, 2, 4, 2)
        self.check_multi(prefetch.samples[:4], 48000, prefetch.ticks, prefetch.rate, 2, 4, 2)
        self.reject_pack('dts-uhd', b''.join(prefetch.samples[:5]), '--carrier-channels', '2',
                         '--bursts-per-au', '4', '--delay-factor', '2')
        # With two preambles and gaps the same prefix fits in 8158 bytes per AU.
        self.check_multi(prefetch.samples[:5], 48000, prefetch.ticks, prefetch.rate, 2, 2, 2)

    def test_multi_mp4(self):
        samples = pair()
        tracks = [pcm_track(), ace_track(samples * 2, 6), track(self.root / 'objects-192000-pbr.dtsuhd')]
        for rate in (44100, 48000):
            # TS 103 491 Table B-2. Profile 3, 1024 ticks, one full stereo mix.
            full = tuple(frame(spectral(True, p), True, sync=not p, rate=rate) for p in (False, True))
            udts = struct.pack('>BBIBB', 5, 0, 6, 0x80 if rate == 48000 else 0, 0)
            tracks.append(Track(full, 1024, rate, udts, clock=rate))
        opts = ('--delay-factor', '4')
        for index, t in enumerate(tracks[1:], 1):
            path, _ = self.carrier('dts-uhd', b''.join(t.samples), *opts)
            reference = path.read_bytes()
            for fragmented in (False, True):
                with self.subTest(index=index, fragmented=fragmented):
                    movie, _ = mp4(*tracks, fragmented=fragmented, fragment_size=2)
                    path, info = self.carrier('dts-uhd', movie, *opts, '--coded-stream', str(index))
                    self.assertEqual(info['source_rate_hz'], t.rate)
                    self.assertTrue(reference == path.read_bytes())
        # Same concatenated elementary stream, wrong MP4 sample boundary.
        short = ace_track((samples[0][:-1], samples[0][-1:] + samples[1]), 6)
        for movie in (mp4(short)[0], mp4(tracks[1], sync=False)[0], mp4(tracks[0])[0]):
            self.reject_pack('dts-uhd', movie, *opts, '--coded-stream', '0')

    def test_multi_mp4_mix_mismatch(self):
        opts = ('--delay-factor', '2', '--coded-stream', '0')
        for presentations, mask, representation in ((2, 6, 0), (1, 7, 0), (1, 0, 6)):
            udts = struct.pack('>BBIBB', 5, presentations - 1, mask, 0x80 | representation << 2, 0)
            movie, _ = mp4(Track(pair(), 1024, 48000, udts))
            self.reject_pack('dts-uhd', movie, *opts)
        # General FTOC with a NULL audio chunk, 48 kHz and 1024 ticks.
        # The timing fits Profile 2, but F.2.2 requires a full mix.
        general = bytes.fromhex('40411bf2 2d0030104000 9ab4')
        movie, _ = mp4(ace_track((general,), 6))
        self.reject_pack('dts-uhd', movie, *opts)

    def test_multi_xll_headers(self):
        opts = ('--delay-factor', '2')
        # The prediction inherits valid XLL chunk IDs. Exercise a bad
        # common CRC and a valid subheader on the wrong sampling clock.
        plain = track(self.root / 'objects-pbr-reference.dtsuhd')
        sync, prediction = plain.samples[:2]
        movie, offsets = mp4(plain)
        self.carrier('dts-uhd', movie, *opts, '--coded-stream', '0')
        crc = prediction.index(bytes.fromhex('41a29547')) + 15
        bad = bytearray(prediction)
        bad[crc] ^= 1
        start = offsets[0][1]
        for fault in (bad, change_set_rate(prediction, crc + 1, 6)):
            movie[start:start + len(prediction)] = fault
            self.reject_pack('dts-uhd', sync + fault, *opts)
            self.reject_pack('dts-uhd', movie, *opts, '--coded-stream', '0')

    def test_multi_reject(self):
        opts = ('--delay-factor', '2')
        data = b''.join(pair())
        self.reject_pack('dts-uhd', data)
        self.reject_pack('dts-uhd', data, *opts, '--bursts-per-au', '3')
        self.reject_pack('dts-uhd', data[:-1], *opts)
        # Eight bursts on two lanes would require a reserved 256-frame period.
        short = track(self.root / 'objects-pbr.dtsuhd')
        self.reject_pack('dts-uhd', b''.join(short.samples), *opts, '--carrier-channels', '2',
                         '--bursts-per-au', '8')
        self.reject_pack('dts-uhd', short.samples[0], *opts)
        self.reject_pack('dts-uhd', data + b''.join(short.samples), *opts)
        large = (self.root / 'objects-192000-long.dtsuhd').read_bytes()
        self.reject_pack('dts-uhd', large, *opts, '--bursts-per-au', '2')
        path, _ = self.carrier('dts-uhd', data, *opts)
        wire = path.read_bytes()
        period = 16384
        for pos, mask in ((5, 4), (8, 1), (9, 128), (period + 9, 4), (period + 9, 32),
                          (period + 9, 1), (period - 1, 1)):
            bad = bytearray(wire)
            bad[pos] ^= mask
            path.write_bytes(bad)
            self.run_tool(hdmi, '--inspect', path, reject=True)
        for bad in (wire[:-period], wire[:period] + wire[2 * period:], wire[:-1]):
            path.write_bytes(bad)
            self.run_tool(hdmi, '--inspect', path, reject=True)

    def test_independent_exss(self):
        for name in ('xll-stereo', 'xll-delay', 'xll-switch'):
            data = (self.root / (name + '.dts')).read_bytes()
            path, a = self.carrier('dts-hd', data)
            self.assertEqual((a['carrier_rate_hz'], a['carrier_channels']), (192000, 8))
            self.check_type_iv(path, data, 4, a['periods'])
        self.reject_pack('dts-hd', (self.root / 'xll-residual.dts').read_bytes())
        for rate in (32000, 44100, 48000):
            samples = express(rate).samples
            data = b''.join(samples)
            self.reject_pack('dts-hd', data)
            self.reject_pack('dts-hd-2ch', samples[1])
            path, a = self.carrier('dts-hd-2ch', data)
            self.assertEqual((a['carrier_rate_hz'], a['carrier_channels'], a['carrier_frames']),
                             (4 * rate, 2, len(samples) * 16384))
            self.check_type_iv(path, data, 5, len(samples))
            self.run_tool(hdmi, '--wasapi-format', path, str(rate), '3', reject=True)

    def test_lbr_period(self):
        short = express(48000).samples[0]
        long = express(48000, flags=4).samples[0]
        # Both ExSS headers have valid CRCs and 4096 ticks. The 32 kHz
        # clock requires 6144 samples at 48 kHz, the 48 kHz clock 4096.
        mismatch = long[:36] + short[36:]
        self.reject_pack('dts-hd-2ch', mismatch)
        path, info = self.carrier('dts-hd-2ch', short)
        self.assertEqual((info['carrier_rate_hz'], info['carrier_frames']), (192000, 16384))
        reference = path.read_bytes()
        damaged = bytearray(reference)
        damaged[20:56:2], damaged[21:56:2] = mismatch[1:36:2], mismatch[:36:2]
        path.write_bytes(damaged)
        self.run_tool(hdmi, '--inspect', path, reject=True)

        # Either side can be inherited. A sync-only header retains the
        # decoder's frame length even when ExSS explicitly changes its own.
        sync = wrap(tonal(2), groups=2, init=1)
        half = bytearray(sync)
        half[8] &= ~2  # ExSS duration code 7 -> 3, 2048 ticks.
        half[34:36] = struct.pack('>H', crc_hqx(half[5:34], 0xffff))
        reinit = wrap(tonal(2), groups=2, static=False, flags=4)
        path, _ = self.carrier('dts-hd-2ch', short + sync)
        self.host(None, (reference, [short, half], 1, len(short) + 36),
                  (b'', [sync], 0, 36), (reference, [short, reinit], 1, len(short) + 36),
                  (path.read_bytes(), [short, sync]))

        # A shared period is valid for assets with different PCM rates.
        low = express(16000).samples[0]
        units = [lbr_programmes((low, long), clock=0, order=order) for order in ((1, 0), (0, 1))]
        _, info = self.carrier('dts-hd-2ch', b''.join(units))
        self.assertEqual((info['carrier_rate_hz'], info['carrier_frames']), (128000, 32768))
        self.reject_pack('dts-hd-2ch', lbr_programmes((short, low), clock=0))
        # Asset 0 moves to the second slot. Only it can omit initialization.
        self.carrier('dts-hd-2ch', short + lbr_programmes((sync, short)))
        self.reject_pack('dts-hd-2ch', short + lbr_programmes((short, sync)))
        xll = (self.root / 'xll-stereo.dts').read_bytes()
        self.reject_pack('dts-hd-2ch', short + xll + sync)

    def test_lbr_component_clock(self):
        # Table 7-15, coding mode 0. LBR follows either the separate
        # Core (bit 0) or a complete Core inside the same asset (bit 4).
        core = joined_core([core_track(self.root / 'core.dts').samples[0]] * 8)

        def unit(embedded_core, init=2, flags=0x14, hide_sync=False):
            lbr = wrap(tonal(2), groups=2, flags=flags, init=init)[36:]
            prefix = b'' if embedded_core else core
            body = SYNC + core[4:] if embedded_core else b''
            nav = bits((4, 0), (12, 0x110 if embedded_core else 0x101))
            if embedded_core:
                nav += bits((14, len(body) - 1), (1, 1), (2, 0))
            sync = bool(init) and not hide_sync
            nav += bits((14, len(lbr) - 1), (1, sync))
            if sync:
                nav += bits((2, 1 if init == 1 else 0))  # The sync-only header precedes a raw AU.
            return prefix + mix_au(((nav, body + lbr),), (None,), masks=(1,), links=(0,), ticks=4096)

        for embedded_core in (False, True):
            with self.subTest(embedded_core=embedded_core):
                start = unit(embedded_core)
                sync, raw = (unit(embedded_core, n) for n in (1, 0))
                extended = unit(embedded_core, flags=4)
                self.reject_pack('dts-hd-2ch', start + unit(embedded_core, flags=4, hide_sync=True))
                path, _ = self.carrier('dts-hd-2ch', start + sync + raw)
                self.check_type_iv(path, start + sync + raw, 5, 3)
                wire = path.read_bytes()
                position = start.index(bytes.fromhex('0a801921'))
                self.host(None, (wire, [start, sync, raw]), (b'', [sync], 0, position),
                          (wire[:65536], [start, extended], 1, len(start) + position))
                # An otherwise intact period now signals 6144 LBR samples
                # while the Core and the static ExSS still declare 4096.
                bad = bytearray(wire[:65536])
                bad[20 + ((position + 10) ^ 1)] = extended[position + 10]
                path.write_bytes(bad)
                self.run_tool(hdmi, '--inspect', path, reject=True)

    def test_lbr_with_external_core(self):
        # Asset 0 is the separate 4096-sample Core. Only the secondary
        # Express asset has a descriptor and payload in ExSS 0.
        core = joined_core([core_track(self.root / 'core.dts').samples[0]] * 8)

        def mixed(flags=0x14, init=2, control=Direct(61)):
            payload = wrap(tonal(2), groups=2, flags=flags, init=init)[36:]
            nav = bits((2, 0), (2, 2), (14, len(payload) - 1), (1, 1), (2, 0))
            return core + mix_au((core, (nav, payload)), (None, control), order=(1,), masks=(3,), ticks=4096)

        first, sync = mixed(), mixed(init=1)
        path, info = self.carrier('dts-hd-2ch', first + sync)
        self.assertEqual((info['carrier_rate_hz'], info['carrier_frames']), (192000, 32768))
        self.check_type_iv(path, first + sync, 5, 2)
        # A 2/3 bandwidth header requires 6144 samples at the same rate.
        # The Core and ExSS still agree on 4096, but the asset no longer fits.
        extended = mixed(flags=4)
        self.reject_pack('dts-hd-2ch', extended)
        wire = path.read_bytes()
        offset = len(first) - len(split(first)[1])
        self.host(None, (wire, [first, sync]), (b'', [sync], 0, offset),
                  (wire[:65536], [first, extended], 1, len(first) + offset))
        damaged = bytearray(wire)
        damaged[20 + ((offset + 10) ^ 1)] = extended[offset + 10]  # LBR flags in little-endian carrier words
        path.write_bytes(damaged)
        self.run_tool(hdmi, '--inspect', path, reject=True)

        # The declared mixing configuration changes the position of
        # navigation fields even when the next AU omits the static block.
        def continued(au, **changes):
            return core + omit_static(au[len(core):], **changes)

        inherited = continued(sync)
        # With no declaration this matrix happens to look like a valid
        # component header when parsed at the wrong bit position.
        matrix = continued(mixed(control=Matrix(61, ((61, 0), (0, 61)), post=12, secondary=True)))
        units = [first, inherited, matrix, sync]
        path, info = self.carrier('dts-hd-2ch', b''.join(units))
        self.assertEqual((info['carrier_rate_hz'], info['carrier_frames']), (192000, 65536))
        self.check_type_iv(path, b''.join(units), 5, 4)
        raw = self.root / 'raw.bin'
        rows = subprocess.check_output([streams, 'inspect', 'dts', raw]).splitlines()
        self.assertEqual([json.loads(r).get('exss_inherited_static', False) for r in rows], [False, True, True, False])
        self.reject_pack('dts-hd-2ch', matrix)
        moved = continued(sync, asset_index=2)
        longer = continued(extended)
        self.reject_pack('dts-hd-2ch', first + moved)
        self.reject_pack('dts-hd-2ch', first + longer)
        self.host(None, (path.read_bytes(), units), (b'', [inherited], 0, len(core)),
                  (b'', [matrix], 0, len(core)),
                  (wire[:65536], [first, moved], 1, len(first) + len(core)),
                  (wire[:65536], [first, longer], 1, len(first) + len(longer) - len(split(extended)[1])))

        path.write_bytes(path.read_bytes()[2 * 65536:])  # Start on the matrix AU.
        self.run_tool(hdmi, '--inspect', path, reject=True)

    def test_compatible_core(self):
        opts = ('--presentation', '0')
        for name, kind, channels in [('ma-stereo', 19, 2), ('xxch-5', 20, 8), ('d4-history', 21, 8)]:
            units = core_track(self.root / (name + '.dts')).samples
            cores = b''.join(split(au)[0] for au in units)
            source = b''.join(embedded(units, kind, channels))
            path, _ = self.carrier('dts', cores)
            reference = path.read_bytes()
            for data in (cores, b''.join(units), source):
                path, _ = self.carrier('dts-compatible', data, *opts)
                self.assertTrue(path.read_bytes() == reference)
            # Full Type IV retains the on-wire sync. Core extraction is explicit.
            path, _ = self.carrier('dts-hd', source)
            self.check_type_iv(path, source, 4, len(units))
            self.reject_pack('dts', source)
            self.reject_pack('dts-compatible', source)

    def test_compatible_selection(self):
        # Two independent stereo programmes with distinct subband amplitudes.
        a, b, _ = core_track(self.root / 'core-varying.dts').samples
        cores = [a, b]
        both = packet(cores, order=(1, 0)) + packet(cores)
        catalog = self.root / 'programmes.dts'
        catalog.write_bytes(both)
        entries = subprocess.check_output([streams, 'inspect', 'dts', catalog]).splitlines()
        for line, order in zip(entries, ([1, 0], [0, 1])):
            info = json.loads(line)
            self.assertEqual([p['compatible_core']['asset'] for p in info['presentations']], [0, 1])
            self.assertEqual([a['index'] for a in info['assets'] if a['core_sync_present']], order)
        for i, core in enumerate(cores):
            path, _ = self.carrier('dts-compatible', both, '--presentation', str(i))
            chosen = path.read_bytes()
            path, _ = self.carrier('dts', core * 2)
            self.assertTrue(chosen == path.read_bytes())
        opts = ('--presentation', '0')
        for data in (packet(cores, links=(1, 0)), packet([a], sync=False),
                     packet([a], links=(None,)), packet([a], declared=len(a) - 1),
                     packet([a[:10]]), packet([a], rate=44100)):
            self.reject_pack('dts-compatible', both + data, *opts)
        self.reject_pack('dts-compatible', both, '--presentation', '2')

        # A sole ExSS 0 can carry a link to a missing upper substream.
        # Local asset 0 is present but cannot stand in for logical asset 8.
        for static in (True, False):
            broken = packet([a], links=(8,), static=static)
            self.assertEqual(self.chain_reject(both + broken, 0), len(both))
            self.host(0, (self.core_carrier((a, a)), [packet(cores, order=(1, 0)), packet(cores), broken],
                          2, len(both)), (self.core_carrier((b,)), [packet([b])]))

    def test_compatible_spans(self):
        opts = ('--presentation', '0')
        a, b, c = core_track(self.root / 'core-span-1024.dts').samples
        longer = core_track(self.root / 'core-span-2048.dts').samples[0]
        first, last = split_core(a, 2, cuts=(4,))
        middle = split_core(longer, 4, cuts=(8, 64, 320), inherit=True)
        source = first + last + b''.join(middle) + b''.join(split_core(c, 2))
        ref, _ = self.carrier('dts', a + longer + c)
        expected = ref.read_bytes()
        path, actual = self.carrier('dts-compatible', source, *opts, physical_aus=8)
        self.assertEqual((actual['periods'], actual['carrier_frames']), (3, 4096))
        self.assertEqual(path.read_bytes(), expected)

        # The first programme mixes both assets, yet declares only asset 1
        # as compatible. The wire order reverses between the two pieces.
        # Split inside the coded bands so both halves differ by programme.
        parts = tuple(zip(core_parts(a, 2, cuts=(64,)), core_parts(b, 2, cuts=(64,))))

        def together(i, link):
            return multiplex(parts[i], order=(i, 1 - i), masks=(3, 1), links=(link, 0))

        data = together(0, 1) + together(1, 1)
        for index, core in enumerate((b, a)):
            path, actual = self.carrier('dts-compatible', data, '--presentation', str(index), physical_aus=2)
            self.assertEqual(actual['access_units'], 1)
            chosen = path.read_bytes()
            ref, _ = self.carrier('dts', core)
            self.assertEqual(chosen, ref.read_bytes())
        self.reject_pack('dts-compatible', together(0, 1) + together(1, 0), *opts)
        for broken in (first, last, first + first, first + a, source + first):
            self.reject_pack('dts-compatible', broken, *opts)
        # IEC 61937 types I–III have no period for a 4096-sample frame.
        wide = core_track(self.root / 'core-span-4096.dts').samples[0]
        self.reject_pack('dts-compatible', b''.join(split_core(wide, 8)), *opts)
        # Table 5-5 SFREQ=12. Eight 512-tick AUs at 48 kHz also describe
        # a type III frame of 2048 samples on a 24 kHz Core clock.
        low_rate = bytearray(longer)
        low_rate[8] &= ~4
        data = b''.join(split_core(low_rate, 8, rate=24000))
        ref, _ = self.carrier('dts', low_rate)
        expected = ref.read_bytes()
        path, actual = self.carrier('dts-compatible', data, *opts, physical_aus=8)
        self.assertEqual((actual['carrier_rate_hz'], actual['carrier_frames']), (24000, 2048))
        self.assertEqual(path.read_bytes(), expected)

    def chain_reject(self, data, presentation):
        """The packer's byte offset for a rejected stream."""
        source, dst = self.root / 'bad.dts', self.root / 'bad.iec'
        source.write_bytes(data)
        result = subprocess.run([streams, 'pack', 'dts-compatible', source, dst, '--presentation', str(presentation)],
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertFalse(result.stdout or dst.exists())
        head, _, _ = result.stderr.partition(':')
        self.assertTrue(head.startswith('byte '), result.stderr)
        return int(head[5:])

    def host(self, presentation, *segments):
        """Run the C table on one handle, with reset between segments.

        A segment is (carrier, AUs) or (carrier, AUs, rejected call, offset).
        """
        args = [host, 'dts-hd-2ch'] if presentation is None else [host, 'dts-compatible', str(presentation)]
        for n, (expected, units, *failure) in enumerate(segments):
            path = self.root / f'host-{n}.iec'
            path.write_bytes(expected)
            call, offset = failure or ('-', 0)
            args += ['--'] * bool(n) + [path, str(call), str(offset)]
            for i, unit in enumerate(units):
                path = self.root / f'host-{n}-{i}.dts'
                path.write_bytes(unit)
                args.append(path)
        result = subprocess.run(args, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)

    def core_carrier(self, cores):
        path, _ = self.carrier('dts', b''.join(cores))
        return path.read_bytes()

    def test_compatible_exss_chain(self):
        a, b, c = core_track(self.root / 'core-varying.dts').samples
        count = 160
        low = [(a, b, c)[i % 3] for i in range(count)]
        high = [(b, c, a)[i % 3] for i in range(count)]
        third = [(c, a, b)[i % 3] for i in range(count)]
        units = [chain(x, y) for x, y in zip(low, high)]
        data = b''.join(units)
        # The file reader refills 32 KiB at a time, so AUs straddle reads.
        self.assertGreater(len(data), 2 * 32768)
        catalog = self.root / 'chain.dts'
        catalog.write_bytes(units[0])
        info = json.loads(subprocess.check_output([streams, 'inspect', 'dts', catalog]))
        self.assertEqual([(p['asset_mask'], p['compatible_core']) for p in info['presentations']],
                         [(0x101, {'substream': 0, 'asset': 0}), (1, {'substream': 0, 'asset': 0}),
                          (0x100, {'substream': 1, 'asset': 8})])
        expected = {name: self.core_carrier(v) for name, v in (('low', low), ('high', high), ('third', third))}
        for presentation, name in ((0, 'low'), (1, 'low'), (2, 'high')):
            path, _ = self.carrier('dts-compatible', data, '--presentation', str(presentation))
            self.assertTrue(path.read_bytes() == expected[name])
        self.host(2, (expected['high'], units))

        # The mixed programme names the upper voice as its compatible Core.
        linked = [chain(x, y, (8, 0, 8)) for x, y in zip(low, high)]
        path, _ = self.carrier('dts-compatible', b''.join(linked), '--presentation', '0')
        self.assertTrue(path.read_bytes() == expected['high'])
        self.host(0, (expected['high'], linked))

        # Two assets in ExSS 1 exchange their wire order on every AU. Both
        # keep local IDs 0 and 1, i.e. logical IDs 8 and 9.
        def pair(i, links=(9, 8, 9)):
            return lower(low[i]) + upper((high[i], third[i]), ((1, 3), (0, 1), (0, 2)), links,
                                         order=(i % 2, 1 - i % 2))
        swapped = b''.join(pair(i) for i in range(count))
        for i in range(2):
            unit = pair(i)
            self.assertEqual(unit.index(third[i][4:]) < unit.index(high[i][4:]), i == 1)
        for presentation, name in ((0, 'third'), (1, 'high'), (2, 'third')):
            path, _ = self.carrier('dts-compatible', swapped, '--presentation', str(presentation))
            self.assertTrue(path.read_bytes() == expected[name])

        # DWORD alignment bytes may follow an ExSS 0 of odd length, §7.5.1.
        # Packed files can also store the substreams back to back.
        # A 5.1 Core of 274 bytes leaves ExSS 0 two bytes short of a DWORD.
        odd = core_track(self.root / 'xxch-3.dts').samples
        self.assertTrue(all(len(core) % 4 for core in odd))
        for pad in (True, False):
            with self.subTest(pad=pad):
                aligned = [lower(x, channels=6, pad=pad) + upper((y,), ((1, 1), (1, 0), (0, 1)), (0, 0, 8))
                           for x, y in zip(odd, high)]
                self.assertEqual(any(unit[len(lower(x, channels=6))] == 0 for unit, x in zip(aligned, odd)), pad)
                for presentation, voices in ((1, odd), (2, high[:len(odd)])):
                    path, _ = self.carrier('dts-compatible', b''.join(aligned), '--presentation', str(presentation))
                    self.assertTrue(path.read_bytes() == self.core_carrier(voices))
                self.host(1, (self.core_carrier(odd), aligned))

    def test_compatible_exss_chain_faults(self):
        a, b, c = core_track(self.root / 'core-varying.dts').samples
        units = [chain(a, b), chain(b, c), chain(c, a)]
        data = b''.join(units)
        start = len(units[0])
        damaged = bytearray(units[1])
        low_at = damaged.index(SYNC)
        high_at = damaged.index(SYNC, low_at + 4)
        upper_at = len(lower(b))
        self.assertTrue(low_at < upper_at < high_at)

        # Selected payloads fail at their own component. Damage to the other
        # programme's private payload leaves this programme bit-exact.
        for at, chosen, other, voices in ((high_at, 2, 1, (a, b, c)), (low_at, 1, 2, (b, c, a))):
            bad = bytearray(damaged)
            bad[at:at + 4] = bytes(4)
            stream = units[0] + bytes(bad) + units[2]
            self.assertEqual(self.chain_reject(stream, chosen), start + at)
            path, _ = self.carrier('dts-compatible', stream, '--presentation', str(other))
            self.assertTrue(path.read_bytes() == self.core_carrier(voices))
            voices = (a, b, c) if chosen == 1 else (b, c, a)
            self.host(chosen, (self.core_carrier(voices[:1]), [units[0], bytes(bad), units[2]], 1, start + at),
                      (self.core_carrier(voices), units))

        # The shared upper directory, including its CRC, affects every programme.
        size = ((int.from_bytes(damaged[upper_at + 5:upper_at + 7], 'big') >> 5) & 255) + 1
        bad = bytearray(damaged)
        bad[upper_at + size - 1] ^= 1
        for presentation in range(3):
            self.assertEqual(self.chain_reject(units[0] + bytes(bad), presentation), start + upper_at)
        # A compatible link to an absent asset of ExSS 1.
        missing = chain(b, c, (0, 0, 9))
        for presentation in range(3):
            self.assertEqual(self.chain_reject(units[0] + missing, presentation), start + upper_at)
        self.reject_pack('dts-compatible', data, '--presentation', '3')

    def test_compatible_exss_chain_spans(self):
        a, b, c = core_track(self.root / 'core-varying.dts').samples
        x, y, z = core_track(self.root / 'core-span-1024.dts').samples

        def pieces(core):
            # Cut inside the coded bands, so the two frames differ in both halves.
            return asset(core[:64], static=False, distance=2), asset(core[64:], static=False, sync=False)

        # ExSS 1 carries two split Cores of 1024 samples. Their wire order
        # alternates. ExSS 0 keeps one complete 512-sample Core per AU.
        def unit(i, links=(0, 0, 8, 9), masks=(1, 2), spans=((x, y), (z, x))):
            first, second = spans[i // 2]
            return lower((a, b, c)[i % 3]) + upper((pieces(first)[i % 2], pieces(second)[i % 2]),
                                                   ((1, 1), (1, 0), (0, masks[0]), (0, masks[1])), links,
                                                   order=(i % 2, 1 - i % 2))

        def payload(data):
            """Start of the first asset in ExSS 1. Odd AUs store logical ID 9 first."""
            at = len(lower(a))
            return at + ((int.from_bytes(data[at + 5:at + 7], 'big') >> 5) & 255) + 1
        units = [unit(i) for i in range(4)]
        data = b''.join(units)
        for presentation, cores in ((1, (a, b, c, a)), (2, (x, z)), (3, (y, x))):
            path, actual = self.carrier('dts-compatible', data, '--presentation', str(presentation),
                                        physical_aus=4)
            self.assertEqual(actual['access_units'], len(cores))
            expected = self.core_carrier(cores)
            self.assertTrue(path.read_bytes() == expected)
        self.host(2, (self.core_carrier((x, z)), units))

        # Programme 2 moves to the other asset before its frame is complete.
        moved = unit(1, (0, 0, 9, 8), masks=(2, 1))
        at = len(units[0]) + payload(moved)
        self.assertEqual(self.chain_reject(units[0] + moved, 2), at)
        # A link outside the programme's active mask is no compatible Core.
        # The offset names the AU, as for a single ExSS 0.
        self.assertEqual(self.chain_reject(units[0] + unit(1, (0, 0, 9, 8)), 2), len(units[0]))
        # A missing tail fragment ends at the input size. After reset, a lone
        # tail is no continuation, and a complete stream decodes again.
        self.assertEqual(self.chain_reject(units[0], 2), len(units[0]))
        self.host(2, (b'', [units[0], moved], 1, at),
                  (b'', [units[0]], 1, len(units[0])),
                  (b'', [units[1]], 0, payload(units[1]) + len(pieces(y)[1][1])),
                  (self.core_carrier((x, z)), units))

    def test_compatible_exss_chain_inheritance(self):
        a, b, c = core_track(self.root / 'core-varying.dts').samples
        count = 12
        low = [(a, b, c)[i % 3] for i in range(count)]
        high = [(b, c, a)[i % 3] for i in range(count)]

        def layers(i):
            # One programme over both layers. Its compatible Core is logical ID 8.
            return lower(low[i]), upper((high[i],), ((1, 1),), (8,))

        def unit(i, omit=()):
            return b''.join(omit_static(layer) if n in omit else layer for n, layer in enumerate(layers(i)))
        full = [unit(i) for i in range(count)]
        # ExSS 1 inherits from AU 1 on. ExSS 0 inherits on odd AUs and
        # declares again on even ones, Table 7-2.
        omitted = [unit(i, () if i == 0 else (1,) if i % 2 == 0 else (0, 1)) for i in range(count)]
        self.assertLess(len(omitted[1]), len(full[1]))
        expected = self.core_carrier(high)
        for data in (full, omitted):
            path, _ = self.carrier('dts-compatible', b''.join(data), '--presentation', '0')
            self.assertTrue(path.read_bytes() == expected)
        # A read starting at AU 2 has a declared ExSS 0 but no ExSS 1 directory.
        self.assertEqual(self.chain_reject(b''.join(omitted[2:]), 0), len(lower(low[2])))
        self.assertEqual(self.chain_reject(b''.join(omitted[1:]), 0), 0)
        # A reset forgets every layer's directory. Complete AUs start again.
        self.host(0, (expected, omitted),
                  (b'', omitted[1:2], 0, 0),
                  (b'', omitted[2:3], 0, len(lower(low[2]))),
                  (self.core_carrier(high[2:4]), [full[2], omitted[3]]))
        # A matrix-mixed ExSS 0 only parses with its inherited mixing layout.
        # As the sole directory it must declare its own programme again.
        matrix = Matrix(61, ((0, 61), (49, 0)))

        def mixed(i, omit=()):
            parts = (mix_au((low[i],), (matrix,), masks=(1,), links=(0,)), upper((high[i],), ((1, 1),), (8,)))
            return b''.join(omit_static(part) if n in omit else part for n, part in enumerate(parts))
        data = [mixed(i, (0, 1) if i else ()) for i in range(count)]
        path, _ = self.carrier('dts-compatible', b''.join(data), '--presentation', '0')
        self.assertTrue(path.read_bytes() == expected)
        alone = omit_static(mix_au((low[1],), (matrix,), masks=(1,), links=(0,)))
        self.assertEqual(self.chain_reject(data[0] + alone, 0), len(data[0]))
        # Two assets exchanging their order need the static directory.
        pair = lower(low[0]) + upper((high[0], low[0]), ((1, 1),), (8,), order=(1, 0))
        moved = lower(low[1]) + omit_static(upper((high[1], low[1]), ((1, 1),), (8,), order=(0, 1)))
        self.assertEqual(self.chain_reject(pair + moved, 0), len(pair) + len(lower(low[1])))

    def test_inspect_single_service(self):
        # A recording may carry another service. A file produced by
        # one OOA sender still has to be zero-filled between bursts.
        wire = reference(pair(), 4096, 4, 2, True)[0]
        capture = self.root / 'mixed.iec'
        capture.write_bytes(wire)
        self.run_tool(hdmi, '--inspect', capture)
        capture.write_bytes(interleave(wire, (1, 512, 4096, wire)))
        self.run_tool(hdmi, '--inspect', capture, reject=True)

    def test_type_iv_sequence(self):
        # Pc = 0x411 can mean 512 ticks over eight lanes or 2048
        # ticks over two. A single output stream keeps one lane count.
        def track(ticks):
            return (self.root / f'ma-ticks-{ticks}.dts').read_bytes()
        path, _ = self.carrier('dts-hd', track(512))
        first = path.read_bytes()
        path, a = self.carrier('dts-hd-2ch', b''.join(track(n) for n in (2048, 1024, 512, 4096)))
        self.assertEqual((a['min_carrier_frames'], a['max_carrier_frames'], a['carrier_frames']),
                         (2048, 16384, 3 * 4 * (2048 + 1024 + 512 + 4096)))
        other = path.read_bytes()
        self.assertEqual(first[:6], other[:6])
        for wire in (first + other, other + first):
            path.write_bytes(wire)
            self.run_tool(hdmi, '--inspect', path, reject=True)
        # A valid next declaration cannot change the active carrier clock.
        changed = (self.root / 'ma-88200.dts').read_bytes()
        self.reject_pack('dts-hd', track(512) + changed)
        path, _ = self.carrier('dts-hd', changed)
        path.write_bytes(first + path.read_bytes())
        self.run_tool(hdmi, '--inspect', path, reject=True)

    def test_invalid_delivery_and_damaged_wire(self):
        src, dst = self.root / 'source.ac3', self.root / 'output.iec'
        src.write_bytes((HERE / 'c_api_mono.ac3').read_bytes() * 4)
        for value in ('0', '-1', '65536', 'abc'):
            self.run_tool(streams, 'pack', 'ac3', src, dst, '--chunk-frames', value, reject=True)
            self.assertFalse(dst.exists())
        self.run_tool(streams, 'pack', 'ac3', src, dst, '--chunk-frames', '32')
        wire = dst.read_bytes()
        for data in (wire[:-1], wire[:6] + b'\xf8\xff' + wire[8:], wire[:2048] + b'\x01' + wire[2049:]):
            dst.write_bytes(data)
            self.run_tool(hdmi, '--inspect', dst, reject=True)
            self.run_tool(hdmi, '--wasapi-format', dst, '48000', '4', reject=True)


if __name__ == '__main__':
    streams, hdmi, fixture, host = sys.argv[1:5]
    del sys.argv[1:5]
    unittest.main()
