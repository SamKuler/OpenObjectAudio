# SPDX-License-Identifier: Apache-2.0
"""Self-authored AC-4 level-7 groups. TS 103 190-2 tables 55, 60 and 61."""
from ac4_ajoc_cli import frame
from fixtures import ac4_adaptive, ac4_direct


def isf_slots():
    return [(ring, i+1) for ring, n in enumerate((15, 9, 5, 1)) for i in range(n)]


def direct(seq, *, index=13, fraction=1, compat=7, extra=False):
    # Six direct five-channel elements. The physical order changes, the
    # coded order remains M1..M15, U1..U9, L1..L5, Z1.
    roles = (ac4_direct.isf_config(5),) + (ac4_direct.ISF_CONTINUE,) * 5
    counts = (5,) * 6
    if extra:
        roles += (ac4_direct.DYNAMIC,)
        counts += (1,)
    slots = range(2, len(roles)+2)
    if seq % 4 < 2:
        slots = tuple(reversed(slots))
    return ac4_direct.assigned(seq, counts, roles, index=index, fraction=fraction, compat=compat,
                               independent=seq % 2 == 0, slots=slots)


def full(seq, *, mode='objects', index=13, compat=7, extra=False, zenith_only=False):
    # Five downmix signals. Each upmix row selects input i % 5 with a
    # different coarse gain for each set of five. Optionally drive one
    # decorrelator from row 0 and use its wet return alone for Z1.
    n = 30 + extra
    wet = mode == 'wet'
    low = mode != 'objects'
    control = [(int(wet), 3)] + [(1, 1)] * wet + [((1 << n)-1, n)]
    if seq:
        control += [(0, 2), (1, 1)]  # Hold all previous matrix targets.
    else:
        control += [(1, 2), (0, 11)]
        words = [(1, 1)]
        # Part 2 Annex A, coarse dry F0 indices 26 through 32.
        levels = ((4, 3), (14, 4), (20, 5), (22, 5), (15, 4), (87, 7), (344, 9))
        for i in range(n):
            dry = not (wet and i == 29)
            control += [(31, 5), (16 >> (i % 5) if dry else 0, 5)]
            if dry:
                words += [levels[i // 5]]
            if wet:
                active = i in (0, 29)
                control += [(int(active), 1)]
                if active:
                    words += [(0xd4, 8)]
        control += words
    updates = ac4_adaptive.timing(0)
    if not seq:
        updates = ac4_adaptive.timing(7, (0, 1)) + [(2, 3)] * low
        updates += [(2, 2 if zenith_only else 3)] * 29 + [(2, 3)]
        if extra:
            updates += ac4_adaptive.position(12)
    opts = dict(assignment=ac4_adaptive.isf_config(5), compat=compat, index=index)
    if mode == 'adaptive':
        return ac4_adaptive.packet(5, low, seq, upmix=n, control=control, umx=updates, **opts)
    return frame(3+low, seq, objects=n, matrix=control, update_fields=updates, independent=not seq, **opts)
