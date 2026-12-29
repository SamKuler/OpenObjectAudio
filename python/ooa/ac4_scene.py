# SPDX-License-Identifier: Apache-2.0
"""OOA loudspeaker and headphone rendering of AC-4 beds, ISF and room points on a serial worker."""
from __future__ import annotations

from array import array
from collections import deque
from contextlib import ExitStack, closing
import ctypes as C
from dataclasses import astuple, dataclass, replace
from itertools import chain, groupby
from math import hypot, isclose, isfinite
from typing import Iterable, Iterator, Mapping, Sequence

from . import CapabilityError, Error, FEATURES, OK, unsigned
from .ac4 import Ac4Block, Ac4Interval, Anchor, ObjectUpdate, Screen, Width, Zone
from .render import LAYOUTS, RenderedBlock, Renderer
from .scene import ELEMENT_KINDS, AdmDirectSpeaker, Element, Endpoint, GainRamp, SceneFrame, SlotStruct, Update

_BED = ELEMENT_KINDS.index("oamd_bed")
_DYNAMIC = ELEMENT_KINDS.index("oamd_dynamic")


@dataclass(frozen=True)
class Ac4Screen:
    """Screen centre and size relative to the AC-4 room, TS 103 448 §5.1.2."""

    origin_x: float = 0.5
    origin_z: float = 0.0
    width_ratio: float = 1.0
    height_ratio: float = 1.0

    def __post_init__(self):
        if not (self.width_ratio > 0 and self.height_ratio > 0 and
                self.width_ratio / 2 <= self.origin_x <= 1 - self.width_ratio / 2 and
                abs(self.origin_z) + self.height_ratio <= 1):
            raise ValueError("AC-4 screen must have positive dimensions and fit in the room")

    def native(self) -> Screen:
        return Screen(self.origin_x, self.origin_z, self.width_ratio, self.height_ratio)


def _static_routes(library, layout: str, block: Ac4Block, speakers) -> dict[int, tuple[float, ...]]:
    if not block.slots:
        return {0: tuple(float(s.name == "lfe") for s in speakers)} if block.lfe_first else {}
    index, channels = LAYOUTS[layout]
    slots = (SlotStruct * len(block.slots))(*(SlotStruct(*astuple(s)) for s in block.slots))
    gains = (C.c_double * channels)()
    routes = {}
    for i, slot in enumerate(block.slots):
        if slot.kind == _DYNAMIC:
            continue
        status = library.call("ac4_slot_gains", index, slots, len(slots), i, gains, channels)
        if status != OK:
            raise Error("ac4_slot_gains", status)
        routes[i] = tuple(gains)
    return routes


def _zone_targets(library, layout: str, updates, screen: Screen | None):
    index, channels = LAYOUTS[layout]
    gains = (C.c_double * channels)()
    for u in updates:
        point = ObjectUpdate(u.signal_index, u.sample_offset, u.ramp_samples, u.active,
                             u.gain, u.priority, u.x, u.y, u.z)
        zone = Zone(u.zone_mask, u.elevation, u.snap)
        if u.screen_factor:
            operation = "ac4_anchor_gains"
            anchor = Anchor(u.screen_factor, u.depth_exponent, u.distance_factor)
            status = library.call(operation, index, C.byref(point), C.byref(zone), u.divergence,
                                  C.byref(Width(*u.width)), C.byref(anchor),
                                  C.byref(screen) if screen is not None else None, gains, channels)
        elif any(u.width):
            operation = "ac4_width_gains"
            status = library.call(operation, index, C.byref(point), C.byref(zone), u.divergence,
                                  C.byref(Width(*u.width)), gains, channels)
        elif u.divergence:
            operation = "ac4_divergence_gains"
            status = library.call(operation, index, C.byref(point), C.byref(zone), u.divergence, gains, channels)
        else:
            operation = "ac4_point_gains"
            status = library.call(operation, index, C.byref(point), C.byref(zone), gains, channels)
        if status != OK:
            raise Error(operation, status)
        # Match the float32 unit sample used by the earlier scene path.
        yield tuple(array("f", gains))


