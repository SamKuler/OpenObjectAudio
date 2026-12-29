# SPDX-License-Identifier: Apache-2.0
"""IAMF decoding and OAR rendering through libooa's C interface (ABI 1.3 and later).

IamfReader takes raw IAMF bytes (descriptor OBUs, then temporal units) and
delivers IamfFrame objects. An IamfFrame holds one native frame reference,
which OarRenderer consumes; release() drops it, and the copies a frame
returns (scene(), native()) belong to Python. catalogue() lists what a
stream's descriptors offer before anything is decoded.
"""
from __future__ import annotations

import ctypes as C
from dataclasses import dataclass
from typing import Iterable, Iterator, Optional, Sequence, Tuple

from . import (END, F64, I32, I64, NEED_INPUT, NEED_OUTPUT, OK, OUT_HEADER, P, STAGES, STATUS_NAMES, U32, U64,
               IAMF_HEADPHONE_LAYERS, OAR_EXTERNAL_FILTERS, CapabilityError, ClosedError, DiagnosticStruct,
               Error, SpeakerStruct, Speaker,
               signed, sized, speaker, unsigned)
from .render import RenderedBlock, _set_external_filters, _set_named_filters, add_head_pose, render_call
from .scene import NativeFrame, SceneFrame

ELEMENT_TYPES = ["channel", "scene", "object"]
PARAMETER_TYPES = ["mix_gain", "polar", "cartesian"]
ANIMATIONS = ["step", "linear", "bezier"]
ELEMENT_GAIN, POSITION, OUTPUT_GAIN = 0, 1, 2
# OAR output identifiers. The 5.1.2 identifier predates OAR support for that layout.
EXTENDED_TARGETS = {"1.0": 256, "3.1.2": 257, "5.1.2": 3, "7.1.2": 258, "7.1.5.4": 259,
                    "10.2.9.3": 260, "system-e": 261, "system-f": 262, "system-g": 263}
TARGETS = {"2.0": 1, "5.1": 2, "7.1": 6, "5.1.4": 7, "7.1.4": 8, "9.1.6": 9, "binaural": 10,
           **EXTENDED_TARGETS}


# IAMF sound_system codes, in order. These are independent of the
# OAR output identifiers above, e.g. stereo is sound_system 0.
SOUND_SYSTEMS = ("2.0", "5.1", "5.1.2", "5.1.4", "system-e", "system-f", "system-g", "10.2.9.3",
                 "7.1", "7.1.4", "7.1.2", "3.1.2", "1.0", "9.1.6", "7.1.5.4")


class Config(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("presentation_id_known", U32),
                ("presentation_id", U32), ("epoch", U64), ("start_sample", I64),
                ("playback_sound_system_known", U32), ("playback_sound_system", U32)]


class FrameView(C.Structure):
    _fields_ = OUT_HEADER + [("element_count", U32), ("sub_mix_count", U32), ("binding_status", I32),
                             ("binding_message", C.c_char_p)]


class ElementView(C.Structure):
    _fields_ = OUT_HEADER + [(name, U32) for name in (
        "element_id", "type", "sub_mix", "first_signal", "signal_count", "loudspeaker_layout_known",
        "loudspeaker_layout", "headphones_rendering_mode", "binaural_filter_profile", "position_known",
        "gain_offset_known")] + [("gain_offset_db", F64)]


class ParameterView(C.Structure):
    _fields_ = OUT_HEADER + [(name, U32) for name in ("id", "rate", "type", "defaulted", "subblock_count")]


class AnimatedValue(C.Structure):
    _fields_ = [("start", F64), ("end", F64), ("control", F64), ("control_relative_time", F64)]


class SubblockView(C.Structure):
    _fields_ = OUT_HEADER + [("begin_sample", I64), ("end_sample", I64), ("block_start_sample", I64),
                             ("begin_tick", U64), ("duration_ticks", U64), ("animation", U32), ("count", U32),
                             ("values", (AnimatedValue * 3) * 2), ("control_samples", (I64 * 3) * 2)]


class OarConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("target", U32), ("position_unit_samples", U32),
                ("binaural_filters", C.c_char_p), ("binaural_left_acn", C.POINTER(C.c_float)),
                ("binaural_right_acn", C.POINTER(C.c_float)), ("binaural_values_per_ear", U32)]


class OarInfo(C.Structure):
    _fields_ = OUT_HEADER + [("channel_count", U32), ("delay_samples", U32), ("tail_samples", U32),
                             ("position_update_samples", U32)]


class OarChannelView(C.Structure):
    _fields_ = OUT_HEADER + [("name", C.c_char_p), ("speaker_known", U32), ("speaker", SpeakerStruct)]


class ProbeInput(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("bytes", P), ("byte_count", U64),
                ("at_end", U32), ("reserved", U32)]


class CatalogueView(C.Structure):
    _fields_ = OUT_HEADER + [(name, U32) for name in (
        "primary_profile", "additional_profile", "codec_count", "element_count", "presentation_count",
        "reserved")] + [("descriptor_bytes", U64)]


class CodecView(C.Structure):
    _fields_ = OUT_HEADER + [("id", U32), ("samples_per_frame", U32), ("codec", C.c_char_p), ("roll_distance", I32)] + [
        (name, U32) for name in ("decoded", "sample_rate_known", "sample_rate", "sample_size_known", "sample_size")]


class AudioElementView(C.Structure):
    _fields_ = OUT_HEADER + [(name, U32) for name in (
        "id", "type", "codec_config_id", "channels", "layers", "loudspeaker_layout_known", "loudspeaker_layout",
        "substream_count")] + [("substreams", C.POINTER(U32))]


class Label(C.Structure):
    _fields_ = [("language", C.c_char_p), ("text", C.c_char_p)]


class PresentationView(C.Structure):
    _fields_ = OUT_HEADER + [("id", U32), ("label_count", U32), ("sub_mix_count", U32),
                             ("labels", C.POINTER(Label)), ("support", I32), ("support_stage", U32),
                             ("support_element_known", U32), ("support_element", U32),
                             ("support_message", C.c_char_p)]


class SubMixView(C.Structure):
    _fields_ = OUT_HEADER + [("element_count", U32), ("layout_count", U32), ("output_mix_gain_parameter_id", U32),
                             ("default_output_mix_gain_db", F64)]


class MixElementView(C.Structure):
    _fields_ = OUT_HEADER + [(name, U32) for name in (
        "element_id", "headphones_rendering_mode", "binaural_filter_profile", "mix_gain_parameter_id")] + [
        ("default_mix_gain_db", F64), ("annotations", C.POINTER(C.c_char_p)), ("annotation_count", U32)]


class LayoutView(C.Structure):
    _fields_ = OUT_HEADER + [("layout_type", U32), ("sound_system_known", U32), ("sound_system", U32)]


SIGNATURES = {
    "iamf_presentations": (I32, P, P, U32, P), "iamf_reader_create": (I32, P, P), "iamf_reader_destroy": (None, P),
    "iamf_reader_push": (I32, P, P, U32, P), "iamf_reader_receive": (I32, P, P), "iamf_reader_finish": (I32, P),
    "iamf_reader_reset": (I32, P, P), "iamf_reader_diagnostic": (I32, P, P), "iamf_frame": (I32, P, P),
    "iamf_element": (I32, P, U32, P), "iamf_parameter": (I32, P, U32, U32, P),
    "iamf_subblock": (I32, P, U32, U32, U32, P), "oar_create": (I32, P, P, P, P), "oar_info": (I32, P, P),
    "oar_channel": (I32, P, U32, P), "renderer_process": (I32, P, P, P, P), "renderer_drain_audio": (I32, P, P, P),
    "oar_set_speaker_target": (I32, P, U32, P),
    "renderer_reset": (I32, P, U64), "renderer_destroy": (None, P), "renderer_diagnostic": (I32, P, P),
    "iamf_catalogue_create": (I32, P, P, P), "iamf_catalogue_release": (None, P),
    "iamf_catalogue_info": (I32, P, P), "iamf_codec": (I32, P, U32, P), "iamf_audio_element": (I32, P, U32, P),
    "iamf_presentation": (I32, P, U32, P), "iamf_sub_mix": (I32, P, U32, U32, P),
    "iamf_mix_element": (I32, P, U32, U32, U32, P), "iamf_mix_layout": (I32, P, U32, U32, U32, P)}


