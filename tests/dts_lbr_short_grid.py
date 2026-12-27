# SPDX-License-Identifier: Apache-2.0
"""DTS Express four-band residuals and their equal-frequency eight-band projections."""
import argparse
from array import array
from math import cos, isfinite, pi, sin, sqrt
import subprocess
import sys

from dts_express import run, subwoofer, wrap
from fixtures.dts_lbr_residual import chunk, le


RATES = {32000: 2, 44100: 6, 48000: 12}
# Output Hz, sample-rate code, bandwidth, grid clock Hz, transform lines, sync distance.
SHARED_CLOCKS = (
    (12000, 10, 8, 48000, 32, 2), (22050, 5, 16, 44100, 64, 4),
    (24000, 11, 16, 48000, 64, 8), (44100, 6, 24, 44100, 128, 1),
    (48000, 12, 24, 48000, 128, 8))
# Position, sign and distinct scale for each channel's bands 2 and 3.
PULSES = (((40, 1, 46), (81, -1, 44)), ((54, -1, 43), (98, 1, 45)))
SILENCE = '1' + '0' * 128
GRID2 = '0' * 8


def envelope(scale):
    return '0011111011' + le(5, 3) + le(scale, 6) + '0001' * 7


def pulse(sample):
    pos, sign, _ = sample
    return '1' + '0' * pos + ('11' if sign > 0 else '10') + '0' * (127 - pos)


def layers(rate, channels, bands, avg='11', *, shared=False, ms=0, left=PULSES[0]):
    # Tables 9-22..27. At 32 kHz both channels of bands 2 and 3 are in
    # TS1. At 44.1/48 kHz the second pass carries the independent right.
    split = 4000 * 32 // rate if channels == 2 else 2
    mask = '0' * 8 if channels == 2 else ''
    primary = (left, PULSES[1]) if split == 4 else (left,)
    grid = ''.join(envelope(scale) for pair in zip(*primary) for _, _, scale in pair)
    upper = envelope(46) * 2 + '11' * 4 if bands == 8 else ''
    grid += upper if bands == 8 else avg
    # Profile 0x90 selects variable-length three-level coding throughout.
    high = le(0x90, 8) + le(8, 4) * (32 * channels)
    high += (mask + SILENCE * channels) * 2 + envelope(46) * (2 * channels) + '0' * 16
    first = le(8, 4) * (8 * channels)
    for b in (2, 3):
        first += (le(ms, 8) if channels == 2 else '') + pulse(left[b - 2])
        if b < split:
            first += pulse(PULSES[1][b - 2])
    first += GRID2
    second = ''
    if bands == 8:
        # Four extra bands carry actual zero symbols and neutral Grid3.
        zero = '1' * 8 + mask + SILENCE
        first += zero * 2
        # Finish shared TS2 with packed zeros, independent of VLC lookahead.
        last = '0' + le(121, 8) * 26 if shared else SILENCE
        second = le(6, 3) + zero + le(7, 3) + '1' * 8 + mask + last
    if channels == 2 and split < bands and not shared:
        second += ''.join(envelope(scale) for _, _, scale in PULSES[1][split - 2:]) + upper + GRID2
        for b in range(split, bands):
            second += mask + pulse(PULSES[1][b - 2]) if b < 4 else '1' * 8 + mask + SILENCE
        second += '0' * 24  # SecChPres lookahead
    return grid, high, first, second


def pair_chunks(parts, pair=0):
    return b''.join(chunk(k + pair, bits) for k, bits in zip((48, 64, 80, 96), parts) if bits)


def stream(rate, channels, bands, parts, *, repeats=2, bitrate=384000):
    return wrap(pair_chunks(parts), groups=channels, sample_code=RATES[rate], flags=0x18 if bands == 4 else 0x10,
                bitrate=bitrate) * repeats


def window(t, size):
    u = sin(pi * (t + 0.5) / size) ** 2
    return sqrt(u ** 3 * (10 - 15 * u + 6 * u ** 2))