def _point_targets(panner: Renderer, block: Ac4Block, origin: int, updates) -> tuple[tuple[float, ...], ...]:
    # Render one unit sample per target on a separate clock. Each output
    # column is the full speaker-gain vector for that update, in bus order.
    motions = []
    for u in updates:
        if u.active and (u.zone_mask or not u.elevation or u.snap):
            raise CapabilityError("ac4_oamd_zones")
        # TS 103 190-2 §6.3.9.8.4: left to right, front to back, signed height.
        point = Endpoint((2 * u.x - 1, 1 - 2 * u.y, u.z), u.gain if u.active else 0.0)
        t = origin + len(motions)
        motions.append(Update(1, "adm_cartesian", "update" if motions else "initial", t, t, point, point, t, t))
    count = len(motions)
    if not count:
        return ()
    scene = SceneFrame(block.epoch, block.sample_rate, origin, count, (0, count), (1,),
                       (array("f", [1]) * count,), (Element(1, "object", (1,), ()),), tuple(motions))
    return tuple(zip(*panner.process(scene).planes))


@dataclass(frozen=True)
class _Ramp:
    begin: int
    end: int
    start: tuple[float, ...]
    target: tuple[float, ...]

    def previous(self, at: int) -> tuple[float, ...]:
        """Speaker gains reached just before the next activation."""
        if at > self.end:
            return self.target
        phase = (at - 1 - self.begin) / (self.end - self.begin)
        return tuple((1 - phase) * a + phase * b for a, b in zip(self.start, self.target))


# The target bus already identifies each route. Systems D and J use
# different nominal labels for the same upper roles. Prefer the matching
# label so a physical angle never undergoes a second spatial interpolation.
_UPPER_LABELS = {
    "top_front_left": ("U+030", "U+045"), "top_front_right": ("U-030", "U-045"),
    "top_rear_left": ("U+110", "U+135"), "top_rear_right": ("U-110", "U-135"),
}


def _scene(block: Ac4Block, sends, ramps: dict[int, _Ramp], begin: int, end: int) -> SceneFrame:
    at = block.start_sample + begin
    planes, elements = {}, []
    n = block.channels
    for index, ramp in ramps.items():
        # Use the native DirectSpeakers gain interpolator for every route.
        for ch, speaker in sends[index]:
            last = ramp.target[ch]
            first = ramp.start[ch] if at < ramp.end else last
            if not first and not last:
                continue
            # ISF rows have fixed polarity until a splice. ADM gains are
            # nonnegative, so all negative sends share one inverted plane.
            invert = first < 0 or last < 0
            signal = index + 1 + (n if invert else 0)
            if signal not in planes:
                source = block.pcm[begin*n + index:end*n:n]
                planes[signal] = array("f", (-x for x in source)) if invert else source
            if invert:
                first, last = -first, -last
            envelope = (GainRamp(ramp.begin, ramp.end, ramp.begin, ramp.end, first)
                        if first != last else None)
            if speaker.name == "lfe":
                position, labels = (0, -30, 1), ("LFE1",)
            else:
                position = speaker.position
                layer = "U" if position[1] else "M"
                labels = _UPPER_LABELS.get(speaker.name, (f"{layer}{position[0]:+04.0f}",))
            route = AdmDirectSpeaker(signal, *position, last, (None, None), (None, None),
                                     (None, None), None, None, None, labels, gain_ramp=envelope)
            elements.append(Element(index + 1 + ch*n, "adm_direct_speaker", (signal,), (), route))
    return SceneFrame(block.epoch, block.sample_rate, at, end - begin, (0, end - begin),
                      tuple(planes), tuple(planes.values()), tuple(elements))


@dataclass(frozen=True)
class Ac4ArrayBlock(RenderedBlock):
    """One (logical speaker name, zero-based member number) per physical output."""

    members: tuple[tuple[str, int], ...] = ()


