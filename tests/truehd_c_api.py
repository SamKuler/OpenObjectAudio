# SPDX-License-Identifier: Apache-2.0
"""Exercise a C11 host against synthetic FBA, with an optional CLI comparison."""
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from truehd_eight import pack
from truehd_fourth import THREE, audio_unit, evolution, fourth, minor, plain_block
from truehd_probe import MIXED
from truehd_matrix import rate_vector
from truehd_native_rate import motion96, speaker96, speaker96_rows
from truehd_render import points, timeline
from truehd_render_clock import levels, restated96, stream as clock_stream
from truehd_render_isf import oamd


def history96():
    # An odd restart wraps on AU 1. The final 79 source samples give
    # 40 output samples, matching the 8840-frame 48 kHz seek trajectory.
    origin = 65531
    data = bytearray(fourth(THREE, 0, rate=1, time=origin, values=levels(0), steps=(14,)*3,
                            extra=evolution(points('L', 'R', lfe=True, snap=True), 0)))
    lower = [plain_block([0]*n, size=80) for n in (2, 6, 8)]
    for au in range(1, 221):
        parts = lower + [plain_block(levels(au), size=80)]
        data += audio_unit(b'', parts, b'', origin + (au-1)*80, 1 if au == 220 else 0)
    return data


def high_band96():
    # One silent AU, then a 32 kHz cosine on the left. Every third sample
    # is a peak, including the last valid sample of the shortened final AU.
    data = bytearray(fourth(THREE, 0, rate=1, values=(0,)*3, steps=(14,)*3,
                            extra=evolution(points('L', snap=True), 0)))
    lower = [plain_block([0]*n, size=80) for n in (2, 6, 8)]
    signal = [0] * 80
    for start in range(0, 800, 80):
        block = [(96, -48, -48)[i % 3] for i in range(start, start + 80)]
        signal.extend(block)
        raw = ''.join(f'{x+128:08b}' for value in block for x in (0, value, 0))
        data += audio_unit(b'', lower + [pack('0' + raw + '1')], b'', start, int(start == 720))
    return data, [(v/512,) + (0.,)*11 for v in signal[:-1]]


