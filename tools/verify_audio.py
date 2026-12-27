#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run declared ooa CLI cases and compare their WAVE output and sidecar metadata with references."""
from __future__ import annotations

import argparse
import array
import json
import math
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import corpus_manifest  # noqa: E402  (shared provenance checks)

TOOL_VERSION = "3"
SCHEMA_VERSION = 1
CHUNK_FRAMES = 1 << 15
PCM = 1
IEEE_FLOAT = 3
EXTENSIBLE = 0xFFFE
FLOAT_SUBFORMAT = bytes.fromhex("0300000000001000800000aa00389b71")
PCM_SUBFORMAT = bytes.fromhex("0100000000001000800000aa00389b71")
# regression: an earlier output of this implementation; independent: a separately
# encoded source or an independent computation; final_mix: another product's final
# output for one named target, whose conclusions hold only for that target.
REFERENCE_KINDS = ("regression", "independent", "final_mix")
SLOT_FIELDS = {"kind", "bed_instance", "bed_role", "isf_format", "isf_ring", "isf_number", "dynamic_ordinal"}
# WAVE_FORMAT_EXTENSIBLE channel-mask bits and the speaker names the ooa CLI reports for
# those positions. Channels take the set bits in increasing order.
MASK_SPEAKERS = {0x1: "front_left", 0x2: "front_right", 0x4: "centre", 0x8: "lfe", 0x10: "rear_left",
                 0x20: "rear_right", 0x40: "front_left_of_centre", 0x80: "front_right_of_centre",
                 0x100: "back_centre", 0x200: "side_left", 0x400: "side_right", 0x800: "top_centre",
                 0x1000: "top_front_left", 0x2000: "top_front_centre", 0x4000: "top_front_right",
                 0x8000: "top_rear_left", 0x10000: "top_rear_centre", 0x20000: "top_rear_right"}


class ManifestError(ValueError):
    pass


class WaveError(ValueError):
    pass


def sha256(path: Path) -> str:
    return corpus_manifest.fingerprint(path)[1]


