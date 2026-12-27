# SPDX-License-Identifier: Apache-2.0
"""TrueHD elementary streams, fragmented MP4 feeds and owned PCM blocks."""
from __future__ import annotations

import ctypes as C
from array import array
from contextlib import closing
from dataclasses import dataclass, field, replace
from functools import partial
from typing import TYPE_CHECKING, Generator, Iterator, Sequence

from . import (END, NEED_INPUT, OK, OUT_HEADER, TRUEHD_BINAURAL_96K, TRUEHD_CLONE_HEAD_POSES, TRUEHD_CLONEABLE,
               TRUEHD_EVOLUTION_48K, TRUEHD_EVOLUTION_PCM, TRUEHD_EXTERNAL_FILTERS, TRUEHD_FOURTH_96K,
               TRUEHD_NATIVE_RATES, TRUEHD_RENDER, TRUEHD_RENDER_96K, Array, CapabilityError, ClosedError,
               Error, F64, I32, I64, P, Speaker, U32, U64, signed, sized, unsigned)
from ._pcm import _PcmReader, buffer_for
from .render import (HeadPoseStruct, LAYOUTS, NATIVE_PROFILES, POLAR_PROFILE, _set_custom_layout,
                     _set_external_filters, filter_set)
from .scene import SignalSlot, SlotStruct, Vec3, _has_field, copy_slots

if TYPE_CHECKING:
    from .io import PcmBlock


class _Config(C.Structure):
    _fields_ = [("struct_size", U32), ("window", U32), ("max_attempts", U32), ("max_segment_bytes", U32)]


class _Format(C.Structure):
    _fields_ = OUT_HEADER + [("track_id", U32), ("timescale", U32), ("sample_rate", U32), ("frames_per_au", U32)]


class _Request(C.Structure):
    _fields_ = OUT_HEADER + [("attempt", U32), ("ticket", U64), ("segment", U64)]


class _Unit(C.Structure):
    _fields_ = OUT_HEADER + [("byte_count", U32), ("bytes", P), ("segment", U64), ("segment_offset", U64),
                             ("decode_time", U64), ("stretch", U64), ("duration", U32),
                             ("stretch_start", U32), ("major_sync", U32)]


class _Info(C.Structure):
    _fields_ = OUT_HEADER + [("status", I32), ("disposition", U32), ("attempts_left", U32), ("segment", U64),
                             ("byte_offset", U64), ("duplicate_fragments", U64), ("message", C.c_char_p)]


@dataclass(frozen=True)
class TrackFormat:
    track_id: int
    timescale: int
    sample_rate: int
    frames_per_au: int


@dataclass(frozen=True)
class SegmentRequest:
    ticket: int
    segment: int
    attempt: int


@dataclass(frozen=True)
class AccessUnit:
    data: bytes
    segment: int
    segment_offset: int
    decode_time: int
    duration: int
    stretch: int
    stretch_start: bool
    major_sync: bool


def _bytes(data):
    view = memoryview(data).cast("B")
    count = unsigned("byte_count", len(view), 32)
    return (data if isinstance(data, bytes) else bytes(view)), count


