# SPDX-License-Identifier: Apache-2.0
"""Self-authored MPEG-H LC ACELP, TCX and FD/TD core sequences."""
import cmath
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from fixtures import mpegh_bed as bed
from fixtures.mpegh_fd import N, align, bits
from mpegh_mp4 import SYNC, TRIM, packet

# Absolute LPC endpoint 0, both residual codebooks Q0.
LPC = '00000000' '1111' '110' '110'


def config(channels, full=False):
    fields = bits(bed.config(channels, sequence='P' if channels == 2 else 'S'))
    # 32 kHz, 1024 samples, optional fullBandLpd.
    return align(fields[:8] + '00101' + fields[13:48] + str(int(full)) + fields[49:])


def acelp(index, energy=1):
    # Four ACELP blocks. Mode 0 carries four 5-bit pulse indices per subframe.
    data = '000' '00000' '0' '1' '0'  # Previous TD, no bass postfilter or FAC.
    for block in range(4):
        data += f'{energy:02b}'
        for sub in range(4):
            data += ('000110011' if sub % 2 == 0 else '100000') + '0'
            data += ''.join(f'{(sub + 3*track + block + index) % 32:05b}' for track in range(4))
            data += f'{36:07b}'
    return data + LPC + '0' + LPC + '11' + '000'


def tcx(index, line=20, gain=60, full=False, entry=False):
    # One TCX transform, one positive unit coefficient. Arithmetic words from
    # author_mpegh_fdp.magnitudes with zero history, length 1024 and ARITH_STOP.
    codes = {20: '11111100000011101', 29: '111111100101100010'}
    mode = '0' '000' '100' if full else '000' '11001' '0'
    data = mode + ('0' if entry else '1') + '0'  # Previous core, no FAC.
    data += f'{gain:07b}' + '0'  # No LTPF.
    if index:
        data += '01'  # No FDP, reset arithmetic.
    return data + codes[line] + '1' + LPC + ('0' + LPC if entry else '')


def sequence(*channels, full=False, switch=False, repeat=False, trims=None):
    count = len(channels)
    header = packet(1, config(count, full))
    data = SYNC + header
    for i in range(6):
        if repeat and i == 3:
            data += header
        if switch and i in (0, 5):
            frame = '1' + bed.audio_bits(count, 0, sequence='P' if count == 2 else 'S')
        else:
            frame = str(int(i == 0)) + '1' * count + ''.join(channel(i) for channel in channels)
        if trims and i in trims:
            data += packet(17, struct.pack('>H', trims[i]))
        data += packet(2, align(frame))
    return data


