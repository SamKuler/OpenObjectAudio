# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC and Baseline point objects with an optional channel bed."""
from .mpegh_bed import ELEMENTS, LAYOUTS, audio_bits, reference as bed_reference
from .mpegh_downmix import escaped
from .mpegh_explicit import flexible
from .mpegh_fd import N, align, bits, reference as cosine


# Each row is (signed azimuth, signed elevation, radius, signed gain).
# Units are 1.5°, 3°, 2^(q/3)/2 and (q-32)/2 dB. Spread is fixed at 0.
START = ((20, 10, 3, 32), (-20, -10, 3, 20))
MIDDLE = ((10, 0, 3, 20), (-10, 0, 3, 32))
MOVED = ((5, 3, 3, 16), (-10, 0, 3, 32))
END = ((5, 3, 3, 16), (-40, 15, 3, -8))
WIDTHS = (8, 6, 4, 7)
ELEMENT = {'S': '000000', 'P': '0100000000', 'F': '10'}


def can_reuse_oam(library):
    if hasattr(library, 'can_reuse_mpegh_oam'):
        return library.can_reuse_mpegh_oam()
    # A pre-1.112 Python wrapper can still use a new object decoder.
    return library.abi >= (1, 112) and library.capabilities().get('mpegh_fd_objects', False)


def word(value, width):
    return f'{value % (1 << width):0{width}b}'


def intra(objects, *, fixed_radius=False, spread=0):
    # ISO/IEC 23008-9:2023 §5.14.7–8. Intra fields are grouped by
    # property. Dynamic updates transmit common fields (01) but omit fixed fields (1).
    if len(objects) == 1:
        return '1' + ''.join(word(v, w) for v, w in zip(objects[0], WIDTHS)) + word(spread, 7)
    data = '1'
    for field, (values, width) in enumerate(zip(zip(*objects), WIDTHS)):
        if field == 2 and fixed_radius:
            data += '1' + word(values[0], width)
        elif len(set(values)) == 1:
            data += '01' + word(values[0], width)
        else:
            data += '00' + ''.join(word(v, width) for v in values)
    return data + '1' + word(spread, 7)


# Dynamic updates are object-major. With nbits=4 the first object moves
# by (-5, +3, 0, -4) codes. Only the second gets a new absolute value.
DELTA = '00' '1' '010' '1' '1011' '1' '0011' '0' '1' '1100' '0'
ABSOLUTE = '01' '0' '1' + ''.join(word(v, w) for v, w in zip(END[1], WIDTHS))


def metadata(step=512):
    """Unframed extension payload bytes of the independent and dependent AUs."""
    first, second = intra(START), intra(MIDDLE)
    if step == 1024:
        return align(second), align(DELTA)
    if step == 512:
        return align('1' + first + '1' + second), align('1' + DELTA + '1' + ABSOLUTE)
    # Four slots, with absent interior and trailing updates.
    return align('1' + first + '0' + '1' + second + '0'), align('1' + DELTA + '00' + '1' + ABSOLUTE)


def bed_elements(cicp):
    return 'P' if cicp == 2 else ELEMENTS[cicp]


