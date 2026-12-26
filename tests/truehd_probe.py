# SPDX-License-Identifier: Apache-2.0
"""Self-authored FBA envelopes. Audio blocks are opaque, not decodable vectors."""
import json
import subprocess
import sys
import tempfile
import unittest
from fractions import Fraction
from functools import reduce
from operator import xor
from pathlib import Path


def polynomial_mod(value, divisor):
    # Integer long division over GF(2), independent of the serial shift registers.
    while value.bit_length() >= divisor.bit_length():
        value ^= divisor << (value.bit_length() - divisor.bit_length())
    return value


def word(n):
    return n.to_bytes(2, 'big')


def protected(data):
    crc = polynomial_mod(int.from_bytes(b'\xa2' + data, 'big'), 0x163)
    return data + bytes([reduce(xor, data, 0xa9), crc])


def checked(data):
    n = reduce(xor, (int(c, 16) for c in data.hex()), 15)
    return bytes([data[0] | n << 4]) + data[1:]


def restart(index, time, channels, bad_crc=False):
    sync = [0x31ea, 0x31eb, 0x31eb, 0x31ec][index]
    fields = (f'{sync:014b}{time:016b}0000{channels-1:04b}{channels-1:04b}' +
              '0' * 71 + ''.join(f'{n:06b}' for n in range(channels)))
    crc = polynomial_mod(int(fields, 2), 0x11d) ^ bad_crc
    bits = '11' + fields + f'{crc:08b}' + '01'
    bits += '0' * (-len(bits) % 16)
    return int(bits, 2).to_bytes(len(bits) // 8, 'big')


MIXED = '2f9ed3880c82'
BED = '2f9ef08bfe00'
DYNAMIC = '1f9ebc00'
ISF = '1f9e9120'
SMPTE_TIMESTAMP = bytes.fromhex('01100012003400560007000a00000000')


def major(meaning=MIXED, info=0xfc, ext=3, count=4, rate=0):
    header = (bytes.fromhex('f8726fba') + bytes([rate << 4]) +
              bytes.fromhex('07800fb752000000008c7f') + bytes([count << 4 | ext, info]) +
              bytes(7) + bytes([bool(meaning)]) + bytes.fromhex(meaning))
    return header + word(polynomial_mod(int.from_bytes(header, 'big'), 0x1002d))


def unit(header, segments, extra=b'', drc=False, ends=None, input_timing=735):
    directory = bytearray()
    payload = bytearray()
    for index, data in enumerate(segments):
        payload += protected(data)
        pointer = len(payload) // 2 if ends is None else ends[index]
        directory += word((0x2000 if header else 0x6000) | (0x8000 if drc else 0) | pointer)
        if drc:
            directory += word(0x1710 + index)
    size = 4 + len(header) + len(directory) + len(payload) + len(extra)
    prefix = checked(word(size // 2) + word(input_timing) + directory)
    return prefix[:4] + header + prefix[4:] + payload + extra


def four(meaning=MIXED, info=0xfc, ext=3, time=0, rate=0, **kwargs):
    channels = 1 + (int(meaning[4], 16) if len(meaning) > 4 else 0)
    parts = [restart(i, time, n) for i, n in enumerate([2, 6, 8, channels])]
    return unit(major(meaning, info, ext, rate=rate), parts, **kwargs)


def stereo(time=0, rate=0):
    return unit(major('', 0x14, 0, 1, rate), [restart(0, time, 2)])


def object_payload(updates, offset='0101', alternates=(0,)):
    # OAMD v0, LFE and two dynamic objects. Offset index 1 selects 16 samples.
    bits = '00' + '00010' + '11' + '1' + f'{len(alternates):04b}'
    timing = offset + f'{len(updates)-1:03b}'
    timing += ''.join(f'{factor:06b}' + ramp for factor, ramp, _ in updates) + '1'
    states = ''
    for column in range(3):
        for block, (_, _, active) in enumerate(updates):
            if column not in active:
                states += '10'  # Inactive, no additional data.
                continue
            states += '0' + ('01' if block else '') + '001'  # Full, 0 dB, default priority.
            if column:
                states += ('010' if block else '') + '011111011111100000'  # Room centre.
                states += '00010000'  # All zones, point, room, snap off.
            states += '0'
    for alternate in alternates:
        body = f'{alternate:04b}0' + timing + states
        body += '0' * (-len(body) % 8)
        assert len(body) <= 16 * 8  # Single length group.
        bits += '0001' + f'{len(body)//8-1:04b}0' + body
    bits += '0' * (-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits) // 8, 'big').hex()


class TruehdTests(unittest.TestCase):
    def probe(self, data, *args, error=None, offset=0, oamd=None, code=1):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'test vector.thd'
            path.write_bytes(data)
            cmd = [*EXE, *args]
            if oamd is not None:
                reference = path.with_suffix('.bin')
                reference.write_bytes(bytes.fromhex(oamd))
                cmd.extend(['--oamd', str(reference)])
            result = subprocess.run([*cmd, str(path)], capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0 if error is None else code, result.stderr)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        if error is not None:
            self.assertNotIn('summary', [row['type'] for row in rows])
            self.assertNotIn('external_oamd_update', [row['type'] for row in rows])
            if code == 1:
                self.assertIn(f'byte {offset}: {error}', result.stderr)
        else:
            self.assertEqual(rows[-1]['bytes'], len(data))
        return rows

    def test_fourth_dependencies_and_roles(self):
        for info, ext, masks in [(0xc8, 0, [1, 2, 4, 8]), (0xc8, 1, [1, 2, 4, 12]),
                                 (0xe8, 2, [1, 2, 6, 14]), (0xfc, 3, [1, 3, 7, 15])]:
            row, summary = self.probe(four(MIXED, info, ext), '--require-dynamic')
            self.assertEqual(row['presentation_masks'], masks)
            self.assertEqual(row['dynamic_count'], 2)
            self.assertEqual(row['fourth_slots'], 'C LFE M1 M2 M3 M4 M5 M6 M7 U1 U2 U3 Obj1 Obj2'.split())
            self.assertEqual(summary['nominal_samples'], 40)
        bed, _ = self.probe(four(BED), '--require-fourth')
        self.assertEqual(bed['fourth_slots'], 'L R C LFE Ls Rs Lb Rb Tfl Tfr Tsl Tsr Tbl Tbr Lw Rw'.split())
        self.assertEqual(bed['dynamic_count'], 0)
        self.probe(four(BED), '--require-dynamic', error='no_dynamic_objects')
        self.probe(stereo(), '--require-fourth', error='missing_fourth_presentation')
        self.probe(four() + stereo(40), '--require-fourth', error='missing_fourth_presentation',
                   offset=len(four()))

    def test_oamd_slot_identity(self):
        # C + LFE, 10 ISF and two dynamic slots. Swap just the bed for L + R.
        self.probe(four(MIXED), oamd='1a71019040')
        self.probe(four(MIXED), oamd='1a71005040', error='oamd_slot_mismatch')
        row, summary = self.probe(four(DYNAMIC), oamd='1780')
        self.assertTrue(summary['oamd_slots_checked'])
        self.assertEqual(row['fourth_slots'], ['LFE'] + [f'Obj{i}' for i in range(1, 12)])
        row, _ = self.probe(four(ISF), oamd='122400')
        self.assertEqual(row['fourth_slots'], 'M1 M2 M3 M4 M5 M6 M7 U1 U2 U3'.split())
        # Same column counts; no LFE on the first, dynamics in place of ISF on the second.
        self.probe(four('1f9eb800'), oamd='1780', error='oamd_slot_mismatch')
        self.probe(four('1f9e9800'), oamd='122400', error='oamd_slot_mismatch')
        self.probe(four(), oamd='17', error=True, code=2)
        self.probe(four(DYNAMIC) + four('1f9eb800', time=40), oamd='1780',
                   error='oamd_slot_mismatch', offset=len(four(DYNAMIC)))
        # The same three speakers in one L/R/C bed, two beds C then L/R,
        # and an unverified nonstandard assignment respectively.
        lrc = four('2f9e20880600')
        self.probe(lrc, oamd='041100c0')
        self.probe(lrc, oamd='041420120080', error='oamd_slot_mismatch')
        self.probe(lrc, oamd='0410000380', error=True, code=2)

    def test_external_oamd_updates(self):
        # AU 1 is a minor sync at 3040. The updates land in AUs 2 and 3.
        # Ramp index 1 selects 64 samples, followed by an instant change.
        minor = unit(b'', [bytes(2)] * 4)
        data = four('1f9e2c00', time=3000) + minor * 3
        payload = object_payload([(1, '1110001', [0, 2]), (3, '00', [1])])
        major_row, first, second, _ = self.probe(
            data, '--anchor-au', '1', '--sample-offset', '7', oamd=payload)
        self.assertEqual(major_row['fourth_slots'], ['LFE', 'Obj1', 'Obj2'])
        self.assertEqual(first, dict(type='external_oamd_update', anchor_au=1, anchor_sample=3040,
                                     sample_offset=7, oamd_sample_offset=16, block_offset_factor=1,
                                     update_index=0, begin_sample=3095, end_sample=3159, ramp_samples=64,
                                     target_au=2, active_columns=[0, 2]))
        self.assertEqual(second, dict(first, block_offset_factor=3, update_index=1, begin_sample=3159,
                                      end_sample=3159, ramp_samples=0, target_au=3, active_columns=[1]))

    def test_external_oamd_clock_wrap_and_boundaries(self):
        data = four('1f9e2c00', time=65520) + four('1f9e2c00', time=24)
        payload = object_payload([(0, '10', [1])], offset='00')
        for anchor, shift, target, sample in [(0, 0, 0, 65520), (0, 40, 1, 65560), (1, 39, 1, 65599)]:
            *_, event, _ = self.probe(data, '--anchor-au', str(anchor), '--sample-offset', str(shift),
                                      oamd=payload)
            self.assertEqual((event['target_au'], event['begin_sample'], event['end_sample']),
                             (target, sample, sample + 1536))
        for anchor, shift, reason in [(2, 0, 'missing_anchor_au'), (0, 80, 'oamd_update_out_of_range'),
                                      (1, 2**64-1, 'oamd_time_overflow'), (1, 2**64-65561, 'oamd_time_overflow')]:
            self.probe(data, '--anchor-au', str(anchor), '--sample-offset', str(shift),
                       oamd=payload, error=reason, offset=len(data))

    def test_external_oamd_requires_identifiable_times_and_columns(self):
        args = ['--anchor-au', '0', '--sample-offset', '0']
        data = four('1f9e2c00')
        update = (0, '00', [2])
        payload = object_payload([update])
        for bad_args in (args[:2], args[2:], args + args[:2], [*args[:3], '-1'],
                         [*args[:3], str(2**64)], ['--anchor-au', '0x1', *args[2:]]):
            self.probe(data, *bad_args, oamd=payload, error=True, code=2)
        self.probe(data, *args, error=True, code=2)
        for malformed in ('0580', object_payload([update], alternates=(1,)),
                          object_payload([update], alternates=(0, 0)),
                          object_payload([update], alternates=(0, 1)),
                          object_payload([update], offset='11'), object_payload([update, update])):
            self.probe(data, *args, oamd=malformed, error=True, code=2)
        self.probe(stereo(), *args, oamd=payload, error='missing_fourth_presentation')
        self.probe(four('1f9e2c00', rate=2), *args, oamd=payload, error='unsupported_oamd_rate')
        self.probe(data + four('1f9e2800', time=40), *args, oamd=payload,
                   error='oamd_slot_mismatch', offset=len(data))
        # Only the second update falls outside the stream. Report neither one.
        two = object_payload([update, (1, '00', [])])
        self.probe(data, *args, oamd=two, error='oamd_update_out_of_range', offset=len(data))

    def test_96khz_external_oamd_anchor_uses_pcm_samples(self):
        data = four('1f9e2c00', rate=1, time=65520) + unit(b'', [bytes(2)] * 4) * 2
        payload = object_payload([(1, '1110001', [0, 2])])
        args = ['--anchor-au', '0', '--sample-offset']
        # Inner 16 + 32 ticks take 96 samples. The caller's offset is already in PCM.
        for shift, target in [(63, 1), (64, 2), (143, 2)]:
            _, event, _ = self.probe(data, *args, str(shift), oamd=payload)
            self.assertEqual((event['sample_rate'], event['oamd_rate']), (96000, 48000))
            self.assertEqual((event['sample_offset'], event['sample_offset_pcm']), (shift, shift))
            self.assertEqual((event['oamd_sample_offset'], event['block_offset_factor']), (16, 1))
            self.assertEqual((event['oamd_ramp_samples'], event['ramp_samples']), (64, 128))
            self.assertEqual((event['target_au'], event['begin_sample'], event['end_sample']),
                             (target, 65520 + shift + 96, 65520 + shift + 224))
        for shift, error in [(144, 'oamd_update_out_of_range'), (2**64 - 65520 - 200, 'oamd_time_overflow')]:
            self.probe(data, *args, str(shift), oamd=payload, error=error, offset=len(data))

    def test_96khz_embedded_oamd_timing(self):
        from truehd_native_rate import motion96

        # Restart time wraps in the second AU. The first onset uses OAMD
        # offset 16, the next uses block factor 1. Both ramps span 64 ticks.
        args = ['--embedded-oamd', '--require-dynamic']
        _, first, left, second, right, summary = self.probe(motion96(), *args)
        self.assertEqual(summary['unresolved_evolution_payloads'], 0)
        self.assertEqual((first['evolution_clock'], second['evolution_clock']), ('unambiguous',) * 2)
        self.assertEqual((left['begin_sample'], left['end_sample'], left['active_columns']),
                         (65552, 65680, [0, 1]))
        self.assertEqual((right['begin_sample'], right['end_sample'], right['active_columns']),
                         (65664, 65792, [2]))
        for clock, durations, offsets in [('pcm', (148, 149), (7, 11)), ('metadata-48k', (76, 69), (14, 22))]:
            data = motion96((7, 11), durations=durations, ramp_ticks=8)
            _, first, left, second, right, summary = self.probe(data, *args, '--evolution-clock', clock)
            self.assertEqual(summary['unresolved_evolution_payloads'], 0)
            self.assertEqual((first['duration'], second['duration']), durations)
            self.assertEqual((first['sample_offset'], second['sample_offset']), (7, 11))
            self.assertEqual((left['sample_offset'], right['sample_offset']), (7, 11))
            self.assertEqual((left['sample_offset_pcm'], right['sample_offset_pcm']), offsets)
            self.assertEqual((first['evolution_clock'], second['evolution_clock']), (clock, clock))
            self.assertEqual((first['duration_pcm'], second['duration_pcm']),
                             (144 + offsets[1] - offsets[0], 160 - offsets[1]))
            self.assertEqual((left['begin_sample'], right['begin_sample']),
                             (65552 + offsets[0], 65664 + offsets[1]))
            self.assertEqual((left['end_sample'], right['end_sample']),
                             (65568 + offsets[0], 65680 + offsets[1]))
            self.assertEqual((first['coverage_end_sample'], second['coverage_end_sample']),
                             (right['begin_sample'], 65760))
            self.assertEqual(right['target_au'], 1 if clock == 'pcm' else 2)
        late = motion96((0, 48))
        self.probe(late, *args, '--evolution-clock', 'pcm')
        self.probe(late, *args, '--evolution-clock', 'metadata-48k', error='oamd_update_out_of_range',
                   offset=len(late))

    def test_96khz_unresolved_evolution_clock(self):
        from truehd_native_rate import motion96

        for offset, duration in [(7, None), (0, 80), (0, 0)]:
            data = motion96((0, offset), durations=(None, duration))
            _, _, event, raw, summary = self.probe(data, '--embedded-oamd', '--require-fourth')
            self.assertEqual(event['begin_sample'], 65552)
            self.assertEqual((summary['embedded_oamd_payloads'], summary['unresolved_evolution_payloads']), (2, 1))
            self.assertEqual((raw['sample_offset'], raw['duration']), (offset, duration))
            self.assertEqual(raw['evolution_clock'], 'unresolved')
            self.assertIsNone(raw['sample_offset_pcm'])
            self.assertIsNone(raw['duration_pcm'])
            self.assertIsNone(raw['coverage_end_sample'])

    def test_evolution_clock_scope(self):
        from truehd_fourth import THREE, evolution, fourth

        payload = object_payload([(0, '00', [2])], offset='00')
        data = fourth(THREE, 0, extra=evolution(bytes.fromhex(payload), 7, duration=33))
        original = self.probe(data, '--embedded-oamd')
        for value in ('pcm', 'metadata-48k'):
            option = ['--evolution-clock', value]
            self.assertEqual(self.probe(data, '--embedded-oamd', *option), original)
            self.probe(data, *option, error=True, code=2)
            self.probe(data, *option, '--anchor-au', '0', '--sample-offset', '0',
                       oamd=payload, error=True, code=2)
            self.probe(data, '--embedded-oamd', *option, *option, error=True, code=2)
        self.probe(data, '--embedded-oamd', '--evolution-clock', 'auto', error=True, code=2)
        # The convention alone cannot supply a missing offset.
        extra = evolution(bytes.fromhex(payload), None, duration=40, frame_aligned=True)
        _, raw, _ = self.probe(fourth(THREE, 0, rate=1, extra=extra), '--embedded-oamd',
                               '--evolution-clock', 'metadata-48k')
        self.assertEqual(raw['duration_pcm'], 80)
        self.assertIsNone(raw['sample_offset_pcm'])
        self.assertIsNone(raw['coverage_end_sample'])

    def test_rings_and_lfe(self):
        for meaning, names in [
                ('1f9ea194', 'LFE M1 M2 M3 M4 M5 M6 M7 U1 U2 U3'),
                ('1f9ed130', 'M1 M2 M3 M4 M5 M6 M7 M8 M9 U1 U2 U3 U4 U5'),
                ('1f9ee140', 'M1 M2 M3 M4 M5 M6 M7 U1 U2 U3 U4 U5 L1 L2 L3'),
                ('1f9e2c00', 'LFE Obj1 Obj2'),
                ('2f9e108c0800', 'LFE LFE2')]:
            self.assertEqual(self.probe(four(meaning))[0]['fourth_slots'], names.split())

    def test_directory_and_output_clock(self):
        extension = checked(word(2)) + bytes.fromhex('010203a9')
        a = four(time=65520, drc=True, extra=extension)
        b = unit(b'', [bytes(n) for n in (2, 6, 8, 10)], bytes(4))
        c = stereo(304)
        first, minor, *_, last, summary = self.probe(a + b * 7 + c, '--units')
        self.assertEqual(first['extra_bytes'], len(extension))
        self.assertEqual(minor['extra_bytes'], 0)
        self.assertEqual(minor['segment_bytes'], [2, 6, 8, 10])
        self.assertEqual(last['presentation_masks'], [1, 1, 1, 0])
        self.assertEqual(last['fourth_slots'], [])
        self.assertEqual([r['output_sample'] for r in (first, minor, last)], [65520, 65560, 65840])
        self.assertEqual(last['offset'], len(a + b * 7))
        self.assertEqual(summary['access_units'], 9)
        self.assertEqual(summary['major_syncs'], 2)
        self.probe(a + b + stereo(65), error='discontinuous_output_timing', offset=len(a + b))
        self.probe(unit(major(), [restart(i, i, 2) for i in range(4)]),
                   error='discontinuous_output_timing')
        self.probe(b, error='requires_fba_major')

    def test_rates_and_file_structure(self):
        prefix = SMPTE_TIMESTAMP
        for code, hz, frames in [(0, 48000, 40), (1, 96000, 80), (2, 192000, 160),
                                 (8, 44100, 40), (9, 88200, 80), (10, 176400, 160)]:
            a = stereo(rate=code)
            stamp, first, last, summary = self.probe(prefix + a + stereo(frames, code))
            self.assertEqual(stamp['raw'], prefix.hex())
            self.assertEqual(first['offset'], 16)
            self.assertEqual(last['offset'], 16 + len(a))
            self.assertEqual(last['output_sample'], frames)
            self.assertEqual(summary['sample_rate'], hz)
            self.assertEqual(summary['nominal_samples'], 2 * frames)
        self.probe(stereo(rate=3), error='reserved_sample_rate')
        self.probe(stereo() + stereo(40, 8), error='sample_rate_changed', offset=len(stereo()))
        self.probe(prefix[:13], error='short_timestamp')
        self.probe(prefix, error='empty_stream', offset=16)
        self.probe(prefix + stereo()[:-1], error='truncated_unit', offset=16)
        b = unit(b'', [bytes(4)])
        self.probe(stereo() + b * 127 + stereo(5120))
        self.probe(stereo() + b * 128, error='missing_major_sync', offset=len(stereo() + b * 127))
        self.probe(stereo() + b + stereo(80), error='short_major_interval', offset=len(stereo() + b))

    def test_full_size_and_timestamp_collision(self):
        audio = restart(0, 0, 2)
        for size in (544, 8190):
            # A raw 272-word AU can start with the same word as a timestamp.
            header = major('', 0x14, 0, 1)
            data = unit(header, [audio], bytes(size - len(stereo())), input_timing=728)
            if size == 544:
                self.assertEqual(data[:2], word(0x0110))
                stamp, first, summary = self.probe(SMPTE_TIMESTAMP + data)
                self.assertEqual((stamp['raw'], first['offset'], summary['bytes']),
                                 (SMPTE_TIMESTAMP.hex(), 16, 16 + size))
            row, _ = self.probe(data)
            self.assertEqual(row['bytes'], size)
            self.assertEqual(row['offset'], 0)

    def test_integrity(self):
        # An unprotected minor segment has no parity/CRC trailer to strip.
        minor = checked(word(4) + word(775) + word(0x4001)) + bytes.fromhex('1234')
        self.assertEqual(self.probe(stereo() + minor, '--units')[1]['segment_bytes'], [2])
        for index, error in [(0, 'check_nibble'), (14, 'major_crc'), (-2, 'substream_parity'),
                             (-1, 'substream_crc')]:
            corrupted = bytearray(four())
            corrupted[index] ^= 0x10
            self.probe(corrupted, error=error)
        self.probe(unit(major('', 0x14, 0, 1), [restart(0, 0, 2, True)]), error='restart_crc')
        self.probe(unit(major('', 0x14, 0, 1), [restart(3, 0, 2)]), error='bad_restart_sync')
        self.probe(unit(major('', 0x14, 0, 1), [restart(0, 0, 2)[:16]]), error='short_restart')
        self.probe(four(extra=checked(word(2)) + bytes(4)), error='extra_parity')
        self.probe(four(extra=checked(word(1)) + bytes(4)), error='extra_length')
        self.probe(four(ends=[1, 1, 2, 3]), error='bad_substream_extent')
        self.probe(four(ends=[4095] * 4), error='bad_substream_extent')
        self.probe(stereo() + four()[:-1], error='truncated_unit', offset=len(stereo()))
        self.probe(b'', error='empty_stream')
        self.probe(bytes(2), error='invalid_length')

    def test_invalid_declarations(self):
        for meaning, error in [('', 'short_channel_meaning'), ('0f9e', 'short_channel_meaning'),
                               ('1f9ed388', 'short_channel_meaning'), ('1f9ea150', 'reserved_isf'),
                               ('1f9e9200', 'invalid_channel_types'), ('1f9ea120', 'channel_count_mismatch'),
                               ('1f9f0800', 'invalid_channel_count')]:
            self.probe(four(meaning), error=error)
        self.probe(four(info=0xc8, ext=3), error='inconsistent_presentation_masks')
        self.probe(unit(major('', 0x3c, 0, 1), [restart(0, 0, 2)]), error='invalid_substream_mask')

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg black-box comparison')
    def test_encoded_files(self):
        cases = [(rate, 0.32, 2) for rate in (44100, 48000, 88200, 96000, 176400, 192000)]
        cases += [(48000, 0.17, 2), (48000, 0.17, 6), (48000, 1.6, 2)]
        tones = [(443, 0.5), (773, 0.4), (553, 0.2), (67, 0.2), (999, 0.4), (1234, 0.2)]
        for rate, duration, channels in cases:
            with self.subTest(rate=rate, seconds=duration, channels=channels), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / 'tones.thd'
                layout = 'stereo' if channels == 2 else '5.1(side)'
                signal = '|'.join(f'sin(2*PI*{hz}*t)*{gain}' for hz, gain in tones[:channels])
                subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i',
                                f'aevalsrc={signal}:s={rate}:d={duration}:c={layout}',
                                '-strict', '-2', '-c:a', 'truehd', '-f', 'truehd', str(path)], check=True)
                reference = json.loads(subprocess.check_output([
                    'ffprobe', '-v', 'error', '-f', 'truehd', '-show_entries',
                    'stream=sample_rate,time_base,channels:packet=pts,pos,size,duration', '-of', 'json', str(path)]))
                stream, = reference['streams']
                self.assertEqual(stream['channels'], channels)
                self.assertEqual(int(stream['sample_rate']), rate)
                scale = rate * Fraction(stream['time_base'])
                rows = self.probe(path.read_bytes(), '--units')
                summary = rows.pop()
                self.assertEqual(summary['sample_rate'], rate)
                self.assertEqual(summary['access_units'], len(reference['packets']))
                self.assertEqual(len(rows), len(reference['packets']))
                for row, packet in zip(rows, reference['packets']):
                    self.assertEqual(row['offset'], int(packet['pos']))
                    self.assertEqual(row['bytes'], int(packet['size']))
                    self.assertEqual(row['output_sample'], packet['pts'] * scale)
                    if row['type'] == 'major':
                        self.assertEqual(row['fourth_slots'], [])
                self.assertEqual(summary['nominal_samples'], sum(p['duration'] for p in reference['packets']) * scale)
                print(f"{rate} Hz / {channels} ch: {len(rows)} AUs")


if __name__ == '__main__':
    EXE = [sys.argv.pop(1)]
    if "--via-ooa" in sys.argv:
        EXE.append("probe")
        sys.argv.remove("--via-ooa")
    if '--ffmpeg' in sys.argv:
        sys.argv.remove('--ffmpeg')
    unittest.main()