class FloatWave:
    """Streams interleaved samples as float32 from a RIFF or RF64 WAVE file holding
    IEEE float32 or 16-, 24- or 32-bit integer PCM. Integer samples become
    value / 2^(bits-1), so a float equal to that value compares exactly."""

    def __init__(self, path: Path):
        self.path = path
        self.file = path.open("rb")
        try:
            self._parse()
        except Exception:
            self.file.close()
            raise

    def _parse(self) -> None:
        head = self.file.read(12)
        if len(head) != 12 or head[8:12] != b"WAVE" or head[:4] not in (b"RIFF", b"RF64"):
            raise WaveError("not a RIFF/RF64 WAVE file")
        rf64 = head[:4] == b"RF64"
        data_size_64 = None
        fmt = None
        while True:
            header = self.file.read(8)
            if len(header) < 8:
                raise WaveError("missing data chunk")
            tag, size = header[:4], int.from_bytes(header[4:], "little")
            if tag == b"ds64":
                body = self.file.read(size + size % 2)
                if len(body) < 16:
                    raise WaveError("truncated ds64 chunk")
                data_size_64 = int.from_bytes(body[8:16], "little")
            elif tag == b"fmt ":
                body = self.file.read(size + size % 2)
                if len(body) < 16:
                    raise WaveError("truncated fmt chunk")
                fmt = body[:size]
            elif tag == b"data":
                if fmt is None:
                    raise WaveError("data chunk precedes fmt chunk")
                if size == 0xFFFFFFFF and rf64:
                    if data_size_64 is None:
                        raise WaveError("RF64 data chunk without ds64 size")
                    size = data_size_64
                self.data_bytes = size
                break
            else:
                self.file.seek(size + size % 2, os.SEEK_CUR)
        tag = int.from_bytes(fmt[0:2], "little")
        self.channels = int.from_bytes(fmt[2:4], "little")
        self.sample_rate = int.from_bytes(fmt[4:8], "little")
        block_align = int.from_bytes(fmt[12:14], "little")
        bits = int.from_bytes(fmt[14:16], "little")
        self.channel_mask = None
        if tag == EXTENSIBLE:
            if len(fmt) < 40:
                raise WaveError("truncated WAVE_FORMAT_EXTENSIBLE header")
            self.channel_mask = int.from_bytes(fmt[20:24], "little")
            if fmt[24:40] == FLOAT_SUBFORMAT:
                tag = IEEE_FLOAT
            elif fmt[24:40] == PCM_SUBFORMAT:
                tag = PCM
            else:
                raise WaveError("extensible WAVE subformat is neither IEEE float nor PCM")
        # The range an integer file can hold, as the float32 values read() returns.
        self.full_scale = None
        if tag == IEEE_FLOAT and bits == 32:
            self.sample_format = "float32"
        elif tag == PCM and bits in (16, 24, 32):
            self.sample_format = f"s{bits}"
            step = 2.0 ** (bits - 1)
            self.full_scale = (-1.0, array.array("f", [(step - 1) / step])[0])
        else:
            raise WaveError(f"WAVE format tag {tag} with {bits}-bit samples is not float32 or 16/24/32-bit PCM")
        self.sample_bytes = bits // 8
        if self.channels < 1 or block_align != self.sample_bytes * self.channels:
            raise WaveError("only interleaved WAVE files are supported")
        if self.data_bytes % block_align:
            raise WaveError("data chunk ends inside a sample frame")
        self.frames = self.data_bytes // block_align
        self.remaining = self.data_bytes
        self.data_start = self.file.tell()

    def seek(self, frame: int) -> None:
        """Seek to a sample frame within the WAVE data chunk."""
        if not 0 <= frame <= self.frames:
            raise WaveError("seek outside WAVE data")
        offset = frame * self.channels * self.sample_bytes
        self.file.seek(self.data_start + offset)
        self.remaining = self.data_bytes - offset

    def read(self, frames: int) -> bytes:
        """Up to frames frames as little-endian float32 bytes."""
        count = min(self.remaining, frames * self.sample_bytes * self.channels)
        data = self.file.read(count)
        if len(data) != count:
            raise WaveError("data chunk is shorter than its declared size")
        self.remaining -= count
        if self.sample_format == "float32":
            return data
        if self.sample_bytes == 3:
            data = b"".join(b"\0" + data[i:i + 3] for i in range(0, len(data), 3))
        integers = array.array("h" if self.sample_bytes == 2 else "i")
        integers.frombytes(data)
        if sys.byteorder != "little":
            integers.byteswap()
        scale = 1.0 / (32768.0 if self.sample_bytes == 2 else 2147483648.0)
        values = array.array("f", (v * scale for v in integers))
        if sys.byteorder != "little":
            values.byteswap()
        return values.tobytes()

    def close(self) -> None:
        self.file.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def mask_layout(wave: FloatWave) -> dict:
    """What a file's channel mask says about its channels. Speakers are listed for the
    leading channels when every set bit has a name and there are no more bits than
    channels; otherwise the mask declares nothing that can be checked."""
    mask = wave.channel_mask
    layout = {"channel_mask": mask, "speakers": None}
    if not mask:
        return layout
    bits = [1 << bit for bit in range(32) if mask >> bit & 1]
    if len(bits) <= wave.channels and all(bit in MASK_SPEAKERS for bit in bits):
        layout["speakers"] = [MASK_SPEAKERS[bit] for bit in bits]
    else:
        layout["uninterpretable"] = True
    return layout


def floats(data: bytes) -> array.array:
    values = array.array("f")
    values.frombytes(data)
    if sys.byteorder != "little":
        values.byteswap()
    return values


class ChannelStats:
    def __init__(self):
        self.max_abs = 0.0
        self.squares = 0.0
        self.compared = 0
        self.first_difference = None
        self.nonfinite_actual = 0
        self.nonfinite_reference = 0
        self.saturated = 0


