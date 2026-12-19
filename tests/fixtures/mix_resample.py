# SPDX-License-Identifier: Apache-2.0
"""Offline reference for the 48/96 kHz conversion of ExSS mix voices.

This is an independent formulation of the documented OOA filter: a 161-tap
Kaiser windowed sinc (beta 10.06, 22 kHz cutoff at 96 kHz). Interpolation
inserts zeros and divides each output by the gain of its own phase.
Decimation filters at 96 kHz and keeps the even samples. The whole
programme is filtered at once, with silence before the first and after the
last sample, so it shares no state or buffering with the decoder.
"""
from math import pi, sin, sqrt

HALF = 80


def _i0(x):
    total, term, k = 1.0, 1.0, 0
    while term > 1e-17 * total:
        k += 1
        term *= (x / (2 * k)) ** 2
        total += term
    return total


def prototype(beta=10.06, cutoff=22000 / 96000):
    def tap(n):
        x = 2 * cutoff * n
        sinc = sin(pi * x) / (pi * x) if n else 1.0
        return 2 * cutoff * sinc * _i0(beta * sqrt(1 - (n / HALF) ** 2)) / _i0(beta)
    taps = [tap(n) for n in range(-HALF, HALF + 1)]
    total = sum(taps)
    return [t / total for t in taps]


def _filter(signal, taps):
    """Full-band convolution centred on each sample, zero outside the signal."""
    size = len(signal)
    return [sum(taps[j + HALF] * signal[n - j] for j in range(-HALF, HALF + 1) if 0 <= n - j < size)
            for n in range(size)]


def resample(frames, input_rate, output_rate):
    """Convert interleaved frame tuples between 48 and 96 kHz."""
    taps = prototype()
    channels = list(zip(*frames))
    if (input_rate, output_rate) == (96000, 48000):
        result = [_filter(list(ch), taps)[::2] for ch in channels]
    elif (input_rate, output_rate) == (48000, 96000):
        # Output 2m + p sees taps of parity p. Each phase sums to one.
        gains = [sum(taps[j + HALF] for j in range(-HALF, HALF + 1) if j % 2 == p) for p in (0, 1)]
        result = []
        for ch in channels:
            stuffed = [0.0] * (2 * len(ch))
            stuffed[::2] = ch
            result.append([v / gains[n % 2] for n, v in enumerate(_filter(stuffed, taps))])
    else:
        raise ValueError('only 48 and 96 kHz voices are converted')
    return list(zip(*result))