def _text(value: Optional[bytes]) -> Optional[str]:
    return value.decode("utf-8", errors="replace") if value is not None else None


def _name(names, value: int) -> str:
    return names[value] if value < len(names) else str(value)


def diagnostic_dict(d: DiagnosticStruct) -> dict:
    known = lambda flag, value: value if flag else None  # noqa: E731
    return {"status": d.status, "status_name": STATUS_NAMES.get(d.status, str(d.status)),
            "stage": _name(STAGES, d.stage), "byte": known(d.byte_known, d.source_byte_offset),
            "element": known(d.element_known, d.element_index), "detail": d.detail,
            "message": d.message.decode(errors="replace") if d.message else None}


def _call(library, name: str, *args) -> int:
    return library.call_typed(name, SIGNATURES[name], *args)


@dataclass(frozen=True)
class IamfElement:
    """One native element of the selected mix presentation in this frame."""
    element_id: int  # The IAMF audio_element_id.
    type: str  # channel, scene or object.
    sub_mix: int
    first_signal: int  # Index of its first plane among the frame's signals.
    signal_count: int
    loudspeaker_layout: Optional[int]  # The IAMF code of a channel element.
    headphones_rendering_mode: int
    binaural_filter_profile: int
    has_position: bool
    gain_offset_db: Optional[float]


@dataclass(frozen=True)
class AnimatedValueData:
    start: float
    end: float
    control: float
    control_relative_time: float
    control_sample: int  # A Bezier control point's epoch sample; otherwise the subblock's begin_sample.


@dataclass(frozen=True)
class IamfSubblock:
    """Half-open epoch sample interval, its parameter-clock ticks and animated values.
    values[object][component]: gain in dB, polar degrees and normalized distance,
    or normalized Cartesian x, y, z."""
    begin_sample: int
    end_sample: int
    block_start_sample: int
    begin_tick: int
    duration_ticks: int
    animation: str
    values: Tuple[Tuple[AnimatedValueData, ...], ...]


@dataclass(frozen=True)
class IamfParameter:
    id: int
    rate: int
    type: str  # mix_gain, polar or cartesian.
    defaulted: bool
    subblocks: Tuple[IamfSubblock, ...]


@dataclass(frozen=True)
class IamfNative:
    """The native IAMF view of a frame, copied: elements and parameters per element and sub-mix."""
    presentation_id: int
    binding_status: str  # Whether the generic scene binding succeeded ("ok") or why not.
    binding_message: Optional[str]
    elements: Tuple[IamfElement, ...]
    element_gains: Tuple[IamfParameter, ...]  # One per element.
    positions: Tuple[Optional[IamfParameter], ...]  # One per element; None without a position.
    output_gains: Tuple[IamfParameter, ...]  # One per sub-mix.


