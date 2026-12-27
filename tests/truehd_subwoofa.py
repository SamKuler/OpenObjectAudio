# SPDX-License-Identifier: Apache-2.0
"""Optional 5.1 and 7.1 compatibility presentation checks with a local Subwoofa encoder.

python3 -B tests/truehd_subwoofa.py build/ooa_truehd_decode build/libooa.dylib /path/to/subwoofa --ffmpeg
Tested with callumcomplains/subwoofa at f87f512b73fec9cb81198f9ec4ac057280474fd1.
Only the standalone process links the GPL-3.0-or-later encoder. Cargo uses its offline cache.
"""
import argparse
import json
import os
from itertools import product
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

from python_wrapper_tests import preload_sanitizer
from truehd_containers import access_units, mp4
from truehd_eight import pcm, reference
from truehd_fragmented import fragment, initialization
from truehd_pcm import AU_FRAMES
from truehd_probe import polynomial_mod, word


def compile_encoder(checkout, tmp):
    crates = checkout.resolve() / 'crates'
    dependencies = ''.join(f'{name} = {{ path = {json.dumps(str(crates / name))} }}\n'
                           for name in ('sw-codec-truehd', 'sw-core'))
    (tmp / 'Cargo.toml').write_text('[package]\nname = "encode"\nversion = "0.1.0"\nedition = "2021"\n'
                                   '[dependencies]\n' + dependencies, encoding='utf-8')
    shutil.copyfile(checkout / 'Cargo.lock', tmp / 'Cargo.lock')
    (tmp / 'src').mkdir()
    shutil.copyfile(Path(__file__).with_suffix('.rs'), tmp / 'src/main.rs')
    subprocess.run(['cargo', 'build', '--offline', '--release', '--target-dir', tmp / 'target'],
                   cwd=tmp, check=True)
    return tmp / 'target/release' / ('encode.exe' if os.name == 'nt' else 'encode')


def master(channels, size, mix):
    # Direct encoding crosses two restart boundaries. Mixed inputs fit one
    # interval because f87f512 checks the source prefix instead of the downmix.
    for i in range((14 if mix else 33) * size + 17):
        if mix:
            # Correlated, odd front samples keep the full 24-bit grid.
            base = (i % 131) * 11201 - (i % 157) * 9709 + (i % 97) * 271
            yield tuple((base + (i % 257) * (c * 11 + 3) - 1327 * c + (i % 7) * (37 + c) * 19) | 1
                        for c in range(channels))
        else:
            yield tuple(((15485863 * (1 + i) * (c + 1) + 2497 * c + 2767 * i * i) % (1 << 24)) - (1 << 23)
                        for c in range(channels))


