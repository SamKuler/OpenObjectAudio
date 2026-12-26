# SPDX-License-Identifier: Apache-2.0
"""Synthetic 48 kHz DTS Express residuals (ETSI TS 102 114 §9.6.3)."""
import struct


def le(value, width):
    return f'{value:0{width}b}'[::-1]


def chunk(kind, bits):
    payload = int(bits[::-1], 2).to_bytes((len(bits) + 7) // 8, 'little')
    if len(payload) < 256:
        return bytes((kind, len(payload))) + payload
    return struct.pack('>BH', 0x80 | kind, len(payload)) + payload


# Tables 9-18 and 9-59. Distance one with a zero delta via the
# explicit escape leaves at least 20 bits for the final VLC lookup.
LONG_ZERO_STEP = '0' + '1110101000111' + '111' + '0' * 8


def residual_chunks(left, right=None, *, order=None, detail=32):
    """Each channel maps (subband 0..31, time 0..127) to signed impulses ±1."""
    channels = (left,) if right is None else (left, right)
    # Table 9-59. Initial scale 22, then unit-spaced deltas +18, +6 and five zeros.
    prefix = '0011111010' + '0' + '1110101000100' + '0' + '0110010' + '0001' * 4
    scale = prefix + '0001'
    grid = scale * 9 + '11' * 28  # Neutral Grid3 averages, bands 4..31.

    def samples(band, pulses):
        # Profile 0xe0 packs three base-5 digits in 7 bits or five base-3 digits in 8.
        base, group, width = (5, 3, 7) if band < 5 else (3, 5, 8)
        center = base // 2
        bits = '0'  # Direct packing, most significant digit first.
        for start in range(0, 128, group):
            word = 0
            for i in range(start, start + group):
                word = word * base + center * (1 + pulses.get((band, i), 0))
            bits += le(word, width)
        return bits

    # Zero masks keep left and right independent. Each LPC group has eight taps.
    stereo_mask = '' if right is None else '0' * 8
    high = le(0xe0, 8) + le(8, 4) * (32 * len(channels))
    for band in range(2):
        high += stereo_mask + ''.join(samples(band, ch) for ch in channels)
    high += scale * (2 * len(channels) - 1)
    # Use the explicit zero delta for the last knot (Tables 9-18, 9-59).
    high += prefix + LONG_ZERO_STEP

    def grid3(band):
        # At band 12 the remaining detailed Grid3 groups are coded together.
        if band == 12:
            return '1' * (8 * (detail - 12))
        return '1' * 8 if 4 <= band < 12 else ''

    # Grid2 uses one zero flag per eight values. Grid3 uses one bit per neutral value.
    ts1 = le(8, 4) * (8 * len(channels))
    for band in range(2, 6):
        if band == 4:
            ts1 += '0' * 8
        ts1 += grid3(band) + stereo_mask + samples(band, left)

    # At 48 kHz the two passes split at subband 18 (14 kHz).
    ts2 = '0' * 16
    if order is None:
        order = range(32)
    for slot in range(6, 32 if right is None else 18):
        band = order[slot]
        ts2 += le(band, 5) + grid3(slot) + stereo_mask + samples(band, left)
    if right is not None:
        ts2 += grid + '0' * 24
        for slot in range(2, 32):
            band = order[slot]
            if slot >= 18:
                ts2 += le(band, 5)
            # V1.3.1 §9.4.8.4. The second pass repeats MS for the
            # upper destination bands, including those sent early.
            ts2 += grid3(slot) + stereo_mask * (2 if band >= 18 else 1)
            if slot >= 18:
                ts2 += samples(band, left)
            ts2 += samples(band, right)
    return chunk(48, grid) + chunk(64, high) + chunk(80, ts1) + chunk(96, ts2)