class IamfFrame(NativeFrame):
    """A decoded temporal unit, holding one native frame reference until release()."""

    def scene(self) -> SceneFrame:
        """The PCM and generic scene, copied (copy() does the same)."""
        return self.copy()

    def native(self) -> IamfNative:
        lib, frame = self.library, self.handle()
        view = sized(FrameView)
        _check(lib, "iamf_frame", _call(lib, "iamf_frame", frame, C.addressof(view)))
        elements, gains, positions = [], [], []
        for i in range(view.element_count):
            e = sized(ElementView)
            _check(lib, "iamf_element", _call(lib, "iamf_element", frame, i, C.addressof(e)))
            elements.append(IamfElement(e.element_id, _name(ELEMENT_TYPES, e.type), e.sub_mix, e.first_signal,
                                        e.signal_count, e.loudspeaker_layout if e.loudspeaker_layout_known else None,
                                        e.headphones_rendering_mode, e.binaural_filter_profile, bool(e.position_known),
                                        e.gain_offset_db if e.gain_offset_known else None))
            gains.append(self._parameter(ELEMENT_GAIN, i))
            positions.append(self._parameter(POSITION, i) if e.position_known else None)
        outputs = tuple(self._parameter(OUTPUT_GAIN, s) for s in range(view.sub_mix_count))
        return IamfNative(self.info().presentation_id, STATUS_NAMES.get(view.binding_status, str(view.binding_status)),
                          _text(view.binding_message), tuple(elements), tuple(gains), tuple(positions), outputs)

    def _parameter(self, scope: int, owner: int) -> IamfParameter:
        lib, frame = self.library, self.handle()
        p = sized(ParameterView)
        _check(lib, "iamf_parameter", _call(lib, "iamf_parameter", frame, scope, owner, C.addressof(p)))
        subblocks = []
        for n in range(p.subblock_count):
            s = sized(SubblockView)
            _check(lib, "iamf_subblock", _call(lib, "iamf_subblock", frame, scope, owner, n, C.addressof(s)))
            values = tuple(tuple(AnimatedValueData(v.start, v.end, v.control, v.control_relative_time,
                                                   s.control_samples[o][c]) for c, v in enumerate(s.values[o]))
                           for o in range(min(s.count, 2)))
            subblocks.append(IamfSubblock(s.begin_sample, s.end_sample, s.block_start_sample, s.begin_tick,
                                          s.duration_ticks, _name(ANIMATIONS, s.animation), values))
        return IamfParameter(p.id, p.rate, _name(PARAMETER_TYPES, p.type), bool(p.defaulted), tuple(subblocks))


def _check(library, operation: str, status: int) -> None:
    if status != OK:
        raise Error(operation, status)