class TimeDomain(unittest.TestCase):
    def decode(self, data, channels=1, td=6, playback=False, remove=0, td_channel_frames=None):
        with tempfile.TemporaryDirectory() as root:
            src = Path(root) / 'in.mhas'
            dst = Path(root) / 'out.f32le'
            src.write_bytes(data)
            args = ['--output-48k'] if playback else []
            result = subprocess.run([TOOL, src, dst, *args], capture_output=True, text=True)
            if not channels:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(dst.exists())
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout)
            rate, samples = (48000, 1536) if playback else (32000, N)
            self.assertEqual(report['resampler_delay_samples'], 30 if playback else 0)
            if td_channel_frames is None:
                td_channel_frames = td*channels
            self.assertEqual((report['channels'], report['sample_rate'], report['frames'],
                              report['access_units'], report['td_access_units'], report['td_channel_frames']),
                             (channels, rate, samples*6 - remove, 6, td, td_channel_frames))
            pcm = list(struct.iter_unpack(f'<{channels}f', dst.read_bytes()))
            self.assertEqual(len(pcm), samples*6 - remove)
            return list(zip(*pcm))

    def test_core_gain(self):
        # An ACELP mean-energy step adds 12 dB. 28 TCX gain steps add 20 dB.
        for signal, louder, ratio in ((acelp, lambda i: acelp(i, 2), 10**0.6),
                                      (tcx, lambda i: tcx(i, gain=88), 10)):
            original, = self.decode(sequence(signal))
            scaled, = self.decode(sequence(louder))
            self.assertGreater(max(original), 1e-3)
            self.assertLess(min(original), -1e-3)
            self.assertLess(max(abs(ratio*a - b) for a, b in zip(original, scaled)), 2e-6)

    def test_pair_assignment_and_config_repeat(self):
        left, right = self.decode(sequence(acelp, tcx, repeat=True), 2)
        self.assertEqual(left, self.decode(sequence(acelp))[0])
        self.assertEqual(right, self.decode(sequence(tcx))[0])

    def test_tcx_lines(self):
        for full in (False, True):
            channels = self.decode(sequence(lambda i: tcx(i, full=full),
                                            lambda i: tcx(i, line=29, full=full), full=full), 2)
            for samples, wanted in zip(channels, (10, 15)):
                def magnitude(k):
                    return abs(sum(x * cmath.exp(-2j*math.pi*k*n/N) for n, x in enumerate(samples[-N:])))
                self.assertEqual(max(range(20), key=magnitude), wanted)

    def test_fd_tcx_fd(self):
        samples, = self.decode(sequence(lambda i: tcx(i, entry=i == 1), switch=True), td=4)
        initial = bed.synthesize(1, (0,))
        self.assertLess(max(abs(x - y) for x, (y,) in zip(samples, initial)), 1e-6)
        steady, = self.decode(sequence(tcx))
        self.assertEqual(samples[3*N:5*N], steady[3*N:5*N])
        self.assertGreater(max(map(abs, samples[-N:])), 0.02)

    def test_mixed_pair_modes(self):
        reference = bed.synthesize(1, (0, 1)*3)
        tcx_reference, = self.decode(sequence(tcx))
        for side in (0, 1):
            data = SYNC + packet(1, config(2))
            for i in range(6):
                fd = bed.audio_bits(1, i % 2)[1:]  # core_mode precedes both payloads.
                td = tcx(i % 2)
                frame = str(int(i % 2 == 0)) + ('01' + fd + td if side else '10' + td + fd)
                data += packet(2, align(frame))
            pcm = self.decode(data, 2, td_channel_frames=6)
            self.assertEqual(pcm[side], tcx_reference)
            self.assertLess(max(abs(x-y) for x, (y,) in zip(pcm[1-side], reference)), 1e-6)

    def test_resampler_delay(self):
        data = sequence(tcx)
        core, = self.decode(data)
        output, = self.decode(data, playback=True)
        # Compare only shared instants on the 32 and 48 kHz grids.
        def error(delay):
            return sum((a-b)**2 for a, b in zip(core[:-40:2], output[delay::3]))
        self.assertEqual(min(range(60), key=error), 30)

    def test_truncation_after_synthesis(self):
        for playback, length, head, tail in ((False, N, 64, 22), (True, 1536, 97, 34)):
            trims = {0: 0xa000 + (97 if playback else 96), 1: 0x8000 + 1536,
                     3: 0x0030, 5: 0x8000 + (34 if playback else 33)}
            original = self.decode(sequence(acelp, tcx), 2, playback=playback)
            clipped = self.decode(sequence(acelp, tcx, trims=trims), 2, playback=playback,
                                  remove=head + length + tail)
            for plane, kept in zip(original, clipped):
                self.assertEqual(plane[head:length] + plane[2*length:-tail], kept)
        self.decode(sequence(tcx, trims={0: 0xa061}), channels=0)
        self.decode(sequence(tcx, trims={0: 0x8601}), channels=0, playback=True)

    def test_failed_stream_leaves_no_pcm(self):
        data = sequence(tcx)
        for rejected in (data[:-1], data + packet(2, b'\x46'), data + TRIM,
                         data + packet(2, b'\x46', 2), data + packet(1, config(2)),
                         SYNC + packet(1, bed.config(1)) + packet(2, bed.frames(1)[0])):
            self.decode(rejected, channels=0)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
