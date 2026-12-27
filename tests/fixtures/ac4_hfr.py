# SPDX-License-Identifier: Apache-2.0
"""Fragment self-authored Part 2 object frames per TS 103 190-2 §5.1.3."""
from struct import pack

from ac4_mp4 import bits


# Table 18. (transmission frame_rate_index, frame_rate_fraction) -> audio_frame_rate_index.
RATES = {
    (5, 2): 0, (6, 2): 1, (7, 2): 2, (8, 2): 3, (9, 2): 4,
    (10, 2): 7, (10, 4): 2, (11, 2): 8, (11, 4): 3, (12, 2): 9, (12, 4): 4,
}


def _source(unit, index, dmx_assignment_bits=1, umx_assignment_bits=1, direct_assignment_bits=2, common_bits=3):
    # ac4_objects_cli.frame, ac4_ajoc_cli.frame and ac4_group_timing.packet
    # use one presentation and short, explicit sizes.
    data = unit[4:]
    stream = ''.join(f'{b:08b}' for b in data)
    assert int(stream[14:18], 2) == index
    # Skip the ordinary clock fields. Keep the original dependency flags
    # and audio descriptor, including the A-JOC object counts.
    pos = 29 + (index <= 4 or 7 <= index <= 9) + (5 <= index <= 12)
    pres = int(stream[pos+17])
    pos += 20
    external = int(stream[pos+4])
    oamd = int(stream[pos+5]) if external else 0
    pos += 5 + 3*external
    start = pos
    if stream[pos] == '1':
        # b_ajoc, b_lfe, b_static_dmx, optional downmix count and assignment.
        pos += 3 + (4+dmx_assignment_bits)*(stream[pos+2] == '0')
        pos += 1 + common_bits*int(stream[pos])  # Common OAMD in the audio descriptor.
        pos += 4
        if stream[pos-4:pos] == '1111':
            while stream[pos+3] == '1':
                pos += 4
            pos += 4
        pos += umx_assignment_bits
    else:
        pos += 4 + direct_assignment_bits  # b_ajoc, n_objects_code, assignment.
    pos += 2  # b_sf_multiplier, b_bitrate_info
    descriptor = (int(stream[start:pos], 2), pos-start)
    audio = int(stream[pos])
    pos += 4  # b_audio_ndot, substream_index, b_content_type
    count = int(stream[pos:pos+2], 2)
    assert count == 2 + external
    pos += 2
    offset = (pos + 11*count + 7) // 8
    payloads = []
    for _ in range(count):
        size = int(stream[pos:pos+11], 2)
        payloads.append(data[offset:offset+size])
        offset += size
        pos += 11
    assert offset == len(data)
    return int(stream[18]), int(stream[25:28], 2), pres, oamd, descriptor, audio, payloads


def fragment(unit, index, fraction, seq, *, order=None, cuts=None, next_seq=None,
             dmx_assignment_bits=1, umx_assignment_bits=1, direct_assignment_bits=2, common_bits=3):
    """Return F AC40 packets for an ordinary object sync frame at RATES[index, fraction].

    order lists original substream indices in transmission order. cuts maps
    original indices to F-1 byte positions, repeated positions give empty slices.
    At a splice, next_seq selects the first nonzero counter after zero.
    """
    source = _source(unit, RATES[index, fraction], dmx_assignment_bits, umx_assignment_bits,
                     direct_assignment_bits, common_bits)
    sync, compat, pres, oamd, descriptor, audio, payloads = source
    count = len(payloads)
    if order is None:
        order = tuple(range(count))
    # The presentation is complete in transmission frame 0. Split the two
    # bytes of audio_size, and place OAMD on a different set of boundaries.
    ends = {0: (len(payloads[0]),)*(fraction-1), count-1: (1,) if fraction == 2 else (0, 1, 2)}
    if count == 3:
        ends[1] = (1,) if fraction == 2 else (1, 1, len(payloads[1]))
    ends.update(cuts or {})
    fragments = []
    for i in order:
        data = payloads[i]
        points = (0, *ends[i], len(data))
        assert len(points) == fraction+1 and sorted(points) == list(points)
        fragments.append([data[a:b] for a, b in zip(points, points[1:])])

    frames = []
    for phase, parts in enumerate(zip(*fragments)):
        first = phase == 0
        toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (index, 4), (first*sync, 1), (1, 1), (0, 2)]
        toc += [(1, 1), (2, 2), (compat, 3), (0, 1)]
        if 7 <= index <= 9:
            toc += [(0, 1)]  # No frame rate multiplication.
        toc += [(1, 1)]
        if index >= 10:
            toc += [(fraction == 4, 1)]
        toc += [(0, 10), (0, 1), (0, 3), (0, 3), (first*pres, 1), (order.index(0), 2)]
        toc += [(0b1010, 4), (count == 3, 1)]
        if count == 3:
            toc += [(first*oamd, 1), (order.index(1), 2)]
        toc += [descriptor, (first*audio, 1), (order.index(count-1), 2), (0, 1)]
        raw = bits(toc + [(count, 2)] + [(len(p), 11) for p in parts]) + b''.join(parts)
        frames.append(b'\xac\x40' + pack('>H', len(raw)) + raw)
        seq = next_seq if first and next_seq is not None else seq % 1020 + 1
    return tuple(frames)
