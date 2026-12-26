#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check iamf-tools 5.1 references and re-wrap seven vectors across fragment boundaries.

The pinned 5.1 references label the surround pair as back speakers (mask 0x3F).
Compare CLI surround identities, per-channel PCM errors, channel order and alignment.
For re-wrapping, use the standalone MP4 sample table and matching .textproto timing
at libiamf 63cafdd. Compare the raw sequence with plain and multi-fragment MP4
including edits, roll groups, unit times, written ranges and WAVE bytes."""

import argparse
import math
import struct
import sys
from pathlib import Path

from coded_mp4_fixture import MATRIX, box, full, words
from iamf_mp4_equivalence import check_track, render, same_timeline

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from verify_audio import FloatWave, floats  # noqa: E402

# Raw sequence, presentation, target, samples per frame, start and end trims,
# audio_roll_distance. Each vector has five seconds of valid audio at 48 kHz.
# Scalable: 000036 (LPCM, 512, stereo + 5.1),
# 000226 (LPCM, 1024, 5.1.2 + 7.1.4 with default demixing and output gain), 000049 (Opus, 2880,
# stereo + 5.1). Mixed: 000086 (LPCM, 64, first-order Ambisonics + 3.1.2/5.1.2),
# 000402 (LPCM, 1024, 5.1 + stereo), 000087 (Opus, 960, stereo/5.1 + stereo),
# 000123 (Opus, 960, 7.1.4 + third-order Ambisonics; binaural adds the filter tail).
CASES = [
    ("test_000036.iamf", 42, "5.1",      512,   0,  128,  0),
    ("test_000226.iamf", 42, "7.1.4",   1024,   0,  640,  0),
    ("test_000049.iamf", 42, "5.1",     2880, 312, 1608, -2),
    ("test_000086.iamf", 42, "2.0",       64,   0,    0,  0),
    ("test_000402.iamf", 42, "5.1",     1024,   0,  640,  0),
    ("test_000087.iamf", 42, "5.1",      960, 312,  648, -4),
    ("test_000123.iamf", 42, "binaural", 960, 312,  648, -4),
]
# Input, presentation, target, reference (iamf-tools, 16-bit). 000036 is a 512-sample
# scalable element (stereo + 5.1) trimmed at the end; 000402 mixes a 5.1 and a stereo
# element in 1024-sample units, trimmed at the end.
REFERENCES = [
    ("test_000036.iamf", 42, "5.1", "test_000036_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000036_s.mp4", 42, "5.1", "test_000036_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000036_f.mp4", 42, "5.1", "test_000036_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000402.iamf", 42, "5.1", "test_000402_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000402_s.mp4", 42, "5.1", "test_000402_rendered_id_42_sub_mix_0_layout_1.wav"),
    ("test_000402_f.mp4", 42, "5.1", "test_000402_rendered_id_42_sub_mix_0_layout_1.wav"),
]
MAX_ABS, RMS = 6.2e-5, 3e-5
TIMESCALE = 48000
VALID_SAMPLES = 5 * TIMESCALE
SURROUND = ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"]


def leb128(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def moov(descriptors, samples, roll, edit, *, fragmented, offsets=()):
    durations = [d for _, d, _ in samples]
    # The edit removes pre-skip from the presentation, while mdhd still includes it.
    presentation = 0 if fragmented else edit[0]
    media = 0 if fragmented else sum(durations)
    mvhd = full(b"mvhd", words(0, 0, TIMESCALE, presentation, 65536, 1 << 24) + bytes(8)
                + MATRIX + bytes(24) + words(2))
    tkhd = full(b"tkhd", words(0, 0, 1, 0, presentation) + bytes(12) + words(1 << 24) + MATRIX + bytes(8), 7)
    elst = full(b"elst", words(1, *edit, 65536))
    mdhd = full(b"mdhd", words(0, 0, TIMESCALE, media, 0x55C40000))
    hdlr = full(b"hdlr", bytes(4) + b"soun" + bytes(13))
    iacb = box(b"iacb", bytes([1]) + leb128(len(descriptors)) + descriptors)
    entry = struct.pack(">6xH8xHH4xI", 1, 0, 16, 0)
    stsd = full(b"stsd", words(1) + box(b"iamf", entry + iacb))
    if fragmented:
        tables = (full(b"stts", words(0)) + full(b"stsc", words(0)) + full(b"stsz", words(0, 0))
                  + full(b"stco", words(0)))
    else:
        runs = []
        for d in durations:
            if runs and runs[-1][1] == d:
                runs[-1][0] += 1
            else:
                runs.append([1, d])
        tables = (full(b"stts", words(len(runs)) + b"".join(words(n, d) for n, d in runs))
                  + full(b"stsc", words(1, 1, 1, 1))
                  + full(b"stsz", words(0, len(samples), *(len(s) for s, _, _ in samples)))
                  + full(b"stco", words(len(offsets), *offsets)))
    # Version 2, default group description 1 applies to all samples.
    group = full(b"sgpd", b"roll" + words(2, 1, 1) + struct.pack(">h", roll), 2 << 24)
    stbl = box(b"stbl", stsd + tables + group)
    dinf = box(b"dinf", full(b"dref", words(1) + full(b"url ", b"", 1)))
    minf = box(b"minf", full(b"smhd", bytes(4)) + dinf + stbl)
    trak = box(b"trak", tkhd + box(b"edts", elst) + box(b"mdia", mdhd + hdlr + minf))
    mvex = box(b"mvex", full(b"trex", words(1, 1, 0, 0, 0))) if fragmented else b""
    return box(b"moov", mvhd + trak + mvex)


FTYP = box(b"ftyp", b"iso6" + words(0) + b"iso6iamf")


def plain_file(descriptors, samples, roll, edit):
    # mdat first so chunk offsets are independent of the sample table size.
    offsets, at = [], len(FTYP) + 8
    for s, _, _ in samples:
        offsets.append(at)
        at += len(s)
    movie = moov(descriptors, samples, roll, edit, fragmented=False, offsets=offsets)
    return FTYP + box(b"mdat", b"".join(s for s, _, _ in samples)) + movie


def fragmented_file(descriptors, samples, roll, edit, sizes):
    out = bytearray(FTYP + moov(descriptors, samples, roll, edit, fragmented=True))
    first = 0
    for sequence, size in enumerate(sizes, 1):
        part = samples[first:first + size]
        track = full(b"tfhd", words(1), 0x20000) + full(b"tfdt", struct.pack(">Q", part[0][2]), 1 << 24)
        entries = b"".join(words(d, len(s)) for s, d, _ in part)

        def fragment(data_offset):
            trun = full(b"trun", words(len(part), data_offset) + entries, 0x301)
            return box(b"moof", full(b"mfhd", words(sequence)) + box(b"traf", track + trun))

        out += fragment(len(fragment(0)) + 8) + box(b"mdat", b"".join(s for s, _, _ in part))
        first += size
    return out


def layouts(n):
    """Fragment sizes: every sample, every seventh, all but the last unit, irregular."""
    irregular, total, step = [], 0, 1
    while total < n:
        irregular.append(min(step, n - total))
        total += irregular[-1]
        step = step % 5 + 1
    sevens = [7] * (n // 7) + ([n % 7] if n % 7 else [])
    last = [n - 1, 1] if n > 1 else [1]
    return {"every-sample": [1] * n, "every-7": sevens, "before-last": last, "irregular": irregular}


def child(data, name):
    """The pinned single-track files contain ordinary 32-bit boxes."""
    while data:
        size, kind = struct.unpack_from(">I4s", data)
        if not 8 <= size <= len(data):
            raise ValueError(f"invalid {kind!r} size {size}")
        if kind == name:
            return data[8:size]
        data = data[size:]
    raise ValueError(f"missing {name!r}")


def split(source, rows, frame, start_trim, end_trim, roll):
    """Read the encoder's sample sizes independently of the CLI's raw byte offsets."""
    raw = source.read_bytes()
    mp4 = memoryview(source.with_name(source.stem + "_s.mp4").read_bytes())
    table = mp4
    for kind in (b"moov", b"trak", b"mdia", b"minf", b"stbl", b"stsz"):
        table = child(table, kind)
    size, count = struct.unpack_from(">II", table, 4)
    if count * frame != start_trim + VALID_SAMPLES + end_trim:
        raise ValueError(f"{source}: unexpected sample count {count}")
    sizes = [size] * count if size else struct.unpack_from(f">{count}I", table, 12)
    # The encoder disables delimiters and stores the units contiguously in mdat.
    begin = len(raw) - sum(sizes)
    descriptors = raw[:begin]
    if raw[begin:] != child(mp4, b"mdat"):
        raise ValueError(f"{source}: raw and standalone sample bytes differ")
    codec = next(r for r in rows if r["type"] == "codec_config")
    units = [r for r in rows if r["type"] == "unit"]
    if (codec["samples_per_frame"], codec["roll_distance"], len(units)) != (frame, roll, count):
        raise ValueError(f"{source}: unexpected codec timing: {codec}, {len(units)} units")
    samples = []
    for i, (unit, length) in enumerate(zip(units, sizes)):
        start = start_trim if i == 0 else 0
        stop = frame - end_trim if i == count - 1 else frame
        valid = unit["codec_valid"]
        actual = (unit["source_byte_offset"], unit["start_sample"], unit["sample_count"],
                  valid["begin"] or 0, frame if valid["end"] is None else valid["end"])
        if actual != (begin, i * frame, frame, start, stop):
            raise ValueError(f"{source}, unit {i}: unexpected offset, time or trim: {actual}")
        samples.append((raw[begin:begin + length], stop, i * frame))
        begin += length
    return descriptors, samples


def channels_of(path):
    with FloatWave(path) as wave:
        if (wave.sample_rate, wave.channels, wave.frames) != (TIMESCALE, len(SURROUND), VALID_SAMPLES):
            raise ValueError(f"{path}: {wave.sample_rate} Hz, {wave.channels} x {wave.frames}")
        values = floats(wave.read(wave.frames))
        return [values[c::wave.channels] for c in range(wave.channels)]


def rms(a, b, lag=0):
    n = len(b)
    pairs = range(max(0, -lag), min(n, n - lag))
    return math.sqrt(sum((a[i + lag] - b[i]) ** 2 for i in pairs) / len(pairs))


def check_reference(cli, corpus, work, source, presentation, target, reference):
    output = work / f"{source}-{presentation}-{target}.wav"
    rows = render(cli, corpus / source, presentation, target, output)
    segment = next(r for r in rows if r["type"] == "segment")
    if [s["name"] for s in segment["speakers"]] != SURROUND:
        print(f"{source}: unexpected output speakers {segment['speakers']}", file=sys.stderr)
        return False
    ours, theirs = channels_of(output), channels_of(corpus / reference)
    peak = max(max(abs(x - y) for x, y in zip(a, b)) for a, b in zip(ours, theirs))
    # verify_audio uses the largest per-channel RMS, including for quiet speakers.
    errors = [rms(a, b) for a, b in zip(ours, theirs)]
    total = math.sqrt(sum(e ** 2 for e in errors) / len(errors))
    shifted = [math.sqrt(sum(rms(a, b, lag) ** 2 for a, b in zip(ours, theirs)) / len(ours)) for lag in (-1, 1)]
    # Each output channel against every reference channel: its own must fit best.
    order = [min(range(len(theirs)), key=lambda r: rms(a, theirs[r])) for a in ours]
    print(f"{source} | {reference} | {target} | {len(ours)} x {len(ours[0])} | {peak:.3g} | {max(errors):.3g} | {total:.3g} | "
          f"{shifted[0]:.3g} / {shifted[1]:.3g} | {order}")
    return (peak <= MAX_ABS and max(errors) <= RMS and all(v > total for v in shifted)
            and order == list(range(len(ours))))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--corpus", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args(argv)
    args.work.mkdir(parents=True, exist_ok=True)
    failures = []
    print("input | reference | target | channels x samples | max abs error | max channel rms | rms error | shifted -1 / +1 | "
          "best reference channel of each output channel")
    for source, presentation, target, reference in REFERENCES:
        if not check_reference(args.cli, args.corpus, args.work, source, presentation, target, reference):
            failures.append(f"{source} against {reference}")
    print("raw | presentation | target | units | samples per unit | file | wave bytes equal | timeline equal | "
          "timeline mismatches | edit consistent | roll distance")
    for raw_name, presentation, target, frame, start_trim, end_trim, roll in CASES:
        raw = args.corpus / raw_name
        reference = args.work / f"{raw_name}-{presentation}-{target}.wav"
        raw_rows = render(args.cli, raw, presentation, target, reference)
        descriptors, samples = split(raw, raw_rows, frame, start_trim, end_trim, roll)
        tail = 8191 if target == "binaural" else 0
        with FloatWave(reference) as wave:
            if (wave.sample_rate, wave.frames) != (TIMESCALE, VALID_SAMPLES + tail):
                raise ValueError(f"{reference}: {wave.sample_rate} Hz, {wave.frames} frames")
        edit = (VALID_SAMPLES, start_trim)
        raw_units = [r for r in raw_rows if r["type"] == "unit"]
        for name, sizes in {"plain": None, **layouts(len(samples))}.items():
            if sizes is None:
                data = plain_file(descriptors, samples, roll, edit)
            else:
                data = fragmented_file(descriptors, samples, roll, edit, sizes)
                name = f"fragments-{name}"
            mp4 = args.work / f"{raw_name}-{name}.mp4"
            mp4.write_bytes(data)
            wave = args.work / f"{raw_name}-{name}-{presentation}-{target}.wav"
            rows = render(args.cli, mp4, presentation, target, wave)
            units = [r for r in rows if r["type"] == "unit"]
            same_wave = wave.read_bytes() == reference.read_bytes()
            timeline = same_timeline(raw_units, units)
            container = next(r for r in rows if r["type"] == "container")
            end = next(r for r in rows if r["type"] == "end")["container"]
            print(f"{raw_name} | {presentation} | {target} | {len(units)} | {raw_units[0]['sample_count']} | {name} | "
                  f"{same_wave} | {timeline} | {end['timeline_mismatches']} | {end['edit_consistent']} | "
                  f"{container.get('roll_distance')}")
            check_track(rows, units, fragmented=sizes is not None, roll=roll, implied=False, offset=0,
                        valid_range=(start_trim, start_trim + VALID_SAMPLES),
                        edits=[{"media_time": start_trim, "segment_duration": VALID_SAMPLES}])
            if not same_wave or not timeline or rows[0]["format"] != "iamf-mp4":
                failures.append(f"{raw_name} {name}")
    for failure in failures:
        print(f"differs: {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