def add_impulse(pcm, band, pos, amplitude, bands, lines):
    # Direct short MDCT and long IMDCT sums, independent of DCT-IV folding.
    # Each impulse contributes to two windows on the continuous timeline.
    gain = amplitude * 2 ** -25 * 2 / sqrt(bands)
    for step in (pos // 4, pos // 4 + 1):
        t = pos - 4 * step + 4
        mdct = [cos(pi / 4 * (t + 2.5) * (k + 0.5)) for k in range(4)]
        for i in range(2 * lines):
            phase = pi / lines * (i + lines / 2 + 0.5)
            value = sum(x * cos(phase * (4 * band + k + 0.5)) for k, x in enumerate(mdct))
            pcm[lines * step + i] += gain * window(t, 8) * window(i, 2 * lines) * value


def reference(pulses, bands, repeats=2, lines=128):
    pcm = [0.] * (32 * lines)
    for b, (pos, sign, scale) in enumerate(pulses, 2):
        add_impulse(pcm, b, pos, sign * 0.645 * 2 ** (scale / 2 - 1.75), bands, lines)
    return pcm * repeats


def compare(raw, expected, minimum_db):
    actual = array('f', raw)
    if sys.byteorder == 'big':
        actual.byteswap()
    assert len(actual) == len(expected) * len(expected[0])
    for channel, plane in enumerate(expected):
        error = sum((x - y) ** 2 for x, y in zip(actual[channel::len(expected)], plane))
        power = sum(y * y for y in plane)
        assert power > 0 and error <= power * 10 ** (-minimum_db / 10), (channel, error, power)


def evaluate(tool, ffmpeg, rate, bands, data, expected):
    info, raw = run(tool, data)
    assert info['frames'] == len(expected[0]) and info['sample_rate'] == rate and info['channels'] == len(expected)
    assert not info['fallback_units']
    compare(raw, expected, 110)
    if ffmpeg and bands == 8:
        external = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin',
                                            '-f', 'dts', '-i', '-', '-f', 'f32le', '-'], input=data)
        compare(external, expected, 40)
    return raw


def projections(tool, ffmpeg):
    for bands in (4, 8):
        planes = [reference(pulses, bands) for pulses in PULSES]
        averages = ('11', '') if bands == 4 else ('11',)
        for rate in RATES:
            for channels in (1, 2):
                for avg in averages:
                    data = stream(rate, channels, bands, layers(rate, channels, bands, avg))
                    evaluate(tool, ffmpeg, rate, bands, data, planes[:channels])


def reduced_clocks(tool):
    # Two independent pulses in each of the four bands. The left band 0
    # pulse reaches the following AU, including the final drain frame.
    marks = (((127, 1, 46), (19, -1, 46), *PULSES[0]),
             ((84, -1, 46), (0, 1, 46), *PULSES[1]))
    high = le(0x90, 8) + le(8, 4) * 64
    for band in range(2):
        high += '0' * 8 + ''.join(pulse(channel[band]) for channel in marks)
    high += envelope(46) * 4 + '0' * 16

    # Keep the 1/8 test payload at the same subband spacing. Its output
    # clock changes independently of the four-band residual grid.
    for rate, code, flags, grid_rate, lines in (
            (8000, 0, 8, 32000, 32), (12000, 10, 8, 48000, 32),
            (16000, 1, 16, 32000, 64), (22050, 5, 16, 44100, 64),
            (24000, 11, 16, 48000, 64), (12000, 10, 12, 32000, 48)):
        grid, _, first, second = layers(grid_rate, 2, 4)
        payload = pair_chunks((grid, high, first, second))
        data = b''.join(wrap(payload if i < 3 else b'', groups=2, flags=flags, sample_code=code,
                             init=init, static=i == 0, bitrate=64000)
                        for i, init in enumerate((2, 1, 0, 0)))
        size = 32 * lines
        expected = [[0.] * (4 * size) for _ in marks]
        for plane, channel in zip(expected, marks):
            for band, (pos, sign, scale) in enumerate(channel):
                for au in range(3):
                    add_impulse(plane, band, au * 128 + pos, sign * 0.645 * 2 ** (scale / 2 - 1.75), 4, lines)
        info, raw = run(tool, data)
        assert info['sample_rate'] == rate and info['frames'] == 4 * size and info['speakers'] == ['FL', 'FR']
        assert info['access_units'] == 4 and not info['fallback_units']
        compare(raw, expected, 130)
        assert run(tool, data, preroll=2)[1] == raw[2 * size * 8:]


