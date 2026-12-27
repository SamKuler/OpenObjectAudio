# SPDX-License-Identifier: Apache-2.0
"""A-JOC PCM from direct IMDCT and QMF sums, impulse convolution, ducking and FIR."""
from array import array
from cmath import exp, pi
from functools import partial
from pathlib import Path
import re
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile, frame, mp4, program, transform_length
import ac4_rate_cli as rates
from ac4_switch_cli import reference
from fixtures.ac4_adaptive import quantizer_program, switching_wet_program, variable_wet_program
from fixtures.ac4_wet import lines, matrix, prediction_packet, wet_program


# Part 1 Table 188. The first controlled QMF hop follows d_ctrl whole
# frames less the PCM delay and six history hops. The two banks peak 577
# samples later. Deliver from the midpoint of the first IMDCT window.
def alignment(n):
    pcm, control = {1920: (288, 1), 2048: (352, 1), 1536: (96, 1),
                    960: (960, 2), 1024: (1056, 2), 768: (672, 2),
                    512: (1312, 4), 384: (864, 4)}[n]
    start = control*n - pcm - 6*64
    return start, n//2 + 577 - start


def tables(header):
    # The companion table test checks these constants against the ETSI
    # attachment and PDF. The sums below start from the coded spectra.
    source = Path(header).read_text(encoding='utf-8')
    qwin = source.split('qwin[640]', 1)[1].split('}', 1)[0]
    coeffs = []
    for region in range(3):
        block = source.split(f'decorr_k{region}[3]', 1)[1].split('};', 1)[0]
        coeffs.append([tuple(map(float, row.split(','))) for row in re.findall(r'\{([^{}]+)\}', block)])
    return array('f', map(float, re.findall(r'float\(([^)]+)\)', qwin))), coeffs


def analyze(n, bins, amplitudes):
    return analyze_blocks(n, [(n, [(k, a) for k in bins]) for a in amplitudes])