class SegmentFeed:
    """One serial worker. Store the ticket with each outstanding fetch."""
    _handle = None

    def __init__(self, library, init, *, track_id, window, max_attempts, max_segment_bytes):
        library.require("truehd_segments")
        self._lib = library
        cfg = sized(_Config)
        cfg.window = unsigned("window", window, 32)
        cfg.max_attempts = unsigned("max_attempts", max_attempts, 32)
        cfg.max_segment_bytes = unsigned("max_segment_bytes", max_segment_bytes, 32)
        handle = P()
        status = library.call("truehd_feed_create", C.byref(cfg), C.byref(handle))
        if status != OK:
            raise Error("truehd_feed_create", status)
        self._handle = handle
        try:
            self.initialize(init, track_id=track_id)
        except BaseException:
            self.close()
            raise

    def close(self):
        if self._handle:
            self._lib.call("truehd_feed_destroy", self._handle)
            self._handle = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        self.close()

    def _call(self, operation, *args):
        if not self._handle:
            raise ClosedError("TrueHD feed is closed")
        name = "truehd_feed_" + operation
        status = self._lib.call(name, self._handle, *args)
        if status < 0:
            info = self._info()
            raise Error(name, status, dict(stage="truehd_segments", segment=info.segment, byte=info.byte_offset,
                                           attempts_left=info.attempts_left, message=info.message.decode("utf-8")))
        return status

    def _info(self):
        info = sized(_Info)
        self._call("info", C.byref(info))
        return info

    @property
    def duplicate_fragments(self) -> int:
        return self._info().duplicate_fragments

    def initialize(self, init, *, track_id=0) -> TrackFormat:
        """Replace all scheduled input and invalidate old tickets, even on a parse error."""
        target = unsigned("track_id", track_id, 32)
        data, size = _bytes(init)
        out = sized(_Format)
        self.format = None
        self.finished = False
        self._call("initialize", data, size, target, C.byref(out))
        self.format = TrackFormat(out.track_id, out.timescale, out.sample_rate, out.frames_per_au)
        return self.format

    def schedule(self, segment: int, *, discontinuity=False):
        self._call("schedule", unsigned("segment", segment, 64), int(bool(discontinuity)))

    def finish(self):
        """Seal scheduling. Keep fetching and draining until finished."""
        self._call("finish")

    def next_request(self) -> SegmentRequest | None:
        request = sized(_Request)
        if self._call("next_request", C.byref(request)) != OK:
            return None
        return SegmentRequest(request.ticket, request.segment, request.attempt)

    def deliver(self, ticket: int, data, *, final: bool | None = None) -> str:
        """Omit final for a whole segment. Use False then True for an ordered series of chunks."""
        mode = 0 if final is None else (2 if final else 1)
        self._call("deliver", unsigned("ticket", ticket, 64), *_bytes(data), mode)
        return ("accepted", "duplicate", "stale")[self._info().disposition]

    def fail(self, ticket: int) -> int:
        """Report a failed fetch and return the number of remaining attempts."""
        self._call("fail", unsigned("ticket", ticket, 64))
        return self._info().attempts_left

    def cancel(self, ticket: int):
        self._call("cancel", unsigned("ticket", ticket, 64))

    def drop_from(self, segment: int):
        self._call("drop_from", unsigned("segment", segment, 64))
        self.finished = False

    def next_unit(self) -> AccessUnit | None:
        """Copy one complete AU. None means wait for data, or EOF if finished."""
        unit = sized(_Unit)
        status = self._call("next_unit", C.byref(unit))
        if status in (NEED_INPUT, END):
            self.finished = status == END
            return None
        return AccessUnit(C.string_at(unit.bytes, unit.byte_count), unit.segment, unit.segment_offset,
                          unit.decode_time, unit.duration, unit.stretch, bool(unit.stretch_start),
                          bool(unit.major_sync))


_PRESENTATIONS = ("two", "six", "eight", "fourth", "auto")
_LAYOUT_NAMES = {code: layout for layout, (code, _) in LAYOUTS.items()}
_TRUEHD_CUSTOM = 16  # Zero requests raw signals on this interface.


def _render_flags(layout, native_rates, evolution_clock, external_filters=None, binaural_sample_rate=None):
    flags = 0
    if (external_filters is None) != (binaural_sample_rate is None):
        raise ValueError("specify external_filters and binaural_sample_rate together")
    if external_filters is not None:
        if layout != "binaural":
            raise ValueError("external_filters requires binaural output")
        if unsigned("binaural_sample_rate", binaural_sample_rate, 32) not in (48000, 96000):
            raise ValueError("binaural_sample_rate must be 48000 or 96000")
        if native_rates and binaural_sample_rate == 96000:
            raise ValueError("96 kHz filters retain the source rate and require native_rates=False")
        flags = TRUEHD_EXTERNAL_FILTERS
    if native_rates and layout is not None:
        flags |= TRUEHD_BINAURAL_96K if layout == "binaural" else TRUEHD_RENDER_96K
    if evolution_clock is not None:
        if layout is None or not (native_rates or binaural_sample_rate == 96000):
            raise ValueError("evolution_clock requires a TrueHD render mode that accepts 96 kHz input")
        if evolution_clock not in ("pcm", "metadata-48k"):
            raise ValueError("evolution_clock must be 'pcm', 'metadata-48k' or None")
        flags |= TRUEHD_EVOLUTION_PCM if evolution_clock == "pcm" else TRUEHD_EVOLUTION_48K
    return flags


