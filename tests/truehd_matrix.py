# SPDX-License-Identifier: Apache-2.0
"""Self-authored FBA vectors for two-substream compatibility presentations."""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from truehd_probe import four, major, polynomial_mod, unit, word


EXPECT_FIR_STATE = os.environ.get('OOA_TEST_EXPERIMENTAL_TRUEHD_FIR_STATE') == '1'


def predictor(coefficients, *, precision=8, scale=0, state=None, state_bits=9, state_scale=0):
    """One filter update with ten-bit signed coefficients."""
    bits = '1' + f'{len(coefficients):04b}'
    if not coefficients:
        return bits
    bits += f'{precision:04b}01010{scale:03b}' + ''.join(f'{v % 1024:010b}' for v in coefficients)
    if state is None:
        return bits + '0'
    bits += f'1{state_bits:04b}{state_scale:04b}'
    if state_bits:
        bits += ''.join(f'{v % (1 << state_bits):0{state_bits}b}' for v in state)
    return bits


def segment(first, residuals, *, steps=(), shifts=(), assignment=(), matrices=(), bypass=('',),
            sync=0x31ea, time=0, check=0, noise=0, lengths=(40,), filters=None, seed=0, dither_shift=0,
            controls=None, second_controls=None, second_shifts=()):
    channels = first + len(residuals)
    steps = steps or (0,) * channels
    shifts = shifts or (0,) * channels
    assignment = assignment or range(channels)

    def shift_fields(values):
        return '1' + ''.join(f'{n % 16:04b}' for n in values) if values else '0'

    bits = '10'  # Parameter update without a restart header.
    if time is not None:
        fields = f'{sync:014b}{time:016b}{first:04b}' + f'{channels-1:04b}' * 2
        max_shift = max(0, *shifts, *second_shifts)
        fields += f'{dither_shift:04b}{seed:023b}{max_shift:04b}{8+max(steps[first:]):05b}' + '11000' * 2
        fields += f'0{check:08b}' + '0' * 16 + ''.join(f'{dest:06b}' for dest in assignment)
        crc = polynomial_mod(int(fields, 2), 0x11d)
        bits = '11' + fields + f'{crc:08b}'
    bits += '01' + f'{lengths[0]:09b}'
    if matrices:
        controls = f'{len(matrices):04b}'
    for target, fraction, has_bypass, numerators in matrices:
        controls += f'{target:04b}{fraction:04b}{has_bypass:01b}'
        width = fraction + 2
        for source in range(channels + (2 if sync == 0x31ea else 0)):
            if source in numerators:
                value = numerators[source] % (1 << width)
                controls += '1' + f'{value:0{width}b}'
            else:
                controls += '0'
        if sync == 0x31eb:
            controls += f'{noise:04b}'
    bits += '1' + controls if controls is not None else '0'
    bits += shift_fields(shifts)
    bits += '1' + ''.join(f'{n:04b}' for n in steps)

    # Book 0, no offset. Eight raw bits per coded channel.
    filters = filters or {}
    samples = ''.join(f'{x+128:08b}' for x in residuals)
    for block, length in enumerate(lengths):
        if block:
            bits += '01001' + f'{length:09b}'
            bits += '1' + second_controls if second_controls is not None else '0'
            bits += shift_fields(second_shifts) + '0'
        for column in range(first, channels):
            if block and (block, column) not in filters:
                bits += '0'
                continue
            fir, iir = filters.get((block, column), ('0', '0'))
            bits += '1' + fir + iir + '000' + f'{8+steps[column]:05b}'
        bits += ''.join(bypass[i % len(bypass)] + samples for i in range(length))
    bits += '1'
    bits += '0' * (-len(bits) % 16)
    return int(bits, 2).to_bytes(len(bits) // 8, 'big')


def six_channel(groups, row, mask=3, time=0, *, copy_groups=None):
    """A six-channel presentation and its copy, sharing both or only the upper substream."""
    base = bytearray(major('', mask << 4 | mask << 2, 0, 2)[:-2])
    if copy_groups is None:
        copy_groups = groups
    base[5:8] = (groups << 15 | copy_groups).to_bytes(3, 'big')
    header = base + word(polynomial_mod(int.from_bytes(base, 'big'), 0x1002d))
    first = 2 if mask == 3 else 0
    low = segment(0, row[:2] if first else (-1, -2), time=time)
    high = segment(first, row[first:], sync=0x31eb, time=time)
    return unit(header, [low, high], input_timing=(time - 40) % 65536)


def rate_vector(code, size):
    """One full AU and one trimmed AU, with expected interleaved 5.1 samples."""
    # Eight seeds of +3, then a unit predictor across the AU boundary.
    stereo = segment(0, (3, -4), lengths=(8, size - 8), filters={(1, 0): (predictor([256]), '0')})
    matrix = [(4, 1, 0, {0: -1, 4: 2})]
    surround = segment(2, (-5, 6, 7, -8), matrices=matrix, lengths=(size,))
    data = unit(major('', 0x3c, 0, 2, code), [stereo, surround], input_timing=65536 - size)
    # Only the first frame of the minor AU survives the shared terminator.
    trim = word(0xd234) + word(0xe000 + size - 1)
    data += unit(b'', [segment(0, (3, -4), time=None, lengths=(size,)) + trim,
                       segment(2, (-5, 6, 7, -8), time=None, lengths=(size,)) + trim],
                 input_timing=0)
    left = [3 * max(1, i - 6) for i in range(size + 1)]
    return data, [(x, -4, -5, 6, (14 - x) // 2, -8) for x in left]


class TruehdMatrixTests(unittest.TestCase):
    def reject(self, data, reason):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'invalid.thd'
            source.write_bytes(data)
            output = source.with_suffix('.s24le')
            result = subprocess.run([EXE, source, output], capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn(reason, result.stderr)
            self.assertFalse(output.exists())

    def test_six_channel_beds(self):
        # Distinct values identify each role in the packed s24le output.
        for groups, order in [(1, 'FL FR'), (3, 'FL FR FC'), (5, 'FL FR LFE'), (7, 'FL FR FC LFE'),
                              (9, 'FL FR SL SR'), (11, 'FL FR FC SL SR'), (13, 'FL FR LFE SL SR'),
                              (15, 'FL FR FC LFE SL SR'), (17, 'FL FR TFL TFR'), (19, 'FL FR FC TFL TFR'),
                              (21, 'FL FR LFE TFL TFR'), (23, 'FL FR FC LFE TFL TFR'),
                              (25, 'FL FR SL SR TFL TFR')]:
            row = tuple('FL FR FC LFE SL SR TFL TFR'.split().index(role) + 1 for role in order.split())
            pcm = b''.join(v.to_bytes(3, 'little') for v in row) * 40
            for mask in ((2,) if groups == 1 else (2, 3)):
                with self.subTest(groups=groups, mask=mask), tempfile.TemporaryDirectory() as tmp:
                    source = Path(tmp) / 'bed.thd'
                    output = source.with_suffix('.s24le')
                    source.write_bytes(six_channel(groups, row, mask))
                    summary = subprocess.check_output([EXE, source, output], text=True)
                    self.assertEqual(summary.strip().split(', ')[-1], order)
                    self.assertEqual(output.read_bytes(), pcm)

    def test_invalid_six_channel_beds(self):
        # Equal channel counts cannot hide a switch from centre to LFE.
        row = (1, 2, 3)
        self.reject(six_channel(3, row) + six_channel(5, row, time=40), 'layout_changed')
        self.reject(six_channel(7, row), 'inconsistent_layout')
        # The back-centre copy needs its own column. An extra top centre
        # has the same width but lacks the encoder's shared-bed mapping.
        self.reject(six_channel(3, row, copy_groups=0x83), 'inconsistent_layout')
        full = (*row, 4)
        self.reject(six_channel(3, full, copy_groups=0x103), 'inconsistent_layout')
        self.reject(six_channel(3, full, copy_groups=0x83) + six_channel(7, full, time=40), 'layout_changed')
        self.reject(six_channel(5, (*row, 4)), 'unsupported_restart')
        # An L/R pair is required by this profile. Height pairs count towards the six-channel limit.
        self.reject(six_channel(0x0a, row), 'unsupported_layout')
        self.reject(six_channel(0x1b, tuple(range(7))), 'inconsistent_layout')
        self.reject(six_channel(0x0f, row * 2) + six_channel(0x19, row * 2, time=40), 'layout_changed')

    def test_invalid_layout_and_matrix(self):
        stereo = segment(0, (3, 4))
        surround = segment(2, (0, 0, 0, 0))
        header = major('', 0x3c, 0, 2)
        # The copied presentation declares Tfl/Tfr where the source declares Ls/Rs.
        altered = bytearray(header[:-2])
        altered[7] = 23
        conflict = altered + word(polynomial_mod(int.from_bytes(altered, 'big'), 0x1002d))
        self.reject(unit(conflict, [stereo, surround]), 'inconsistent_layout')
        duplicate = segment(2, (0, 0, 0, 0), assignment=(0, 1, 2, 3, 5, 5))
        self.reject(unit(header, [stereo, duplicate]), 'channel_assignment')
        # Noise columns are valid inputs but cannot be a matrix target.
        bad = segment(2, (0, 0, 0, 0), matrices=[(6, 0, 0, {0: 1})])
        self.reject(unit(header, [stereo, bad]), 'invalid_matrix')
        self.reject(four(), 'unsupported_presentation')

    def test_block_total_per_substream(self):
        header = major('', 0x3c, 0, 2, rate=1)  # 96 kHz, 80 frames per AU
        stereo = segment(0, (3, 4), lengths=(80,))
        for lengths, reason in [((40,), 'incomplete_frame'), ((8, 73), 'bad_block_size')]:
            surround = segment(2, (0, 0, 0, 0), lengths=lengths)
            self.reject(unit(header, [stereo, surround]), reason)

    def test_invalid_tail_and_output_lifecycle(self):
        stereo = segment(0, (3, 4))
        surround = segment(2, (0, 0, 0, 0))
        header = major('', 0x3c, 0, 2)
        trim = bytes.fromhex('d234e005')
        self.reject(unit(header, [stereo + trim, surround]), 'inconsistent_tail')
        self.reject(unit(header, [stereo + bytes.fromhex('d234e028'), surround]), 'bad_tail')
        self.reject(unit(header, [stereo + bytes.fromhex('d234d235'), surround]), 'bad_tail')
        self.reject(unit(header, [stereo + bytes.fromhex('d235d234'), surround]), 'bad_terminator')
        data = unit(header, [stereo + trim, surround + trim])
        self.reject(data + data, 'data_after_terminator')
        self.reject(unit(header, [stereo, surround]) + data[:5], 'truncated_unit')
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'keep.thd'
            source.write_bytes(data)
            result = subprocess.run([EXE, source, source], capture_output=True)
            self.assertEqual(result.returncode, 2)
            self.assertEqual(source.read_bytes(), data)

    def compare(self, stereo, surround, expected):
        data = unit(major('', 0x3c, 0, 2), [stereo, surround], input_timing=65536 - 40)
        self.check_pcm(data, expected)

    def check_pcm(self, data, expected):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'matrix.thd'
            source.write_bytes(data)
            output = source.with_suffix('.s24le')
            subprocess.run([EXE, source, output], check=True)
            pcm = output.read_bytes()
        self.assertEqual(len(pcm), len(expected) * 6 * 3)
        for i, want in enumerate(expected):
            row = pcm[i * 18:(i + 1) * 18]
            actual = tuple(int.from_bytes(row[j:j+3], 'little', signed=True) for j in range(0, 18, 3))
            self.assertEqual(actual, want, f'frame {i}')

    def test_rates_and_tail(self):
        for code, size in [(8, 40), (0, 40), (9, 80), (1, 80), (10, 160), (2, 160)]:
            with self.subTest(rate_code=code):
                self.check_pcm(*rate_vector(code, size))

    def test_lower_presentation_and_output_assignment(self):
        # The upper substream consumes the quantized pair (4, 88) before
        # the stereo presentation's matrix, output shifts and permutation.
        stereo = segment(0, (1, 11), steps=(2, 3), shifts=(1, 1), assignment=(1, 0),
                         matrices=[(0, 1, 1, {1: -1})], bypass=('0', '1'))
        surround = segment(2, (21, 31, 41, 51), shifts=(1, 2, 3, 4, 5, 6),
                           assignment=(2, 0, 1, 5, 3, 4))
        self.compare(stereo, surround, [(352, 168, 8, 1312, 3264, 496)] * 40)

    def test_chained_bypass_and_fractional_coefficients(self):
        # First round -11/2 down to a multiple of four. The second row
        # uses the updated value including its bypass bit. The last row
        # is (L + R + C) / 2 + L / 16384, rounded once after summation.
        stereo = segment(0, (1, 11))
        surround = segment(2, (21, 31, 41, 51), steps=(2, 1, 0, 0, 0, 0),
                           shifts=(2, 3, 1, 1, 1, 4), bypass=('00', '01', '10', '11'),
                           matrices=[(0, 1, 1, {1: -1}),
                                     (1, 0, 1, {0: 1, 2: 1}),
                                     (5, 14, 0, {0: 8193, 1: 8192, 2: 8192})])
        self.compare(stereo, surround, [(-32, 96, 42, 62, 82, 192),
                                        (-32, 104, 42, 62, 82, 192),
                                        (-28, 112, 42, 62, 82, 208),
                                        (-28, 120, 42, 62, 82, 224)] * 10)


if __name__ == '__main__':
    EXE = sys.argv.pop(1)
    unittest.main()
