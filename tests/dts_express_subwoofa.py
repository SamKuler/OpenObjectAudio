# SPDX-License-Identifier: Apache-2.0
"""Offline comparison of DTS Express from an external Subwoofa CLI with source PCM and FFmpeg."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import wave

import numpy as np


RATE = 48000
FRAMES = 4096
UNITS = 6
FIVE_ONE = ('L', 'R', 'Ls', 'Rs', 'C', 'LFE')
CASES = (
    ('1.0', ('C',), (96, 192)),
    ('2.0', ('L', 'R'), (96, 192, 384)),
    ('3.0', ('L', 'R', 'C'), (192, 256)),
    ('5.0', ('L', 'R', 'Ls', 'Rs', 'C'), (256, 512)),
    ('5.1', FIVE_ONE, (384, 768)),
)
PLAYBACK = {'L': 'FL', 'R': 'FR', 'C': 'FC', 'LFE': 'LFE', 'Ls': 'Ls', 'Rs': 'Rs'}


def write_signal(path, i):
    # Distinct dominant lines identify the planes. Two weaker lines exercise
    # the changing bandwidth at the same 48 kHz output clock.
    t = 2 * np.pi * np.arange(UNITS * FRAMES) / RATE
    x = 0.11 * np.sin((222, 477, 1002, 2977, 782, 61)[i] * t + 0.2 * i)
    if i < 5:
        x += 0.035 * np.cos((5900 + i * 705) * t)
        x += 0.019 * np.sin((15421 + i * 360) * t)
    data = (x * (1 << 23)).astype('<i4')
    with wave.open(str(path), 'wb') as output:
        output.setparams((1, 3, RATE, 0, 'NONE', ''))
        output.writeframes(data.view('u1').reshape(-1, 4)[:, :3].tobytes())
    return data / (1 << 23)


def peak_bins(pcm):
    return np.argmax(np.abs(np.fft.rfft(pcm * np.hanning(len(pcm))[:, None], axis=0)), axis=0)


def compare(args, work, layout, roles, rate, *, lfe_bits=None):
    path = work / 'source.dtshd'
    command = [args.encoder, 'encode', '--engine', 'native', '--threads', '1', '--dest', 'digital-delivery',
               '--stream', 'dts-express', '--sample-rate', str(RATE), '--bitrate', str(rate),
               '--layout', layout, '--output', path]
    inputs = {}
    for i, role in enumerate(roles):
        source = work / (role + '.wav')
        inputs[role] = write_signal(source, i)
        command.extend(['--input', f'{role}={source}'])
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
    order = [key for key in PLAYBACK if key in roles]
    original = np.column_stack([inputs[key] for key in order])
    decoded = work / 'decoded.f32'
    cmd = [args.streams, 'decode', 'dts-express', path]
    options = [] if lfe_bits is None else ['--lbr-lfe-bits', str(lfe_bits)]
    info = json.loads(subprocess.check_output([*cmd, decoded, *options]))
    assert info.get('lbr_lfe_bits_override') == lfe_bits
    assert info['speakers'] == [PLAYBACK[key] for key in order]
    assert (info['sample_rate'], info['access_units'], info['frames']) == (RATE, UNITS, len(original))
    native = np.fromfile(decoded, '<f4').reshape(original.shape).astype(float)
    assert np.array_equal(peak_bins(native), peak_bins(original)), (layout, rate)
    # Zero-lag correlation only applies to the main channels. LFE has an
    # independent, causal interpolation filter. Compare it directly below.
    main = [i for i, role in enumerate(order) if role != 'LFE']
    a, b = original[:, main], native[:, main]
    correlation = (a * b).sum(0) / np.sqrt((a * a).sum(0) * (b * b).sum(0))
    assert np.all(correlation > 0.90), (layout, rate, correlation)
    skipped = work / 'skip.f32'
    subprocess.run([*cmd, skipped, *options, '--preroll', '3'], check=True, stdout=subprocess.DEVNULL)
    assert skipped.read_bytes() == decoded.read_bytes()[3 * FRAMES * len(roles) * 4:]
    pcm = subprocess.check_output([args.ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-threads', '1',
                                   '-i', path, '-f', 'f32le', '-'])
    independent = np.frombuffer(pcm, '<f4').reshape(original.shape).astype(float)
    snr = 10 * np.log10((independent ** 2).sum(0) / ((independent - native) ** 2).sum(0))
    if 'LFE' in order:
        assert snr[order.index('LFE')] > 50, snr
    return dict(layout=layout, kbps=rate, channels=info['speakers'], samples=native.size,
                lfe_bits_override=lfe_bits,
                main_correlation=correlation.tolist(), ffmpeg_snr_db=snr.tolist(),
                source_peak_bins=peak_bins(original).tolist(), ffmpeg_peak_bins=peak_bins(independent).tolist())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('--encoder', default='subwoofa')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    options = parser.parse_args()
    for name, channels, rates in CASES:
        for kbps in rates:
            with tempfile.TemporaryDirectory() as root:
                print(json.dumps(compare(options, Path(root), name, channels, kbps)), flush=True)
    # At 256 kb/s the ExSS header leaves the LBR payload below f87f512's
    # 256 kb/s transition. It writes narrow ADPCM with a 24-bit flag.
    with tempfile.TemporaryDirectory() as root:
        result = compare(options, Path(root), '5.1', FIVE_ONE, 256, lfe_bits=16)
        assert min(result['ffmpeg_snr_db']) > 40, result
        print(json.dumps(result))