class _ReaderConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("presentation", U32),
                ("layout", U32), ("epoch", U64), ("native_profile_known", U32), ("native_profile", U32),
                ("cold_start_first_target", U32), ("screen_known", U32), ("screen_bottom_left", Vec3),
                ("screen_width", F64), ("screen_height", F64), ("binaural_filters", C.c_char_p),
                ("assume_au_offset", U32), ("speakers", Array),
                ("binaural_left_acn", C.POINTER(C.c_float)), ("binaural_right_acn", C.POINTER(C.c_float)),
                ("binaural_values_per_ear", U32), ("binaural_sample_rate", U32)]


class _Block(C.Structure):
    _fields_ = OUT_HEADER + [
        ("epoch", U64), ("source_byte_offset", U64), ("output_sample", I64),
        ("sample_rate", U32), ("frames", U32), ("channels", U32), ("presentation", U32),
        ("substream_mask", U32), ("layout", U32), ("delay_samples", U32), ("filter_tail", U32),
        ("planes", C.POINTER(P)), ("speaker_roles", C.POINTER(U32)), ("slots", C.POINTER(SlotStruct)),
        ("oamd", P), ("oamd_bytes", U32), ("offset_known", U32), ("sample_offset", U32),
        ("uninterpreted_extra", U32), ("source_sample_rate", U32), ("source_frames", U32), ("source_sample", I64)]


@dataclass(frozen=True)
class UnitPosition:
    segment: int
    segment_offset: int
    decode_time: int
    duration: int
    timescale: int
    stretch: int


@dataclass(frozen=True)
class TruehdBlock:
    epoch: int
    sample_rate: int
    output_sample: int
    delay_samples: int
    filter_tail: bool
    presentation: str
    layout: str | tuple[Speaker, ...] | None
    substream_mask: int
    source_byte_offset: int | None
    planes: tuple[array, ...] = field(repr=False)
    roles: tuple[int, ...]
    slots: tuple[SignalSlot, ...]
    oamd: bytes = field(repr=False)
    sample_offset: int | None
    uninterpreted_extra: bool
    origin: UnitPosition | None = None
    source_sample_rate: int | None = None
    source_frames: int | None = None
    source_sample: int | None = None

    @property
    def frames(self) -> int:
        return len(self.planes[0])

    @property
    def channels(self) -> int:
        return len(self.planes)

    @property
    def start_sample(self) -> int:
        """Decoder clock corrected for rendering delay. May be negative."""
        return self.output_sample - self.delay_samples


def _copy_block(block: _Block, *, custom: tuple[Speaker, ...] | None = None) -> TruehdBlock:
    planes = []
    for i in range(block.channels):
        samples = array("f")
        if block.frames:
            samples.frombytes(C.string_at(block.planes[i], block.frames * C.sizeof(C.c_float)))
        planes.append(samples)
    roles = tuple(block.speaker_roles[:block.channels]) if block.speaker_roles else ()
    slots = copy_slots(block)
    layout = custom if block.layout == _TRUEHD_CUSTOM else _LAYOUT_NAMES.get(block.layout)
    source_clock = _has_field(block, "source_sample")
    return TruehdBlock(block.epoch, block.sample_rate, block.output_sample, block.delay_samples,
                       bool(block.filter_tail), _PRESENTATIONS[block.presentation], layout,
                       block.substream_mask, None if block.filter_tail else block.source_byte_offset,
                       tuple(planes), roles, slots, C.string_at(block.oamd, block.oamd_bytes) if block.oamd_bytes else b"",
                       block.sample_offset if block.offset_known else None, bool(block.uninterpreted_extra),
                       source_sample_rate=block.source_sample_rate if source_clock else None,
                       source_frames=block.source_frames if source_clock else None,
                       source_sample=block.source_sample if source_clock else None)