class _BedArrays:
    def __init__(self, speakers, arrays: Mapping[str, Sequence[float]]):
        if set(arrays) - {s.name for _, s in speakers if s.name != "lfe"}:
            raise ValueError("AC-4 bed arrays require full-range roles in the output layout")
        self.gains = {}
        members = [(speaker.name, 0) for _, speaker in speakers]
        for ch, speaker in speakers:
            if speaker.name not in arrays:
                continue
            weights = tuple(arrays[speaker.name])
            if len(weights) < 2 or min(weights) < 0 or not isclose(hypot(*weights), 1, rel_tol=1e-6):
                raise ValueError("each AC-4 bed array requires at least two nonnegative unit-power gains")
            self.gains[ch] = weights
            members.extend((speaker.name, i) for i in range(1, len(weights)))
        self.members = tuple(members)
        self.single = tuple((ch, s) for ch, s in speakers if ch not in self.gains)
        self.multiple = tuple((ch, s) for ch, s in speakers if ch in self.gains)

    def sends(self, slots, speakers):
        # Separate the sends before mixing. A point or ISF on the same
        # logical output must reach only its primary speaker.
        primary = tuple(self.single if s.kind == _BED else speakers for s in slots)
        distributed = tuple(self.multiple if s.kind == _BED else () for s in slots)
        return primary, distributed

    @staticmethod
    def _plane(samples):
        # Each native bus is finite. Narrowing the calibrated mix to
        # float32 can still overflow even when the Python sum is finite.
        plane = array("f", samples)
        if not all(map(isfinite, plane)):
            raise OverflowError("AC-4 bed array output exceeds the float32 range")
        return plane

    def output(self, block, planes, beds):
        outputs = list(planes)
        for ch, gains in self.gains.items():
            if not beds:
                outputs.extend(array("f", [0]) * block.frames for _ in gains[1:])
                continue
            signal = beds[ch]
            outputs[ch] = self._plane(x + gains[0] * y for x, y in zip(planes[ch], signal))
            for gain in gains[1:]:
                outputs.append(self._plane(gain * y for y in signal))
        return Ac4ArrayBlock(block.start_sample, (0, block.frames), tuple(outputs), members=self.members)


def _object_windows(blocks: Iterable[Ac4Block], advance: int, layout: str, screen: Ac4Screen | None) -> Iterator[Ac4Block]:
    """Group unshifted events with the PCM window that will render them."""
    previous = None
    for block in blocks:
        if not block.oamd_bound or not block.object_count:
            raise ValueError("AC-4 rendering requires object signals with bound OAMD")
        if block.trim_layout is not None and block.trim_layout != layout:
            raise ValueError("AC-4 rendering layout must match the reader's trim_layout")
        if block.trim_screen is not None and block.trim_screen != screen:
            raise ValueError("AC-4 rendering screen must match the reader's trim_screen")
        if advance > block.frames:
            raise ValueError("OAMD advance exceeds one decoded audio frame")
        if previous is not None:
            if (block.start_sample != previous.start_sample + previous.frames or block.epoch != previous.epoch or
                    block.sample_rate != previous.sample_rate or block.channels != previous.channels or
                    block.channel_mode != previous.channel_mode):
                raise ValueError("expected contiguous AC-4 blocks of one epoch, rate and object layout")
            if block.sequence_counter != 0:
                if block.presentation_id != previous.presentation_id:
                    raise ValueError("render each AC-4 presentation in a separate iterator")
                if block.slots != previous.slots:
                    raise ValueError("an AC-4 signal assignment change requires a splice")
                if advance:
                    # Offsets are still on the coded clock, relative to the
                    # earlier block. Events at the cut stay in the next block.
                    early = tuple(replace(u, sample_offset=u.sample_offset + previous.frames)
                                  for u in block.object_updates if u.sample_offset < advance)
                    if early:
                        previous = replace(previous, object_updates=previous.object_updates + early)
                        block = replace(block, object_updates=block.object_updates[len(early):])
            if advance:
                yield previous
        if not advance:
            yield block
        previous = block
    if advance and previous is not None:
        yield previous


