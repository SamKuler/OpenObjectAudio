# SPDX-License-Identifier: Apache-2.0
"""Compare joint-coded fronts, surrounds and XXCH with independent Core decodes."""
import argparse
import hashlib
from itertools import product
import json
from pathlib import Path
import struct
import subprocess

import numpy as np

from dts_core_reference import core_frames, predictors
from dts_xxch_quantized import (AUS, coded, encode, extensions, fixed, high_bands, packet, pad, planes,
                                reference_tables, signal, snr, x96)
from dts_xxch_reference_extensions import SFREQ, byte_pack
from fixtures.dts_embedded import bits
from streams_oracle import worker


def reference(args, units, count, doubled=False):
    # dcadec reports the non-zero imported samples of each pair, then
    # synthesizes the restored channels in DTS speaker bit order.
    data = b''.join(struct.pack('=I', len(au)) + au for au in units)
    result = subprocess.check_output([args.pairs, '--coupled'], input=data)
    samples = 1024 if doubled else 512
    rows = np.frombuffer(result, np.int32).reshape(AUS, 2 + count * samples)
    imported = rows[:, :count//2]
    assert np.all(np.any(imported > 0, axis=0)) and not np.any(imported == 0), imported
    pcm = rows[:, 2:].reshape(AUS, count, samples).transpose(0, 2, 1).reshape(-1, count)
    if count == 5:
        pcm = pcm[:, [1, 2, 0, 3, 4]]
    assert np.all(np.max(abs(pcm), axis=0) > 0)
    return pcm, imported


def verify(args, units, profile, hz, roles, expected, coding=None):
    stream = b''.join(units)
    requests = [(profile, 0, ('--joint-coding', coding) if coding else ())]
    if coding:
        # Compatibility playback selects DCA numbering on its own.
        requests.append(('dts', 7, ()))
    for mode, skip, options in requests:
        raw, info = worker(args.tool, mode, stream, 'decode', options=options + ('--preroll', str(skip)))
        actual = np.frombuffer(raw, '<f4').reshape(-1, len(roles)) * 2**23
        wanted = expected[skip * len(expected) // AUS:]
        assert (info['sample_rate'], info['speakers'], info['fallback_units'], info['frames'],
                info['access_units']) == (hz, roles, 0, len(wanted), AUS - skip), info
        np.testing.assert_array_equal(actual, wanted)
    return dict(profile=profile, rate=hz, roles=roles, samples=expected.size,
                preroll=actual.size if coding else 0, sha256=hashlib.sha256(stream).hexdigest())


def signal_pair(index):
    # Narrow the bandwidth of each pair for a different interval.
    x = signal(index)
    start = (2 + 4 * index) * 512
    when = np.arange(start, start + 7 * 512)
    bins = ((3, 4), (5, 6), (8, 9))[index]
    x[when] = 2**31 * .003 * np.sin((2 * np.pi / 512) * np.outer(when, bins))
    return x


def original(args, source, rate, filts, bitrate, roles):
    # Keep one configuration from start to finish. Observe the actual
    # per-AU decision and count nonzero samples imported from each left.
    count = len(roles)
    data = encode(args.codec, source, rate, bitrate, filts, 15, 'linear' if count == 2 else 'huff')
    units = core_frames(data)
    assert all(not p[4] & 2 and not p[12] & 0x30 for p in units)
    expected, hits = reference(args, units, count)
    np.testing.assert_array_equal(expected, fixed(args.ffmpeg, data, count))
    states = (hits > 0) @ (1 << np.arange(hits.shape[1]))
    if not filts:
        assert len(set(states)) == 2**hits.shape[1], states
    record = verify(args, units, 'dts-core', rate, roles, expected)
    record.update(original=True, joint=states.tolist(), predicted=sum(len(predictors(u)) for u in units),
                  imported=np.maximum(hits, 0).sum(axis=0).tolist())
    return record, units, expected


def back_centre(core, channel):
    # A single independently coded channel forms the XCh payload.
    head, audio = coded([channel])
    size = max(96, (32 + 10 + 4 + 3 + len(head) + len(audio) + 31) // 32 * 4)
    assert size <= 1024
    body = byte_pack(bits((32, 0x5a5a5a5a), (10, size-1), (4, 1), (3, 0)) + head + audio, size)
    frame = bytearray(pad(core))
    frame[5:8] = ((frame[5] & 0xfc) << 16 | (len(frame) + size - 1) << 4 | (frame[7] & 15)).to_bytes(3, 'big')
    frame[10] |= 0x10
    frame[12] |= 0x40  # PCMR 0 -> 1, equal-power fold into Ls and Rs
    return bytes(frame) + body


def xxch(main, rear, rate, count, high, embedded, reverse):
    # The second mono set retains its original JOINX=0 or 1.
    # The first set can be either rear speaker.
    primary_mask = 0x606 | (count == 5)
    groups = [(3,), (2,)] if reverse else [(2,), (3,)]
    for i, (core, pair) in enumerate(zip(main, rear, strict=True)):
        extra, _ = extensions(pair[::-1] if reverse else pair, groups, False, primary_mask)
        # Vary the X96 partition independently of the XXCH boundary.
        hi = x96(high[i][:count+2], i % 8) if high else b''
        yield packet(core, rate, extra, hi, embedded, count)


def run(args, rate, filts, high):
    bitrate = 384000 if rate >= 32000 else 192000 if rate >= 16000 else 96000
    record, rear, pcm = original(args, signal_pair(2), rate, filts, bitrate // 2, ['FL', 'FR'])
    yield record
    rear_fields = planes(args.codec, b''.join(rear))
    channels = np.column_stack((signal(3)[:, 0], signal_pair(0), signal_pair(1)))
    for count in (4, 5):
        roles = ['FL', 'FR'] + ['FC'] * (count == 5) + ['Ls', 'Rs']
        record, main, _ = original(args, channels[:, 5-count:], rate, filts, bitrate, roles)
        yield record
        yield from controlled(args, rate, roles, main, rear, rear_fields, pcm, high)


def controlled(args, rate, roles, main, rear, rear_fields, rear_pcm, high):
    count = len(roles)
    # Apply each of the four sum/difference combinations over continuous
    # coding history. Neither flag was set by the encoder.
    masks = (0, 0x20, 0x30, 0x10, 0x30, 0)
    switched = [p[:12] + bytes([p[12] | masks[i % len(masks)]]) + p[13:] for i, p in enumerate(main)]
    for doubled in (False, True) if rate in (44100, 48000) else (False,):
        hz = rate * (2 if doubled else 1)
        primary = switched
        back = rear_pcm
        if doubled:
            primary = [packet(p, rate, hi=x96(high[i][:count]), primaries=count) for i, p in enumerate(switched)]
            secondary = [packet(p, rate, hi=x96(high[i][count:count+2])) for i, p in enumerate(rear)]
            back, _ = reference(args, secondary, 2, True)
        front, _ = reference(args, primary, count, doubled)
        result = verify(args, primary, 'dts-96-24' if doubled else 'dts-core', hz, roles, front)
        if not doubled:
            raw = subprocess.check_output([args.codec, 'decode', str(count)], input=b''.join(switched))
            pcm = np.frombuffer(raw, '<i4').reshape(-1, count) / 256
            if count == 5:
                pcm = pcm[:, [1, 2, 0, 3, 4]]
            db = snr(pcm, front)
            assert min(db) > 85, db
            result['oxide_db'] = db.tolist()
            late = fixed(args.ffmpeg, b''.join(switched), count)
            result['late_differences'] = int(np.count_nonzero(late != front))
        yield result
        if not doubled and count == 5:
            es = [back_centre(p, ch[0]) for p, ch in zip(primary, rear_fields)]
            expected = np.column_stack((front, back[:, 0]))
            expected[:, 3:5] -= ((back[:, :1].astype(np.int64) * 23170 + 16384) >> 15).astype(np.int32)
            yield verify(args, es, 'dts-es', hz, roles + ['BC'], expected)
        for embedded, reverse in product((False, True), repeat=2):
            if not embedded and rate == 11025:
                continue
            units = xxch(switched, rear_fields, rate, count, high if doubled else None, embedded, reverse)
            expected = np.column_stack((front, back[:, ::-1] if reverse else back))
            names = roles[:-2] + ['Lss', 'Rss', 'Lsr', 'Rsr']
            checked = verify(args, units, 'dts-hra', hz, names, expected, 'dca')
            yield dict(checked, embedded=embedded, reverse=reverse)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('codec', type=Path)
    parser.add_argument('pairs', type=Path)
    parser.add_argument('pdf', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    high, _ = high_bands(*reference_tables(args.codec, args.pdf)[1:], count=7)
    for rate, filts in product(SFREQ, (0, 1)):
        for record in run(args, rate, filts, high):
            print(json.dumps(dict(record, filts=filts)), flush=True)
