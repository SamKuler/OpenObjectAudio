# SPDX-License-Identifier: Apache-2.0
"""48 kHz speaker beds with explicit indices, angular positions and distinct levels."""
from .mpegh_bed import CODES
from .mpegh_fd import N, align, reference as cosine


# Front, centre, LFE, rear, side, wide, top front, top rear, top side.
INDICES = (0, 1, 2, 3, 8, 9, 13, 14, 15, 16, 17, 18, 20, 21, 23, 24)
SPEAKERS = ('L', 'R', 'C', 'LFE', 'Lb', 'Rb', 'Lss', 'Rss', 'Lw', 'Rw',
            'Tfl', 'Tfr', 'Tbl', 'Tbr', 'Tsl', 'Tsr')


def flexible(*entries, precise=False):
    """Type 2. Each entry is a CICP index or (azimuth, elevation[, LFE]), then the mirror flag."""
    def angle(degrees, width):
        unit = 1 if precise else 5
        assert degrees % unit == 0
        sign = '' if degrees in (0, 180) else str(int(degrees < 0))
        return f'{abs(degrees) // unit:0{width}b}' + sign

    count = len(entries) + sum(mirror for _, mirror in entries)
    data = f'10{count-1:05b}{precise:01b}'
    for speaker, mirror in entries:
        if isinstance(speaker, int):
            data += f'1{speaker:07b}'
            median = speaker in (2, 3, 10, 19, 22, 25, 29)
        else:
            azimuth, elevation, *lfe = speaker
            if elevation == 0:
                data += '0' '00'
            elif elevation == 35 and not precise:
                data += '0' '01'
            else:
                data += '0' '11' + angle(elevation, 7 if precise else 5)
            data += angle(azimuth, 8 if precise else 6) + ('1' if any(lfe) else '0')
            median = azimuth in (0, 180)
        if not median:
            data += str(int(mirror))
    return data


# Table 184, CICP 13. LFE2 and LFE3 occupy separate nonadjacent slots.
CICP_13 = (15, 16, 2, 26, 8, 9, 0, 1, 10, 36, 13, 14, 32, 33, 19, 25, 20, 21, 23, 24, 22, 29, 27, 28)
SPEAKERS_13 = ('Lw', 'Rw', 'C', 'LFE2', 'Lb', 'Rb', 'L', 'R', 'BC', 'LFE3', 'Lss', 'Rss',
               'Tfl', 'Tfr', 'Tfc', 'TC', 'Tbl', 'Tbr', 'Tsl', 'Tsr', 'Tbc', 'Bfc', 'Bfl', 'Bfr')
LOW_FREQUENCY = (3, 26, 36)


def config(indices, *, preset=None, level=13, layout=None, group=None, extensions='', preroll=False):
    count = len(indices) - 1
    if layout is None:
        layout = ('01' + f'{count:05b}' + ''.join(f'{s:07b}' for s in indices)
                  if preset is None else f'00{preset:06b}')
    override = '1' + group if group else '0'
    # One signal per element. At 16 elements the count overflows the first digit.
    last = count + preroll
    elements = f'{last:04b}' if last < 15 else '1111' + f'{last-15:08b}'
    ids = ''.join('10' if s in LOW_FREQUENCY else '000000' for s in indices)
    if preroll:
        ids = '11' '0011' '0000' '00' + ids  # AudioPreRoll precedes all channel elements.
    return align(f'{level:08b}' '00011' '001' '00' + layout + '00000' '000' +
                 f'{count:05b}' + override + elements + '0' + ids + ('1' + extensions if extensions else '0'))


def audio_bits(indices, dependent, *, solo=None):
    data = ''
    for i, s in enumerate(indices):
        # Same two spectral bins as the LFE in mpegh_bed. Distinct gains
        # make a permutation within any one layer observable in the PCM.
        data += '' if s in LOW_FREQUENCY else '00'
        if solo is not None and i != solo:
            # Silent long-window channel, max_sfb = 0 and no FAC.
            data += '00000000' '000000000' '000' + ('1' if dependent else '') + '0'
            continue
        data += f'{164+i:08b}' + '000000001' + '000'
        data += ('0' if dependent else '') + CODES[1][dependent] + str(dependent) + '0'
    return data


def au(indices, dependent, *, solo=None):
    return align(('0' if dependent else '1') + audio_bits(indices, dependent, solo=solo))


def reference(indices=INDICES, *, preroll=False):
    planes = []
    for i in range(len(indices)):
        first = ([(1, -2, 164 + i)],)
        second = ([(0, 1, 164 + i)],)
        planes.append(cosine(([first] if preroll else []) + [first, second])[-2*N:])
    return [tuple(s for s, in row) for row in zip(*planes)]


CONFIG = config(INDICES)
FRAMES = (au(INDICES, 0), au(INDICES, 1))

PRESETS = {
    17: ((0, 1, 2, 3, 4, 5, 17, 18, 19, 30, 31, 25),
         ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Tfl', 'Tfr', 'Tfc', 'Tbl', 'Tbr', 'TC')),
    18: ((0, 1, 2, 3, 4, 5, 41, 42, 17, 18, 19, 30, 31, 25),
         ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Lb', 'Rb', 'Tfl', 'Tfr', 'Tfc', 'Tbl', 'Tbr', 'TC')),
}
