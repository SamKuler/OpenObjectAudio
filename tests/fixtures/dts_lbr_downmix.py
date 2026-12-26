# SPDX-License-Identifier: Apache-2.0
"""Self-authored DTS Express embedded stereo pairs (TS 102 114 §9.6.6)."""
from .dts_lbr_residual import LONG_ZERO_STEP, chunk, le

# Table 9-24 at 48 kHz. Profile 0xe0 covers all eight coded bands at 1/4 bandwidth.
_BASES = {0xc0: (2, 2), 0xd8: (5, 3), 0xe0: (5, 5, 5, 5, 5, 3, 3, 3)}


def coefficients(a, b, contributions, scales):
    # Table 9-38 coefficient branch, MSB first (V1.3.1 §9.4.10).
    bits = f'{a:04b}{b:04b}' + ''.join(f'{c:06b}' for c in contributions)
    bits += str(int(len(scales) > 1)) + ''.join(f'{v:05b}' for v in scales)
    bits += '0' * (-len(bits) % 8)
    size = len(bits) // 8
    return bytes((11, size)) + int(bits, 2).to_bytes(size, 'big')


def _samples(quarters, sources, base):
    local = [q for q, source in zip(quarters, sources) if not source]
    if base == 2:
        return ''.join(local)
    # V1.3.1 §9.4.8.4. A mixed band restarts packing for every local
    # quarter. The direct reference packs all 128 samples continuously.
    if not any(sources):
        local = [''.join(local)]
    group, width = (3, 7) if base == 5 else (5, 8)
    high = str(base - 1)
    bits = ''
    for signs in local:
        digits = signs.replace('1', high)
        for start in range(0, len(digits), group):
            # Nonzero spare digits make leaks across a boundary visible in PCM.
            word = digits[start:start + group].ljust(group, high)
            bits += le(int(word, base), width)
    return bits


def _layers(signs, selectors, profile, *, embedded=False, joint=False, image=''):
    def samples(ch, band):
        # The method bit remains even when the whole band is borrowed.
        q = slice(4 * band, 4 * band + 4)
        return '0' + _samples(signs[ch][q], selectors[ch][q], _BASES[profile][band])

    def times(ch, band, mask):
        grid3 = '1' * 8 if band >= 4 else ''
        return grid3 + mask + samples(ch, band)

    data = b''
    for first in range(0, len(signs), 2):
        pair = first // 2
        count = min(2, len(signs) - first)
        auxiliary = embedded and first == 0
        # Two 16-sample decisions per ECS quarter. Alternate mid/side in
        # the low bands and swap the secondary in partial-mono bands.
        paired = count == 2 and joint and not auxiliary
        mask = le(0x55 if paired else 0, 8) if count == 2 else ''
        swap = le(0x99 if paired else 0, 8)
        # Give the mix its own prediction and flat gain. The original
        # signals have an independent predictor and a rising envelope.
        lpc = le(7 if auxiliary else 9, 4) + le(8, 4) * 7
        bits = le(profile, 8) + (lpc + le(8, 4) * 8) * (2 * count)
        for band in range(2):
            bits += mask + ''.join(samples(ch, band) for ch in range(first, first + count))
        curve = '0011111010' + '0' + '1110101000100' + '0' + '0110010' + '0001' * 5
        envelope = '0001' * 8 if auxiliary else curve
        # Keep the final knot decodable by readers using 20-bit lookahead.
        last = envelope[:-4] + LONG_ZERO_STEP
        data += chunk(64 + pair, bits + envelope * (2 * count - 1) + last)
        if profile != 0xe0:
            continue

        # TS1 carries the primary of bands 2..5. TS2 sends 7 before 6
        # and repeats this order for the secondary without the indices.
        grid = envelope * 3 + last + '11' * 4
        grid2 = '0' * 8

        ts1 = lpc * count + times(first, 2, mask) + times(first, 3, mask)
        ts1 += grid2 + times(first, 4, mask) + times(first, 5, mask)
        ts2 = ''.join(le(b, 3) + times(first, b, mask) for b in (7, 6))
        if count == 2 and image and not auxiliary:
            # Only the primary is transmitted above the low pair.
            # Give bands 2..5 and the reordered 7,6 separate gains.
            grid += image
        elif count == 2:
            ts2 += grid + grid2 + ''.join(times(first + 1, b, swap) for b in (2, 3, 4, 5, 7, 6))
        data += chunk(48 + pair, grid) + chunk(80 + pair, ts1) + chunk(96 + pair, ts2)
    return data


def stereo_pairs(groups, flags, wrap, lfe, *, profile=0xc0, joint=False, shared=False):
    """Three AUs with ECS, and the same full-band channels coded directly."""
    full = (groups & 1) + (groups & 2) + ((groups & 4) >> 1)
    bass = lfe if groups & 8 else b''
    # Each channel has a distinct 32-sample sign pattern for each quarter.
    bands = len(_BASES[profile])
    quarters = 4 * bands
    signs = [[le(quarters * ch + i + 1, 32) for i in range(quarters)] for ch in range(full + 2)]
    local = [(0,) * quarters] * (full + 2)

    def selection(i):
        if profile == 0xc0:
            return [(i + q) % 3 for q in range(quarters)]
        # Mix adjacent and separated local quarters with fully borrowed
        # and fully local bands. Band 6 ends TS2 without secondary lookahead.
        masks = [(0, 0, 1, 2), (0, 2, 0, 0), (0, 0, 0, 0), (1, 2, 2, 1), (2, 0, 0, 1)]
        row = []
        for b in range(bands):
            row.extend((0,) * 4 if b == 6 else masks[(i + b) % len(masks)])
        return row

    compressed = direct = b''
    for frame in range(3):
        select = [selection(frame + ch) for ch in range(full)]
        image = ''
        if shared:
            assert profile == 0xe0
            for secondary in select[1::2]:
                secondary[8:] = [0] * (quarters - 8)
            # Different endpoint gains across AUs exercise balance history.
            image = le(2 + frame, 4) + le(5 - frame, 4) + '01' * 8 + '0001' * 8
        codes = ''.join(('0', '10', '11')[s] for row in select for s in row)
        ecs = chunk(11, le(0, 7) + le(bands, 7) + codes)
        expanded = [[signs[s - 1 if s else ch][i] for i, s in enumerate(row)]
                    for ch, row in enumerate(select, 2)]
        layers = _layers(signs, local[:2] + select, profile, embedded=True, joint=joint, image=image)
        compressed += wrap(ecs + bass + layers, groups=groups, flags=flags | 0x20)
        plain = _layers(expanded, local[2:], profile, joint=joint, image=image)
        direct += wrap(bass + plain, groups=groups, flags=flags)
    return compressed, direct
