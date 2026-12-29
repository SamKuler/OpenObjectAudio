# SPDX-License-Identifier: Apache-2.0
"""Compare DTS-UHD output with independent unit-sphere and OOA extent calculations."""
import argparse
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from cli_tests import wav_payload, wave_with_fact
from fixtures.psr_reference import LAYOUTS, extent_gains, point_panner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import verify_audio  # noqa: E402


SPEAKERS = ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"]
FRAME = struct.Struct("<6f")


def azimuth(code):
    # TS 103 491 §7.8.11.28.3. DTS angles increase to the right.
    return {47: -110, 193: 110}.get(code, 1.5 * (code - 120))


def pan(code):
    angle = azimuth(code) % 360
    # TS 103 584 Table 3 and §7.3.12. Mask 0x1f has no extra horizontal
    # speakers. On a shared edge the third component of §6.5.3 is zero.
    # Solve the remaining two components by the sine rule and normalize.
    ring = [(0, 2), (30, 1), (110, 5), (250, 4), (330, 0), (360, 2)]
    for (start, i), (end, j) in zip(ring, ring[1:]):
        if start <= angle < end:
            a = math.sin(math.radians(end - angle))
            b = math.sin(math.radians(angle - start))
            norm = math.hypot(a, b)
            gains = [0.] * 6
            gains[i], gains[j] = a / norm, b / norm
            return gains


def auto_positions(layout):
    # Object 7 visits a grid in degrees. Object 11 uses the original
    # horizontal permutation plus an independent elevation cycle.
    gains = point_panner(layout)
    directions = (-180, -150, -135, -120, -110, -90, -60, -45, -30, -15,
                  0, 15, 30, 45, 60, 90, 110, 120, 135, 150)
    step = 0
    for el in (-82.5, -61.5, -45, -25.5, -1.5, 0, 1.5, 15, 30, 45, 61.5, 82.5):
        for az in directions:
            jump = azimuth((120 + 73 * step) % 240), ((37 * step) % 121 - 60) * 1.5
            yield gains(az, el), gains(*jump)
            step += 1


def extent_positions(layout):
    # Authored angles in degrees and normalized distances, independently
    # decoded from TS 103 491 §§7.8.11.28.2–7. The two objects have the
    # same parameters but different angular modes and smoothing.
    pan = point_panner(layout)
    front = [(-30, 0, r, r, 0, 0) for r in (0, 1 / 32, .5, 31 / 32, 1, 65 / 64, 2, 1025 / 64)]
    for point in (*front, (-30, 0, .5, 2, 0, 0),
                  (0, 0, 1, 1, 3, 0), (110, 15, 1, 1, 18, 0), (-110, -15, 1, 1, 0, 24),
                  (-180, 30, 1, 1, 66, 30), (-45, 82.5, .75, 1.25, 24, 90),
                  (45, -82.5, 1025 / 64, 2, 0, 228), (0, 90, 1, 1, 24, 72),
                  (0, -90, 1, 1, 24, 72), (166.5, 0, 1, 1, 360, 0),
                  (105, -13.5, 1, 1, 18, 360), (0, 0, 1, 1, 0, 0)):
        yield extent_gains(pan, *point, arc=False), extent_gains(pan, *point, arc=True)


def trajectories(positions, channels, sync):
    """Generate both isolated objects and their sum before float32 conversion."""
    frame = struct.Struct(f"<{channels}f")
    pcm = {name: bytearray() for name in ("7", "11", "mix")}
    # Closed form of TS 103 584 §5.2.4 for TS 103 491 §5.2.2.7 code 22.
    decay = [0.9978 ** n for n in range(1, 513)]
    previous = [0.] * channels
    for step, (immediate, target) in enumerate(positions):
        delta = [old - new for old, new in zip(previous, target)]
        for n, k in enumerate(decay):
            # Reconstruct the two authored ramps directly from the sample
            # clock. Only the ramps restart at sync, the objects persist.
            t = (step % sync) * 512 + n
            x = (9000 + t) / 32768 * (-1 if t & 2 else 1)
            y = (3000 + t) / 32768 * (-1 if t & 1 else 1)
            a = [x * g for g in immediate]
            b = [y * (g + k * d) for g, d in zip(target, delta)]
            pcm["7"].extend(frame.pack(*a))
            pcm["11"].extend(frame.pack(*b))
            pcm["mix"].extend(frame.pack(*(u + v for u, v in zip(a, b))))
        previous = [g + decay[-1] * d for g, d in zip(target, delta)]
    return pcm