def config(bed=False, *, preroll=False, step=512, last=False, oam=None, sequence='SS',
           default=0, reference=None, delay=False, bed_cicp=0, bed_layout=None,
           fill_before='', fill_after='', fragmented=False, level=None, extensions=''):
    # LC Level 2–4, 48 kHz, 1024 samples. A bed may have its own
    # CICP layout independently of the programme reference layout.
    cicp = bed_cicp or (2 if bed else 0)
    reference = reference or cicp or 2
    channels = len(LAYOUTS[cicp]) if cicp else 0
    count = len(sequence) + sequence.count('P')
    if level is None:
        level = 12 if channels + count <= 9 else 13 if channels + count <= 16 else 14
    header = word(level, 8) + '00011' '001' '0' + str(int(delay)) + '00' + word(reference, 6)
    groups = '00000'
    bed_ids = ''
    if cicp:
        groups = '00001' '000' + word(channels - 1, 5)
        if bed_layout is not None:
            groups += '1' + bed_layout
        else:
            groups += '0' if cicp == reference else '1' '00' + word(cicp, 6)
        bed_ids = bed_elements(cicp)
    groups += '001' + word(count - 1, 5)
    if oam is None:
        length = '1' if step == N else '0' + word(step // 64 - 1, 6)
        oam = align('1' + length + '001')  # Low delay, room coordinates, uniform spread.
    size = '1' + word(default - 1, 8) if default else '0'
    ext = '11' '0101' + word(len(oam), 4) + size + str(int(fragmented)) + bits(oam)
    elements = '11' '0011' '0000' '00' if preroll else ''
    elements += ''.join(ELEMENT[k] for k in bed_ids)
    objects = ''.join(ELEMENT[k] for k in sequence)
    ext = fill_before + ext + fill_after
    elements += objects + ext if last else ext + objects
    extra = preroll + bool(fill_before) + bool(fill_after)
    element_count = escaped(len(sequence) + len(bed_ids) + extra, (4, 8, 16))
    return align(header + groups + element_count + '0' + elements + ('1' + extensions if extensions else '0'))


def sce_objects(count, *, fdp=False):
    """One SCE per object, descending gains and independent arithmetic histories."""
    left, right = (20, 0, 3, 32), (-20, 0, 3, 32)
    start = (left, right) * (count // 2) + (left,) * (count % 2)
    # One absolute update moves object 0 to R. Spread stays fixed.
    move = '01' '1' + ''.join(word(v, w) for v, w in zip(right, WIDTHS)) + '0' * (count - 1)
    out = []
    for i, payload in enumerate((intra(start), move)):
        audio = audio_bits(2, i, sequence='S', frequencies=(6,))
        data = str(1 - i) + extension(align(payload))
        for slot in range(count):
            single = audio[:2] + word(176 + 4*i - slot, 8) + audio[10:]
            if fdp and i and not slot:
                # Dependency, long window. FDP follows the LTPF flag.
                single = single[:20] + '1' + word(200, 8) + single[21:]
            data += single
        out.append(align(data))
    return tuple(out)


def sce_reference(count):
    first, second = ([(6, 1, 176)],), ([(7, -1, 180)],)
    levels = [2 ** (-slot / 4) for slot in range(count)]
    return [tuple(x * gain for gain in levels) for x, in cosine([first, second])]


def extension(payload, *, segment='', use_default=False):
    if payload is None:
        return '0'
    return ('11' if use_default else '10' + word(len(payload), 8)) + segment + bits(payload)


def au(index, payload, bed=False, *, roll='', last=False, sequence='SS', use_default=False, bed_cicp=0,
       segment=''):
    data = str(1 - index) + roll
    cicp = bed_cicp or (2 if bed else 0)
    if cicp:
        data += audio_bits(cicp, index, sequence=bed_elements(cicp))
    ext = extension(payload, segment=segment, use_default=use_default)
    if cicp > 2:
        # The multichannel bed already uses bin 6 for C. Give the two
        # object SCEs distinct global gains after their FD and TNS bits.
        objects = ''
        for i, kind in enumerate(sequence):
            sce = audio_bits(2, index, sequence=kind, frequencies=(6 + i,))
            gain = int(sce[2:10], 2) + (3 if i == 0 else -3)
            objects += sce[:2] + word(gain, 8) + sce[10:]
    else:
        objects = audio_bits(2, index, sequence=sequence, frequencies=(6, 7))
    return align(data + (objects + ext if last else ext + objects))


def roll(prior):
    # Same configuration, no crossfade, one hidden independent AU.
    body = '0000' '00' '01' + word(len(prior), 16) + bits(prior)
    return '10' + word(len(body) // 8, 8) + body


def frames(bed=False, *, preroll=False, step=512, last=False):
    first, second = metadata(step)
    extension = ''
    if preroll:
        # The hidden AU ends at START, the first main AU at MIDDLE.
        prior_md = align(intra(START) if step == N else ('1' + intra(START)) * (N // step))
        prior = au(0, prior_md, bed, roll='0', last=last)
        extension = roll(prior)
    return (au(0, first, bed, roll=extension, last=last),
            au(1, second, bed, roll='0' if preroll else '', last=last))


def reference(bed=False, *, preroll=False, bed_cicp=0):
    """Dry PCM from the authored spectral coefficients in signal order."""
    cicp = bed_cicp or (2 if bed else 0)
    planes = []
    for k, scale in ((6, 183), (7, 177)) if cicp > 2 else ((6, 180), (7, 180)):
        first = ([(k, -2 if k % 2 else 1, scale)],)
        second = ([(k ^ 1, 1 if k % 2 else -1, scale + 4)],)
        planes.append([x for x, in cosine([first] * (1 + preroll) + [second])][-2*N:])
    objects = list(zip(*planes))
    if not cicp:
        return objects
    return [direct + pair for direct, pair in zip(bed_reference(cicp, preroll=preroll), objects)]


# C/LFE by index, right-first surrounds by angle, L/R from the reference.
# Each pair names the grouping of the spectral bins on the wire.
SPLIT_BED = (('01' '00001' '0000010' '0000011', (('S', (9,)), ('F', (1,)))),
             (flexible(((-110, 0), True)), (('P', (11, 10)),)),
             ('', (('P', (4, 5)),)))


def grouped(*, bed=False, channel_groups=(), preroll=False, lengths=False, nonuniform=False, repeat_pair=True,
            z_elevation_code=0, z_nonuniform=None, uniform_width=0, pair_update=DELTA, reuse_preroll_pair=False):
    """A 256-sample X/Y group and a 1024-sample Z group with priority."""
    # X and Y trade sides between samples 255 and 767. Only the second
    # group's first header uses the default length. Each group has its own
    # fixed fields, omitted targets, and independent history of updates.
    left, right = ((20, 0, 3, 32), (-20, 0, 3, 20)), ((-20, 0, 3, 32), (20, 0, 3, 20))
    if z_nonuniform is None:
        z_nonuniform = nonuniform
    extra = '00011' '0001' if nonuniform else ''
    first = '1' + intra(left, spread=17 if nonuniform else uniform_width) + extra
    swap = '1' + intra(right, spread=17 if nonuniform else uniform_width) + extra
    xy = align(first + '0' + swap + '0')
    z = align(intra(((-20, z_elevation_code, 3, 32),), spread=0 if z_nonuniform else uniform_width)
              + ('10100' '0110' if z_nonuniform else '') + '101')
    # Z moves +40 azimuth codes, priority changes by -2. The pair
    # omits its second OAM or sends its update in the last slot.
    delta = '00' '1' '101' '1' + word(40, 7) + '0000' + ('00' if z_nonuniform else '') + '11110'
    pair = align('10' '000011' '00' + str(int(not nonuniform)))
    single = align('1101' + str(int(not z_nonuniform)))
    header = word(12, 8) + '00011' '001' '01' '00' '000010'
    if bed:
        channel_groups = (('', (('P', (4, 5)),)),)
    groups = word(1 + len(channel_groups), 5)
    speakers = []
    for layout, elements in channel_groups:
        count = sum(len(bins) for _, bins in elements)
        groups += '000' + word(count - 1, 5) + ('1' + layout if layout else '0')
        speakers.extend(elements)
    groups += '001' '00001' '001' '00000'
    entries = [('11' '0011' '0000' '00' if preroll else ''), *(ELEMENT[k] for k, _ in speakers),
               '11' '0101' '0010' '01' + bits(pair), ELEMENT['P'],
               '11' '0101' '0001' '1' + word(len(z) - 1, 8) + '0' + bits(single), ELEMENT['S']]
    config = align(header + groups + word(3 + len(speakers) + preroll, 4) + str(int(lengths)) + ''.join(entries) + '0')

    def unit(i, p, s, roll_bits):
        def audio(kind, bins):
            value = audio_bits(2, i, sequence=kind, frequencies=bins)
            return (word(len(value), 16) if lengths else '') + value
        return align(str(1-i) + roll_bits + ''.join(audio(k, bins) for k, bins in speakers) +
                     extension(p, segment='11' if p else '') + audio('P', (6, 7)) +
                     extension(s, use_default=not i) + audio('S', (8,)))

    hidden = unit(0, xy, z, '0') if preroll else None
    a = unit(0, None if reuse_preroll_pair else xy, z, roll(hidden) if hidden else '')
    b = unit(1, None if repeat_pair else align('0001' + pair_update), align(delta) if repeat_pair else b'',
             '0' if preroll else '')
    return config, a, b


def grouped_reference(bed=False, preroll=False):
    first, second = ([(8, 1, 180)],), ([(9, -1, 184)],)
    z = cosine([first] * (1 + preroll) + [second])[-2*N:]
    return [(*row, sample) for row, (sample,) in zip(reference(bed, preroll=preroll), z)]


def split_reference(preroll=False):
    # Reorder the independent CICP 19 cosine reference into C, LFE,
    # Rs, Ls, L, R, then append the three objects in both OAM groups.
    source = bed_reference(19, preroll=preroll)
    return [tuple(row[i] for i in (5, 3, 7, 6, 0, 1)) + xyz
            for row, xyz in zip(source, grouped_reference(preroll=preroll))]
