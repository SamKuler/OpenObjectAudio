# SPDX-License-Identifier: Apache-2.0
"""Optional lossless PCM checks using the ffmpeg and ffprobe executables.

python3 -B tests/truehd_pcm.py build/ooa_truehd_decode [--channels 1 2 3 4 5 6] [--rates 44100 192000]
"""

import argparse
import json
import math
import subprocess
import tempfile
import unittest
from itertools import product
from pathlib import Path


LAYOUTS = {1: ('mono',), 2: ('stereo',), 3: ('2.1', '3.0'), 4: ('3.1', '4.0'),
           5: ('5.0(side)', '4.1'), 6: ('5.1(side)',)}
AU_FRAMES = {44100: 40, 48000: 40, 88200: 80, 96000: 80, 176400: 160, 192000: 160}
FFMPEG = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror']


# Always supply a complete first restart interval. With shorter inputs
# FFmpeg 9.1 can emit leading minor AUs or omit the first major sync.
def cases(size):
    # Signal, input frames, maximum restart interval in AUs.
    yield 'silence', 16 * size, 16
    yield 'impulses', 33 * size + 7, 8
    yield 'tones', 48 * size, 16
    yield 'correlated16', 63 * size + 13, 16
    yield 'one-frame-tail', 16 * size + 1, 16
    yield 'clock-wrap', 66641, 128


def sample(signal, frame, channel, rate):
    if signal == 'silence':
        return 0
    if signal == 'impulses':
        cycle, phase = divmod(frame, 161)
        if phase == 7 * channel:
            return -8388608 if (cycle + channel) % 2 else 8388607
        return 0
    if signal == 'one-frame-tail':
        return ((frame * 1571371 ^ channel * 392841) - 1234) % (1 << 24) - (1 << 23)
    if signal == 'correlated16':
        carrier = round(15000 * math.sin(math.tau * 443 * frame / rate))
        return carrier + channel * (frame % 97 - 48)
    # Independent tones in FL, FR, FC, LFE, SL, SR order for 5.1(side).
    hz = (443, 773, 181, 63, 991, 234)[channel]
    return round(0.4 * 8388607 * math.sin(math.tau * hz * frame / rate))


def encode(path, channels, signal, frames, interval, rate=48000, *, layout=None):
    width = 2 if signal == 'correlated16' else 3
    pcm = b''.join(sample(signal, i, c, rate).to_bytes(width, 'little', signed=True)
                   for i in range(frames) for c in range(channels))
    subprocess.run([*FFMPEG, '-f', f's{8 * width}le', '-ar', str(rate),
                    '-channel_layout', layout or LAYOUTS[channels][0], '-i', 'pipe:0',
                    '-c:a', 'truehd', '-strict', '-2', '-max_interval', str(interval),
                    '-f', 'truehd', path], input=pcm, check=True)
    if width == 2:
        return b''.join(b'\0' + pcm[i:i + 2] for i in range(0, len(pcm), 2))
    return pcm


class TruehdPcmTests(unittest.TestCase):
    def check_pcm(self, decoder, expected, actual, channels, rate):
        if expected == actual:
            return
        for offset, (a, b) in enumerate(zip(expected, actual)):
            if a != b:
                frame, channel = divmod(offset // 3, channels)
                start = offset - offset % 3
                want = int.from_bytes(expected[start:start + 3], 'little', signed=True)
                got = int.from_bytes(actual[start:start + 3], 'little', signed=True)
                self.fail(f'{decoder} AU {frame // AU_FRAMES[rate]}, frame {frame}, '
                          f'channel {channel}: expected {want}, got {got}')
        self.fail(f'{decoder} expected {len(expected)} bytes, got {len(actual)}')

    def compare(self, path, expected, channels, rate):
        reference = subprocess.check_output([
            *FFMPEG, '-err_detect', 'explode', '-f', 'truehd', '-i', path,
            '-f', 's24le', 'pipe:1'])
        self.check_pcm('FFmpeg round trip', expected, reference, channels, rate)
        output = path.with_suffix('.s24le')
        # Raw PCM has no header. Check the source format reported to its reader.
        summary = subprocess.check_output([EXE, path, output], text=True)
        reported = tuple(int(field.split()[0]) for field in summary.split(',')[:3])
        self.assertEqual(reported, (rate, channels, len(expected) // (channels * 3)))
        self.check_pcm('OOA', expected, output.read_bytes(), channels, rate)

    def test_lossless(self):
        layouts = [(n, layout) for n in CHANNELS for layout in LAYOUTS[n]]
        for rate, (channels, layout) in product(RATES, layouts):
            size = AU_FRAMES[rate]
            for signal, frames, interval in cases(size):
                with self.subTest(rate=rate, layout=layout, signal=signal), tempfile.TemporaryDirectory() as tmp:
                    path = Path(tmp) / 'input.thd'
                    expected = encode(path, channels, signal, frames, interval, rate, layout=layout)
                    info = json.loads(subprocess.check_output([
                        'ffprobe', '-v', 'error', '-f', 'truehd', '-show_entries',
                        'stream=sample_rate,channel_layout:packet=pos,flags', '-of', 'json', path]))
                    stream, = info['streams']
                    self.assertEqual(int(stream['sample_rate']), rate)
                    self.assertEqual(stream['channel_layout'], layout)
                    packets = info['packets']
                    self.assertEqual(len(packets), (frames + size - 1) // size)
                    restarts = [i for i, p in enumerate(packets) if 'K' in p['flags']]
                    self.assertEqual(restarts, list(range(0, len(packets), interval)))
                    self.compare(path, expected, channels, rate)
                    print(f'{rate} Hz {layout} {signal}: {len(packets)} AUs, '
                          f'major syncs={len(restarts)}, {frames} frames exact')
                    if signal == 'clock-wrap':
                        # Enter with no predictor history just before the 16-bit clock wraps.
                        index = max(i for i in restarts if i * size < 65536)
                        restart = Path(tmp) / 'restart.thd'
                        restart.write_bytes(path.read_bytes()[int(packets[index]['pos']):])
                        start = index * size
                        self.compare(restart, expected[start * channels * 3:], channels, rate)
                        print(f'{rate} Hz {layout} restart at frame {start}: {frames - start} frames exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('decoder', type=Path)
    parser.add_argument('--channels', nargs='+', type=int, choices=LAYOUTS, default=[2, 6])
    parser.add_argument('--rates', nargs='+', type=int, choices=AU_FRAMES, default=list(AU_FRAMES))
    args = parser.parse_args()
    EXE = args.decoder.resolve()
    CHANNELS = args.channels
    RATES = args.rates
    unittest.main(argv=[__file__])
