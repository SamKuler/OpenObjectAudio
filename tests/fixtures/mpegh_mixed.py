# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC speaker feeds, low-delay objects and a single terminal HOA field."""
from . import mpegh_bed as bed, mpegh_hoa as hoa, mpegh_oam as oam
from .mpegh_downmix import escaped, extensions
from .mpegh_fd import N, align, bits, reference
from .mpegh_history import BOUNDARIES, HISTORY
from .mpegh_hoa_vectors import REUSE, SCALAR, VectorField


def programme(groups, elements, *, reference=6, level=13, delay=True, lengths=False, preroll=False, inherit=False,
              scene=None):
    """Elements carry a configuration or core kind and one bit string per AU."""
    config = f'{level:08b}000110010{int(delay)}00{reference:06b}{len(groups)-1:05b}'
    for kind, count in groups:
        config += f'{kind:03b}{count-1:05b}' + ('0' if kind == 0 else '')
    config += escaped(len(elements) + preroll - 1, (4, 8, 16)) + str(int(lengths))
    if preroll:
        config += '11' '0011' '0000' '00'
    config += ''.join(oam.ELEMENT.get(kind, kind) for kind, _ in elements)

    def body(i, reuse=False):
        data = ''
        for kind, payloads in elements:
            payload = '0' if reuse and kind.startswith('11' '0101') else payloads[i]
            if lengths and kind in oam.ELEMENT:
                data += f'{len(payload):016b}'
            data += payload
        return data

    prefix = oam.roll(align('10' + body(0))) if preroll else ''
    units = [align('1' + prefix + body(0, inherit))]
    units.extend(align(('00' if preroll else '0') + body(i)) for i in range(1, len(elements[0][1])))
    suffix = '0' if scene is None else '1' + extensions((3, bits(scene)))
    return align(config + suffix), units


def extension(kind, descriptor, payloads, *, fragmented=False):
    header = f'11{kind:04b}{len(descriptor):04b}0{int(fragmented)}' + bits(descriptor)
    return header, [oam.extension(p, segment=flags if p else '') for p, flags in payloads]


def vectors(field):
    count = (field.order+1)**2
    slots = field.transports - (field.minimum+1)**2
    return [[bytes((17 + 53*ch + 91*i + 37*k) % 256 for k in range(count))
             for ch in range(slots)] for i in (0, 1)]


def m1(*, order=2, bed_layout=6, position=None, **options):
    """ISO/IEC 23008-9 Table 16, M1. Order zero omits the field for a dry reference."""
    groups, elements = [], []
    if bed_layout:
        groups.append((0, len(bed.LAYOUTS[bed_layout])))
        bins = iter(bed.bins(bed_layout))
        for kind in 'SPFP' if bed_layout == 6 else oam.bed_elements(bed_layout):
            frequencies = [next(bins) for _ in range(2 if kind == 'P' else 1)]
            elements.append((kind, [bed.audio_bits(bed_layout, i, sequence=kind, frequencies=frequencies)
                                    for i in (0, 1)]))
    groups.append((1, 2))
    left, right = ((20, 0, 6, 32), (-20, 0, 0, 20)), ((-20, 0, 0, 8), (20, 0, 6, 32))
    elements.append(extension(5, align('11001'), [(align(oam.intra(t)), '') for t in (left, right)]))
    for k in (12, 13):
        # Distinguish dry objects from larger speaker layouts using these bins.
        singles = [bed.audio_bits(2, i, sequence='S', frequencies=(k,)) for i in (0, 1)]
        elements.append(('S', [s[:2] + f'{176 + 4*i:08b}' + s[10:] for i, s in enumerate(singles)]))
    if order:
        field = VectorField(order, 1, 8, time=7, cosine=True)
        groups.append((3, field.transports))
        updates = [(field.metadata(not i, [REUSE if i else SCALAR]*4, b''.join(target)), '')
                   for i, target in enumerate(vectors(field))]
        at = len(elements) if position is None else position
        elements.extend(('S', data) for data in zip(field.audio(True, 164), field.audio(False, 164)))
        elements.insert(at, extension(7, field.descriptor(), updates))
    return programme(groups, elements, reference=bed_layout or 2, **options)