def surround_images(tool, rate, frames, stereo):
    # Pair 0 carries independent L/R samples. Pair 1 has its own Grid1
    # stereo image. Its ramp must start at pair 1's last gain in the prior AU.
    front = layers(rate, 2, 4)
    front_pcm = run(tool, stream(rate, 2, 4, front, repeats=len(frames), bitrate=64000))[1]
    centre = pair_chunks(layers(rate, 1, 4, left=PULSES[1]), 2)
    for groups, channels in ((6, 4), (15, 6)):
        extra = subwoofer() + centre if groups == 15 else b''

        def unit(rear):
            payload = pair_chunks(front) + pair_chunks(rear, 1) + extra
            return wrap(payload, groups=groups, sample_code=RATES[rate], flags=0x18, bitrate=64000)

        data = b''.join(unit(frame) for frame in frames)
        info, raw = run(tool, data)
        assert info['channels'] == channels and info['speakers'][-2:] == ['Ls', 'Rs']
        actual = array('f', raw)
        for offset, reference_pcm in ((0, front_pcm), (channels - 2, stereo)):
            reference_pair = array('f', reference_pcm)
            for side in (0, 1):
                expected = reference_pair[side::2]
                assert any(expected) and actual[offset + side::channels].tobytes() == expected.tobytes(), (
                    rate, groups, offset, side)
        assert run(tool, data, preroll=1)[1] == raw[4096 * channels * 4:]

        # At the second pair, zero fill can also encode eight balance codes.
        grid, high, first, second = layers(rate, 2, 4, '', shared=True)
        run(tool, unit((grid + '0' * 40, high, first, second)), reject=True)


def front_images(tool, ffmpeg, fixed, ramp, probe):
    # Four coded bands with a 2 kHz split below the last band. Keep each
    # component at a constant byte count, including the variable sync header.
    levels = (1., 1., 2**0.25, 2**-0.25, 2**0.75, 2**-0.75, 2**1.25, 2**-1.25)
    indices = (((2,) * 4, (5,) * 4), ((0, 2, 4, 6), (1, 3, 5, 7)))
    for rate, code, flags, clock, lines, distance in SHARED_CLOCKS:
        # Pulse positions 8 and 116 sample the first and last ramps.
        expected = [[], []]
        previous = [1., 1.]
        for i in range(10):
            for side, codes in enumerate(indices[i % 2]):
                gains = ((3 * previous[side] + levels[codes[0]]) / 4 * (-1 if side else 1),
                         (3 * levels[codes[2]] + 5 * levels[codes[3]]) / 8)
                previous[side] = levels[codes[3]]
                marks = [(t, sign * g, level) for (t, sign, level), g in zip(probe, gains)]
                expected[side].extend(reference(marks, 4, repeats=1, lines=lines))
        expected.append(reference(PULSES[1], 4, repeats=10, lines=lines))

        def encode(bands, suffix):
            # The optional eight-band projection adds explicit zeros above
            # band 3 and supplies a sync header in every AU for FFmpeg.
            projection = bands == 8
            size = 1024 if projection else 512
            limit = {32: 0x14, 64: 8, 128: 16}[lines] if projection else flags
            step = 1 if projection else distance
            centre = pair_chunks(layers(clock, 1, bands, left=PULSES[1]), 1)
            data = b''
            for i in range(10):
                avg = '' if suffix or i % 2 else '11'
                grid, high, first, second = layers(clock, 2, bands, avg, shared=True, ms=1, left=probe)
                grid += (ramp if i % 2 else fixed) + ('01' * 8 if projection else '')
                if suffix:
                    grid += '0000' + '01' * bands  # Table 9-23. Neutral centre.
                payload = pair_chunks((grid, high, first, second)) + centre
                data += wrap(payload, groups=3, flags=limit, sample_code=code, component_bytes=size,
                             bitrate=size * 8 * clock // 4096, static=i == 0, sync_distance=step,
                             init=2 if i == 0 else int(i % step == 0))
            return data

        data = encode(4, True)
        info, raw = run(tool, data)
        assert info['speakers'] == ['FL', 'FR', 'FC'] and info['sample_rate'] == rate
        assert info['frames'] == 10 * 32 * lines and not info['fallback_units']
        compare(raw, expected, 130)
        assert run(tool, encode(4, False))[1] == raw
        assert run(tool, data, preroll=7)[1] == raw[7 * 32 * lines * 12:]
        if ffmpeg:
            other = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin',
                                             '-f', 'dts', '-i', '-', '-f', 'f32le', '-'], input=encode(8, True))
            compare(other, [[x / sqrt(2) for x in ch] for ch in expected], 28)

    # A further channel changes which interpretations consume the whole
    # chunk. Retain both candidates until after parsing the centre.
    grid, high, first, second = layers(48000, 2, 4, '', shared=True)
    neutral = '0000' + '01' * 4
    centre = pair_chunks(layers(48000, 1, 4), 1)
    for tail in ('11' + fixed + neutral, fixed + le(4, 4) + '01' * 4, fixed + neutral[:-5]):
        payload = pair_chunks((grid + tail, high, first, second)) + centre
        run(tool, wrap(payload, groups=3, flags=0x18), reject=True)

    # An independently selected embedded mix ignores gains addressed
    # to the three original channels. The complete bed needs those gains.
    mix = pair_chunks((grid + fixed, high, first, second))
    stereo = run(tool, wrap(mix, groups=2, flags=0x18))[1]
    pair, mono = layers(48000, 2, 4), layers(48000, 1, 4)
    original = run(tool, wrap(pair_chunks(pair) + pair_chunks(mono, 1), groups=3, flags=0x18))[1]
    for minimum in (0, 4):
        suffix = le(minimum, 4) + '01' * 4 + neutral * 2
        image = pair_chunks((grid + fixed + suffix, high, first, second))
        data = chunk(11, '0' * 14) + image + pair_chunks(pair, 1) + pair_chunks(mono, 2)
        unit = wrap(data, groups=3, flags=0x38, bitrate=96000, component_bytes=1024)
        assert run(tool, unit, 'dts-express-stereo')[1] == stereo
        if minimum:
            run(tool, unit, reject=True)
        else:
            assert run(tool, unit)[1] == original


