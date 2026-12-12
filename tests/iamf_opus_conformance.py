#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Renders libiamf's Opus conformance vectors (tests/corpus/iamf-conformance.json)
with the installed CLI and compares each with its iamf-tools reference by
libiamf's own rule for lossy codecs (tests/run_decode_and_psnr_test.py at the
pinned commit): written as 16-bit PCM, the PSNR of each channel against the
reference, peak 65535, averaged over the channels, must exceed 30 dB. The
reference renders come from the encoder's input, not from decoding the same
packets, so the rule bounds coding loss; the decoding itself is compared with
an independent decoder by ooa.iamf_opus_reference. The output must also have
the reference's length and channels and line up with it: the PSNR falls when
the output is shifted by one sample either way."""

import argparse
import math
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_audio import FloatWave, floats  # noqa: E402

# Input, reference, presentation, target.
CASES = [
    ("test_000020.iamf", "test_000020_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000023.iamf", "test_000023_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000024.iamf", "test_000024_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000035.iamf", "test_000035_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000212.iamf", "test_000212_rendered_id_42_sub_mix_0_layout_1.wav", 42, "2.0"),
    ("test_000216.iamf", "test_000216_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
]
MIN_PSNR_DB = 30.0
PEAK = 65535


def channels_of(path):
    with FloatWave(path) as wave:
        values = floats(wave.read(wave.frames))
        return [values[c::wave.channels] for c in range(wave.channels)]


def pcm16(value):
    return max(-32768, min(32767, round(value * 32768)))


def mean_psnr(output, reference, lag):
    """libiamf's average channel PSNR of the 16-bit output, shifted by lag samples."""
    total = 0.0
    for actual, expected in zip(output, reference):
        n = len(expected)
        squares = sum((pcm16(actual[i + lag]) - round(expected[i] * 32768)) ** 2
                      for i in range(max(0, -lag), min(n, n - lag)))
        mse = squares / n
        total += math.inf if mse == 0 else 10 * math.log10(PEAK ** 2 / mse)
    return total / len(reference)


def main(argv=None, cases=CASES, description=__doc__):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--corpus", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args(argv)
    args.work.mkdir(parents=True, exist_ok=True)
    failures = []
    print("input | reference | channels x samples | mean channel PSNR (dB) | shifted -1 / +1")
    for source, reference, presentation, target in cases:
        output = args.work / f"{source}-{presentation}-{target}.wav"
        subprocess.run([str(args.cli), "render", str(args.corpus / source), "--presentation", str(presentation),
                        "--target", target, "--output", str(output), "--overwrite"], check=True,
                       stdout=subprocess.DEVNULL)
        ours, theirs = channels_of(output), channels_of(args.corpus / reference)
        shape = (len(ours), len(ours[0])) == (len(theirs), len(theirs[0]))
        psnr = mean_psnr(ours, theirs, 0) if shape else -math.inf
        shifted = [mean_psnr(ours, theirs, lag) for lag in (-1, 1)] if shape else []
        print(f"{source} | {reference} | {len(ours)} x {len(ours[0])} | {psnr:.1f} | "
              + " / ".join(f"{value:.1f}" for value in shifted))
        if not shape or psnr <= MIN_PSNR_DB or any(value >= psnr for value in shifted):
            failures.append(source)
    for failure in failures:
        print(f"fails: {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
