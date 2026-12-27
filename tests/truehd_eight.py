# SPDX-License-Identifier: Apache-2.0
"""Three-substream FBA. --sweep covers all L/R-based beds, --ffmpeg runs a second decoder."""
import math
import random
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from truehd_matrix import EXPECT_FIR_STATE, predictor, segment, six_channel
from truehd_probe import DYNAMIC, major, polynomial_mod, restart, unit, word


def header(mask=7, assignment=0x4f, top_side=False, fourth=False, rate=0, *, six_assignment=0x0f):
    six = 2 if mask == 6 else 3
    info = mask << 4 | six << 2 | (0x80 if fourth else 0)
    base = bytearray(major(DYNAMIC if fourth else '', info, 3 if fourth else 0, 4 if fourth else 3, rate)[:-2])
    base[5:8] = (six_assignment << 15 | assignment).to_bytes(3, 'big')
    base[10:12] = word(0x800 if top_side else 0)
    return base + word(polynomial_mod(int.from_bytes(base, 'big'), 0x1002d))


def surround(mask=7, *, time=0, check=0, assignment=0x4f, top_side=False, fourth=False, rate=0, **options):
    # Unselected substreams deliberately contain different audio.
    values = (10, 20, 30, 40, 50, 60, 70, 80)
    size = 40 << (rate & 7)
    lower = segment(0, values[:2] if mask & 1 else (-1, -2), time=time, lengths=(size,))
    if mask == 6:
        middle = segment(0, values[:6], sync=0x31eb, time=time, lengths=(size,))
    else:
        middle = segment(2, values[2:6] if mask & 2 else (-3, -4, -5, -6), time=time, lengths=(size,))
    start = {4: 0, 5: 2, 6: 6, 7: 6}[mask]
    options.setdefault('lengths', (size,))
    high = segment(start, values[start:], sync=0x31eb, time=time, check=check, **options)
    parts = [lower, middle, high]
    if fourth:
        # Deliberately opaque fourth segment. Only its envelope is inspected.
        parts.append(restart(3, time, 12))
    return unit(header(mask, assignment, top_side, fourth, rate), parts, input_timing=(time - size) % 65536)


def independent_bed(groups, row, top_side=False, time=0):
    return unit(header(4, groups, top_side), [
        segment(0, (-11, -12), time=time), segment(2, (-13, -14, -15, -16), time=time),
        segment(0, row, sync=0x31eb, time=time)], input_timing=(time - 40) % 65536)


def pcm(rows):
    return b''.join(v.to_bytes(3, 'little', signed=True) for row in rows for v in row)


def pack(bits):
    bits += '0' * (-len(bits) % 16)
    return int(bits, 2).to_bytes(len(bits) // 8, 'big')


def bits(blob):
    return ''.join(f'{byte:08b}' for byte in blob)


def reference(data):
    result = subprocess.run(['ffmpeg', '-nostdin', '-v', 'warning', '-xerror', '-err_detect', 'explode',
                             '-f', 'truehd', '-i', 'pipe:0', '-f', 's24le', 'pipe:1'],
                            input=data, check=True, capture_output=True)
    if result.stderr:
        raise RuntimeError(result.stderr.decode())
    return result.stdout


def encoded_parts(layout, rows):
    """Extract protected segments from the optional reference encoder's raw files."""
    raw = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-f', 's24le', '-channel_layout', layout,
        '-ar', '48000', '-i', 'pipe:0', '-strict', '-2', '-c:a', 'truehd', '-f', 'truehd', 'pipe:1'],
        input=pcm(rows))
    count = 0
    while raw:
        size = 2 * (int.from_bytes(raw[:2], 'big') & 4095)
        if not 8 <= size <= len(raw):
            raise ValueError('unexpected encoder AU length')
        au, raw = raw[:size], raw[size:]
        major_sync = au[4:8] == bytes.fromhex('f8726fba')
        if major_sync:
            count = au[20] >> 4
        directory = 32 if major_sync else 4
        base = directory + 2 * count
        start = base
        parts = []
        for i in range(count):
            d = directory + i * 2
            entry = int.from_bytes(au[d:d+2], 'big')
            end = base + (entry & 4095) * 2
            if (entry >> 12) != (2 if major_sync else 6) or not start + 2 < end <= size:
                raise ValueError('unexpected encoder directory')
            parts.append(au[start:end-2])
            start = end
        yield major_sync, int.from_bytes(au[2:4], 'big'), parts


