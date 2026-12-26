# SPDX-License-Identifier: Apache-2.0
"""Silent probes and fractional matrix vectors for TrueHD dither."""
import argparse
from fractions import Fraction
from functools import reduce
import math
from operator import xor
from pathlib import Path
import subprocess
import tempfile
import unittest

from truehd_eight import pcm, reference, surround
from truehd_fourth import BED, THREE, fourth, matrix, minor, plain_block
from truehd_matrix import segment
from truehd_probe import major, polynomial_mod, unit


# PCM levels for seed 0x123456 in pool order. A 160-frame 7.1 AU with
# eight scale-7 identity rows exposes all 256 slots (FFmpeg 9.1).
POOL = (72, 59, 16, 30, 26, 28, 33, 52, 15, 3, 51, 79, 15, 31, 49, 66,
        4, 17, 12, 29, 49, 38, 60, 1, 47, 30, 6, 11, 62, 45, -6, 75,
        72, 76, 18, 34, 38, 4, 30, 26, 76, 34, 55, 47, 54, 54, 26, -23,
        18, 10, 21, 8, 55, 46, 40, 89, 13, 47, 29, -10, 33, 40, -8, 82,
        13, 11, 35, 45, 52, 2, 26, 80, 52, 54, 38, 28, 39, -16, 35, 22,
        71, 51, 23, -8, 27, 53, -15, 43, -11, 9, 34, 18, 34, 45, 87, 59,
        61, 19, 42, 83, 16, 74, 53, 2, 9, 29, 66, 39, 49, 13, 8, -19,
        22, 37, 32, 54, -5, -3, 47, -20, 43, 41, 61, 53, 18, 29, 84, 70,
        55, -10, 26, 14, 58, 60, 12, 61, 21, 66, 65, 42, 22, -5, 49, 44,
        37, -23, 24, 43, 4, -1, 35, 92, 34, 12, 4, 52, 27, 92, -3, -17,
        61, 53, 48, 31, 13, 37, 61, 4, 17, 87, 39, 11, -10, 7, 36, 41,
        39, 16, 45, 28, 44, 70, 8, -6, 31, 17, 46, 49, 38, -10, 57, 42,
        81, 9, 74, 71, 23, 32, 27, 27, 18, 73, 2, 11, 14, 20, -25, 14,
        -17, -1, 67, 70, -25, 42, 32, 34, 60, 21, 31, 48, 19, 19, 77, 34,
        13, 54, 56, 62, 74, 9, 78, 3, 34, -12, 10, 63, 23, 48, 3, 13,
        -5, 40, 31, 0, -20, 48, 45, 40, 70, -5, 31, 38, -8, 43, 6, 16)
# The following 48 kHz AU's single-row PCM in playback order.
FOLLOWING = tuple(POOL[64 + (1 + 3*t) % 64] for t in range(40))


def level(row, frame, width=64):
    return POOL[(row + frame * (2 * row + 1)) % width]


