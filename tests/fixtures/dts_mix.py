# SPDX-License-Identifier: Apache-2.0
"""DTS-HD ExSS 0 mixing metadata, ETSI TS 102 114 Tables 7-2 and 7-5 to 7-7."""
from binascii import crc_hqx
from dataclasses import dataclass
from struct import pack
from typing import Union

from .dts_embedded import CLOCKS, RATE_FIELDS, asset, bits, layers, reference_clock, split

GROUPS = {1: 1, 2: 2, 6: 15, 7: 0x1f, 8: 0x84b}
COUNTS = {mask: n for n, mask in GROUPS.items()}


@dataclass(frozen=True)
class Direct:
    scale: Union[int, tuple]
    secondary: bool = True


@dataclass(frozen=True)
class Matrix:
    scale: Union[int, tuple]
    rows: tuple  # One row per input channel, columns in Table 7-10 order.
    post: int = 30
    external: bool = False
    limit: int = 0
    secondary: bool = False
    mode: int = 2
    custom: int = 127


def scales(control, outputs):
    if isinstance(control.scale, int):
        return '0' + bits((6, control.scale)) * len(outputs)
    assert len(control.scale) == sum(outputs)
    return '1' + ''.join(bits((6, value)) for value in control.scale)


def descriptor(index, channels, navigation, control, outputs, mapped, rate, drc, rev2, version, pcm_bits=24,
               speaker_mask=True):
    # No embedded downmix.
    code, _ = RATE_FIELDS[rate]
    body = bits((3, index), (3, 0), (5, pcm_bits - 1), (4, code), (8, channels - 1), (1, mapped))
    if mapped:
        groups = GROUPS[channels]
        body += '0' * ((channels > 2) + (channels > 6))
        body += bits((1, 1), (2, 2), (12, groups)) if speaker_mask else '0'
        body += '000'  # No speaker remapping.
    else:
        body += '000'  # Table 7-11, audio asset for mixing/replacement.
    # Table 7-6: optional full-mix DRC code followed by no dialnorm.
    body += ('0' if drc is None else '1' + bits((8, drc))) + '0'
    explicit = isinstance(control, Matrix)
    body += bits((1, explicit))
    if explicit:
        body += bits((1, control.external), (6, control.post), (2, control.mode))
        body += bits((8, control.custom) if control.mode == 3 else (3, control.limit))
        body += scales(control, outputs)
        assert len(control.rows) == channels * len(outputs)
        for config, count in enumerate(outputs):
            for row in control.rows[config * channels:(config + 1) * channels]:
                assert len(row) == count
                mask = sum(1 << i for i, value in enumerate(row) if value)
                body += bits((count, mask)) + ''.join(bits((6, value)) for value in row if value)
    body += navigation
    if mapped and not explicit:
        body += '1' + scales(control, outputs) if control else '0'
    body += bits((1, control.secondary if control else 0), (1, rev2 is not None))
    if rev2 is not None:
        body += bits((4, version)) + ''.join(bits((8, code)) for code in rev2)
    size = (9 + len(body) + 7) // 8
    return (bits((9, size - 1)) + body).ljust(8 * size, '0')


