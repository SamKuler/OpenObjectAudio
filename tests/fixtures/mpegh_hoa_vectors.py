# SPDX-License-Identifier: Apache-2.0
"""Scalar-quantized MPEG-H HOA vectors with independently specified endpoints."""
from dataclasses import dataclass
from hashlib import sha256
import json
from math import isqrt, pi, sin
from pathlib import Path
import re

from .mpegh_fd import N, align
from .mpegh_hoa import config
from .mpegh_oam import roll
from .mpegh_directions import n3d
from .mpegh_hoa_dynamic import EMPTY, HOLD, RELEASE, VariableField, ambient, direction


SCALAR = '01' '0101'  # ChannelType, NbitsQ
REUSE = '01' '00'
NEW = '01' '1' '0101'  # CodedVVecLength 1 also has NewChannelTypeOne.
CONTINUE = '01' '0' '0101'
TIMES = (0, 64, 128, 256, 384, 512, 768, 1024)


@dataclass(frozen=True)
class VectorField(VariableField):
    length: int = 0
    time: int = 3
    cosine: bool = False
    diff: int = 0
    num_sources: int = 2
    gain_bits: int = 4

    def descriptor(self):
        head = f'{self.order:03b}00{self.minimum + 1:03b}1'
        spatial = f'{self.time:03b}{int(self.cosine)}{self.length:02b}10000'
        diff = f'{self.diff:0{(self.order - self.minimum).bit_length()}b}'
        vq = {1: '10', 2: '11', 3: '100'}[self.order]
        phase = '0' if self.minimum == 1 else ''
        prediction = f'{self.num_sources-1:02b}{self.gain_bits-1:04b}'
        return align(head + spatial + diff + vq + phase + prediction + '0000')

    def config(self, preroll=False):
        return config(hoa=self.descriptor(), sequence=self.sequence, preroll=preroll,
                      level=13, reference=2)

    def column(self, words):
        start = (self.minimum + 1)**2 if self.length else 0
        return (0.,)*start + tuple((q - 128)*(self.order+1) / 128 for q in words)

    def weights(self):
        length = TIMES[self.time]
        for i in range(N):
            if i >= length:
                yield 1.
            elif self.cosine:
                yield sin(pi*i/(2*length))**2
            else:
                yield i/(length-1)

    def interpolated(self, targets):
        # Mix static endpoint fields separately, then interpolate in ACN space.
        left = self.expected([targets[0], *targets[:-1]])
        right = self.expected(targets)
        weights = list(self.weights())
        return [tuple((1-w)*u + w*v for u, v in zip(a, b))
                for w, a, b in zip(weights*len(targets), left, right)]


def moving(field, *, preroll=False):
    start = (field.minimum+1)**2 if field.length else 0
    count = (field.order+1)**2 - start
    slots = field.transports - (field.minimum+1)**2
    headers = [NEW if field.length == 1 else SCALAR, REUSE, SCALAR,
               CONTINUE if field.length == 1 else SCALAR]
    targets, frames = [], []
    for i, header in enumerate(headers):
        # Include both endpoints and the exact zero of the unsigned quantizer.
        values = (0, 255, 128, 1, 127, 129, 64, 192, 254, 160, 32, 96, 17, 228, 91, 85)
        vectors = [bytes(values[(k+3*ch+5*i) % len(values)] for k in range(count))
                   for ch in range(slots)]
        prefix = '0' if preroll else ''
        if preroll and i == 0:
            prior = [v[::-1] for v in vectors]
            targets.append(tuple(field.column(v) for v in prior))
            prefix = roll(field.frame(True, [header]*slots, prefix='0', vectors=b''.join(prior)))
        targets.append(tuple(field.column(v) for v in vectors))
        frames.append(field.frame(i == 0, [header]*slots, prefix=prefix, refresh=i == 3, vectors=b''.join(vectors)))
    return frames, field.interpolated(targets)[N if preroll else 0:]


def huffman_codes(path):
    """Read symbol-to-bitstring mappings directly, independently of the generated trees."""
    pin = Path(__file__).resolve().parents[2] / 'third_party/mpegh-hoa/huffman.json'
    data = Path(path).read_bytes()
    if sha256(data).hexdigest() != json.loads(pin.read_text('utf-8'))['source_sha256']:
        raise ValueError('expected the pinned MPEG-H HOA ROM')
    source = data.decode('utf-8').split('ia_hoa_frame_huffman_table', 1)[1].split(';', 1)[0]
    triples = iter(re.findall(r'\{\s*(\d+),\s*(\d+),\s*(\d+)\s*\}', source))
    codes = {}
    for width in range(6, 16):
        for index in range(1, 6):
            for _ in range(width):
                symbol, size, word = map(int, next(triples))
                codes[width, index, symbol] = f'{word:0{size}b}'
    return codes


def huff_word(codes, width, index, value):
    """Magnitude class prefix, sign, then the bits below the implicit leading 1."""
    magnitude = abs(value)
    prefix = codes[width, index, magnitude.bit_length()]
    if not magnitude:
        return prefix
    return prefix + ('1' if value > 0 else '0') + bin(magnitude)[3:]


def huff_header(width, *, predict=None, by_order=False, new=None):
    # Absolute frames omit PFlag. Only an absolute length-mode-1
    # vector has a NewChannelTypeOne bit.
    fresh = '' if new is None else str(int(new))
    delta = '' if predict is None else str(int(predict))
    return f'01{fresh}{width:04b}{delta}{int(by_order)}'


