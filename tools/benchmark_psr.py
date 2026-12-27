#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure offline PSR rendering, including Python output copies by default.

python3 -B tools/benchmark_psr.py --library build/libooa.so --reference old-sdk
python3 -B tools/benchmark_psr.py --library sdk --native --case alternating paired
python3 -B tools/benchmark_psr.py --library sdk --native --case four-different four-equator four-jump --frames 64 --blocks 32

Each case runs in a fresh process. A separate renderer warms up the first block.
Timings exclude setup, warm-up, frame creation and DTS decoding. Peak RSS includes
the Python host and retained output PCM. --native times the renderer_process
ctypes call, excluding output allocation and copying. It retains the ctypes
round trip and clock overhead. Neither mode measures a device callback.
In the concurrent trajectories each object has its own signal and gain.
The block budget applies to the complete mix. The JSON identifies shared
libraries by SHA-256, including libraries resolved from installed prefixes.
"""
import argparse
from array import array
from concurrent.futures import ProcessPoolExecutor
import hashlib
import json
import math
import multiprocessing
from pathlib import Path
import statistics
import sys
from time import perf_counter_ns, process_time_ns, thread_time_ns


RATE = 48000
CHANNELS = {"5.1": 6, "7.1": 8, "5.1.4": 10, "7.1.4": 12}
# A follows the wide-arc-cap path. B traverses it in reverse.
SWEEP = ((-.73, .52, -.31), (.39, .68, .62))
PATHS = {"A": SWEEP, "B": SWEEP[::-1],
         "C": ((.13, -.73, .69), (.66, -.82, -.39)),
         "D": ((-.61, -.33, -.17), (-.89, .39, .78)),
         "E": ((.65, .14, -.07), (.57, .58, .73))}
# Each letter selects a direction path. The first and last objects in
# four-return share a path but carry distinct signals and gain ramps.
MULTI = {"two-shared": "AA", "two-crossing": "AB", "three-different": "ACD",
         "four-interleaved": "ABAB", "four-return": "ACDA", "four-different": "ACDE",
         "four-equator": "ACDE", "four-jump": "ACDE"}
# Arc/cap mode, horizontal width, vertical height or aperture (degrees).
CASES = {
    "point": (False, 0, 0),
    "rectangle": (False, 54, 27),
    "wide-rectangle": (False, 354, 354),
    "arc": (True, 354, 0),
    "cap": (True, 0, 354),
    "wide-arc-cap": (True, 354, 354),
    **{case: (True, 354, 354) for case in MULTI},
    "alternating": (True, 354, 354),
    "paired": (True, 354, 354),
    "paired-high": (True, 150, 90),
    "horizontal": (True, 354, 354),
    "sphere": (True, 354, 360),
    "hold": (True, 354, 354),
    "two-holds": (True, 354, 354),
    "steps": (True, 354, 354),
    "gain": (True, 354, 354),
    "snap": (True, 354, 354),
    "meridian": (False, 24, 72),
    "polar-cap": (True, 72, 90),
    "controls": (True, 120, 66),
}


def frames(lib, case, args):
    if case.endswith(".dtsuhd"):
        with lib.dts_reader(presentation="uhd_objects") as reader:
            yield from reader.decode([(args.dts_dir / case).read_bytes()])
        return

    from ooa.render import create_native
    for cycle in range(args.cycles):
        for scene in synthetic_cycle(case, args, cycle * args.frames * args.blocks):
            yield create_native(lib, scene)


def equator_updates(paths, origin, start, count):
    """Stagger four moving sources across the horizon every 32 samples."""
    from ooa import scene as s

    # Use cycle-relative knots even when a seek or block splits a ramp.
    step = 16
    first = start - start % step
    for i, path in enumerate(paths):
        def endpoint(t):
            angle = i * math.pi / 2 + .31 + t * .0008
            height = .033 * math.sin(math.pi * (t - 5.25 - i * 6.5) / 32)
            return s.Endpoint((math.cos(angle), math.sin(angle), height), path.first.gain)

        for t in range(first, start + count, step):
            yield s.Update(path.element_id, "physical_linear", "initial" if t == first else "update",
                           origin + t, origin + t + step, endpoint(t), endpoint(t + step))


def jump_updates(paths, origin, start, count):
    """Move each source by a golden angle per sample, independent of the block boundaries."""
    from ooa import scene as s

    for track, path in enumerate(paths):
        for i in range(start, start + count):
            # Keep the orbit duration fixed across all block sizes and seeks.
            t = (i + track * 217) % 2048
            az = t * math.pi * (3 - math.sqrt(5))
            point = s.Endpoint((-math.sin(az), math.cos(az), .52 * math.sin((t + .125) * .47)), 1.)
            yield s.Update(path.element_id, "physical_linear", "initial" if i == start else "update",
                           origin + i, origin + i, point, point)


def synthetic_cycle(case, args, origin):
    from ooa import scene as s

    n = args.frames
    duration = n * args.blocks
    a, b = SWEEP
    if case == "horizontal":
        a, b = (-.73, .52, 0.), (.39, .68, 0.)
    if case in ("meridian", "polar-cap"):
        # Cross the zenith halfway through the ramp. Keep the original
        # endpoints in every frame, including the frame starting at the pole.
        a, b = (-.015625, .03125, 1.), (.015625, -.03125, 1.)
    first = s.Endpoint(a, .25 if case == "gain" else 1.)
    held = case in ("hold", "two-holds")
    last = s.Endpoint(a if held or case == "gain" else b, 1.)
    end = origin if held else origin + duration
    motion = s.Update(7, "physical_linear", "initial", origin, end, first, last)
    arc_cap, w, h = CASES[case]
    spreads = (s.PointSpread(0, n, w, h),)
    geometry = None
    if case == "controls":
        # Non-coincident spread and radius boundaries inside the moving ramp.
        spreads = (s.PointSpread(0, n // 3, w, h), s.PointSpread(n // 3, n, 48, 18))
        geometry = s.PointGeometry(radii=(s.PointRadius(n // 4, 3 * n // 4, .5, 2),))
    controls = s.PointControls(arc_cap, 90 if case == "snap" else 0, spreads=spreads)
    element = s.Element(7, "object", (1,), (), gain_smoothing=.9978 if case in ("gain", "steps", "controls") else 0,
                        point_controls=controls, point_geometry=geometry)
    elements, ids, motions = (element,), (1,), (motion,)
    if case == "two-holds":
        other = s.Endpoint(b, 1.)
        elements += (s.Element(11, "object", (2,), (), point_controls=controls),)
        ids += (2,)
        motions += (s.Update(11, "physical_linear", "initial", origin, origin, other, other),)
    if case in MULTI:
        for i, path in enumerate(MULTI[case][1:], 1):
            key = 7 + i * 4
            x, y = PATHS[path]
            elements += (s.Element(key, "object", (i + 1,), (), point_controls=controls),)
            ids += (i + 1,)
            motions += (s.Update(key, "physical_linear", "initial", origin, end,
                                 s.Endpoint(x, i / 4), s.Endpoint(y, 1 - i / 8)),)
    for start in range(0, duration, n):
        # Local indices repeat the input waveform and path at the same
        # speed. The renderer's frame and update times keep advancing.
        clock = origin + start
        frame_motions = motions
        if case == "four-equator":
            frame_motions = tuple(equator_updates(motions, origin, start, n))
        elif case == "four-jump":
            frame_motions = tuple(jump_updates(motions, origin, start, n))
        elif case == "steps":
            t = math.tau * (start // n) / args.blocks
            point = s.Endpoint((math.cos(t), math.sin(t), math.sin(3 * t)), 1.)
            frame_motions = (s.Update(7, "physical_linear", "initial", clock, clock, point, point),)
        if case in ("alternating", "paired", "paired-high"):
            # Two moving paths separated by 120 degrees. Advance both
            # continuously to avoid hitting the cache of held positions.
            stride = 1 if case == "alternating" else 2
            updates = []
            for i in range(start, start + n):
                t = math.tau * i / duration
                az = t + ((i // stride) % 2) * math.tau / 3
                if case == "paired-high":
                    position = (.6 * math.cos(az), .6 * math.sin(az), 1. + .2 * math.sin(t))
                else:
                    position = (math.cos(az), math.sin(az), .125 * math.sin(t))
                point = s.Endpoint(position, 1.)
                updates.append(s.Update(7, "physical_linear", "initial" if i == start else "update",
                                        origin + i, origin + i, point, point))
            frame_motions = tuple(updates)
        signals = tuple(array("f", ((i % period - period / 2) / divisor for i in range(start, start + n)))
                        for period, divisor in ((251, 256), (61, 128), (109, 256), (43, 128))[:len(ids)])
        yield s.SceneFrame(0, RATE, clock, n, (0, n), ids, signals, elements, frame_motions)


def peak_mib():
    if sys.platform in ("linux", "darwin"):
        import resource
        rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
        return rss / (1024 if sys.platform == "linux" else 1024 ** 2)
    return None


def measure(path, layout, case, args):
    sys.path.insert(0, str(args.python_dir))
    from ooa import Error, Library

    try:
        lib = Library.from_prefix(path) if path.is_dir() else Library(path.resolve())
        if not lib.can_render_psr_extent():
            raise RuntimeError(f"{path} requires ABI 1.56 or later with scene rendering")
        return render(lib, layout, case, args), lib.path
    except Error as exc:
        # The parent loading the results may have no ooa module on its path.
        raise RuntimeError(f"{path} {layout} {case}: {exc}") from None


def timed_process(renderer, frame, channels, native):
    times = None

    def timed(call, *args):
        nonlocal times
        cpu = process_time_ns()
        thread = thread_time_ns()
        start = perf_counter_ns()
        value = call(*args)
        times = perf_counter_ns() - start, thread_time_ns() - thread, process_time_ns() - cpu
        return value

    if native:
        from ooa.render import render_call

        # The warm-up bound the typed C entry. Reuse the wrapper's buffer
        # preparation and result handling on either side of the timer.
        lib = renderer.library
        process = lib._entry("renderer_process")
        block = render_call(lib, channels, frame.info().sample_count,
                            lambda buffer, result: timed(process, renderer._live(), frame.handle(lib), buffer, result),
                            lambda status: renderer._fail("renderer_process", status))
    else:
        block = timed(renderer.process, frame)
    return block, *times


def planar_digest(pcm, channels, blocks):
    """Hash complete channels in order, independent of frame boundaries."""
    data = memoryview(pcm)
    digest = hashlib.sha256()
    for channel in range(channels):
        for block in blocks:
            count = block["sample_count"]
            offset = block["start_sample"] * channels + channel * count
            digest.update(data[offset:offset + count])
    return digest.hexdigest()


def render(lib, layout, case, args):
    panner = "psr-5.1" if layout == "5.1" else "psr-auto"
    blocks = []
    over_budget = 0
    total_overrun = largest_overrun = 0
    late_run = longest_late_run = 0
    overrun_start = None
    overrun_cpu = None
    cpu_over_budget = 0
    pcm = array("f")
    samples = 0
    # reset() preserves direction powers. On a short motion that can
    # turn every sample in the first timed block into a cache hit.
    for frame in frames(lib, case, args):
        with frame, lib.renderer(layout, sample_rate=RATE, point_panner=panner) as warmup:
            start = perf_counter_ns()
            warmup.process(frame)
            cold_us = (perf_counter_ns() - start) / 1000
        break
    with lib.renderer(layout, sample_rate=RATE, point_panner=panner) as renderer:
        for frame in frames(lib, case, args):
            with frame:
                block, elapsed, thread_elapsed, cpu = timed_process(renderer, frame, CHANNELS[layout], args.native)
                if (block.start_sample != samples or block.sample_count != frame.info().sample_count
                        or len(block.planes) != CHANNELS[layout] or block.delay_samples or any(block.planes[3])):
                    raise RuntimeError(f"{layout} {case} at {samples}: unexpected clock, layout or LFE")
                # Use each output block's actual duration, including short DTS AUs.
                excess = elapsed * RATE - block.sample_count * 1_000_000_000
                thread_late = thread_elapsed * RATE > block.sample_count * 1_000_000_000
                blocks.append({"start_sample": samples, "sample_count": block.sample_count,
                               "wall_us": elapsed / 1000, "thread_us": thread_elapsed / 1000,
                               "cpu_us": cpu / 1000, "over_budget": excess > 0, "thread_over_budget": thread_late})
                cpu_over_budget += thread_late
                if excess > 0:
                    over_budget += 1
                    total_overrun += excess
                    late_run += 1
                    longest_late_run = max(longest_late_run, late_run)
                    if excess > largest_overrun:
                        largest_overrun = excess
                        overrun_start = block.start_sample
                        overrun_cpu = thread_elapsed / 1000
                else:
                    late_run = 0
                samples += block.sample_count
                for plane in block.planes:
                    pcm.extend(plane)
    if not any(pcm) or not all(map(math.isfinite, pcm)):
        raise RuntimeError(f"{layout} {case}: missing, silent or non-finite output")
    timings = [b["wall_us"] for b in blocks]
    thread = [b["thread_us"] for b in blocks]
    us = sum(timings)
    return {"abi": lib.abi, "blocks": len(blocks), "samples": samples, "warmup_block_us": cold_us,
            "median_block_us": statistics.median(timings), "max_block_us": max(timings),
            "p99_block_us": sorted(timings)[math.ceil(.99 * len(timings)) - 1],
            "over_budget_blocks": over_budget, "longest_over_budget_run": longest_late_run,
            "total_overrun_us": total_overrun / (RATE * 1000), "max_overrun_us": largest_overrun / (RATE * 1000),
            "max_overrun_start_sample": overrun_start, "max_overrun_thread_us": overrun_cpu,
            "thread_over_budget_blocks": cpu_over_budget, "max_thread_us": max(thread),
            "us_per_sample": us / samples, "cpu_us_per_sample": sum(b["cpu_us"] for b in blocks) / samples,
            "thread_us_per_sample": sum(thread) / samples,
            # Process CPU outside the calling thread: batch helpers, if any.
            "helper_us_per_sample": sum(b["cpu_us"] - b["thread_us"] for b in blocks) / samples,
            "max_cpu_us": max(b["cpu_us"] for b in blocks),
            "render_seconds_per_audio_second": us * RATE / (samples * 1e6),
            "host_peak_mib": peak_mib(), "pcm_sha256": hashlib.sha256(pcm).hexdigest(),
            "planar_pcm_sha256": planar_digest(pcm, CHANNELS[layout], blocks),
            **({"block_times": blocks} if args.native else {})}, pcm


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--library", type=Path, required=True, help="libooa shared library or SDK prefix")
    parser.add_argument("--reference", type=Path, help="reference shared library or SDK prefix")
    parser.add_argument("--native", action="store_true",
                        help="time the renderer_process ctypes call and report individual block times")
    parser.add_argument("--python-dir", type=Path, default=Path(__file__).resolve().parents[1] / "python")
    parser.add_argument("--layout", choices=CHANNELS, nargs="+", default=["7.1.4"])
    parser.add_argument("--case", choices=CASES, nargs="+", default=list(CASES))
    parser.add_argument("--frames", type=int, default=256, help="samples per synthetic block")
    parser.add_argument("--blocks", type=int, default=8, help="blocks per synthetic motion")
    parser.add_argument("--cycles", type=int, default=1,
                        help="repeat each synthetic motion at its original speed on one continuous timeline")
    parser.add_argument("--dts-dir", type=Path, help="also measure files from ooa_dts_host_fixture DIR --psr")
    args = parser.parse_args()
    if args.frames < 1 or args.blocks < 1 or args.cycles < 1:
        parser.error("--frames, --blocks and --cycles must be positive")
    if args.frames < 4 and "controls" in args.case:
        parser.error("the controls case needs at least 4 samples per block")
    if args.dts_dir:
        args.case.extend(("psr.dtsuhd", "psr-auto.dtsuhd", "psr-extent.dtsuhd"))

    libraries = {}

    def run(path, layout, case):
        with ProcessPoolExecutor(1, mp_context=multiprocessing.get_context("spawn")) as worker:
            result, binary = worker.submit(measure, path, layout, case, args).result()
        # Hash the loaded binary in the parent, outside the worker's peak RSS.
        if path not in libraries:
            libraries[path] = "sha256:" + hashlib.sha256(binary.read_bytes()).hexdigest()
        return result

    results = []
    for layout in args.layout:
        for case in args.case:
            row = {"layout": layout, "case": case}
            if args.reference:
                reference, expected = run(args.reference, layout, case)
                row["reference"] = reference
            actual, pcm = run(args.library, layout, case)
            row["library"] = actual
            if args.reference:
                if len(pcm) != len(expected) or actual["blocks"] != reference["blocks"]:
                    raise RuntimeError(f"{layout} {case}: output lengths differ")
                row["speedup"] = reference["us_per_sample"] / actual["us_per_sample"]
                row["bit_identical"] = reference["pcm_sha256"] == actual["pcm_sha256"]
                row["max_abs_delta"] = 0 if row["bit_identical"] else max(abs(a - b) for a, b in zip(pcm, expected))
                row["relative_rms_error"] = 0 if row["bit_identical"] else math.sqrt(
                    math.fsum((a - b) ** 2 for a, b in zip(pcm, expected)) / math.fsum(x * x for x in expected))
            results.append(row)
    print(json.dumps({"sample_rate": RATE, "timing": "ctypes.renderer_process" if args.native else "Renderer.process",
                      "synthetic_cycles": args.cycles, "library": libraries[args.library],
                      "reference": libraries.get(args.reference),
                      "results": results}, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