def compare_pcm(actual: FloatWave, reference: FloatWave, mode: str,
                saturate: tuple[float, float] | None = None, reference_offset: int = 0) -> dict:
    """Compares the overlapping frames sample by sample in the original channel order.
    With saturate, output samples beyond that range are first limited to it, as
    writing them to the reference's integer format would; they are counted."""
    channels = min(actual.channels, reference.channels)
    stats = [ChannelStats() for _ in range(channels)]
    frame = 0
    exact_bytes = True

    def scan_extra(wave: FloatWave, values, attribute: str) -> None:
        """Count non-finite samples outside the comparison interval."""
        for index, value in enumerate(values):
            channel = index % wave.channels
            if channel < channels and not math.isfinite(value):
                setattr(stats[channel], attribute, getattr(stats[channel], attribute) + 1)

    def scan_rest(wave: FloatWave, tail, attribute: str) -> None:
        while True:
            scan_extra(wave, tail, attribute)
            data = wave.read(CHUNK_FRAMES)
            if not data:
                return
            tail = floats(data)

    remaining = reference_offset
    while remaining:
        count = min(remaining, CHUNK_FRAMES)
        scan_extra(reference, floats(reference.read(count)), "nonfinite_reference")
        remaining -= count

    while True:
        a_bytes, r_bytes = actual.read(CHUNK_FRAMES), reference.read(CHUNK_FRAMES)
        if not a_bytes or not r_bytes:
            scan_rest(actual, floats(a_bytes), "nonfinite_actual")
            scan_rest(reference, floats(r_bytes), "nonfinite_reference")
            break
        a_values, r_values = floats(a_bytes), floats(r_bytes)
        frames = min(len(a_values) // actual.channels, len(r_values) // reference.channels)
        same = actual.channels == reference.channels and a_bytes[:frames * 4 * channels] == r_bytes[:frames * 4 * channels]
        if not same:
            exact_bytes = False
        for channel, stat in enumerate(stats):
            a_channel = a_values[channel:frames * actual.channels:actual.channels]
            r_channel = r_values[channel:frames * reference.channels:reference.channels]
            for index, (a, r) in enumerate(zip(a_channel, r_channel)):
                if not math.isfinite(a):
                    stat.nonfinite_actual += 1
                if not math.isfinite(r):
                    stat.nonfinite_reference += 1
                if same:
                    continue
                if saturate is not None:
                    if a > saturate[1]:
                        a = saturate[1]
                        stat.saturated += 1
                    elif a < saturate[0]:
                        a = saturate[0]
                        stat.saturated += 1
                error = abs(a - r)
                if error != error:  # NaN on either side counts as an unbounded difference.
                    error = math.inf
                if error:
                    if stat.first_difference is None:
                        stat.first_difference = frame + index
                    if error > stat.max_abs:
                        stat.max_abs = error
                    stat.squares += error * error
            stat.compared += frames
        frame += frames
        if len(a_values) // actual.channels != len(r_values) // reference.channels:
            scan_rest(actual, a_values[frames * actual.channels:], "nonfinite_actual")
            scan_rest(reference, r_values[frames * reference.channels:], "nonfinite_reference")
            break
    per_channel = []
    for stat in stats:
        rms = math.sqrt(stat.squares / stat.compared) if stat.compared else 0.0
        per_channel.append({"max_abs_error": stat.max_abs, "rms_error": rms,
                            "first_difference_frame": stat.first_difference,
                            "nonfinite_actual": stat.nonfinite_actual,
                            "nonfinite_reference": stat.nonfinite_reference})
        if saturate is not None:
            per_channel[-1]["saturated_actual"] = stat.saturated
    # Identical means the same shape and the same bytes; two empty segments of one shape are identical.
    identical = (exact_bytes and actual.channels == reference.channels
                 and actual.frames == reference.frames - reference_offset)
    result = {"mode": mode, "compared_frames": frame, "bit_exact": identical,
              "max_abs_error": max((c["max_abs_error"] for c in per_channel), default=0.0),
              "rms_error": max((c["rms_error"] for c in per_channel), default=0.0),
              "per_channel": per_channel}
    if saturate is not None:
        result["saturated_to"] = list(saturate)
        result["saturated_actual"] = sum(stat.saturated for stat in stats)
    return result


def json_number(value):
    """Keeps reports valid JSON when an error is unbounded."""
    if isinstance(value, float) and not math.isfinite(value):
        return "inf" if value > 0 else ("-inf" if value < 0 else "nan")
    return value


def sanitize(value):
    if isinstance(value, dict):
        return {key: sanitize(item) for key, item in value.items()}
    if isinstance(value, list):
        return [sanitize(item) for item in value]
    return json_number(value)


def field(row: dict, path: str):
    value = row
    for part in path.split("."):
        if isinstance(value, list):
            if not part.isdigit() or int(part) >= len(value):
                raise KeyError(path)
            value = value[int(part)]
        elif isinstance(value, dict) and part in value:
            value = value[part]
        else:
            raise KeyError(path)
    return value


class Sidecar:
    """Reads the CLI JSONL report one row at a time and keeps only what checks need.

    A segment_end closes the open segment only when it names the same file; an end that
    names another file, or arrives with no segment open, is kept as an orphan.
    Single-output exports such as TrueHD and DTS ranges instead name no file
    and report exported_samples in the final end record."""

    def __init__(self, path: Path, checks: list[dict]):
        self.segments = []
        self.orphan_ends = []
        self.wave_names = {}
        self.metadata = [{"check": check, "seen": 0, "actual": None, "found": False} for check in checks]
        open_segment = None
        with path.open(encoding="utf-8") as rows:
            for line in rows:
                row = json.loads(line)
                kind = row.get("type")
                if kind == "input" and row.get("codec") == "truehd" and row.get("presentation") == 2:
                    # TrueHD --base keeps Ls/Rs in the ABI and writes the WAVE side pair.
                    self.wave_names = {"surround_left": "side_left", "surround_right": "side_right"}
                elif kind == "segment":
                    open_segment = {**row, "ended": False, "end_samples": None}
                    self.segments.append(open_segment)
                elif kind == "segment_end":
                    if open_segment is not None and row.get("file") == open_segment.get("file"):
                        open_segment.update(ended=True, end_samples=row.get("samples"))
                        open_segment = None
                    else:
                        self.orphan_ends.append({"file": row.get("file"), "samples": row.get("samples"),
                                                 "open_segment": open_segment.get("file") if open_segment else None})
                elif (kind == "end" and open_segment is not None and len(self.segments) == 1
                      and "file" not in open_segment and type(row.get("exported_samples")) is int):
                    open_segment.update(file=path.name.removesuffix(".jsonl"), ended=True,
                                        end_samples=row["exported_samples"])
                    open_segment = None
                for entry in self.metadata:
                    check = entry["check"]
                    if kind != check["type"]:
                        continue
                    if entry["seen"] == check.get("index", 0):
                        try:
                            entry["actual"] = field(row, check["path"])
                            entry["found"] = True
                        except KeyError:
                            pass
                    entry["seen"] += 1


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ManifestError(message)


def valid_file_source(source: object, path_key: str) -> bool:
    if not isinstance(source, dict) or (path_key in source) == ("asset" in source):
        return False
    value = source.get("asset", source.get(path_key))
    return isinstance(value, str) and bool(value.strip())


def valid_slots(slots: object) -> bool:
    return (isinstance(slots, list) and bool(slots)
            and all(isinstance(slot, dict) and slot.keys() == SLOT_FIELDS
                    and all(type(v) is int for v in slot.values()) for slot in slots))


def validate(document: object) -> list[dict]:
    require(isinstance(document, dict) and document.get("schema_version") == SCHEMA_VERSION,
            f"schema_version must be {SCHEMA_VERSION}")
    cases = document.get("cases")
    require(isinstance(cases, list) and cases, "cases must be a nonempty array")
    names = set()
    for case in cases:
        require(isinstance(case, dict), "each case must be an object")
        name = case.get("id")
        require(isinstance(name, str) and name and "/" not in name and "\\" not in name and name not in (".", ".."),
                "case id must be a nonempty file-name-safe string")
        require(name not in names, f"duplicate case id: {name}")
        names.add(name)
        command = case.get("command")
        require(isinstance(command, list) and command and all(isinstance(a, str) for a in command),
                f"{name}: command must be a nonempty array of strings")
        require(command.count("{output}") == 1, f"{name}: command must contain exactly one {{output}} argument")
        require(command.count("{input}") == 1, f"{name}: command must contain exactly one {{input}} argument")
        source = case.get("input")
        require(valid_file_source(source, "path"),
                f"{name}: input must name exactly one of path or asset")
        segments = case.get("segments")
        require(isinstance(segments, list) and segments, f"{name}: segments must be a nonempty array")
        for segment in segments:
            require(isinstance(segment, dict), f"{name}: each segment must be an object")
            for key in ("sample_rate", "samples"):
                require(type(segment.get(key)) is int and segment[key] >= 0, f"{name}: segment {key} must be an integer")
            speakers = segment.get("speakers")
            signal_ids = segment.get("signal_ids")
            if "slots" in segment:
                require(speakers is None and signal_ids is None and valid_slots(segment["slots"]),
                        f"{name}: slots must be a nonempty array of complete ooa_slot records, "
                        "separate from speakers and signal_ids")
            else:
                require(speakers is not None or signal_ids is not None,
                        f"{name}: each segment must declare speakers, signal_ids or slots")
            for label, values, kind in (("speakers", speakers, str), ("signal_ids", signal_ids, int)):
                require(values is None or (isinstance(values, list) and values
                                           and all(type(v) is kind for v in values)),
                        f"{name}: segment {label} must be a nonempty array")
            reference = segment.get("reference")
            require(valid_file_source(reference, "wav"),
                    f"{name}: segment reference must name exactly one of wav (a path) or asset (a corpus id)")
            require(reference.get("kind") in REFERENCE_KINDS,
                    f"{name}: reference kind must be one of {', '.join(REFERENCE_KINDS)}")
            target = reference.get("target")
            if reference["kind"] == "final_mix":
                require(isinstance(target, str) and target.strip(),
                        f"{name}: a final_mix reference must name its target output")
            else:
                require("target" not in reference, f"{name}: only a final_mix reference names a target output")
            require(type(reference.get("offset_frames", 0)) is int and reference.get("offset_frames", 0) >= 0,
                    f"{name}: reference offset_frames must be a nonnegative integer")
            pcm = segment.get("pcm")
            require(isinstance(pcm, dict) and pcm.get("mode") in ("exact", "tolerance"),
                    f"{name}: pcm mode must be exact or tolerance")
            if pcm["mode"] == "tolerance":
                limits = [pcm.get(key) for key in ("max_abs_error", "rms_error")]
                require(all(type(v) in (int, float) and 0 <= v <= sys.float_info.max for v in limits),
                        f"{name}: tolerance comparison needs explicit finite max_abs_error and rms_error")
            saturates = pcm.get("reference_saturates", False)
            require(type(saturates) is bool, f"{name}: reference_saturates must be true or false")
            require(not saturates or pcm["mode"] == "tolerance",
                    f"{name}: reference_saturates applies to tolerance comparisons")
        for check in case.get("metadata", []):
            require(isinstance(check, dict) and isinstance(check.get("type"), str)
                    and isinstance(check.get("path"), str) and "equals" in check,
                    f"{name}: metadata checks need type, path and equals")
            require(type(check.get("index", 0)) is int and check.get("index", 0) >= 0,
                    f"{name}: metadata index must be a nonnegative integer")
    return cases


def local_file(base: Path, relative: str) -> Path:
    path = Path(relative)
    return path if path.is_absolute() else base / path


def pin_file(source: dict, role: str, base: Path, work: Path, assets: dict) -> dict:
    """Pin each input and reference to its current bytes before running the case."""
    asset = None
    if "asset" in source:
        asset = assets.get(source["asset"])
        if asset is None:
            raise ManifestError(f"unknown corpus asset {source['asset']}")
        path = asset["path"]
    else:
        path = local_file(base, source["wav"]).resolve() if role == "reference" else local_file(base, source["path"])
    if role == "reference" and path.is_relative_to(work.resolve()):
        return {"path": path, "failure": "reference_inside_work"}
    if not path.is_file():
        return {"path": path, "failure": f"missing_{role}"}
    pinned = {"path": path, "sha256": sha256(path)}
    if asset is not None:
        pinned["asset"] = source["asset"]
        # An earlier case may have changed a file since the corpus check.
        if asset["status"] != "matched" or pinned["sha256"] != asset["sha256"]:
            pinned["failure"] = f"{role}_asset_mismatch"
        elif "capture" in asset:
            pinned["capture"] = asset["capture"]
    return pinned


def check_segment(expected: dict, produced: dict | None, directory: Path, pinned: dict, wave_names: dict) -> dict:
    result = {"file": produced.get("file") if produced else None,
              "reference": {"kind": expected["reference"]["kind"], "wav": expected["reference"].get("wav"),
                            "asset": expected["reference"].get("asset"), "pinned_sha256": pinned["sha256"],
                            "offset_frames": expected["reference"].get("offset_frames", 0)},
              "failures": []}
    failures = result["failures"]
    if "target" in expected["reference"]:
        result["reference"]["target"] = expected["reference"]["target"]
    if pinned.get("capture") is not None:
        result["reference"]["capture"] = pinned["capture"]
    if produced is None:
        failures.append("missing_segment")
        return result
    if not isinstance(produced.get("file"), str) or not produced["file"]:
        failures.append("sidecar_missing_file")
        return result
    output = directory / produced["file"]
    reference_path = pinned["path"]
    if "slots" in expected:
        order = produced.get("channel_order")
        result["slots"] = {"expected": expected["slots"], "actual": order}
        if not valid_slots(order) or order != expected["slots"]:
            failures.append("slot_identity")
    else:
        order = produced.get("speakers", produced.get("channel_order"))
        actual_speakers = [speaker.get("name") for speaker in order or []]
        result["speakers"] = {"expected": expected.get("speakers"), "actual": actual_speakers}
        if expected.get("speakers") is not None and actual_speakers != expected["speakers"]:
            failures.append("speaker_identity")
        result["signal_ids"] = {"expected": expected.get("signal_ids"), "actual": produced.get("signal_ids")}
        if expected.get("signal_ids") is not None and produced.get("signal_ids") != expected["signal_ids"]:
            failures.append("signal_identity")
    if not produced.get("ended"):
        failures.append("sidecar_missing_end")
    if not output.is_file():
        failures.append("missing_output")
        return result
    if not reference_path.is_file():
        failures.append("missing_reference")
        return result
    try:
        if os.path.samefile(output, reference_path):
            failures.append("reference_is_output")
            return result
        result["sha256"] = sha256(output)
        result["reference"]["sha256"] = sha256(reference_path)
        if result["reference"]["sha256"] != pinned["sha256"]:
            failures.append("reference_changed")
            return result
        with FloatWave(output) as actual, FloatWave(reference_path) as reference:
            # A declared offset drops the reference's leading frames, e.g. a decoder's
            # start delay recorded with the asset; it is reported, never inferred.
            offset = result["reference"]["offset_frames"]
            if offset > reference.frames:
                failures.append("reference_offset_out_of_range")
                return result
            aligned_frames = reference.frames - offset
            declared = len(expected.get("speakers") or expected.get("signal_ids") or expected["slots"])
            result["sample_rate"] = {"expected": expected["sample_rate"], "actual": actual.sample_rate,
                                     "reference": reference.sample_rate, "sidecar": produced.get("rate")}
            result["channels"] = {"expected": declared, "actual": actual.channels, "reference": reference.channels}
            result["sample_format"] = {"actual": actual.sample_format, "reference": reference.sample_format}
            result["samples"] = {"expected": expected["samples"], "actual": actual.frames,
                                 "reference": aligned_frames, "sidecar": produced.get("end_samples")}
            if actual.sample_rate != expected["sample_rate"] or reference.sample_rate != expected["sample_rate"]:
                failures.append("sample_rate")
            if produced.get("rate") != actual.sample_rate:
                failures.append("sidecar_sample_rate")
            if not actual.channels == reference.channels == declared == produced.get("channels"):
                failures.append("channel_count")
            if not actual.frames == aligned_frames == expected["samples"]:
                failures.append("sample_count")
            if produced.get("ended") and produced["end_samples"] != actual.frames:
                failures.append("sidecar_sample_count")
            # A channel mask that names speakers must agree with the declared order. Object
            # signals and files without a usable mask rely on the identities checked above.
            if expected.get("speakers") is not None:
                wave_order = [wave_names.get(s, s) for s in expected["speakers"]]
                layouts = {"expected": wave_order, "actual": mask_layout(actual), "reference": mask_layout(reference)}
                result["wave_speakers"] = layouts
                for side, failure in (("actual", "output_speaker_identity"),
                                      ("reference", "reference_speaker_identity")):
                    named = layouts[side]["speakers"]
                    if named is not None and named != wave_order[:len(named)]:
                        failures.append(failure)
            # A reference stored as integer PCM cannot hold values beyond full scale. When
            # the manifest says it was clipped there, the output is limited the same way.
            saturate = None
            if expected["pcm"].get("reference_saturates"):
                saturate = reference.full_scale
                if saturate is None:
                    failures.append("saturation_needs_integer_reference")
            pcm = compare_pcm(actual, reference, expected["pcm"]["mode"], saturate, offset)
    except WaveError as error:
        failures.append("invalid_wave")
        result["detail"] = str(error)
        return result
    except OSError as error:
        failures.append("io_error")
        result["detail"] = str(error)
        return result
    result["pcm"] = pcm
    if any(c["nonfinite_actual"] for c in pcm["per_channel"]):
        failures.append("nonfinite_output")
    if any(c["nonfinite_reference"] for c in pcm["per_channel"]):
        failures.append("nonfinite_reference")
    if expected["pcm"]["mode"] == "exact":
        if not pcm["bit_exact"]:
            failures.append("pcm_not_exact")
    else:
        pcm["limits"] = {key: expected["pcm"][key] for key in ("max_abs_error", "rms_error")}
        if pcm["max_abs_error"] > expected["pcm"]["max_abs_error"]:
            failures.append("max_abs_error")
        if pcm["rms_error"] > expected["pcm"]["rms_error"]:
            failures.append("rms_error")
    return result


def run_case(case: dict, command_prefix: list[str], base: Path, work: Path, assets: dict) -> dict:
    directory = work / case["id"]
    directory.mkdir(parents=True)
    output = directory / "output.wav"
    source = pin_file(case["input"], "input", base, work, assets)
    source["path"] = str(source["path"])
    arguments = [source["path"] if a == "{input}" else str(output) if a == "{output}" else a
                 for a in case["command"]]
    result = {"id": case["id"], "command": arguments, "input": source, "failures": []}
    if "failure" in source:
        result["failures"].append(source.pop("failure"))
    # References are pinned before the run, so this run's outputs can never serve as one.
    pinned = [pin_file(s["reference"], "reference", base, work, assets) for s in case["segments"]]
    problems = [{"segment": index, "reference": str(p["path"]), "failure": p["failure"]}
                for index, p in enumerate(pinned) if "failure" in p]
    if problems:
        result["failures"].extend(sorted({p["failure"] for p in problems}))
        result["reference_problems"] = problems
    if result["failures"]:
        result["status"] = "fail"
        return result
    call = subprocess.run([*command_prefix, *arguments], cwd=directory, capture_output=True)
    result["returncode"] = call.returncode
    if call.returncode != 0:
        result["failures"].append("process_failed")
        result["stderr"] = call.stderr.decode(errors="replace")[-4000:]
        result["status"] = "fail"
        return result
    sidecar_path = Path(str(output) + ".jsonl")
    if not sidecar_path.is_file():
        result["failures"].append("missing_sidecar")
        result["status"] = "fail"
        return result
    try:
        sidecar = Sidecar(sidecar_path, case.get("metadata", []))
    except (json.JSONDecodeError, UnicodeError, OSError) as error:
        result["failures"].append("invalid_sidecar")
        result["detail"] = str(error)
        result["status"] = "fail"
        return result
    expected = case["segments"]
    if len(sidecar.segments) != len(expected):
        result["failures"].append("segment_count")
    if sidecar.orphan_ends:
        result["failures"].append("sidecar_orphan_end")
        result["orphan_segment_ends"] = sidecar.orphan_ends
    result["segments"] = [check_segment(segment, sidecar.segments[i] if i < len(sidecar.segments) else None,
                                        directory, pinned[i], sidecar.wave_names)
                          for i, segment in enumerate(expected)]
    result["metadata"] = []
    for entry in sidecar.metadata:
        check = entry["check"]
        ok = entry["found"] and entry["actual"] == check["equals"]
        result["metadata"].append({"type": check["type"], "index": check.get("index", 0), "path": check["path"],
                                   "expected": check["equals"], "actual": entry["actual"],
                                   "found": entry["found"], "ok": ok})
        if not ok:
            result["failures"].append("metadata")
    failed = result["failures"] or any(s["failures"] for s in result["segments"])
    result["status"] = "fail" if failed else "pass"
    return result


def corpus_assets(document: dict, base: Path, root_override: Path | None = None) -> tuple[dict, dict | None]:
    corpus = document.get("corpus")
    if corpus is None:
        return {}, None
    require(isinstance(corpus, dict) and isinstance(corpus.get("manifest"), str) and isinstance(corpus.get("root"), str),
            "corpus must name manifest and root paths")
    manifest_path = local_file(base, corpus["manifest"])
    root = root_override or local_file(base, corpus["root"])
    provenance = json.loads(manifest_path.read_text(encoding="utf-8"))
    try:
        report = corpus_manifest.verify(provenance, root)
    except corpus_manifest.ManifestError as error:
        raise ManifestError(f"corpus manifest: {error}") from error
    assets = {asset["id"]: {**asset, "path": corpus_manifest.local_path(root, asset["path"]), "status": check["status"]}
              for asset, check in zip(provenance["assets"], report["assets"])}
    return assets, {"manifest": str(manifest_path), "sha256": sha256(manifest_path), **report}


def build_identity(command_prefix: list[str]) -> dict:
    identity = {"command": command_prefix}
    program = Path(command_prefix[-1])
    if program.is_file():
        identity["sha256"] = sha256(program)
    call = subprocess.run([*command_prefix, "capabilities"], capture_output=True, text=True)
    if call.returncode == 0 and call.stdout.strip():
        try:
            capabilities = json.loads(call.stdout.splitlines()[0])
            identity.update({key: capabilities.get(key) for key in
                             ("library_version", "abi_major", "abi_minor", "features", "native_render_profiles")})
        except json.JSONDecodeError:
            identity["capabilities_error"] = "unparseable output"
    else:
        identity["capabilities_error"] = call.stderr.strip()[-1000:] or f"exit {call.returncode}"
    return identity


def run(manifest_path: Path, command_prefix: list[str], work: Path, cases: list[str] | None = None,
        corpus_root: Path | None = None) -> dict:
    document = json.loads(manifest_path.read_text(encoding="utf-8"))
    selected = validate(document)
    if cases:
        missing = set(cases) - {case["id"] for case in selected}
        require(not missing, f"unknown case ids: {', '.join(sorted(missing))}")
        selected = [case for case in selected if case["id"] in cases]
    base = manifest_path.resolve().parent
    if work.exists() and any(work.iterdir()):
        raise ManifestError(f"work directory must be empty or absent: {work}")
    work.mkdir(parents=True, exist_ok=True)
    assets, corpus = corpus_assets(document, base, corpus_root)
    report = {"tool": "verify_audio", "tool_version": TOOL_VERSION, "schema_version": SCHEMA_VERSION,
              "manifest": {"path": str(manifest_path), "sha256": sha256(manifest_path)},
              "build": build_identity(command_prefix), "corpus": corpus,
              "configuration": {"chunk_frames": CHUNK_FRAMES, "work": str(work), "cases": [c["id"] for c in selected]}}
    results = [run_case(case, command_prefix, base, work, assets) for case in selected]
    report["cases"] = results
    corpus_ok = corpus is None or corpus["ok"]
    report["ok"] = corpus_ok and all(result["status"] == "pass" for result in results)
    declared = [s["reference"] for case in selected for s in case["segments"]]
    passed = [s["reference"] for case in results if not case["failures"]
              for s in case["segments"] if not s["failures"]]
    report["summary"] = {
        "passed": sum(r["status"] == "pass" for r in results),
        "failed": sum(r["status"] != "pass" for r in results),
        "by_reference_kind": {kind: sum(ref["kind"] == kind for ref in declared) for kind in REFERENCE_KINDS},
        "passed_by_reference_kind": {kind: sum(ref["kind"] == kind for ref in passed) for kind in REFERENCE_KINDS},
        # Agreement with a final mix says nothing beyond the outputs listed here.
        "final_mix_targets": sorted({ref["target"] for ref in declared if ref["kind"] == "final_mix"}),
    }
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="verification manifest (JSON)")
    parser.add_argument("--cli", type=Path, required=True, help="ooa executable")
    parser.add_argument("--work", type=Path, required=True, help="empty or new directory for case outputs")
    parser.add_argument("--report", type=Path, help="write the JSON report here instead of stdout")
    parser.add_argument("--case", action="append", help="run only the named case (repeatable)")
    parser.add_argument("--corpus-root", type=Path, help="corpus directory, instead of the manifest's corpus.root")
    args = parser.parse_args(argv)
    try:
        report = run(args.manifest, [str(args.cli.resolve())], args.work.resolve(), args.case,
                     args.corpus_root.resolve() if args.corpus_root else None)
    except (ManifestError, OSError, UnicodeError, json.JSONDecodeError) as error:
        print(json.dumps({"ok": False, "error": str(error)}, ensure_ascii=False), file=sys.stderr)
        return 2
    text = json.dumps(sanitize(report), ensure_ascii=False, indent=2) + "\n"
    if args.report:
        args.report.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
