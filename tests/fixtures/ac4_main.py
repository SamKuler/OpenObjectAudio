# SPDX-License-Identifier: Apache-2.0
"""Main object programmes from self-authored SIMPLE elements, Part 2 Tables 53–55 and 70."""
from dataclasses import dataclass
from struct import pack

from ac4_direct_substreams import CODES, index_bits, packet
from ac4_direct_substreams_mp4 import METADATA, default_cuts
from ac4_mp4 import bits, dsi_v1
from fixtures.ac4_associated import _program
from fixtures.ac4_direct import BED_CONTINUE, DYNAMIC_LFE, audio, updates
from fixtures.ac4_grouped_channels import audio_metadata, channel_descriptor
from fixtures.ac4_hfr import _source


@dataclass
class Group:
    lanes: list
    oamd: bytes | None = None
    independent: bool = False
    channels: bool = False


def elements(*units, index=13, **options):
    """Reuse the audio, OAMD and per-substream descriptors from single-element frames."""
    sources = [_source(u, index, **options) for u in units]
    first = sources[0]
    return Group([([s[4]], s[5], s[-1][-1]) for s in sources],
                 first[-1][1] if len(first[-1]) == 3 else None, first[3])


def channels(seq, mode, *, index=13, config=0, metadata=None):
    """A single SIMPLE speaker element and its own substream metadata."""
    from ac4_direct_qmf import audio as mono_or_pair
    from ac4_surround_cli import coded_audio
    data = mono_or_pair(mode+1, seq, index) if mode < 2 else coded_audio(mode, config, index)
    tail = audio_metadata(mode) if metadata is None else metadata
    lane = (channel_descriptor(mode, 48000, False), not seq, pack('>H', 2 * len(data)) + data + tail)
    return Group([lane], channels=True)


def direct(seq, counts, roles, *, index=13, bed_lfe_lane=None, offset=7, distribute=False, oamd=None):
    if oamd is None:
        oamd = updates(counts, roles, not seq, offset=offset, distribute=distribute, bed_lfe_lane=bed_lfe_lane)
    low = bed_lfe_lane if isinstance(bed_lfe_lane, tuple) else (bed_lfe_lane,)
    lanes = []
    first = 1
    for i, (count, role) in enumerate(zip(counts, roles)):
        data = audio(first, count, index, i in low or role == DYNAMIC_LFE, lfe2=role == BED_CONTINUE)
        descriptor = [(0, 1), (CODES[count], 3)] + role + [(0, 2)]
        lanes.append((descriptor, not seq, pack('>H', 2 * len(data)) + data + METADATA))
        first += count
    return Group(lanes, oamd, not seq)


def presentation(gains=None, *, static_core=False, associated=False, corrections=False):
    fields = [(0, 1), (96, 7), (0, 1), (1, 5), (0, 2)]
    if gains is None:
        fields += [(0, 1)]
    elif gains == 'keep':
        fields += [(3, 2)]
    else:
        fields += [(2, 2)] + [(gain, 6) for gain in gains]
    fields += [(associated, 1)]
    if associated:
        fields += [(0, 4)]
    if static_core:
        fields += [(0, 1)]
    # b_obj_loud_corr and, when enabled, the layout-specific corrections.
    fields += [(corrections, 1)]
    if corrections:
        fields += [(0, 1), (1, 1), (31, 5), (0, 2)]
    if static_core:
        fields += [(0, 2)]
    if corrections:
        fields += [(0, 1)]
    return bits(fields)