def virtual():
    # At each virtual speaker only its fold-down column contributes.
    # TS 103 584 Tables 34 and 60 give the same upper and lower weights.
    near, far = 10 ** (-0.4576 / 20), 10 ** (-10 / 20)
    norm = math.hypot(near, far)
    positions = [(1, 0, 0, 0, 0, 0), (0, 1, 0, 0, 0, 0),
                 (0, 0, 0, 0, near / norm, far / norm), (0, 0, 0, 0, far / norm, near / norm)]
    pcm = bytearray()
    for gains in positions * 2:
        for n in range(512):
            x = (9000 + n) / 32768 * (-1 if n & 2 else 1)
            pcm.extend(FRAME.pack(*(x * g for g in gains)))
    return {"7": pcm}


def references(args):
    if args.extent or args.psr_auto:
        positions, stream = ((extent_positions, "psr-extent.dtsuhd") if args.extent else
                             (auto_positions, "psr-auto.dtsuhd"))
        for target, layout in LAYOUTS.items():
            if args.psr_auto and target == "5.1":
                continue
            yield target, list(layout), stream, trajectories(positions(layout), len(layout), sync=1)
    elif args.virtual:
        yield "5.1", SPEAKERS, "psr-virtual.dtsuhd", virtual()
    else:
        positions = ((pan(i), pan((120 + 73 * i) % 240)) for i in range(240))
        yield "5.1", SPEAKERS, "psr.dtsuhd", trajectories(positions, 6, sync=24)


