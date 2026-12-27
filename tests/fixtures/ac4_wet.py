# SPDX-License-Identifier: Apache-2.0
"""Original SIMPLE/ASF 5.0 and 5.1 signals and A-JOC dry plus wet matrix words."""
from ac4_ajoc_cli import frame, transform_length, updates
from ac4_mp4 import bits


def lines(index):
    # One line in each of the three decorrelator regions per input.
    n = transform_length(index)
    if n >= 1536:
        return (1, 385, 1201), (33, 401, 1261)
    if n >= 768:
        return (1, 193, 601), (17, 201, 629)
    return (1, 97, 301), (9, 101, 317)


def broadband(left, right, lfe_scale=None, *, index=13):
    # Part 1 Tables 25, 39–42, B.4–6. A single book 1 section reaches
    # the last active band. Its length minus one uses escape increments.
    n = transform_length(index)
    if n >= 1536:
        transform, bands, end = (1, 1), 51, 1280
    elif n >= 768:
        transform, bands, end = (3, 2), 39, 640
    else:
        transform, bands, end = (2, 2), 31, 332
    width = 3 if n <= 512 else 5
    escape = (1 << width) - 1
    count, rest = divmod(bands - 1, escape)
    section = [(1, 4)] + [(escape, width)] * count + [(rest, width)]

    def track(bins, scale):
        # A +1 in the second line of three quads, equal gains.
        symbols = [(1, 1)] * (end // 4)
        for k in bins:
            symbols[k // 4] = (0b01110, 5)
        return section + symbols + [(scale, 8), (1, 1), (1, 1), (0, 1)]

    x, y = lines(index)
    info = [transform, (bands, 6)]
    quiet = [(0, 4), (0, width), (100, 8), (0, 1)]
    quiet_info = [transform, (1, 6)]
    # SIMPLE, optional LFE bin 0, config 0, L/R and Ls/Rs, then mono C.
    header = [(0, 3)]
    if lfe_scale is not None:
        header += [(1, 3 if n >= 1536 else 2), (1, 4), (0, width), (0b01111, 5), (lfe_scale, 8), (0, 1)]
    return (header + [(0, 4)] + info * 2 + track(x, left) + track(y, right)
            + [(0, 1)] + quiet_info * 2 + quiet * 2 + [(0, 1)] + quiet_info + quiet)


def matrix(seq, objects=3):
    # Part 2 §6.2.5, Annex A. Three enabled decorrelators. The first
    # rise spans 64 slots. AU 2 completes it in one step on shorter
    # transforms. AU 4 begins a 36-slot fade that continues past EOS.
    header = [(3, 3), (7, 3)]
    if seq == 4:
        return header + [(0, objects), (1, 2), (0, 5), (35, 6), (1, 1)]
    header += [((1 << objects) - 1, objects)]
    if seq % 2:
        return header + [(0, 2), (1, 1)]
    header += [(1, 2), (0, 5), (63 if seq == 0 else 0, 6)]
    header += [(0b11011, 5), (0b10000, 5), (0b110, 3)]  # sparse, coarse, 3 bands
    header += [(0b11100, 5)]                           # dense, fine, 1 band
    header += [(0b11111, 5), (0, 5), (0b100, 3)]       # wet only, coarse, 1 band
    # Row 0. L=30 throughout. W0 indices 13,12,8 via modulo-21
    # frequency deltas 20,17. W1=8 throughout.
    words = [(1, 1), (15, 4), (0, 2), (0x34, 6), (4, 3), (0x38, 6), (7, 3), (0, 2)]
    # Row 1. R=40, W0=17, W2=25. All other indices at zero gain.
    words += [(0, 1), (0x450, 11), (0, 3), (0x12, 5), (0, 1), (0x44, 7)]
    # Row 2. W0=14, no direct signal.
    words += [(0xd4, 8)]
    # The 17-object presentation adds seven L/R pairs. Each pair uses
    # one coarse F0 index from 26 through 32 and no wet input.
    levels = ((4, 3), (14, 4), (20, 5), (22, 5), (15, 4), (87, 7), (344, 9))
    for i in range(objects - 3):
        header += [(31, 5), (16 >> (i % 2), 5), (0, 3)]
        words += [levels[i // 2]]
    return header + words


def wet_program(lfe=False, *, index=13, objects=3, offsets=None, counters=range(5)):
    if offsets is None:
        offsets = range(0, 5 * 33, 33)
    packets = []
    for i, (left, right) in enumerate(((116, 104), (84, 112), (84, 80), (112, 104), (100, 116))):
        independent = i % 2 == 0
        scale = (120, 104, 100, 116, 96)[i] if lfe else None
        audio = bits(broadband(left, right, scale, index=index) + matrix(i, objects) + [(0, 2)]
                     + updates(objects, independent, offsets[i], lfe))
        packets.append(frame(4 if lfe else 3, counters[i], index=index, objects=objects,
                             compat=3 if objects > 15 else 1, independent=independent, audio=audio))
    return packets


def prediction_packet(seq, count, wet, delta=False, *, index=13, rate=48000, lfe=False,
                      column=None, start=0, length=1):
    # Enable a single column, by default the last. DT predicts L=30
    # unchanged and supplies a time difference for the wet column.
    mask = 1 if column is None else 1 << (count-1-column)
    fields = [(count, 3), (mask, count), (1, 1), (1, 2), (start, 5), (length-1, 6), (31, 5), (16, 5), (1, 1)]
    fields += [(0, 1), (1, 1), (0, 1), (1, 1)] if delta else [(1, 1), (15, 4)]
    return frame(4 if lfe else 3, seq, objects=1, matrix=fields + [wet], independent=seq == 0,
                 index=index, rate=rate)
