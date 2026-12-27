# SPDX-License-Identifier: Apache-2.0
"""ETSI TS 102 114 Tables 7-2, 7-7 and E-2. ExSS assets and programme masks."""
from binascii import crc_hqx
from struct import pack


# Asset sample-rate code and reference-clock code for each fixture family.
CLOCKS = (32000, 44100, 48000)
RATE_FIELDS = {
    8000: (0, 0), 16000: (1, 0), 32000: (2, 0), 64000: (3, 0), 128000: (4, 0),
    22050: (5, 1), 44100: (6, 1), 88200: (7, 1), 176400: (8, 1),
    12000: (10, 2), 24000: (11, 2), 48000: (12, 2), 96000: (13, 2), 192000: (14, 2),
}


def reference_clock(rate):
    # 11.025 kHz is signalled by a separate Core and has no Table 7-9 code.
    if rate == 11025:
        return 44100
    _, clock_code = RATE_FIELDS[rate]
    return CLOCKS[clock_code]


def bits(*fields):
    return ''.join(f'{value:0{width}b}' for width, value in fields)


def asset(core, *, kind=19, channels=2, rate=48000, extra=b'', static=True,
          delay=0, offset=0, sync=True, declared=None, stream_id=0, distance=1, speaker_mask=True):
    """Return one descriptor (without ID) and the matching payload."""
    body = b'' if kind in (5, 14, 16, 17) else core
    if body and sync:
        body = bytes.fromhex('02b09261') + core[4:]
    descriptor = ''
    if static:
        code, _ = RATE_FIELDS[rate]
        groups = {1: 1, 2: 2, 4: 6, 5: 7, 6: 0xf, 8: 0x84b}[channels]
        descriptor += bits((3, 0), (5, 23), (4, code), (8, channels - 1), (1, 1))
        descriptor += '0' * ((channels > 2) + (channels > 6))
        descriptor += '1' + bits((2, 2), (12, groups)) if speaker_mask else '0'
        descriptor += '000'  # No speaker remapping.
    if kind in (5, 14, 16):
        descriptor += bits((4, 0), (12, {5: 0x041, 14: 0x201, 16: 0x205}[kind]))  # Core precedes ExSS.
    elif kind == 17:
        descriptor += bits((2, 0), (2, 1))  # XLL without a Core component.
    else:
        descriptor += bits((4, 0), (12, {19: 0x10, 20: 0x50, 21: 0x210}[kind]),
                           (14, (declared or len(core)) - 1), (1, sync))
        if sync:
            descriptor += bits((2, (1, 2, 4, 8).index(distance)))
    if kind in (5, 20):
        descriptor += bits((14, len(extra) - 1))
    elif kind in (14, 16, 17, 21):
        descriptor += bits((16, len(extra) - 1), (1, offset is not None))
        if offset is not None:
            width = max(1, delay.bit_length())
            descriptor += bits((4, 4), (5, width - 1), (width, delay), (16, offset))
        descriptor += bits((3, stream_id))
    return descriptor, body + extra


