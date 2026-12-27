# SPDX-License-Identifier: Apache-2.0
"""Single-group A-JOC sync frames, ETSI TS 103 190-2 §§6.2.1–6.2.3."""
from struct import pack

from ac4_ajoc_cli import core_element, dry_matrix, frame, transform_length
from ac4_mp4 import bits
from fixtures.ac4_adaptive import matrix, signals
from fixtures.ac4_wet import matrix as wet_matrix


def group(timing, *, common=False):
    # Table 7 and §6.2.8.4. All signals are A-JOC coded, so the separate
    # substream ends at byte_align, even for a nonempty schedule.
    header = [(1, 1), (0, 1), (17, 5), (0, 2)] if common else [(0, 1)]
    return bits(header + timing)


def packet(seq, umx, *, dmx=None, oamd=None, lfe=False, index=13,
           oamd_independent=True, audio_independent=None, dmx_assignment=((1, 1),),
           assignment=((1, 1),), toc_distribute=None, toc_table=None):
    """Three reconstructed signals from a static bed or two adaptive signals, plus optional LFE."""
    sync = seq == 0
    independent = sync if audio_independent is None else audio_independent
    adaptive = dmx is not None
    if adaptive:
        fields = signals(2, lfe, seq, transform_length(index), False, False, False)
        fields += dmx + [(0, 1)] + matrix(2, True, hold=not independent)
    else:
        fields = core_element(3 + lfe, 0, index)
        fields += wet_matrix(0) if lfe else dry_matrix(3)
    audio = bits(fields + [(0, 2)] + umx)  # No dialogue enhancement.
    presentation = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4 if adaptive else 7)])
    common = [(1, 1), (bool(toc_distribute), 1), (toc_table is not None, 1)]
    if toc_table is not None:
        common += [(0, 1), (toc_table, 8)]
    if oamd is None:
        return frame(3 + lfe, seq, index=index, independent=independent, adaptive=adaptive,
                     dmx_count=2, dmx_assignment=dmx_assignment, objects=3, audio=audio, presentation=presentation,
                     assignment=assignment, common=common)

    # Presentation 0, OAMD 1 and audio 2, each with its own dependency bit.
    toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (index, 4), (sync, 1), (1, 1), (0, 2)]
    toc += [(1, 1), (2, 2), (1, 3), (0, 1)]
    if index <= 4 or 7 <= index <= 9:
        toc += [(0, 1)]  # rate_factor = 1
    if 5 <= index <= 12:
        toc += [(0, 1)]  # rate_fraction = 1
    toc += [(0, 10), (0, 1), (0, 3), (0, 3), (sync, 1), (0, 2)]
    toc += [(0b10101, 5), (oamd_independent, 1), (1, 2), (1, 1), (lfe, 1), (not adaptive, 1)]
    if adaptive:
        toc += [(1, 4)] + list(dmx_assignment)
    has_common = toc_distribute is not None or toc_table is not None
    toc += [(has_common, 1)]
    if has_common:
        toc += common
    toc += [(2, 4)] + list(assignment) + [(0, 2), (independent, 1), (2, 2), (0, 1)]
    payload = pack('>H', len(audio) << 1) + audio + bits([(0, 4), (1, 7), (0, 3)])
    parts = (presentation, oamd, payload)
    raw = bits(toc + [(3, 2)] + [(len(p), 11) for p in parts]) + b''.join(parts)
    return b'\xac\x40' + pack('>H', len(raw)) + raw
