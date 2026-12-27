# SPDX-License-Identifier: Apache-2.0
"""Self-authored MPEG-H downmixConfig() and DownmixMatrix() bit strings.

The writer follows the field order that libmpegh f7ff0ac and Fraunhofer
mpeghdec 4448b69 both read. Where they differ, it uses the readings that
OOA documents: zero runs closed by a one in the compact matrix
(Fraunhofer) and fractional raw gains (libmpegh)."""
from functools import lru_cache
import math
from operator import mul

from .mpegh_bed import ELEMENTS, LAYOUTS, audio_bits, synthesize
from .mpegh_fd import N, align

# CICP mirror pairs. Heights with the same azimuth as a ground speaker
# remain distinct when forming compact configurations.
GEOMETRY = {2: (0, 0, False), 3: (0, 0, True), 10: (180, 0, False),
            19: (0, 35, False), 22: (180, 35, False), 25: (0, 90, False),
            26: (45, -15, True), 36: (-45, -15, True), 29: (0, -15, False)}
for first, az, el in ((0, 30, 0), (4, 110, 0), (8, 135, 0), (13, 90, 0), (15, 60, 0),
                      (17, 30, 35), (20, 135, 35), (23, 90, 35), (27, 45, -15), (30, 110, 35),
                      (32, 45, 35), (41, 150, 0)):
    GEOMETRY[first] = (az, el, False)
    GEOMETRY[first + 1] = (-az, el, False)
STEREO = (0, 1)


def uint(value, width):
    assert 0 <= value < (1 << width) or width == 0 and value == 0, (value, width)
    return f'{value:0{width}b}' if width else ''


def escaped(value, widths):
    out = ''
    for i, width in enumerate(widths):
        top = (1 << width) - 1
        if value < top or i == len(widths) - 1:
            return out + uint(value, width)
        out += uint(top, width)
        value -= top
    raise AssertionError(value)


