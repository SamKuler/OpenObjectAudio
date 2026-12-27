# SPDX-License-Identifier: Apache-2.0
"""Authored MPEG-H LC beds with a distinct long-window cosine in each slot."""
import struct

from .mpegh_fd import N, align, reference as cosine


# CICP 12 places the ±110° pair first. CICP 19 places ±135° before ±90°.
LAYOUTS = {
    1: ('C',),
    2: ('L', 'R'),
    3: ('L', 'R', 'C'),
    4: ('L', 'R', 'C', 'BC'),
    5: ('L', 'R', 'C', 'Ls', 'Rs'),
    6: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs'),
    7: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Lw', 'Rw'),
    9: ('L', 'R', 'BC'),
    10: ('L', 'R', 'Ls', 'Rs'),
    11: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'BC'),
    12: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Lb', 'Rb'),
    14: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Tfl', 'Tfr'),
    16: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Tfl', 'Tfr', 'Tbl', 'Tbr'),
    19: ('L', 'R', 'C', 'LFE', 'Lb', 'Rb', 'Lss', 'Rss', 'Tfl', 'Tfr', 'Tbl', 'Tbr'),
}

# SCE, CPE and LFE in bitstream order. Stereo uses two SCEs.
ELEMENTS = {
    1: 'S', 2: 'SS', 3: 'PS', 4: 'PSS', 5: 'PSP', 6: 'PSFP', 7: 'PSFPP',
    9: 'PS', 10: 'PP', 11: 'PSFPS', 12: 'PSFPP', 14: 'PSFPP', 16: 'PSFPPP', 19: 'PSFPPPP',
}

# Arithmetic words before the sign bit, indexed by the first AU's bin.
# AU 0 has one magnitude (1 for even bins, 2 for odd bins). AU 1 uses
# its predecessor's arithmetic context, moves to the other coefficient
# of the same pair and codes magnitude 1. LFE uses two pairs, others eight.
CODES = {
    1: ('01000110', '1101'),
    4: ('110110011', '101011'),
    5: ('10111011001110', '110100'),
    6: ('11101011', '101111'),
    7: ('11011011111111', '1101101'),
    8: ('1111000001', '1100010'),
    9: ('111011000111101100', '1101110'),
    10: ('1111001110', '1100011'),
    11: ('11110000101100000', '1101110'),
    12: ('1111011001', '110011'),
    13: ('11110011111111001', '1110000'),
    14: ('111110000', '110100'),
    15: ('111101101001001', '111000'),
}


def config(cicp, *, preroll=False, sequence=None, shifts=(), extensions=''):
    # LC Level 1–3, 48 kHz, 1024 samples. One channel group inherits the
    # reference layout. No extra tools, element lengths or config extensions.
    group = len(LAYOUTS[cicp]) - 1
    level = 11 if group < 2 else 12 if group < 8 else 13
    prefix = f'{level:08b}' '00011' '001' '00' '00' f'{cicp:06b}' '00000' '000' f'{group:05b}0'
    sequence = sequence or ELEMENTS[cicp]
    header = f'{len(sequence) + preroll - 1:04b}0'
    if preroll:
        header += '11' '0011' '0000' '00'
    distances = iter(shifts)
    for kind in sequence:
        if kind == 'P':
            distance = next(distances, None)
            shift = '0' if distance is None else f'1{distance:0{group.bit_length()}b}'
            header += '01' '0000' '00' + shift + '0'
        else:
            header += '00' '0000' if kind == 'S' else '10'
    # extensions holds an encoded mpegh3daConfigExtension() after its flag.
    return align(prefix + header + ('1' + extensions if extensions else '0'))


def bins(cicp):
    return [1 if name == 'LFE' else slot + 4 for slot, name in enumerate(LAYOUTS[cicp])]


def audio_bits(cicp, au, *, sequence=None, frequencies=None):
    """Element payloads between the AU header and the final alignment."""
    slots = iter(frequencies or bins(cicp))
    data = ''
    for kind in sequence or ELEMENTS[cicp]:
        indices = [next(slots) for _ in range(2 if kind == 'P' else 1)]
        bands = 1 if indices[0] == 1 else 4
        ics = f'000{bands:06b}'  # ONLY_LONG, sine.
        if kind == 'P':
            data += '0001' + ics + '1000'  # Common ICS and max_sfb, M/S off.
        elif kind == 'S':
            data += '00'  # FD, no TNS. LFE starts directly at the gain.
        for k in indices:
            data += f'{180 + 4*au:08b}'
            if kind != 'P':
                data += ics
            # LTPF, FDP or previous alias, current alias, scale deltas
            # and (in AU 1 only) arith_reset_flag all zero.
            data += '0' * (3 + bands - 1 + au)
            data += CODES[k][au] + str(int(k % 2 == au)) + '0'  # Sign, FAC.
    return data


def frames(cicp, **options):
    return align('1' + audio_bits(cicp, 0, **options)), align('0' + audio_bits(cicp, 1, **options))


def synthesize(cicp, units):
    """Synthesize the requested AUs in PCM order. None drains the preceding MDCT overlap."""
    planes = []
    for k in bins(cicp):
        first = ([(k, -2 if k % 2 else 1, 180)],)
        second = ([(k ^ 1, 1 if k % 2 else -1, 184)],)
        rendered = cosine([([],) if i is None else (first, second)[i] for i in units])
        planes.append([value for value, in rendered])
    return list(zip(*planes))


def reference(cicp, *, preroll=False):
    return synthesize(cicp, (0, 0, 1) if preroll else (0, 1))[-2*N:]


def separate_groups(code, *, preroll=False):
    """ISO/IEC 23008-9 Table 16. Two distinct L/R feeds share speaker indices."""
    from .mpegh_downmix import grouped_config
    from .mpegh_oam import roll
    layout, sequence = {102: (6, 'SSSSSS'), 103: (2, 'P')}[code]
    config = grouped_config((layout, 2), reference=layout, sequence=sequence+'P', preroll=preroll)
    data = [audio_bits(layout, i, sequence=sequence) + audio_bits(2, i, sequence='P', frequencies=(10, 11))
            for i in (0, 1)]
    prefix = roll(align('10' + data[0])) if preroll else ''
    units = (align('1' + prefix + data[0]), align(('00' if preroll else '0') + data[1]))
    # The final pair uses the same bins as the last two slots in CICP 12.
    n = len(LAYOUTS[layout])
    dry = [row[:n] + row[6:] for row in reference(12, preroll=preroll)]
    return config, units, dry


def compare(cicp, pcm, expected, *, speakers=None):
    speakers = speakers or LAYOUTS[cicp]
    row = struct.Struct(f'<{len(speakers)}f')
    if len(pcm) != row.size * len(expected):
        raise ValueError(f'CICP {cicp}: expected {len(expected)} complete frames, got {len(pcm)} bytes')
    peaks = [0.] * len(speakers)
    for n, (actual, wanted) in enumerate(zip(row.iter_unpack(pcm), expected)):
        for ch, (x, y) in enumerate(zip(actual, wanted)):
            error = abs(x - y)
            if not error <= 1e-6:
                raise ValueError(f'CICP {cicp}, {speakers[ch]}, sample {n}: {x} vs {y}')
            peaks[ch] = max(peaks[ch], error)
    return peaks