def _aligned_ears(pending: RenderedBlock, following: tuple[array, ...]) -> RenderedBlock:
    """Finish the preceding AU from the next convolution output or the drain."""
    delay = pending.delay_samples
    planes = tuple(p[delay:] + q[:delay] for p, q in zip(pending.planes, following))
    return RenderedBlock(pending.start_sample, pending.codec_valid, planes)


def render_objects(library, blocks: Iterable[Ac4Block], *, layout: str,
                   screen: Ac4Screen | None = None, oamd_advance_samples: int = 0,
                   bed_arrays: Mapping[str, Sequence[float]] | None = None,
                   binaural_filters: str | None = None,
                   binaural_block_samples: int | None = None) -> Iterator[RenderedBlock]:
    """Render consecutive AC-4 AUs with bound OAMD.

    Use ac4_reader(direct_objects=True, bind_oamd=True) or select an A-JOC
    object mode with ajoc="objects", "wet", "adaptive", "adaptive_core"
    or "main". With "main", group gains are already in the PCM.
    With grouped_channels=True in "main", channel groups follow the
    fixed speaker bed routes of the selected OOA layout.
    Set the reader's trim_layout to the target speaker layout to apply
    default and layout-specific object trim during binding. Each gain is used once.
    In either case, bind_slots=True selects native bed and ISF routing
    for the chosen output signals. ISF requires the corresponding matrix.
    With allow_distributed_beds=True, use bed_arrays to assign nonnegative
    unit-power amplitude vectors to full-range output names. Only marked
    beds use these arrays. Ac4ArrayBlock.members identifies each output,
    with primary speakers first and extra members in layout order.
    Enable bind_divergence on the reader for horizontal divergence and
    speaker zones, or bind_width for extent as well. With bind_anchors,
    screen placement precedes panning and disables snap for screen-anchored
    updates. The reader's trim_screen supplies the default screen and must
    match any explicit screen. Otherwise the default screen spans the room.
    Distance is metadata only.
    Other objects use snap before divergence and width. A dedicated LFE
    feeds only the LFE speaker and is omitted on stereo.
    Set oamd_advance_samples for a measured delay of metadata relative
    to PCM, in output samples. A positive advance buffers one additional
    audio frame and must fit in every block. A splice starts a new timeline.
    Give each presentation its own iterator, including unselected intervals.
    Start a new iterator after a seek. To retain history, pass preroll AUs through
    this iterator and discard their rendered output. Each yielded block owns its
    planes in the selected loudspeaker layout's order.

    With layout="binaural", monitor the 7.1.4 mix at 48 kHz through the
    scene renderer's named filters (default "oar-ambient"). Use 7.1.4 for
    layout-dependent trim. The listener faces forward. AC-4 headphone
    metadata does not control this mix. The convolution delay (block size
    minus one, default 255) must fit in one AU. One additional AU of
    read-ahead compensates that delay. Left/right ear output follows the
    original sample clock and ends at each splice or end of input.
    """
    if not isinstance(layout, str):
        raise ValueError("AC-4 rendering requires a named layout")
    binaural = layout == "binaural"
    if binaural and bed_arrays:
        raise ValueError("AC-4 bed arrays require a loudspeaker layout")
    bus = "7.1.4" if binaural else layout
    advance = unsigned("oamd_advance_samples", oamd_advance_samples, 32)
    source = iter(blocks)
    head = next(source, None)
    if head is None:
        return
    if screen is None:
        screen = head.trim_screen
    stream = _object_windows(chain((head,), source), advance, bus, screen)
    first = next(stream)
    ramps: dict[int, _Ramp] = {}
    origin = 0
    zones = library._capability(FEATURES.index("ac4_oamd_zones")).supported
    divergence = library._capability(FEATURES.index("ac4_oamd_divergence")).supported
    width = library._capability(FEATURES.index("ac4_oamd_width")).supported
    anchors = library._capability(FEATURES.index("ac4_oamd_anchors")).supported
    playback_screen = screen.native() if screen is not None else None
    with ExitStack() as stack:
        panner = None if zones else stack.enter_context(library.renderer(
            bus, sample_rate=first.sample_rate, epoch=first.epoch, adm_cartesian="allocentric"))
        renderer = stack.enter_context(library.renderer(
            layout, sample_rate=first.sample_rate, epoch=first.epoch,
            binaural_filters=binaural_filters, binaural_block_samples=binaural_block_samples))
        roles = renderer.speakers
        if binaural:
            # Route directly by the 7.1.4 labels into liboar's virtual
            # speakers. The binaural renderer itself exposes only ears.
            with library.renderer(bus, sample_rate=first.sample_rate) as room:
                roles = room.speakers
        speakers = tuple(enumerate(roles))
        standard = (speakers,) * first.channels
        arrays = _BedArrays(speakers, bed_arrays) if bed_arrays else None
        auxiliary = auxiliary_end = None
        pending = None
        for block in chain((first,), stream):
            if renderer.delay_samples > block.frames:
                raise ValueError("binaural convolution delay exceeds one decoded audio frame")
            if not anchors and any(u.screen_factor for u in block.object_updates):
                raise CapabilityError("ac4_oamd_anchors")
            if not width and any(any(u.width) for u in block.object_updates):
                raise CapabilityError("ac4_oamd_width")
            if not divergence and any(u.divergence for u in block.object_updates):
                raise CapabilityError("ac4_oamd_divergence")
            if block is first or block.sequence_counter == 0:
                if pending is not None:
                    yield _aligned_ears(pending, renderer.drain().planes)
                    pending = None
                    renderer.reset(block.epoch)
                ramps.clear()
                routes = _static_routes(library, bus, block, roles)
            sends = standard
            beds = None
            if arrays and block.distribute_bed_channels:
                if auxiliary is None:
                    auxiliary = stack.enter_context(library.renderer(
                        layout, sample_rate=block.sample_rate, epoch=block.epoch))
                elif block.start_sample != auxiliary_end:
                    # Only the auxiliary renderer has a clock gap. Both
                    # paths keep using the same logical gain envelopes.
                    auxiliary.reset(block.epoch)
                auxiliary_end = block.start_sample + block.frames
                sends, distributed = arrays.sends(block.slots, speakers)
                beds = {ch: array("f") for ch in arrays.gains}
            planes = tuple(array("f") for _ in range(2 if binaural else len(roles)))
            dynamic = (u for u in block.object_updates if u.signal_index not in routes)
            if panner is None:
                points = _zone_targets(library, bus, dynamic, playback_screen)
            else:
                targets = _point_targets(panner, block, origin, dynamic)
                origin += len(targets)
                points = iter(targets)

            def append(begin, end):
                part = renderer.process(_scene(block, sends, ramps, begin, end))
                for dest, src in zip(planes, part.planes):
                    dest.extend(src)
                if beds:
                    part = auxiliary.process(_scene(block, distributed, ramps, begin, end))
                    for ch, dest in beds.items():
                        dest.extend(part.planes[ch])

            begin = 0
            for offset, group in groupby(block.object_updates, key=lambda update: update.sample_offset):
                # Keep the original ramp phase even for updates that
                # started before the first sample after entry or a splice.
                at = offset - advance
                if at > begin:
                    append(begin, at)
                t = block.start_sample + at
                for u in group:
                    if u.signal_index in routes:
                        target = tuple(g * u.gain if u.active else 0.0 for g in routes[u.signal_index])
                    else:
                        target = next(points)
                    old = ramps.get(u.signal_index)
                    start = old.previous(t) if old else (0.0,) * len(target)
                    # OOA's D+1 convention puts the old gain one sample before activation.
                    ramps[u.signal_index] = _Ramp(t - 1, t + u.ramp_samples, start, target)
                begin = max(0, at)
            append(begin, block.frames)
            if arrays:
                yield arrays.output(block, planes, beds)
            elif binaural:
                if pending is not None:
                    yield _aligned_ears(pending, planes)
                pending = RenderedBlock(block.start_sample, (0, block.frames), planes,
                                        delay_samples=renderer.delay_samples)
            else:
                yield RenderedBlock(block.start_sample, (0, block.frames), planes)
        tail = renderer.drain()
        if pending is not None:
            yield _aligned_ears(pending, tail.planes)
        if auxiliary is not None:
            auxiliary.drain()


