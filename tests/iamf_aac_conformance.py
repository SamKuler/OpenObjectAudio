#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Renders libiamf's AAC-LC conformance vectors (tests/corpus/iamf-conformance.json)
with the installed CLI and compares each with its iamf-tools reference by
libiamf's rule for lossy codecs, as tests/iamf_opus_conformance.py does for Opus:
the mean channel PSNR of the 16-bit output exceeds 30 dB, the output has the
reference's length and channels, and shifting it by one sample either way
lowers the PSNR. iamf-tools encoded these streams with fdk-aac, whose encoder
delay the audio frames trim (2048 samples at the start), and rendered the
references from the encoder's input, so the rule bounds coding loss and checks
the trims against an encoder other than the one ooa.iamf_aac uses. The vectors
cover stereo with and without a trim at the end, raw IAMF and both MP4
layouts, a scalable stereo and 5.1 element at both layouts, first- and
third-order ambisonics, and an AAC element beside an LPCM one. test_000091,
which libiamf marks invalid for its audio_roll_distance of 0, is refused with
that reason and writes no file."""

import json
import subprocess
import sys
from pathlib import Path

from iamf_opus_conformance import main

# Input, reference, presentation, target.
CASES = [
    ("test_000076.iamf", "test_000076_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000076_s.mp4", "test_000076_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000076_f.mp4", "test_000076_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000090.iamf", "test_000090_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000092.iamf", "test_000092_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000092.iamf", "test_000092_rendered_id_42_sub_mix_0_layout_1.wav", 42, "5.1"),
    ("test_000093.iamf", "test_000093_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000094.iamf", "test_000094_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
    ("test_000848.iamf", "test_000848_rendered_id_42_sub_mix_0_layout_0.wav", 42, "2.0"),
]
INVALID = ("test_000091.iamf", "mp4a needs audio_roll_distance -1, the codec config gives 0")


def refused(argv):
    args = dict(zip(argv[::2], argv[1::2]))
    source, message = INVALID
    output = Path(args["--work"]) / f"{source}.wav"
    call = subprocess.run([args["--cli"], "render", str(Path(args["--corpus"]) / source), "--target", "2.0",
                           "--output", str(output), "--overwrite"], capture_output=True)
    lines = [json.loads(line) for line in call.stderr.splitlines() if line.startswith(b"{")]
    reason = lines[-1].get("message") if lines else None
    print(f"{source} | refused with exit {call.returncode}: {reason}")
    return call.returncode == 1 and reason == message and not output.exists()


if __name__ == "__main__":
    argv = sys.argv[1:]
    status = main(argv, CASES, __doc__)
    if not refused(argv):
        print(f"fails: {INVALID[0]} is not refused as expected", file=sys.stderr)
        status = 1
    sys.exit(status)
