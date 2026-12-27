# SPDX-License-Identifier: Apache-2.0
"""Compare standalone XLL with an integer master. See docs/formats/dts-independent.md."""
import argparse
from bisect import bisect_left
import hashlib
import io
from itertools import accumulate, product
import json
from pathlib import Path
import subprocess

import numpy as np

from fixtures.dts_embedded import RATE_FIELDS, asset, multiplex, reference_clock
from streams_oracle import worker


# Speakers in delivery order, then the mask and permutation into XLL bit order.
LAYOUTS = (
    (['FL', 'FR'], 6, [0, 1]),
    (['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'], 0x3f, [2, 0, 1, 4, 5, 3]),
    (['FL', 'FR', 'FC', 'LFE', 'Lss', 'Rss', 'Lsr', 'Rsr'], 0x7a7, [2, 0, 1, 3, 6, 7, 4, 5]),
)


def encode(encoder, rate, precision, mask, order):
    size = 512 * rate // reference_clock(rate)
    block, t, ch = np.indices((14, size, len(order)), dtype=np.int32)
    ramp = (t * (3 + ch * 7) + 19 * block) % 919 - 459
    pulse = (t == (91 * block + 257 * ch) % size) * (7900 + 71 * ch)
    level = ramp + pulse + 21 * block + 171 * ch
    words = np.where((ch + block) % 2, -level, level)
    if precision > 16:
        words = words * (137 if precision == 24 else 13) + 7 * ch + 3 * block
    return encode_words(encoder, rate, precision, mask, order, words)


def encode_words(encoder, rate, precision, mask, order, words):
    size = words.shape[1]
    assert np.max(abs(words)) < 1 << (precision - 1)
    command = [encoder, 'xll', str(rate), str(precision), str(size), str(mask)]
    encoded = subprocess.check_output(command, input=words[:, :, order].astype('<i4').tobytes())
    frames = unpack_frames(encoded, len(words), bytes.fromhex('41a29547'))
    return frames, (words * (2.0 ** (1 - precision))).astype('<f4')


def unpack_frames(encoded, count, sync):
    src = io.BytesIO(encoded)
    frames = []
    for _ in range(count):
        length = int.from_bytes(src.read(4), 'little')
        packet = src.read(length)
        assert packet.startswith(sync) and len(packet) == length
        frames.append(packet)
    assert not src.read(1)
    return frames


def packetize(frames, rate, channels, style):
    """Each AU carries one frame's duration. It may also pre-send later frames."""
    data = b''.join(frames)
    starts = list(accumulate(map(len, frames), initial=0))
    begin = 0
    for i, end in enumerate(starts[1:]):
        if i + 1 < len(frames):
            if style == 'split':
                end += 4
            elif style == 'prefetch':
                if i % 4 == 0 and i + 2 < len(frames):
                    end = starts[i + 2] + 2
                elif i % 4 == 2:
                    end = starts[i + 2] - 4
                else:
                    end += 13
        first = bisect_left(starts, begin)
        offset = starts[first] - begin if starts[first] < end else None
        part = asset(b'', kind=17, rate=rate, channels=channels, extra=data[begin:end],
                     offset=offset, delay=first - i)
        yield multiplex([part], order=(0,), masks=(1,), links=(None,), clock=RATE_FIELDS[rate][1])
        begin = end


def check(tool, encoder, rates):
    for rate, precision, (roles, mask, order) in product(rates, (16, 20, 24), LAYOUTS):
        frames, master = encode(encoder, rate, precision, mask, order)
        for style in ('direct', 'split', 'prefetch'):
            stream = b''.join(packetize(frames, rate, len(roles), style))
            for skip in (0, 1, 4, 7, 12):
                options = ('--preroll', str(skip)) if skip else ()
                actual, info = worker(tool, 'dts-xll', stream, action='decode', options=options)
                assert info['speakers'] == roles and info['sample_rate'] == rate
                assert info['frames'] == (len(frames) - skip) * master.shape[1]
                if actual != master[skip:].tobytes():
                    raise AssertionError((rate, precision, roles, style, skip))
            print(json.dumps(dict(rate=rate, precision=precision, roles=roles, packet=style,
                                  values=master.size, pcm=hashlib.sha256(master.tobytes()).hexdigest(),
                                  xll=hashlib.sha256(b''.join(frames)).hexdigest())))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('encoder', type=Path, help='dts_subwoofa test driver')
    parser.add_argument('--two-band', action='store_true',
                        help='test rates above 96 kHz with a 32-bit decimator history writer')
    args = parser.parse_args()
    check(args.streams, args.encoder, [rate for rate in RATE_FIELDS if (rate > 96000) == args.two_band])