def secondary_images(tool, fixed, probe):
    # V1.3.1 §9.4.8.3. The secondary envelopes precede the Grid3 means
    # and Grid2 flags. Test the direct and escaped codes for mean 16.
    escape = '00100110011' + le(4, 3) + le(16, 5)
    left, right = 2**0.25, 2**-0.75
    partial = [(PULSES[1][0], (116, -left, 44)), ((8, -1, 46), (116, -right, 44))]
    # Band 2 swaps the independent residuals and inverts the first 16
    # samples on the right. Band 3 alternates shared and independent.
    both = [(partial[0][0], probe[1]), (partial[1][0], PULSES[1][1])]
    centre = ((27, -1, 42), (73, 1, 47))
    rows = (('', True), ('11', False), (escape, True), (escape, False), ('11', True))
    for rate, code, flags, clock, lines, _ in SHARED_CLOCKS:
        other = pair_chunks(layers(clock, 2, 4)) + pair_chunks(layers(clock, 1, 4, left=centre), 2)
        grid, high, first, _ = layers(clock, 2, 4, '', ms=1, left=probe)
        scales = ''.join(envelope(scale) for _, _, scale in PULSES[1])
        swapped = le(255, 8) + pulse(PULSES[1][0])
        last = le(0, 8) + pulse(PULSES[1][1]) + '0' * 24
        expected = [reference(marks, 4, len(rows), lines) for marks in (*PULSES, centre)]
        expected += [[], []]

        def encode(plain):
            data = b''
            for i, (avg, full) in enumerate(rows):
                second = scales + ('' if plain else avg) + GRID2 + swapped
                second += last if full else last[:40]
                body = other + pair_chunks((grid + fixed, high, first, second), 1)
                data += wrap(body, groups=7, sample_code=code, flags=flags, component_bytes=1024,
                             bitrate=2 * clock, static=not i, sync_distance=4, init=2 if not i else int(i % 4 == 0))
            return data

        for _, full in rows:
            for side, pulses in enumerate(both if full else partial):
                expected[3 + side].extend(reference(pulses, 4, 1, lines))
        data = encode(False)
        info, raw = run(tool, data)
        assert info['speakers'] == ['FL', 'FR', 'FC', 'Ls', 'Rs'] and info['sample_rate'] == rate
        assert info['frames'] == 32 * lines * len(rows) and not info['fallback_units']
        compare(raw, expected, 130)
        assert raw == run(tool, encode(True))[1]
        assert run(tool, data, preroll=2)[1] == raw[2 * 32 * lines * 5 * 4:]


