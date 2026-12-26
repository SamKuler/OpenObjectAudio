# SPDX-License-Identifier: Apache-2.0
"""Optional offline fourth-presentation test with a local harlettizer checkout.

python3 -B tests/truehd_harlettizer.py build /path/to/harlettizer
Tested with https://github.com/harletty/harlettizer at b623e525b3c46d26386f00531bae0a17b3a6e842
(GPL-3.0-or-later). Only the standalone encoder links its Rust libraries.
"""
import argparse
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from cli_tests import wav_payload


FRAMES = 8017  # Both 40- and 80-sample access units end with 17 valid frames.


def compile_encoder(checkout, tmp):
    # Build only the three dependency-free crates, without a Cargo registry.
    rustc = ['rustc', '--edition=2024', '-O', '-L', tmp]
    for crate in ('hz-core', 'hz-meta', 'hz-mlp'):
        name = crate.replace('-', '_')
        source = checkout / 'crates' / crate / 'src/lib.rs'
        subprocess.run([*rustc, '--crate-name', name, '--crate-type=rlib', source],
                       cwd=tmp, check=True)
        rustc.extend(['--extern', f'{name}=lib{name}.rlib'])
    encoder = tmp / ('encode.exe' if os.name == 'nt' else 'encode')
    subprocess.run([*rustc, Path(__file__).with_suffix('.rs').resolve(), '-o', encoder],
                   cwd=tmp, check=True)
    return encoder


def steps(channels):
    # Keep both the sum and each source exactly representable in float32.
    # Sustained LFE and Obj1 expose a switch displaced by even one sample.
    for t in range(FRAMES):
        row = [45678, -123456] + [0] * (channels - 2)
        column = t % channels
        if column >= 2:
            row[column] = 1000 * column + t
        yield row


def tones(channels):
    # With the pinned encoder, these independent tones exercise IIR prediction.
    for t in range(FRAMES):
        yield [round(123456 * math.sin(t * (61 + 219 * c) * math.tau / 48000))
               for c in range(channels)]