class TruehdReader(_PcmReader[TruehdBlock]):
    """Decode or render one continuous stream. Keep one reader per feed.

    For binaural output, external_filters=(left, right) supplies two flat
    sequences of 16 ACN/SN3D responses with 16 to 2048 taps each (ABI 1.134).
    The reader copies both ears and keeps them across reset. Set
    binaural_sample_rate to the filter rate, 48000 or 96000. Input and output
    use that rate by default. With a 48000 Hz bank, native_rates=True also
    accepts 96000 Hz input and delivers 48000 Hz.
    """
    _feed_mode = _origin = None
    _decoded = _played = 0

    def __init__(self, library, presentation, layout, epoch, native_rates, cloneable, native_profile,
                 binaural_filters, cold_start_first_target, assume_au_offset, evolution_clock=None,
                 clone_head_poses=False, external_filters=None, binaural_sample_rate=None):
        if presentation is None:
            presentation = "fourth" if layout is not None else "auto"
        if presentation not in _PRESENTATIONS:
            raise ValueError(f"presentation must be one of {', '.join(_PRESENTATIONS)}")
        cfg = sized(_ReaderConfig)
        copy_block = _copy_block
        if isinstance(layout, str):
            if layout not in LAYOUTS:
                raise ValueError(f"unknown TrueHD layout {layout!r}")
            cfg.layout = LAYOUTS[layout][0]
        elif layout is not None:
            layout = _set_custom_layout(cfg, layout, native_profile)
            if library.abi < (1, 107):
                raise CapabilityError("truehd_custom_layout")
            cfg.layout = _TRUEHD_CUSTOM
            native_profile = POLAR_PROFILE
            copy_block = partial(_copy_block, custom=layout)
        if layout is not None and presentation != "fourth":
            raise ValueError("TrueHD rendering requires the fourth presentation")
        cfg.required_flags = _render_flags(layout, native_rates, evolution_clock,
                                           external_filters, binaural_sample_rate)
        if external_filters is not None and binaural_filters is not None:
            raise ValueError("choose either external_filters or a named binaural_filters set")
        if layout != "binaural" and (cloneable or clone_head_poses or binaural_filters is not None):
            raise ValueError("TrueHD filter and snapshot options require binaural output")
        if layout is None and (native_profile is not None or cold_start_first_target or assume_au_offset):
            raise ValueError("TrueHD rendering options require a target layout")
        feature = ("truehd_decode" if layout is None else
                   "truehd_binaural" if layout == "binaural" else "truehd_render")
        library.require(feature)
        if library.abi < (1, 107):
            cfg.struct_size = _ReaderConfig.speakers.offset
        elif library.abi < (1, 134):
            cfg.struct_size = _ReaderConfig.binaural_left_acn.offset
        if external_filters is not None:
            if not library.can_render_truehd_external_filters():
                raise CapabilityError("truehd_external_filters", recognized=library.abi >= (1, 134))
            _set_external_filters(cfg, external_filters)
            cfg.binaural_sample_rate = binaural_sample_rate
        cfg.presentation = _PRESENTATIONS.index(presentation)
        self.layout = layout
        cfg.epoch = unsigned("epoch", epoch, 64)
        if clone_head_poses:
            if not library.can_clone_truehd_head_poses():
                raise CapabilityError("truehd_binaural_head_poses", recognized="truehd_add_head_pose" in library._calls)
            cfg.required_flags |= TRUEHD_CLONE_HEAD_POSES
        elif cloneable:
            cfg.required_flags |= TRUEHD_CLONEABLE
        if native_rates and presentation == "fourth":
            if layout is None:
                cfg.required_flags = TRUEHD_FOURTH_96K
            supported = library._truehd_96k(feature, cfg.required_flags)
            if not supported:
                name = "truehd_fourth_96k" if layout is None else feature + "_96k"
                raise CapabilityError(name, recognized=supported is not None)
        elif native_rates:
            cfg.required_flags = TRUEHD_NATIVE_RATES
        cfg.cold_start_first_target = bool(cold_start_first_target)
        cfg.assume_au_offset = bool(assume_au_offset)
        if native_profile is not None:
            if native_profile not in NATIVE_PROFILES:
                raise ValueError(f"unknown native profile {native_profile!r}")
            cfg.native_profile_known, cfg.native_profile = 1, NATIVE_PROFILES[native_profile]
            if not library._query(TRUEHD_RENDER, cfg.native_profile).supported:
                raise CapabilityError(native_profile)
        if binaural_filters is not None:
            cfg.binaural_filters = filter_set(library.binaural_filters(), binaural_filters).name.encode()
        super().__init__(library, "truehd", C.byref(cfg), epoch, _Block, copy_block)

    def add_head_pose(self, sample: int, pose: Sequence[float]) -> None:
        """Queue (w, x, y, z) on the binaural output clock before decoding the
        affected audio. Use ascending sample times at 48 kHz or, with 96 kHz
        external filters, 96 kHz. Reset clears poses."""
        handle = self._live()
        if "truehd_add_head_pose" not in self.library._calls:
            raise CapabilityError("truehd_binaural_head_poses", recognized=False)
        value = sized(HeadPoseStruct)
        value.sample = signed("sample", sample, 64)
        value.w, value.x, value.y, value.z = pose
        status = self.library.call("truehd_add_head_pose", handle, C.byref(value))
        if status != OK:
            self._fail("truehd_add_head_pose", status)

    def clone(self, epoch: int) -> TruehdReader:
        """Copy decoder history and the unconsumed part of the current input chunk."""
        other = TruehdReader.__new__(TruehdReader)
        other.library, other._handle = self.library, P()
        other.epoch = unsigned("epoch", epoch, 64)
        status = self.library.call("truehd_clone", self._live(), other.epoch, C.byref(other._handle))
        if status != OK:
            raise Error("truehd_clone", status)
        other._codec, other._block_type, other._copy = self._codec, self._block_type, self._copy
        other._pending, other._iterator = self._pending, None
        other.layout = self.layout
        other._feed_mode, other._origin = self._feed_mode, self._origin
        other._decoded, other._played = self._decoded, self._played
        return other

    def reset(self, *, epoch: int | None = None):
        super().reset(epoch=epoch)
        self._feed_mode = self._origin = None
        self._decoded = self._played = 0

    def decode_feed(self, feed: SegmentFeed) -> Iterator[TruehdBlock]:
        """Consume ready AUs only. Resume after further deliveries. Drain the filter
        at each discontinuity and once the sealed feed has delivered its last AU."""
        yield from self._feed_blocks(feed, "raw")

    def play_feed(self, feed: SegmentFeed) -> Iterator[PcmBlock]:
        """Render ready AUs on a continuous zero-based playback clock. Remove the
        initial filter delay and keep only the delayed programme samples from each tail."""
        from .io import PcmBlock
        if self.layout is None:
            raise ValueError("play_feed requires an output layout")
        # Closing the PCM stream must release the reader even if the nested
        # generator stays alive after yielding a block.
        with closing(self._feed_blocks(feed, "pcm")) as blocks:
            for block in blocks:
                # Match TruehdSeekIndex. For a stretch shorter than the filter delay,
                # some of the startup padding is in the tail itself.
                limit = block.delay_samples if block.filter_tail else block.frames
                first = min(limit, block.delay_samples - (self._decoded - self._played))
                if not block.filter_tail:
                    self._decoded += block.frames
                if first == limit:
                    continue
                planes = block.planes
                if first or limit != block.frames:
                    planes = tuple(plane[first:limit] for plane in planes)
                start = self._played
                self._played += limit - first
                yield PcmBlock(start, planes)

    def _feed_blocks(self, feed: SegmentFeed, mode: str) -> Generator[TruehdBlock, None, None]:
        self._live()
        if self._feed_mode is not None and self._feed_mode != mode:
            raise RuntimeError("reset the reader before switching between play_feed and decode_feed")
        if self._iterator is not None:
            raise RuntimeError("a decode iterator is already active on this TrueHD reader")
        token = self._iterator = object()
        try:
            while self._iterator is token:
                if self._pending is None:
                    unit = feed.next_unit()
                    if unit is None:
                        if feed.finished:
                            tail = self.finish()
                            if tail != END:
                                yield tail
                        return
                    tail = END
                    if unit.stretch_start and self._feed_mode is not None:
                        tail = self.finish()
                        super().reset()
                        self._iterator = token
                    self._feed_mode = mode
                    self._origin = UnitPosition(unit.segment, unit.segment_offset, unit.decode_time,
                                                unit.duration, feed.format.timescale, unit.stretch)
                    # Save this AU before yielding the previous filter tail. An
                    # interrupted iterator can then resume without losing it.
                    self._pending = buffer_for(unit.data), 0
                    if tail != END:
                        yield tail
                        continue
                block = self._pending_block()
                if block is not None:
                    yield replace(block, origin=self._origin)
        finally:
            if self._iterator is token:
                self._iterator = None