def spatial(tool, ffmpeg):
    # Table 9-60. A static 2/5 balance followed by a ramp through
    # L=[0,2,4,6], R=[1,3,5,7]. All AUs have only primary time samples.
    fixed = le(2, 4) + le(5, 4) + '01' * 8
    ramp = '0' * 8 + '01' '0001' '0011011' '001100010' + '0011010111' '0000' '1' '0010'
    a, b = 2 ** 0.25, 2 ** -0.75
    # Samples 8 and 116 are 1/4 and 5/8 through their respective ramps.
    # The first starts at the previous AU's last balance. MS bit 0 flips R2.
    probe = ((8, 1, 46), (116, -1, 44))
    front_images(tool, ffmpeg, fixed, ramp, probe)
    secondary_images(tool, fixed, probe)
    swept = (((3 * a + 1) / 4, (3 * 2 ** 0.75 + 5 * 2 ** 1.25) / 8),
             (-(3 * b + 1) / 4, (3 * b + 5 * 2 ** -1.25) / 8))
    # A VLC of 23 takes the channels to codes 32 (maximum) and 35 (mute).
    extreme = le(9, 4) + le(12, 4) + '0011010011110' * 8
    quiet = ((8, 1, 24), (116, -1, 24))
    peak = 2 ** 9.75
    for rate in (44100, 48000):
        for bands in (4, 8):
            frames, expected = [], [[], []]
            for avg, image, pulses, gains in (
                    ('11', fixed, PULSES[0], ((a, a), (b, b))),
                    ('', ramp, probe, swept),
                    ('', fixed, PULSES[0], ((a, a), (b, b))),
                    ('', '0' * 8 + '01' * 8, probe, ((swept[0][0], 1), (swept[1][0], 1))),
                    ('', '', probe, ((1, 1), (1, 1))),
                    ('', extreme, quiet, (((3 + peak) / 4, peak), (-0.75, 0))),
                    ('', fixed, quiet, (((3 * peak + a) / 4, a), (-b / 4, b)))):
                grid, high, first, second = layers(rate, 2, bands, avg, shared=True, ms=1, left=pulses)
                if image:
                    grid += image + ('01' * 8 if bands == 8 else '')
                frames.append((grid, high, first, second))
                for plane, factors in zip(expected, gains):
                    scaled = [(t, sign * gain, scale) for (t, sign, scale), gain in zip(pulses, factors)]
                    plane.extend(reference(scaled, bands, repeats=1))
            data = b''.join(stream(rate, 2, bands, frame, repeats=1, bitrate=64000) for frame in frames)
            stereo = evaluate(tool, ffmpeg, rate, bands, data, expected)
            if bands == 4:
                surround_images(tool, rate, frames, stereo)

    # A complete secondary band overrides the image locally. The next
    # band ends early in TS2 and uses the image on the primary instead.
    grid, high, first, second = layers(48000, 2, 4, '')
    partial = stream(48000, 2, 4, (grid + fixed, high, first, second[:-128]))
    pos, sign, scale = PULSES[0][1]
    expected = [reference((p[0], (pos, sign * gain, scale)), 4) for p, gain in zip(PULSES, (a, b))]
    compare(run(tool, partial)[1], expected, 110)

    # A complete second interpretation with a non-neutral average is
    # still ambiguous. Forty bits of zero fill also encode a stereo image.
    two_readings = '0' * 8 + '0001' * 4 + '1' * 4
    for suffix in ('10' + fixed, '11' + fixed[:-8], '11' + fixed + '1', two_readings, '0' * 40):
        run(tool, stream(48000, 2, 4, (grid + suffix, high, first, '')), reject=True)