def render_playback(library, intervals: Iterable[Ac4Interval], *, layout: str,
                    screen: Ac4Screen | None = None,
                    oamd_advance_samples: int | Mapping[int, int] = 0,
                    bed_arrays: Mapping[str, Sequence[float]] | None = None,
                    binaural_filters: str | None = None,
                    binaural_block_samples: int | None = None) -> Iterator[RenderedBlock]:
    """Render every bound object program and yield the selected output blocks.

    Pass consecutive intervals from one Ac4Playback epoch. Each presentation
    keeps its own ramps through switches. Output follows the selected program's
    audio frame boundaries. All programs use the same optional bed_arrays
    and Ac4ArrayBlock.members as render_objects. Start a fresh iterator after reset.
    Each program uses its own trim_screen by default. An explicit screen
    must match every program that binds a screen for trim.

    Set oamd_advance_samples to a common advance in output samples or a
    mapping from presentation ID to advance. Omitted IDs use zero. Each
    advance must fit in every audio frame of its program. Any positive
    advance reads one common interval ahead. With layout="binaural", each
    program keeps its own filter history as in render_objects. This reads
    one additional common interval ahead for delay compensation. Every
    interval's selection is fixed as soon as it is read.

    With read-ahead, playback.decode() reaches END before rendering
    the last one or two buffered intervals. Calling playback.select() then
    raises ooa.Error with status_name "invalid_state". After catching
    it, keep iterating to receive the remaining blocks of that interval
    with their original selection.
    """
    if isinstance(oamd_advance_samples, Mapping):
        advances = {unsigned("presentation_id", key, 32): unsigned("oamd_advance_samples", value, 32)
                    for key, value in oamd_advance_samples.items()}
        common_advance = 0
    else:
        advances = {}
        common_advance = unsigned("oamd_advance_samples", oamd_advance_samples, 32)
    stream = iter(intervals)
    first = next(stream, None)
    if first is None:
        return
    if advances.keys() - first.programs.keys():
        raise ValueError("OAMD advance requires a registered AC-4 presentation ID")
    lookahead = int(common_advance > 0 or any(advances.values())) + int(layout == "binaural")
    if bed_arrays:
        bed_arrays = {name: tuple(gains) for name, gains in bed_arrays.items()}
    with ExitStack() as stack:
        buses = {}
        for identifier in first.programs:
            queue = deque()
            renderer = render_objects(library, iter(queue.popleft, None), layout=layout, screen=screen,
                                      oamd_advance_samples=advances.get(identifier, common_advance),
                                      bed_arrays=bed_arrays, binaural_filters=binaural_filters,
                                      binaural_block_samples=binaural_block_samples)
            buses[identifier] = queue, stack.enter_context(closing(renderer))

        def render_interval(interval: Ac4Interval) -> Iterator[RenderedBlock]:
            for identifier, (_, renderer) in buses.items():
                if identifier != interval.selected_id:
                    for _ in interval.programs[identifier]:
                        next(renderer)
            selected = buses[interval.selected_id][1]
            for _ in interval.selected:
                yield next(selected)

        pending = deque()
        for interval in chain((first,), stream):
            if interval.programs.keys() != buses.keys():
                raise ValueError("expected the same registered AC-4 presentations throughout playback")
            for identifier, (queue, _) in buses.items():
                queue.extend(interval.programs[identifier])
            # Each interval contains at least one complete block per
            # program, even when their frame-rate fractions differ.
            pending.append(interval)
            if len(pending) > lookahead:
                yield from render_interval(pending.popleft())

        for queue, _ in buses.values():
            queue.append(None)
        for interval in pending:
            yield from render_interval(interval)
        for _, renderer in buses.values():
            next(renderer, None)