def extensions(*items):
    """mpegh3daConfigExtension() after its presence flag. Items are (id, bits)."""
    out = escaped(len(items) - 1, (2, 4, 8))
    for ext_id, payload in items:
        payload += '0' * (-len(payload) % 8)
        out += escaped(ext_id, (4, 8, 16)) + escaped(len(payload) // 8, (4, 8, 16)) + payload
    return out


def downmix_config(targets, *, kind=2, passive=True, immersive=False, phase_align=0):
    """targets: (downmix_id, downmix_type, cicp, [(group_ids, matrix_bits)])."""
    out = uint(kind, 2)
    if kind in (0, 2):
        out += str(int(passive)) + ('' if passive else uint(phase_align, 3)) + str(int(immersive))
    if kind in (1, 2):
        out += uint(len(targets), 5)
        for downmix_id, downmix_type, cicp, matrices in targets:
            out += uint(downmix_id, 7) + uint(downmix_type, 2) + uint(cicp, 6)
            if downmix_type != 1:
                continue
            out += escaped(len(matrices) - 1, (1, 3, 0))
            for groups, bits in matrices:
                out += escaped(len(groups) - 1, (1, 4, 4)) + ''.join(uint(g, 5) for g in groups)
                out += escaped(len(bits), (8, 8, 12)) + bits
    return out


def grouped_config(layouts, matrices=None, *, active=False, level=0x0c, reference=2, target=2,
                   preroll=False, lengths=False, sequence=None):
    """Groups inherit the reference layout or carry their own CICP override."""
    from .mpegh_oam import ELEMENT
    header = uint(level, 8) + '00011' '001' '00' '00' + uint(reference, 6)
    directory = uint(len(layouts) - 1, 5)
    for layout in layouts:
        directory += '000' + uint(len(LAYOUTS[layout]) - 1, 5)
        directory += '0' if layout == reference else '100' + uint(layout, 6)
    if sequence is None:
        sequence = ''.join('P' if layout == 2 else ELEMENTS[layout] for layout in layouts)
    elements = escaped(len(sequence) + preroll - 1, (4, 8, 16)) + str(int(lengths))
    if preroll:
        elements += '110011000000'
    elements += ''.join(ELEMENT[k] for k in sequence)
    if matrices is None:
        return align(header + directory + elements + '0')
    ext = downmix_config([(9, 1, target, matrices)], passive=not active)
    return align(header + directory + elements + '1' + extensions((1, ext)))


def compact(speakers):
    """(kind, first, second, lfe) in coded order, kind 'C', 'S' or 'P'."""
    geo = [GEOMETRY[s] for s in speakers]
    used, entries = [False] * len(geo), []
    for i, (az, el, lfe) in enumerate(geo):
        if used[i]:
            continue
        used[i] = True
        if az in (0, 180, -180):
            entries.append(('C', i, i, lfe))
            continue
        for j in range(i + 1, len(geo)):
            if not used[j] and geo[j] == (-az, el, lfe):
                used[j] = True
                entries.append(('P', i, j, lfe) if az > 0 else ('P', j, i, lfe))
                break
        else:
            entries.append(('S', i, i, lfe))
    return entries


def gain_table(minimum, maximum, precision):
    scale = 1 << precision
    units = [g * scale for g in range(0, minimum - 1, -3)] + [g * scale for g in range(3, maximum + 1, 3)]
    units += [g * scale for g in range(0, minimum - 1, -1) if g % 3]
    units += [g * scale for g in range(1, maximum + 1) if g % 3]
    for p in range(1, precision + 1):
        step = scale >> p
        units += [u for u in range(0, minimum * scale - 1, -step) if (-u) & step]
        units += [u for u in range(step, maximum * scale + 1, step) if u & step]
    return [u / scale for u in units] + [None]


def rice(value, param, max_head):
    head = value >> param
    assert head <= max_head
    return '0' * head + ('1' if head < max_head else '') + uint(value & ((1 << param) - 1), param)


def truncated(value, size):
    width = size.bit_length() - 1
    unused = (1 << (width + 1)) - size
    if value < unused:
        return uint(value, width)
    x = value + unused
    return uint(x >> 1, width) + str(x & 1)


def equalizers(filters, mapping, *, precision=1, extended=False):
    """(scaling dB, [(Hz, Q, centre dB), ...]) per EQ and a zero-based index or None per input."""
    def gain(value, level):
        width = 4 + int(extended) + level
        step = (1, .5, .25, .1)[level]
        code = round(value / step)
        assert abs(value - step * code) < 1e-6
        return uint(code + 2**(width - 1), width)

    out = escaped(len(filters) - 1, (3, 5, 0)) + uint(precision, 2) + str(int(extended))
    for scaling, peaks in filters:
        out += escaped(len(peaks) - 1, (2, 4, 0))
        decade, leading = 0, 10
        for hz, quality, db in peaks:
            exponent = len(str(hz)) - 2
            digits = hz // 10**exponent
            assert digits * 10**exponent == hz
            out += truncated(exponent - decade, 4 - decade)
            if exponent != decade:
                leading = 10
            out += truncated(digits - leading, (25 if exponent == 3 else 100) - leading)
            decade, leading = exponent, digits
            if quality <= 1:
                out += uint(round(quality * 20) - 1, 5)
            else:
                out += uint(20 * 8 + round(quality * 10) - 11, 8)
            out += gain(db, precision)
        out += gain(scaling, min(3, precision + 1))
    return out + ''.join('0' if i is None else '1' + truncated(i, len(filters)) for i in mapping)


def matrix(inputs, gains, *, outputs=STEREO, precision=0, maximum=0, minimum=-8, raw_compact=False,
           lfe_only=True, raw_gains=False, param=1, run_param=1, separable=None, symmetric=None,
           full_single=False, equalizer='', template=()):
    """gains[(input_slot, output_slot)] in dB. Missing entries are silent.

    separable and symmetric are per compact output, or None to send the
    "all" flag. The writer asserts that every gain it does not code
    matches the value the reader will copy into it."""
    ins, outs = compact(inputs), compact(outputs)
    db = lambda i, o: gains.get((i, o))
    out = '1' + equalizer if equalizer else '0'
    out += uint(precision, 2) + escaped(maximum, (3, 4, 0)) + escaped(-minimum - 1, (4, 5, 0))
    sep = separable if separable is not None else [e[0] == 'P' for e in outs]
    sym = symmetric if symmetric is not None else [True] * len(outs)
    out += '1' if separable is None else '0' + ''.join(str(int(f)) for f, e in zip(sep, outs) if e[0] == 'P')
    out += '1' if symmetric is None else '0' + ''.join(str(int(f)) for f in sym)
    out += str(int(lfe_only)) + str(int(raw_compact))

    def present(a, b):
        cells = {(x, y) for x in (a[1], a[2]) for y in (b[1], b[2])}
        return int(any(db(*c) is not None for c in cells))
    cells = [[present(a, b) for b in outs] for a in ins]
    if raw_compact:
        out += ''.join(str(cells[i][j]) for i, a in enumerate(ins) for j, b in enumerate(outs)
                       if not lfe_only or a[3] == b[3])
    else:
        # The template lists predicted routes in compact row and column order.
        out += str(int(bool(template)))
        flat = [cells[i][j] ^ int((i, j) in template) for i, a in enumerate(ins) for j, b in enumerate(outs)
                if not lfe_only or (not a[3] and not b[3])]
        out += uint(run_param, 4 if len(flat) >= 256 else 3)
        run, max_head = 0, len(flat) >> run_param
        for k, bit in enumerate(flat):
            if bit:
                out += rice(run, run_param, max_head)
                run = 0
            else:
                run += 1
        if run or not flat or not flat[-1]:
            out += rice(run, run_param, max_head)
        out += ''.join(str(cells[i][j]) for i, a in enumerate(ins) for j, b in enumerate(outs)
                       if lfe_only and a[3] and b[3])
    out += str(int(full_single)) + str(int(raw_gains))
    table = gain_table(minimum, maximum, precision)
    if not raw_gains:
        out += uint(param, 3)

    def code(value):
        if raw_gains:
            size = ((maximum - minimum) << precision) + 2
            index = size - 1 if value is None else round((maximum - value) * (1 << precision))
            return truncated(index, size)
        return rice(table.index(value), param, (len(table) - 1) >> param)

    for i, a in enumerate(ins):
        for j, b in enumerate(outs):
            if not cells[i][j]:
                continue
            i1, i2, o1, o2 = a[1], a[2], b[1], b[2]
            coded = [(i1, o1)]
            copies = []
            if a[0] != 'P' and b[0] == 'P':
                if sym[j] and not (a[0] == 'S' and full_single):
                    copies.append(((i1, o2), (i1, o1)))
                else:
                    coded.append((i1, o2))
            elif a[0] == 'P' and b[0] != 'P':
                if sym[j]:
                    copies.append(((i2, o1), (i1, o1)))
                else:
                    coded.append((i2, o1))
            elif a[0] == 'P' and b[0] == 'P':
                if sep[j] and sym[j]:
                    copies.append(((i2, o2), (i1, o1)))
                elif sym[j]:
                    coded.append((i1, o2))
                    copies += [((i2, o1), (i1, o2)), ((i2, o2), (i1, o1))]
                elif sep[j]:
                    coded.append((i2, o2))
                else:
                    coded += [(i1, o2), (i2, o1), (i2, o2)]
            for target, source in copies:
                assert db(*target) == db(*source), (target, source)
            if sep[j] and a[0] == 'P' and b[0] == 'P':
                assert db(i1, o2) is None and db(i2, o1) is None
            out += ''.join(code(db(*c)) for c in coded)
    return out


def linear(gains, inputs, outputs=STEREO):
    """Input-major linear matrix from dB gains."""
    return [[0.0 if gains.get((i, o)) is None else 10 ** (gains[(i, o)] / 20)
             for o in range(len(outputs))] for i in range(len(inputs))]


# The front pair has different curves. Centre shares R's curve, LFE gets
# only a constant offset and the left surround bypasses the equalizers.
_FILTERS = ((-1.25, ((90, 3.2, 6), (18000, 1.1, -4.5))),
            (2.25, ((180, .65, -7.5), (280, 1.3, 2), (23000, 10.6, 4))),
            (.75, ((1000, 1, 0),)))
_MAPPING = (1, 0, 0, 2, None, 1)
_ROUTES = {(0, 0): 0, (0, 1): -6, (1, 0): -3, (1, 1): -2, (2, 0): -5, (2, 1): -4,
           (3, 0): -3, (3, 1): -6, (4, 0): 0, (5, 1): 0}


def frequency_bits():
    eq = equalizers(_FILTERS, _MAPPING)
    return matrix(range(6), _ROUTES, raw_compact=True,
                  separable=[False], symmetric=[False], lfe_only=False, equalizer=eq)


def frequency_eq(*, active=False):
    """CICP 6 to 2, downmix ID 9, quarter-dB offsets and multiple peak sections."""
    return extensions((1, downmix_config([(9, 1, 2, [([0], frequency_bits())])], passive=not active)))


def grouped_eq(*, active=False, preroll=False):
    """Two flat stereo groups share one matrix around a 5.1 group with its own EQ."""
    from .mpegh_oam import roll
    stereo = matrix(STEREO, {(0, 0): -3, (1, 1): -6}, symmetric=[False])
    cfg = grouped_config((2, 6, 2), [([1], frequency_bits()), ([2, 0], stereo)],
                         level=0x12, active=active, preroll=preroll)
    units = []
    for i in range(2):
        front = audio_bits(2, i, sequence='P', frequencies=(10, 11))
        end = audio_bits(2, i, sequence='P', frequencies=(12, 13))
        core = front + audio_bits(6, i) + end
        prefix = ('0' if i else roll(align('10' + core))) if preroll else ''
        units.append(align(str(1-i) + prefix + core))
    return cfg, units


def frequency_matrix():
    return linear({(i, o): g + (_FILTERS[_MAPPING[i]][0] if _MAPPING[i] is not None else 0)
                   for (i, o), g in _ROUTES.items()}, range(6))


# Exclusive ERB endpoints for the 512-point transform, verified by windowed
# impulse responses from mpeghdec 4448b69. The final band includes Nyquist.
_EDGES = (*range(34), 36, 39, 43, 47, 51, 55, 60, 65, 70, 77, 84, 91, 98, 106, 115,
          125, 136, 148, 160, 174, 189, 205, 222, 241, 257)


def _response(hz, peaks):
    """Magnitude of a cascade of analogue peaks, with reciprocal sections for cuts."""
    if not hz:
        return 1.
    result = 1.
    for centre, q, db in peaks:
        detuning = q * (hz / centre - centre / hz)
        boost = abs((detuning + 1j * 10 ** (abs(db) / 20)) / (detuning + 1j))
        result *= boost if db >= 0 else 1 / boost
    return result


def frequency_bands(filters=_FILTERS, mapping=_MAPPING):
    centres = [(a + b - 1) * 24000 / 514 for a, b in zip(_EDGES, _EDGES[1:])]
    return [[_response(hz, filters[j][1]) for hz in centres] if j is not None else [1.] * len(centres)
            for j in mapping]


def filter_input(samples, bands):
    """Windowed circular convolution in the time domain, with 256 samples of core overlap."""
    hop = 256
    size = 2 * hop
    if all(g == 1 for g in bands):
        return samples[:-hop]
    bins = [g for g, a, b in zip(bands, _EDGES, _EDGES[1:]) for _ in range(a, b)]
    # Even, real kernel. DC and Nyquist occur once, the other bins twice.
    kernel = [(bins[0] + (-1)**n * bins[-1] +
               2 * sum(g * math.cos(2*math.pi*k*n/size) for k, g in enumerate(bins[1:-1], 1))) / size
              for n in range(size)] * 2
    window = [math.sin(math.pi * (n + .5) / size) for n in range(size)]
    padded = [0.] * hop + list(samples)
    result = [0.] * len(padded)
    for start in range(0, len(padded) - hop, hop):
        block = [x * w for x, w in zip(padded[start:start+size], window)]
        for n, w in enumerate(window):
            result[start+n] += w * sum(map(mul, block, kernel[size-n:2*size-n]))
    return result[hop:-hop]


@lru_cache(maxsize=4)
def frequency_output(units=2, *, preroll=False):
    """Complete stereo programme before MHAS trims and movie edits."""
    sequence = ([0] if preroll else []) + [i % 2 for i in range(units)]
    source = synthesize(6, sequence + [None])[:len(sequence)*N + 256]
    filtered = [filter_input(x, bands) for x, bands in zip(zip(*source), frequency_bands())]
    matrix = frequency_matrix()
    return [tuple(sum(x * g[o] for x, g in zip(row, matrix)) for o in range(2))
            for row in zip(*filtered)][-units*N:]