def balance_image(code, bands):
    # Table 9-60. The first left group uses a minimum plus a VLC.
    # The right channel and every later group stay at unity.
    delta, symbol = ((0, '01'), (16, '0011010011100'), (23, '0011010011110'))[code // 16]
    return le(code - delta, 4) + le(0, 4) + symbol * 4 + '01' * (2 * bands - 4)


def balance_cases():
    # Signed quarter-octaves from isolated FFmpeg 9.1 impulse ratios.
    steps = (1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 23, 27, 31, 35, 39)
    gains = [1., 1.] + [2 ** (sign * q / 4) for q in steps for sign in (1, -1)]
    gains += [gains[30], 2 ** (-43 / 4), 0.]
    return list(zip([*range(34), 35], gains))


def balance_range(tool, ffmpeg):
    # Isolate the transfer function in one shared band group. The right channel
    # stays at unity. Both pulses arrive after the first 32-sample ramp.
    grid, high, first, second = layers(48000, 2, 8, shared=True, left=((40, 1, 20), (79, -1, 20)))

    def unit(code, init):
        image = balance_image(code, 8)
        return wrap(pair_chunks((grid + image, high, first, second)), groups=2, flags=0x10,
                    bitrate=64000, init=init, static=init == 2)

    cases = balance_cases()
    synced = b''.join(unit(code, 1 if i else 2) for i, (code, _) in enumerate(cases))
    alternate = b''.join(unit(code, i % 2 if i else 2) for i, (code, _) in enumerate(cases))

    def measure(pcm, minimum_db):
        samples = array('f', pcm)
        if sys.byteorder == 'big':
            samples.byteswap()
        assert len(samples) == 8192 * len(cases)
        for i, (code, gain) in enumerate(cases):
            frame = samples[8192 * i:8192 * (i + 1)]
            reference = [v * gain for v in frame[1::2]]
            assert any(frame[1::2])
            error = sum((x - y) ** 2 for x, y in zip(frame[::2], reference))
            assert error <= 10 ** (-minimum_db / 10) * sum(y * y for y in reference), (code, gain, error)

    pcm = run(tool, alternate)[1]
    measure(pcm, 120)
    assert pcm == run(tool, synced)[1]
    for invalid in (34, 36, 37):
        run(tool, unit(0, 2) + unit(invalid, 0), reject=True)
    if ffmpeg:
        raw = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin',
                                       '-f', 'dts', '-i', '-', '-f', 'f32le', '-'], input=synced)
        # The smallest nonzero FFmpeg coefficient gives a gain 0.30% above the model.
        measure(raw, 50)


def prediction_limit(tool):
    # A near-unit first reflection feeds a boosted band back into the next
    # AU. The first overflow occurs in the balance stage, after the IIR.
    _, high, _, second = layers(48000, 2, 8, shared=True)
    grid = envelope(16) * 4 + '11' * 4 + le(14, 4) + le(0, 4) + '01' * 16
    first = le(0, 4) + le(8, 4) * 15 + le(0, 8) + '1' + '11' * 128
    first += le(0, 8) + SILENCE + GRID2 + ('1' * 8 + le(0, 8) + SILENCE) * 2
    unit = stream(48000, 2, 8, (grid, high, first, second), repeats=1)
    _, raw = run(tool, unit * 46)
    assert all(map(isfinite, array('f', raw)))
    run(tool, unit * 47, reject=True)


def boundaries(tool):
    grid, high, first, second = layers(48000, 2, 4)
    # Without TS2 the primary drives both outputs.
    shared = stream(48000, 2, 4, (grid, high, first, ''))
    left = reference(PULSES[0], 4)
    compare(run(tool, shared)[1], [left] * 2, 110)
    # A scaled TS2 can end mid-band. R2 is complete, R3 uses L3.
    partial = stream(48000, 2, 4, (grid, high, first, second[:-128]))
    compare(run(tool, partial)[1], [left, reference((PULSES[1][0], PULSES[0][1]), 4)], 110)
    # The same 26 bits can encode either neutral stereo with avgG3 or
    # a non-neutral left minimum when the average is absent.
    ambiguous = grid + '0' * 8 + '01' * 8
    right_grid = 2 * len(envelope(46))
    # TS2 needs all eight zero flags after a neutral mean, and the mean
    # is optional only at the end of a Grid1 envelope, never after TS1 samples.
    for prefix in ('10', '00100110011' + le(4, 3) + le(17, 5), '11' + '0' * 7 + '1'):
        bad = second[:right_grid] + prefix + second[right_grid:]
        run(tool, stream(48000, 2, 4, (grid, high, first, bad)), reject=True)
    no_flags = second[:right_grid] + '11'
    for bad in ((ambiguous, high, first, ''), (grid[:-2] + '10', high, first, second),
                (grid[:-16], high, first, second), (grid, high, first[:-24], second),
                (grid, high, first[:-8], second), (grid, high, first[:-1] + '1', second),
                (grid, high, first + '1', second), (grid, high, first, no_flags),
                (grid, high, first[:-8] + '11' + GRID2, second),
                (grid, high, first, second + '1')):
        run(tool, stream(48000, 2, 4, bad), reject=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('ooa_streams')
    parser.add_argument('--ffmpeg')
    args = parser.parse_args()
    projections(args.ooa_streams, args.ffmpeg)
    reduced_clocks(args.ooa_streams)
    spatial(args.ooa_streams, args.ffmpeg)
    balance_range(args.ooa_streams, args.ffmpeg)
    boundaries(args.ooa_streams)
    prediction_limit(args.ooa_streams)