def fragments(seq, groups, *, config=0, compat=7, refs=None, index=13, fraction=1,
              classifiers=None, gains=None, pres=None, reverse=False, shared_oamd=False, other_refs=None):
    """One coded frame. Each group has independently cut OAMD and audio payloads."""
    refs = tuple(range(len(groups))) if refs is None else refs
    if classifiers is None:
        classifiers = (None,) * len(groups)
    payloads = [presentation(gains) if pres is None else pres]
    kinds = ['presentation']
    slots = []
    for group in groups:
        md = None
        if group.oamd is not None:
            if shared_oamd and slots:
                md = slots[0][0]
            else:
                md = len(payloads)
                payloads.append(group.oamd)
                kinds.append('oamd')
        slots.append((md, len(payloads)))
        payloads.extend(lane[-1] for lane in group.lanes)
        kinds.extend(range(len(group.lanes)))
    order = [0, *reversed(range(1, len(payloads)))] if reverse else list(range(len(payloads)))
    parts = []
    for slot in order:
        data = payloads[slot]
        cuts = (0, *default_cuts(data, fraction, kinds[slot]), len(data))
        parts.append([data[a:b] for a, b in zip(cuts, cuts[1:])])

    independent = all((g.oamd is None or g.independent) and all(lane[1] for lane in g.lanes) for g in groups)
    frames = []
    for phase in range(fraction):
        first = not phase
        sync = first and independent
        toc = [(2, 2), (seq*fraction+phase, 10), (0, 1), (1, 1), (index, 4), (sync, 1)]
        programs = [(7, refs)]
        if other_refs is not None:
            programs.append((8, other_refs))
        toc += [(1, 1), (0, 2)] if len(programs) == 1 else [(1, 2), (0, 5)]
        for identifier, selected in programs:
            toc += _program(compat, selected, config=config, index=index, identifier=identifier,
                            independent=sync, slot=0, fraction=fraction)
        for g, (md, start), classifier in zip(groups, slots, classifiers):
            toc += [(2, 2), (len(g.lanes) == 1, 1)]
            if len(g.lanes) != 1:
                toc += index_bits(len(g.lanes)-2)
            toc += [(1, 1)] if g.channels else [(0, 1), (md is not None, 1)]
            if md is not None:
                toc += [(first and g.independent, 1)] + index_bits(order.index(md))
            for i, (descriptor, independent, _) in enumerate(g.lanes):
                toc += descriptor + [(first and independent, 1)] + index_bits(order.index(start+i))
            toc += [(0, 1)] if classifier is None else [(1, 1), (classifier, 3), (0, 1)]
        frames.append(packet(toc, [slices[phase] for slices in parts]))
    return frames


def unit(seq, groups, **options):
    return b''.join(fragments(seq, groups, **options))


def regrouped(index, fraction, widths=(1, 1, 2)):
    """Two programmes with opposite group orders. Move a point and the LFE across a stereo pair."""
    from fixtures.ac4_direct import DYNAMIC
    from fixtures.ac4_hfr import RATES

    audio = RATES.get((index, fraction), index)
    packets = []
    for i, (seq, left) in enumerate(zip((0, 1, 0), widths, strict=True)):
        def points(count, offset):
            role = DYNAMIC_LFE if count == 1 else DYNAMIC
            return direct(seq, (count,), (role,), index=audio, offset=offset)

        groups = (points(left, 7), channels(seq, 1, index=audio), points(3-left, 23))
        packets.extend(fragments(seq, groups, index=index, fraction=fraction, reverse=True,
                                 config=5, classifiers=(1, 4, 1), other_refs=(2, 1, 0),
                                 gains=(12, 24, 0) if not i else 'keep'))
    return packets


def dsi(index, fraction, groups, *, classifiers=None, compat=7, stereo=False, core=None,
        multi_pid=False, differs=True, version=2):
    """E.10–11. Each group is a channel mask or (adaptive inputs, A-JOC rows, composition) tuples."""
    config = 31 if len(groups) == 1 else 5 if classifiers else 0
    fields = [(config, 5), (compat, 3), (1, 1), (7, 5), (0, 2), (fraction // 2, 2), (0, 15), (stereo, 1)]
    if stereo:
        fields += [(1, 5), (1, 24)]
    fields += [(differs, 1)]
    if differs:
        fields += [(0, 1)] if core is None else [(1, 1), (core-3, 2)]
    fields += [(0, 1)]
    if config != 31:
        fields += [(multi_pid, 1)]
    if config == 5:
        fields += [(len(groups)-2, 3)]
    for i, entries in enumerate(groups):
        if isinstance(entries, int):
            fields += [(5, 3), (1, 8), (0, 3), (entries, 24)]
            entries = ()
        else:
            fields += [(4, 3), (len(entries), 8)]
        for inputs, rows, flags in entries:
            fields += [(0, 3), (bool(rows), 1)]
            if rows:
                fields += [(not inputs, 1)]
                if inputs:
                    fields += [(inputs-1, 4)]
                fields += [(rows-1, 6)]
            fields += [(flags, 4)]
        fields += [(1, 1), (classifiers[i], 3), (0, 1)] if classifiers else [(0, 1)]
    body = bits(fields + [(0, 4)])
    return dsi_v1(index, version=version, presentations=[bytes([1, len(body)]) + body])
