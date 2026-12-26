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


def audio(first, count, index, lfe):
    # The same spectral lines as adaptive A-JOC, but direct coding
    # selects one Part 1 element per substream. No matrix or Qin rotation.
    from fixtures.ac4_adaptive import pulse

    n = 2048 if index == 13 else LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    info = [transform, (2, 6)]
    fields = [(1, 3 if n >= 1536 else 2)] + pulse(0, n) if lfe else []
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
    for lane, (count, assignment) in enumerate(zip(counts, assignments)):
        if assignment == DYNAMIC_LFE:
            fields += quiet
        for _ in range(count + (lane == bed_lfe_lane)):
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
