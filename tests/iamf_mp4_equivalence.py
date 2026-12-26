#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare raw IA sequences with the standalone and fragmented iamf-tools files.

Each target must have the same WAVE bytes and unit timeline in both encodings.
The pinned Opus and AAC fragments start at the encoder delay and have a zero
length edit. Check the exact offset, edit and CLI mismatch report alongside
the normal zero-origin tracks and their sample groups.
"""

import argparse
import json
import subprocess
import sys
from pathlib import Path

# Vector, MP4 variants (standalone, fragmented), presentation, target,
# media_time, valid samples, roll distance. All clocks are 48 kHz.
CASES = [
    ("test_000409", "sf", 42, "2.0",         0, 240000, None),
    ("test_000409", "sf", 43, "2.0",         0, 240000, None),
    ("test_000818", "s",  42, "5.1.4",       0, 240000, None),
    ("test_000020", "s",  42, "2.0",       312,  24000, -4),
    ("test_000023", "f",  42, "2.0",       312,  24000, -16),
    ("test_000076", "sf", 42, "2.0",      2048,  24576, -1),
    ("test_000212", "s",  42, "2.0",       312, 240000, -4),
    ("test_000036", "sf", 42, "5.1",         0, 240000, None),
    ("test_000402", "sf", 42, "5.1",         0, 240000, None),
    ("test_000086", "sf", 42, "2.0",         0, 240000, None),
    ("test_000226", "sf", 42, "7.1.4",       0, 240000, None),
    ("test_000049", "sf", 42, "5.1",       312, 240000, -2),
    ("test_000087", "sf", 42, "5.1",       312, 240000, -4),
    ("test_000123", "sf", 42, "7.1.4",     312, 240000, -4),
    ("test_000123", "sf", 42, "binaural",  312, 240000, -4),
]
TIMELINE = ("unit", "start_sample", "sample_count", "codec_valid", "written")


def render(cli, source, presentation, target, output):
    subprocess.run([str(cli), "render", str(source), "--presentation", str(presentation), "--target", target,
                    "--output", str(output), "--overwrite"], check=True, stdout=subprocess.DEVNULL)
    return [json.loads(line) for line in Path(str(output) + ".jsonl").read_text(encoding="utf-8").splitlines()]


def same_timeline(raw_units, units):
    return len(units) == len(raw_units) and all(
        all(x[key] == y[key] for key in TIMELINE) for x, y in zip(raw_units, units))


def check_track(rows, units, *, fragmented, edits, roll, implied, offset, valid_range):
    track = next(r for r in rows if r["type"] == "container")
    summary = next(r for r in rows if r["type"] == "end")["container"]
    expected = {
        "fragmented": fragmented, "samples": len(units), "timescale": 48000, "movie_timescale": 48000,
        "edits": edits, "roll_distance": roll, "roll_samples": len(units) if roll is not None else 0,
        "roll_implied": implied,
    }
    if any(track[key] != value for key, value in expected.items()):
        raise ValueError(f"expected track {expected}, got {track}")
    # These fixtures have one contiguous valid range on a 48 kHz clock.
    # A zero-length fragment edit runs to the media endpoint. Its start,
    # like any explicit edit, is measured from the file's absolute origin.
    edit_consistent = None
    if edits:
        first, stop = (offset + value for value in valid_range)
        start, duration = edits[0]["media_time"], edits[0]["segment_duration"]
        end = stop if fragmented and not duration else start + duration
        edit_consistent = (start, end) == (first, stop)
    if (summary["timeline_mismatches"] != (len(units) if offset else 0)
            or summary["edit_consistent"] is not edit_consistent):
        raise ValueError(f"unexpected timing diagnostics: {summary}")
    for i, unit in enumerate(units):
        sample = unit["container"]
        end = unit["codec_valid"]["end"]
        duration = unit["sample_count"] if end is None else end
        actual = sample["sample"], sample["decode_time"], sample["duration"], sample["consistent"]
        if actual != (i, unit["start_sample"] + offset, duration, offset == 0):
            raise ValueError(f"unit {i}: unexpected container time or duration: {actual}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--corpus", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args(argv)
    args.work.mkdir(parents=True, exist_ok=True)
    failures = []
    print("mp4 | presentation | target | units | wave bytes equal | timeline equal | track timing and roll")
    for name, variants, presentation, target, trim, valid, roll in CASES:
        raw = args.corpus / f"{name}.iamf"
        reference = args.work / f"{raw.name}-{presentation}-{target}.wav"
        raw_rows = render(args.cli, raw, presentation, target, reference)
        raw_units = [r for r in raw_rows if r["type"] == "unit"]
        exported = next(r for r in raw_rows if r["type"] == "end")["exported_samples"]
        if exported != valid + (8191 if target == "binaural" else 0):
            raise ValueError(f"{raw.name}, {target}: unexpected output length {exported}")
        for variant in variants:
            mp4 = args.corpus / f"{name}_{variant}.mp4"
            wave = args.work / f"{mp4.name}-{presentation}-{target}.wav"
            rows = render(args.cli, mp4, presentation, target, wave)
            units = [r for r in rows if r["type"] == "unit"]
            same_wave = wave.read_bytes() == reference.read_bytes()
            timeline = same_timeline(raw_units, units)
            fragmented = variant == "f"
            edits = [{"media_time": trim, "segment_duration": 0 if fragmented else valid}] if trim else []
            try:
                check_track(rows, units, fragmented=fragmented, edits=edits, roll=roll,
                            implied=roll is not None, offset=trim if fragmented else 0,
                            valid_range=(trim, trim + valid))
            except ValueError as error:
                raise ValueError(f"{mp4.name}: {error}") from error
            print(f"{mp4.name} | {presentation} | {target} | {len(units)} | {same_wave} | {timeline} | ok")
            if not same_wave or not timeline or rows[0]["format"] != "iamf-mp4":
                failures.append(f"{mp4.name} presentation {presentation} {target}")
    for failure in failures:
        print(f"differs: {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
