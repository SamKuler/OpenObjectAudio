# SPDX-License-Identifier: Apache-2.0
"""Self-authored 48 kHz fourth-presentation signals to interleaved loudspeaker PCM."""
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from truehd_eight import pack
from truehd_fourth import THREE, combined, evolution, fourth, header, matrix, minor, plain_block
from truehd_matrix import segment
from truehd_probe import BED, object_payload, unit, word


LAYOUTS = {
    '2.0': 'L R',
    '5.1': 'L R C LFE Ls Rs',
    '7.1': 'L R C LFE Ls Rs Lb Rb',
    '5.1.2': 'L R C LFE Ls Rs Tsl Tsr',
    '5.1.2-top-front': 'L R C LFE Ls Rs Tfl Tfr',
    '5.1.4': 'L R C LFE Ls Rs Tfl Tfr Tbl Tbr',
    '5.1.6': 'L R C LFE Ls Rs Tfl Tfr Tsl Tsr Tbl Tbr',
    '7.1.2': 'L R C LFE Ls Rs Lb Rb Tsl Tsr',
    '7.1.4': 'L R C LFE Ls Rs Lb Rb Tfl Tfr Tbl Tbr',
    '7.1.6': 'L R C LFE Ls Rs Lb Rb Tfl Tfr Tsl Tsr Tbl Tbr',
    '9.1': 'L R C LFE Ls Rs Lb Rb Lw Rw',
    '9.1.2': 'L R C LFE Ls Rs Lb Rb Lw Rw Tsl Tsr',
    '9.1.4': 'L R C LFE Ls Rs Lb Rb Lw Rw Tfl Tfr Tbl Tbr',
    '9.1.6': 'L R C LFE Ls Rs Lb Rb Lw Rw Tfl Tfr Tsl Tsr Tbl Tbr',
}

# Coarse room coordinates. Snap selects the nearest actual speaker, including
# the wide and upper rows whose Y positions are between quantization steps.
POINTS = {
    'L': (0, 0, 0), 'R': (62, 0, 0), 'C': (31, 0, 0),
    'Ls': (0, 31, 0), 'Rs': (62, 31, 0), 'Lb': (0, 62, 0), 'Rb': (62, 62, 0),
    'Lw': (0, 18, 0), 'Rw': (62, 18, 0),
    'Tfl': (16, 16, 15), 'Tfr': (46, 16, 15), 'Tsl': (16, 31, 15),
    'Tsr': (46, 31, 15), 'Tbl': (16, 46, 15), 'Tbr': (46, 46, 15),
}

INSTANT = '00' + '000' + '000000' + '00' + '1'  # One immediate, zero-duration update.
RAMP_64 = '00' + '000' + '000000' + '1110001' + '1'


def ramp(samples):
    # One update at the payload's offset, ramp_duration_bits for any length.
    return '00' + '000' + '000000' + ('00' if not samples else f'110{samples:011b}') + '1'
FRAME_BYTES_51 = 6 * 4


