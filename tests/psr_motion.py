# SPDX-License-Identifier: Apache-2.0
"""Check large PSR motion across block boundaries and random entry points."""
from argparse import ArgumentParser
from array import array
from contextlib import ExitStack
from dataclasses import replace
import math
from pathlib import Path
import sys
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import benchmark_psr as psr


def capture(lib, layout, case, size, start, duration, cycles=1):
    config = SimpleNamespace(frames=size, blocks=duration // size, cycles=cycles)
    planes = [array("f") for _ in range(psr.CHANNELS[layout])]
    panner = "psr-5.1" if layout == "5.1" else "psr-auto"
    with lib.renderer(layout, sample_rate=psr.RATE, point_panner=panner) as renderer:
        for index, frame in enumerate(psr.frames(lib, case, config)):
            with frame:
                if index * size < start:
                    continue
                block = renderer.process(frame)
                if (block.start_sample != index * size or block.sample_count != size or block.delay_samples
                        or len(block.planes) != len(planes) or any(block.planes[3])):
                    raise ValueError((layout, case, size, index, "clock, layout or LFE"))
                for plane, pcm in zip(planes, block.planes):
                    plane.extend(pcm)
    return planes


def controlled(scene):
    """Four objects with distinct controls and a mid-block fork into two paths."""
    from ooa import Speaker, scene as s

    a, b, c, d = scene.elements
    control = replace(b.point_controls, excluded=(Speaker(2, "centre", 0, (0, 0, 1)),))
    b = replace(b, point_controls=control, gain_smoothing=.94)
    if scene.start_sample == scene.sample_count:
        # Change the radius and spread on B only. B and D then turn together.
        n = scene.sample_count
        b = replace(b, point_geometry=s.PointGeometry(radii=(s.PointRadius(n // 4, n // 3, .5, 2.),)),
                    point_controls=replace(control, spreads=(s.PointSpread(0, n // 2, 354, 354),
                                                             s.PointSpread(n // 2, n, 120, 66))))
        turn = s.Update(b.id, "physical_linear", "update", n + 3 * n // 4, 2 * n,
                        s.Endpoint((1., 0., 0.), .4), s.Endpoint((0., 1., 0.), .7))
        path = scene.updates[0]
        shared = tuple(replace(u, end_sample=turn.begin_sample,
                               first=replace(u.first, position=path.first.position),
                               last=replace(u.last, position=path.last.position)) for u in scene.updates)
        scene = replace(scene, updates=shared + (turn, replace(turn, element_id=d.id)))
    return replace(scene, elements=(a, b, c, d))


def paused(scene):
    """Stagger four short excursions around a block of gain-only updates."""
    begin, n = scene.start_sample, scene.sample_count
    updates = []
    for i, path in enumerate(scene.updates):
        x, y, z = path.first.position
        held = replace(path.first, gain=.75)
        # The start and end positions agree even when an interior update moves.
        peak = replace(held, position=(x + (.002 if begin != n else 0.), y, z), gain=.4)
        rise, turn, fall = begin + 3 + i * 4, begin + n // 3, begin + 2 * n // 3 + i
        updates.append(replace(path, begin_sample=begin, end_sample=rise, last=held))
        updates.append(replace(path, activation="update", begin_sample=rise, end_sample=turn,
                               first=held, last=peak))
        updates.append(replace(path, activation="update", begin_sample=turn, end_sample=fall,
                               first=peak, last=path.first))
    return replace(scene, updates=tuple(updates),
                   elements=tuple(replace(e, gain_smoothing=.93) for e in scene.elements))


def stepped(scene):
    """Revisit shared directions with different gains, then move one of them."""
    begin, n = scene.start_sample, scene.sample_count
    points = [u.first.position for u in scene.updates]
    if begin == 2 * n:
        points[-1] = scene.updates[-1].last.position
    updates = []
    for i, path in enumerate(scene.updates):
        for j in range(8):
            t = begin + j * n // 8
            p = replace(path.first, position=points[(i + j % 2) % len(points)], gain=(i + j + 1) / 12)
            updates.append(replace(path, begin_sample=t, end_sample=t, first=p, last=p,
                                   activation="update" if j else "initial"))
    return replace(scene, updates=tuple(updates),
                   elements=tuple(replace(e, gain_smoothing=.93) for e in scene.elements))


def uneven(scene):
    """Rotate the longest excursion across tracks with partial final quads."""
    start, n = scene.start_sample, scene.sample_count
    runs = ((n, 2, 2, 2), (3, n-1, 7, 5), (10, 9, 6, n-3))[start // n]
    return replace(scene, updates=tuple(replace(path, begin_sample=start, end_sample=start + length - 1)
                                        for path, length in zip(scene.updates, runs)))


def check_mix(lib, layout, case):
    # Compare every sample to a sum of independently rendered stems. Keep
    # a separate renderer for each stem so their gain histories stay live.
    panner = "psr-5.1" if layout == "5.1" else "psr-auto"
    cfg = SimpleNamespace(frames=64 if case in ("uneven", "stepped") else 129, blocks=3)
    variants = {"controlled": ("four-interleaved", controlled), "paused": ("four-different", paused),
                "uneven": ("four-different", uneven), "stepped": ("four-different", stepped)}
    base, transform = variants.get(case, (case, None))
    with ExitStack() as stack:
        def renderer():
            return stack.enter_context(lib.renderer(layout, sample_rate=psr.RATE, point_panner=panner))

        mix = renderer()
        stems = [renderer() for _ in psr.MULTI[base]]
        peak_error = 0.
        for scene in psr.synthetic_cycle(base, cfg, 0):
            if transform:
                scene = transform(scene)
            actual = mix.process(scene)
            outputs = []
            for stem, element in zip(stems, scene.elements):
                single = replace(scene, elements=(element,), signal_ids=element.signal_ids,
                                 planes=(scene.plane(element.signal_ids[0]),),
                                 updates=tuple(u for u in scene.updates if u.element_id == element.id))
                block = stem.process(single)
                if not any(map(any, block.planes)):
                    raise ValueError((layout, case, scene.start_sample, element.id, "silent stem"))
                outputs.append(block.planes)
            for ch, plane in enumerate(actual.planes):
                for i, parts in enumerate(zip(*(planes[ch] for planes in outputs))):
                    error = abs(plane[i] - math.fsum(parts))
                    # One binary32 rounding allowance per addend, including cancellation.
                    if not error <= len(parts) * 2**-24 * sum(map(abs, parts)):
                        raise ValueError((layout, case, scene.start_sample + i, ch, plane[i], parts))
                    peak_error = max(peak_error, error)
    return peak_error


def check_rear_seam(lib):
    """A shared window must preserve the sign used to project each rear azimuth."""
    from ooa import scene as s

    n = 64
    scene = next(psr.synthetic_cycle("three-different", SimpleNamespace(frames=n, blocks=1), 0))
    a, b, c = scene.updates
    # These ramps start at -180 and +180 degrees. Set the first right gain
    # near a binary32 midpoint so a swapped projection can change the PCM.
    gain = 3.7658221625944668
    a = replace(a, first=s.Endpoint((0., -1., 0.), gain), last=s.Endpoint((.05, -1., .08), gain))
    b = replace(a, element_id=b.element_id, first=s.Endpoint((-0., -1., 0.), gain))
    controls = s.PointControls(True, spreads=(s.PointSpread(0, n, 354, 288),))
    elements = tuple(replace(e, point_controls=controls) for e in scene.elements)
    silence, signal = array("f", [0]) * n, array("f", [1]) * n
    mix = replace(scene, elements=elements, updates=(a, b, c), planes=(silence, signal, silence))
    solo = replace(scene, elements=(elements[1],), signal_ids=elements[1].signal_ids, updates=(b,), planes=(signal,))

    def render(frame):
        with lib.renderer("7.1.4", sample_rate=psr.RATE, point_panner="psr-auto") as renderer:
            return renderer.process(frame).planes

    if render(mix) != render(solo):
        raise ValueError("rear seam changed the audible track in a shared window")


def check_retry(lib, case, frames, *, deferred=False):
    import ctypes as C
    import ooa
    from ooa import scene as s

    cfg = SimpleNamespace(frames=frames, blocks=3)
    options = dict(sample_rate=psr.RATE, point_panner="psr-auto")
    with lib.renderer("7.1.4", **options) as renderer, lib.renderer("7.1.4", **options) as clean:
        for scene in psr.synthetic_cycle(case, cfg, 0):
            scene = replace(scene, elements=tuple(replace(e, gain_smoothing=.95) for e in scene.elements))
            n = scene.sample_count
            if scene.start_sample == n:
                # The first object's error takes precedence even though it
                # reaches the listener after the second one.
                a, b, c, d = scene.updates
                if deferred:
                    # Four moving paths fill the first window. The second
                    # window is partially collected before the first error.
                    middle, last = n + n // 2, 2 * n - 1
                    zero = s.Endpoint((0., 0., 0.), 1.)
                    early = s.Update(b.element_id, "physical_linear", "update", middle, middle, zero, zero)
                    late = replace(early, element_id=a.element_id, begin_sample=last, end_sample=last)
                    rest = (replace(b, end_sample=middle), c, d, early)
                    attempts = (((replace(a, end_sample=last), *rest, late), a), ((a, *rest), b))
                else:
                    left, right = s.Endpoint((-1., 0., 0.), 1.), s.Endpoint((1., 0., 0.), 1.)
                    late = replace(a, first=left, last=right, begin_sample=n, end_sample=3 * n - 2)
                    early = replace(b, first=left, last=right, begin_sample=0, end_sample=2 * n)
                    attempts = [((first, early, replace(first, element_id=c.element_id),
                                  replace(early, element_id=d.element_id)), failed)
                                for first, failed in ((late, a), (a, b))]
                for updates, failed in attempts:
                    try:
                        renderer.process(replace(scene, updates=updates))
                    except ooa.Error as exc:
                        info = exc.diagnostic
                        if (exc.status_name != "unsupported" or info["stage"] != "scene_render" or info["sample"] != n
                                or (lib.abi >= (1, 90) and info["element"] != failed.element_id)):
                            raise ValueError(("error precedence", info)) from exc
                    else:
                        raise ValueError("accepted an undefined direction")
            actual = renderer.process(scene)
            expected = clean.process(scene)
            if actual.planes != expected.planes or actual.start_sample != scene.start_sample:
                raise ValueError(("history after retry", scene.start_sample))
            diagnostic = ooa.sized(ooa.DiagnosticStruct)
            status = ooa.render._call(lib, "renderer_diagnostic", renderer._live(), C.addressof(diagnostic))
            if status or diagnostic.status or diagnostic.element_known:
                raise ValueError(("stale element diagnostic", scene.start_sample))


def verify(lib):
    checks = samples = 0

    def compare(layout, case, duration, block, ranges):
        nonlocal checks, samples
        reference = capture(lib, layout, case, block, 0, duration)
        for size, start in ranges:
            # A fresh renderer at a non-zero sample has no cached direction.
            actual = capture(lib, layout, case, size, start, duration)
            for index, (plane, expected) in enumerate(zip(actual, reference)):
                if plane.tobytes() != expected[start:].tobytes():
                    raise ValueError((layout, case, size, start, index))
                samples += len(plane)
            checks += 1

    for layout in psr.CHANNELS:
        for case in ("wide-rectangle", "horizontal", "wide-arc-cap", "alternating", "paired", "paired-high", "polar-cap"):
            compare(layout, case, 2048, 256, ((64, 0), (32, 992), (128, 1664)))
        for case in psr.MULTI:
            compare(layout, case, 512, 256, ((64, 0), (32, 224)))
    # One-sample frames force scalar integration. Odd blocks change which
    # consecutive centres can share a face lookup, including after a seek.
    for layout in psr.CHANNELS:
        for case in ("wide-rectangle", "wide-arc-cap", "horizontal", "paired-high", "meridian", *psr.MULTI):
            # Seek across the small-block dispatch boundary on independent paths.
            size = 17 if case in psr.MULTI else 15
            compare(layout, case, 255, 255, ((1, 0), (size, 3 * size)))
    # Interleaved trajectories stay close enough for two distinct quads
    # per eight samples. Odd block sizes change grouping, tails and phase.
    for case in ("alternating", "paired"):
        compare("7.1.4", case, 2040, 1, ((17, 0), (255, 255)))
    # Exercise partial groups of one, two and three on each path. Compare
    # both the full run and a restart against one-sample serial processing.
    for case in ("wide-arc-cap", "three-different"):
        for size in (29, 30, 31):
            compare("7.1", case, size * 4, 1, ((size, 0), (size, size * 2)))
    # Cross two full power windows and a short tail in one frame. A
    # seven-sample reference forces serial integration on the same path.
    for case in ("alternating", "four-interleaved", "four-different"):
        compare("7.1.4", case, 539, 7, ((539, 0), (77, 77)))
    # Odd blocks above the batch threshold end inside a precomputed window
    # and start the next one mid-window, also after a seek. On every
    # platform with batching this compares helper-thread results with
    # serial integration on the caller.
    for case in ("wide-arc-cap", "two-crossing", "four-different"):
        compare("7.1.4", case, 1001, 7, ((77, 0), (91, 273), (143, 286)))
    # Running for longer must not slow down the path or reset its clock.
    for case in ("wide-rectangle", "horizontal", "wide-arc-cap", "alternating", "paired", "paired-high", *psr.MULTI):
        once = capture(lib, "7.1.4", case, 32, 0, 96)
        repeated = capture(lib, "7.1.4", case, 32, 0, 96, cycles=3)
        for index, (plane, expected) in enumerate(zip(repeated, once)):
            if plane.tobytes() != expected.tobytes() * 3:
                raise ValueError((case, "cycle", index))
            samples += len(plane)
        checks += 1
    print(f"{checks} PSR motion comparisons, {samples} identical channel samples")
    errors = [check_mix(lib, layout, case) for layout in psr.CHANNELS
              for case in (*psr.MULTI, "controlled", "paused", "uneven", "stepped")]
    print(f"{len(errors)} independent stem comparisons, maximum absolute mix error {max(errors):.9g}")
    check_rear_seam(lib)
    check_retry(lib, "four-interleaved", 257)
    # A partially collected short window must leave no stale powers
    # when the same frame is retried with four distinct trajectories.
    check_retry(lib, "four-different", 63)
    check_retry(lib, "four-different", 511, deferred=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--python-dir", type=Path, default=Path(__file__).resolve().parents[1] / "python")
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, str(args.python_dir))
    from ooa import Library

    verify(Library(args.library.resolve()))
