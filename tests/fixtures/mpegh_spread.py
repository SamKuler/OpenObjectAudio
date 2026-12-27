# SPDX-License-Identifier: Apache-2.0
"""Self-authored low-delay MPEG-H OAM spread on long-window SCE tones."""
from . import mpegh_oam as oam
from .mpegh_fd import align


# +30°, 0°, radius 2, gain 1. For two objects the first four fields
# share their intra value (01) but remain variable on dynamic updates.
POSITION = '00010100' '000000' '0110' '0100000'
PAIR = '1' '01' '00010100' '01' '000000' '01' '0110' '01' '0100000'
ZERO = '0000000' '00000' '0000'
MAX = '1111000' '11110' '1111'


def single(width, height=None, depth=0):
    """Return a bare config and independent AU. Uniform spread sends only width."""
    uniform = height is None
    config = oam.config(sequence='S', oam=align('1100' + str(int(uniform))))
    spread = oam.word(width, 7)
    if not uniform:
        spread += oam.word(height, 5) + oam.word(depth, 4)
    return config, oam.au(0, align('1' + POSITION + spread), sequence='S')


# Two 256-sample slots are absent. Interpolate across the second slot
# and hold through the fourth. Width, height and depth are object-major.
FIRST = PAIR + '00' + ZERO + MAX
SWAP = PAIR + '00' + MAX + ZERO
# nbits=9. Signed differences are independently capped at 8, 6 and 5 bits.
DELTA = ('00' '1' '111' '0000' '1' '10001000' '1' '100010' '1' '10001'
              '1' '111' '0000' '1' '01111000' '1' '011110' '1' '01111')
# The second presence bit immediately follows the first four-bit depth.
ABSOLUTE = ('01' '1' + POSITION + '0010001' '00011' '0001' +
                 '1' + POSITION + '0101000' '10100' '0110')


def pair():
    config = oam.config(True, oam=align('10' '000011' '000'))
    first = oam.au(0, align('1' + FIRST + '01' + SWAP + '0'), True)
    second = oam.au(1, align('1' + DELTA + '01' + ABSOLUTE + '0'), True)
    return config, first, second


def priority_pair(*, fixed=False):
    """Two SCEs, 512-sample OAM, variable W/H/D and optional priority changes."""
    config = oam.config(oam=align('10' '000111' '010'))
    # The last intra target fixes or shares priority before the two absolute updates.
    mode = '1' if fixed else '01'
    first = align('1' + FIRST + '00' '001' '110' + '1' + SWAP + mode + '101')
    # Each W/H/D tuple precedes that object's priority. Y skips the second update.
    x = POSITION + '0010001' '00011' '0001' + ('' if fixed else '010')
    y = POSITION + '0101000' '10100' '0110' + ('' if fixed else '111')
    z = POSITION + ZERO + ('' if fixed else '001')
    second = align('1011' + x + '1' + y + '1011' + z + '0')
    return config, oam.au(0, first), oam.au(1, second)
