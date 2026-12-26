# SPDX-License-Identifier: Apache-2.0
"""48 kHz 9.1.6 with an explicit loudspeaker list and distinct levels."""
from .mpegh_bed import CODES
from .mpegh_fd import align, reference as cosine


# Front, centre, LFE, rear, side, wide, top front, top rear, top side.
INDICES = (0, 1, 2, 3, 8, 9, 13, 14, 15, 16, 17, 18, 20, 21, 23, 24)
SPEAKERS = ('L', 'R', 'C', 'LFE', 'Lb', 'Rb', 'Lss', 'Rss', 'Lw', 'Rw',
            'Tfl', 'Tfr', 'Tbl', 'Tbr', 'Tsl', 'Tsr')


def config(indices, *, preset=None, level=13, extensions=''):
    count = len(indices) - 1
    layout = ('01' + f'{count:05b}' + ''.join(f'{s:07b}' for s in indices)
              if preset is None else f'00{preset:06b}')
    # One signal per element. At 16 elements the count overflows the first digit.
    elements = f'{count:04b}' if count < 15 else '1111' + f'{count-15:08b}'
    ids = ''.join('10' if s == 3 else '000000' for s in indices)
    return align(f'{level:08b}' '00011' '001' '00' + layout + '00000' '000' +
                 f'{count:05b}0' + elements + '0' + ids + ('1' + extensions if extensions else '0'))


def au(indices, dependent):
    data = '0' if dependent else '1'
    for i, s in enumerate(indices):
        # Same two spectral bins as the LFE in mpegh_bed. Distinct gains
        # make a permutation within any one layer observable in the PCM.
        data += ('' if s == 3 else '00') + f'{164+i:08b}' + '000000001' + '000'
        data += ('0' if dependent else '') + CODES[1][dependent] + str(dependent) + '0'
    return align(data)


def reference(indices=INDICES):
    planes = [cosine([([(1, -2, 164 + i)],), ([(0, 1, 164 + i)],)]) for i in range(len(indices))]
    return [tuple(s for s, in row) for row in zip(*planes)]


CONFIG = config(INDICES)
FRAMES = (au(INDICES, 0), au(INDICES, 1))

PRESETS = {
    17: ((0, 1, 2, 3, 4, 5, 17, 18, 19, 30, 31, 25),
         ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Tfl', 'Tfr', 'Tfc', 'Tbl', 'Tbr', 'TC')),
    18: ((0, 1, 2, 3, 4, 5, 41, 42, 17, 18, 19, 30, 31, 25),
         ('L', 'R', 'C', 'LFE', 'Ls', 'Rs', 'Lb', 'Rb', 'Tfl', 'Tfr', 'Tfc', 'Tbl', 'Tbr', 'TC')),
}
