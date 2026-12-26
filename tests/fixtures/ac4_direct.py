# SPDX-License-Identifier: Apache-2.0
"""Original direct signals and split assignments. TS 103 190-2 §§6.2.1.11, 6.2.3.2, 6.2.8.4."""
from ac4_mp4 import bits
from ac4_rate_cli import LENGTHS
from fixtures.ac4_hfr import RATES


DYNAMIC = [(0b10, 2)]
DYNAMIC_LFE = [(0b11, 2)]
BED_CONTINUE = [(0b010, 3)]
ISF_CONTINUE = [(0b0010, 4)]


def bed_code(code):
    return [(0b0111, 4), (code, 3)]  # Table 62, including LFE where declared.


def bed_mask(mask, *, standard=True):
    return [(0b0110, 4), (int(not standard), 1), (mask, 10 if standard else 17)]


def isf_config(code):
    return [(0b0011, 4), (code, 3)]


def audio(first, count, index, lfe, *, lfe2=False):
    # The same spectral lines as adaptive A-JOC, but direct coding
    # selects one Part 1 element per substream. No matrix or Qin rotation.
    from fixtures.ac4_adaptive import pulse

    n = 2048 if index == 13 else LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    info = [transform, (2, 6)]
    fields = []
    if lfe:
        # One band, one book 1 quad. X[0] = 32 for LFE, X[2] = -16 for LFE2.
        fields = [(1, 3 if n >= 1536 else 2)]
        fields += ([(1, 4), (0, 3 if n <= 512 else 5), (0b01010, 5), (116, 8), (0, 1)]
                   if lfe2 else pulse(0, n))
    if not count:
        return bits(fields)
    # 1, 2 and 3 use mono_data / stereo_data with frontend bits.
    # 5.0 config 0 sends L/R and Ls/Rs as two_channel_data, then C.
    if count == 5:
        fields += [(0, 6)]
        for i in (first, first+3):
            fields += [(0, 1)] + info*2 + pulse(i, n) + pulse(i+1, n)
        fields += [(0, 1)] + info + pulse(first+2, n)
    else:
        fields += [(0, 1 if count == 1 else 2)]
        if count >= 2:
            fields += [(0, 1)] + ([(0, 1)] + info)*2 + pulse(first, n) + pulse(first+1, n)
        if count != 2:
            fields += [(0, 1)] + info + pulse(first+count-1, n)
    return bits(fields)


def updates(counts, assignments, independent, *, offset=7, distribute=False, bed_lfe_lane=None):
    from fixtures.ac4_adaptive import position, timing

    fields = [(1, 1), (1, 1), (int(distribute), 1), (0, 1)] + timing(offset, (0, 1))
    # -6 dB on the first static signal and the dedicated dynamic LFE.
    quiet = [(0, 4), (20, 6), (0, 1)] if independent else [(2, 3)]
    fixed = dynamic = 0
    low = bed_lfe_lane if isinstance(bed_lfe_lane, tuple) else (bed_lfe_lane,)
    for lane, (count, assignment) in enumerate(zip(counts, assignments)):
        if assignment == DYNAMIC_LFE:
            fields += quiet
        for _ in range(count + (lane in low)):
            if assignment in (DYNAMIC, DYNAMIC_LFE):
                fields += position(45-dynamic, 31) if independent else [(6, 4)]
                dynamic += 1
            else:
                # Tables 62, 64 and 65 keep a static LFE in speaker order.
                # Give each bed signal its own gain (-1, -2, ... dB) to
                # distinguish OAMD order from the leading mono_data(1).
                if bed_lfe_lane is not None and independent:
                    fields += [(0, 4), (15+fixed, 6), (0, 1)]
                else:
                    fields += [(2, 3)] if fixed else quiet
                fixed += 1
    return bits(fields)


def assigned(seq, counts, assignments, *, slots=None, index=13, fraction=1, independent=None, oamd=None,
             oamd_independent=None, compat=None, bed_lfe_lane=None, **options):
    """One audio frame. For HFR, return the tuple of transmission packets.

    counts specifies the full-band elements (Table 60). bed_lfe_lane
    selects a leading mono_data(1) for a static assignment (§6.2.3.2).
    slots permutes physical payloads only.
    """
    from ac4_direct_substreams_mp4 import transmissions

    if independent is None:
        independent = seq == 0
    if oamd_independent is None:
        oamd_independent = independent
    if oamd is None:
        oamd = updates(counts, assignments, oamd_independent, bed_lfe_lane=bed_lfe_lane)
    if compat is None:
        m = sum(counts)
        compat = 1 if m <= 6 else 2 if m <= 8 else 3 if m <= 10 else 7
    index_audio = index if fraction == 1 else RATES[index, fraction]
    lanes = []
    first = 1
    for lane, (count, assignment) in enumerate(zip(counts, assignments)):
        lfe = assignment == DYNAMIC_LFE or lane == bed_lfe_lane
        lanes.append((audio(first, count, index_audio, lfe), count, independent))
        first += count
    parts = transmissions(seq*fraction, lanes, index, fraction, independent=independent, oamd=oamd,
                          oamd_independent=oamd_independent, slots=slots, compat=compat,
                          assignments=assignments, **options)
    return parts[0] if fraction == 1 else parts