def check_playout(host, root):
    # The CLI rendered the entire mix above. Verify every queued sample,
    # including periods spanning two AUs and a final partial period.
    stream = root / "psr-extent.dtsuhd"
    data = stream.read_bytes()
    for target, layout in LAYOUTS.items():
        pcm = wav_payload(root / "actual" / f"{target}-mix" / "output.wav")
        frames = len(pcm) // (4 * len(layout))
        reference = root / f"{target}.f32"
        reference.write_bytes(pcm)
        for period, depth in ((64, 1), (127, 3), (961, 16)):
            count = math.ceil(frames / period)
            # Even with depth=1 all the complete periods in the first
            # 512-frame AU must be ready. EOF can precede the threshold.
            primed = min(depth, count)
            low, high = max(primed, 512 // period), min(count, depth + math.ceil(512 / period))
            for source, length, stdin in ((stream, str(frames), None), ("-", "auto", data)):
                cmd = [host, source, target, length, str(period), str(depth), "--compare", reference]
                stats = json.loads(subprocess.check_output(cmd, input=stdin, timeout=30))
                if (stats["frames"] != frames or stats["access_units"] != frames // 512
                        or stats["periods"] != count or stats["primed"] != primed
                        or not low <= stats["ready_at_start"] <= high
                        or stats["underruns"] or stats["buffering_periods"] or stats["allocations_in_callback"] != 0):
                    raise SystemExit(f"PSR queue mismatch: {stats}")

        if target == "7.1.4":
            check_playout_errors(host, root, data, target, frames, pcm)


def check_playout_errors(host, root, data, target, frames, pcm):
    # A worker error has to release both a host waiting for the first AU
    # and a host that has already started consuming.
    for content, length in ((b"", "auto"), (data[:-1], "auto"), (data, str(frames + 1)), (data, str(frames - 1))):
        result = subprocess.run([host, "-", target, length, "127", "1"], input=content, capture_output=True, timeout=30)
        if result.returncode != 1 or result.stdout:
            raise SystemExit(f"PSR failed stream accepted or crashed: {result}")

    # Corrupt the first reference sample. With no EOF and less than a 4 KiB
    # input read available, the first AU must still reach the sink. Its
    # comparison failure must cancel the worker waiting for more bytes.
    reference = root / "mismatch.f32"
    reference.write_bytes(bytes([pcm[0] ^ 1]) + pcm[1:])
    cmd = [host, "-", target, "auto", "512", "1", "--compare", reference]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
        try:
            proc.stdin.write(data[:3072])
            proc.stdin.flush()
            if proc.wait(timeout=30) != 1 or proc.stdout.read():
                raise SystemExit("PSR worker failed to cancel at the first mismatch")
        finally:
            if proc.poll() is None:
                proc.kill()

    # The final partial period must consume the exact remaining byte count.
    for invalid in (pcm[:-1], pcm + bytes(1)):
        reference.write_bytes(invalid)
        result = subprocess.run([host, "-", target, "auto", "127", "1", "--compare", reference],
                                input=data, capture_output=True, timeout=30)
        if result.returncode != 1 or result.stdout:
            raise SystemExit("PSR reference length mismatch accepted or crashed")


def check(args, root):
    subprocess.run([args.fixture, root, "--psr"], check=True)
    cases = []
    for target, speakers, stream, signals in references(args):
        mode = args.panner
        if args.extent:
            mode = "psr-5.1" if target == "5.1" else "psr-auto"
        panner = ["--dts-panner", mode] if mode else []
        metadata = [{"type": "frame", "path": "render.delay_samples", "equals": 0}]
        if mode:
            metadata.append({"type": "input", "path": "dts_panner", "equals": mode})
        channels = len(speakers)
        size = channels * 4
        fmt = struct.pack("<HHIIHHH", 3, channels, 48000, 48000 * size, size, 32, 0)
        for name, pcm in signals.items():
            case_id = f"{target}-{name}" if args.psr_auto or args.extent else name
            frames = len(pcm) // size
            reference = root / f"reference-{case_id}.wav"
            reference.write_bytes(wave_with_fact(fmt, frames, pcm))
            selection = [] if name == "mix" else ["--dts-object", name]
            cases.append({
                "id": case_id, "input": {"path": stream},
                "command": ["render", "{input}", *selection, *panner, "--target", target, "-o", "{output}"],
                "segments": [{"sample_rate": 48000, "samples": frames, "speakers": speakers,
                              "reference": {"kind": "independent", "wav": reference.name},
                              "pcm": {"mode": "tolerance", "max_abs_error": 1e-6, "rms_error": 1e-7}}],
                "metadata": metadata,
            })
    manifest = root / "manifest.json"
    manifest.write_text(json.dumps({"schema_version": 1, "cases": cases}, indent=2), encoding="utf-8")
    report = verify_audio.run(manifest, [str(args.cli.resolve())], root / "actual")
    text = json.dumps(verify_audio.sanitize(report), indent=2)
    (root / "report.json").write_text(text, encoding="utf-8")
    if not report["ok"]:
        raise SystemExit(text)
    if args.playout:
        check_playout(args.playout, root)
    for case in report["cases"]:
        stats = case["segments"][0]["pcm"]
        print(case["id"], stats["compared_frames"], "frames, peak error", stats["max_abs_error"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--playout", type=Path, help="compare the period queue with --extent output")
    parser.add_argument("--keep", type=Path, help="new directory for streams, references and reports")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--psr-51", dest="panner", action="store_const", const="psr-5.1",
                      help="select the psr-5.1 DTS point panner")
    mode.add_argument("--psr-auto", dest="panner", action="store_const", const="psr-auto",
                      help="probe automatic virtual speakers on 7.1, 5.1.4 and 7.1.4")
    mode.add_argument("--extent", action="store_true",
                      help="check radial and angular extent on all four PSR layouts")
    parser.add_argument("--virtual", action="store_true",
                        help="probe the predefined virtual speakers instead of the horizontal grid")
    options = parser.parse_args()
    if options.playout and not options.extent:
        parser.error("--playout requires --extent")
    options.psr_auto = options.panner == "psr-auto"
    if (options.psr_auto or options.extent) and options.virtual:
        parser.error("--virtual selects the 5.1 probes")
    if options.keep:
        options.keep.mkdir(parents=True)
        check(options, options.keep.resolve())
    else:
        with tempfile.TemporaryDirectory() as work:
            check(options, Path(work).resolve())
