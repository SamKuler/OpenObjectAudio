# SPDX-License-Identifier: Apache-2.0
"""Independent 7.1 HRA folds with controlled SUMF and SUMS. See docs/formats/dts-independent.md."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess

import numpy as np

from dts_subwoofa import decode, encode_file, ffmpeg_pcm, packets, snr

# Speaker order L R C LFE left-surround right-surround Lsr Rsr.
PAIRS = ((0x20, slice(0, 2)), (0x10, slice(4, 6)))
A = np.array([[1, 1], [1, -1]])
FULL = [0, 1, 2, 4, 5, 6, 7]


def programme(rate):
    t = np.arange(rate//4)[:, None]/rate
    primary = [375, 937.5, 1500, 53, 1687.5, 2062.5, 2250, 2625]
    pcm = 430000*np.sin(2*np.pi*t*primary)
    if rate == 96000:
        pcm[:, FULL] += 120000*np.sin(2*np.pi*t*(27000 + 750*np.array(FULL)))
    return np.rint(pcm).astype(np.int32)


def coefficients(level):
    # Keep the compensated inputs in range at the minimum scale.
    if level == 40:
        return np.array([[42, 46, 50, np.inf, 48, 52], [48, 50, 44, np.inf, 54, 42]])
    return np.array([[4.5, 8, 12, np.inf, 7.5, 17], [9, 12.5, 5.5, np.inf, 19, 6]])


def prepare(target, mask, level):
    # Specify the target in physical channels. In the encoder, a fold
    # E from the rears is added AFTER the primary scale P. To encode
    # M,S of the folded signal, supply (A(P*target+E)/2-E)/P.
    gains = coefficients(level)
    source = target.copy()
    scale = 10**(-level/20)
    fold = target[:, 6:] @ (10**(-gains/20))
    for flag, pair in PAIRS:
        if mask & flag:
            mixed = scale*target[:, pair] + fold[:, pair]
            source[:, pair] = np.rint((mixed @ A/2 - fold[:, pair])/scale)
    assert np.max(abs(source)) < 2**23
    return source, matrix_options(level, gains)


def matrix_options(level, gains):
    def levels(row):
        slots = ('L', 'R', 'C', 'LFE', 'Ls', 'Rs')
        return ','.join(f'{slot}={db}' for slot, db in zip(slots, row, strict=True))

    return ('--dmx51-scale', levels([level]*6), '--dmx51-a', levels(gains[0]), '--dmx51-b', levels(gains[1]))


def reference(program, aus, samples, order, levels, all_slots=None):
    data = b''.join(struct.pack('=I', len(au)) + au for au in aus)
    raw = subprocess.check_output([program, '--xxch-mix'], input=data)
    # The two rows follow DTS speaker bits. LFE1 precedes Lss/Rss,
    # but comes after Ls/Rs. Index 216 is the equal-power gain.
    cols = [i for i in np.argsort(order[:6]) if i != 3 or all_slots is not None]
    db = np.array([(coefficients(v) if all_slots is None else all_slots)[:, cols] for v in levels])

    def gain(db):
        return np.where(db == 3, np.sqrt(.5), 10**(-db/20))

    start = 1 + 2*len(cols)
    rows = np.frombuffer(raw, np.int32).reshape(len(aus), start + 8 + 8*samples)
    np.testing.assert_array_equal(rows[:, 0], np.rint(65536/gain(np.array(levels))))
    np.testing.assert_array_equal(rows[:, 1:start], np.rint(32768*gain(db)).reshape(len(aus), -1))
    pcm = rows[:, start+8:].reshape(len(aus), 8, samples).transpose(0, 2, 1).reshape(-1, 8)
    return rows[:, start:start+8].sum(axis=0), pcm[:, order]


def verify(args, layout, rate, bitrate):
    sides = layout == '7.1-side-rear'
    surround = ['Lss', 'Rss'] if sides else ['Ls', 'Rs']
    roles = ['FL', 'FR', 'FC', 'LFE', *surround, 'Lsr', 'Rsr']
    inputs = ['L', 'R', 'C', 'LFE', *roles[4:]]
    order = [1, 2, 0, 3, 6, 7, 4, 5] if sides else [1, 2, 0, 5, 3, 4, 6, 7]
    target = programme(rate)
    cases = {}

    def compare(aus, block, levels, all_slots=None):
        actual = decode(args.tool, b''.join(aus), 'dts-hra', rate, roles)
        counts, expected = reference(args.pairs, aus, block, order, levels, all_slots)
        np.testing.assert_array_equal(actual, expected)
        assert np.all((counts[:4] > 0) == (bitrate == 3840)), counts
        assert np.all((counts[4:] > 0) == (rate == 96000)), counts
        return actual, dict(layout=layout, rate=rate, kbps=bitrate, aus=len(aus), samples=actual.size,
                            xbr_changes=counts[:4].tolist(), upper=counts[4:].tolist())

    if bitrate == 3840:
        # Across both layouts, cover all 51 primary scales and 61
        # positive gains. Use low probes for folds into decimated LFE1.
        source = target[:6144].copy()
        t = np.arange(len(source))[:, None]/rate
        source[:, 6:] = np.rint(430000*np.sin(2*np.pi*t*[31, 73]))
        db = np.r_[np.arange(0, 15, .5), np.arange(15, 30), np.arange(30, 61, 2)]
        for i in range(int(sides), np.count_nonzero(db <= 40), 2):
            level = db[i]
            gains = db[(np.arange(12) + i*12) % len(db)].reshape(2, 6)
            options = matrix_options(level, gains)
            original, title = encode_file(args.cli, 'dtshd-hra', layout, rate, bitrate, inputs, source, options)
            aus = list(packets(title.stream, 'xxch', 9))
            actual, result = compare(aus, title.block, [level]*len(aus), gains)
            np.testing.assert_array_equal(actual, decode(args.tool, original, 'dts-hra', rate, roles))
            np.testing.assert_array_equal(actual, ffmpeg_pcm(args.ffmpeg, title.stream, 8)[:, order])
            yield dict(result, level=level, gains=gains.tolist(), sha256=hashlib.sha256(title.stream).hexdigest())

    for level in (0, 4.5, 12, 40):
        for mask in (0, 0x20, 0x10, 0x30):
            source, options = prepare(target, mask, level)
            original, title = encode_file(args.cli, 'dtshd-hra', layout, rate, bitrate, inputs, source, options)
            plain = decode(args.tool, original, 'dts-hra', rate, roles)
            np.testing.assert_array_equal(plain, ffmpeg_pcm(args.ffmpeg, title.stream, 8)[:, order])
            units = list(packets(title.stream, 'xxch', 9))
            # The original encoder clears both flags and omits the optional Core CRC.
            assert all(not au[4] & 2 for au in units)
            aus = [au[:12] + bytes([au[12] | mask]) + au[13:] for au in units]
            cases[level, mask] = aus
            actual, result = compare(aus, title.block, [level]*len(aus))
            trim = rate//16
            wanted = target[trim:-trim]
            keep = slice(title.delay + trim, title.delay + len(target) - trim)
            quality = snr(wanted[:, FULL], actual[keep][:, FULL])
            assert np.min(quality) > (35 if level == 40 else 60), quality
            late = []
            for flag, pair in PAIRS:
                if mask & flag:
                    wrong = snr(wanted[:, pair], plain[keep, pair] @ A)
                    assert max(wrong) < 20, wrong
                    late.extend(wrong.tolist())
            yield dict(result, level=level, mask=mask, sha256=hashlib.sha256(title.stream).hexdigest(),
                       master_db=quality.tolist(), late_db=late)

    # Change both the primary scale and the mode while retaining entire
    # access units. The continuous reference carries synthesis history.
    cycle = [(0, 0), (12, 0x20), (4.5, 0x30), (40, 0x10),
             (4.5, 0), (40, 0x30), (12, 0x10), (0, 0x20)]
    switches = [cycle[i % len(cycle)] for i in range(title.units)]
    mixed = [cases[key][i] for i, key in enumerate(switches)]
    actual, result = compare(mixed, title.block, [level for level, _ in switches])
    suffix = decode(args.tool, b''.join(mixed), 'dts-hra', rate, roles, 7)
    np.testing.assert_array_equal(suffix, actual[7*title.block:])
    yield dict(result, switched=True, suffix=suffix.size, sha256=hashlib.sha256(b''.join(mixed)).hexdigest())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('cli', type=Path)
    parser.add_argument('pairs', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    for layout in ('7.1-side-rear', '7.1-ls-rs-lsr-rsr'):
        for rate, bitrate in ((48000, 1920), (48000, 3840), (96000, 4224)):
            for record in verify(args, layout, rate, bitrate):
                print(json.dumps(record), flush=True)