class DitherTests(unittest.TestCase):
    def compare(self, data, expected=None, presentation=3):
        with tempfile.TemporaryDirectory() as tmp:
            source, dest = Path(tmp) / 'in.thd', Path(tmp) / 'out.s24le'
            source.write_bytes(data)
            if OPTIONS.reference:
                result = subprocess.check_output([OPTIONS.reference, source, str(presentation)])
                if presentation == 2:
                    # The external tool emits native column order, OOA and
                    # FFmpeg deliver rear before side in the 7.1 PCM file.
                    result = b''.join(result[i:i+12] + result[i+18:i+24] + result[i+12:i+18]
                                      for i in range(0, len(result), 24))
                if expected is None:
                    expected = result
                else:
                    self.assertEqual(result, expected)
            if OPTIONS.ffmpeg and presentation in (1, 2):
                self.assertEqual(reference(data), expected)
            subprocess.run([OPTIONS.decoder, '--presentation', str(presentation), source, dest],
                           check=True, stdout=subprocess.DEVNULL)
            self.assertEqual(dest.read_bytes(), expected)
            return expected

    def test_noise_columns(self):
        # Two rows share the pair. The second uses the first row's bypass,
        # and the register keeps running during the third AU's identity matrix.
        rows = [(0, 2, 1, {0: 3, 6: 2, 7: -1}), (1, 3, 0, {0: -1, 1: 2, 6: 1, 7: 2})]
        identity = [(0, 0, 0, {0: 1}), (1, 0, 0, {1: 1})]
        for shift, lengths in [(0, (40,)), (3, (8, 32)), (9, (8, 8, 24)), (15, (8, 8, 8, 16))]:
            with self.subTest(shift=shift):
                data = b''
                for au in range(4):
                    low = plain_block((1, 7)) if au else segment(0, (1, 7))
                    high = segment(2, (2, 3, 4, 5), seed=0x123456, dither_shift=shift,
                                   time=None if au else 0, lengths=lengths,
                                   matrices=identity if au == 2 else rows,
                                   bypass=('',) if au == 2 else ('0', '1'))
                    data += unit(b'' if au else major('', 0x3c, 0, 2), [low, high],
                                 input_timing=(40 * (au-1)) % 65536)
                expected = []
                for t in range(160):
                    state = polynomial_mod(0x123456 << (16*t), 0x800021)
                    a, b = ((((state >> k) + 128) % 256 - 128) * 2**shift for k in (15, 7))
                    left = (3 + 2*a - b) // 4 + t % 2
                    right = (-left + 14 + a + 2*b) // 8
                    if 80 <= t < 120:
                        left, right = 1, 7
                    expected.append((left, right, 2, 3, 4, 5))
                self.compare(data, pcm(expected), 1)

    def test_all_scales_and_rows(self):
        rows = [(i, 0, 0, 0, {i: 1}) for i in range(16)]
        controls = matrix(rows, scales=range(16), channels=16)
        for rate, size, width in ((0, 40, 64), (1, 80, 128)):
            with self.subTest(rate_code=rate):
                data = fourth(BED, 0, rate=rate, seed=0x123456, controls=controls,
                              values=[0]*16, lengths=(8, size - 8))
                self.compare(data, pcm([0] + [(level(16-i, t, width) * 2**i) // 128 for i in range(1, 16)]
                                       for t in range(size)))

    def test_compatibility(self):
        matrices = [(i, 0, 0, {i: 1}) for i in range(8)]
        values = (10, 20, 30, 40, 50, 60, 70, 80)
        order = (0, 1, 2, 3, 6, 7, 4, 5)
        for code, size, width in [(0, 40, 64), (8, 40, 64), (1, 80, 128),
                                  (9, 80, 128), (2, 160, 256), (10, 160, 256)]:
            with self.subTest(rate_code=code):
                # Run the register backwards by one AU. The first AU has no
                # matrix, but its pool must advance the seed to 0x123456.
                seed = 0x123456
                for _ in range(8 * width):
                    seed = (seed ^ (0x800021 if seed & 1 else 0)) >> 1
                data = surround(4, rate=code, seed=seed)
                low = segment(0, (-1, -2), time=None, lengths=(size,))
                middle = segment(2, (-3, -4, -5, -6), time=None, lengths=(size,))
                high = segment(0, values, sync=0x31eb, time=None, matrices=matrices, noise=7,
                               lengths=(13, size - 13))
                data += unit(b'', [low, middle, high], input_timing=0)
                expected = [[values[i] for i in order]] * size
                expected += [[values[i] + level(8-i, t, width) for i in order] for t in range(size)]
                self.compare(data, pcm(expected), 2)

    def test_interpolation_rounding_and_bypass(self):
        rows = [(2, 3, 0, 2, {0: 3}), (1, 2, 0, 0, {2: -3})]
        controls = matrix(rows, [-3, 0], precision=1, scales=[1, 3])
        for rate, size, width, denominator in ((0, 40, 64, 32768), (1, 80, 128, 65536)):
            with self.subTest(rate_code=rate):
                data = fourth(THREE, 0, rate=rate, values=[-61, 22, 0], controls=controls, seed=0x123456,
                              dither_shift=13, steps=(0, 0, 2), lengths=(16, size - 16),
                              bypass=('00', '01', '10', '11'))
                expected = []
                for t in range(size):
                    # 183 / 16 floors to 11 before interpolation. Add dither before
                    # quantizing to multiples of 4. The second row sees the bypass.
                    a = Fraction(-183, 8) + Fraction(11*819*t, denominator) + Fraction(level(2, t, width), 64)
                    third = a // 4 * 4 + t % 4
                    second = (-12*third + level(1, t, width)) // 16
                    expected.append((-61, second, third))
                self.compare(data, pcm(expected))

    def test_high_precision_delta(self):
        # Signed field extrema, a negative delta dot product, and a fractional
        # AU endpoint carried into the next unit before target quantization.
        values = (-63, 81, 0)
        x, y = -63 * 1024, 81
        for frac, shift, dp in [(15, -1, 0), (14, 0, 3), (14, -1, 3), (15, -1, 2), (15, -1, 3)]:
            base = 2 << frac
            scale = Fraction(2) ** (shift - frac)
            initial = (-x * base + y * (base-1)) * scale
            rows = [(2, frac, shift, 0, {0: -base, 1: base-1})]
            for bits in (1, 15):
                with self.subTest(frac=frac, shift=shift, dp=dp, bits=bits):
                    delta = [(1 << bits)-1, -(1 << bits)]
                    step = (x * delta[0] + y * delta[1]) * scale / (1 << dp)
                    controls = matrix(rows, delta, dp, scales=[3], delta_bits=bits)
                    data = fourth(THREE, 0, seed=0x123456, values=values, controls=controls,
                                  steps=(10, 0, 2), lengths=(8, 32))
                    data += minor(1, values, resize=True)
                    expected = []
                    for au in range(2):
                        for t in range(40):
                            noise = FOLLOWING[t] if au else level(1, t)
                            value = initial + au * step + math.floor(step) * Fraction(t*819, 32768)
                            expected.append((x, y, (value + Fraction(noise, 16)) // 4 * 4))
                    self.compare(data, pcm(expected))

    def test_activation_reuse_disable_and_restart(self):
        # 512 register steps advance 0x299eb0 to 0x123456 during the unmatrixed AU.
        values = (16, -3, 2)
        on = matrix([(2, 3, 0, 0, {0: 4})], scales=[7])
        off = matrix([(2, 3, 0, 0, {0: -1})])
        data = fourth(THREE, 0, seed=0x299eb0, values=values)
        data += minor(1, values, change=on)
        data += minor(2, values, change='10' + '00011' + '0')  # Replace only the numerator.
        data += minor(3, values, change=off)
        data += b''.join(minor(i, values) for i in range(4, 8))
        third = [2]*40 + [8 + level(1, t) for t in range(40)] + [6 + v for v in FOLLOWING] + [-2]*200
        # Constant columns 0 and 1 cancel from the restart check.
        check = reduce(xor, (b for x in third for b in ((x & 0xffffff) * 4).to_bytes(4, 'little')))
        data += fourth(THREE, 0, time=320, check=check, seed=0, controls=on, values=values)
        self.compare(data, pcm((16, -3, x) for x in third + [38]*40))

    def test_measure(self):
        if not OPTIONS.measure:
            self.skipTest('optional external measurement of all 256 levels')
        levels = []
        controls = matrix([(0, 0, 0, 0, {0: 1})], scales=[7])
        for i in range(256):
            # The first sample of the last matrix row takes seed bits 7..14.
            data = fourth(THREE, 0, seed=i*128, values=[0]*3, controls=controls)
            samples = self.compare(data)
            levels.append(int.from_bytes(samples[:3], 'little', signed=True))
            compat = surround(4, matrices=[(0, 0, 0, {0: 0})], seed=i*128, noise=7)
            base = self.compare(compat, presentation=2)
            self.assertEqual([base[t:t+3] for t in range(0, len(base), 24)],
                             [samples[t:t+3] for t in range(0, len(samples), 9)])
        # Recover the offline pool directly from the 256 measured levels.
        # Integer long division performs the entire register advance at once.
        values = []
        for i in range(len(POOL) // 2):
            seed = polynomial_mod(0x123456 << (16*i), 0x800021)
            values.extend((levels[seed >> 15], levels[(seed >> 7) & 255]))
        self.assertEqual(tuple(values), POOL)
        for i in range(0, 256, 16):
            print(', '.join(f'{n:3d}' for n in levels[i:i+16]))


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('decoder')
    parser.add_argument('--reference', help='external decoder taking file path and presentation index')
    parser.add_argument('--ffmpeg', action='store_true', help='also compare 5.1 and 7.1 PCM with FFmpeg')
    parser.add_argument('--measure', action='store_true', help='measure all levels with --reference')
    OPTIONS = parser.parse_args()
    if OPTIONS.measure and not OPTIONS.reference:
        parser.error('--measure requires --reference')
    unittest.main(argv=[__file__])
