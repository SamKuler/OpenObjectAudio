# SPDX-License-Identifier: Apache-2.0
"""Part 2 channel presentations. ETSI TS 103 190-2 §§6.2.1–3, 6.2.7 and 6.2.9."""
from struct import pack

from ac4_mp4 import bits
from ac4_objects_cli import audio_data, frame as objects
from ac4_surround_cli import SPEAKERS, coded_audio
from fixtures.ac4_hfr import RATES
from fixtures.ac4_presentation_hfr import IDS, INDEX, slices
from fixtures.ac4_presentations import _identifier, _packet, _variable


def presentation_data(mode, dialnorm=96, *, drc=((0, 1),), mixes=False, extra=b''):
    # A channel presentation has no object correction flag. Table 71
    # gives no separate Core channel mode for the channel elements here.
    size = sum(n for _, n in drc)
    fields = [(bool(extra), 1)]
    if extra:
        fields += [(len(extra)-1, 4), (0, 3), (int.from_bytes(extra, 'big'), 8*len(extra))]
    fields += [(dialnorm, 7), (0, 1), (size % 32, 5), (size >= 32, 1)]
    if size >= 32:
        fields += [(size >> 5, 3), (0, 1)]
    fields += list(drc) + [(0, 1)]  # b_associated
    if mode >= 3:
        fields += [(mixes, 1)]
        if mixes:
            fields += [(4, 3), (5, 3), (1, 1), (3, 3), (2, 3)]
            if 'LFE' in SPEAKERS[mode]:
                fields += [(1, 1), (9, 5)]
            fields += [(2, 2)]
    if mode > 4:
        fields += [(mixes, 1)]  # b_corr_for_immersive_out
    if mode > 1:
        # LoRo and LtRt, then 5.X and optional 5.X.2 and 7.X corrections.
        for i in range(2 + (mode > 4) * (3 if mixes else 1)):
            fields += [(mixes, 1)]
            if mixes:
                fields += [(12+i, 5)]
    return bits(fields)


def multiband_drc(subframes):
    # Part 1 Tables 168–169. Three groups at two bands per subframe,
    # one absolute gain followed by Huffman-coded zero differences.
    count = 3*2*subframes
    size = 9 + 2*(count-1)
    fields = [(1, 1), (0, 9), (2, 2), (1, 3), (size % 64, 6), (size >= 64, 1)]
    if size >= 64:
        fields += _variable(size >> 6)
    return fields + [(0, 2), (70, 7)] + [(0b10, 2)]*(count-1)


def audio_metadata(mode, *, extended=False, dialogue=((0, 1),), emdf=()):
    # sus_ver=1. The audio substream carries DE, the presentation carries DRC.
    fields = [(extended, 1)]
    if extended:
        fields += [(1, 1), (177, 8), (0, 1)]  # Substream loudness.
        if mode == 1:
            fields += [(1, 1), (2, 3), (1, 2)]
        if mode > 1:
            if mode <= 4:
                fields += [(1, 1), (2, 3), (1, 1), (1, 4)]
            else:
                fields += [(1, 1)]
                if mode <= 6:
                    fields += [(2, 2)]
                elif mode >= 9:
                    fields += [(1, 1)]
            fields += [(1, 2), (1, 1), (0, 1)]
        fields += [(1, 1), (1, 1)]  # DC blocking.
        fields += [(1, 1), (1, 1), (2, 2), (1, 1), (123, 8)]  # Dialog and pan.
        if mode:
            fields += [(74, 8), (1, 2)]
        fields += [(1, 1)]  # Classifier. Only active front channels carry a dialog flag.
        if mode != 1:
            fields += [(3, 2)]
        if mode:
            fields += [(0, 1), (2, 2)]
        if mode >= 3:
            fields += [(3, 2)]
            if mode >= 5:
                fields += [(2, 2)]
            if 'LFE' in SPEAKERS[mode]:
                fields += [(1, 1)]
        fields += [(1, 1), (9, 4)]  # Event probability.
    else:
        fields += [(0, 3)]
    fields += [(sum(n for _, n in dialogue), 7), (0, 1)] + list(dialogue)
    return bits(fields + [(bool(emdf), 1)] + list(emdf))


def _program(index, fraction, compat, identifier, group, slot, independent, alternative=False):
    fields = [(1, 1), (2, 2), (compat, 3)] + _identifier(identifier)
    if index <= 4 or 7 <= index <= 9:
        fields += [(0, 1)]
    if 5 <= index <= 12:
        fields += [(fraction > 1, 1)]
        if index >= 10 and fraction > 1:
            fields += [(fraction == 4, 1)]
    return fields + [(0, 11), (group, 3), (0, 2), (alternative, 1), (independent, 1), (slot, 2)]