def rear_restart(segment_data, check):
    # Relocate two coded columns to 6/7. Only adjust the restart, column
    # addresses and row suffix. The original entropy and FIR bits stay intact.
    b = bits(segment_data)
    if b[115:127] != '000000000001' or not b[135:].startswith('01000001000'):
        raise ValueError('expected stereo identity assignment and eight seed frames')
    fields = (f'{0x31eb:014b}' + b[16:32] + '011001110111' + b[44:91] + f'{check:08b}' +
              b[99:115] + ''.join(f'{i:06b}' for i in range(8)))
    body = b[135:]
    if body[11] == '1':
        target = int(body[16:20], 2)
        if body[12:16] != '0001' or target > 1:
            raise ValueError('expected one stereo matrix')
        width = int(body[20:24], 2) + 2
        end = 25
        for _ in range(2):
            end += 1 + int(body[end]) * width
        if body[end:end+4] != '0000':
            raise ValueError('unexpected noise or shift/quantization change')
        body = (body[:16] + f'{6+target:04b}' + body[20:25] + '000000' +
                body[25:end] + '0000' + body[end+2:])
    elif body[12:14] != '00':
        raise ValueError('unexpected shift/quantization change')
    crc = polynomial_mod(int(fields, 2), 0x11d)
    return pack('11' + fields + f'{crc:08b}' + body.rstrip('0'))


def combined(rows):
    # The test encoder offers at most 5.1. Assemble an independent third
    # substream from the stereo encode and rebuild the AU-level protection.
    base = list(encoded_parts('5.1(side)', (r[:6] for r in rows)))
    rear = list(encoded_parts('stereo', (r[6:] for r in rows)))
    if len(base) != len(rear) or len(base) * 40 != len(rows):
        raise ValueError('encoder frame count changed')
    output = bytearray()
    check = 0
    for i, ((sync, time, pair), (other_sync, other_time, extra)) in enumerate(zip(base, rear)):
        if (sync, time, len(pair), len(extra)) != (other_sync, other_time, 2, 1):
            raise ValueError('incompatible encoder output')
        high = extra[0]
        if sync:
            high = rear_restart(high, check)
            check = 0
        output += unit(header() if sync else b'', [*pair, high], input_timing=time)
        for row in rows[i*40:(i+1)*40]:
            for column, sample in enumerate(row):
                shifted = (sample & 0xffffff) << column
                for byte in shifted.to_bytes(4, 'little'):
                    check ^= byte
    return output