def huffman_sweep(codes, width):
    """All five books, including every class in each of the three ACN ranges."""
    field = VectorField(3, -1, 4)
    frames, targets = [], []
    # Frame 2 reuses the predictive header. Frame 3 changes precision,
    # frame 4 predicts at the original precision. Frame 5 refreshes all slots.
    for au, (q, prediction, split) in enumerate(((width, None, True), (width, True, False),
                                                  (width, True, False), (21-width, False, False),
                                                  (width, True, True), (width, None, False))):
        header = REUSE if au == 2 else huff_header(q, predict=prediction, by_order=split)
        payload, columns = [], []
        for slot in range(4):
            column = []
            for acn in range(16):
                index = max(1, isqrt(acn)) if split else (4 if prediction else 5)
                # The first four ACNs occupy the first book, five the
                # second and seven the third. Walk each range in slot order.
                group = (0, 4, 5, 7)[index] if split else 16
                rank = slot*group + acn
                size = rank % q
                value = (1 << size) - 1
                if (rank + au) % 2:
                    value = -value
                payload.append(huff_word(codes, q, index, value))
                previous = targets[-1][slot][acn] if prediction else 0.
                column.append(previous + value * 4 / (1 << (q-1)))
            columns.append(column)
        targets.append(columns)
        frames.append(field.frame(au == 0, [header]*4, refresh=au == 5, vectors=''.join(payload)))
    return field, frames, field.interpolated(targets)


def separated_vectors(codes):
    """Two distinct vector headers separated by an empty transport."""
    field = VectorField(3, 1, 7, length=2)
    # The first transmitted weight is ACN 4. The book switches at ACN 9.
    high = tuple(range(1, 13))
    low = tuple(-31*k for k in high)
    delta = tuple(17*k for k in high)
    first = ''.join(huff_word(codes, 6, book, x)
                    for book, x in zip([2]*5 + [3]*7, high))
    second = ''.join(huff_word(codes, 12, 5, x) for x in low)
    residual = ''.join(huff_word(codes, 12, 4, x) for x in delta)
    frames = [field.frame(True, (huff_header(6, by_order=True), EMPTY, huff_header(12)),
                          vectors=first+second),
              field.frame(False, (REUSE, EMPTY, huff_header(12, predict=True)), vectors=first+residual),
              field.frame(False, (REUSE, EMPTY, REUSE), vectors=first+residual)]
    a = (0.,)*4 + tuple(x/8 for x in high)
    targets = [(a, None, (0.,)*4 + tuple((x+i*d)/512 for x, d in zip(low, delta))) for i in range(3)]
    return field, frames, field.interpolated(targets)


def alternating(field, nodes, targets, *, preroll=False):
    """Each variable slot alternates between a direction ID and scalar words."""
    size = (field.order+1)**2
    frames, columns = [], []
    for i, row in enumerate(targets):
        independent = i == 0 or (preroll and i == 1)
        refresh = i == 2
        header = NEW if field.length == 1 and (independent or refresh) else SCALAR
        slots = [header if isinstance(t, bytes) else direction(t) for t in row]
        values = b''.join(t for t in row if isinstance(t, bytes))
        prefix = roll(frames[0]) if preroll and i == 1 else '0' if preroll else ''
        frames.append(field.frame(independent, slots, prefix=prefix, refresh=refresh, vectors=values))
        columns.append([field.column(t) if isinstance(t, bytes) else
                        n3d(*nodes[t-1])[:size] if t else (0.,)*size for t in row])

    # Start with just the fixed ambient field. Add the two independently
    # windowed endpoint signals for each foreground slot on the AU clock.
    rows = [(None,)*len(row) for row in targets]
    expected = [list(row) for row in field.expected(rows)]
    vector_window = list(field.weights())
    direction_window = [sin(pi*i/(2*N))**2 for i in range(N)]
    for ch in range(len(targets[0])):
        signal = field.dry(ch, [(0, ())]*len(targets))
        for au, row in enumerate(targets):
            left, right = columns[max(0, au-1)][ch], columns[au][ch]
            window = vector_window if isinstance(row[ch], bytes) else direction_window
            for i, w in enumerate(window):
                sample = au*N+i
                value = signal[sample] * .5**(ch % 3)
                for k in range(size):
                    expected[sample][k] += (value*(1-w))*left[k] + (value*w)*right[k]
    return frames[int(preroll):], expected[N if preroll else 0:]


HANDOFF_WEIGHTS = bytes((255, 91, 0, 127, 128, 13, 246, 202))


def handoff_metadata(full=HANDOFF_WEIGHTS):
    # A vector already active at the start of AU 1 continues to carry
    # ACN 3 for that AU. Only AU 2 omits that byte from the payload.
    field = VectorField(2, 0, 3, length=1, diff=1)
    brief = full[:2] + full[3:]
    return field, [field.metadata(True, (NEW, EMPTY), full),
                   field.metadata(True, (CONTINUE, ambient('10', 1)), full),
                   field.metadata(False, (REUSE, HOLD), brief),
                   field.metadata(False, (REUSE, RELEASE), full),
                   field.metadata(False, (REUSE, EMPTY), full)]


def handoff(full=HANDOFF_WEIGHTS):
    field, metadata = handoff_metadata(full)
    frames = [field.unit(i == 0, payload) for i, payload in enumerate(metadata)]
    column = field.column(full)
    muted = (*column[:3], 0., *column[4:])
    expected = field.expected([(column, None), (muted, 3), (muted, 3), (muted, 3), (column, None)])
    dry = field.dry(0, [(0, ())] * len(frames))
    for i, weight in enumerate(field.weights()):
        angle = pi*i/(2*N)
        for sample, scale in ((N+i, 1-sin(angle)**2), (3*N+i, weight*sin(angle)**2)):
            row = list(expected[sample])
            row[3] += column[3] * dry[sample] * scale
            expected[sample] = tuple(row)
    return field, frames, expected
