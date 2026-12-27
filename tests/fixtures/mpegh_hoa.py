# SPDX-License-Identifier: Apache-2.0
"""Single-layer MPEG-H HOA with four fixed ambient transports."""
from math import cos, ldexp, pi, sin, sqrt

from .mpegh_bed import LAYOUTS, audio_bits, reference as transports
from .mpegh_fd import N, align, bits
from .mpegh_oam import ELEMENT, bed_elements, roll

# Each transport has its own absolute exponent, change and exception flag.
START = (0, 1, -1, 3)
FIRST = ((1, -1, 0, 2), (False, False, False, True))
SECOND = ((0, 1, -1, 1), (False, True, False, False))


def descriptor(*, order=1, minimum=1, maximum=4, length=0, phase=False,
               single=True, screen=False, nfc=False, pred=0, param=0):
    # HOADecoderConfig. No additional coders, no direction or vector data.
    head = f'{order:03b}{screen:01b}{nfc:01b}{minimum+1:03b}{single:01b}'
    spatial = '011' '0' '01' + f'{maximum:03b}{length:02b}' + '10' + str(int(phase))
    return align(head + spatial + '01' '0011' + f'{pred:02b}{param:02b}')


def default_length(size):
    # Configuration uses escapedValue(8, 16, 0) for the byte count minus one.
    if not size:
        return '0'
    return '1' + (f'{size-1:08b}' if size < 256 else '11111111' + f'{size-256:016b}')


def fill_element(*, default=0, fragmented=False):
    return '11' '0000' '0000' + default_length(default) + str(int(fragmented))


def config(*, hoa=None, sequence='PSS', preroll=False, default=0, level=12, reference=6, delay=False,
           fragmented=False, last=False, fill=None, fill_first=False, beds=(), early=False, lengths=False):
    """fill: the bits of fill_element(), appended after the core elements
    (or before them with fill_first)."""
    if hoa is None:
        hoa = descriptor()
    count = len(sequence) + sequence.count('P')
    header = f'{level:08b}' '00011' '001' f'0{delay:01b}00{reference:06b}'
    group = f'{len(beds):05b}'
    channels = ''
    for layout in beds:
        group += '000' + f'{len(LAYOUTS[layout])-1:05b}'
        group += '0' if layout == reference else '100' + f'{layout:06b}'
        channels += bed_elements(layout)
    group += '011' + f'{count-1:05b}'
    ext = '11' '0111' + f'{len(hoa):04b}' + default_length(default) + str(int(fragmented)) + bits(hoa)
    elements = '11' '0011' '0000' '00' if preroll else ''
    core = ''.join(ELEMENT[k] for k in sequence)
    if fill is not None:
        core = fill + core if fill_first else core + fill
    bed = ''.join(ELEMENT[k] for k in channels)
    elements += ext + bed + core if early else bed + (core + ext if last else ext + core)
    # numElements - 1 includes the HOA extension, a fill element and optional AudioPreRoll.
    extra = len(channels) + len(sequence) + preroll + (fill is not None)
    size = f'{extra:04b}' if extra < 15 else '1111' + f'{extra-15:08b}'
    return align(header + group + size + str(int(lengths)) + elements + '0')


def metadata(start, changes, exceptions, *, maximum=4):
    data = str(int(start is not None))
    width = (maximum + 3).bit_length()
    for ch, (delta, flag) in enumerate(zip(changes, exceptions)):
        if start is not None:
            data += f'{start[ch]+3:0{width}b}'
        zeros = {-1: 1, 0: 0}.get(delta, delta + 1)
        data += '0' * zeros + '1' + str(int(flag))
    return align(data)


def au(index, payload, *, sequence='PSS', prefix='', use_default=False, last=False, fill=None,
       fill_first=False, segment=''):
    """fill: None for no fill element, False for an absent one, or the
    payload bytes (b'' for an empty element). A tuple (payload,) uses the
    configured default length."""
    extension = '0'
    if payload is not None:
        extension = ('11' if use_default else '10' + f'{len(payload):08b}') + segment + bits(payload)
    core = audio_bits(4, index, sequence=sequence)
    field = ''
    if fill is False:
        field = '0'
    elif isinstance(fill, tuple):
        field = '11' + bits(fill[0])
    elif fill is not None:
        size = f'{len(fill):08b}' if len(fill) < 255 else '11111111' + f'{len(fill)-253:016b}'
        field = '10' + size + bits(fill)
    core = field + core if fill_first else core + field
    return align(str(1 - index) + prefix + (core + extension if last else extension + core))


def frames(*, sequence='PSS', preroll=False, use_default=False, last=False):
    first = metadata(START, *FIRST)
    second = metadata(None, *SECOND)
    prefix = ''
    if preroll:
        prior = metadata((0,) * 4, (0,) * 4, (False,) * 4)
        prefix = roll(au(0, prior, sequence=sequence, prefix='0', last=last))
    return (au(0, first, sequence=sequence, prefix=prefix, use_default=use_default, last=last),
            au(1, second, sequence=sequence, prefix='0' if preroll else '', last=last))


def reference(*, preroll=False):
    """Direct IMDCT, invert encoder attenuation, project each virtual direction."""
    return project(transports(4, preroll=preroll), (FIRST, SECOND))


def project(dry, updates):
    axes = [(1., 0., sqrt(3.), 0.)]
    for azimuth in (0., 2*pi/3, -2*pi/3):
        h = sqrt(3.) * sqrt(1. - (1./3.)**2)
        axes.append((1., h*sin(azimuth), -sqrt(3.)/3., h*cos(azimuth)))
    pcm = []
    start = START
    for frame, (changes, exceptions) in enumerate(updates):
        for i in range(N):
            window = 1. - .5 * sin(pi * i / (2 * (N - 1)))**2
            encoder = (ldexp((.5 if flag else window) ** delta, exponent)
                       for exponent, delta, flag in zip(start, changes, exceptions))
            decoded = [x / gain for x, gain in zip(dry[frame*N + i], encoder)]
            pcm.append(tuple(sum(x * coefficient for x, coefficient in zip(decoded, basis))
                             for basis in zip(*axes)))
        start = tuple(exponent - delta for exponent, delta in zip(start, changes))
    return pcm