class IamfReader:
    """Raw IAMF bytes in, IamfFrame objects out. Use as a context manager or call close().

    presentation selects a mix_presentation_id (default: the first in the
    stream); start_sample is the media sample of the first pushed temporal
    unit, pre-roll included. epoch marks the timeline. The default selects
    the highest channel layer. Supply a speaker target (ABI 1.5) or
    "binaural" for the per-element headphone policy (ABI 1.130).
    Layer selection precedes rendering. Use the same target for OarRenderer.
    """

    def __init__(self, library, *, presentation: Optional[int] = None, epoch: int = 0, start_sample: int = 0,
                 target: Optional[str] = None):
        library.require("iamf_decode")
        self.library = library
        self._handle = P()
        config = self._config(presentation, epoch, start_sample, target)
        status = _call(library, "iamf_reader_create", C.addressof(config), C.byref(self._handle))
        if status != OK:
            raise Error("iamf_reader_create", status)
        self.epoch = config.epoch

    def _config(self, presentation, epoch, start_sample, target) -> Config:
        config = sized(Config)
        if target == "binaural":
            if not self.library.can_decode_iamf_headphone_layers():
                raise CapabilityError("iamf_headphone_layers", recognized=self.library.abi >= (1, 130))
            config.required_flags = IAMF_HEADPHONE_LAYERS
        elif target is not None:
            if target not in SOUND_SYSTEMS:
                raise ValueError(f"target must be one of {', '.join(TARGETS)}")
            if self.library.abi < (1, 5):
                raise CapabilityError("iamf_playback_sound_system", recognized=False)
            config.playback_sound_system_known = 1
            config.playback_sound_system = SOUND_SYSTEMS.index(target)
        if presentation is not None:
            config.presentation_id_known = 1
            config.presentation_id = unsigned("presentation", presentation, 32)
        config.epoch = unsigned("epoch", epoch, 64)
        config.start_sample = signed("start_sample", start_sample, 64)
        return config

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    @property
    def closed(self) -> bool:
        return not self._handle

    def close(self) -> None:
        """Destroys the reader. Delivered frames keep their own references."""
        if self._handle:
            handle, self._handle = self._handle, P()
            _call(self.library, "iamf_reader_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("IAMF reader is closed")
        return self._handle

    def diagnostic(self) -> dict:
        d = sized(DiagnosticStruct)
        _check(self.library, "iamf_reader_diagnostic",
               _call(self.library, "iamf_reader_diagnostic", self._live(), C.addressof(d)))
        return diagnostic_dict(d)

    def _fail(self, operation: str, status: int):
        try:
            diagnostic = self.diagnostic()
        except Error:
            diagnostic = None
        raise Error(operation, status, diagnostic)

    def push(self, data) -> int:
        """Offers bytes and returns how many were accepted. Fewer than len(data)
        means a frame is ready: receive() it, then push the rest."""
        view = memoryview(data).cast("B")
        if len(view) >= 1 << 32:
            raise ValueError("push at most 4 GiB at once")
        buffer = (C.c_char * len(view)).from_buffer_copy(view) if len(view) else None
        consumed = U32()
        status = _call(self.library, "iamf_reader_push", self._live(), C.addressof(buffer) if buffer else None,
                       len(view), C.byref(consumed))
        if status not in (OK, NEED_INPUT, NEED_OUTPUT):
            self._fail("iamf_reader_push", status)
        return consumed.value

    def receive(self):
        """Returns an IamfFrame, None when more input is needed, or END after finish()."""
        out = P()
        status = _call(self.library, "iamf_reader_receive", self._live(), C.byref(out))
        if status == NEED_INPUT:
            return None
        if status == END:
            return END
        if status != OK:
            self._fail("iamf_reader_receive", status)
        return IamfFrame(self.library, out)

    def finish(self) -> None:
        """Marks the end of input; receive() then delivers the rest and END."""
        status = _call(self.library, "iamf_reader_finish", self._live())
        if status not in (OK, END):
            self._fail("iamf_reader_finish", status)

    def reset(self, *, presentation: Optional[int] = None, epoch: Optional[int] = None, start_sample: int = 0,
              target: Optional[str] = None) -> None:
        """Start a new generation and push its descriptors again.
        The epoch advances by default. Omitting target selects the highest layer."""
        epoch = (self.epoch + 1) % (1 << 64) if epoch is None else epoch
        config = self._config(presentation, epoch, start_sample, target)
        status = _call(self.library, "iamf_reader_reset", self._live(), C.addressof(config))
        if status != OK:
            raise Error("iamf_reader_reset", status)
        self.epoch = config.epoch

    def _drain(self) -> Iterator[IamfFrame]:
        while True:
            frame = self.receive()
            if frame is None or frame is END:
                return
            yield frame

    def decode(self, chunks: Iterable[bytes]) -> Iterator[IamfFrame]:
        """Pushes chunks to the end of input and yields every frame. The caller
        releases each frame or lets it go out of scope."""
        for chunk in chunks:
            view = memoryview(chunk).cast("B")
            offset = 0
            while offset < len(view):
                offset += self.push(view[offset:])
                yield from self._drain()
        self.finish()
        yield from self._drain()


@dataclass(frozen=True)
class OarChannel:
    name: str  # left_ear and right_ear for binaural output.
    speaker: Optional[Speaker]


def _target_id(library, target: str, check_capabilities: bool = True) -> int:
    if not isinstance(target, str) or target not in TARGETS:
        raise ValueError(f"target must be one of {', '.join(TARGETS)}")
    if check_capabilities and target in EXTENDED_TARGETS and not library.can_render_oar_extended_targets():
        raise CapabilityError("oar_extended_targets", recognized=library.abi >= (1, 119))
    return TARGETS[target]


class OarRenderer:
    """Renders the frames of one reader generation through OAR.

    target is one of TARGETS. EXTENDED_TARGETS require a positive response
    from Library.can_render_oar_extended_targets(). The renderer takes its
    sample rate, block size and presentation from the first frame.
    process() returns the whole block and its codec_valid range. drain()
    returns the pending filter tail once, then None. With target binaural,
    binaural_filters names the filter set (Library.binaural_filters())
    to use in place of each element's own. Alternatively, external_filters
    takes (left, right), each a flat sequence of 16 ACN/SN3D responses
    at 48 kHz with 16 to 2048 taps each (ABI 1.131). The renderer owns
    a copy across reset. Direct headphone feeds bypass these responses.
    """

    @staticmethod
    def _config(library, target: str, *, check_capabilities: bool, position_unit_samples: int = 0,
                binaural_filters: Optional[str] = None,
                external_filters: Optional[Tuple[Sequence[float], Sequence[float]]] = None) -> OarConfig:
        if check_capabilities:
            library.require("oar_render")
        config = sized(OarConfig)
        config.target = _target_id(library, target, check_capabilities)
        config.position_unit_samples = unsigned("position_unit_samples", position_unit_samples, 32)
        if external_filters is not None:
            if target != "binaural" or binaural_filters is not None:
                raise ValueError("external_filters requires binaural output without a named filter set")
            if check_capabilities and not library.can_render_oar_external_filters():
                raise CapabilityError("oar_external_filters", recognized=library.abi >= (1, 131))
            config.required_flags = OAR_EXTERNAL_FILTERS
            _set_external_filters(config, external_filters)
        elif binaural_filters is not None:
            if target != "binaural":
                raise ValueError("binaural_filters needs target binaural")
            _set_named_filters(library, config, binaural_filters, check_capabilities)
        return config

    def __init__(self, library, frame: IamfFrame, target: str, *, position_unit_samples: int = 0,
                 binaural_filters: Optional[str] = None,
                 external_filters: Optional[Tuple[Sequence[float], Sequence[float]]] = None):
        self.library = library
        self._handle = P()
        config = self._config(library, target, check_capabilities=True, position_unit_samples=position_unit_samples,
                              binaural_filters=binaural_filters, external_filters=external_filters)
        d = sized(DiagnosticStruct)
        status = _call(library, "oar_create", C.addressof(config), frame.handle(library), C.byref(self._handle),
                       C.addressof(d))
        if status != OK:
            raise Error("oar_create", status, diagnostic_dict(d))
        self._refresh_output(target)

    def _refresh_output(self, target: str) -> None:
        library = self.library
        info = sized(OarInfo)
        _check(library, "oar_info", _call(library, "oar_info", self._handle, C.addressof(info)))
        channels = []
        for c in range(info.channel_count):
            v = sized(OarChannelView)
            _check(library, "oar_channel", _call(library, "oar_channel", self._handle, c, C.addressof(v)))
            channels.append(OarChannel(_text(v.name), speaker(v.speaker) if v.speaker_known else None))
        self.target, self.channels = target, tuple(channels)
        self.delay_samples, self.tail_samples = info.delay_samples, info.tail_samples
        self.position_update_samples = info.position_update_samples

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def close(self) -> None:
        if self._handle:
            handle, self._handle = self._handle, P()
            _call(self.library, "renderer_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("renderer is closed")
        return self._handle

    def _fail(self, operation: str, status: int):
        d = sized(DiagnosticStruct)
        diagnostic = None
        if _call(self.library, "renderer_diagnostic", self._handle, C.addressof(d)) == OK:
            diagnostic = diagnostic_dict(d)
        raise Error(operation, status, diagnostic)

    def add_head_pose(self, sample: int, pose) -> None:
        """Adds the listener's head pose at a sample of the frames' clock to a renderer for
        binaural, as ooa.render.Renderer.add_head_pose. Head-locked elements and those
        rendered as stereo turn with the head."""
        add_head_pose(self, sample, pose)

    def set_speaker_target(self, target: str, previous: IamfFrame) -> None:
        """Switch loudspeaker layouts on a worker before the next frame (ABI 1.119).

        Pass the last frame successfully processed by this renderer, still
        held by the caller. The renderer borrows it to restore the position
        transition and keeps the next sample clock. Both layouts must be
        loudspeaker targets. Read channels again after a successful switch.
        """
        layout = _target_id(self.library, target)
        frame = previous.handle(self.library)
        status = _call(self.library, "oar_set_speaker_target", self._live(), layout, frame)
        if status != OK:
            self._fail("oar_set_speaker_target", status)
        self._refresh_output(target)

    def process(self, frame: IamfFrame) -> RenderedBlock:
        handle = frame.handle(self.library)
        capacity = frame.info().sample_count
        return render_call(self.library, len(self.channels), capacity, lambda buffer, result: _call(
            self.library, "renderer_process", self._live(), handle, buffer, result),
                           lambda status: self._fail("renderer_process", status))

    def drain(self) -> Optional[RenderedBlock]:
        return render_call(self.library, len(self.channels), max(self.tail_samples, 1), lambda buffer, result: _call(
            self.library, "renderer_drain_audio", self._live(), buffer, result),
                           lambda status: self._fail("renderer_drain_audio", status))

    def reset(self, epoch: int) -> None:
        """Clears the filter history for a replay of the same generation."""
        status = _call(self.library, "renderer_reset", self._live(), unsigned("epoch", epoch, 64))
        if status != OK:
            self._fail("renderer_reset", status)


# The descriptor catalogue (ABI 1.5).

@dataclass(frozen=True)
class IamfCodec:
    id: int
    codec: str  # codec_id: ipcm, Opus, mp4a or fLaC.
    samples_per_frame: int
    roll_distance: int
    decoded: bool  # Whether this library decodes it.
    sample_rate: Optional[int]  # LPCM.
    sample_size: Optional[int]


@dataclass(frozen=True)
class IamfAudioElement:
    id: int
    type: str
    codec_config_id: int
    substreams: Tuple[int, ...]
    channels: int
    layers: int
    loudspeaker_layout: Optional[int]


@dataclass(frozen=True)
class IamfMixElement:
    element_id: int
    annotations: Tuple[str, ...]  # One per presentation label.
    headphones_rendering_mode: int
    binaural_filter_profile: int
    mix_gain_parameter_id: int
    default_mix_gain_db: float


@dataclass(frozen=True)
class IamfLayout:
    layout_type: int  # 2: loudspeakers of sound_system, 3: binaural.
    sound_system: Optional[int]


@dataclass(frozen=True)
class IamfSubMix:
    elements: Tuple[IamfMixElement, ...]
    layouts: Tuple[IamfLayout, ...]
    output_mix_gain_parameter_id: int
    default_output_mix_gain_db: float


@dataclass(frozen=True)
class IamfPresentation:
    id: int
    labels: Tuple[Tuple[str, str], ...]  # (language, text)
    sub_mixes: Tuple[IamfSubMix, ...]
    supported: bool  # Whether an IamfReader for this presentation configures it.
    support: Optional[dict]  # Otherwise the reader's status, stage, element and message.


@dataclass(frozen=True)
class IamfCatalogue:
    primary_profile: int
    additional_profile: int
    descriptor_bytes: int  # Where the first data OBU begins.
    codecs: Tuple[IamfCodec, ...]
    elements: Tuple[IamfAudioElement, ...]
    presentations: Tuple[IamfPresentation, ...]


def catalogue(library, data, *, at_end: bool = True) -> Optional[IamfCatalogue]:
    """What a stream's descriptor OBUs offer, before decoding; None when the
    bytes stop inside them and at_end is false."""
    library.require("iamf_decode")
    view = memoryview(data).cast("B")
    buffer = (C.c_char * len(view)).from_buffer_copy(view) if len(view) else None
    probe = sized(ProbeInput)
    probe.bytes = C.addressof(buffer) if buffer else None
    probe.byte_count = len(view)
    probe.at_end = 1 if at_end else 0
    handle, d = P(), sized(DiagnosticStruct)
    status = _call(library, "iamf_catalogue_create", C.addressof(probe), C.byref(handle), C.addressof(d))
    if status == NEED_INPUT:
        return None
    if status != OK:
        raise Error("iamf_catalogue_create", status, diagnostic_dict(d))
    try:
        return _copy_catalogue(library, handle)
    finally:
        _call(library, "iamf_catalogue_release", handle)


def _copy_catalogue(lib, c) -> IamfCatalogue:
    info = sized(CatalogueView)
    _check(lib, "iamf_catalogue_info", _call(lib, "iamf_catalogue_info", c, C.addressof(info)))
    codecs, elements, presentations = [], [], []
    for i in range(info.codec_count):
        v = sized(CodecView)
        _check(lib, "iamf_codec", _call(lib, "iamf_codec", c, i, C.addressof(v)))
        codecs.append(IamfCodec(v.id, _text(v.codec), v.samples_per_frame, v.roll_distance, bool(v.decoded),
                                v.sample_rate if v.sample_rate_known else None,
                                v.sample_size if v.sample_size_known else None))
    for i in range(info.element_count):
        v = sized(AudioElementView)
        _check(lib, "iamf_audio_element", _call(lib, "iamf_audio_element", c, i, C.addressof(v)))
        elements.append(IamfAudioElement(v.id, _name(ELEMENT_TYPES, v.type), v.codec_config_id,
                                         tuple(v.substreams[n] for n in range(v.substream_count)), v.channels,
                                         v.layers, v.loudspeaker_layout if v.loudspeaker_layout_known else None))
    for p in range(info.presentation_count):
        v = sized(PresentationView)
        _check(lib, "iamf_presentation", _call(lib, "iamf_presentation", c, p, C.addressof(v)))
        labels = tuple((_text(v.labels[n].language), _text(v.labels[n].text)) for n in range(v.label_count))
        mixes = []
        for s in range(v.sub_mix_count):
            m = sized(SubMixView)
            _check(lib, "iamf_sub_mix", _call(lib, "iamf_sub_mix", c, p, s, C.addressof(m)))
            entries, layouts = [], []
            for e in range(m.element_count):
                x = sized(MixElementView)
                _check(lib, "iamf_mix_element", _call(lib, "iamf_mix_element", c, p, s, e, C.addressof(x)))
                entries.append(IamfMixElement(x.element_id,
                                              tuple(_text(x.annotations[n]) for n in range(x.annotation_count)),
                                              x.headphones_rendering_mode, x.binaural_filter_profile,
                                              x.mix_gain_parameter_id, x.default_mix_gain_db))
            for n in range(m.layout_count):
                y = sized(LayoutView)
                _check(lib, "iamf_mix_layout", _call(lib, "iamf_mix_layout", c, p, s, n, C.addressof(y)))
                layouts.append(IamfLayout(y.layout_type, y.sound_system if y.sound_system_known else None))
            mixes.append(IamfSubMix(tuple(entries), tuple(layouts), m.output_mix_gain_parameter_id,
                                    m.default_output_mix_gain_db))
        support = None
        if v.support != OK:
            support = {"status": v.support, "status_name": STATUS_NAMES.get(v.support, str(v.support)),
                       "stage": _name(STAGES, v.support_stage),
                       "element": v.support_element if v.support_element_known else None,
                       "message": _text(v.support_message)}
        presentations.append(IamfPresentation(v.id, labels, tuple(mixes), v.support == OK, support))
    return IamfCatalogue(info.primary_profile, info.additional_profile, info.descriptor_bytes, tuple(codecs),
                         tuple(elements), tuple(presentations))
