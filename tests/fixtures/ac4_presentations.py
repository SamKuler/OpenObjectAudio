# SPDX-License-Identifier: Apache-2.0
"""Two-presentation AC-4 sync frames. TS 103 190-1 §4.2.3 and -2 §6.2.1."""
from struct import pack

import ac4_mono_cli as mono
import ac4_objects_cli as direct
from ac4_mp4 import bits
from ac4_stereo_cli import X, Y, pair
from fixtures.ac4_adaptive import position, timing


def _variable(value):
    # variable_bits(2): each continuation starts beyond all shorter words.
    fields = [(value % 4, 2), (0, 1)]
    while value >= 4:
        value = value // 4 - 1
        fields[:0] = [(value % 4, 2), (1, 1)]
    return fields


def _identifier(value):
    return [(0, 1)] if value is None else [(1, 1)] + _variable(value)


def _packet(toc, parts):
    n = len(parts)
    table = [(n, 2)] if n < 4 else [(0, 2)] + _variable(n - 4)
    raw = bits(toc + table + [(len(p), 11) for p in parts]) + b''.join(parts)
    return b'\xac\x40' + pack('>H', len(raw)) + raw


def _sync(independent):
    return (independent, independent) if isinstance(independent, bool) else independent


def channels(seq, *, version=0, ids=(0, 7), order=(0, 1), independent=True, stereo=False,
             associate=False):
    """Two 44.1 kHz Part 1 programs. Directory order is independent of payload order."""
    # Table 4. b_iframe_global covers both presentations.
    sync = _sync(independent)
    toc = [(version, 2), (seq, 10), (0, 2), (13, 4), (all(sync), 1), (1, 2), (0, 4)]
    for i in order:
        extra = i == 1 and associate
        toc += [(0, 1), (2, 3)] if extra else [(1, 1)]
        toc += [(0, 1), (2 if extra else 0, 3)] + _identifier(ids[i]) + [(0, 10)]
        if extra:
            toc += [(0, 1)]  # No high-frequency extension.
        mode = (2, 2) if i == 1 and stereo else (0, 1)
        toc += [mode, (0, 2), (sync[i], 1), (i, 2)]
        if extra:
            toc += [mode, (0, 1), (1, 1), (5, 3), (0, 1), (sync[i], 1), (2, 2)]
        toc += [(0, 2)]

    # mono.frame has a 4-byte sync header and an 8-byte TOC at 44.1 kHz.
    if stereo:
        audio = pair(x=X[:1], y=Y[:1])
        second = pack('>H', len(audio) << 1) + audio + b'\xc0\x01\x00'
    else:
        second = mono.frame(seq, -1, 44100, metadata=b'\xc0\x01\x00')[12:]
    parts = [mono.frame(seq, 1, 44100)[12:], second]
    if associate:
        # Commentary adds three disabled main mix controls before the tools.
        parts.append(second[:-3] + bits([(96, 7), (0, 6), (2, 7), (0, 4)]))
    return _packet(toc, parts)


def multiplex(seq, index, sources, *, ids=(0, 7), order=(0, 1), fractions=(1, 1),
              physical=None, shared=False, shared_audio=False, enabled=(None, None)):
    """Combine two ac4_hfr._source tuples, optionally sharing the first audio and OAMD group.

    order lists the source indices in presentation order. physical lists the
    flattened payload indices in transmission order, including empty fragments.
    An enabled entry of None omits the presentation filter.
    shared_audio retains two groups and separate OAMD with one physical audio payload.
    """
    first, second = (s[-1] for s in sources)
    if shared_audio:
        assert not shared and first[-1] == second[-1]
        parts = [*first, *second[:-1]]
    else:
        parts = [*first, *(second[:1] if shared else second)]
    if physical is None:
        physical = tuple(range(len(parts)))

    def substream(position):
        i = physical.index(position)
        return [(i, 2)] if i < 3 else [(3, 2)] + _variable(i - 3)

    sync = all(s[0] for s in sources)
    toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (index, 4), (sync, 1), (1, 2), (0, 5)]
    offsets = (0, len(first))
    for i in order:
        _, compat, pres, *_ = sources[i]
        toc += [(1, 1), (2, 2), (compat, 3)] + _identifier(ids[i])
        if index <= 4 or 7 <= index <= 9:
            toc += [(0, 1)]
        if 5 <= index <= 12:
            toc += [(fractions[i] > 1, 1)]
            if index >= 10 and fractions[i] > 1:
                toc += [(fractions[i] == 4, 1)]
        toc += [(0, 10), (enabled[i] is not None, 1)]
        if enabled[i] is not None:
            toc += [(enabled[i], 1)]
        toc += [(0 if shared else i, 3), (0, 3), (pres, 1)] + substream(offsets[i])

    for offset, source in zip(offsets, sources[:1] if shared else sources):
        _, _, _, oamd, descriptor, audio, payloads = source
        external = len(payloads) == 3
        toc += [(0b1010, 4), (external, 1)]
        if external:
            toc += [(oamd, 1)] + substream(offset + 1)
        audio_index = len(first)-1 if shared_audio else offset + len(payloads) - 1
        toc += [descriptor, (audio, 1)] + substream(audio_index) + [(0, 1)]
    return _packet(toc, [parts[i] for i in physical])


def objects(seq, *, index=13, independent=True, **options):
    """Two dynamic pairs with different spectra, positions and presentation metadata."""
    first, second = _sync(independent)
    # A single DRC gain and its dependent update. Both payloads address
    # two dynamic objects even when the second presentation shares group 0.
    a = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4)])
    b = bits([(0, 1), (88, 7), (0, 1), (31 if second else 17, 5), (0, 1), (1, 1)]
             + [(0, 14)] * second + [(9, 6), (0, 3), (70, 7), (0, 2)])
    moved = (bits([(0b1100, 4)] + timing(0, (0, 0)) + position(51) + position(45))
             if second else direct.oamd_data(2, False))
    sources = []
    for sync, pres, updates, audio in ((first, a, direct.oamd_data(2, first), direct.audio_data(2, index)),
                                       (second, b, moved, pair(x=X[:1], y=Y[:1]))):
        payload = pack('>H', len(audio) << 1) + audio + bits([(0, 4), (1, 7), (0, 3)])
        descriptor = (0b00101000, 8)  # Direct pair, dynamic, no LFE, base sample rate.
        sources.append((sync, 1, sync, sync, descriptor, sync, [pres, updates, payload]))
    return multiplex(seq, index, sources, **options)
