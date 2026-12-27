# SPDX-License-Identifier: Apache-2.0
"""TrueHD object updates, interrupted ramps and output-clock wraps at 48 and 96 kHz."""
import struct
import sys
import unittest

from truehd_fourth import THREE, audio_unit, evolution, fourth, plain_block
from truehd_probe import DYNAMIC, unit
from truehd_render import LAYOUTS, RenderCase, dynamic_payload, points


PERIOD = 1536
FRAMES = 135 * PERIOD
FIRST = 7 + 16 + 32  # Evolution offset, OAMD offset and one block factor.
WRAP = FIRST + 2 * PERIOD
ROW = struct.Struct('<6f')


def levels(au):
    # Different periods mark the LFE and both signed object columns.
    return 16 + au % 109, -32 - au % 83, 16 + au % 107


def stream(frames=FRAMES):
    events = {}
    for i, sample in enumerate(range(0, frames, PERIOD)):
        au, offset = divmod(sample, 40)
        # Swap L/R every 1536 frames. The 512-sample return reaches steady
        # state, while the 1536-sample outward ramp loses its last step.
        speakers, ramp = (('R', 'L'), '10') if i % 2 else (('L', 'R'), '01')
        timing = '0101' + '000' + '000001' + ramp + '1'
        payload = points(*speakers, lfe=True, snap=True, timing=timing)
        events[au] = evolution(payload, offset + 7)

    data = bytearray()
    lower = [plain_block([0] * n) for n in (2, 6, 8)]
    for au in range(frames // 40):
        time = (40 * au - WRAP) % 65536
        extra = events.get(au, b'')
        # Every column repeats 40 times per AU, so the restart XOR is zero.
        if au % 31 == 0:
            data += fourth(THREE, 0, time=time, values=levels(au), steps=(14, 14, 14), extra=extra)
        else:
            data += unit(b'', [*lower, plain_block(levels(au))], extra, input_timing=(time - 40) % 65536)
    return data


def reference(sample):
    if sample < FIRST:
        return (0,) * 6
    event, elapsed = divmod(sample - FIRST, PERIOD)
    if event % 2:
        swapped = (elapsed + 1) / 1537
        gain = 1
    else:
        phase = min(1, (elapsed + 1) / 513)
        swapped = (1536 / 1537) * (1 - phase) if event else 0
        gain = 1 if event else phase
    direct = gain - swapped
    lfe, a, b = levels(sample // 40)
    return ((a * direct + b * swapped) / 512, (b * direct + a * swapped) / 512,
            0, lfe * gain / 512, 0, 0)


def restated96(clock, reverse=False, tail_delta=0):
    """Three interrupted crossfades with 12 signed signals, across restarts and one clock wrap."""
    k = 1 if clock == 'pcm' else 2
    outputs = LAYOUTS['7.1.4'].split()
    order = ['LFE'] + [name for name in outputs if name != 'LFE']
    swapped = ['LFE'] + order[:0:-1]
    if reverse:
        order, swapped = swapped, order
    routes = [(order.index(name), swapped.index(name)) for name in outputs]
    # Inner offset 16, block factor 1, duration 128 ticks. All six
    # activations start 96 source samples after their outer anchors.
    timing = '0101' + '000' + '000001' + '1110010' + '1'
    a, b = (dynamic_payload(roles, has_lfe=True, snap=True, timing=timing) for roles in (order, swapped))
    anchors = (7*k, 80 + 11*k, 560 + 13*k, 640 + 9*k, 1120 + 5*k, 1280 + 3*k)
    starts = [at + 96 for at in anchors]
    events = {}
    for au, event in ((0, 0), (1, 1), (2, 2), (3, 3), (8, 3), (9, 4), (16, 5)):
        # AU 8 repeats AU 3's exact anchor, with a shorter outer offset.
        # The second and fourth durations end at the next actual activation.
        end = {1: starts[2], 3: starts[4], 5: 1920 + tail_delta*k}.get(event)
        duration = (end - anchors[event]) // k if end else None
        events[au] = evolution(b if event in (2, 3) else a, (anchors[event] - 80*au) // k, duration=duration)

    def phase(sample, first, again):
        # Hold the last gain reached before the new ramp, then approach
        # the same target over another 257 samples.
        held = min(again - first, max(0, sample - first + 1)) / 257
        progress = min(1, max(0, sample - again + 1) / 257)
        return held + (1 - held) * progress

    data, expected = bytearray(), []
    pad = 5 if reverse else 17
    lower = [plain_block([0] * n, size=80) for n in (2, 6, 8)]
    for au in range(24):
        values = [(-1)**i * (14 + (7*i + 5*au) % 97) for i in range(12)]
        time = ((0 if reverse else 65521) + au*80) % 65536
        extra = events.get(au, b'')
        if au % 7 == 0:
            data += fourth(DYNAMIC, 0, values=values, steps=(14,)*12, extra=extra, time=time, rate=1)
        else:
            data += audio_unit(b'', lower + [plain_block(values, size=80)], extra, time-80, pad if au == 23 else 0)
        for i in range(au*80, min(au*80 + 80, 1920 - pad)):
            gain, change, back = (phase(i, *starts[n:n+2]) for n in (0, 2, 4))
            blend = change - back
            expected.append(tuple(((gain - blend) * values[x] + blend * values[y]) / 512 for x, y in routes))
    return bytes(data), expected


class RenderClockTests(RenderCase):
    def test_restated_targets(self):
        for clock in ('pcm', 'metadata-48k'):
            with self.subTest(clock=clock):
                data, expected = restated96(clock)
                options = ('7.1.4', '--evolution-clock', clock)
                self.compare(self.render(data, *options), expected)
                invalid, _ = restated96(clock, tail_delta=1)
                self.render(invalid, *options, error='unsupported_oamd_duration')

    def test_sparse_updates_and_seek(self):
        data = stream()
        pcm = self.render(data)
        self.assertEqual(len(pcm), FRAMES * ROW.size)
        for i, actual in enumerate(ROW.iter_unpack(pcm)):
            expected = reference(i)
            if not all(abs(x - y) <= 1e-7 for x, y in zip(actual, expected)):
                self.fail(f'frame {i}: {actual} vs {expected}')

        # Wraps coincide with two interruptions, a steady hold and a ramp.
        # The event at 38455 was signalled before the restart at 38440.
        cuts = [(WRAP + i * 65536 - 11, 617) for i in range(4)]
        cuts += [(38440, 1541), (FRAMES - 123, 123)]
        for start, count in cuts:
            with self.subTest(start=start, frames=count):
                raw = self.render(data, '5.1', '--start-sample', str(start), '--frames', str(count))
                self.assertEqual(raw, pcm[start * ROW.size:(start + count) * ROW.size])


if __name__ == '__main__':
    RenderClockTests.exe = sys.argv.pop(1)
    unittest.main()