def objects(program, states, *, timing=INSTANT, disable_trim=False, divergence=None, trim=None):
    # Default element IDs, discard_unknown=0 and byte-sized bodies.
    def element(kind, payload):
        body = '0' + payload
        body += '0' * (-len(body) % 8)
        high, low = divmod(len(body) // 8 - 1, 16)
        size = (f'{high-1:04b}1' if high else '') + f'{low:04b}0'
        return f'{kind:04b}' + size + body

    elements = [element(1, timing + states)]
    if disable_trim:
        trim = '0000010'
    if trim is not None:
        elements.append(element(2, trim))
    if divergence is not None:
        # Element 5 with one active point, no precision update.
        elements.append(element(5, '1' + divergence + '0'))
    bits = '00' + program + '0' + f'{len(elements):04b}' + ''.join(elements)
    return pack(bits)[:(len(bits) + 7) // 8]


def dynamic_payload(roles, *, has_lfe, snap, timing=INSTANT):
    # In a dynamic-only programme the optional LFE is the first slot.
    # All active signals use 0 dB.
    states = ''
    for role in roles:
        if role is None:
            states += '10'
        elif role == 'LFE':
            states += '00010'
        else:
            x, y, z = POINTS[role]
            states += f'0001{x:06b}{y:06b}1{z:04b}0' + '0001000' + str(int(snap)) + '0'
    program = f'{len(roles)-1:05b}1{int(has_lfe)}'
    return objects(program, states, timing=timing, disable_trim=snap)


def points(first=None, second=None, *, lfe=False, snap=False, timing=INSTANT):
    roles = ('LFE' if lfe else None, first, second)
    return dynamic_payload(roles, has_lfe=True, snap=snap, timing=timing)


def centre(divergence, *, switch_off=False):
    # Only the first dynamic slot is active, at the front centre.
    point = '0001' + '011111000000100000' + '000100000'
    if switch_off:
        timing = '00' + '001' + '00000000' + '00000100' + '1'
        return objects('0001011', '1010' + point + '10' + '1010', timing=timing, divergence=divergence)
    return objects('0001011', '10' + point + '10', divergence=divergence)


def timeline(*, last_extra=b'', second_duration=None):
    """Clock wrap, delayed activation, interrupted ramp, restart and a short final AU."""
    # First event at 7 + 16 + 32 = 55. The next arrives in AU 2 at 80 + 7.
    # Both durations are 64 samples. Each AU has a distinct right-hand level.
    left = points('L', lfe=True, timing='0101' + '000' + '000001' + '1110001' + '1')
    right = points(None, 'R', timing=RAMP_64)
    start = 65520
    steps = (14, 14, 14)
    data = fourth(THREE, 0, time=start, values=(64, -96, 32), steps=steps, extra=evolution(left, 7))
    for i in range(1, 8):
        parts = [plain_block([0] * n) for n in (2, 6, 8)] + [plain_block((64, -96, 32 + i))]
        extra = evolution(right, 7, duration=second_duration) if i == 2 else b''
        data += unit(b'', parts, extra, input_timing=(start + 40 * (i - 1)) % 65536)

    # Eight complete AUs of constant-per-AU signals give a zero restart check.
    time = (start + 320) % 65536
    parts = [segment(0, [0] * n, sync=sync, time=time) for n, sync in
             ((2, 0x31ea), (6, 0x31ea), (8, 0x31eb))]
    parts.append(segment(0, (64, -96, 40), sync=0x31ec, time=time, steps=steps))
    tail = word(0xd234) + word(0xe000 | 7)
    return data + unit(header(THREE, 0), [part + tail for part in parts], last_extra, input_timing=time - 40)


class RenderCase(unittest.TestCase):
    def render(self, data, target='5.1', *args, error=None):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'input.thd'
            out = source.with_suffix('.f32le')
            source.write_bytes(data)
            result = subprocess.run([self.exe, '--target', target, *args, source, out],
                                    capture_output=True, text=True)
            if error:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(error, result.stderr)
                self.assertFalse(out.exists())
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            return out.read_bytes()

    def compare(self, raw, expected, delta=1e-7):
        channels = len(expected[0])
        self.assertEqual(len(raw), len(expected) * channels * 4)
        pcm = struct.iter_unpack(f'<{channels}f', raw)
        for i, (actual, wanted) in enumerate(zip(pcm, expected)):
            for j, (x, y) in enumerate(zip(actual, wanted)):
                self.assertAlmostEqual(x, y, delta=delta, msg=f'frame {i}, channel {j}')


class RenderTests(RenderCase):
    def test_96khz_default_clock(self):
        payload = points('L', 'R', snap=True)
        row = (2 / 2**23, 3 / 2**23, 0, 0, 0, 0)
        for pad in (0, 63):
            with self.subTest(pad=pad):
                data = fourth(THREE, 0, rate=1, extra=evolution(payload, 0), pad=pad)
                self.compare(self.render(data), [row] * (80 - pad), delta=0)
                for extra in (evolution(payload, 7), evolution(payload, 0, duration=40)):
                    self.render(fourth(THREE, 0, rate=1, extra=extra, pad=pad), error='unsupported_oamd_clock')

    @unittest.skipUnless('--ffmpeg' in sys.argv, 'optional encoded-block comparison')
    def test_relocated_encoded_audio(self):
        # FFmpeg encodes the mono sine or the six sines and signed stereo
        # noise. combined() returns the original interleaved s24le alongside
        # the authored fourth presentation. Each active slot has a unique send.
        for channels in (9, 10):
            prefix = ['LFE'] if channels == 9 else []
            first = (prefix + 'L R C Ls Rs Lb Rb Tfl Tfr Tbl'.split())[:channels]
            second = (prefix + 'Tbl Tbr Lb Rb Tfl Tfr Ls Rs L R'.split())[:channels]
            # AU 15 carries a change for sample 657, beyond the restart at 640.
            extras = {au: evolution(dynamic_payload(roles, has_lfe=bool(prefix), snap=True), offset)
                      for au, roles, offset in [(0, first, 0), (15, second, 57)]}
            data, source = combined(channels, extras=extras)
            stride = 3 * channels
            signals = []
            for pos in range(0, len(source), stride):
                row = [int.from_bytes(source[j:j+3], 'little', signed=True) / 2**23
                       for j in range(pos, pos + stride, 3)]
                signals.append(dict(zip(first if pos < 657 * stride else second, row)))
            for target in ('7.1.4', '7.1.6', '9.1.4', '9.1.6'):
                with self.subTest(channels=channels, target=target):
                    names = LAYOUTS[target].split()
                    expected = [[row.get(name, 0) for name in names] for row in signals]
                    self.compare(self.render(data, target), expected, delta=0)
                    cut = self.render(data, target, '--start-sample', '646', '--frames', '42')
                    self.compare(cut, expected[646:688], delta=0)

    def test_speaker_identity(self):
        # Rotate coded columns (Obj2, LFE, Obj1) and use opposite signs on
        # the two objects. Every speaker gets its own isolated 40-frame AU.
        values = (-32, 64, 96)
        for target, speakers in LAYOUTS.items():
            with self.subTest(target=target):
                names = speakers.split()
                expected = []
                sequence = ['LFE'] + [s for s in names if s != 'LFE']
                for i, name in enumerate(sequence):
                    if name == 'LFE':
                        payload, level = points(lfe=True, snap=True), 64
                    elif i % 2:
                        payload, level = points(name, snap=True), 96
                    else:
                        payload, level = points(None, name, snap=True), -32
                    extra = evolution(payload, 0)
                    if i == 0:
                        data = fourth(THREE, 0, values=values, steps=(14, 14, 14),
                                      assignment=(2, 0, 1), extra=extra)
                    else:
                        data += minor(i, values, extra=extra)
                    expected.extend([tuple(level / 512 if s == name else 0 for s in names)] * 40)
                self.compare(self.render(data, target), expected, delta=0)

    def test_bed_order(self):
        # The 16-column bed spans all four substreams. Its wide pair is last,
        # whereas the loudspeaker target puts it immediately after Lb/Rb.
        program = '01111' + '0' + '0001' + '00' + '01' + '0111111111'
        payload = objects(program, '00010' * 16)
        data = fourth(BED, 3, extra=evolution(payload, 0))
        order = [*range(1, 9), 15, 16, *range(9, 15)]
        self.assertEqual(self.render(data, '9.1.6'), struct.pack('<16f', *(x / 2**23 for x in order)) * 40)

    def test_matrix_and_sample_alignment(self):
        # An initial silent AU sets up a fourth-substream matrix. The next AU
        # has opposite slopes in the two objects and LFE pulses at its edges.
        # 15 quantization bits plus one output shift give -1.0 for code -128.
        data = fourth(THREE, 0, values=(0, 0, 0), steps=(15,) * 3, shifts=(1,) * 3,
                      controls=matrix([(2, 0, 0, 0, {1: 1, 2: 1})]),
                      extra=evolution(points('L', 'R', lfe=True), 0))
        lfe = [-128] + [0] * 38 + [127]
        rows = [(lfe[i], i - 20, 31 - 2*i) for i in range(40)]
        last = pack('0' + ''.join(f'{x+128:08b}' for row in rows for x in row) + '1')
        data += unit(b'', [plain_block([0] * n) for n in (2, 6, 8)] + [last], input_timing=0)
        expected = [(0,) * 6] * 40 + [(x / 128, (x + y) / 128, 0, f / 128, 0, 0) for f, x, y in rows]
        self.compare(self.render(data), expected, delta=0)
        self.compare(self.render(data, '5.1', '--start-sample', '43', '--frames', '19'),
                     expected[43:62], delta=0)

    def test_two_updates_in_one_payload(self):
        # The first AU has only audio. Both point slots are at room centre.
        # At 49 and 81 their signed inputs take turns driving the same pair.
        payload = bytes.fromhex(object_payload([(0, '00', [1]), (1, '00', [2])], offset='00'))
        values = (64, 96, -32)
        data = fourth(THREE, 0, values=values, steps=(14, 14, 14))
        data += minor(1, values, extra=evolution(payload, 9, duration=71)) + minor(2, values)
        for target, pair, limit in [('2.0', (0, 1), -4.5), ('5.1', (4, 5), -3), ('7.1.4', (4, 5), 0)]:
            with self.subTest(target=target):
                # Equal-power X pan, S448 default trim at Y = 0.5, Z = 0.
                gain = math.sqrt(.5) * 10**(limit * (5 / 6) / 20)
                channels = range(len(LAYOUTS[target].split()))
                expected = [[value / 512 * gain if j in pair else 0 for j in channels]
                            for value in [0] * 49 + [96] * 32 + [-32] * 39]
                self.compare(self.render(data, target), expected)
        self.assertEqual(self.render(data, '5.1', '--frames', '31'), bytes(31 * FRAME_BYTES_51))

    def test_divergence_across_restart(self):
        # Full spread places equal-power sources at the two front corners.
        # After a restart with no metadata, mode 1 reuses that exact value.
        values = (32, 96, -64)
        def start(au, payload):
            return fourth(THREE, 0, time=40 * au, values=values, steps=(14,) * 3,
                          extra=evolution(payload, 0) if payload else b'')
        data = start(0, centre('10011'))
        data += b''.join(minor(i, values) for i in range(1, 8))
        data += start(8, None) + minor(9, values, extra=evolution(centre('101'), 0))
        data += minor(10, values, extra=evolution(centre('0'), 0))
        level = 96 / 512
        send = level / math.sqrt(2)
        self.compare(self.render(data), [(send, send, 0, 0, 0, 0)] * 400 +
                     [(0, 0, level, 0, 0, 0)] * 40)
        self.render(start(0, centre('101')), error='missing_metadata')

    def test_interrupted_ramp_and_seek(self):
        data = timeline()
        pcm = self.render(data)
        expected = []
        for i in range(353):
            # At 87 the previous ramp has taken 32 of its 65 steps. Both
            # the old object and LFE decay from that level while Obj2 enters.
            incoming = min(1, max(0, i - 86) / 65)
            outgoing = min(32, max(0, i - 54)) / 65 * (1 - incoming)
            expected.append((-96 / 512 * outgoing, (32 + i // 40) / 512 * incoming,
                             0, 64 / 512 * outgoing, 0, 0))
        self.compare(pcm, expected, delta=4e-8)
        for start, count in ((52, 15), (71, 72), (87, 1), (112, 162), (316, 37), (352, None)):
            with self.subTest(start=start, frames=count):
                end = (start + count) * FRAME_BYTES_51 if count is not None else None
                frames = ('--frames', str(count)) if count is not None else ()
                raw = self.render(data, '5.1', '--start-sample', str(start), *frames)
                self.assertEqual(raw, pcm[start * FRAME_BYTES_51:end])
        self.render(data, '5.1', '--start-sample', '320', '--frames', '34', error='range_out_of_bounds')

    def test_update_in_final_sample(self):
        # The final AU has 33 real frames. A ramp may continue past its end,
        # but its first step must coincide with a real frame.
        payload = points('L', timing=RAMP_64)
        data = timeline(last_extra=evolution(payload, 32))
        last = self.render(data, '5.1', '--start-sample', '352')
        self.compare(last, [(-96 / 512 / 65, 40 / 512 * (64 / 65), 0, 0, 0, 0)])
        invalid = timeline(last_extra=evolution(payload, 33))
        self.render(invalid, '5.1', '--frames', '8', error='oamd_update_out_of_range')

    def test_conflicting_updates(self):
        # Two payloads refer into AU 1, with duplicate or reversed onsets.
        data = fourth(THREE, 0, extra=evolution(points('L'), 64))
        for offset in (24, 23):
            with self.subTest(offset=offset):
                following = minor(1, (1, 2, 3), extra=evolution(points('R'), offset))
                self.render(data + following, error='conflicting_oamd_time')

    def test_repeated_payload(self):
        # Both copies announce two updates at samples 88 and 120. The
        # later AU can also omit its zero offset under the encoder policy.
        payload = bytes.fromhex(object_payload([(0, '00', [0]), (1, '00', [])], offset='0100'))
        values = (64, 96, -32)
        first = fourth(THREE, 0, values=values, steps=(14,)*3, extra=evolution(payload, 80, group=1))
        first += minor(1, values)

        def stream(offset, group=1):
            duplicate = evolution(payload, offset, group=group)
            return first + minor(2, values, extra=duplicate) + minor(3, values)

        expected = [(0,)*6]*88 + [(0, 0, 0, 64/512, 0, 0)]*32 + [(0,)*6]*40
        self.compare(self.render(stream(0)), expected, delta=0)
        # A new anchor for the same two-block payload reactivates the
        # LFE at 168 before switching it off again at 200.
        again = stream(0) + minor(4, values, extra=evolution(payload, 0, group=1)) + minor(5, values)
        self.compare(self.render(again), expected + expected[80:], delta=0)
        self.compare(self.render(stream(None), '5.1', '--assume-au-offset'), expected, delta=0)
        self.render(stream(None), error='missing_oamd_offset')
        self.render(stream(0, group=2), error='conflicting_oamd_time')
        self.render(stream(1), error='conflicting_oamd_time')

    def test_interleaved_announcements(self):
        # The anchors are 120 and 64. The three-block delay puts the
        # second activation at 160. AU 2 replays the first declaration.
        values = (0, 96, 0)
        left = points('L')
        right = points('R', timing='00' + '000' + '000011' + '1110001' + '1')
        head = fourth(THREE, 0, values=values, steps=(14,)*3, extra=evolution(left, 120, group=1))
        head += minor(1, values, extra=evolution(right, 24))
        tail = minor(3, values, extra=evolution(left, 80, group=1)) + minor(4, values) + minor(5, values)

        def stream(offset=40, group=1):
            return head + minor(2, values, extra=evolution(left, offset, group=group)) + tail

        # Repeating left at a new anchor must switch back at 200.
        # Reusing the last pending matrix here would keep playing right.
        expected = [(0,) * 6] * 120
        for i in range(120, 240):
            p = (i - 159) / 65 if 160 <= i < 200 else 0
            expected.append((96/512 * (1-p), 96/512 * p, 0, 0, 0, 0))
        self.compare(self.render(stream()), expected)
        self.render(stream(offset=41), error='conflicting_oamd_time')
        self.render(stream(group=2), error='conflicting_oamd_time')

    def test_repeat_must_preserve_next_divergence_predecessor(self):
        # A, B, A, C. C inherits A in coded order and B in presentation
        # order. B begins at full spread, then switches off after 32 samples.
        values = (0, 96, 0)
        b = centre('10011', switch_off=True)

        def stream(a):
            data = fourth(THREE, 0, values=values, steps=(14,)*3, extra=evolution(a, 120))
            data += minor(1, values, extra=evolution(b, 120))
            data += minor(2, values, extra=evolution(a, 40))
            data += minor(3, values, extra=evolution(centre('101'), 80))
            return data + minor(4, values) + minor(5, values)

        # Only A with zero divergence preserves the last block of B.
        silent = [(0,)*6]
        direct = [(0, 0, 96/512, 0, 0, 0)]
        spread = [(96/512/math.sqrt(2),)*2 + (0,)*4]
        self.compare(self.render(stream(centre('0'))), silent*120 + direct*40 + spread*32 + silent*8 + direct*40)
        self.render(stream(centre('10011')), error='conflicting_oamd_time')

    def test_repeated_payload_with_different_predecessor(self):
        # Block one inherits divergence. Turning off the point in block
        # two sets the predecessor to zero for the next copy.
        payload = centre('101', switch_off=True)
        values = (32, 96, -64)
        data = fourth(THREE, 0, values=values, steps=(14,)*3, extra=evolution(centre('10011'), 0))
        data += minor(1, values, extra=evolution(payload, 80))
        last = minor(3, values)
        self.compare(self.render(data + minor(2, values) + last),
                     [(96/512/math.sqrt(2),)*2 + (0,)*4]*152 + [(0,)*6]*8)
        self.render(data + minor(2, values, extra=evolution(payload, 40)) + last, error='conflicting_oamd_time')

    def test_restated_point(self):
        # A second update to the same point restarts the ramp from the gain
        # in force, so its own duration alone sets the end. A zero duration
        # completes an unfinished ramp at once; a longer one extends it.
        values = (32, 96, -64)
        first = evolution(points('L', timing=ramp(128)), 0)
        for samples in (0, 64, 256):
            with self.subTest(samples=samples):
                restated = evolution(points('L', timing=ramp(samples)), 0)
                data = fourth(THREE, 0, values=values, steps=(14,) * 3, extra=first)
                data += minor(1, values, extra=restated)
                data += b''.join(minor(i, values) for i in range(2, 9))
                held = 40 / 129
                gains = [(i + 1) / 129 for i in range(40)]
                gains += [min(1, held + (i + 1) * (1 - held) / (samples + 1)) for i in range(320)]
                self.compare(self.render(data), [(96 / 512 * g, 0, 0, 0, 0, 0) for g in gains], delta=2e-7)
        # Once the first ramp has ended, the same point changes nothing.
        late = fourth(THREE, 0, values=values, steps=(14,) * 3, extra=first)
        late += b''.join(minor(i, values, extra=evolution(points('L', timing=ramp(0)), 0) if i == 4 else b'')
                         for i in range(1, 9))
        gains = [min(1, (i + 1) / 129) for i in range(360)]
        self.compare(self.render(late), [(96 / 512 * g, 0, 0, 0, 0, 0) for g in gains], delta=2e-7)

    def test_evolution_declaration_changes(self):
        # A new major sync clears the Evolution flag. The previous left
        # endpoint can persist through audio and padding, including a minor
        # AU, but a new, undeclared extension makes that endpoint uncertain.
        values = (32, 96, -64)
        data = fourth(THREE, 0, values=values, steps=(14,) * 3, extra=evolution(points('L'), 0))
        data += b''.join(minor(i, values) for i in range(1, 8))
        restart = fourth(THREE, 0, time=320, values=values, steps=(14,) * 3, flagged=False)
        held = data + restart + minor(9, values, extra=bytes(8))
        self.compare(self.render(held), [(96 / 512, 0, 0, 0, 0, 0)] * 400, delta=0)
        right = evolution(points('R'), 0)
        changed = fourth(THREE, 0, time=320, values=values, steps=(14,) * 3, flagged=False, extra=right)
        self.render(data + changed, error='uninterpreted_extra')
        self.render(data + restart + minor(9, values, extra=right), error='uninterpreted_extra')

    def test_duration_covers_updates_and_ramp_endpoints(self):
        values = (32, 96, -64)

        def stream(first, second):
            left = evolution(points('L', snap=True, timing=RAMP_64), 7, duration=first)
            right = evolution(points(None, 'R', snap=True, timing=RAMP_64), 11, duration=second)
            return (fourth(THREE, 0, values=values, steps=(14,) * 3, extra=left) + minor(1, values) +
                    minor(2, values, extra=right) + minor(3, values))

        # Coverage is [7, 91), [91, 160). The two ramps have 65 steps.
        expected = []
        for i in range(160):
            left = min(1, max(0, i - 6) / 65)
            right = min(1, max(0, i - 90) / 65)
            expected.append((96 / 512 * left * (1 - right), -64 / 512 * right, 0, 0, 0, 0))
        for duration in (69, None):
            self.compare(self.render(stream(84, duration)), expected)
        # A one-sample gap or overlap at the handover or at EOF.
        for first, second in ((83, 69), (85, 69), (84, 68), (84, 70)):
            with self.subTest(first=first, second=second):
                self.render(stream(first, second), error='unsupported_oamd_duration')

        # An inner offset and a block offset consume part of the declared duration.
        for length in (24, 25):
            timing = '0101' + '000' + '000001' + f'110{length:011b}' + '1'
            timed = evolution(points('L', snap=True, timing=timing), 7, duration=73)
            data = fourth(THREE, 0, values=values, steps=(14,) * 3, extra=timed) + minor(1, values)
            if length == 24:
                self.compare(self.render(data), [(0,) * 6] * 55 +
                             [(96 / 512 * (i + 1) / 25, 0, 0, 0, 0, 0) for i in range(25)])
            else:
                self.render(data, error='unsupported_oamd_duration')

    def test_missing_timing_and_metadata(self):
        self.render(fourth(THREE, 0), error='missing_embedded_oamd')
        self.render(fourth(THREE, 0, extra=evolution(points('L'), None)), error='missing_oamd_offset')
        aligned = fourth(THREE, 0, extra=evolution(points('L'), None, frame_aligned=True, duration=40))
        self.render(aligned, error='missing_oamd_offset')
        unaligned = fourth(THREE, 0, extra=evolution(points('L'), None, frame_aligned=False, duration=40))
        self.render(unaligned, '5.1', '--assume-au-offset', error='missing_oamd_offset')
        full = evolution(points('L'), 0, duration=40, group=1)
        reference = self.render(fourth(THREE, 0, extra=evolution(points('L'), 0)))
        self.assertEqual(self.render(fourth(THREE, 0, extra=full)), reference)
        self.assertEqual(self.render(aligned, '5.1', '--assume-au-offset'), reference)
        for duration in (0, 39, 2048 + 5):
            with self.subTest(duration=duration):
                timed = evolution(points('L'), 0, duration=duration, group=1)
                self.render(fourth(THREE, 0, extra=timed), error='unsupported_oamd_duration')
        # All payloads declare the right slots. Only one default object
        # element can define the updates for this presentation.
        for ids in ((), (0, 0), (0, 1), (1,)):
            with self.subTest(ids=ids):
                payload = bytes.fromhex(object_payload([(0, '00', [1])], offset='00', alternates=ids))
                reason = 'ambiguous_oamd_objects' if ids else 'missing_oamd_objects'
                self.render(fourth(THREE, 0, extra=evolution(payload, 0)), error=reason)


def worker_test(executable):
    values = (32, 96, -64)
    steps = (14,) * 3
    update = evolution(centre('101'), 0)
    initial = fourth(THREE, 0, values=values, steps=steps, extra=evolution(centre('10011'), 0))
    # The inner offset is 8, the ramp duration 7. Both count 48 kHz
    # samples. The outer offset of 7 and coverage use the chosen clock.
    left = points('L', snap=True, timing='0100' + ramp(7)[2:])
    right = points(None, 'R', snap=True)

    def covered(length):
        first = fourth(THREE, 0, rate=1, values=values, steps=steps, extra=evolution(left, 7, duration=length))
        last = minor(1, values, size=80, pad=63, extra=evolution(right, 7, duration=length - 7))
        return first + last

    signals = (timeline(), initial + minor(1, values, extra=update),
               fourth(THREE, 0, values=values, steps=steps, extra=update), covered(80), covered(40))
    with tempfile.TemporaryDirectory() as tmp:
        files = [Path(tmp) / name for name in ('timeline.thd', 'divergence.thd', 'reuse.thd', 'pcm.thd', 'metadata.thd')]
        for path, data in zip(files, signals):
            path.write_bytes(data)
        subprocess.run([executable, *files], check=True)


if __name__ == '__main__':
    if sys.argv[1] == '--worker':
        worker_test(sys.argv[2])
        sys.exit(0)
    RenderTests.exe = sys.argv.pop(1)
    if '--ffmpeg' in sys.argv:
        sys.argv.remove('--ffmpeg')
    unittest.main()
