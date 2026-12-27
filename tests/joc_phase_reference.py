# SPDX-License-Identifier: Apache-2.0
"""Measure authored JOC rows against external E-AC-3 PCM without a QMF reference.

PYTHONPATH=python python3 -B tests/joc_phase_reference.py build/libooa.dylib --ffmpeg ffmpeg
"""
import argparse
import json
from pathlib import Path
import subprocess

import numpy as np
import ooa

from cli_tests import eac3_crc, programme_groups, put_bits


AU = 1536
SECTION = 12 * AU
# Encoded x, y and expected linear gain for each section.
GAINS = ((4, 0, 1.), (5, 6, 2.375), (3, 12, .6875), (4, 0, 1.))
SAMPLES = SECTION * len(GAINS)
FREQUENCIES = ((997, 7327, 12113), (1237, 6151, 10903))
ROW_GAIN = 3 * 820 / 4096  # coarse +3


def signal(rate):
    t = np.arange(SAMPLES - 256) * (2 * np.pi / rate)  # FFmpeg adds 256 samples
    front = [.18 * np.sin(f * t) for f in (365, 421, 597)]
    sides = [sum(a * np.sin(f * t) for a, f in zip((.175, .30, .19), row)) for row in FREQUENCIES]
    return np.column_stack(front + sides).astype("<f4").tobytes()


def attach(frame, template, index, config):
    # c_api_room's 43-byte EMDF contains two active bed feeds and a nine-byte
    # JOC payload starting at bit 245. Keep both one-band row descriptors.
    aux = bytearray(template[-47:-4])
    joc = 245
    x, y, _ = GAINS[index * AU // SECTION]
    put_bits(aux, joc, 3, config)
    put_bits(aux, joc + 12, 3, x)
    put_bits(aux, joc + 15, 5, y)
    put_bits(aux, joc + 20, 10, index + 1)
    matrix = joc + 30 + 2 * 8
    put_bits(aux, matrix, 26, 0)
    for column in (3, 4):  # Ls and Rs, one bit per zero, seven for +3
        put_bits(aux, matrix + column, 7, 0b1010100)
        matrix += 11
    result = bytearray(frame[:-2] + b"\0" + aux + template[-4:])
    if len(result) > 4096:
        raise ValueError("E-AC-3 syncframe exceeds frmsiz")
    put_bits(result, 21, 11, len(result) // 2 - 1)
    result[-2:] = eac3_crc(result).to_bytes(2, "big")
    return result


def decode(library, data, rate, intent, timing):
    with library.decoder(intent=intent) as decoder:
        info, *blocks = decoder.decode([data])
    delay, tail = timing
    assert (info.sample_rate, info.delay_samples, info.tail_samples) == (rate, delay, tail)
    clock = -delay
    for block in blocks:
        assert block.start_sample == clock
        clock += block.sample_count
    assert clock == SAMPLES + tail - delay
    pcm = np.concatenate([np.asarray(block.planes) for block in blocks], axis=1)
    assert pcm.shape == (2 if intent == "scene" else 5, SAMPLES + tail)
    return pcm[:, delay:delay + SAMPLES]


def measure(sides, rows, rate, shifted):
    # A whole-record Hilbert transform is an independent ideal quadrature
    # reference above the transition band. The direct control uses no FFT.
    envelope = np.repeat([gain for _, _, gain in GAINS], SECTION)
    edges = range(SECTION, SAMPLES, SECTION)
    for i in edges:
        envelope[i:i + 256] = np.linspace(envelope[i - 1], envelope[i], 256, endpoint=False)
    target = sides * envelope * ROW_GAIN
    if shifted:
        target = np.fft.irfft(-1j * np.fft.rfft(target))

    def worst_snr(begin, end):
        expected = target[:, begin:end]
        error = expected - rows[:, begin:end]
        return float(np.min(10 * np.log10(np.sum(expected**2, axis=1) / np.sum(error**2, axis=1))))

    # Synchronous detection on the middle eight AUs of each plateau. Check
    # complex gain directly against the decoded side, with no lag or level fit.
    normalized = []
    t = np.arange(SECTION - 4 * AU) * (-2j * np.pi / rate)
    window = np.hanning(len(t))
    for index, (_, _, gain) in enumerate(GAINS):
        begin = index * SECTION + 2 * AU
        region = slice(begin, begin + len(t))
        for side, frequencies in enumerate(FREQUENCIES):
            for f in frequencies:
                probe = window * np.exp(f * t)
                carrier = sides[side, region] @ probe
                assert 2 * abs(carrier) / window.sum() > .1, (rate, f)
                transfer = (rows[side, region] @ probe) / carrier
                normalized.append(transfer / (gain * ROW_GAIN * (-1j if shifted else 1)))

    return dict(interior_db=worst_snr(4096, -4096),
                transition_db=min(worst_snr(i - 512, i + 768) for i in edges),
                max_phase_error_deg=float(np.max(np.abs(np.angle(normalized, deg=True)))),
                max_gain_error=float(np.max(np.abs(np.abs(normalized) - 1))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    args = parser.parse_args()
    library = ooa.Library(args.library)
    template = Path(__file__).with_name("c_api_room.ec3").read_bytes()

    def run(payload, *options):
        return subprocess.check_output([args.ffmpeg, "-nostdin", "-v", "error", "-xerror", "-cpuflags", "0",
                                        *map(str, options), "pipe:1"], input=payload)

    def reference(payload, consistent):
        return run(payload, "-f", "eac3", "-cons_noisegen", consistent, "-drc_scale", 0, "-err_detect", "explode",
                   "-i", "pipe:0", "-f", "f32le")

    for rate in (32000, 44100):
        base = run(signal(rate), "-f", "f32le", "-ar", rate, "-channel_layout", "5.0(side)", "-i", "pipe:0",
                   "-c:a", "eac3", "-b:a", "640k", "-channel_coupling", 0, "-f", "eac3")
        groups = programme_groups(base)
        assert len(groups) * AU == SAMPLES
        original = reference(base, 0)
        for config in (0, 3):
            data = b"".join(attach(frame, template, i, config) for i, (frame,) in enumerate(groups))
            # Disable frame-derived noise seeds only for the payload-invariance
            # check. Compare both decoders with their actual per-frame seeds.
            assert reference(data, 0) == original
            pcm = np.frombuffer(reference(data, 1), dtype="<f4").reshape(-1, 5).T
            native = decode(library, data, rate, "base", (0, 0))
            timing = (1217, 2432) if config == 3 else (577, 1152)
            rows = decode(library, data, rate, "scene", timing)
            result = measure(pcm[3:], rows, rate, config == 3)
            result.update(rate=rate, config=config, base_peak_error=float(np.max(np.abs(pcm - native))))
            print(json.dumps(result, allow_nan=False))
            assert result["base_peak_error"] < 1e-6
            assert min(result["interior_db"], result["transition_db"]) > 70
            assert result["max_phase_error_deg"] < .01 and result["max_gain_error"] < .001


if __name__ == "__main__":
    main()