def project(row, presentation, gain):
    if presentation == 2:
        return row
    if not gain:
        return row[:2 if presentation == 0 else 6]
    left, right, centre, lfe, sl, sr, *rear = row
    if rear:
        # Fold in the back pair with gain 5/8, rounding upward.
        sl -= -5 * rear[0] // 8
        sr -= -5 * rear[1] // 8
    if presentation == 1:
        return left, right, centre, lfe, sl, sr
    # Smallest Q14 mix whose inverse is exact or, with LSB bypass, one unit low.
    bias = 0 if gain == 16384 else 16384
    lo = (left << 14) + 6144 * centre - 1024 * lfe + 8192 * sl
    ro = (right << 14) + 5632 * centre + 2048 * lfe + 9216 * sr
    return tuple(-((bias - side) // gain) for side in (lo, ro))


def include_third(unit):
    # f87f512 writes 0x3c even for three substreams. Declare the third in
    # presentation 2 and update only the major sync CRC. Keep every audio bit.
    if unit[4:8] != bytes.fromhex('f8726fba'):
        return unit
    if unit[20:22] != b'\x30\x3c':
        raise ValueError('unexpected three-substream declaration')
    major = unit[4:21] + b'\x7c' + unit[22:30]
    return unit[:4] + major + word(polynomial_mod(int.from_bytes(major, 'big'), 0x1002d)) + unit[32:]


def fragments(units, rate, channels):
    scale = 90000
    init = initialization(mp4((units, scale, None, 0), rate=rate, channels=channels))
    # Absolute ticks exceed binary64's exact integer range.
    ticks = [(1 << 54) + 13 + i * AU_FRAMES[rate] * scale // rate for i in range(len(units) + 1)]
    media = []
    for index, (a, b) in enumerate(((0, 5), (5, 10), (10, len(units))), 1):
        durations = [ticks[i + 1] - ticks[i] for i in range(a, b)]
        media.append(fragment(index, (1, ticks[a], units[a:b]), durations=durations))
    return init, media, ticks


def raw_order(rows):
    # The CLI and FFmpeg put the rear pair before the side pair.
    return pcm(row[:4] + row[6:] + row[4:6] for row in rows)


class Compatibility(unittest.TestCase):
    def check_feed(self, segments, presentation, rate, expected):
        init, media, ticks = segments
        mask = {2: 1, 6: 3, 8: 7}[len(expected[0])]
        with library.truehd_feed(init) as feed, \
                library.truehd_reader(native_rates=True, presentation=presentation) as reader:
            for i in range(3):
                feed.schedule(i + 1)
            feed.finish()
            tickets = [feed.next_request().ticket for _ in media]
            for i in (2, 0, 1):
                feed.deliver(tickets[i], media[i][:23], final=False)
                feed.deliver(tickets[i], media[i][23:], final=True)
            offset = 0
            for i, block in enumerate(reader.decode_feed(feed)):
                self.assertEqual((block.presentation, block.substream_mask), (presentation, mask))
                self.assertEqual((block.sample_rate, block.output_sample, block.frames),
                                 (rate, offset, min(AU_FRAMES[rate], len(expected) - offset)))
                self.assertEqual((block.origin.decode_time, block.origin.duration),
                                 (ticks[i], ticks[i + 1] - ticks[i]))
                # Scale binary32 planes back to exact 24-bit integers in FBA order.
                actual = [tuple(x * (1 << 23) for x in row) for row in zip(*block.planes)]
                self.assertEqual(actual, expected[offset:offset + block.frames])
                offset += block.frames
            self.assertEqual(offset, len(expected))

    def check_stream(self, work, encoder, rate, channels, gain):
        rows = list(master(channels, AU_FRAMES[rate], gain))
        samples = b''.join(struct.pack(f'<{channels}i', *row) for row in rows)
        stream = subprocess.check_output([encoder, str(rate), str(channels), str(gain)], input=samples)
        if args.ffmpeg:
            self.assertTrue(reference(stream) == raw_order(rows), 'FFmpeg master mismatch')
        units = access_units(stream)
        if channels == 8:
            units = [include_third(unit) for unit in units]
        source, decoded = work / 'test.thd', work / 'out.pcm'
        source.write_bytes(b''.join(units))
        media = fragments(units, rate, channels)
        for p, name in enumerate(('two', 'six', 'eight')):
            with self.subTest(presentation=name):
                expected = [project(row, p, gain) for row in rows]
                subprocess.run([args.decode, '--presentation', str(p), source, decoded],
                               stdout=subprocess.DEVNULL, check=True)
                actual = decoded.read_bytes()
                decoded.unlink()
                self.assertTrue(actual == raw_order(expected), 's24le presentation mismatch')
                self.check_feed(media, name, rate, expected)

    def test_matrices(self):
        with tempfile.TemporaryDirectory() as root:
            work = Path(root)
            encoder = compile_encoder(args.checkout, work)
            for rate, channels, gain in product(AU_FRAMES, (6, 8), (0, 16384, 24191)):
                with self.subTest(rate=rate, channels=channels, gain=gain):
                    self.check_stream(work, encoder, rate, channels, gain)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('decode', type=Path)
    parser.add_argument('library', type=Path)
    parser.add_argument('checkout', type=Path)
    parser.add_argument('--ffmpeg', action='store_true', help='compare the unmodified stream with its integer master')
    args = parser.parse_args()
    preload_sanitizer(str(args.library))
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
    import ooa
    library = ooa.Library(str(args.library))
    unittest.main(argv=[__file__])
