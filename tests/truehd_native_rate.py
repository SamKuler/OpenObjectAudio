# SPDX-License-Identifier: Apache-2.0
"""Self-authored 96 kHz FBA with fourth-presentation speaker controls."""
from truehd_fourth import THREE, evolution, fourth, minor
from truehd_render import points, ramp


def speaker96():
    """80 + 80 + 17 samples, including a clock wrap and a final L/R swap."""
    # Coded order is dynamic 1, dynamic 2, LFE. Assignment restores the
    # LFE to slot zero before the two 0 dB snapped object signals.
    start = 65520
    initial = evolution(points('L', 'R', lfe=True, snap=True), 0)
    swapped = evolution(points('R', 'L', lfe=True, snap=True), 0)
    data = fourth(THREE, 0, rate=1, time=start, values=(-96, 32, 64), steps=(14,)*3,
                  assignment=(1, 2, 0), extra=initial)
    data += minor(start//80 + 1, (-95, 34, 64), size=80)
    data += minor(start//80 + 2, (-94, 36, 64), size=80, extra=swapped, pad=63)
    return data


def speaker96_rows():
    """5.1 reference in L, R, C, LFE, Ls, Rs order. One code step is 2^14 / 2^23."""
    return ([(-96/512, 32/512, 0., 64/512, 0., 0.)]*80 +
            [(-95/512, 34/512, 0., 64/512, 0., 0.)]*80 +
            [(36/512, -94/512, 0., 64/512, 0., 0.)]*17)


def motion96(offsets=(0, 0), *, durations=(None, None), ramp_ticks=64):
    """An internal 16-tick offset, then a 32-tick block offset on the next AU."""
    start = 65520
    timing = ramp(ramp_ticks)
    left = points('L', lfe=True, snap=True, timing='0101' + timing[2:])
    right = points(None, 'R', snap=True, timing='00' + '000' + '000001' + timing[11:])
    first = evolution(left, offsets[0], duration=durations[0])
    second = evolution(right, offsets[1], duration=durations[1])
    data = fourth(THREE, 0, rate=1, time=start, values=(64, -96, 32), steps=(14,)*3, extra=first)
    data += minor(start//80 + 1, (64, -96, 33), size=80, extra=second)
    data += minor(start//80 + 2, (64, -96, 34), size=80, pad=63)
    return data