def fixtures():
    # C, LFE, SR7300, two dynamic objects. All four substreams contribute.
    program = '0111' + '0001' + f'{6:010b}' + '010' + '00001'
    payload = oamd(program, [0] * 14, dynamic=2)
    yield 'mixed.oamd', payload
    for name, rate in (('mixed.thd', 0), ('mixed96.thd', 1)):
        yield name, fourth(MIXED, 3, rate=rate, assignment=[*range(1, 14), 0], extra=evolution(payload))

    # 80 + 80 + 17 samples. Rotate the three distinct columns and
    # wrap the restart clock on the second AU. Offsets stay as coded.
    left, right = points('L', snap=True), points(None, 'R', snap=True)
    yield 'left96.oamd', left
    yield 'right96.oamd', right
    start = 65520
    data = fourth(THREE, 0, rate=1, time=start, values=(64, -96, 32), steps=(14,)*3,
                  assignment=(1, 2, 0), extra=evolution(left, 61))
    data += minor(start//80 + 1, (64, -96, 33), size=80)
    data += minor(start//80 + 2, (64, -96, 34), size=80, pad=63, extra=evolution(right, 11))
    yield 'fourth96.thd', data
    yield 'speaker96.thd', speaker96()
    yield 'motion96.thd', motion96()
    yield 'offset96.thd', motion96((7, 11))
    # The first interval ends exactly at the second activation. The second
    # covers the padded final AU to 240. Offsets count from each AU start.
    # PCM: 7 + 148 = 80 + 11 + 64; metadata: 2*(7 + 76) = 80 + 2*11 + 64.
    yield 'pcm96.thd', motion96((7, 11), durations=(148, 149), ramp_ticks=8)
    yield 'metadata96.thd', motion96((7, 11), durations=(76, 69), ramp_ticks=8)
    yield 'duration96.thd', fourth(THREE, 0, rate=1, extra=evolution(points('L'), 0, duration=80))
    yield 'timeline.thd', timeline()
    yield 'high.thd', rate_vector(2, 160)[0]
    yield 'history.thd', clock_stream(8840)
    yield 'history96.thd', history96()
    yield 'external-pcm.thd', restated96('pcm')[0]
    yield 'external-metadata.thd', restated96('metadata-48k')[0]
    yield 'high-band96.thd', high_band96()[0]
    for rate, start in ((0, 5), (1, 11)):
        yield f'one{48 << rate}.thd', fourth(THREE, 0, rate=rate, time=start, pad=(40 << rate)-1,
                                            values=(0, 84, -44), steps=(14,)*3,
                                            extra=evolution(points('L', 'R', lfe=True, snap=True), 0))
    for name, aligned in [('untimed', None), ('aligned', True), ('unaligned', False)]:
        extra = evolution(points('L', snap=True), None, frame_aligned=aligned)
        yield f'{name}.thd', fourth(THREE, 0, values=(64, -96, 32), steps=(14,) * 3, extra=extra)
        yield f'{name}96.thd', fourth(THREE, 0, rate=1, values=(64, -96, 32), steps=(14,) * 3, extra=extra)


def check_speakers(raw, *, frames=353, au=40, first=55, second=87, steps=65):
    # Interruption preserves the gain reached immediately before the second event.
    if len(raw) != frames * 6 * 4:
        raise AssertionError(f'unexpected 5.1 byte count: {len(raw)}')
    for i, row in enumerate(struct.iter_unpack('=6f', raw)):
        incoming = min(1, max(0, i - second + 1) / steps)
        outgoing = min(steps, second - first, max(0, i - first + 1)) / steps * (1 - incoming)
        expected = (-96 / 512 * outgoing, (32 + i // au) / 512 * incoming, 0, 64 / 512 * outgoing, 0, 0)
        if any(not math.isclose(x, y, abs_tol=4e-8) for x, y in zip(row, expected)):
            raise AssertionError(f'frame {i}: {row} != {expected}')


def check_external(root):
    """Convolve the authored 7.1.4 samples directly, including the final FIR tap."""
    from fixtures.mix_resample import resample
    from fixtures.mpegh_directions import n3d

    directions = ((30, 0), (-30, 0), (0, 0), (0, -30), (90, 0), (-90, 0), (135, 0), (-135, 0),
                  (45, 45), (-45, 45), (135, 45), (-135, 45))

    def weights(azimuth, elevation, turn):
        # Cartesian harmonics in head coordinates, converted from N3D to SN3D.
        a, e = math.radians(azimuth - turn), math.radians(elevation)
        basis = n3d(math.cos(a)*math.cos(e), math.sin(a)*math.cos(e), math.sin(e))
        return [x / math.sqrt(2*math.isqrt(k) + 1) for k, x in enumerate(basis)]

    def compare(name, bed, delay=255):
        taps = 517
        expected = [[0., 0.] for _ in range(len(bed) + delay + taps - 1)]
        for t, row in enumerate(bed):
            if t % 32 == 0:
                # A 90-degree yaw in six 256-sample blocks, stepped every 32 frames.
                angle = 90 * min(1., (t + 32) / 1536)
                components = tuple(zip(*(weights(a, e, angle) for a, e in directions)))
            for k, column in enumerate(components):
                sample = sum(x*g for x, g in zip(row, column))
                expected[delay + t + (43*k) % taps][0] += sample * (k+1) / 32
                expected[delay + t + taps-1 - 31*k][1] -= sample * (k+1) / 64
        raw = (root / (name + '.pcm')).read_bytes()
        if len(raw) != 8 * len(expected):
            raise AssertionError(f'{name}: expected {len(expected)} stereo frames')
        error = max(abs(x - y) for pair, row in zip(struct.iter_unpack('=2f', raw), expected)
                    for x, y in zip(pair, row))
        print(f'{name}: {len(expected)} frames including delay and tail, max |difference| {error:.4g}')
        if not error < 1e-6:
            raise AssertionError(f'{name}: FIR mismatch {error}')

    compare('external48', [(84/512, -44/512) + (0.,) * 10])
    if (root / 'external48-auto.pcm').read_bytes() != (root / 'external48.pcm').read_bytes():
        raise AssertionError('48 kHz source changed when enabling optional 96 kHz decimation')
    compare('external-high-band96', high_band96()[1])
    pcm = restated96('pcm')[1]
    compare('external96', pcm)
    compare('external96-meta', restated96('metadata-48k')[1])
    compare('external-down', resample(pcm + [(0.,)*12], 96000, 48000), 295)


def run(host, renderer=None, *, example=None):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for name, data in fixtures():
            (root / name).write_bytes(data)
        subprocess.run([Path(host).resolve()], cwd=root, check=True)
        if (root / 'external48.pcm').exists():
            check_external(root)
        if example:
            # The installed sample must negotiate each rate extension independently.
            subprocess.run([example, root / 'fourth96.thd', 'signals'], check=True)
            subprocess.run([example, root / 'high.thd', 'base'], check=True)
        speakers = root / '5.1.pcm'
        if renderer or speakers.exists():
            check_speakers(speakers.read_bytes())
        comparisons = [('5.1', 'timeline', '5.1', ()), ('7.1.4', 'mixed', '7.1.4', ()),
                       ('binaural', 'timeline', 'binaural', ('--filters', 'oar-direct'))]
        native = root / 'speaker96.pcm'
        if native.exists():
            if list(struct.iter_unpack('=6f', native.read_bytes())) != speaker96_rows():
                raise AssertionError('96 kHz channel assignment or sample value differs')
            check_speakers((root / 'motion96.pcm').read_bytes(), frames=177, au=80,
                           first=32, second=144, steps=129)
            comparisons.extend([('5.1', name, name, ()) for name in ('speaker96', 'motion96')])
            # The same coded outer offsets count 7/11 or 14/22 PCM samples.
            # Internal offsets and ramps always count two PCM samples per tick.
            for clock, name, first, second in [('pcm', 'pcm96', 39, 155), ('metadata-48k', 'metadata96', 46, 166)]:
                for source, output, steps in [('offset96', 'offset-' + name, 129), (name, name, 17)]:
                    check_speakers((root / f'{output}.pcm').read_bytes(), frames=177, au=80,
                                   first=first, second=second, steps=steps)
                    comparisons.append(('5.1', source, output, ('--evolution-clock', clock)))
            if example:
                result = subprocess.run([example, root / 'speaker96.thd', '7.1.4'], check=True,
                                        stdout=subprocess.PIPE, text=True)
                rate, units, frames, channels, peak = result.stdout.split(',')
                counts = tuple(int(field.split()[0]) for field in (rate, units, frames, channels))
                if counts != (96000, 3, 177, 12) or float(peak.split()[-1]) != 96/512:
                    raise AssertionError(result.stdout)
        if renderer:
            for target, stream, name, options in comparisons:
                pcm = root / f'{name}.pcm'
                if pcm.exists():
                    reference = root / f'{name}.f32le'
                    subprocess.run([renderer, '--target', target, *options, root / f'{stream}.thd', reference],
                                   check=True)
                    samples = struct.iter_unpack('=f', pcm.read_bytes())
                    if b''.join(struct.pack('<f', x) for x, in samples) != reference.read_bytes():
                        raise AssertionError(f'C host and CLI differ for {stream} on {target}')


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument('host')
    parser.add_argument('renderer', nargs='?')
    parser.add_argument('--example')
    run(**vars(parser.parse_args()))
