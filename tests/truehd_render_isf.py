# SPDX-License-Identifier: Apache-2.0
"""Signed matrix responses from self-authored fourth-presentation FBA to speaker PCM."""
import math
from pathlib import Path
import sys
from typing import NamedTuple
import unittest

from truehd_fourth import audio_unit, evolution, fourth, header, matrix as fourth_matrix, minor, plain_block
from truehd_matrix import segment
from truehd_probe import BED, ISF, MIXED
from truehd_render import LAYOUTS, RenderCase, objects


# TrueHD Table 19 and TS 103 190-2 Annex A.2.1. M, U and L in source order.
FORMATS = {2: (ISF, '7300'), 3: ('1f9ed130', '9500'), 4: ('1f9ee140', '7530')}
MODES = {'2.0': '2', '5.1': '5', '7.1': '7', '5.1.2': '502',
         '5.1.4': '504', '7.1.2': '702', '7.1.4': '704'}


def isf_rows(code, target):
    # Read only the decimal coefficient arrays. Select the mode, index the raw
    # ring rows and place speakers independently of the renderer's labelled views.
    mode = '704' if target == '9.1.6' else MODES[target]
    cols = sum(map(int, mode))
    body = TABLES.split(f'float SR{code}_to_{mode}[]{{', 1)[1].split('};', 1)[0]
    values = [float(literal.strip()[:-1]) for literal in body.split(',') if literal.strip()]
    if len(values) != cols * sum(map(int, code)):
        raise ValueError(f'unexpected SR{code} to {mode} matrix dimensions')
    rows = []
    for offset in range(0, len(values), cols):
        row = values[offset:offset + cols]
        if target == '9.1.6':
            # Neutral ID 4 maps only the shared 7.1.4 roles, leaving wide and top side silent.
            row = row[:7] + [0, 0] + row[7:9] + [0, 0] + row[9:]
        if target != '2.0':
            row.insert(3, 0)  # LFE is absent from every ISF output matrix.
        rows.append(row)
    return rows


EXPANDED = ('7.1.6', '9.1.4', '9.1.6')


def overlap_rows(code, target):
    # Direct power-domain oracle for the OOA signed-overlap rule.
    outputs = LAYOUTS[target].split()
    rows = []
    base = {'5.1.6': '5.1.4', '9.1': '7.1', '9.1.2': '7.1.2'}.get(target, '7.1.4')
    for row in isf_rows(code, base):
        gains = dict(zip(LAYOUTS[base].split(), row))
        for left, middle, right, t in (('L', 'Lw', 'Ls', .2929 / .5), ('R', 'Rw', 'Rs', .2929 / .5),
                                       ('Tfl', 'Tsl', 'Tbl', .5), ('Tfr', 'Tsr', 'Tbr', .5)):
            if middle not in outputs or middle in gains:
                continue
            a, b = gains[left], gains[right]
            if a * b <= 0:
                gains[middle] = 0
                continue
            energy = 1 / ((1 - t) / a**2 + t / b**2)
            gains[left] = math.copysign(math.sqrt(max(0, a*a - (1-t)*energy)), a)
            gains[right] = math.copysign(math.sqrt(max(0, b*b - t*energy)), b)
            gains[middle] = math.copysign(math.sqrt(energy), a)
        rows.append([gains[role] for role in outputs])
    return rows


def oamd(program, gains, dynamic=0, *, trim=None):
    # Default object element, 16-sample offset, one update, 64-sample ramp.
    timing = '0101' + '000' + '000000' + '1110001' + '1'
    states = ''
    for i, gain in enumerate(gains):
        if gain is None:
            states += '10'  # Inactive, no additional data.
            continue
        basic = {0: '00', 3: '10001100', -6: '10010100'}[gain]
        states += '0' + basic + '1'  # Active, gain, default priority.
        if i >= len(gains) - dynamic:
            # The last two slots are points at the front left and right corners.
            x = 62 if i == len(gains) - 1 else 0
            states += f'{x:06b}000000100000' + '00010000'
        states += '0'
    return objects(f'{len(gains)-1:05b}0' + program, states, timing=timing, trim=trim)


