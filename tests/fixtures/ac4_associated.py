# SPDX-License-Identifier: Apache-2.0
"""Part 2 presentations with a main and an associated channel group.

ETSI TS 103 190-2 §§6.2.1.2 (presentation_config 2 and 5), 6.2.2.3
(sg_gain, b_associated) and table 54 (content_classifier).
"""
from struct import pack

from ac4_mp4 import bits, dsi_v1
from ac4_objects_cli import audio_data
import ac4_rate_cli as rates
from ac4_surround_cli import SPEAKERS, coded_audio
from fixtures.ac4_grouped_channels import _group, audio_metadata
from fixtures.ac4_hfr import RATES
from fixtures.ac4_presentations import _identifier, _packet


def mono_audio(index=13):
    """A mono element with a pulse in a different line and level than audio_data(1)."""
    n = 2048 if index == 13 else rates.LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    words = [(1, 4), (0, 5 if n >= 768 else 3), (0b01001, 5), (104, 8), (0, 1)]
    return bits([(0, 2), transform, (1, 6)] + words)


def presentation_data(mode, *, dialnorm=96, groups=2, gains=None, keep=False, associated=None, lfe_mix=None):
    """Presentation substream of a channel presentation with pres_ch_mode = mode.

    gains: sg_gain codes (table 70), keep: b_keep. associated: codes for the
    keys main, centre, front (0.3 dB steps) and pan (1.5 degree steps).
    """
    fields = [(0, 1), (dialnorm, 7), (0, 1), (1, 5), (0, 1), (0, 1)]  # One-bit drc_frame without DRC.
    if groups > 1:
        present = gains is not None or keep
        fields += [(present, 1)]
        if present:
            fields += [(keep, 1)]
            if not keep:
                fields += [(g, 6) for g in gains]
    fields += [(associated is not None, 1)]
    if associated is not None:
        for key in ('main', 'centre', 'front', 'pan'):
            code = associated.get(key)
            fields += [(code is not None, 1)] + ([(code, 8)] if code is not None else [])
    if mode >= 3:
        fields += [(lfe_mix is not None, 1)]
        if lfe_mix is not None:
            # §6.2.9.2. A 5.1 or 7.1 presentation includes b_lfe_mixinfo.
            fields += [(4, 3), (5, 3), (0, 1), (1, 1), (lfe_mix, 5), (2, 2)]
    if mode > 4:
        fields += [(0, 1)]  # b_corr_for_immersive_out
    if mode > 1:
        fields += [(0, 1)] * (2 + (mode > 4))  # Loudness corrections.
    return bits(fields)


def _program(compat, refs, *, config, index, identifier, independent, slot, fraction):
    fields = [(0, 1), (config, 3), (2, 2), (compat, 3)] + _identifier(identifier)
    if index <= 4 or 7 <= index <= 9:
        fields += [(0, 1)]  # Rate factor 1.
    if 5 <= index <= 12:
        fields += [(fraction > 1, 1)]
        if index >= 10 and fraction > 1:
            fields += [(fraction == 4, 1)]
    fields += [(0, 11), (0, 1)]  # EMDF info and filter, b_multi_pid.
    if config == 5:
        fields += [(len(refs) - 2, 2)]
    fields += [(g, 3) for g in refs]
    return fields + [(0, 2), (0, 1), (independent, 1), (slot, 2)]


def _descriptor(mode, independent, rate, multiplier, slot, classifier):
    fields = _group(mode, independent, rate, multiplier, slot)
    if classifier is None:
        return fields
    return fields[:-1] + [(1, 1), (classifier, 3), (0, 1)]


def _audio(mode, index):
    return audio_data(mode + 1, index) if mode < 2 else coded_audio(mode, 0, index)


def frame(seq, main_mode=1, associated_mode=0, *, index=13, rate=48000, independent=True, config=2,
          refs=(0, 1), classifiers=(None, None), presentation=None, compat=None, main_audio=None,
          associated_audio=None, multipliers=(False, False), swap_slots=False, identifier=None, global_sync=None,
          fraction=1, neighbor=None):
    """One transmission frame. TOC group 0 is the main group, group 1 the associated group.

    refs lists the TOC groups in presentation order. With swap_slots the
    associated payload takes the lower physical substream index.
    """
    if compat is None:
        # Table 55 counts both elements, excluding their mono_data(1) LFE channels.
        tracks = sum(mode + 1 if mode <= 2 else len(set(SPEAKERS[mode]) - {'LFE'})
                     for mode in (main_mode, associated_mode))
        compat = 0 if tracks <= 2 else 1 if tracks <= 6 else 2 if tracks <= 9 else 3 if tracks <= 11 else 7
    clock = RATES.get((index, fraction), index)
    if main_audio is None:
        main_audio = _audio(main_mode, clock)
    if associated_audio is None:
        associated_audio = mono_audio(clock) if associated_mode == 0 else _audio(associated_mode, clock)
    if presentation is None:
        presentation = presentation_data(main_mode)
    payloads = [pack('>H', len(a) << 1) + a + audio_metadata(m)
                for a, m in ((main_audio, main_mode), (associated_audio, associated_mode))]
    if fraction > 1:
        phase = seq % fraction
        if phase:
            presentation, independent = b'', False
        # Split audio_size on the main side. Commentary starts with an empty slice.
        for i, payload in enumerate(payloads):
            cuts = [0] + [k-i for k in range(1, fraction)] + [len(payload)]
            payloads[i] = payload[cuts[phase]:cuts[phase+1]]
    slots = (2, 1) if swap_slots else (1, 2)
    parts = [presentation] + (payloads[::-1] if swap_slots else payloads)
    groups = []
    for k, mode in enumerate((main_mode, associated_mode)):
        groups += _descriptor(mode, independent, rate, multipliers[k], slots[k], classifiers[k])
    primary = _program(compat, refs, config=config, index=index, identifier=identifier,
                       independent=independent, slot=0, fraction=fraction)
    if global_sync is None:
        global_sync = independent
    toc = [(2, 2), (seq, 10), (0, 1), (rate == 48000, 1), (index, 4), (global_sync, 1)]
    directory = [(1, 1), (0, 2)] + primary
    if neighbor is not None:
        # A second presentation shares the same physical substreams.
        other = _program(compat, refs, config=config, index=index, identifier=neighbor,
                         independent=independent, slot=0, fraction=fraction)
        directory = [(1, 2), (0, 5)] + other + primary
    return _packet(toc + directory + groups, parts)


def mix_dsi(index, *, mode=1, mask=1, groups=((1, 0), (2, 0)), classifiers=None, fraction=1, compat=1):
    """Part 2 E.10–11. Presentation ID 7, defaulting to stereo with mono commentary."""
    config = 5 if classifiers else 2
    fields = [(config, 5), (compat, 3), (1, 1), (7, 5), (0, 2), (fraction // 2, 2), (0, 15),
              (1, 1), (mode, 5), (mask, 24), (0, 3)]
    if config == 5:
        fields += [(len(groups) - 2, 3)]
    for i, (channels, multiplier) in enumerate(groups):
        fields += [(5, 3), (1, 8), (multiplier, 2), (0, 1), (channels, 24)]
        fields += [(1, 1), (classifiers[i], 3), (0, 1)] if classifiers else [(0, 1)]
    body = bits(fields + [(0, 4)])
    return dsi_v1(index, presentations=[bytes([1, len(body)]) + body])