def multiplex(assets, *, order, masks, links, clock=2, static=True, ticks=512):
    """Masks and compatibility links address IDs independently of storage order."""
    bodies = [assets[i][1] for i in order]
    text = bits((1, static))
    if static:
        text += bits((2, clock), (3, ticks // 512 - 1), (1, 0), (3, len(masks) - 1),
                     (3, len(assets) - 1)) + '1' * len(masks)
        text += ''.join(bits((8, mask)) for mask in masks) + '0'
    text += ''.join(bits((16, len(body) - 1)) for body in bodies)
    for i in order:
        descriptor = bits((9, 23), (3, i)) + assets[i][0]
        text += descriptor.ljust(24 * 8, '0')
    text += ''.join(str(int(link is not None)) for link in links)
    text += ''.join(bits((5, link)) for link in links if link is not None)
    # A short header has 67 bits before the static flag. Leave space for
    # CRC16 and keep the 24-byte directory budget for smaller fixtures.
    size = max(24 + 24 * len(assets), 4 * ((67 + len(text) + 16 + 31) // 32))
    text = bits((32, 0x64582025), (11, 0), (8, size - 1), (16, size + sum(map(len, bodies)) - 1)) + text
    header = int(text.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return header + pack('>H', crc_hqx(header[5:], 0xffff)) + b''.join(bodies)


def packet(cores, *, order=None, links=None, kind=19, channels=2, rate=48000,
           extra=b'', static=True, delay=0, offset=0, sync=True, declared=None):
    """Asset IDs stay fixed when the descriptor and data order change."""
    if order is None:
        order = tuple(range(len(cores)))
    if links is None:
        links = tuple(range(len(cores)))
    if not static and (len(cores) != 1 or len(links) != 1):
        raise ValueError('multi-asset fixture requires static fields')
    assets = [asset(core, kind=kind, channels=channels, rate=rate, extra=extra, static=static,
                    delay=delay, offset=offset, sync=sync, declared=declared) for core in cores]
    return multiplex(assets, order=order, masks=[1 << i for i in range(len(links))], links=links,
                     clock=RATE_FIELDS[rate][1], static=static)


def core_parts(core, distance, *, cuts=None, inherit=False, channels=2, rate=48000, speaker_mask=True, mix=False):
    """Construction 19 contributions. Cuts are cumulative byte offsets into the Core."""
    if cuts is None:
        cuts = tuple(len(core) * i // distance for i in range(1, distance))
    offsets = (0, *cuts, len(core))
    assert len(offsets) == distance + 1 and offsets[1] >= 4
    return tuple(asset(core[a:b], sync=not a, distance=distance, static=not mix and (not inherit or not a),
                       channels=channels, rate=rate, speaker_mask=speaker_mask)
                 for a, b in zip(offsets, offsets[1:]))


def split_core(core, distance, *, cuts=None, inherit=False, channels=2, rate=48000, speaker_mask=True, ticks=512):
    """One physical ExSS 0 AU per fragment. Only the first carries the Core sync."""
    parts = core_parts(core, distance, cuts=cuts, inherit=inherit, channels=channels, rate=rate,
                       speaker_mask=speaker_mask)
    clock = RATE_FIELDS[rate][1]
    return tuple(multiplex([part], order=(0,), masks=(1,), links=(0,), clock=clock,
                           static=not inherit or not i, ticks=ticks) for i, part in enumerate(parts))


def split(au):
    """Separate a BE16 Core and the payload of a short ExSS 0 header."""
    size = 0 if au.startswith(bytes.fromhex('64582025')) else 1 + ((int.from_bytes(au[5:8], 'big') >> 4) & 0x3fff)
    start = (size + 3) & ~3
    header = 1 + ((int.from_bytes(au[start+5:start+7], 'big') >> 5) & 255)
    return au[:size], au[start+header:]


def layers(units, buffered=False):
    cores, extras = zip(*(split(au) for au in units))
    tail = b''
    for i, core in enumerate(cores):
        data = extras[i]
        offset = 0
        if buffered:
            # Each AU completes its own XLL using the previous prefix,
            # and begins the next XLL. AU 0 only primes the buffer.
            offset = None if i + 1 == len(cores) else len(tail)
            upcoming = extras[i + 1] if offset is not None else b''
            data, tail = tail + upcoming[:4], upcoming[4:]
        yield core, data, offset


def embedded(units, kind, channels, rate=48000, buffered=False):
    return tuple(packet([core], kind=kind, channels=channels, rate=rate, extra=data if kind != 19 else b'',
                        static=not i, offset=offset, delay=buffered)
                 for i, (core, data, offset) in enumerate(layers(units, buffered)))


def low_rate_core(core, rate, *, subframes=1):
    """Retain whole 256-sample subframes and set their Core clock."""
    # Table 5-5 uses different SFREQ codes from the ExSS asset descriptor.
    code = {8000: 1, 16000: 2, 11025: 6, 22050: 7, 12000: 11, 24000: 12}[rate]
    short = bytearray(joined_core((core,), subframes=subframes))
    short[8] = (short[8] & 0xc3) | code << 2
    return bytes(short)


def joined_core(cores, *, subframes=None):
    """Repack whole dts_fixture::core subframes into a single coded frame."""
    # Each subframe carries one group, optionally including RANGE and LFE.
    # Keep the original sample words, subframe markers and channel side data.
    assert len(cores) in (1, 2, 4, 8)
    coded = [bits((8 * len(c), int.from_bytes(c, 'big'))) for c in cores]
    header = coded[0]
    channels = 1 + int(header[108:111], 2)
    start = 111 + 45 * channels
    assert all(c[:start] == header[:start] for c in coded)
    available = 1 + int(header[104:108], 2)
    if subframes is None:
        subframes = available
    count = subframes * len(coded)
    assert count <= 16  # Four-bit SUBFS in the Core audio coding header.
    lff = int(header[85:87], 2)
    group_bits = 21 + 83 * channels + 8 * int(header[76]) + (8 + 16 * lff if lff else 0)
    size = sum(map(len, cores)) * subframes // available
    text = (header[:39] + bits((7, count * 8 - 1), (14, size - 1)) + header[60:104] +
            bits((4, count - 1)) + header[108:start])
    text += ''.join(c[start:start + subframes * group_bits] for c in coded)
    return int(text.ljust(8 * size, '0'), 2).to_bytes(size, 'big')


def alignment_parts(units, distance, *, kind=21, channels=2, rate=48000, buffered=False, mix=False):
    """One extension per interval, independent of the embedded Core's coding period."""
    assert len(units) % distance == 0
    parts = tuple(layers(units, buffered))
    result = []
    for begin in range(0, len(parts), distance):
        group = parts[begin:begin + distance]
        core = joined_core([row[0] for row in group]) if distance > 1 else group[0][0]
        # Only the sync word arrives with the first extension. A byte
        # position in this carrier cannot identify a PCM sample boundary.
        cuts = [len(core) * i // distance for i in range(distance + 1)]
        if distance > 1:
            cuts[1] = 4
        for i, (_, data, offset) in enumerate(group):
            result.append(asset(core[cuts[i]:cuts[i + 1]], kind=kind, channels=channels, rate=rate,
                                extra=data, offset=offset, delay=int(buffered), sync=not i,
                                distance=distance, static=not mix and not (begin or i)))
    return tuple(result)


def aligned_units(units, distance, *, channels=8, buffered=False):
    """Construction 21 with static fields inherited from the first physical AU."""
    parts = alignment_parts(units, distance, channels=channels, buffered=buffered)
    return tuple(multiplex((part,), order=(0,), masks=(1,), links=(0,), static=i == 0)
                 for i, part in enumerate(parts))


def omit_static(layer, *, asset_index=None):
    """Rewrite one short-header ExSS with bStaticFieldsPresent = 0, Table 7-2.

    The header's static block and each descriptor's static block (Table 7-5)
    are removed. Dynamic fields, payload sizes and Core links stay on the wire.
    A decoder takes the removed values from the last declaration of the same
    ExSS index. asset_index rewrites the descriptor IDs, for mismatch tests.
    """
    size = ((int.from_bytes(layer[5:7], 'big') >> 5) & 255) + 1
    text = bits((8 * (size - 2), int.from_bytes(layer[:size - 2], 'big')))
    assert text[42] == '0' and text[67] == '1', 'short header with static fields'
    index = int(text[40:42], 2)
    pos = 68

    def take(width):
        nonlocal pos
        pos += width
        return int(text[pos - width:pos] or "0", 2)
    take(2), take(3)
    assert not take(1), 'timecode'
    presentations, assets = take(3) + 1, take(3) + 1
    active = [take(index + 1) for _ in range(presentations)]
    for mask in active:
        for _ in range(bin(mask).count('1')):
            take(8)
    if take(1):  # Mixing metadata: adjustment level, output masks.
        take(2)
        width = 4 + 4 * take(2)
        for _ in range(take(2) + 1):
            take(width)
    sizes = text[pos:pos + 16 * assets]
    pos += 16 * assets
    body = bits((1, 0)) + sizes
    for _ in range(assets):
        start = pos
        length = 8 * (take(9) + 1)
        number = take(3)
        if take(1):
            take(4)
        if take(1):
            take(24)
        if take(1):
            take(8 * (take(10) + 1))
        take(5), take(4)
        channels = take(8) + 1
        if take(1):  # One-to-one mapping.
            take(int(channels > 2) + int(channels > 6))
            if take(1):
                take(4 + 4 * take(2))
            assert not take(3), 'speaker remapping sets'
        else:
            take(3)
        dynamic = text[pos:start + length]
        number = number if asset_index is None else asset_index
        field = bits((3, number)) + dynamic
        count = (9 + len(field) + 7) // 8
        body += (bits((9, count - 1)) + field).ljust(8 * count, '0')
        pos = start + length
    body += text[pos:]  # Core links and the original padding.
    payload = layer[size:]
    size = 4 * ((67 + len(body) + 16 + 31) // 32)
    head = text[:43] + bits((8, size - 1), (16, size + len(payload) - 1)) + body
    header = int(head.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return header + pack('>H', crc_hqx(header[5:], 0xffff)) + payload