def mix_au(cores, controls, *, channels=None, order=None, masks=(3, 1, 2), layouts=(2,), unmapped=(),
           ticks=512, clock=48000, rates=None, links=None, drc=None, rev2=None, versions=None, pcm_bits=None,
           implicit_masks=()):
    """Mix assets on one reference clock. IDs follow input order, independently of wire order."""
    if channels is None:
        channels = [2] * len(cores)
    if rates is None:
        rates = [clock] * len(cores)
    if pcm_bits is None:
        pcm_bits = [24] * len(cores)
    if drc is None:
        drc = [None] * len(cores)
    if rev2 is None:
        rev2 = [None] * len(cores)
    if versions is None:
        versions = [1] * len(cores)
    if order is None:
        order = range(len(cores))
    outputs = [COUNTS[layout] for layout in layouts]
    # A prebuilt asset may provide other extensions via asset(..., static=False).
    # Its first two bits are the DRC and dialnorm flags replaced by descriptor().
    parts = [item if isinstance(item, tuple) else asset(item, static=False) for item in cores]
    payload = b''.join(parts[i][1] for i in order)
    clock_code = CLOCKS.index(clock)
    text = bits((1, 1), (2, clock_code), (3, ticks // 512 - 1), (1, 0),
                (3, len(masks) - 1), (3, len(order) - 1)) + '1' * len(masks)
    text += ''.join(bits((8, mask)) for mask in masks)
    text += bits((1, 1), (2, 0), (2, 2), (2, len(layouts) - 1))
    text += ''.join(bits((12, layout)) for layout in layouts)
    text += ''.join(bits((16, len(parts[i][1]) - 1)) for i in order)
    text += ''.join(descriptor(i, channels[i], parts[i][0][2:], controls[i], outputs, i not in unmapped,
                               rates[i], drc[i], rev2[i], versions[i], pcm_bits[i], i not in implicit_masks)
                    for i in order)
    if links is None:
        links = (None,) * len(masks)
    assert len(links) == len(masks)
    text += ''.join(str(int(link is not None)) for link in links)
    text += ''.join(bits((5, link)) for link in links if link is not None)
    size = 4 * ((67 + len(text) + 16 + 31) // 32)
    text = bits((32, 0x64582025), (11, 0), (8, size - 1), (16, size + len(payload) - 1)) + text
    header = int(text.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return header + pack('>H', crc_hqx(header[5:], 0xffff)) + payload


def with_timecode(layer, timestamp, gap=0):
    """Insert the Table 7-2 decoder timecode in a short ExSS header with static fields."""
    length = ((int.from_bytes(layer[5:7], 'big') >> 5) & 255) + 1
    payload = layer[length:]
    original = bits((8 * (length - 2), int.from_bytes(layer[:length - 2], 'big')))
    length += 8 - gap
    body = original[:43] + bits((8, length - 1), (16, length + len(payload) - 1))
    body += original[67:73] + '1' + bits((36, timestamp)) + original[74:]
    header = int(body.ljust(8 * (length - 2), '0'), 2).to_bytes(length - 2, 'big')
    return header + pack('>H', crc_hqx(header[5:], 0xffff)) + payload


def stereo_pairs(cores):
    if isinstance(cores, bytes):
        cores = tuple(cores[i:i + 192] for i in range(0, len(cores), 192))
    return enumerate(zip(cores, cores[1:] + cores[:1]))


def stereo_mix(cores):
    """Two independent stereo assets. The main gain falls from unity to zero in AU 1."""
    return tuple(mix_au((a, b), (None, Direct(61 if i == 0 else 0)), order=(1 - i % 2, i % 2))
                 for i, (a, b) in stereo_pairs(cores))


def drc_mix(cores):
    """Independent stereo sources at -6 and +3 dB, limited to 60% DRC."""
    identity = Matrix(61, ((61, 0), (0, 61)), limit=4)
    return tuple(mix_au((a, b), (None, identity), drc=(103, 139), order=(1 - i % 2, i % 2))
                 for i, (a, b) in stereo_pairs(cores))


def xll_parts(units, *, kind=21, buffered=True, stream_id=0):
    """One XLL contribution per AU, optionally sending the next sync word early."""
    return tuple(asset(core, kind=kind, static=False, extra=data, offset=offset,
                       delay=int(buffered), stream_id=stream_id)
                 for core, data, offset in layers(units, buffered))


def delayed_mix(units, rate=48000, *, external=False):
    """MA with one AU of delay plus a second copy due immediately, alternating wire order."""
    first = xll_parts(units, kind=14 if external else 21)
    second = xll_parts(units, buffered=False)
    clock = reference_clock(rate)
    return tuple((split(units[i])[0] if external else b'') +
                 mix_au(pair, (None, Direct(61)), clock=clock, rates=(rate, rate), order=(i % 2, 1 - i % 2))
                 for i, pair in enumerate(zip(first, second)))


def matrix_programme(ma, payload, rate):
    """Two 4-AU runs. On each, MA is due after one AU and the matrix input after two."""
    result = []
    for stream in (0, 3):
        primary = xll_parts(ma, stream_id=stream)
        # First sync at a nonzero offset, a short continuation and then
        # the rest of the frame. AU 3 is a complete frame.
        chunks = ((payload[-4:] + payload[:4], 4), (payload[4:12], None),
                  (payload[12:], None), (payload, 0))
        for i, (main, (data, offset)) in enumerate(zip(primary, chunks)):
            extra = asset(b'', kind=17, static=False, extra=data, offset=offset,
                          delay=2 if i == 0 else 0, stream_id=stream)
            controls = (Matrix(61, ((0, 61), (61, 0), (0, 0))), None,
                        Matrix(61, ((61, 0), (0, 61), (0, 61))), None)
            result.append(mix_au((main, extra), (None, controls[i]), channels=(2, 3), rates=(48000, rate),
                                 unmapped=(1,), order=(i % 2, 1 - i % 2)))
    return tuple(result)


def core_aux(core, codes, es_index=None):
    """Table 5-33. Place a DWORD-aligned Rev2AUX in the synthetic Core's spare bytes."""
    size = 6 + int(es_index is not None)
    payload = bytes([((size - 1) << 1) | int(es_index is not None)])
    if es_index is not None:
        payload += bytes([es_index])
    # Broadcast metadata, DRC version 1, no dialnorm. One byte per 256 samples.
    payload += bytes([0xc2, *codes])
    assert len(payload) == size - 2
    chunk = bytes.fromhex('7004c070') + payload + pack('>H', crc_hqx(payload, 0xffff))
    assert core[160:] == bytes(32)
    return core[:160] + chunk + core[160 + len(chunk):]


def core_range(core, codes):
    """Table 5-28. Add a RANGE byte to each subframe of dts_fixture::core stereo."""
    data = bytearray(core)
    data[9] |= 8  # DYNF
    size = len(data) * 8
    coded = bits((size, int.from_bytes(data, 'big')))
    # The two-channel fixture has a 201-bit header and two subframes of
    # 43 side-info bits, 128 audio bits and a 16-bit DSYNC apiece.
    first = 201 + 43
    second = first + 128 + 16 + 43
    return int(coded[:first] + bits((8, codes[0])) + coded[first:second] +
               bits((8, codes[1])) + coded[second:-16], 2).to_bytes(len(core), 'big')