def analyze_blocks(n, blocks):
    # Part 1 Pseudocode 65. Place all frames, including the final right
    # half-window, on one time axis. Index each tap from the newest sample.
    pcm = array('f', reference(blocks + [(n, [])], full=n))
    start, trim = alignment(n)
    modulation = [[exp(1j*pi/128 * (sb+.5) * (2*j-1)) for j in range(128)] for sb in range(64)]
    for t in range((n * len(blocks) + trim + 63) // 64):
        last = start + t*64 + 63
        u = [sum(QWIN[i]*pcm[last-i] for i in range(j, 640, 128) if 0 <= last-i < len(pcm))
             for j in range(128)]
        yield [sum(v*m for v, m in zip(u, row)) for row in modulation]


def synthesize(slots, n, count):
    # Pseudocode 66. Scatter each slot directly to its ten synthesis
    # hops, keeping only samples on this segment's delivery timeline.
    _, trim = alignment(n)
    output = [0.] * (count*n)
    modulation = [[exp(1j*pi/128 * (sb+.5) * (2*j-255))/64 for sb in range(64)] for j in range(128)]
    for t, bands in enumerate(slots):
        v = [sum(x*m for x, m in zip(bands, row)).real for row in modulation]
        for i, w in enumerate(QWIN):
            sample = 64*t + i - trim
            if 0 <= sample < len(output):
                output[sample] += w * v[i % 128]
    return output


def response(a, delay, count):
    # Divide the reversed polynomial by the denominator to obtain the
    # all-pass impulse response including its leading delay (Table 198).
    h = [0.] * delay
    for i in range(count - delay):
        numerator = a[-1-i] if i < len(a) else 0.
        h.append(numerator - sum(v*h[-k] for k, v in enumerate(a[1:], 1)))
    return h


def decorrelate(slots, filter_id):
    # Part 1 Pseudocodes 111–114. Convolve the entire sequence per
    # subband. Compute the attenuation from the input per 15-band group.
    out = [[0j] * 64 for _ in slots]
    kernels = [response(region[filter_id], delay, len(slots))
               for region, delay in zip(COEFFS, (7, 10, 12))]
    edges = (*range(10), 11, 14, 18, 23, 35, 64)
    for lo, hi in zip(edges, edges[1:]):
        h = kernels[0 if lo < 7 else 1 if lo < 23 else 2]
        peak = smooth = diff = 0.
        for t, x in enumerate(slots):
            energy = sum(abs(v)**2 for v in x[lo:hi])
            peak = max(peak * .76592833836465, energy)
            smooth = (3*smooth + energy) / 4
            diff = (3*diff + (peak - energy)) / 4
            gain = smooth / (1.5*(diff+1e-9)) if 1.5*diff > smooth else 1.
            for sb in range(lo, hi):
                out[t][sb] = gain * sum(h[t-i]*slots[i][sb] for i in range(t+1))
    return out


def resample(signal, index, phases):
    # Part 2 Table 47. Project each output instant onto the continuous
    # input timeline. Only the phase origin can jump after a splice.
    if index == 13:
        return signal
    n, ticks = rates.LENGTHS[index], rates.TICKS[index]
    hz = 48000 * 5*n / ticks
    output = []
    for au, phase in enumerate(phases):
        for m in range(phase*ticks // 5, (phase+1)*ticks // 5):
            position = (au - phase)*n + m*5*n / ticks
            output.append(rates.filtered_at(signal, position, hz))
    return output


def synthesized_pcm(index, count, wide=False):
    """LFE and three wet matrix outputs before SRC, optionally followed by a dry L/R pair."""
    n = transform_length(index)
    l_bins, r_bins = lines(index)
    left = list(analyze(n, l_bins, (16, 1/16, 1/16, 8, 1)[:count]))
    right = list(analyze(n, r_bins, (2, 8, 1/32, 2, 16)[:count]))
    lfe = analyze(n, (0,), (32, 2, 1, 16, .5)[:count])
    # Part 2 Pseudocode 18. Apply the ramp to each target matrix after
    # multiplication. AU 2 jumps to unity even on shorter transforms.
    # Continue only transmitted ramps across the final synthesis trim.
    slots = n // 64
    ramp = []
    for t in range(len(left)):
        if count == 5 and t >= 4*slots:
            ramp.append(max(0, 1 - (t - 4*slots + 1)/36))
        elif count >= 3 and t >= 2*slots:
            ramp.append(1.)
        else:
            ramp.append(min(1, (t+1)/64))
    coarse, fine = 205/1024, 205/2048
    a, b = 5*coarse, -10*fine
    w = [3*coarse]*3 + [2*coarse]*11 + [-2*coarse]*50
    # Each decorrelator receives a distinct weighted sum of the inputs.
    u0, u1, u2 = [], [], []
    for g, left_bands, right_bands in zip(ramp, left, right):
        u0.append([g*(abs(k)*a*x + 3*fine*b*y) for k, x, y in zip(w, left_bands, right_bands)])
        u1.append([g*2*coarse*a*x for x in left_bands])
        u2.append([g*5*fine*b*y for y in right_bands])
    rows = ([], [], [])
    wet = decorrelate(u0, 0), decorrelate(u1, 2), decorrelate(u2, 1)
    for g, left_bands, right_bands, y0, y1, y2 in zip(ramp, left, right, *wet):
        rows[0].append([g*(a*x + k*p - 2*coarse*q) for x, k, p, q in zip(left_bands, w, y0, y1)])
        rows[1].append([g*(b*x - 3*fine*p + 5*fine*q) for x, p, q in zip(right_bands, y0, y2)])
        rows[2].append([g*4*coarse*p for p in y0])
    for row in (lfe, *rows):
        yield synthesize(row, n, count)
    if wide:
        for source in (left, right):
            row = ([g*coarse*x for x in bands] for g, bands in zip(ramp, source))
            yield synthesize(row, n, count)


def switching_pcm(index, adaptive):
    # The static L and the adaptive mono input use bin 1. Only the
    # adaptive spectra fall by a factor of two at each frame boundary.
    n = transform_length(index)
    slots = n//64
    levels = [8/2**i if adaptive else 8 for i in range(5)]
    source = list(analyze(n, (1,), levels))
    dry = [[1025/1024*x for x in row] for row in source]
    wet = [[0j]*64 for _ in source]
    # Closed-form weights at absolute QMF slots. d0 feeds D0 and
    # d2 feeds D1. Include the zero-input gap in both convolutions.
    def ramp(t, duration):
        return max(0, min(1, (t+1)/duration))

    for filter_id in (0, 1):
        gains = []
        for t in range(len(source)):
            switch = ramp(t-slots, 8) - ramp(t-4*slots, 12)
            off = ramp(t-2*slots-2, 2) - ramp(t-3*slots-1, 1)
            gains.append(820/1024 * (switch-off if filter_id else 1-switch))
        filtered = decorrelate([[g*x for x in row] for g, row in zip(gains, dry)], filter_id)
        for out, g, row in zip(wet, gains, filtered):
            for sb, y in enumerate(row):
                out[sb] += g*y
    lfe = analyze(n, (0,), [4*v for v in levels])
    mixed = ([x+y for x, y in zip(a, b)] for a, b in zip(dry, wet))
    for row in (lfe, mixed, wet):
        yield resample(array('f', synthesize(row, n, 5)), index, range(5))


def quantizer_pcm(index, adaptive):
    # Tables 29–32 give A, W. The decorrelator input |W|A has a
    # separate linear ramp between its own two endpoint products.
    n = transform_length(index)
    slots = n//64
    levels = [8/2**i if adaptive else 8 for i in range(5)]
    source = list(analyze(n, (1,), levels))
    feed, coefficients = [], []
    for t, row in enumerate(source):
        # The third frame interrupts the 64-slot ramp at slot 2.
        # It contracts the grid to one band. The last ramp continues
        # into the filter overlap for a 400-sample frame.
        early = t < 2*slots + 2
        phase = max(0, min(1, (t-slots)/64 if early else (t-4*slots+1)/12))
        targets, excitation = [], []
        for sb, x in enumerate(row):
            band = (int(sb >= 3) + int(sb >= 14)) if early else 0
            a, w = (5+band)*205/1024, (4+band)*205/1024
            b, v = (band-19)*205/2048, (band-5)*205/2048
            targets.append((a + (b-a)*phase, w + (v-w)*phase))
            excitation.append(x * ((1-phase)*abs(w)*a + phase*abs(v)*b))
        feed.append(excitation)
        coefficients.append(targets)
    mixed, wet = [], []
    for row, filtered, gains in zip(source, decorrelate(feed, 0), coefficients):
        wet.append([w*y for (_, w), y in zip(gains, filtered)])
        mixed.append([a*x+y for (a, _), x, y in zip(gains, row, wet[-1])])
    for row in (analyze(n, (0,), [4*v for v in levels]), mixed, wet):
        yield resample(array('f', synthesize(row, n, 5)), index, range(5))


def variable_wet_pcm(index, adaptive):
    n = transform_length(index)
    slots = n//64
    levels = [8/2**i if adaptive else 8 for i in range(5)]
    dry = [[1025/1024*x for x in row] for row in analyze(n, (1,), levels)]
    wet = [[0j]*64 for _ in dry]

    # Independent impulse convolutions on the lifetime of each filter.
    # d0 (D0) survives the first two changes. d2 (D1) exists only
    # during the second AU. Both are new instances in the final AU.
    def contribute(filter_id, start, stop, gain):
        gains = [205/1024*gain(t) for t in range(start, stop)]
        feed = [[g*x for x in row] for g, row in zip(gains, dry[start:stop])]
        for out, g, signal in zip(wet[start:stop], gains, decorrelate(feed, filter_id)):
            for sb, value in enumerate(signal):
                out[sb] += g*value

    contribute(0, 0, 3*slots, lambda t: 4 - max(0, t-slots)/64)
    contribute(1, slots, 2*slots, lambda t: 4*(t-slots)/64)
    for filter_id in (0, 1):
        contribute(filter_id, 4*slots, len(dry), lambda t: 4*min(1, (t+1-4*slots)/12))
    mixed = ([x+y for x, y in zip(a, b)] for a, b in zip(dry, wet))
    for row in (analyze(n, (0,), [4*v for v in levels]), mixed, wet):
        yield resample(array('f', synthesize(row, n, 5)), index, range(5))


def expected_pcm(index, phases, wide=False):
    planes = (resample(row, index, phases) for row in synthesized_pcm(index, len(phases), wide))
    for _ in range(4):
        yield next(planes)
    if wide:
        # The last 14 rows are dry L/R pairs. Each successive pair
        # adds one positive coarse gain step.
        pairs = tuple(planes)
        for gain in range(1, 8):
            for plane in pairs:
                yield [gain*x for x in plane]


class WetObjects(AjocFile):
    kind = 'ac4-ajoc-wet'

    def test_wide_wet_zenith_and_lfe(self):
        from fixtures.ac4_wide import full
        units = [full(i, mode='wet') for i in range(3)]
        report, data = self.run_file(b''.join(units), '--assignment', 'declared')
        self.assertEqual((report['channels'], report['lfe_signal_index'], report['max_decorrelators']),
                         (31, 0, 1))
        pcm = struct.unpack('<190464f', data)
        # Row 0 drives the decorrelator. Row 29 receives only its return.
        # Use direct convolution and the Annex A F0 levels, including the
        # two dependent AUs with no new matrix or metadata points.
        dry, wet = 205/1024, 820/1024
        x = list(analyze(2048, (1,), [8]*3))
        y = decorrelate([[dry*wet*v for v in slot] for slot in x], 0)
        m1 = [[dry*a + wet*b for a, b in zip(xi, yi)] for xi, yi in zip(x, y)]
        z1 = [[wet*b for b in yi] for yi in y]
        for ch, slots in ((0, analyze(2048, (0,), [32]*3)), (1, m1), (30, z1)):
            expected = synthesize(slots, 2048, 3)
            self.assertLess(max(abs(x-y) for x, y in zip(pcm[ch::31], expected)), 4e-9)

    def check_pcm(self, data, index, phases=range(5), wide=False):
        self.check_planes(data, list(expected_pcm(index, phases, wide)))

    def check_planes(self, data, planes):
        samples = len(planes[0])
        actual = struct.unpack(f'<{len(planes)*samples}f', data)
        for ch, expected in enumerate(planes):
            error, i = max((abs(x-y), i) for i, (x, y) in enumerate(zip(actual[ch::len(planes)], expected)))
            # The QMF block and final FIR output are each rounded to
            # float32. Keep the 4e-9 floor for low-level signals.
            tolerance = max(4e-9, max(map(abs, expected)) * 2**-23)
            self.assertLess(error, tolerance, f'signal {ch}, sample {i}')

    def test_time_deltas_across_quantizers(self):
        for index in (13, 12):
            for adaptive in (False, True):
                with self.subTest(index=index, adaptive=adaptive):
                    kind = 'ac4-ajoc-adaptive' if adaptive else self.kind
                    units = quantizer_program(index, adaptive)
                    explicit = quantizer_program(index, adaptive, absolute=True)
                    mixed = self.run_file(b''.join(units), kind=kind)
                    self.assertEqual(mixed, self.run_file(b''.join(explicit), kind=kind))
                    self.check_planes(mixed[1], list(quantizer_pcm(index, adaptive)))

    def test_decorrelator_switches(self):
        for index in (13, 11, 8, 3):
            for adaptive in (False, True):
                with self.subTest(index=index, adaptive=adaptive):
                    kind = 'ac4-ajoc-adaptive' if adaptive else self.kind
                    dense = switching_wet_program(index, adaptive, explicit=True)
                    reference = self.run_file(b''.join(dense), kind=kind)
                    self.check_planes(reference[1], list(switching_pcm(index, adaptive)))
                    sparse = switching_wet_program(index, adaptive)
                    self.assertEqual(self.run_file(b''.join(sparse), kind=kind), reference)

    def test_variable_decorrelator_count(self):
        for index in (13, 11):
            for adaptive in (False, True):
                with self.subTest(index=index, adaptive=adaptive):
                    kind = 'ac4-ajoc-adaptive' if adaptive else self.kind
                    units = variable_wet_program(index, adaptive)
                    report, data = self.run_file(b''.join(units), kind=kind)
                    explicit = variable_wet_program(index, adaptive, absolute=True)
                    self.assertEqual(self.run_file(b''.join(explicit), kind=kind), (report, data))
                    self.assertEqual(report['max_decorrelators'], 3)
                    self.check_planes(data, list(variable_wet_pcm(index, adaptive)))

    def decode_wet(self, index, lfe):
        packets = wet_program(lfe=lfe, index=index)
        raw = b''.join(packets)
        report, data = self.run_file(raw)
        samples = 10240 if index == 13 else rates.TICKS[index]
        stage = 'ajoc_wet_qmf' if index == 13 else 'resampled_ajoc_wet_qmf'
        self.assertEqual((report['profile'], report['stage']), ('ac4_ajoc_wet_objects', stage))
        self.assertEqual((report['max_decorrelators'], report['access_units'], report['frame_rate_index'],
                          report['sample_rate'], report['frames']), (3, 5, index, 48000, samples))
        width = 3 + lfe
        self.assertEqual((report['channels'], report['objects'], report['ajoc_downmix_count'],
                          report['object_count']), (width, width, 5+lfe, width))
        if lfe:
            self.assertEqual(report['lfe_signal_index'], 0)
        else:
            self.assertNotIn('lfe_signal_index', report)
        stride = width*4
        self.assertEqual(self.run_file(raw * 2)[1], data * 2)
        self.assertEqual(self.run_file(raw, '--preroll', '2')[1], data[(2*samples//5)*stride:])
        if index == 13:
            movie = mp4(packets, mode=3+lfe, objects=3)
            self.assertEqual(self.run_file(movie, '--coded-stream', '1', '--timeline', 'movie')[1],
                             data[2015*stride:4150*stride])
            self.run_file(raw, kind='ac4-ajoc-objects', reject=True)
        return data

    def test_reconstruction_and_clock(self):
        for index in range(14):
            with self.subTest(index=index):
                plain = self.decode_wet(index, False)
                data = self.decode_wet(index, True)
                self.check_pcm(data, index)
                # Part 2 Pseudocode 15. LFE bypasses both matrices.
                self.assertEqual(b''.join(data[i+4:i+16] for i in range(0, len(data), 16)), plain)
                if index == 13:
                    # Seven low-band delay slots less the synthesis trim,
                    # followed by a zero window tap.
                    wet = struct.unpack('<30720f', plain)[2::3]
                    self.assertEqual(next(i for i, v in enumerate(wet) if v), 7*64 - 289 + 1)
                    self.assertGreater(max(map(abs, wet)), 1e-4)

    def test_wide_output(self):
        for index in (11, 13):
            with self.subTest(index=index):
                packets = wet_program(lfe=True, index=index, objects=17)
                report, data = self.run_file(b''.join(packets))
                self.assertEqual((report['objects'], report['lfe_signal_index'], report['max_decorrelators']),
                                 (18, 0, 3))
                self.check_pcm(data, index, wide=True)

    def test_fractional_splices(self):
        # Start at phase 4, cross the counter wrap, then splice twice.
        # Zero inherits the next phase. Counter 7 jumps to phase 2 with
        # continuous overlap, QMF, decorrelators and FIR inside segment 3.
        for index in (3, 8, 11):
            with self.subTest(index=index):
                first = wet_program(lfe=True, index=index, counters=(1019, 1020, 1, 2, 3))[:3]
                last = wet_program(lfe=True, index=index, counters=(0, 7, 8, 9, 10))
                raw = b''.join(first + last[:1] + last[:3])
                report, data = self.run_file(raw)
                self.assertEqual(report['access_units'], 7)
                start = 0
                ticks = rates.TICKS[index]
                for phases in ((4, 0, 1), (2,), (3, 2, 3)):
                    stop = start + sum((p+1)*ticks//5 - p*ticks//5 for p in phases)
                    self.check_pcm(data[start*16:stop*16], index, phases)
                    start = stop
                self.assertEqual((report['frames'], len(data)), (start, start*16))
                skip = ticks - 4*ticks//5 + 3*ticks//5
                self.assertEqual(self.run_file(raw, '--preroll', '4')[1], data[skip*16:])

    def test_fractional_movie_cuts(self):
        # Revisit a cut spanning the final AU boundary, with a silent
        # edit and a return to the segment head. Both banks and the FIR
        # operate on the original contiguous source before any cuts.
        for index in (3, 8, 11):
            with self.subTest(index=index):
                packets = wet_program(lfe=True, index=index)
                report, pcm = self.run_file(b''.join(packets))
                origin = 2**35 + 7
                first = 4*rates.TICKS[index]//5 - 11
                cut = (49, origin + 5*first - 1)  # One 240 kHz tick before the first sample.
                data = mp4(packets, mode=4, start=origin, objects=3, index=index,
                           edits=[cut, (3, -1), (31, origin), cut])
                args = ('--coded-stream', '1')
                self.assertEqual(self.run_file(data, *args), (report, pcm))
                summary, audio = self.run_file(data, *args, '--timeline', 'movie')
                excerpt = pcm[first*16:(first+49)*16]
                self.assertEqual(audio, excerpt + bytes(3*16) + pcm[:31*16] + excerpt)
                self.assertEqual((summary['decoded_access_units'], summary['empty_edit_frames']), (5, 3))

    def test_lfe_metadata_and_dimensions(self):
        # §6.2.3.4. DE has three full-band flags and five coefficients
        # per dialogue object. OAMD has a fourth entry, the leading LFE,
        # here with -6 dB and no position. All point objects are inactive.
        dialogue = [(1, 1), (0, 1), (2, 2), (1, 3), (0, 5)]
        fields = [(1, 1), (0, 1), (1, 3), (0, 8), (0, 1), (0, 3), (20, 6), (0, 1)] + [(2, 2)]*3
        altered = frame(4, 0, objects=3, matrix=matrix(0), dialogue=dialogue, update_fields=fields)
        self.assertEqual(self.run_file(altered)[1], self.run_file(frame(4, 0, objects=3, matrix=matrix(0)))[1])
        report, data = self.run_file(frame(4, 0, objects=17, compat=3))
        self.assertEqual((report['objects'], report['max_decorrelators'], len(data)), (18, 0, 18*2048*4))
        self.run_file(frame(4, 0, objects=18, compat=7), reject=True)

    def test_wet_predictor_and_sparse_enable(self):
        # Only the last decorrelator is enabled, so only one sparse mask
        # bit follows the five dry bits. Indices 0 and 6 select D0.
        for index, rate, lfe in ((13, 44100, False), (12, 48000, True)):
            with self.subTest(index=index):
                packet = partial(prediction_packet, index=index, rate=rate, lfe=lfe)
                start = packet(0, 7, (0x34, 6))
                absolute = packet(1, 7, (0xd4, 8))
                # WET_COARSE_DT +1 and DRY_COARSE_DT +0 yield indices 14, 30.
                delta = packet(1, 7, (3, 2), delta=True)
                report, pcm = self.run_file(start + delta)
                self.assertEqual((report['sample_rate'], report['max_decorrelators']), (rate, 7))
                self.assertEqual(self.run_file(start + absolute)[1], pcm)
                single = packet(0, 1, (0x34, 6)) + packet(1, 1, (0xd4, 8))
                self.assertEqual(self.run_file(single)[1], pcm)
                # Sequence zero permits a layout change. The maximum count
                # describes the entire file even after draining the first segment.
                joined, data = self.run_file(start + delta + single)
                self.assertEqual(joined['max_decorrelators'], 7)
                self.assertEqual(data, pcm * 2)
                self.assertNotEqual(self.run_file(start + packet(1, 7, (0x34, 6)))[1], pcm)
                # Switching from d6 to d0 uses another D0 instance. Only
                # the uninterrupted d6 sequence can reuse its earlier input.
                switched = start + packet(1, 1, (0xd4, 8))
                fixed = start + packet(1, 7, (0xd4, 8), column=0)
                self.assertEqual(self.run_file(switched), self.run_file(fixed))
                self.run_file(switched + packet(2, 7, (3, 2), delta=True), reject=True)

                # On growth, d0 keeps ramping for two more slots before
                # its target changes. d6 starts from rest in both streams.
                grow = packet(0, 1, (0x34, 6), length=64)
                fixed = packet(0, 7, (0x34, 6), column=0, length=64)
                late = packet(1, 7, (0xd4, 8), start=2, length=12)
                self.assertEqual(self.run_file(grow + late), self.run_file(fixed + late))

    def test_dry_and_pre_gain(self):
        dry = b''.join(program(3))
        report, pcm = self.run_file(dry)
        self.assertEqual(report['max_decorrelators'], 0)
        self.assertEqual(pcm, self.run_file(dry, kind='ac4-ajoc-objects')[1])
        # One sparse row, L=30, W0=13. Changing the metadata leaves
        # the reconstructed signal available to a downstream renderer.
        row = [(1, 3), (3, 2), (1, 2), (0, 11), (31, 5), (16, 5), (3, 2), (15, 4), (0x34, 6)]
        inactive = [(1, 1), (0, 1), (1, 3), (0, 8), (2, 2)]
        _, neutral = self.run_file(frame(3, 0, objects=1, matrix=row))
        _, muted = self.run_file(frame(3, 0, objects=1, matrix=row, update_fields=inactive, dialnorm=88))
        self.assertEqual(muted, neutral)
        self.assertNotEqual(neutral, self.run_file(frame(3, 0, objects=1))[1])


if __name__ == '__main__':
    AjocFile.tool = sys.argv[1]
    QWIN, COEFFS = tables(sys.argv[2])
    unittest.main(argv=sys.argv[:1])