def clicks(channels):
    for t in range(FRAMES):
        row = [0] * channels
        if t % 23 == 0:
            ch = (t // 23) % channels
            row[ch] = -98765 if ch % 2 else 23456
        yield row


def noise(channels):
    for t in range(FRAMES):
        row = []
        for ch in range(channels):
            v = (ch + 1) * 1234 + t * 9234
            mixed = ((v * 2654435761) ^ (v << 20)) & 0xffffffff
            row.append((mixed >> 15) - 65536)
        yield row


class FourthPresentation(unittest.TestCase):
    def test_round_trip(self):
        with tempfile.TemporaryDirectory() as tmp:
            encoder = compile_encoder(CHECKOUT, Path(tmp))
            for channels in (9, 12, 14, 16):
                for signal in (steps, tones, clicks, noise):
                    rows = list(signal(channels))
                    pcm = b''.join(struct.pack(f'<{channels}i', *row) for row in rows)
                    source = b''.join(v.to_bytes(3, 'little', signed=True) for row in rows for v in row)
                    for offset in (0, 7, 39):
                        name = f'{signal.__name__}-{channels}-{offset}'
                        with self.subTest(stream=name):
                            stream = Path(tmp) / f'{name}.thd'
                            stream.write_bytes(subprocess.check_output(
                                [encoder, str(channels), str(offset)], input=pcm))
                            self.check_stream(stream, source, rows, offset)

                    # Signal export at 96 kHz keeps the integer columns.
                    # The 16-bit encoder input is right-aligned in i32;
                    # the decoded s24le columns are left-aligned.
                    for depth in (16, 24):
                        name = f'{signal.__name__}-{channels}-96000-{depth}'
                        with self.subTest(stream=name):
                            stream = Path(tmp) / f'{name}.thd'
                            data, expected = pcm, source
                            if depth == 16:
                                values = [v >> 2 for row in rows for v in row]
                                data = struct.pack(f'<{len(values)}i', *values)
                                expected = b''.join((v << 8).to_bytes(3, 'little', signed=True) for v in values)
                            stream.write_bytes(subprocess.check_output(
                                [encoder, str(channels), '7', '96000', str(depth)], input=data))
                            self.check_columns(stream, expected)

    def check_columns(self, stream, expected):
        decoded = stream.with_suffix('.s24le')
        subprocess.run([BUILD / 'ooa_truehd_decode', '--presentation', '3', stream, decoded],
                       check=True)
        self.assertTrue(decoded.read_bytes() == expected, 'Fourth-presentation PCM differs')
        if args.reference:
            other = subprocess.check_output([args.reference, stream])
            self.assertTrue(other == expected, 'Independent fourth-presentation PCM differs')

    def check_stream(self, stream, source, rows, offset):
        records = subprocess.check_output([BUILD / 'ooa_truehd_probe', '--embedded-oamd', stream])
        records = [json.loads(line) for line in records.splitlines()]
        self.assertEqual(records[-1]['access_units'], 201)
        packets = [r for r in records if r['type'] == 'embedded_oamd']
        self.assertEqual([(r['output_sample'], r['sample_offset']) for r in packets],
                         [(t, offset or None) for t in range(0, FRAMES, 1520)])
        if offset:
            updates = [r['begin_sample'] for r in records if r['type'] == 'embedded_oamd_update']
            self.assertEqual(updates, list(range(offset, FRAMES, 1520)))
        self.check_columns(stream, source)

        rendered = stream.with_suffix('.f32le')
        command = [BUILD / 'ooa_truehd_render', '--target', '5.1']
        if offset == 0:
            strict = subprocess.run([*command, stream, rendered], capture_output=True, text=True)
            self.assertEqual(strict.returncode, 1, strict.stderr)
            self.assertIn('missing_oamd_offset', strict.stderr)
            self.assertFalse(rendered.exists())
            command.append('--assume-au-offset')
        subprocess.run([*command, stream, rendered], check=True)
        audio = rendered.read_bytes()
        self.assertEqual(len(audio), FRAMES * 24)
        for t, frame in enumerate(struct.iter_unpack('<6f', audio)):
            expected = [0] * 6
            if t >= offset:
                left = ((t - offset) // 1520) % 2
                expected[left] = sum(rows[t][1::2])
                expected[1 - left] = sum(rows[t][2::2])
                expected[3] = rows[t][0]
            self.assertEqual(frame, tuple(v / 2**23 for v in expected), f'frame {t}')
        if args.remux:
            for suffix in ('.mkv', '.mp4'):
                container = stream.with_suffix(suffix)
                subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', '-f', 'truehd', '-i', stream,
                                '-c:a', 'copy', '-strict', '-2', container], check=True)
                raw = Path(str(container) + '.s24le')
                subprocess.run([BUILD / 'ooa_truehd_decode', '--presentation', '3', container, raw], check=True)
                self.assertTrue(raw.read_bytes() == source, f'{suffix} changed the reconstructed signals')
                wave = Path(str(container) + '.wav')
                timing = ['--assume-au-offset'] if offset == 0 else []
                subprocess.run([BUILD / 'ooa', 'render', container, '--target', '5.1', *timing,
                                '--output', wave], check=True)
                self.assertTrue(wav_payload(wave) == audio, f'{suffix} changed the 5.1 mix')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('harlettizer', type=Path)
    parser.add_argument('--reference', help='external decoder accepting a file and emitting presentation 3 s24le')
    parser.add_argument('--remux', action='store_true',
                        help='also remux with local FFmpeg, check slots and render WAVE using the host CLI')
    args = parser.parse_args()
    BUILD = args.build.resolve()
    CHECKOUT = args.harlettizer.resolve()
    unittest.main(argv=[__file__])
