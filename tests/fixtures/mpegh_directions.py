# SPDX-License-Identifier: Apache-2.0
"""Authored MPEG-H direction slots followed by a fixed ambient group."""
from dataclasses import dataclass
from math import cos, ldexp, pi, sin, sqrt

from . import mpegh_hoa as hoa, mpegh_hoa_higher as higher
from .mpegh_bed import audio_bits
from .mpegh_fd import N, align, bits, reference as cosine


def n3d(x, y, z):
    """Cartesian real harmonics in ACN order, front/left/up axes."""
    return (1., sqrt(3)*y, sqrt(3)*z, sqrt(3)*x,
            sqrt(15)*x*y, sqrt(15)*y*z, sqrt(5)/2*(3*z*z-1), sqrt(15)*x*z, sqrt(15)/2*(x*x-y*y),
            sqrt(35/8)*y*(3*x*x-y*y), sqrt(105)*x*y*z, sqrt(21/8)*y*(5*z*z-1),
            sqrt(7)/2*z*(5*z*z-3), sqrt(21/8)*x*(5*z*z-1), sqrt(105)/2*z*(x*x-y*y),
            sqrt(35/8)*x*(x*x-3*y*y))


def ambient_columns(order):
    if order == 0:
        return [(1.,)]
    if order == 1:
        radius = sqrt(8)/3
        ring = [(radius*cos(a), radius*sin(a), -1/3) for a in (0., 2*pi/3, -2*pi/3)]
        return [n3d(*p)[:4] for p in [(0., 0., 1.), *ring]]
    # Idealised nine-point Thomson equilibrium from the fixed HOA fixture.
    return [n3d(*p)[:9] for p in higher.directions(2)]


@dataclass(frozen=True)
class Field:
    order: int
    minimum: int
    transports: int

    @property
    def sequence(self):
        # The first four SCEs of wide groups use bins 0..3, the others
        # use bins 4..15. Smaller groups start at bin 4.
        prefix = 'SSSS' if self.transports > 12 else ''
        pairs, single = divmod(self.transports - len(prefix), 2)
        return prefix + 'P'*pairs + 'S'*single

    def config(self, *, level=13, diff=0, phase=False, prediction=1, preroll=False, fragmented=False):
        # HOADecoderConfig, ISO/IEC 23008-3:2019/Amd.1 Table 188.
        head = f'{self.order:03b}00{self.minimum+1:03b}1'
        width = (self.order - self.minimum).bit_length()
        spatial = '0110' '01' '100' '00' + (f'{diff:0{width}b}' if width else '')
        vq = {1: '10', 2: '11', 3: '100'}[self.order]
        if self.minimum == 1:
            vq += str(int(phase))
        descriptor = align(head + spatial + vq + f'{prediction:02b}00110000')
        return hoa.config(hoa=descriptor, sequence=self.sequence, preroll=preroll,
                          level=level, reference=2, fragmented=fragmented)

    def payload(self, index, ids, *, absolute=None, predict=False):
        # Extra channels carry type, ActiveDirsIds and gain in that order.
        # Fixed ambience carries gain only. Each transport has its own history.
        if absolute is None:
            absolute = index == 0
        data = str(int(absolute))
        changes, flags = (hoa.FIRST, hoa.SECOND)[index]
        bias = self.order + 2
        width = (bias + 4).bit_length()
        for slot in range(self.transports):
            if slot < len(ids):
                data += f'00{ids[slot]:010b}'
            i = slot % 4
            if absolute:
                data += f'{hoa.START[i]+bias:0{width}b}'
            data += {-1: '01', 0: '1', 1: '001', 2: '0001'}[changes[i]] + str(int(flags[i]))
        return align(data + str(int(predict)))

    def au(self, index, ids, *, prefix='', payload=None):
        if payload is None:
            payload = self.payload(index, ids)
        if self.transports > 12:
            core = higher.core(self.order, index, self.sequence)
        else:
            core = audio_bits(4, index, sequence=self.sequence, frequencies=range(4, 16))
        return align(f'{1-index}{prefix}10{len(payload):08b}' + bits(payload) + core)

    def dry(self, slot, frames):
        k = slot if self.transports > 12 else slot + 4
        if k < 4:
            first, second = (k, 1, 160), (k ^ 1, 1, 164)
        else:
            first = (k, -2 if k % 2 else 1, 180)
            second = (k ^ 1, 1 if k % 2 else -1, 184)
        spectra = ([first],), ([second],)
        return [v for v, in cosine([spectra[index] for index, _ in frames])]

    def reference(self, nodes, frames, *, refresh=()):
        """Direct IMDCT, inverse gain, then superposition of ACN columns."""
        fixed = ambient_columns(self.minimum)
        dry = [self.dry(slot, frames) for slot in range(self.transports)]
        previous = [0] * (self.transports - len(fixed))
        size = (self.order+1)**2
        columns = [(0.,)*size] + [n3d(*node) for node in nodes]
        pcm = []
        for frame, (index, ids) in enumerate(frames):
            if not index or frame in refresh:
                exponents = [hoa.START[ch % 4] for ch in range(self.transports)]
            changes, flags = (hoa.FIRST, hoa.SECOND)[index]
            # ID zero contributes no column of its own. Across a transition
            # with only one active endpoint its neighbour spans the full AU.
            edges = [(columns[a or b], columns[b or a]) for a, b in zip(previous, ids)]
            for i in range(N):
                ramp = 1 - .5 * sin(pi*i / (2*(N-1)))**2
                blend = sin(pi*i / (2*N))**2
                row = [0.] * size
                for ch, source in enumerate(dry):
                    j = ch % 4
                    attenuation = ldexp((.5 if flags[j] else ramp) ** changes[j], exponents[ch])
                    sample = source[frame*N+i] / attenuation
                    if ch < len(ids):
                        left, right = edges[ch]
                        for k in range(size):
                            row[k] += sample * ((1-blend)*left[k] + blend*right[k])
                    else:
                        for k, value in enumerate(fixed[ch-len(ids)]):
                            row[k] += sample * value
                pcm.append(tuple(row))
            exponents = [x - changes[ch % 4] for ch, x in enumerate(exponents)]
            previous = ids
        return pcm