class EightChannelTests(unittest.TestCase):
    def compare(self, data, expected, selection=None, *, error=None, order=None):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'in.thd', Path(tmp) / 'out.s24le'
            src.write_bytes(data)
            args = [] if selection is None else ['--presentation', str(selection)]
            result = subprocess.run([EXE, *args, src, dst], capture_output=True, text=True)
            if error:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(error, result.stderr)
                self.assertFalse(dst.exists())
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(dst.read_bytes(), expected)
            if order is not None:
                self.assertEqual(result.stdout.strip().split(', ')[-1].split(), order)
            if EXTERNAL and selection is None:
                self.assertEqual(reference(data), expected)

    def test_compatibility_assignments(self):
        # The encoded columns follow Tables 7 and 10. The raw output uses
        # AVChannel order, including the TFC between TFL and TFR.
        groups = 'FL+FR FC LFE SL+SR TFL+TFR FLC+FRC BL+BR BC TC SDL+SDR WL+WR TFC LFE2'.split()
        order = 'FL FR FC LFE BL BR FLC FRC BC SL SR TC TFL TFC TFR WL WR SDL SDR LFE2 TSL TSR'.split()
        cases = [(10, mask) for mask in (0x2f, 0x4b, 0x8f, 0x10f, 0x20f, 0x40f, 0x80f, 0x100f, 0x1817)]
        cases += [(11, 0x1b), (11, 0x1d), (7, 0x17)]
        if SWEEP:
            cases = ((table, mask) for table in (7, 10, 11)
                     for mask in range(1, 8192 if table == 10 else 32, 2))
        for table, mask in cases:
            names = [name for bit, group in enumerate(groups) if mask & (1 << bit) for name in group.split('+')]
            if len(names) > (6 if table == 7 else 8) or (table == 11 and len(names) <= 6):
                continue
            if table == 11:
                names[-2:] = ['TSL', 'TSR']
            with self.subTest(table=table, mask=hex(mask)):
                row = tuple((-1)**i * (i + 1) for i in range(len(names)))
                labels = sorted(names, key=order.index)
                expected = pcm([tuple(row[names.index(name)] for name in labels)] * 40)
                if table == 7:
                    data = six_channel(mask, row, mask=2)
                    self.compare(data, expected, 2, order=labels)
                    if EXTERNAL:
                        self.assertEqual(reference(data), expected)
                else:
                    self.compare(independent_bed(mask, row, table == 11), expected, order=labels)

    def test_back_centre_requires_stereo_prefix(self):
        # The declared count and total width agree, but the single FC in
        # substream 0 cannot establish the shared L/R prefix for 4.0/4.1.
        for groups, upper in ((3, (2, 3, 4)), (7, (2, 3, 4, 5))):
            base = bytearray(major('', 0x3c, 0, 2)[:-2])
            base[5:8] = (3 << 22 | groups << 15 | groups | 0x80).to_bytes(3, 'big')
            head = base + word(polynomial_mod(int.from_bytes(base, 'big'), 0x1002d))
            data = unit(head, [segment(0, (11,)), segment(1, upper, sync=0x31eb)])
            self.compare(data, pcm([(11,)] * 40), 0, order=['FC'])
            for presentation in (None, 1, 2):
                with self.subTest(groups=groups, presentation=presentation):
                    self.compare(data, None, presentation, error='inconsistent_layout')

    def test_invalid_compatibility_assignments(self):
        # Flag 11 needs seven or eight speakers and reserves bits 5..12.
        self.compare(independent_bed(0x17, range(6), True), None, error='unsupported_layout')
        self.compare(independent_bed(0x2f, range(8), True), None, error='unsupported_layout')
        self.compare(independent_bed(0x8f | 0x40, range(9)), None, error='unsupported_layout')
        self.compare(independent_bed(0x8f, range(6)), None, error='incomplete_presentation')
        data = independent_bed(0x1b, range(7)) + independent_bed(0x1b, range(7), True, time=40)
        self.compare(data, None, error='layout_changed')

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional FFmpeg block comparison')
    def test_combined_encoded_blocks(self):
        for mode in ('noise', 'tones', 'chirp'):
            with self.subTest(signal=mode):
                rng = random.Random(20261214)

                def value(i, c):
                    if c >= 6 and mode == 'noise':
                        return rng.randrange(-7900000, 7900000)
                    sweep = i / 170000 if mode == 'chirp' else 0
                    phase = (i + 30 * c) * (0.04367 + 0.01547 * c + sweep)
                    return round(3100000 * math.sin(phase))

                rows = [[value(i, c) for c in range(8)] for i in range(1920)]
                data = combined(rows)
                self.compare(data, pcm(r[:4] + r[6:] + r[4:6] for r in rows))
                self.compare(data, pcm(r[:6] for r in rows), 1)
                self.compare(data, pcm(r[:2] for r in rows), 0)

    def test_dependencies_and_two_blocks(self):
        for mask in (4, 5, 6, 7):
            for rate, size in [(0, 40), (9, 80), (2, 160)]:
                with self.subTest(mask=mask, rate_code=rate):
                    data = surround(mask, rate=rate, lengths=(8, size - 8))
                    self.compare(data, pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * size))

    def test_predictor_history_in_three_substreams(self):
        # A dormant IIR carries the preceding error. An explicit zero-width
        # state clears it, and signed seeds replace it newest first.
        low = segment(0, (10, 20), lengths=(8, 8, 8, 16),
                      filters={(1, 0): (predictor([256]), predictor([-128]))})
        middle = segment(2, (30, 40, 50, 60), sync=0x31eb, lengths=(8, 32),
                         filters={(1, 2): ('0', predictor([256], state=[0], state_bits=0))})
        high = segment(6, (70, 80), sync=0x31eb, lengths=(8, 32),
                       filters={(1, 6): ('0', predictor([1, -2, 3, -4], scale=5,
                                                        state=[12, -7, 4, 6], state_scale=1))})
        data = unit(header(), [low, middle, high], input_timing=65496)
        # 70 + floor((e1 - 2*e2 + 3*e3 - 4*e4) / 8), with each new error 70.
        rear = [70] * 8 + [73, 63, 77, 75] + [52] * 28
        self.compare(data, pcm((10 + 5 * max(i-7, 0), 20, 30 if i < 9 else 60, 40,
                                rear[i], 80, 50, 60) for i in range(40)))

    def test_explicit_predictor_state(self):
        # The first feedback value is 3, then the residual is always 70.
        seed = predictor([256], state=[3])
        data = surround(filters={(0, 6): ('0', seed)})
        self.compare(data, pcm((10, 20, 30, 40, 73 if i == 0 else 140, 80, 50, 60) for i in range(40)))
        fir = surround(filters={(0, 6): (seed, '0')})
        if EXTERNAL:
            with self.assertRaises(subprocess.CalledProcessError) as failed:
                reference(fir)
            self.assertEqual(failed.exception.stdout, b'')
        if not EXPECT_FIR_STATE:
            self.compare(fir, None, error='unsupported_filter_state')
            return
        # The experimental FIR interpretation uses 3 as the preceding sample.
        expected = pcm((10, 20, 30, 40, 3 + 70 * (i + 1), 80, 50, 60) for i in range(40))
        self.compare(fir, expected, 2)
        # -256 << 15 is the most negative sample and stays valid.
        low = surround(filters={(0, 6): (predictor([256], state=[-256], state_bits=10, state_scale=15), '0')})
        self.compare(low, pcm((10, 20, 30, 40, 70 * (i + 1) - 8388608, 80, 50, 60) for i in range(40)), 2)

    def test_matrix_order_and_bypass(self):
        data = surround(matrices=[(6, 1, 1, {0: -1, 6: 2}), (1, 0, 1, {2: -1, 6: 1})],
                        bypass=('01', '10'))
        # Updated column 6 feeds the next row. Only the first bypass bit alternates column 6.
        self.compare(data, pcm([(10, 36, 30, 40, 65, 80, 50, 60),
                                (10, 36, 30, 40, 66, 80, 50, 60)] * 20))

    def test_noise_belongs_to_selected_matrix(self):
        low = segment(0, (10, 20), matrices=[(0, 1, 1, {0: 2, 2: 1})], bypass=('1', '0'),
                      seed=0x123456, dither_shift=1)
        middle = segment(2, (30, 40, 50, 60), sync=0x31eb, matrices=[(4, 0, 0, {4: 1})], noise=8)
        high = segment(6, (70, 80), sync=0x31eb)
        data = unit(header(), [low, middle, high], input_timing=65496)
        self.compare(data, pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 40))
        expected = []
        for t in range(40):
            state = polynomial_mod(0x123456 << (16*t), 0x800021)
            noise = int.from_bytes(bytes([state >> 15]), 'big', signed=True)
            expected.append((10 + noise + (1 - t % 2), 20))
        self.compare(data, pcm(expected), 0)
        # Seed zero selects level 30 on every frame. Scale 8 adds 60.
        self.compare(data, pcm([(10, 20, 30, 40, 110, 60)] * 40), 1)
        self.compare(surround(matrices=[(6, 0, 0, {6: 1})], noise=8),
                     pcm([(10, 20, 30, 40, 130, 80, 50, 60)] * 40))

    def test_height_is_not_rear(self):
        for top_side in (False, True):
            self.compare(surround(assignment=0x1f, top_side=top_side),
                         pcm([(10, 20, 30, 40, 50, 60, 70, 80)] * 40))
        self.compare(surround(top_side=True), None, error='unsupported_layout')
        self.compare(surround() + surround(time=40, assignment=0x1f), None, error='layout_changed')

    def test_restart_checks_physical_columns(self):
        permutation = (1, 4, 3, 2, 5, 7, 0, 6)
        opts = dict(assignment=permutation, shifts=(1, 0, 0, 0, 0, 0, 1, 1))
        parts = [segment(0, (10, 20)), segment(2, (30, 40, 50, 60)),
                 segment(6, (70, 80), sync=0x31eb, **opts)]
        first = unit(header(), parts, input_timing=65496)
        # Odd number of non-zero rows leaves one contribution to the XOR.
        row = [10, 20, 30, 40, 50, 60, 70, 81]
        minor = [pack('0' + ''.join(f'{v+128:08b}' for v in row[a:b] * 39 + [0] * (b-a)) + '1')
                 for a, b in ((0, 2), (2, 6), (6, 8))]
        stream = first + b''.join(unit(b'', minor, input_timing=n * 40) for n in range(7))
        # Before assignment the shifted row is 20,20,30,40,50,60,140,162 (check 0xd3).
        parts = [segment(0, (10, 20), time=320, check=34),
                 segment(2, (30, 40, 50, 60), time=320, check=191),
                 segment(6, (70, 80), sync=0x31eb, time=320, check=0xd3, **opts)]
        last = unit(header(), parts, input_timing=280)
        base = [(140, 20, 40, 30, 160, 60, 20, 50)] * 40
        middle = [(140, 20, 40, 30, 162, 60, 20, 50)] * 39 + [(0,) * 8]
        self.compare(stream + last, pcm(base + middle * 7 + base))
        self.compare(stream + surround(time=320, check=0x86), None, error='lossless_check')

    def test_explicit_compatibility_on_four_substreams(self):
        data = surround(fourth=True)
        self.compare(data, None, error='unsupported_presentation')
        self.compare(data, pcm([(10, 20)] * 40), 0)
        self.compare(data, pcm([(10, 20, 30, 40, 50, 60)] * 40), 1)
        self.compare(data, pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 40), 2)
        self.compare(surround(6), pcm([(-1, -2)] * 40), 0)
        self.compare(surround(6), pcm([(10, 20, 30, 40, 50, 60)] * 40), 1)

    def test_six_channel_prefix_limit(self):
        # L/R, Ls/Rs and Tfl/Tfr fill all six slots. Adding C produces
        # seven declared and coded columns even though the total stays eight.
        def prefix(groups, width):
            return unit(header(six_assignment=groups), [
                segment(0, (1, 2)), segment(2, range(3, width + 1)),
                segment(width, range(width + 1, 9), sync=0x31eb)])

        self.compare(prefix(0x19, 6), pcm([(1, 2, 3, 4, 7, 8, 5, 6)] * 40), 2)
        self.compare(prefix(0x1b, 7), None, 2, error='inconsistent_layout')

    def test_bad_ranges_and_unsupported_tools(self):
        self.compare(surround(lengths=(8, 8, 24)), None, error='too_many_blocks')
        # Eight columns in total, but only five backing a declared six-channel prefix.
        data = unit(header(), [segment(0, (1, 2)), segment(2, (3, 4, 5)),
                               segment(5, (6, 7, 8), sync=0x31eb)])
        self.compare(data, None, error='inconsistent_layout')
        for start, reason in ((5, 'unsupported_restart'), (7, 'unsupported_restart'),
                              (6, 'incomplete_presentation')):
            high = segment(start, range(start, 7 if start == 6 else 8), sync=0x31eb)
            data = unit(header(), [segment(0, (1, 2)), segment(2, (3, 4, 5, 6)), high])
            self.compare(data, None, error=reason)


if __name__ == '__main__':
    EXE = sys.argv.pop(1)
    EXTERNAL = '--ffmpeg' in sys.argv
    SWEEP = '--sweep' in sys.argv
    if EXTERNAL:
        sys.argv.remove('--ffmpeg')
    if SWEEP:
        sys.argv.remove('--sweep')
    unittest.main()
