# SPDX-License-Identifier: Apache-2.0
"""Self-authored FBA presentation 3, including in-band Evolution and OAMD."""
import argparse
from fractions import Fraction
from functools import reduce
import json
import math
from operator import xor
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

from truehd_eight import bits, encoded_parts, pack, pcm, surround
from truehd_matrix import EXPECT_FIR_STATE, predictor, segment
from truehd_probe import BED, DYNAMIC, MIXED, checked, major, object_payload, polynomial_mod, unit, word


THREE = '1f9e2c00'  # LFE and two dynamic signals.


def header(meaning, extension, evolution=True, *, rate=0):
    info = (0xc8, 0xc8, 0xe8, 0xfc)[extension]
    data = bytearray(major(meaning, info, extension, rate=rate)[:-2])
    data[6:8] = word(0x804f)
    data[10:12] = word(0x1000 if evolution else 0)
    return data + word(polynomial_mod(int.from_bytes(data, 'big'), 0x1002d))


def evolution(payload, offset=7, *, repeat=1, size=None, primary=True, padding=b'', duration=None,
              frame_aligned=None, group=None, codec_data=None, duplicate_flags=0):
    config = '0' if offset is None else f'1{offset:011b}0'
    if duration is None:
        config += '0'
    elif duration < 2048:
        config += f'1{duration:011b}0'
    else:  # variable_bits(11) with one continuation group.
        config += f'1{(duration >> 11) - 1:011b}1{duration & 2047:011b}0'
    config += '0' if group is None else f'1{group:02b}0'
    config += '0' if codec_data is None else f'1{codec_data:08b}'
    if frame_aligned is None:
        config += '1'  # discard_unknown
    else:
        if offset is not None:
            raise ValueError('frame_aligned requires an omitted offset')
        # With alignment, two duplicate flags, priority and processing permissions follow.
        config += f'01{duplicate_flags:02b}' + '0' * 7 if frame_aligned else '00'
    element = '01011' + config + f'{len(payload):08b}0' + bits(payload)
    body = '00000' + element * repeat + '00000' + ('0100' + '0' * 8 if primary else '0000')
    encoded = pack(body)[:(len(body) + 7) // 8]
    data = word(len(encoded) if size is None else size) + encoded[:size] + padding
    if len(data) % 2 == 0:
        data += bytes(1)
    return checked(word((len(data) + 1) // 2)) + data + bytes([reduce(xor, data, 0xa9)])


def matrix(rows, delta=None, precision=0, *, scales=(), channels=3, delta_bits=3):
    # The mask uses bit 0 for the first input.
    config = '11' + f'{len(rows)-1:04b}'
    values = ''
    for i, (target, frac, shift, bypass, coeff) in enumerate(rows):
        mask = sum(1 << j for j in coeff)
        scale = scales[i] if scales else 0
        config += f'{target:04b}{frac:04b}{shift+1:03b}{bypass:02b}{scale:04b}{mask:0{channels}b}'
        values += ''.join(f'{coeff[j] % (4 << frac):0{frac+2}b}' for j in sorted(coeff))
    if delta is None:
        return config + values + '0'
    changes = ''.join(f'{d % (2 << delta_bits):0{delta_bits+1}b}' for d in delta)
    return config + values + '111' + f'{delta_bits:04b}{precision:02b}' * len(rows) + changes


def audio_unit(head, parts, extra, timing, pad):
    if pad:
        tail = word(0xd234) + word(0xe000 | pad)
        parts = [part + tail for part in parts]
    return unit(head, parts, extra, input_timing=timing % 65536)


def fourth(meaning=DYNAMIC, extension=3, *, time=0, check=0, values=None,
           extra=b'', flagged=True, rate=0, pad=0, **kwargs):
    count = int(meaning[4], 16) + 1
    values = values or list(range(1, count + 1))
    size = 40 << (rate & 7)
    parts = []
    for first, end, sync in [(0, 2, 0x31ea), (2 if extension == 3 else 0, 6, 0x31ea),
                             (6 if extension >= 2 else 0, 8, 0x31eb)]:
        prefix = values[first:end] if extension else range(first + 1, end + 1)
        parts.append(segment(first, prefix, sync=sync, time=time, lengths=(size,)))
    first = 8 if extension else 0
    kwargs.setdefault('lengths', (size,))
    parts.append(segment(first, values[first:], sync=0x31ec, time=time, check=check, **kwargs))
    return audio_unit(header(meaning, extension, flagged, rate=rate), parts, extra, time - size, pad)


def plain_block(values, change=None, resize=False, *, size=40):
    prefix = '0'
    if change is not None or resize:
        prefix = '100' + ('1' + f'{size:09b}' if resize else '0')
        prefix += ('1' + change if change is not None else '0') + '00' + '0' * len(values)
    return pack(prefix + ''.join(f'{x+128:08b}' for x in values) * size + '1')


def minor(index, values, *, extra=b'', change=None, resize=False, size=40, pad=0):
    # Extension 0 decodes the final substream independently.
    parts = [plain_block([0] * n, size=size) for n in (2, 6, 8)]
    parts.append(plain_block(values, change, resize, size=size))
    return audio_unit(b'', parts, extra, size * (index-1), pad)


def high_rate_vectors():
    """96 kHz FBA, fourth-presentation elementary stream and exact s24le output."""
    # A row in 31EC reads the first reconstructed column, including when
    # that column comes from a lower substream. Rotate after interpolation.
    values = [100, *range(2, 13)]
    order = [*range(1, 12), 0]
    controls = matrix([(11, 0, 0, 0, {0: 1})], [1], channels=12)
    expected = pcm([100 + 100 * 819 * i // 65536, *values[:-1]] for i in range(80))
    for extension, mask in enumerate((8, 12, 14, 15)):
        data = fourth(DYNAMIC, extension, rate=1, values=values, lengths=(13, 67),
                      controls=controls, assignment=order)
        yield f'mask-{mask}', data, expected

    # Exact endpoint history, then a short final AU. The fractional
    # negative increment rounds down before multiplying by the time step.
    values = (-61, 22, 33)
    row = matrix([(2, 3, 0, 0, {0: 2})], [3])
    data = fourth(THREE, 0, rate=1, values=values, lengths=(8, 72), controls=row)
    data += minor(1, values, size=80, resize=True)
    data += minor(2, values, size=80, pad=63)
    start, step = Fraction(-122, 8), Fraction(-183, 8)
    expected = pcm((-61, 22, math.floor(start + au*step + math.floor(step)*Fraction(i*819, 65536)))
                   for au, length in enumerate((80, 80, 17)) for i in range(length))
    yield 'delta-tail', data, expected


def relocated_restart(part, channels, check):
    # Carry the actual predictor and residual bits into the new columns. The
    # reference encoder must use identity order and no initial matrix/shift.
    source = bits(part)
    width = channels - 8
    body = source[123 + 6 * width:]
    if not body.startswith('01000001000000') or source[115:115 + 6*width] != ''.join(
            f'{i:06b}' for i in range(width)):
        raise ValueError('expected unmatrixed seed block in identity order')
    fields = (f'{0x31ec:014b}' + source[16:32] + '1000' + f'{channels-1:04b}' * 2 +
              source[44:91] + f'{check:08b}' + source[99:115] + ''.join(f'{i:06b}' for i in range(channels)))
    return pack('11' + fields + f'{polynomial_mod(int(fields, 2), 0x11d):08b}' + body.rstrip('0'))


def combined(channels, *, extras=None):
    """Combine independent encoded blocks with optional Evolution data keyed by AU."""
    rng = random.Random(20261214)
    if channels == 9:
        rows = [list(range(1, 9)) + [round(3500000 * math.sin(i * 0.04367))] for i in range(1920)]
        base = None
    else:
        # Matrix 2 transforms (-54,77) into (23,77) for the 7.1 presentation.
        # The fourth presentation must still consume the original (-54,77).
        rows = [[round(3500000 * math.sin((i+20*c) * (0.04567+0.01647*c))) for c in range(6)]
                + [-54, 77] + [rng.randrange(-7900000, 7900000) for _ in range(2)] for i in range(1920)]
        base = list(encoded_parts('5.1(side)', (r[:6] for r in rows)))
    top = encoded_parts('mono' if channels == 9 else 'stereo', (r[8:] for r in rows))
    out = bytearray()
    check = [0, 0]
    for i, (sync, time, parts) in enumerate(top):
        if base:
            if base[i][:2] != (sync, time):
                raise ValueError('incompatible AU timing')
            lower = base[i][2]
        else:
            lower = [segment(a, rows[0][a:b], time=i*40) if sync else plain_block(rows[0][a:b])
                     for a, b in ((0, 2), (2, 6))]
        head = b''
        if sync:
            head = header('1f9e8c00' if channels == 9 else '1f9e9800', 3, bool(extras))
            matrices = [(6, 0, 0, {6: 1, 7: 1})] if base else []
            third = segment(6, rows[0][6:8], sync=0x31eb, time=i*40, check=check[0],
                            matrices=matrices)
            last = relocated_restart(parts[0], channels, check[1])
            check = [0, 0]
        else:
            third, last = plain_block(rows[0][6:8]), parts[0]
        extra = extras.get(i, b'') if extras else b''
        out += unit(head, lower + [third, last], extra, input_timing=time)
        for row in rows[40*i:40*(i+1)]:
            for j, sample in enumerate(row):
                value = (sample & 0xffffff) << j
                while value:
                    if j < 8:
                        check[0] ^= value & 255
                    check[1] ^= value & 255
                    value >>= 8
    return bytes(out), pcm(rows)


class FourthTests(unittest.TestCase):
    def decode(self, data, expected=None, *, error=None, presentation=3):
        with tempfile.TemporaryDirectory() as tmp:
            path, output = Path(tmp) / 'input.thd', Path(tmp) / 'output.s24le'
            path.write_bytes(data)
            result = subprocess.run([DECODER, '--presentation', str(presentation), path, output],
                                    capture_output=True, text=True)
            if error:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(error, result.stderr)
                self.assertFalse(output.exists())
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(output.read_bytes(), expected)
            if REFERENCE and presentation == 3:
                self.assertEqual(subprocess.check_output([REFERENCE, path]), expected)

    def inspect(self, data, error=None, *, embedded=True):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'input.thd'
            path.write_bytes(data)
            args = ['--embedded-oamd'] if embedded else []
            result = subprocess.run([PROBE, *args, path], capture_output=True, text=True)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        if error:
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn(error, result.stderr)
            self.assertFalse(any(row['type'] == 'summary' for row in rows))
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        return rows

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional encoded-block comparison')
    def test_relocated_encoded_audio(self):
        for channels in (9, 10):
            data, expected = combined(channels)
            self.decode(data, expected)

    @unittest.skipUnless('--sweep' in sys.argv, 'optional matrix and assignment sweep')
    def test_parameter_sweep(self):
        rng = random.Random(314)
        for case in range(110):
            frac = rng.randrange(2, 13)
            shift = rng.randrange(-1, 4)
            dp = rng.randrange(min(4, 16 - frac + shift))
            inputs = [rng.randrange(-100, 100) for _ in range(3)]
            base = [rng.randrange(-7, 8) for _ in range(3)]
            delta = [rng.randrange(-8, 8) for _ in range(3)]
            with self.subTest(case=case, frac=frac, shift=shift, dp=dp):
                controls = matrix([(2, frac, shift, 0, dict(enumerate(base)))], delta, dp)
                data = fourth(THREE, 0, values=inputs, controls=controls)
                data += minor(1, inputs) + minor(2, inputs)
                # Rational dot products keep the oracle independent of the
                # decoder's internal fixed-point coefficient representation.
                scale = Fraction(2) ** (shift - frac)
                initial = sum(x*c for x, c in zip(inputs, base)) * scale
                step = sum(x*d for x, d in zip(inputs, delta)) * scale / (1 << dp)
                expected = []
                for au in range(3):
                    for i in range(40):
                        value = initial + au * step + math.floor(step) * Fraction(i * 819, 32768)
                        expected.append([*inputs[:2], math.floor(value)])
                self.decode(data, pcm(expected))

        for shift in range(-1, 7):
            for width in range(4):
                with self.subTest(shift=shift, width=width):
                    controls = matrix([(2, 4, shift, width, {0: 3, 2: -4})])
                    bypass = [f'{i:0{width}b}' if width else '' for i in range(1 << width)]
                    data = fourth(THREE, 0, values=(-101, 22, 37), controls=controls, bypass=bypass)
                    value = math.floor((-101 * 3 - 37 * 4) * Fraction(2) ** (shift - 4))
                    self.decode(data, pcm([(-101, 22, value + i % len(bypass)) for i in range(40)]))

        for ext in range(4):
            for meaning, n in [(DYNAMIC, 12), (BED, 16), (MIXED, 14)]:
                order = list(range(n))
                rng.shuffle(order)
                row = [order.index(i) + 1 for i in range(n)]
                self.decode(fourth(meaning, ext, assignment=order), pcm([row] * 40))

    def test_96khz_signals(self):
        for name, data, expected in high_rate_vectors():
            with self.subTest(vector=name):
                self.decode(data, expected)

    def test_96khz_restart_check(self):
        # Each full AU advances the coefficient by one. Only the third
        # column varies, so it determines the next restart's folded check.
        values = (-61, 22, 33)
        controls = matrix([(2, 0, 0, 0, {0: 1})], [1])
        data = fourth(THREE, 0, rate=1, values=values, controls=controls)
        data += b''.join(minor(i, values, size=80) for i in range(1, 8))
        third = [-61*coef + (-61 * 819 * i // 65536) for coef in range(1, 9) for i in range(80)]
        check = reduce(xor, (b for v in third for b in ((v & 0xffffff) << 2).to_bytes(4, 'little')))
        tail = fourth(THREE, 0, rate=1, time=640, check=check, pad=63)
        expected = [(-61, 22, v) for v in third] + [(1, 2, 3)] * 17
        self.decode(data + tail, pcm(expected))
        bad = fourth(THREE, 0, rate=1, time=640, check=check ^ 1, pad=63)
        self.decode(data + bad, error='lossless_check')

    def test_fourth_rate_boundaries(self):
        # Both the 44.1 kHz family and 192 kHz remain available to
        # compatible presentations on the same four-substream carrier.
        for code, frames in ((8, 40), (9, 80), (10, 160), (2, 160)):
            with self.subTest(rate_code=code):
                data = fourth(rate=code)
                self.decode(data, pcm([(1, 2)] * frames), presentation=0)
                self.decode(data, error='unsupported_fourth_sample_rate')
        self.decode(fourth(rate=1, lengths=(40,)), error='incomplete_frame')
        self.decode(fourth(rate=1, pad=80), error='bad_tail')

    def test_all_dependencies_and_columns(self):
        for meaning, n in [(DYNAMIC, 12), (MIXED, 14), (BED, 16)]:
            for ext in range(4):
                with self.subTest(meaning=meaning, mask=(8, 12, 14, 15)[ext]):
                    order = list(range(1, n)) + [0]
                    data = fourth(meaning, ext, assignment=order)
                    self.decode(data, pcm([[n] + list(range(1, n))] * 40))
        self.decode(surround(), error='missing_fourth_presentation')
        self.decode(fourth() + fourth('1f9eb800', time=40), error='layout_changed')

    def test_matrix_and_bypass(self):
        # Two rows, both read their coefficients after the last row description.
        # The second uses the already updated third column.
        controls = matrix([(2, 2, 0, 0, {0: 2, 2: 4}), (1, 2, 0, 0, {0: -2, 2: 4})])
        data = fourth(THREE, 0, values=[11, 22, 33], controls=controls)
        self.decode(data, pcm([(11, 32, 38)] * 40))
        controls = matrix([(2, 2, 0, 3, {0: 3})])
        data = fourth(THREE, 0, values=[-11, 22, 33], controls=controls, steps=(0, 0, 2),
                      bypass=[f'{n:03b}' for n in range(8)])
        self.decode(data, pcm([(-11, 22, -12 + n % 8) for n in range(40)]))

    def test_signed_output_shift_range(self):
        # Exercise both signs at every four-bit shift, including the inherited AU.
        shifts = range(-8, 8)
        data = fourth(BED, 0, values=[-61]*16, shifts=shifts) + minor(1, [63]*16)
        expected = [[math.floor(x * Fraction(2)**shift) for shift in shifts]
                    for x in (-61, 63) for _ in range(40)]
        self.decode(data, pcm(expected))

    def test_output_shift_after_bypass_before_assignment(self):
        values = (-61, 63, 3)
        controls = matrix([(2, 0, 0, 2, {0: 1, 1: -1})])
        data = fourth(THREE, 0, values=values, controls=controls, steps=(0, 0, 2),
                      lengths=(8, 32), shifts=(1, -2, -1), second_shifts=(-1, 1, -2),
                      bypass=('00', '01', '10', '11'), assignment=(2, 0, 1))
        data += minor(1, values, resize=True, change=matrix([(2, 0, 0, 0, {0: 1})]))
        # First reconstruct -124 plus the two bypass bits. The next AU
        # quantizes -61 to -64 and inherits the second block's right shift.
        expected = [(15, (-124 + i%4)//2, -122) for i in range(8)]
        expected += [(126, -31, -31)] * 32 + [(126, -16, -31)] * 40
        self.decode(data, pcm(expected))

    def test_joint_prediction(self):
        # Six FIR taps and two IIR taps share a denominator of eight. The
        # explicit seeds (-28, 32) give prediction 38 at sample 8. Quantizing
        # down to 36 then adding 12 feeds back error 10.
        fir = predictor([4, -1, 3, -3, 1, 2], scale=5)
        iir = predictor([-5, 3], scale=5, state=[-7, 8], state_scale=2)
        values = (3, 22, 33)
        controls = matrix([(0, 0, 0, 0, {0: 1, 1: -1})])
        data = fourth(THREE, 0, values=values, controls=controls, steps=(2, 0, 0),
                      lengths=(8, 32), filters={(1, 0): (fir, iir)})
        data += minor(1, values, resize=True)
        # The matrix reads reconstructed samples but does not feed either history.
        samples = [12] * 8 + [48, 20, 16, 32, 16, 20, 36, 24, 24, 32, 24, 24] + [32, 28, 28] * 20
        self.decode(data, pcm(((x - 22) // 4 * 4, 22, 33) for x in samples))

    def test_dependent_predictor_updates(self):
        # Both columns start with first-order prediction. In the next AU
        # column 8 keeps only its FIR, and column 9 gets a new IIR seed.
        data = fourth(lengths=(8, 32), filters={
            (1, 8): (predictor([256]), predictor([-128])),
            (1, 9): ('0', predictor([128])),
        })
        lower = [plain_block(range(a, b)) for a, b in ((1, 3), (3, 7), (7, 9))]
        upper = segment(8, (9, 10, 11, 12), sync=0x31ec, time=None, filters={
            (0, 8): ('0', predictor([])),
            (0, 9): ('0', predictor([-256], state=[-50])),
        })
        data += unit(b'', lower + [upper], input_timing=0)
        a = [9] * 8 + [9 + 4*i for i in range(1, 33)] + [137 + 9*i for i in range(1, 41)]
        b = [10] * 8 + [15] * 32 + [60] + [0] * 39
        self.decode(data, pcm((*range(1, 9), x, y, 11, 12) for x, y in zip(a, b)))

    def test_invalid_predictors(self):
        for fir, iir, error in [
                ('0', predictor([1] * 5), 'unsupported_iir_order'),
                (predictor([1] * 6), predictor([2] * 3), 'invalid_filter_order'),
                (predictor([1]), predictor([2], precision=9), 'inconsistent_filter_precision'),
                # 256 << 15 is one past the 24-bit sample range.
                (predictor([1], state=[256], state_bits=10, state_scale=15), '0',
                 'filter_state_out_of_range' if EXPECT_FIR_STATE else 'unsupported_filter_state')]:
            with self.subTest(error=error):
                self.decode(fourth(THREE, 0, filters={(0, 2): (fir, iir)}), error=error)

    def test_interpolation_history(self):
        controls = matrix([(2, 2, 0, 0, {0: 0})], [1])
        values = (64, 22, 33)
        data = fourth(THREE, 0, values=values, controls=controls, steps=(14, 0, 0), lengths=(8, 32))
        data += minor(1, values, resize=True) + minor(2, values, change='01101110') + minor(3, values, change='00')
        # Two increasing AUs, delta changed to -2, then interpolation disabled.
        # The next interval starts from the exact endpoint, not 40 * 6552.
        expected = [(1 << 20, 22, start + i * step)
                    for start, step in [(0, 6552), (262144, 6552), (524288, -13104), (0, 0)]
                    for i in range(40)]
        self.decode(data, pcm(expected))

    def test_base_and_delta_configuration_are_independent(self):
        values = (-61, 22, 33)
        first = matrix([(2, 3, 0, 0, {0: 1})], [1], precision=1)
        # A new row mask and coefficient scale. Reuse the four-bit signed
        # delta fields and one fractional bit for the new numerators -2, 3.
        second = matrix([(2, 2, 0, 0, {0: 1, 1: 2})])[:-1] + '110' + '1110' + '0011'
        data = fourth(THREE, 0, values=values, controls=first)
        data += minor(1, values, change=second) + minor(2, values)
        data += minor(3, values, change='00') + minor(4, values, change='010')
        data += minor(5, values, change='0110' + '1110' + '0011')
        # Disabling interpolation clears the increment but retains its format.
        base = Fraction(-61 + 2*22, 4)
        step = Fraction(-2*(-61) + 3*22, 8)
        stop = base + 2*step
        intervals = [(Fraction(-61, 8), Fraction(-61, 16)), (base, step), (base + step, step),
                     (stop, 0), (stop, 0), (stop, step)]
        expected = [(-61, 22, math.floor(a + math.floor(d) * Fraction(i*819, 32768)))
                    for a, d in intervals for i in range(40)]
        self.decode(data, pcm(expected))

    def test_second_block_reuses_scaled_increment(self):
        values = (64, 22, 33)
        first = matrix([(2, 2, 0, 0, {0: 1})], [1])
        # Replace the base with 3/8 of column 1. The increment still reads
        # 1/4 of column 0, even though that bit is absent in the new mask.
        second = matrix([(2, 3, 0, 0, {1: 3})])[:-1] + '10'
        data = fourth(THREE, 0, values=values, steps=(14, 0, 0), lengths=(13, 27),
                      controls=first, second_controls=second)
        data += minor(1, values, resize=True) + minor(2, values, change='00')
        base = Fraction(3*22, 8)
        step = 1 << 18
        expected = [(1 << 20, 22, math.floor((step if i < 13 else base) + i*6552)) for i in range(40)]
        expected += [(1 << 20, 22, math.floor(base + step + i*6552)) for i in range(40)]
        expected += [(1 << 20, 22, math.floor(base + 2*step))] * 40
        self.decode(data, pcm(expected))

    def test_second_block_changes_rows_and_delta(self):
        # The second row reads the new third column, then adds its bypass bit.
        first = matrix([(1, 2, 0, 1, {0: 1})], [1])
        second = matrix([(2, 3, 0, 0, {0: -1}), (1, 0, 0, 1, {2: -1})], [1, 0])
        data = fourth(THREE, 0, values=(64, 22, 33), steps=(4, 0, 0), lengths=(32, 8),
                      controls=first, second_controls=second, bypass=('0', '1'))
        expected = [(1024, 256 + 256*i*819//32768 + i%2, 33) for i in range(32)]
        for i in range(32, 40):
            third = -128 + 128*i*819//32768
            expected.append((1024, -third + i%2, third))
        self.decode(data, pcm(expected))

    def test_rounding_and_mask_order(self):
        controls = matrix([(2, 3, 0, 0, {0: 2})], [3])
        # 61*3/8 floors to 22 before applying the time factor.
        data = fourth(THREE, 0, values=[61, 22, 33], controls=controls)
        self.decode(data, pcm([(61, 22, (122 * 4096 + 22 * i * 819) // 32768) for i in range(40)]))

    def test_upper_channel_check(self):
        data = fourth(BED)
        # A single -1 on column 15 has three 0xff bytes. Its folded check
        # stays 0xff even though the column index exceeds eight.
        high = pack('0' + '10000000' * 7 + '01111111' + '10000000' * (39*8) + '1')
        lower = [plain_block([0] * n) for n in (2, 4, 2)]
        data += b''.join(unit(b'', lower + [high], input_timing=40*i) for i in range(7))
        base = [list(range(1, 17))] * 40
        between = [[0]*15 + [-1]] + [[0]*16]*39
        self.decode(data + fourth(BED, time=320, check=255), pcm(base + between * 7 + base))
        self.decode(data + fourth(BED, time=320, check=0), error='lossless_check')

    def test_embedded_oamd(self):
        payload = bytes.fromhex(object_payload([(1, '1110001', [0, 2]), (3, '00', [1])]))
        values = [1, 2, 3]
        data = fourth(THREE, 0) + minor(1, values, extra=evolution(payload))
        data += minor(2, values) + minor(3, values)
        self.decode(data, pcm([values] * 160))
        _, record, first, second, summary = self.inspect(data)
        self.assertEqual(summary['embedded_oamd_payloads'], 1)
        self.assertEqual(record['payload_bytes'], len(payload))
        self.assertFalse(record['protection_verified'])
        self.assertEqual((record['au'], record['sample_offset']), (1, 7))
        self.assertEqual((first['begin_sample'], first['end_sample'], first['active_columns']), (95, 159, [0, 2]))
        self.assertEqual((second['target_au'], second['begin_sample'], second['active_columns']), (3, 159, [1]))
        self.inspect(data[:-len(minor(3, values))], 'oamd_update_out_of_range')
        untimed = fourth(THREE, 0, extra=evolution(payload, offset=None, primary=False))
        _, record, _ = self.inspect(untimed)
        self.assertIsNone(record['sample_offset'])
        self.assertEqual(record['protection_codes'], [0, 0])

    def test_outer_configuration(self):
        # One update at 16 + 32 with a 64-sample ramp. The outer duration,
        # group and transcoding flags are reported as coded and leave the
        # update interval unchanged, including a period shorter than the ramp.
        payload = bytes.fromhex(object_payload([(1, '1110001', [1])]))
        tail = minor(1, (1, 2, 3)) + minor(2, (1, 2, 3))
        cases = [({}, (None, None, None)),
                 ({'duration': 40}, (40, 47, None)),
                 ({'duration': 2048 + 5, 'group': 2}, (2053, 2060, 2))]
        for kwargs, (duration, end, group) in cases:
            with self.subTest(**kwargs):
                data = fourth(THREE, 0, extra=evolution(payload, **kwargs)) + tail
                _, record, update, _ = self.inspect(data)
                self.assertEqual((record['duration'], record['coverage_end_sample'], record['group_id']),
                                 (duration, end, group))
                self.assertIs(record['discard_unknown'], True)
                for field in ('codec_data', 'frame_aligned', 'create_duplicate', 'remove_duplicate',
                              'priority', 'proc_allowed'):
                    self.assertIsNone(record[field], field)
                self.assertEqual((update['begin_sample'], update['end_sample']), (55, 119))
        # Only a true frame_aligned bit introduces the two duplicate flags.
        for aligned, flags, create, remove in [(False, 0, None, None), (True, 2, True, False),
                                               (True, 1, False, True)]:
            with self.subTest(aligned=aligned, flags=flags):
                extra = evolution(payload, offset=None, duration=40, frame_aligned=aligned,
                                  codec_data=0xa5, duplicate_flags=flags)
                _, record, _ = self.inspect(fourth(THREE, 0, extra=extra) + tail)
                self.assertIsNone(record['coverage_end_sample'])
                self.assertEqual(record['codec_data'], 0xa5)
                self.assertIs(record['discard_unknown'], False)
                self.assertIs(record['frame_aligned'], aligned)
                self.assertIs(record['create_duplicate'], create)
                self.assertIs(record['remove_duplicate'], remove)
                self.assertEqual((record['priority'], record['proc_allowed']), (0, 0) if aligned else (None, None))

    def test_evolution_padding(self):
        payload = bytes.fromhex('1780')
        padded = fourth(extra=evolution(payload, padding=bytes(12)))
        empty = fourth(time=40, extra=evolution(payload, size=0, padding=bytes(6)))
        self.assertEqual(self.inspect(padded + empty)[-1]['embedded_oamd_payloads'], 1)
        self.decode(padded + empty, pcm([list(range(1, 13))] * 80))

        # Two equal nonzero bytes leave the parity unchanged. Both are outside
        # the declared body, including when that body is empty.
        for size in (None, 0):
            with self.subTest(size=size):
                extra = evolution(payload, size=size, padding=b'\x11\x11')
                data = padded + fourth(time=40, extra=extra)
                self.assertEqual(self.inspect(data, embedded=False)[1]['extra_bytes'], len(extra))
                self.inspect(data, 'nonzero_evolution_padding')
                self.decode(data, error='nonzero_evolution_padding')
                self.decode(data, pcm([(1, 2)] * 80), presentation=0)

    def test_embedded_errors_and_isolation(self):
        payload = bytes.fromhex('1780')
        for extra, reason in [(evolution(payload, repeat=2), 'ambiguous_oamd'),
                              (evolution(payload, size=4095), 'bad_evolution_length'),
                              (evolution(payload, size=1), 'invalid_evolution'),
                              (evolution(bytes.fromhex('17')), 'invalid_embedded_oamd'),
                              (evolution(bytes.fromhex('1700')), 'oamd_slot_mismatch')]:
            with self.subTest(reason=reason):
                data = fourth(extra=extra)
                self.inspect(data, reason)
                self.decode(data, error=reason)
                self.decode(data, pcm([(1, 2)] * 40), presentation=0)
        self.inspect(fourth(flagged=False, extra=evolution(payload)), 'missing_embedded_oamd')
        self.inspect(fourth(extra=evolution(payload)) + fourth('1f9eb800', time=40), 'layout_changed')

    def test_invalid_matrix(self):
        self.decode(fourth(THREE, 0, controls='10'), error='missing_matrix_config')
        self.decode(fourth(THREE, 0, controls=matrix([(3, 2, 0, 0, {0: 1})])), error='invalid_matrix')

    def test_inherited_delta_at_max_precision(self):
        # Both blocks use the same four-bit delta format. Changing the base
        # scale in block two changes the step from 2^-18 to 2^-19.
        values = (65, 22, 33)
        first = matrix([(2, 14, -1, 0, {0: 1})], [1], precision=3)
        second = matrix([(2, 15, -1, 0, {0: 1})])[:-1] + '1100001'
        data = fourth(THREE, 0, values=values, steps=(14, 0, 0), controls=first,
                      lengths=(8, 32), second_controls=second)
        # Reuse the scaled delta with a new base on a different column.
        replacement = matrix([(2, 3, 0, 0, {1: 3})])[:-1] + '10'
        data += minor(1, values, resize=True) + minor(2, values, change=replacement)
        data += minor(3, values, change='00')
        x = values[0] << 14
        base, step = Fraction(x, 65536), Fraction(x, 524288)
        new_base = Fraction(3 * values[1], 8)
        intervals = [(2*base, 2*step, range(8)), (base, step, range(8, 40)),
                     (base + step, step, range(40)), (new_base, step, range(40)),
                     (new_base + step, 0, range(40))]
        expected = [(x, 22, math.floor(a + math.floor(d) * Fraction(i*819, 32768)))
                    for a, d, frames in intervals for i in frames]
        self.decode(data, pcm(expected))

    def test_delta_format_after_row_reactivation(self):
        values = (65, 22, 33)
        keep = (1, 0, 0, 0, {1: 1})
        high = (2, 15, -1, 0, {0: 0})
        # Replacing the base count for one AU leaves the inactive row's
        # four-bit delta format available when that row returns.
        first = matrix([keep, high], [0, 1], precision=3)
        data = fourth(THREE, 0, values=values, steps=(14, 0, 0), controls=first)
        data += minor(1, values, change=matrix([keep]))
        again = matrix([keep, high])[:-1] + '110' + '0000' + '1111'
        data += minor(2, values, change=again)
        data += minor(3, values, change='00')
        x = values[0] << 14
        step = Fraction(x, 1 << 19)
        expected = [(x, 22, math.floor(a + math.floor(d) * Fraction(i * 819, 32768)))
                    for a, d in ((0, step), (33, 0), (0, -step), (-step, 0))
                    for i in range(40)]
        self.decode(data, pcm(expected))

    def test_increment_and_endpoint_range(self):
        # The lower bound -8192 is inclusive.
        controls = matrix([(2, 0, 6, 0, {0: 0})], [-128], delta_bits=8)
        data = fourth(THREE, 0, controls=controls) + minor(1, (1, 2, 3), change='00')
        expected = [(1, 2, -8192*i*819//32768) for i in range(40)] + [(1, 2, -8192)] * 40
        self.decode(data, pcm(expected))
        for increment, base in [(128, 0), (127, 1), (-129, 0), (-128, -1)]:
            # Check both limits on input and at the AU boundary.
            controls = matrix([(2, 0, 6, 0, {0: base})], [increment], delta_bits=8)
            self.decode(fourth(THREE, 0, controls=controls), error='matrix_coefficient_range')

    def test_misdeclared_prefix(self):
        # The combined count is correct, but only seven of the eight shared
        # columns actually precede the 31EC segment.
        parts = [segment(0, (1, 2)), segment(2, (3, 4, 5, 6)), segment(6, (7,), sync=0x31eb),
                 segment(7, (8, 9, 10, 11, 12), sync=0x31ec)]
        self.decode(unit(header(DYNAMIC, 3), parts), error='inconsistent_layout')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('decoder')
    parser.add_argument('probe')
    parser.add_argument('--ffmpeg', action='store_true')
    parser.add_argument('--sweep', action='store_true')
    parser.add_argument('--reference', help='external decoder accepting a file and emitting presentation 3 s24le')
    options = parser.parse_args()
    DECODER, PROBE, REFERENCE = options.decoder, options.probe, options.reference
    unittest.main(argv=[__file__])