def dual_bed(seq, *, index=13, fraction=1, standard=True, slots=None, distribute=False,
             only_lfe=None, oamd=None, independent=None, extra=()):
    """L R C LFE | Ls Rs LFE2, optionally followed by full-band dynamic lanes.
    Select only_lfe=0 or 1 for the corresponding single-LFE dynamic reference.
    """
    from ac4_direct_substreams_mp4 import transmissions

    counts = (3, 2, *extra)
    low = (0, 1) if only_lfe is None else (only_lfe,)
    if independent is None:
        independent = seq == 0
    if only_lfe is None:
        mask = bed_mask(0x20f if standard else 0x1003f, standard=standard)
        roles = (mask, BED_CONTINUE) + (DYNAMIC,) * len(extra)
    else:
        roles = tuple(DYNAMIC_LFE if i in low else DYNAMIC for i in range(len(counts)))
    if oamd is None:
        oamd = updates(counts, roles, independent, distribute=distribute,
                       bed_lfe_lane=low if only_lfe is None else None)
    clock = index if fraction == 1 else RATES[index, fraction]
    lanes = []
    first = 1
    for i, count in enumerate(counts):
        payload = audio(first, count, clock, i in low, lfe2=i == 1)
        lanes.append((payload, count, independent))
        first += count
    parts = transmissions(seq*fraction, lanes, index, fraction, independent=independent, oamd=oamd,
                          oamd_independent=independent, slots=slots, compat=7 if extra else 1, assignments=roles)
    return parts[0] if fraction == 1 else parts


def shared_metadata(*, conflict=False, inactive=False):
    """Two independent audio groups referring to the same three OAMD updates."""
    from struct import pack
    from ac4_direct_lfe import audio as lane_audio
    from ac4_direct_substreams import group_bits
    from fixtures.ac4_adaptive import timing
    from fixtures.ac4_presentations import _identifier, _packet

    # Two presentations at 48 kHz, with presentation slots 0 and 1.
    toc = [(2, 2), (0, 10), (0, 1), (1, 1), (13, 4), (1, 1), (1, 2), (0, 5)]
    for i, identifier in enumerate((0, 7)):
        toc += [(1, 1), (2, 2), (1, 3)] + _identifier(identifier)
        toc += [(0, 10), (0, 1), (i, 3), (0, 3), (1, 1), (i, 2)]
    first = (bed_mask(6), DYNAMIC)  # C LFE | point
    if conflict:
        second = (DYNAMIC_LFE, bed_mask(2))  # LFE point | C
    else:
        second = (bed_mask(4), bed_mask(2), DYNAMIC)  # LFE | C | point
    pres = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4)])
    md = (bits([(12, 4)] + timing(7, (0, 1)) + [(2, 2)] * 3) if inactive else
          updates((1, 1), first, True, bed_lfe_lane=0))
    payloads = [pres, pres, md]
    for assignments in (first, second):
        lanes = []
        for index, role in enumerate(assignments):
            count = int(role != bed_mask(4))
            word = 'b' if role in (DYNAMIC, DYNAMIC_LFE) else 'a'
            data = lane_audio(count, None if inactive else 'z', None if inactive else word, explicit=index == 0)
            lanes.append((data, count, True))
        slots = range(len(payloads), len(payloads) + len(lanes))
        toc += group_bits(lanes, slots, 2, True, 1, assignments=assignments)
        for data, _, _ in lanes:
            payloads.append(pack('>H', 2 * len(data)) + data + bits([(0, 4), (1, 7), (0, 3)]))
    return _packet(toc, payloads)


def shared_pair():
    """Two half-rate presentations swap TOC order and retain separate OAMD."""
    from fixtures.ac4_hfr import _source
    from fixtures.ac4_presentations import multiplex

    def slices(seq, assignment, offset):
        md = updates((2,), (assignment,), seq == 0, offset=offset+seq)
        unit = assigned(seq, (2,), (assignment,), index=3, oamd=md)
        width = sum(n for _, n in assignment)
        sync, compat, pres, oamd, descriptor, audio_sync, payloads = _source(unit, 3, direct_assignment_bits=width)
        presentation, group, audio = payloads
        yield sync, compat, pres, oamd, descriptor, audio_sync, (presentation, group[:1], audio[:1])
        yield 0, compat, 0, 0, descriptor, 0, (b'', group[1:], audio[1:])

    for seq in (0, 1):
        programs = zip(slices(seq, bed_code(0), 5), slices(seq, DYNAMIC, 13))
        for phase, sources in enumerate(programs):
            yield multiplex(2*seq+phase, 8, sources, ids=(1, 2), order=(seq, 1-seq), fractions=(2, 2),
                            physical=(0, 3, 1, 4, 2), shared_audio=True)
