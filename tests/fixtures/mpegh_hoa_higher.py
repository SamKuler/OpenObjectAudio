# SPDX-License-Identifier: Apache-2.0
"""Second- and third-order MPEG-H fixed ambience with one MDCT line per slot."""
from math import atan2, cos, factorial, hypot, ldexp, pi, sin, sqrt

from . import mpegh_hoa as hoa
from .mpegh_bed import audio_bits
from .mpegh_fd import N, align, bits, reference as cosine
from .mpegh_oam import roll


SEQUENCE = {2: 'SSSSPPS', 3: 'SSSSPPPPPP'}
# Each tuple is (absolute exponent, first change, second change).
GAINS = ((0, -1, 1), (2, 6, -1), (0, 2, 0), (-1, 1, -1), (2, 1, 1), (1, -1, 1),
         (0, 0, -1), (1, 1, 0), (2, 2, -1), (0, -1, 0), (2, 0, 2), (1, 0, 1),
         (1, -1, 0), (2, 1, 0), (0, 0, 0), (2, 0, 1))


def config(order, *, level=None, maximum=3, minimum=None, sequence=None, preroll=False,
           prediction=2, pred=0, param=0, length=0, vector=1, beds=(), delay=False):
    # ISO/IEC 23008-3:2019/Amd.1 Table 188. VqConfBits grows to three
    # at 16 coefficients. Only MinAmbHoaOrder=1 carries a phase flag.
    minimum = order if minimum is None else minimum
    head = f'{order:03b}00{minimum+1:03b}1'
    vq = '11' if order == 2 else '100'
    diff = '0' * (order - minimum).bit_length()
    spatial = '0110' + f'{vector:02b}{maximum:03b}{length:02b}' + diff + vq + ('0' if minimum == 1 else '')
    descriptor = align(head + spatial + f'{prediction:02b}0011{pred:02b}{param:02b}')
    return hoa.config(hoa=descriptor, sequence=sequence or SEQUENCE[order], preroll=preroll,
                      level=level or 10 + order, reference=2, beds=beds, delay=delay)


def gains(order):
    start, first, second = zip(*GAINS[:(order+1)**2])
    # The lowest representable history is -4 or -5. The second AU
    # returns to it by a smooth change after the first AU's exception.
    return (-(order + 2), *start[1:]), first, second


def metadata(order, start, changes, *, maximum=3):
    bias = order + 2
    width = (maximum + bias).bit_length()
    data = str(int(start is not None))
    for i, delta in enumerate(changes):
        if start is not None:
            data += f'{start[i]+bias:0{width}b}'
        unary = '01' if delta == -1 else '1' if not delta else '0' * (delta + 1) + '1'
        data += unary + str(int(i % 3 == (0 if start is not None else 1)))
    return align(data)


def core(order, index, sequence):
    # First four SCEs use one band, arithmetic context reset on AU 1.
    # The words encode a single +1 at bins 0, 1, 2 and 3 respectively.
    words = ('0111010', '011000', '10101', '1001')
    prefix = '00' + f'{160 + 4*index:08b}' + '000000001' '000' + ('1' if index else '')
    singles = ''.join(prefix + words[i ^ index] + '10' for i in range(4))
    return singles + audio_bits(4, index, sequence=(sequence or SEQUENCE[order])[4:], frequencies=range(4, 16))


def au(order, index, payload, prefix='', sequence=None):
    return align(f'{1-index}{prefix}10{len(payload):08b}' + bits(payload) + core(order, index, sequence))


def frames(order, *, maximum=3, preroll=False, sequence=None):
    start, first, second = gains(order)
    absolute = metadata(order, start, first, maximum=maximum)
    delta = metadata(order, None, second)
    prefix = roll(au(order, 0, absolute, '0', sequence)) if preroll else ''
    return au(order, 0, absolute, prefix, sequence), au(order, 1, delta, '0' if preroll else '', sequence)


def directions(order):
    """Symmetric Thomson equilibria in Fliege–Maier transport order.

    Minimize sum(1 / distance) over distinct pairs on the sphere. The
    parameters below zero the tangential Coulomb force at the north pole.
    The idealized nodes differ by at most 1.6e-6 in Euclidean distance
    from the numerical grids at www.personal.soton.ac.uk/jf1w07/nodes/.
    """
    if order == 2:
        # Three equatorial vertices and two opposed caps of a tricapped
        # triangular prism. Turn one cap vertex to the north pole.
        c = .710548334092954
        s = sqrt(1 - c*c)
        equator = [(s, 0., -c), (-s/2, -sqrt(3)/2, c/2), (-s/2, sqrt(3)/2, c/2)]
        axis = (c, 0., s)
        yield (0., 0., 1.)
        yield from equator
        for i, side in ((2, -1), (0, -1), (1, -1), (1, 1), (2, 1)):
            yield tuple(side*s*z - c*x for z, x in zip(axis, equator[i]))
    else:
        # A tetrahedron and the 12 rotations of a single unit vector.
        a, c = .335122318655294, .243400211479474
        b, d, t = sqrt(1 - a*a - c*c), hypot(a, c), 1/sqrt(3)
        nodes = ((a, b, c), (-a, b, -c), (-b, -c, a), (-t, -t, -t), (-t, t, t),
                 (-c, -a, b), (c, -a, -b), (-b, c, -a), (b, -c, -a), (c, a, b),
                 (b, c, a), (t, -t, t), (-a, -b, c), (-c, a, -b), (t, t, -t), (a, -b, -c))
        # Slot zero defines +Z. Slot one lies in XZ with positive X.
        for x, y, z in nodes:
            yield (d*y - b*(a*x + c*z)/d, (a*z - c*x)/d, a*x + b*y + c*z)


def harmonics(order, x, y, z):
    """Real N3D basis in ACN order from associated Legendre functions."""
    azimuth = atan2(y, x)
    p = {(0, 0): 1.}
    yield 1.
    for n in range(1, order+1):
        p[n, n] = (2*n-1) * hypot(x, y) * p[n-1, n-1]
        for m in range(n):
            p[n, m] = ((2*n-1)*z*p[n-1, m] - (n+m-1)*p.get((n-2, m), 0.)) / (n-m)
        for m in range(-n, n+1):
            k = abs(m)
            norm = sqrt((2*n+1) * (2 if k else 1) * factorial(n-k) / factorial(n+k))
            yield norm * p[n, k] * (sin(k*azimuth) if m < 0 else cos(k*azimuth))


def transports(order, preroll):
    """Direct IMDCT and inverse attenuation, before spatial synthesis."""
    start, first, second = gains(order)
    planes = []
    for k, (exponent, delta, change) in enumerate(zip(start, first, second)):
        q = 1 if k < 4 or k % 2 == 0 else -2
        v = 1 if k < 4 or k % 2 else -1
        scale = 160 if k < 4 else 180
        a, b = ([(k, q, scale)],), ([(k ^ 1, v, scale + 4)],)
        dry = cosine(([a] if preroll else []) + [a, b])[-2*N:]
        plane = []
        for frame, step in enumerate((delta, change)):
            for i, (sample,) in enumerate(dry[frame*N:(frame+1)*N]):
                ramp = .5 if k % 3 == frame else 1 - .5 * sin(pi * i / (2*(N-1)))**2
                plane.append(sample / ldexp(ramp ** step, exponent))
            exponent -= step
        planes.append(plane)
    return zip(*planes)


def reference(order, *, preroll=False):
    matrix = list(zip(*(harmonics(order, *point) for point in directions(order))))
    return [tuple(sum(g*x for g, x in zip(row, values)) for row in matrix)
            for values in transports(order, preroll)]