def m1_reference(*, order=2, bed_layout=6, preroll=False):
    """Direct IMDCT and real spherical harmonics. HOA uses 16 fewer gain steps."""
    speakers = bed.reference(bed_layout, preroll=preroll) if bed_layout else [()] * (2*N)
    objects = [(row[8]/2, row[9]/2) for row in bed.reference(19, preroll=preroll)]
    field = VectorField(order, 1, 8, time=7, cosine=True)
    columns = [tuple(field.column(v) for v in target) for target in vectors(field)]
    acn = field.interpolated(([columns[0]] if preroll else []) + columns)[-2*N:]
    return [s + o + tuple(v/16 for v in h) for s, o, h in zip(speakers, objects, acn)]


def segmented(*, split=True, omit_field=False, missing=False, preroll=False):
    """Two centre beds and two object groups. HOA completes on AU 2, XY on AU 3."""
    groups = [(0, 1), (0, 1), (1, 2), (1, 1)]
    signals = VectorField(3, 0, 12)
    audio = list(zip(signals.audio(True), *[signals.audio(False) for _ in range(3)]))
    elements = [('S', audio[10]), ('S', audio[11])]
    first, move = oam.metadata(512)
    xy = [(first, '11'), (None, ''), (None, ''), (move, '11')]
    if split:
        xy[1:] = [(move[:1], '10'), (move[1:2], '00'), (move[2:], '01')]
    elements += [extension(5, align('10' '000111' '001'), xy, fragmented=True),
                 ('P', [bits(bytes.fromhex(HISTORY[i][0]))[1:BOUNDARIES[i][2]] for i in range(4)])]
    if not omit_field:
        groups.append((3, 4))
        start, delta = hoa.metadata(hoa.START, *hoa.FIRST), hoa.metadata(None, *hoa.SECOND)
        hold = hoa.metadata(None, [0]*4, [False]*4)
        meta = [(start, '11'), (hold, '11'), (delta, '11'), (hold, '11')]
        if split:
            meta[1:3] = [(delta[:1], '10'), (delta[1:], '01')]
        if missing:
            meta[-1] = (None, '')
        elements.append(extension(7, hoa.descriptor(), meta, fragmented=True))
    z = [(align(oam.intra(((q, 0, 3, 32),), spread=5) + '10100' '0110'), '') for q in (-20, 0, 20, -10)]
    elements += [extension(5, align('11000'), z), ('S', audio[8])]
    if not omit_field:
        elements.extend(('S', data) for data in audio[:4])
    return programme(groups, elements, reference=1, lengths=True, preroll=preroll)


def segmented_reference(preroll=False):
    frames = [0] * (4 + preroll)
    hold = ([0]*4, [False]*4)
    acn = hoa.project(bed.synthesize(4, frames)[-4*N:], [hoa.FIRST, hold, hoa.SECOND, hold])
    speakers = bed.synthesize(19, frames)
    objects = reference([HISTORY[i][1] for i in ([0] if preroll else []) + list(range(4))])
    return [s[10:12] + xy + (s[8],) + h for s, xy, h in zip(speakers[-4*N:], objects[-4*N:], acn)]


def full_width(count=27):
    """One OAM per object and a single vector slot at the LC4 core limit."""
    elements = []
    single = bed.audio_bits(2, 0, sequence='S', frequencies=(6,))
    for i in range(count):
        target = align(oam.intra(((i-13, 0, 3, 32),)))
        elements.append(extension(5, align('11001'), [(target, '11')], fragmented=True))
        elements.append(('S', [single[:2] + f'{176-i:08b}' + single[10:]]))
    field = VectorField(3, -1, 1)
    words = vectors(field)[0][0]
    header = field.metadata(True, (SCALAR,), words)
    elements.insert(0, extension(7, field.descriptor(), [(header, '11')], fragmented=True))
    elements.append(('S', list(field.audio(True))))
    cfg, units = programme([(1, 1)]*count + [(3, 1)], elements, level=14)
    coefficients = field.expected([(field.column(words),)])
    expected = [o + h for o, h in zip(oam.sce_reference(count), coefficients)]
    return cfg, units, expected