def stimulus(meaning, program, count, dynamic=0):
    gains = [(0, -6, 3)[i % 3] for i in range(count)]
    revised = [(-6, 3, 0)[i % 3] for i in range(count)]
    # Simultaneous signed mix, each column in isolation, then the full mix at
    # steady gain. Book 0 with step 14 gives a scale of 2^14 / 2^23.
    mix = [(-1)**i * (21 + 3*i) for i in range(count)]
    rows = [mix] + [[value if i == j else 0 for j in range(count)]
                    for i, value in enumerate(mix)] + [mix]
    data = bytearray()
    order = list(range(count))
    for index, row in enumerate(rows):
        extra = b''
        if index == 0:
            extra = evolution(oamd(program, gains, dynamic), offset=7)
        elif index == 7:
            # The second update is sent before the restart and takes effect after it.
            extra = evolution(oamd(program, revised, dynamic), offset=35)
        if index == 8:
            # New restart, rotated coded columns, no new metadata. Each AU
            # has 40 identical sample rows, so its XOR check is zero.
            order = order[1:] + order[:1]
        values = [row[i] for i in order]
        if index in (0, 8):
            data += fourth(meaning, 0, time=40 * index, values=values, steps=[14] * count,
                           assignment=order, extra=extra)
        else:
            data += minor(index, values, extra=extra)

    # Interpolate linear source amplitudes independently of speaker placement.
    # The two non-overlapping ramps start at samples 23 and 331.
    levels = [(10**(a / 20), 10**(b / 20)) for a, b in zip(gains, revised)]
    amplitudes = []
    for sample in range(len(rows) * 40):
        first = min(1, max(0, (sample - (7 + 16) + 1) / 65))
        second = min(1, max(0, (sample - (7 * 40 + 35 + 16) + 1) / 65))
        amplitudes.append([x / 512 * (a * (first - second) + b * second)
                           for x, (a, b) in zip(rows[sample // 40], levels)])
    return data, amplitudes


def mixed_stimulus():
    # C and LFE, SR7300, two dynamic points.
    program = '0111' + '0001' + f'{6:010b}' + '010' + '00001'
    return stimulus(MIXED, program, 14, dynamic=2)


def reference(amplitudes, matrix):
    columns = list(zip(*matrix))
    return [tuple(math.fsum(x * c for x, c in zip(inputs, column)) for column in columns)
            for inputs in amplitudes]


class Control(NamedTuple):
    warp: bool = False
    centre: float = 0
    surround: float = 0
    height: float = 0
    listener: float = 0
    upper: float = 0

    def bits(self, count, *, config=None, exempt=None):
        # TS 103 420 §5.5.12: presence bits run from listener to centre,
        # while the values follow in the reverse order.
        levels = {6: 0, -3: 6, -6: 8, -12: 12, -16: 14, -36: 15}
        fields = (self.centre, self.surround, self.height, self.upper, self.listener)
        entry = '00' + ''.join('1' if v else '0' for v in reversed(fields))
        entry += ''.join(f'{levels[v]:04b}' for v in fields[:3] if v)
        entry += ''.join(f'{int(v > 0)}{int(abs(v)*16)-1:04b}' for v in fields[3:] if v)
        entries = entry * 9 if config is None else '1' * config + entry + '1' * (8 - config)
        if exempt is None:
            exempt = {count - 1}
        return f'{int(self.warp):02b}0010' + entries + '1' + ''.join(str(int(i in exempt)) for i in range(count))


ANGULAR = (Control(True, 6, -16, -3, .125, -.375),
           Control(False, -6, -36, -6, -.5, .625),
           Control(True, 6, -12, -3, -.25, .25))

# Signed power redistribution and the 5.1.4 control residual use different
# source tables. Build the latter from room lines, without native gain APIs.
ROOM = {'L': (0, 0), 'R': (1, 0), 'C': (.5, 0),
        'Lw': (0, .2929), 'Rw': (1, .2929), 'Ls': (0, .5), 'Rs': (1, .5),
        'Lb': (0, 1), 'Rb': (1, 1), 'Tfl': (.25, .25), 'Tfr': (.75, .25),
        'Tsl': (.25, .5), 'Tsr': (.75, .5), 'Tbl': (.25, .75), 'Tbr': (.75, .75)}


def pan(outputs, role, y):
    def pair(points, location):
        low, *rest = sorted(points)
        if location <= low:
            return [(low, 1)]
        for high in rest:
            if location < high:
                phase = math.pi / 2 * (location - low) / (high - low)
                return [(low, math.cos(phase)), (high, math.sin(phase))]
            low = high
        return [(low, 1)]

    top = role.startswith('T') and any(name.startswith('T') for name in outputs)
    lines = {}
    for index, name in enumerate(outputs):
        if name == 'LFE' or name.startswith('T') != top:
            continue
        x, depth = ROOM[name]
        lines.setdefault(depth, {})[x] = index
    result = [0.] * len(outputs)
    for depth, depth_gain in pair(lines, y):
        for x, lateral in pair(lines[depth], ROOM[role][0]):
            result[lines[depth][x]] = lateral * depth_gain
    return result


def angular_rows(code, target, profile, control, *, playback=None, exempt=None):
    playback = playback or target
    outputs = LAYOUTS[target].split()
    base = (overlap_rows if profile == 5 else isf_rows)(code, target)
    if exempt is None:
        exempt = {len(base) - 1}
    sends = isf_rows(code, '5.1.4')
    roles = LAYOUTS['5.1.4'].split()
    result = []
    for i, (row, ref) in enumerate(zip(base, sends)):
        # Exemption bypasses trim and balance, leaving warp independent.
        applied = Control() if profile == 1 or i in exempt else control
        middle = i < int(code[0])
        balance = applied.listener if middle else applied.upper
        height = 0 if middle else applied.height
        alpha = 10**(height / 20)
        residual = [0.] * len(outputs)
        for role, send in zip(roles, ref):
            if not send:
                continue
            old = ROOM[role][1]
            warped = min(1, 2 * old) if control.warp and playback.startswith('5.1') else old
            y = warped + abs(balance) * ((1 if balance > 0 else 0) - warped)
            db = max(height + applied.surround * min(2*y, 1), min(applied.surround, applied.height))
            if playback == '2.0' and middle and role == 'C':
                db += applied.centre * min(1, max(0, (.15 - y) / .1))
            gain = 10**(db / 20)
            for j, (after, before) in enumerate(zip(pan(outputs, role, y), pan(outputs, role, old))):
                residual[j] += send * (gain * after - alpha * before)
        result.append([alpha * x + correction for x, correction in zip(row, residual)])
    return result


def polar_projection(physical):
    # 704 virtual columns in output order. LFE has no ISF sends.
    virtual = [(30, 0), (-30, 0), (0, 0), None, (90, 0), (-90, 0), (135, 0), (-135, 0),
               (30, 30), (-30, 30), (135, 30), (-135, 30)]

    def ray(source):
        if source is None:
            return [0] * len(physical)
        if source in physical:
            return [float(source == dest) for dest in physical]
        # The haversine of the angular separation is a quarter of the
        # squared chord. Its constant factor cancels under normalization.
        a, e = map(math.radians, source)
        weights = []
        for dest in physical:
            if dest is None:
                weights.append(0)
                continue
            b, f = map(math.radians, dest)
            h = math.sin((e-f)/2)**2 + math.cos(e) * math.cos(f) * math.sin((a-b)/2)**2
            weights.append(1 / h)
        norm = math.hypot(*weights)
        return [w / norm for w in weights]

    return [ray(source) for source in virtual]


def changing_stream(fmt, controls, scale, clock):
    # TrueHD Tables 18–19. Add independent LFE and LFE2 columns wherever
    # the ring count leaves room in the 16-channel fourth presentation.
    meaning, code = FORMATS[fmt]
    program = f'0010{fmt:03b}'
    count = sum(map(int, code))
    if fmt in (2, 3):
        meaning = {2: '2f9eb18c0880', 3: '2f9ef18c08c0'}[fmt]
        program = f'00110001{0x204:010b}{fmt:03b}'
        count += 2
    gains = [[(0, 3, -6)[(i + k) % 3] for i in range(count)] for k in range(3)]
    gains[1][-2] = None
    # Interrupt the first ramp, then queue the third event across a major sync.
    offsets = (7, 5, 71 if scale == 2 and clock == 'pcm' else 35)
    events = {index: evolution(oamd(program, levels, trim=control.bits(count)), offset)
              for index, offset, levels, control in zip((0, 1, 7), offsets, gains, controls)}
    mixed = [[(-1)**(au+i) * (11 + (7*i + 19*au) % 45) for i in range(count)] for au in range(10)]
    # Isolate each source at steady gain after the last transition.
    signals = mixed + [[v if i == j else 0 for i, v in enumerate(mixed[0])] for j in range(count)]
    encoded = bytearray()
    order = list(range(count))
    for au, row in enumerate(signals):
        if au == 8:
            order = order[1:] + order[:1]
        values = [row[i] for i in order]
        extra = events.get(au, b'')
        if au in (0, 8):
            encoded += fourth(meaning, 0, time=40 * scale * au, rate=scale-1, values=values,
                              steps=[14] * count, assignment=order, extra=extra)
        else:
            encoded += minor(au, values, size=40 * scale, extra=extra)
    return encoded, signals, gains


def changing_reference(fmt, stream, controls, scale, clock, target, profile):
    _, signals, gains = stream
    outputs = LAYOUTS[target].split()
    low = [float(role == 'LFE') for role in outputs]
    snapshots = []
    for levels, control in zip(gains, controls):
        rings = angular_rows(FORMATS[fmt][1], target, profile, control)
        matrix = ([low, low] if fmt in (2, 3) else []) + rings
        inputs = [[0 if db is None else v / 512 * 10**(db / 20) for v, db in zip(row, levels)]
                  for row in signals]
        snapshots.append(reference(inputs, matrix))
    # The first ramp is interrupted. Superpose the separately rendered
    # endpoint responses rather than interpolating gains inside the matrix.
    a, b, c = {(1, 'pcm'): (23, 61, 331), (2, 'pcm'): (39, 117, 663),
               (2, 'metadata-48k'): (46, 122, 662)}[scale, clock]
    length = 64 * scale + 1
    pcm = []
    for au, endpoints in enumerate(zip(*snapshots)):
        for n in range(40 * scale * au, 40 * scale * (au + 1)):
            first = min(b-a, max(0, n-a+1)) / length
            second = min(length, max(0, n-b+1)) / length
            third = min(length, max(0, n-c+1)) / length
            pcm.append(tuple(x * first * (1-second) + y * (second-third) + z * third
                             for x, y, z in zip(*endpoints)))
    return pcm


# Exempt interleaved M, U and L slots. The mask changes with the endpoint.
EXEMPT = ({0, 3, 7, 11, 13}, {1, 5, 8, 12}, {2, 4, 9, 14})


def shared_angular_stream(clock, *, interleaved=False):
    """96 kHz SR7530. FBA masks 15, 14 and 12 share a changing prefix."""
    # Each declaration has two blocks. At the second, every third slot
    # switches off, the next moves to -6 dB, the last reuses its gain.
    timing = '0101001' + '0000001110001' + '0000011110000' + '1'
    events = {}
    # AU 1 and AU 2 optionally queue both transitions. AU 7 and AU 8 then
    # restate the earlier one while its successor is already pending.
    announcements = ((0,), (1, 7, 8), (2, 15, 16)) if interleaved else ((0,), (7, 8), (15, 16))
    scale = 1 if clock == 'pcm' else 2
    for phase, (anchor, end) in enumerate(((0, 685), (653, 1319), (1287, 1920))):
        second = ('10', '001' + '10010100' + '10', '0100')
        states = ''.join('00010' + second[(i + phase) % 3] for i in range(15))
        trim = ANGULAR[phase].bits(15, exempt=EXEMPT[phase])
        payload = objects('01110' + '0' + '0010' + '100', states, timing=timing, trim=trim)
        # Odd PCM instants round up when authored on the metadata clock.
        start = (anchor + scale - 1) // scale
        duration = (end + scale - 1) // scale - start
        for au in announcements[phase]:
            events[au] = evolution(payload, start - au * 80 // scale, duration=duration)

    data, sources = bytearray(), []
    change = fourth_matrix([(3, 5, 0, 0, {3: -16, 12: 40})], [1, -1], channels=15)
    check = 0
    for au in range(24):
        phase, local = divmod(au, 8)
        # Rotate the matrix output from M4 to U2 to L2.
        rotate = 5 * phase
        order = [(i + rotate) % 15 for i in range(15)]
        time = (65521 + au * 80) % 65536
        values = [(-1)**(au+i) * (11 + (7*i + 19*au) % 45) for i in range(15)]
        first = ((0, 2, 6, 8), (0, 0, 6, 8), (0, 0, 0, 8))[phase]
        parts = []
        for lo, hi, sync in zip(first, (2, 6, 8, 15), (0x31ea, 0x31ea, 0x31eb, 0x31ec)):
            if local:
                part = plain_block(values[lo:hi], size=80)
            elif hi == 15:
                part = segment(lo, values[lo:], sync=sync, time=time, check=check, assignment=order,
                               lengths=(80,), steps=[0]*8 + [14]*7, controls=change)
                check = 0
            else:
                part = segment(lo, values[lo:hi], sync=sync, time=time, lengths=(80,), steps=[14]*hi)
            parts.append(part)
        head = b'' if local else header(FORMATS[4][0], 3-phase, rate=1)
        data += audio_unit(head, parts, events.get(au, b''), time - 80, 27 if au == 23 else 0)

        # 31EC overwrites shared column 3 using the fourth substream's
        # column 12 before ch_assign. The other columns cancel in the XOR.
        # Steps of 2^14, five fractional bits and a Q16 tick leave
        # a denominator of 2^(5+16-14) before the integer floor.
        base = (local - 16) * values[3] + (40 - local) * values[12]
        for n in range(80):
            x = (base * 65536 + 819 * n * (values[3] - values[12])) // 128
            for byte in ((x & 0xffffff) << 3).to_bytes(4, 'big'):
                check ^= byte
            row = [v / 512 for v in values]
            row[3] = x / 2**23
            sources.append(row[-rotate:] + row[:-rotate])
    return data, sources[:-27]


def shared_reference(sources, clock, target, profile):
    # Render the two endpoint responses separately. The second block
    # interrupts the first after exactly 64 of its 129 steps.
    starts = (32, 685, 1319) if clock == 'pcm' else (32, 686, 1320)
    old = [[0.] * len(LAYOUTS[target].split())] * 15
    pcm = [tuple(old[0])] * starts[0]
    for phase, (start, end) in enumerate(zip(starts, (*starts[1:], len(sources)))):
        full = angular_rows('7530', target, profile, ANGULAR[phase], exempt=EXEMPT[phase])
        updated = [[x * (0., 10**(-6/20), 1.)[(i+phase) % 3] for x in row] for i, row in enumerate(full)]
        endpoints = (reference(sources[start:end], matrix) for matrix in (old, full, updated))
        for n, rows in enumerate(zip(*endpoints)):
            p, q = min(64, n+1) / 129, min(65, max(0, n-63)) / 65
            pcm.append(tuple((a*(1-p) + b*p)*(1-q) + c*q for a, b, c in zip(*rows)))
        old = updated
    return pcm


class TruehdRenderIsfTests(RenderCase):
    def test_angular_controls_after_shared_matrix_reassignment(self):
        for clock in ('pcm', 'metadata-48k'):
            data, sources = shared_angular_stream(clock, interleaved=True)
            for target, profile, name in (('2.0', 3, 'ooa-isf-reference-v1'),
                                          ('7.1.4', 3, 'ooa-isf-reference-v1'),
                                          ('9.1.6', 4, 'ooa-isf-916-approx-v1'),
                                          ('5.1.6', 5, 'ooa-isf-overlap-v1')):
                with self.subTest(target=target, clock=clock):
                    raw = self.render(data, target, '--profile', name, '--evolution-clock', clock)
                    self.compare(raw, shared_reference(sources, clock, target, profile), delta=2e-7)

    def test_polar_trim_reannounced_across_restart(self):
        # M1, M4 and U1 stay constant. Only the control transition can
        # reverse the polarity of R (stereo) or Tfr (top-front pair).
        values = [64, 0, 0, -96, 0, 0, 0, 64, 0, 0]
        order = [*range(1, 10), 0]
        rotated = [values[i] for i in order]
        front = [(30, 0), (-30, 0)]
        room = front + [(0, 0), None, (110, 0), (-110, 0), (30, 30), (-30, 30)]
        for target, config, speakers in (('2.0', 0, front), ('5.1.2-top-front', 4, room)):
            with self.subTest(target=target):
                # Only the physical target has custom trim. The virtual
                # 7.1.4 configuration (index 8) retains the default.
                first, second = [oamd('0010010', [0] * 10, trim=c.bits(10, config=config))
                                 for c in ANGULAR[:2]]
                data = fourth(ISF, 0, values=values, steps=[14] * 10, extra=evolution(first, 0))
                data += b''.join(minor(i, values) for i in range(1, 6))
                data += minor(6, values, extra=evolution(second, 80))
                data += minor(7, values, extra=evolution(second, 40))

                def restart(payload):
                    return fourth(ISF, 0, time=320, values=rotated, assignment=order,
                                  steps=[14] * 10, extra=evolution(payload, 0))

                tail = minor(9, rotated, extra=evolution(second, 0)) + minor(10, rotated) + minor(11, rotated)
                opts = ('--profile', 'ooa-polar-v1')
                raw = self.render(data + restart(second) + tail, target, *opts)
                # A different trim at the same anchor conflicts even when
                # all source gains and slot identities are identical.
                self.render(data + restart(first) + tail, target, *opts, error='conflicting_oamd_time')

                inputs = [[x / 512 for x in values]]
                virtual = []
                for control in ANGULAR[:2]:
                    matrix = angular_rows('7300', '7.1.4', 3, control, playback=target)
                    virtual.append(reference(inputs, matrix)[0])
                endpoints = reference(virtual, polar_projection(speakers))
                # AUs 6, 7 and 8 all announce sample 336. AU 9 restates
                # the same target at 376, restarting from 40/65 progress.
                expected = []
                for n in range(480):
                    fade = min(65, max(0, n - 16 + 1)) / 65
                    change = min(40, max(0, n - 336 + 1)) / 65
                    change += (1 - 40/65) * min(65, max(0, n - 376 + 1)) / 65
                    expected.append(tuple((fade - change) * a + change * b for a, b in zip(*endpoints)))
                self.compare(raw, expected)

    def test_angular_updates_across_a_restart(self):
        cases = [('ooa-isf-reference-v1', 3, ('2.0', '5.1.4', '7.1.4')),
                 ('ooa-isf-916-approx-v1', 4, ('9.1.6',)),
                 ('ooa-isf-overlap-v1', 5, ('5.1.6', '7.1.6', '9.1', '9.1.2', '9.1.4', '9.1.6'))]
        for fmt, scale, clock in ((2, 1, 'pcm'), (3, 2, 'metadata-48k'), (4, 2, 'pcm')):
            stream = changing_stream(fmt, ANGULAR, scale, clock)
            for name, profile, targets in cases:
                for target in targets:
                    with self.subTest(fmt=fmt, target=target, profile=profile, clock=clock):
                        opts = ('--profile', name, '--evolution-clock', clock)
                        expected = changing_reference(fmt, stream, ANGULAR, scale, clock, target, profile)
                        raw = self.render(stream[0], target, *opts)
                        self.compare(raw, expected, delta=2e-7)
                        # The range begins during the interrupted ramp and
                        # extends beyond the column rotation and pending event.
                        start, length = 47 * scale, 345 * scale
                        block = self.render(stream[0], target, *opts, '--start-sample', str(start),
                                            '--frames', str(length))
                        stride = 4 * len(expected[0])
                        self.assertEqual(block, raw[start*stride:(start+length)*stride])

    def test_height_only_controls_keep_the_legacy_contracts(self):
        # With no surround trim the upper and lower ring gains are constant
        # within each endpoint. ID 1 is neutral, IDs 2 and 3 apply height.
        controls = tuple(Control(height=db) for db in (-12, -3, -36))
        stream = changing_stream(4, controls, 1, 'pcm')
        target = '5.1.4'
        neutral = self.render(stream[0], target)
        room = self.render(stream[0], target, '--profile', 'ooa-room-v1')
        self.compare(neutral, changing_reference(4, stream, controls, 1, 'pcm', target, 1), delta=2e-7)
        self.compare(room, changing_reference(4, stream, controls, 1, 'pcm', target, 2), delta=2e-7)
        self.assertEqual(room, self.render(stream[0], target, '--profile', 'ooa-isf-reference-v1'))

        data = changing_stream(4, ANGULAR, 1, 'pcm')[0]
        self.render(data, target, error='unsupported_balance')
        self.render(data, target, '--profile', 'ooa-room-v1', error='unsupported_warp')
        self.render(data, '7.1.4', '--profile', 'ooa-room-v1', error='unsupported_balance')
        varying = changing_stream(4, (Control(surround=-12, height=-3),) * 3, 1, 'pcm')[0]
        self.render(varying, target, '--profile', 'ooa-room-v1', error='unsupported_isf_trim')

    def test_top_front_pair_does_not_use_the_top_side_matrix(self):
        data, _ = stimulus(ISF, '0010010', 10)
        for profile in ('native-room-s420-s448-v2', 'ooa-room-v1', 'ooa-isf-reference-v1',
                        'ooa-isf-916-approx-v1', 'ooa-isf-overlap-v1'):
            with self.subTest(profile=profile):
                self.render(data, '5.1.2-top-front', '--profile', profile, error='missing_isf_matrix')

    def test_signed_ring_responses(self):
        for fmt, (meaning, code) in FORMATS.items():
            data, amplitudes = stimulus(meaning, f'0010{fmt:03b}', sum(map(int, code)))
            for target in MODES:
                with self.subTest(code=code, target=target):
                    expected = reference(amplitudes, isf_rows(code, target))
                    self.compare(self.render(data, target), expected)
            with self.subTest(code=code, target='9.1.6'):
                self.render(data, '9.1.6', error='missing_isf_matrix')
                raw = self.render(data, '9.1.6', '--profile', 'ooa-isf-916-approx-v1')
                self.compare(raw, reference(amplitudes, isf_rows(code, '9.1.6')))
            # The explicit 9.1.6 approximation is specific to that room.
            for target in ('7.1.6', '9.1.4'):
                with self.subTest(code=code, target=target):
                    self.render(data, target, error='missing_isf_matrix')
                    self.render(data, target, '--profile', 'ooa-isf-916-approx-v1', error='missing_isf_matrix')

    def test_overlap_signed_ring_responses(self):
        for fmt, (meaning, code) in FORMATS.items():
            data, amplitudes = stimulus(meaning, f'0010{fmt:03b}', sum(map(int, code)))
            for target in EXPANDED:
                with self.subTest(code=code, target=target):
                    expected = reference(amplitudes, overlap_rows(code, target))
                    raw = self.render(data, target, '--profile', 'ooa-isf-overlap-v1')
                    self.compare(raw, expected)
                    for index, name in enumerate(LAYOUTS[target].split()):
                        if name in ('Lw', 'Rw', 'Tsl', 'Tsr'):
                            self.assertGreater(max(abs(row[index]) for row in expected), 1e-6)

    def test_bed_rings_and_points(self):
        # C folds to stereo. LFE contributes only to a physical LFE.
        data, amplitudes = mixed_stimulus()
        for target in ('2.0', '5.1', '7.1.4', *EXPANDED):
            with self.subTest(target=target):
                opts = ('--profile', 'ooa-isf-overlap-v1') if target in EXPANDED else ()
                rings = (overlap_rows if opts else isf_rows)('7300', target)
                outputs = range(len(rings[0]))
                direct = [[float(i == j) for j in outputs] for i in range(4)]
                bed = [[math.sqrt(.5)] * 2, [0, 0]] if target == '2.0' else direct[2:]
                expected = reference(amplitudes, bed + rings + direct[:2])
                self.compare(self.render(data, target, *opts), expected)
                for start, length in ((51, 283), (333, 159)):
                    raw = self.render(data, target, *opts, '--start-sample', str(start), '--frames', str(length))
                    self.compare(raw, expected[start:start + length])

    def test_bed_fold_down(self):
        # S448 Table 6. Width folds to front, top side splits between
        # top front and top rear. All other Table 18 speakers send directly.
        data, amplitudes = stimulus(BED, '0001' + '0001' + f'{0x1ff:010b}', 16)
        sources = 'L R C LFE Ls Rs Lb Rb Tfl Tfr Tsl Tsr Tbl Tbr Lw Rw'.split()
        folds = {'Lw': ['L'], 'Rw': ['R'], 'Tsl': ['Tfl', 'Tbl'], 'Tsr': ['Tfr', 'Tbr']}
        for target in ('7.1.4', '7.1.6', '9.1.4'):
            with self.subTest(target=target):
                speakers = LAYOUTS[target].split()
                matrix = []
                for src in sources:
                    destinations = [src] if src in speakers else folds[src]
                    gain = 1 if src in speakers else math.sqrt(.5)
                    matrix.append([gain if dst in destinations else 0 for dst in speakers])
                self.compare(self.render(data, target), reference(amplitudes, matrix))

    def test_dual_lfe(self):
        # Table 18 bits 2 and 9. LFE and LFE2 have independent signed
        # signals and source gains, both feeding the single physical LFE.
        data, amplitudes = stimulus('2f9e108c0800', '0001' + '0001' + f'{0x204:010b}', 2)
        for target in ('5.1', '2.0'):
            with self.subTest(target=target):
                route = [float(dst == 'LFE') for dst in LAYOUTS[target].split()]
                self.compare(self.render(data, target), reference(amplitudes, [route, route]))


if __name__ == '__main__':
    TruehdRenderIsfTests.exe = sys.argv.pop(1)
    TABLES = Path(sys.argv.pop(1)).read_text(encoding='ascii')
    unittest.main()
