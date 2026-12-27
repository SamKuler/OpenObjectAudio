# SPDX-License-Identifier: Apache-2.0
"""Variable HOA assignments with one distinct MDCT bin per transport."""
from .mpegh_bed import CODES
from .mpegh_directions import Field, ambient_columns
from .mpegh_fd import N, align, bits


def direction(index):
    return f'00{index:010b}'


def ambient(index_bits, state=None):
    transition = '1' if state is None else f'{state:02b}'
    return '10' + transition + index_bits


EMPTY = '11'
HOLD = '100'
RELEASE = '101'


class VariableField(Field):
    @property
    def sequence(self):
        return 'S' * self.transports

    def metadata(self, absolute, slots, vectors=b'', prediction='0', gains=None):
        # Each slot has a different gain. Absolute updates use an immediate
        # -1 correction. Dependent updates optionally ramp to a new endpoint.
        data = str(int(absolute))
        for ch in range(self.transports):
            if ch < len(slots):
                data += slots[ch]
            width = 3 if self.order == 1 else 4
            if absolute:
                data += f'{self.order + 1 + ch % 3:0{width}b}011'
            else:
                change = gains.get(ch, 0) if gains else 0
                data += {-1: '01', 0: '1', 1: '001'}[change] + '0'
        data += vectors if isinstance(vectors, str) else bits(vectors)
        if any(s.startswith('00') for s in slots):
            data += prediction  # HOAPredictionInfo follows all vector payloads.
        return align(data)

    def frame(self, independent, slots, *, prefix='', refresh=False, suffix=b'', vectors=b'', prediction='0'):
        metadata = self.metadata(independent or refresh, slots, vectors, prediction) + suffix
        return self.unit(independent, metadata, prefix=prefix)

    def unit(self, independent, metadata, *, prefix='', segment=''):
        data = f'{int(independent)}{prefix}10{len(metadata):08b}' + segment + bits(metadata)
        return align(data + ''.join(self.audio(independent)))

    def audio(self, independent, gain=180):
        # Four long-window scale-factor bands, one nonzero coefficient.
        # Reset only the arithmetic context to repeat the same spectrum.
        for k in range(4, 4 + self.transports):
            data = '00' + f'{gain:08b}' + '000000100' + '000000'
            if not independent:
                data += '1'
            yield data + CODES[k][0] + str(int(k % 2 == 0)) + '0'

    def expected(self, routes):
        """Explicit per-AU columns. Integers select ACNs, None denotes an empty slot."""
        dry = [self.dry(slot, [(0, ())] * len(routes)) for slot in range(self.transports)]
        fixed = ambient_columns(self.minimum) if self.minimum >= 0 else []
        size = (self.order + 1)**2
        pcm = []
        for au, row in enumerate(routes):
            columns = []
            for ch, target in enumerate([*row, *fixed]):
                if isinstance(target, int):
                    target = [int(k == target) for k in range(size)]
                columns.append([x * .5**(ch % 3) for x in (target or ())][:size])
            for sample in range(au*N, (au+1)*N):
                values = [0.] * size
                for signal, column in zip(dry, columns):
                    for k, coefficient in enumerate(column):
                        values[k] += coefficient * signal[sample]
                pcm.append(tuple(values))
        return pcm
