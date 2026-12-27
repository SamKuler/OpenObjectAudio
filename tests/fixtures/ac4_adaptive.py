# SPDX-License-Identifier: Apache-2.0
"""Self-authored A-JOC Core and Full assignments. TS 103 190-2 §§6.2.3.4, 6.2.5 and 6.2.8."""
from ac4_ajoc_cli import frame, transform_length
from ac4_mp4 import bits, variable_bits
from fixtures.ac4_wet import matrix as wet_matrix


def pulse(track, n, *, seq=0, silence=False):
    # Part 1, book 1. Bin zero is the LFE. Repeat seven spectral
    # lines with distinct scales to identify each full-band signal.
    width = 3 if n <= 512 else 5
    if silence == "all" or (silence and track == 1):
        return [(0, 4), (int(track != 0), width), (100, 8), (0, 1)]
    shift = (track-1)//7 if track else 0
    k = track - 7*shift
    scale = (120, 112, 108, 116, 104, 100, 92, 88)[k] - 4*(shift+seq)
    words = [(1, 1)] * (2 if track else 1)
    words[k//4] = ((15, 14, 10, 12, 8, 14, 10, 12)[k], 5)
    return [(1, 4), (len(words)-1, width)] + words + [(scale, 8), (0, 1)]


def signals(m, lfe, seq, n, triple, silence, spx):
    def tone(track):
        return pulse(track, n, seq=seq, silence=silence)

    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    info = [transform, (2, 6)]
    active = 0 if silence == "all" else (1 << (m-1))-1
    fields = ([(1, 1), (active, m)] if silence else [(0, 1)]) + [(int(spx), 1)]
    if lfe:
        fields += [(1, 3 if n >= 1536 else 2)] + tone(0)
    for i in range(1, m, 2):
        if i+2 == m:
            fields += [(int(triple), 1)]
            if triple:
                return fields + info + [(9, 4), (0, 4)] + tone(i) + tone(i+1) + tone(i+2)
        # Pairs alternate separate and joint sf_info, with implicit ASF.
        fields += [(1, 1)] + info + [(0, 2)] if seq % 2 else [(0, 1)] + info*2
        fields += tone(i) + tone(i+1)
    if m % 2:
        fields += [(0, 1)] + info + tone(m)
    return fields


def timing(offset, *points):
    fields = [(1, 1), (3, 2), (offset, 5), (len(points), 3)]
    for factor, ramp in points:
        fields += [(factor, 6), (ramp, 2)]
    return fields


def position(x, y=34):
    return [(1, 2), (x, 6), (y, 6), (19, 5), (3, 2), (0, 1)]


def common_trim(*, surround=None, height=None, warp=False):
    return layout_trim([(None, surround, height)]*9, warp=warp)


def layout_trim(entries, *, warp=False):
    # Part 2 §§3.4, 6.2.8.9. Configurations send presence in array
    # index order (listener, top/bottom, height, surround, centre).
    table = [(1, 1), (warp, 2), (0, 2), (2, 2)]
    for entry in entries:
        if entry == 'default':
            table.append((1, 1))
        elif entry == 'off':
            table.append((1, 2))
        else:
            # Values follow the reverse order. The last two, when
            # supplied, are signed sixteenths (top/bottom, listener).
            values = (*entry, None, None) if len(entry) == 3 else entry
            table += [(0, 2)] + [(v is not None, 1) for v in reversed(values)]
            table += [(code, 4) for code in values[:3] if code is not None]
            for v in values[3:]:
                if v is not None:
                    table += [(v > 0, 1), (abs(v) - 1, 4)]
    data = bits(table + [(0, 2)])  # No bed mix or headphone settings.
    return [(0b1011, 4)] + variable_bits(len(data)-2) + [(v, 8) for v in data]


def metadata(count, lfe, seq, downmix, *, fixed=0, derive=True):
    # Only AU 1 derives timing. Each side keeps its own position history.
    if downmix:
        fields = timing(7, (seq, 1))
    else:
        fields = [(1, 2)] if derive and seq == 1 else timing(21, (seq+1, 2))
    if lfe:
        fields += [(2, 3)]
    # §6.2.8.3. Static objects carry only basic information. Mute
    # the first assigned signal, then reuse its gain across updates.
    if fixed:
        fields += [(2, 3)]*fixed if seq else [(4, 6)] + [(2, 3)]*(fixed-1)
    if seq:
        return fields + [(6, 4)]*(count-fixed)
    for i in range(fixed, count):
        fields += position(i+2, 12) if downmix else position(62-i)
    return fields


def matrix(m, wet, *, hold=False, delta=False):
    # m diagonal rows at +1025/1024, then a difference or wet-only row.
    u = m + 1
    fields = ([(1, 3), (1, 1)] if wet else [(0, 3)]) + [((1 << u)-1, u)]
    if hold:
        return fields + [(0, 2), (1, 1)]
    fields += [(1, 2), (0, 11)]
    if delta:
        # Dense +0 DT words on every dry and wet column.
        return fields + [(30, 5)]*u + [(0, 1)] + [(2, 2)]*(u*(m+wet))
    words = [(1, 1)]
    positive, negative, decor = (15, 4), (0x159, 9), (0xd4, 8)
    for i in range(m):
        fields += [(31, 5), (1 << (m-i-1), m)]
        words += [positive]
        if wet:
            fields += [(int(i == 0), 1)]
            if i == 0:
                words += [decor]  # +820/1024
    if wet:
        return fields + [(31, 5), (0, m), (1, 1)] + words + [decor]
    fields += [(31, 5), ((1 << (m-1)) | 1, m)]
    return fields + words + ([positive] if m > 1 else []) + [negative]


def packet(m, lfe, seq, *, index=13, triple=False, wet=False, silence=False, spx=False,
           dmx=None, umx=None, control=None, extension=b'', counter=None, upmix=None, **options):
    u = m + 1 if upmix is None else upmix
    options.setdefault('compat', 1 if m <= 6 else 2 if m <= 8 else 3 if m <= 10 else 7)
    fields = signals(m, lfe, seq, transform_length(index), triple, silence, spx)
    fields += dmx if dmx is not None else metadata(m, lfe, seq, True)
    fields += [(bool(extension), 1)]
    if extension:
        fields += variable_bits(len(extension)-1, 3) + [(byte, 8) for byte in extension]
    fields += control if control is not None else matrix(m, wet, hold=seq != 0)
    # One main dialogue object, m variable-length coefficients then reuse.
    if seq == 0:
        fields += [(1, 1), (0, 1), (0, 2), (1 << (u-1), u)]
        fields += [((0, 1), (15, 4), (17, 5))[i % 3] for i in range(m)]
    else:
        fields += [(1, 2)]
    fields += umx if umx is not None else metadata(u, lfe, seq, False)
    # An independent payload can also occur at a nonzero sequence counter.
    return frame(3+lfe, seq if counter is None else counter, index=index, independent=seq == 0,
                 objects=u, adaptive=True, dmx_count=m,
                 presentation=bits([(0, 1), (100, 7), (0, 1), (1, 5), (0, 4)]), audio=bits(fields), **options)


def bed_code(code):
    # §6.2.1.10, table 63. A-JOC carries LFE separately.
    return [(0, 2), (1, 1), (code, 3)]


def isf_config(code):
    return [(0, 1), (1, 1), (code, 3)]  # Table 61.


def bed_mask(flags, *, standard=True):
    # Tables 64–65. Bit zero selects L or L/R respectively.
    return [(0, 3), (1, 1), (int(not standard), 1), (flags, 10 if standard else 17)]


def bed_list(m, *channels):
    # Table 66. The count depends on the full-band width, not the LFE.
    count = [(len(channels)-1, (m-1).bit_length())] if m > 1 else []
    return [(0, 4)] + count + [(ch, 4) for ch in channels]


def assigned_packet(m, lfe, seq, assignment, fixed, *, dmx=None, **options):
    if dmx is None:
        dmx = metadata(m, lfe, seq, True, fixed=fixed)
    return packet(m, lfe, seq, dmx_assignment=assignment, dmx=dmx, **options)


def assigned_full(m, lfe, seq, assignment, fixed=0, *, mode='adaptive', umx=None, index=13, counter=None, **options):
    """Declare m full-band matrix rows plus optional LFE, independently of the downmix."""
    if umx is None:
        umx = metadata(m, lfe, seq, False, fixed=fixed, derive=mode == 'adaptive')
    if mode == 'adaptive':
        # The final row carries the difference or the wet return.
        return packet(m-1, lfe, seq, assignment=assignment, umx=umx, index=index, counter=counter, **options)
    # Static 5.X downmix. Wet uses three decorrelators and at least three rows.
    assert mode in ('objects', 'wet')
    options.setdefault('compat', 3 if m > 15 else 1)
    control = wet_matrix(int(seq != 0), m) if mode == 'wet' else None
    return frame(3+lfe, seq if counter is None else counter, objects=m, index=index, independent=seq == 0,
                 matrix=control, update_fields=umx, assignment=assignment, **options)


def program(m, lfe, **options):
    return [packet(m, lfe, seq, **options) for seq in range(3)]


def routed_packet(inputs, lfe, seq, columns, *, fixed=0, **options):
    """One coarse dry target per row, held across dependent frames."""
    rows = len(columns)
    fields = [(0, 3), ((1 << rows)-1, rows)]
    if seq:
        fields += [(0, 2), (1, 1)]
    else:
        fields += [(1, 2), (0, 11)]  # Slot zero, one slot long.
        for column in columns:
            fields += [(31, 5), (1 << (inputs-1-column), inputs)]
        fields += [(1, 1)] + [(15, 4)]*rows  # F0 = 30, gain = 1025/1024.
    return packet(inputs, lfe, seq, upmix=rows, control=fields,
                  umx=metadata(rows, lfe, seq, False, fixed=fixed), **options)


def switching_wet_program(index, adaptive, *, explicit=False):
    # One mixed and one wet-only output share d0 and d2. The dense
    # version keeps all three filters enabled and codes every zero.
    inputs = 1 if adaptive else 5
    units = []
    for seq, (mask, start, length) in enumerate(((4, 0, 1), (1, 0, 8), (0, 2, 2), (1, 1, 1), (4, 0, 12))):
        fields = [(3, 3), (7 if explicit else mask, 3), (3, 2), (1, 2), (start, 5), (length-1, 6)]
        words = [(1, 1)]
        for mixed in (True, False):
            fields += [(30 if explicit else 31, 5)]  # One coarse band.
            if explicit:
                words += [(15, 4) if mixed else (0, 1)] + [(0, 1)]*(inputs-1)
                words += [(0xd4, 8) if mask & bit else (0, 1) for bit in (4, 2, 1)]
            else:
                fields += [(int(mixed) << (inputs-1), inputs)]
                if mixed:
                    words += [(15, 4)]  # Dry +5.
                if mask:
                    fields += [(1, 1)]
                    words += [(0xd4, 8)]  # Wet +4.
        if adaptive:
            units.append(packet(1, True, seq, index=index, control=fields + words))
        else:
            units.append(frame(4, seq, index=index, objects=2, independent=seq % 2 == 0, matrix=fields + words))
    return units


def quantizer_program(index, adaptive, *, absolute=False):
    # One mixed row and one strictly wet row. On both matrices add
    # +1, -1, hold, +1 to the previous *indices*. The alternative stream
    # sends each resulting vector directly via F0 and DF.
    inputs = 1 if adaptive else 5
    units = []
    for seq, (start, length) in enumerate(((0, 1), (1, 64), (2, 1), (0, 0), (0, 12))):
        fine = seq in (1, 4)
        bands = 3 if seq < 2 else 1
        # One enabled decorrelator, both object rows present.
        fields = [(1, 3), (1, 1), (3, 2), (int(length != 0), 2)]
        direct = not seq or absolute
        words = [(int(direct), 1)]
        if length:
            fields += [(start, 5), (length-1, 6)]
            for mixed in (True, False):
                fields += [(6 if bands == 3 else 7, 3), (int(not fine), 1), (1, 1),
                           (int(mixed) << (inputs-1), inputs), (1, 1)]
                if direct:
                    # Part 2 tables A.1–4, A.7–10. Coarse starts at dry
                    # 30 and wet 14, fine at 31 and 15. DF steps by one.
                    if mixed:
                        words += [(0b1000101000111, 13) if fine else (15, 4)]
                        words += [(4, 3) if fine else (3, 2)] * (bands-1)
                    words += [(0b1000001, 7) if fine else (0xd4, 8)]
                    words += [(8, 4) if fine else (5, 3)] * (bands-1)
                else:
                    if mixed:
                        words += [(1, 1)] + [(4, 3)] * bands
                    words += [(1, 1)] + [(5 if fine else 4, 3)] * bands
        if adaptive:
            units.append(packet(1, True, seq, index=index, control=fields + words))
        else:
            units.append(frame(4, seq, index=index, objects=2, independent=not seq, matrix=fields + words))
    return units


def variable_wet_program(index, adaptive, *, absolute=False):
    # Two objects, one with direct sound and one with just the wet return.
    # The second AU adds d2 and starts a 64-slot ramp on d0. The next
    # two AUs drop first d2, then d0, without sending any new points.
    inputs = 1 if adaptive else 5
    units = []
    controls = (('1', 0, 1), ('101', 1, 64), ('1', 0, 0), ('', 0, 0), ('101', 0, 12))
    for seq, (mask, start, length) in enumerate(controls):
        fields = [(len(mask), 3)] + [(int(bit), 1) for bit in mask]
        fields += [(3, 2), (int(length != 0), 2)]
        if not length:
            fields += [(1, 1)]
        else:
            delta = seq == 1 and not absolute
            fields += [(start, 5), (length-1, 6)]
            words = [(int(not delta), 1)]
            for mixed in (True, False):
                fields += [(31, 5), (int(mixed) << (inputs-1), inputs)] + [(1, 1)]*mask.count('1')
                if mixed:
                    words += [(2, 2)] if delta else [(15, 4)]  # Dry index 30.
                if delta:
                    # Retained d0 uses DT -1. The new d2 starts at F0 14.
                    words += [(1, 1), (4, 3), (0, 1), (0xd4, 8)]
                else:
                    words += [(0x34, 6) if seq == 1 else (0xd4, 8)]
                    if len(mask) == 3:
                        words += [(0xd4, 8)]
            fields += words
        if adaptive:
            units.append(packet(1, True, seq, index=index, control=fields))
        else:
            units.append(frame(4, seq, index=index, objects=2, independent=not seq, matrix=fields))
    return units


def combine(seq, units, **options):
    return b''.join(group_fragments(seq, units, **options))


def group_fragments(seq, units, *, index=13, fraction=1, slots=None, compat=7, assignments=None, common_bits=None,
                    identifier=None, embedded=False):
    """Place existing self-authored elements in one group (§6.2.1.6), then fragment per lane."""
    from ac4_direct_substreams import index_bits, packet as sync_frame
    from fixtures.ac4_hfr import RATES, _source
    from fixtures.ac4_presentations import _identifier

    codec = index if fraction == 1 else RATES[index, fraction]
    lengths = assignments or [(1, 1)] * len(units)
    sizes = common_bits or [3] * len(units)
    sources = [_source(u, codec, dmx, umx, common_bits=width)
               for u, (dmx, umx), width in zip(units, lengths, sizes)]
    sync, _, pres, oamd, _, _, parts = sources[0]
    header = parts[:-1]  # Presentation, optional shared group OAMD.
    if slots is None:
        slots = list(range(len(header), len(header) + len(units)))
    payloads = header + [b''] * len(units)
    for source, slot in zip(sources, slots):
        payloads[slot] = source[-1][-1]

    result = []
    for phase in range(fraction):
        first = phase == 0
        group = [(0b100, 3)] + index_bits(len(sources)-2) + [(0, 1), (len(header) == 2, 1)]
        if len(header) == 2:
            group += [(first*oamd, 1), (1, 2)]
        for source, slot in zip(sources, slots):
            group += [source[4], (first*source[5], 1)] + index_bits(slot)
        group += [(0, 1)]
        # The first fragment carries all presentation metadata. Other
        # streams have independent cuts and may contain empty pieces.
        slices = [payloads[0] if first else b'']
        slices += [p[phase*len(p)//fraction:(phase+1)*len(p)//fraction] for p in payloads[1:]]
        if embedded:
            from fixtures.ac4_embedded import _frame, _presentation
            program = _presentation(index, fraction, group, 0, first*pres, compat, identifier=identifier)
            result.append(_frame(seq, index, first*sync, [program], slices))
        else:
            toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (index, 4), (first*sync, 1), (1, 1), (0, 2)]
            toc += [(1, 1), (2, 2), (compat, 3)] + _identifier(identifier)
            if index <= 4 or 7 <= index <= 9:
                toc += [(0, 1)]
            if 5 <= index <= 12:
                toc += [(fraction > 1, 1)]
                if fraction > 1 and index >= 10:
                    toc += [(fraction == 4, 1)]
            toc += [(0, 10), (0, 1), (0, 3), (0, 3), (first*pres, 1), (0, 2)]
            result.append(sync_frame(toc + group, slices))
        seq = seq % 1020 + 1
    return result