def channel_descriptor(mode, rate, multiplier):
    # Tables 55–56. In bitstream version 2, sus_ver is implicitly 1.
    fields = []
    if mode < 2:
        fields += [(0, 1) if mode == 0 else (2, 2)]
    elif mode < 5:
        fields += [(10+mode, 4)]
    else:
        fields += [(0b1111000+mode-5, 7)]
    if rate == 48000:
        fields += [(1, 1), (0, 1)] if multiplier else [(0, 1)]
    fields += [(0, 1)]  # b_bitrate_info
    if mode >= 7:
        fields += [(0, 1)]  # add_ch_base
    return fields


def _group(mode, independent, rate, multiplier, slot=1):
    return [(0b1011, 4)] + channel_descriptor(mode, rate, multiplier) + [(independent, 1), (slot, 2), (0, 1)]


def frame(mode, seq=0, *, index=13, rate=48000, independent=True, pres_independent=None, dialnorm=96,
          compat=None, config=0, audio=None, metadata=None, presentation=None, identifier=None,
          alternative=False, multiplier=False, fraction=1, neighbor=None, global_sync=None, swap=False):
    """One transmission frame. The first slice carries all presentation bytes."""
    if pres_independent is None:
        pres_independent = independent
    if compat is None:
        compat = 0 if mode < 2 else 1 if mode < 5 else 2
    if audio is None:
        clock = RATES.get((index, fraction), index)
        audio = audio_data(mode+1, clock) if mode < 2 else coded_audio(mode, config, clock)
    if metadata is None:
        metadata = audio_metadata(mode)
    if presentation is None:
        presentation = presentation_data(mode, dialnorm)
    payload = pack('>H', len(audio) << 1) + audio + metadata
    phase = seq % fraction
    if phase:
        presentation = b''
        independent = pres_independent = False
    # Split audio_size itself and keep the last slice's metadata intact.
    parts = [presentation, payload[phase:phase+1] if phase+1 < fraction else payload[phase:]]
    if swap:
        parts.reverse()
    primary = _program(index, fraction, compat, identifier, 0, int(swap), pres_independent, alternative)
    groups = _group(mode, independent, rate, multiplier, int(not swap))
    sync = independent and pres_independent
    directory = [(1, 1), (0, 2)] + primary
    if neighbor is not None:
        # Slots 0/1 carry the channels. Slots 2/3/4 carry the direct
        # presentation, group OAMD and object audio, independent of TOC order.
        other_fraction, source = neighbor
        other_sync, md, pres, oamd, descriptor, signal, payloads = source
        sync &= other_sync
        other = _program(index, other_fraction, md, IDS[1], 1, 2, pres)
        directory = [(1, 2), (0, 5)] + (other + primary if (seq + seq//4) % 2 else primary + other)
        groups += [(0b10101, 5), (oamd, 1), (3, 2)] + _variable(0)
        groups += [descriptor, (signal, 1), (3, 2)] + _variable(1) + [(0, 1)]
        parts.extend(payloads)
    if global_sync is not None:
        sync = global_sync
    toc = [(2, 2), (seq, 10), (0, 1), (rate == 48000, 1), (index, 4), (sync, 1)]
    return _packet(toc + directory + groups, parts)


def program(mode, *, index=13, fraction=1, rate=48000):
    """Five coded blocks with the same spectra and coupling order as Part 1 surround.program."""
    result = []
    for i, config in enumerate((0, 0, 1, 2, 3)):
        audio = None
        if mode >= 3:
            audio = coded_audio(mode, config, RATES.get((index, fraction), index), cross=i == 1)
        for phase in range(fraction):
            result.append(frame(mode, i*fraction+phase, index=index, rate=rate, independent=i % 2 == 0,
                                dialnorm=96+i, fraction=fraction, audio=audio))
    return result


def mixed(mode=6, fractions=(4, 2)):
    """IDs 33 (channels) and 1 (direct objects) on a 120000/1001 Hz transport."""
    ch, obj = fractions
    points = [objects(2, i, index=RATES.get((INDEX, obj), INDEX), independent=i == 0, dialnorm=104+i)
              for i in range(4*ch//obj)]
    return [frame(mode, seq, index=INDEX, fraction=ch, independent=seq == 0, config=seq//ch,
                  identifier=IDS[0], dialnorm=96+seq//ch, neighbor=(obj, source))
            for seq, source in enumerate(slices(points, obj))]
