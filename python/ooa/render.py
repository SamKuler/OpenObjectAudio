# SPDX-License-Identifier: Apache-2.0
"""Scene and native OAMD rendering through libooa's C interface.

Renderer.process() takes a NativeFrame, whose reference the caller keeps,
or a Python-owned SceneFrame, which is first recreated in libooa with
frame_create (beds, physical and ADM objects, ADM DirectSpeakers and HOA).
Every RenderedBlock it returns belongs to Python.
"""
from __future__ import annotations

import array
import ctypes as C
from contextlib import nullcontext
from dataclasses import dataclass
import sys
from typing import Literal, Optional, Sequence, Tuple, Union

from . import (END, F64, FRAME_LAYOUT_MIXES, FRAME_OUTPUT_GAINS, I32, I64, OK, OUT_HEADER, P,
               NATIVE_RENDER_PROFILES as NATIVE_PROFILES, OAMD_RENDER,
               RENDER_CLONE_HEAD_POSES, SCENE_ADAPT_BED, SCENE_CLONEABLE, STAGES, STATUS_NAMES, U32, U64,
               Array, CapabilityError, ClosedError, DiagnosticStruct, Error, Range, Speaker, SpeakerStruct, signed,
               sized, speaker, unsigned)
from .scene import (CARTESIAN_BOUNDS, DIRECT_SPEAKER_FIELDS, EDGES, ELEMENT_KINDS, ELEMENT_TAIL_FIELDS,
                    HOA_NORMALIZATIONS, IAMF_SHAPES, UPDATE_KINDS,
                    CartesianScreen, EndpointStruct, ExtentStruct, FractionStruct, HoaComponentStruct, IamfCurve,
                    IamfCurveStruct, IamfGainSubblockStruct, IamfGainTrackStruct, IamfPositionStruct, NativeFrame,
                    LayoutMix, LayoutMixStruct, MixTermStruct, ObjectParamsStruct, OptionalDouble, OutputGainStruct,
                    PointControls, PointControlsStruct, PointGeometry, PointGeometryStruct, PointRadiusStruct,
                    PointSpreadStruct, PolarScreen, PolarZone, SceneFrame, ScreenStruct, Vec3, ZoneStruct,
                    _has_field, screen_struct)

BUFFER_TOO_SMALL = -1
LAYOUT_CUSTOM = 0
POLAR_PROFILE = "ooa-polar-v1"
FRAME_GAIN_SMOOTHING = 1
FRAME_POINT_GEOMETRY = 4
FRAME_HOA_NFC = 8
FRAME_HOA_COMPONENT_GAIN = 512
FRAME_ADM_CARTESIAN_DIRECT = 128
FRAME_RESET_GAIN_HISTORY = 16777216
FRAME_POINT_CONTROLS = 2147483648
RENDER_HOA_NFC = 8
RENDER_PSR_5_1 = 16
RENDER_PSR_AUTO = 32
RENDER_ADM_ALLOCENTRIC = 64
RENDER_ADM_ALLOCENTRIC_DIRECT = 128
RENDER_DTS_UHD_V1 = 0x80000000  # RenderConfig only.
DTS_DRC_MODES = ("off", "low", "medium", "high")
DTS_DRC_STATUSES = ("disabled", "missing", "pending", "default", "none", "preset", "applied")
# Named layouts by the names the CLI uses: (ooa_layout value, channels).
LAYOUTS = {"2.0": (1, 2), "5.1": (2, 6), "5.1.2-top-front": (3, 8), "5.1.2": (4, 8), "7.1.2": (5, 10),
           "7.1": (6, 8), "5.1.4": (7, 10), "7.1.4": (8, 12), "9.1.6": (9, 16), "binaural": (10, 2),
           "7.1.6": (11, 14), "9.1.4": (12, 14), "9.1": (13, 10), "9.1.2": (14, 12), "5.1.6": (15, 12)}
PROFILES = {"scene": 0, "oamd": 1}


class AudioBuffer(C.Structure):
    _fields_ = [("struct_size", U32), ("channel_count", U32), ("frame_capacity", U32),
                ("planes", C.POINTER(C.POINTER(C.c_float))), ("sample_strides", C.POINTER(U32))]


class DtsPlaybackConfig(C.Structure):
    _fields_ = [("target_known", U32), ("drc", U32), ("target_loudness", F64)]


class DtsPlaybackView(C.Structure):
    _fields_ = [("active", U32), ("presentation_index", U32), ("loudness_known", U32),
                ("drc", U32), ("drc_status", U32), ("curve_index", U32), ("custom_smoothing", U32),
                ("measured_loudness", F64), ("normalization_db", F64), ("drc_min_db", F64), ("drc_max_db", F64)]


class RenderResult(C.Structure):
    _fields_ = OUT_HEADER + [("required_frames", U32), ("committed_frames", U32), ("output_frames", U32),
                             ("start_sample", I64), ("epoch", U64), ("codec_valid", Range), ("delay_samples", U32),
                             ("filter_tail", U32), ("native_profile_known", U32), ("native_profile", U32),
                             ("dts_playback", DtsPlaybackView)]


class RenderConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("profile", U32), ("sample_rate", U32),
                ("epoch", U64), ("layout", U32), ("speakers", Array), ("screen_known", U32),
                ("screen_bottom_left", Vec3), ("screen_width", F64), ("screen_height", F64),
                ("cold_start_first_target", U32), ("reserved_v1_padding", U32), ("native_profile_known", U32),
                ("native_profile", U32), ("adm_screen_mode", U32), ("adm_screen_reserved", U32),
                ("adm_screen", C.POINTER(ScreenStruct)), ("decorrelation", U32), ("decorrelation_reserved", U32),
                ("binaural_block_samples", U32), ("binaural_reserved", U32), ("binaural_filters", C.c_char_p),
                ("dts_playback", DtsPlaybackConfig), ("hoa_playback_distance_m", F64)]


class FrameRenderQuery(C.Structure):
    _fields_ = [("struct_size", U32), ("mode", U32), ("render", P), ("oar", P)]


class FrameRenderView(C.Structure):
    _fields_ = OUT_HEADER + [("support", U32), ("status", I32), ("stage", U32), ("detail", I32),
                             ("channel_count", U32), ("delay_samples", U32), ("native_profile_known", U32),
                             ("native_profile", U32), ("element_known", U32), ("slot_known", U32),
                             ("issue_known", U32), ("native_issue", U32), ("element_index", U64), ("slot_index", U64)]


class BinauralFiltersView(C.Structure):
    _fields_ = OUT_HEADER + [("name", C.c_char_p), ("description", C.c_char_p), ("source", C.c_char_p),
                             ("sha256", C.c_char_p), ("sample_rate", U32), ("length", U32), ("ambisonic_order", U32),
                             ("iamf_profile", U32), ("count", U32)]


class HeadPoseStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("reserved", U32), ("sample", I64), ("w", F64), ("x", F64), ("y", F64),
                ("z", F64)]


def add_head_pose(renderer, sample: int, pose: Sequence[float]) -> None:
    value = sized(HeadPoseStruct)
    value.sample = signed("sample", sample, 64)
    value.w, value.x, value.y, value.z = pose
    status = _call(renderer.library, "renderer_add_head_pose", renderer._live(), C.addressof(value))
    if status != OK:
        raise Error("renderer_add_head_pose", status)


class SpeakerView(C.Structure):
    _fields_ = OUT_HEADER + [("speaker", SpeakerStruct)]


class PlaneDesc(C.Structure):
    _fields_ = [("struct_size", U32), ("signal_id", U64), ("samples", C.POINTER(C.c_float)), ("sample_stride", U32)]


class Motion(C.Structure):
    _fields_ = [("struct_size", U32), ("kind", U32), ("begin_sample", I64), ("end_sample", I64),
                ("first", EndpointStruct), ("last", EndpointStruct), ("begin_fraction", FractionStruct),
                ("end_fraction", FractionStruct), ("first_extent", ExtentStruct), ("last_extent", ExtentStruct),
                ("first_params", C.POINTER(ObjectParamsStruct)), ("last_params", C.POINTER(ObjectParamsStruct)),
                ("first_diffuse", F64), ("last_diffuse", F64), ("iamf_position", C.POINTER(IamfPositionStruct))]


class DirectSpeakerDesc(C.Structure):
    _fields_ = [("struct_size", U32), ("reserved", U32)] + DIRECT_SPEAKER_FIELDS


class ElementDesc(C.Structure):
    _fields_ = [("struct_size", U32), ("kind", U32), ("element_id", U64), ("signal_ids", C.POINTER(U64)),
                ("signal_count", U32), ("speakers", Array), ("motions", Array), ("surround_side_pair", U32),
                ("adm_direct_speaker", C.POINTER(DirectSpeakerDesc)), ("iamf_gains", Array),
                ("hoa_components", Array), ("hoa_normalization", U32), ("reserved_hoa", U32),
                ("gain_smoothing", F64), ("reset_gain_history", U32), ("layout_mixes", Array)] + ELEMENT_TAIL_FIELDS


class FrameDesc(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("epoch", U64), ("sample_rate", U32),
                ("sample_count", U32), ("start_sample", I64), ("codec_valid", Range), ("planes", Array),
                ("elements", Array), ("output_gains", Array)]


SIGNATURES = {
    "frame_create": (I32, P, P), "renderer_create": (I32, P, P), "renderer_destroy": (None, P),
    "renderer_process": (I32, P, P, P, P), "renderer_drain_audio": (I32, P, P, P), "renderer_drain": (I32, P, P),
    "renderer_reset": (I32, P, U64), "renderer_diagnostic": (I32, P, P), "renderer_speaker": (I32, P, U32, P),
    "binaural_filters": (I32, U32, P), "renderer_set_binaural_filters": (I32, P, C.c_char_p),
    "renderer_add_head_pose": (I32, P, P)}


def _call(library, name: str, *args) -> int:
    return library.call_typed(name, SIGNATURES[name], *args)


def _diagnostic(d: DiagnosticStruct) -> dict:
    known = lambda flag, value: value if flag else None  # noqa: E731
    return {"status": d.status, "status_name": STATUS_NAMES.get(d.status, str(d.status)),
            "stage": STAGES[d.stage] if d.stage < len(STAGES) else str(d.stage),
            "byte": known(d.byte_known, d.source_byte_offset), "sample": known(d.sample_known, d.sample),
            "element": known(d.element_known, d.element_index),
            "message": d.message.decode(errors="replace") if d.message else None}


@dataclass(frozen=True)
class FrameRenderInfo:
    """One cold-start attempt. Unresolved binding or renderer state yields
    unknown. Only a successful attempt reports output channels and delay."""
    support: Literal["unknown", "yes", "no"]
    status: int
    stage: str
    detail: int
    channel_count: Optional[int]
    delay_samples: Optional[int]
    native_profile: Optional[int]
    element_index: Optional[int]
    slot_index: Optional[int]
    native_issue: Optional[int]

    @property
    def status_name(self) -> str:
        return STATUS_NAMES.get(self.status, str(self.status))


def _query_frame_render(library, frame, layout, mode, profile, options) -> FrameRenderInfo:
    call = library._entry("query_frame_render")
    if not isinstance(frame, (NativeFrame, SceneFrame)):
        raise TypeError("query_frame_render requires a NativeFrame or SceneFrame")
    if mode not in ("process", "prepare"):
        raise ValueError("mode must be process or prepare")
    request, view = sized(FrameRenderQuery), sized(FrameRenderView)
    request.mode = int(mode == "prepare")
    if profile == "oar":
        from .iamf import OarRenderer
        config = OarRenderer._config(library, layout, check_capabilities=False, **options)
        request.oar = C.addressof(config)
    else:
        info = frame if isinstance(frame, SceneFrame) else frame.info()
        options.setdefault("sample_rate", info.sample_rate)
        options.setdefault("epoch", info.epoch)
        config, _, _, _ = Renderer._config(library, layout, check_capabilities=False, profile=profile, **options)
        request.render = C.addressof(config)
    with (create_native(library, frame) if isinstance(frame, SceneFrame) else nullcontext(frame)) as native:
        status = call(native.handle(library), C.byref(request), C.byref(view))
    if status != OK:
        raise Error("query_frame_render", status)
    support = ("unknown", "yes", "no")[view.support]
    return FrameRenderInfo(support, view.status, STAGES[view.stage] if view.stage < len(STAGES) else str(view.stage),
                           view.detail, view.channel_count if support == "yes" else None,
                           view.delay_samples if support == "yes" else None,
                           view.native_profile if view.native_profile_known else None,
                           view.element_index if view.element_known else None,
                           view.slot_index if view.slot_known else None,
                           view.native_issue if view.issue_known else None)


@dataclass(frozen=True)
class BinauralFilterSet:
    """A named set of binaural impulse responses: length samples at sample_rate for
    each ear, Ambisonic order up to ambisonic_order and AmbiX component. sha256
    is over the set's files, source the pinned project and revision."""
    name: str
    description: str
    source: str
    sha256: str
    sample_rate: int
    length: int
    ambisonic_order: int
    iamf_profile: int


def binaural_filters(library) -> Tuple[BinauralFilterSet, ...]:
    library.require("oar_render")
    sets = []
    while True:
        view = sized(BinauralFiltersView)
        try:
            status = _call(library, "binaural_filters", len(sets), C.addressof(view))
        except Error as error:
            if error.status == -10:  # The initial binaural renderer predates the filter catalogue.
                return ()
            raise
        if status != OK:
            raise Error("binaural_filters", status)
        sets.append(BinauralFilterSet(view.name.decode(), view.description.decode(), view.source.decode(),
                                      view.sha256.decode(), view.sample_rate, view.length, view.ambisonic_order,
                                      view.iamf_profile))
        if len(sets) >= view.count:
            return tuple(sets)


@dataclass(frozen=True)
class DtsPlaybackInfo:
    """Per-input report for ooa_dts_uhd_v1, before any output filter delay."""
    presentation_index: int
    drc: str
    drc_status: str
    measured_loudness: Optional[float]
    normalization_db: float
    drc_min_db: float
    drc_max_db: float
    curve_index: Optional[int] = None
    custom_smoothing: Optional[bool] = None


def _dts_playback(result: RenderResult) -> Optional[DtsPlaybackInfo]:
    if not _has_field(result, "dts_playback") or not result.dts_playback.active:
        return None
    report = result.dts_playback
    status = DTS_DRC_STATUSES[report.drc_status]
    return DtsPlaybackInfo(report.presentation_index, DTS_DRC_MODES[report.drc], status,
                           report.measured_loudness if report.loudness_known else None,
                           report.normalization_db, report.drc_min_db, report.drc_max_db,
                           report.curve_index if status in ("none", "preset", "applied") else None,
                           bool(report.custom_smoothing) if status == "applied" else None)


@dataclass(frozen=True)
class RenderedBlock:
    """Rendered PCM owned by Python, one array('f') per output channel."""
    start_sample: int
    codec_valid: Tuple[Optional[int], Optional[int]]  # Frame-relative; None is an open edge.
    planes: Tuple[array.array, ...]
    native_profile: Optional[int] = None  # The native OAMD algorithm that rendered it, when one did.
    delay_samples: int = 0  # Renderer delay, separate from the decoder's delay.
    filter_tail: bool = False  # Includes both decoder tail frames and the renderer's drain output.
    dts_playback: Optional[DtsPlaybackInfo] = None

    @property
    def sample_count(self) -> int:
        return len(self.planes[0]) if self.planes else 0

    def valid(self) -> Tuple[array.array, ...]:
        """The planes cut to codec_valid. For delayed binaural audio, join the
        full blocks and drain output before applying the delay and trimming."""
        begin = self.codec_valid[0] or 0
        end = self.sample_count if self.codec_valid[1] is None else self.codec_valid[1]
        return tuple(p[begin:end] for p in self.planes)


def render_call(library, channels: int, capacity: int, call, fail) -> Optional[RenderedBlock]:
    """Runs a process or drain call into fresh planes, retrying once with the capacity
    the renderer asks for; None at END."""
    for _ in range(2):
        planes = [(C.c_float * max(capacity, 1))() for _ in range(channels)]
        pointers = (C.POINTER(C.c_float) * channels)(*[C.cast(p, C.POINTER(C.c_float)) for p in planes])
        buffer = sized(AudioBuffer)
        buffer.channel_count = channels
        buffer.frame_capacity = capacity
        buffer.planes = pointers
        result = sized(RenderResult)
        status = call(C.addressof(buffer), C.addressof(result))
        if status == BUFFER_TOO_SMALL and result.required_frames > capacity:
            capacity = result.required_frames
            continue
        if status == END:
            return None
        if status != OK:
            fail(status)
        copies = []
        for p in planes:
            values = array.array("f")
            if result.output_frames:
                values.frombytes(C.string_at(p, result.output_frames * C.sizeof(C.c_float)))
            copies.append(values)
        valid = result.codec_valid
        return RenderedBlock(result.start_sample, (valid.begin if valid.begin_known else None,
                                                   valid.end if valid.end_known else None), tuple(copies),
                             result.native_profile if result.native_profile_known else None,
                             result.delay_samples, bool(result.filter_tail), _dts_playback(result))
    fail(BUFFER_TOO_SMALL)


def _fraction(part) -> FractionStruct:
    return FractionStruct(unsigned("fraction numerator", part.numerator, 64),
                          unsigned("fraction denominator", part.denominator, 64))


def _speaker_entries(speakers: Sequence[Speaker]):
    values = (SpeakerStruct * len(speakers))()
    for entry, speaker in zip(values, speakers):
        entry.struct_size = C.sizeof(SpeakerStruct)
        entry.role = unsigned("speaker role", speaker.role, 32)
        entry.custom_id = unsigned("speaker custom_id", speaker.custom_id, 32)
        if speaker.position is not None:
            entry.position_known = 1
            entry.azimuth, entry.elevation, entry.distance = speaker.position
    return values


def _speaker_view(values) -> Array:
    return Array(C.addressof(values), len(values), C.sizeof(SpeakerStruct))


def _speaker_array(speakers: Sequence[Speaker], keep: list) -> Array:
    values = _speaker_entries(speakers)
    keep.append(values)
    return _speaker_view(values)


def _set_custom_layout(config, layout, native_profile=None) -> tuple[Speaker, ...]:
    """The configuration owns the C entries through create/open/export.
    The immutable Python snapshot survives both the caller's list and the config."""
    if native_profile not in (None, POLAR_PROFILE):
        raise ValueError(f"custom speakers require native_profile {POLAR_PROFILE}")
    if not isinstance(layout, Sequence):
        raise TypeError("layout must be a name or a sequence of Speaker values")
    if not 1 <= len(layout) <= 64:
        raise ValueError("a custom layout requires 1 to 64 speakers")
    layout = tuple(layout)
    if not all(isinstance(value, Speaker) for value in layout):
        raise TypeError("custom layouts require Speaker values")
    config._speaker_storage = values = _speaker_entries(layout)
    config.speakers = _speaker_view(values)
    return tuple(speaker(entry) for entry in values)


def _layout_mix_array(mixes: Sequence[LayoutMix], keep: list) -> Array:
    values = (LayoutMixStruct * len(mixes))()
    for entry, mix in zip(values, mixes):
        entry.struct_size = C.sizeof(LayoutMixStruct)
        entry.begin = unsigned("mix begin", mix.begin, 32)
        entry.end = unsigned("mix end", mix.end, 32)
        entry.extend, entry.fallback = int(mix.extend), int(mix.fallback)
        entry.speakers = _speaker_array(mix.speakers, keep)
        terms = (MixTermStruct * len(mix.terms))()
        for value, term in zip(terms, mix.terms):
            value.struct_size = C.sizeof(MixTermStruct)
            value.signal_id = unsigned("mix signal_id", term.signal_id, 64)
            value.output = unsigned("mix output", term.output, 32)
            value.gain = term.gain
        keep.append(terms)
        entry.terms = Array(C.cast(terms, P), len(terms), C.sizeof(MixTermStruct))
    keep.append(values)
    return Array(C.cast(values, P), len(values), C.sizeof(LayoutMixStruct))


def _point_controls(controls: PointControls, keep: list) -> PointControlsStruct:
    spreads = (PointSpreadStruct * len(controls.spreads))()
    for value, spread in zip(spreads, controls.spreads):
        value.struct_size = C.sizeof(PointSpreadStruct)
        value.begin = unsigned("spread begin", spread.begin, 32)
        value.end = unsigned("spread end", spread.end, 32)
        value.first, value.second = spread.first, spread.second
    keep.append(spreads)
    return PointControlsStruct(C.sizeof(PointControlsStruct), int(controls.arc_cap), controls.snap_angle,
                               _speaker_array(controls.excluded, keep),
                               Array(C.cast(spreads, P), len(spreads), C.sizeof(PointSpreadStruct)))


def _point_geometry(geometry: PointGeometry, keep: list) -> PointGeometryStruct:
    radii = (PointRadiusStruct * len(geometry.radii))()
    for value, interval in zip(radii, geometry.radii):
        value.struct_size = C.sizeof(PointRadiusStruct)
        value.begin = unsigned("radius begin", interval.begin, 32)
        value.end = unsigned("radius end", interval.end, 32)
        value.radius, value.radius_aux = interval.radius, interval.radius_aux
    keep.append(radii)
    result = sized(PointGeometryStruct)
    if geometry.screen is not None:
        result.screen_linked = 1
        result.width_azimuth = geometry.screen.width_azimuth
        result.aspect_ratio = geometry.screen.aspect_ratio
    result.radii = Array(C.cast(radii, P), len(radii), C.sizeof(PointRadiusStruct))
    return result


def _hoa_nonnegative(name: str, value: float) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise TypeError(f"{name} must be a number")
    if not 0 <= value <= sys.float_info.max:
        raise ValueError(f"{name} must be finite and nonnegative")
    return float(value)


def create_native(library, frame: SceneFrame) -> NativeFrame:
    """Recreates a Python-owned SceneFrame in libooa (frame_create copies everything)."""
    if frame.binding_unresolved:
        raise Error("frame_create", -5)
    if frame.output_gains and library.abi < (1, 27):
        raise CapabilityError("frame_output_gains")
    sample_count = unsigned("sample_count", frame.sample_count, 32)
    plane_count = unsigned("plane_count", len(frame.planes), 32)
    if len(frame.signal_ids) != plane_count:
        raise ValueError("signal_ids and planes must have the same length")
    keep = []  # ctypes storage alive until frame_create returns.
    planes = (PlaneDesc * plane_count)()
    for i, (signal_id, values) in enumerate(zip(frame.signal_ids, frame.planes)):
        signal_id = unsigned("signal_id", signal_id, 64)
        if not isinstance(values, array.array) or values.typecode != "f" or values.itemsize != C.sizeof(C.c_float):
            raise TypeError(f"PCM plane {i} must be a float32 array('f')")
        if len(values) < sample_count:
            raise ValueError(f"PCM plane {i} must contain at least {sample_count} samples")
        storage = (C.c_float * sample_count).from_buffer_copy(values) if sample_count else (C.c_float * 1)()
        keep.append(storage)
        planes[i] = PlaneDesc(C.sizeof(PlaneDesc), signal_id, C.cast(storage, C.POINTER(C.c_float)), 1)
    elements = (ElementDesc * len(frame.elements))()
    required_flags = 0
    for i, element in enumerate(frame.elements):
        if element.kind not in ("direct_speakers", "object", "adm_direct_speaker", "hoa"):
            raise ValueError(f"frame_create cannot describe {element.kind} elements; render the native frame")
        ids = (U64 * len(element.signal_ids))(*(unsigned("signal_id", s, 64) for s in element.signal_ids))
        desc = ElementDesc(C.sizeof(ElementDesc), ELEMENT_KINDS.index(element.kind),
                           unsigned("element_id", element.id, 64),
                           C.cast(ids, C.POINTER(U64)), len(element.signal_ids))
        desc.surround_side_pair = int(element.surround_side_pair)
        desc.hoa_nfc_ref_dist = _hoa_nonnegative("hoa_nfc_ref_dist", element.hoa_nfc_ref_dist)
        if desc.hoa_nfc_ref_dist:
            if element.kind != "hoa":
                raise ValueError("hoa_nfc_ref_dist requires an HOA element")
            if library.abi < (1, 54):
                raise CapabilityError("hoa_nfc")
            required_flags |= FRAME_HOA_NFC
        desc.gain_smoothing = element.gain_smoothing
        if element.reset_gain_history:
            desc.reset_gain_history = 1
            required_flags |= FRAME_GAIN_SMOOTHING | FRAME_RESET_GAIN_HISTORY
        elif desc.gain_smoothing:
            required_flags |= FRAME_GAIN_SMOOTHING
        keep.append(ids)
        if element.point_geometry is not None:
            if library.abi < (1, 35):
                raise CapabilityError("point_geometry")
            required_flags |= FRAME_POINT_GEOMETRY
            geometry = _point_geometry(element.point_geometry, keep)
            keep.append(geometry)
            desc.point_geometry = C.pointer(geometry)
        if element.point_controls is not None:
            if library.abi < (1, 34):
                raise CapabilityError("point_controls")
            required_flags |= FRAME_POINT_CONTROLS
            controls = _point_controls(element.point_controls, keep)
            keep.append(controls)
            desc.point_controls = C.pointer(controls)
        if element.layout_mixes:
            if element.kind == "object" and library.abi < (1, 33):
                raise CapabilityError("point_layout_mixes")
            if element.gain_smoothing and library.abi < (1, 32):
                raise CapabilityError("layout_mix_smoothing")
            required_flags |= FRAME_LAYOUT_MIXES
            desc.layout_mixes = _layout_mix_array(element.layout_mixes, keep)
        if element.kind == "direct_speakers":
            desc.speakers = _speaker_array(element.speakers, keep)
        elif element.kind == "object":
            updates = [u for u in frame.updates if u.element_id == element.id]
            motions = (Motion * len(updates))()
            for n, u in enumerate(updates):
                m = motions[n]
                m.struct_size, m.kind = C.sizeof(Motion), UPDATE_KINDS.index(u.kind)
                m.begin_sample = signed("begin_sample", u.begin_sample, 64)
                m.end_sample = signed("end_sample", u.end_sample, 64)
                m.first = EndpointStruct(Vec3(*u.first.position), u.first.gain)
                m.last = EndpointStruct(Vec3(*u.last.position), u.last.gain)
                m.first_extent, m.last_extent = ExtentStruct(*u.first.extent), ExtentStruct(*u.last.extent)
                m.first_diffuse, m.last_diffuse = u.first.diffuse, u.last.diffuse
                for name, endpoint in (("first_params", u.first), ("last_params", u.last)):
                    params = _object_params(endpoint, keep)
                    if params is not None:
                        keep.append(params)
                        setattr(m, name, C.pointer(params))
                if u.kind in ("adm_polar", "adm_cartesian"):
                    m.begin_fraction = _fraction(u.begin_sample - u.begin_time)
                    m.end_fraction = _fraction(u.end_sample - u.end_time)
                if u.iamf_position is not None:
                    position = IamfPositionStruct(C.sizeof(IamfPositionStruct),
                                                  1 if u.iamf_position.coordinates == "polar" else 2)
                    for c, v in enumerate(u.iamf_position.values):
                        position.values[c] = _iamf_curve_struct(v)
                    keep.append(position)
                    m.iamf_position = C.pointer(position)
            keep.append(motions)
            desc.motions = Array(C.cast(motions, P), len(updates), C.sizeof(Motion))
        elif element.kind == "hoa":
            components = (HoaComponentStruct * len(element.hoa_components))()
            for n, c in enumerate(element.hoa_components):
                order = unsigned("HOA order", c.order, 32)
                components[n] = HoaComponentStruct(C.sizeof(HoaComponentStruct), order,
                                                   signed("HOA degree", c.degree, 32), 0)
            gains = [_hoa_nonnegative("HOA component gain", c.gain) for c in element.hoa_components]
            if any(gain != 1.0 for gain in gains):
                if library.abi < (1, 117):
                    raise CapabilityError("hoa_component_gain")
                required_flags |= FRAME_HOA_COMPONENT_GAIN
                levels = (F64 * len(gains))(*gains)
                keep.append(levels)
                desc.hoa_component_gains = levels
            keep.append(components)
            desc.hoa_components = Array(C.cast(components, P), len(element.hoa_components),
                                        C.sizeof(HoaComponentStruct))
            desc.hoa_normalization = HOA_NORMALIZATIONS.index(element.hoa_normalization)
        else:
            d = element.adm_direct_speaker
            labels = (C.c_char_p * max(len(d.labels), 1))(*[label.encode() for label in d.labels])
            pack = d.common_pack_id.encode() if d.common_pack_id is not None else None
            optional = lambda v: OptionalDouble(v is not None, v or 0.0)  # noqa: E731
            spec = DirectSpeakerDesc(C.sizeof(DirectSpeakerDesc), 0, d.azimuth, d.elevation, d.distance, d.gain,
                                     optional(d.azimuth_range[0]), optional(d.azimuth_range[1]),
                                     optional(d.elevation_range[0]), optional(d.elevation_range[1]),
                                     optional(d.distance_range[0]), optional(d.distance_range[1]),
                                     optional(d.low_pass), optional(d.high_pass), pack,
                                     C.cast(labels, C.POINTER(C.c_char_p)), len(d.labels))
            if d.cartesian is not None:
                spec.cartesian, spec.cartesian_position = 1, Vec3(*d.cartesian)
            if d.gain_ramp is not None:
                r = d.gain_ramp
                spec.gain_ramp, spec.ramp_first_gain = 1, r.first_gain
                spec.ramp_begin_sample = signed("ramp_begin_sample", r.begin_sample, 64)
                spec.ramp_end_sample = signed("ramp_end_sample", r.end_sample, 64)
                spec.ramp_begin_fraction = _fraction(r.begin_sample - r.begin_time)
                spec.ramp_end_fraction = _fraction(r.end_sample - r.end_time)
            spec.screen_edge_horizontal, spec.screen_edge_vertical = (EDGES.index(e) for e in d.screen_edge_lock)
            cartesian_controls = d.cartesian is not None and any(d.screen_edge_lock)
            for name in CARTESIAN_BOUNDS:
                value = getattr(d, name)
                if value is not None:
                    setattr(spec, name, OptionalDouble(1, value))
                    cartesian_controls = True
            if cartesian_controls:
                if library.abi < (1, 57):
                    raise CapabilityError("adm_allocentric_direct")
                required_flags |= FRAME_ADM_CARTESIAN_DIRECT
            keep.extend((labels, spec))
            desc.adm_direct_speaker = C.pointer(spec)
        if element.iamf_gains:  # Objects, beds and HOA elements.
            tracks = (IamfGainTrackStruct * len(element.iamf_gains))()
            for t, gain in enumerate(element.iamf_gains):
                subblocks = (IamfGainSubblockStruct * len(gain))()
                for n, b in enumerate(gain):
                    subblocks[n] = IamfGainSubblockStruct(C.sizeof(IamfGainSubblockStruct), 0,
                                                          signed("begin_sample", b.begin_sample, 64),
                                                          signed("end_sample", b.end_sample, 64),
                                                          _iamf_curve_struct(b.gain_db))
                keep.append(subblocks)
                tracks[t] = IamfGainTrackStruct(C.sizeof(IamfGainTrackStruct), 0,
                                                Array(C.cast(subblocks, P), len(gain), C.sizeof(IamfGainSubblockStruct)))
            keep.append(tracks)
            desc.iamf_gains = Array(C.cast(tracks, P), len(element.iamf_gains), C.sizeof(IamfGainTrackStruct))
        elements[i] = desc
    desc = sized(FrameDesc)
    desc.required_flags = required_flags
    desc.epoch = unsigned("epoch", frame.epoch, 64)
    desc.sample_rate = unsigned("sample_rate", frame.sample_rate, 32)
    desc.sample_count = sample_count
    desc.start_sample = signed("start_sample", frame.start_sample, 64)
    begin, end = frame.codec_valid
    desc.codec_valid = Range(begin is not None, end is not None,
                             0 if begin is None else unsigned("codec_valid begin", begin, 32),
                             0 if end is None else unsigned("codec_valid end", end, 32))
    desc.planes = Array(C.cast(planes, P), plane_count, C.sizeof(PlaneDesc))
    desc.elements = Array(C.cast(elements, P), len(frame.elements), C.sizeof(ElementDesc))
    if frame.output_gains:
        desc.required_flags |= FRAME_OUTPUT_GAINS
        count = unsigned("output gain count", len(frame.output_gains), 32)
        gains = (OutputGainStruct * count)()
        for i, (channels, gain) in enumerate(frame.output_gains):
            gains[i] = OutputGainStruct(C.sizeof(OutputGainStruct), unsigned("full_band_channels", channels, 32), gain)
        desc.output_gains = Array(C.cast(gains, P), count, C.sizeof(OutputGainStruct))
    out = P()
    status = _call(library, "frame_create", C.addressof(desc), C.byref(out))
    if status != OK:
        raise Error("frame_create", status)
    return NativeFrame(library, out)


def _iamf_curve_struct(curve: IamfCurve) -> IamfCurveStruct:
    return IamfCurveStruct(IAMF_SHAPES.index(curve.shape), 0, curve.start, curve.end, curve.control,
                           signed("control_sample", curve.control_sample, 64))


def _object_params(endpoint, keep: list) -> Optional[ObjectParamsStruct]:
    """The C processing parameters of an ADM polar endpoint, or None when it has none."""
    lock = endpoint.channel_lock
    if (lock is None and endpoint.divergence == (0.0, 0.0) and not endpoint.zone_exclusion and
            endpoint.screen_ref is None and endpoint.screen_edge_lock == (None, None)):
        return None
    params = ObjectParamsStruct()
    params.struct_size = C.sizeof(ObjectParamsStruct)
    if lock is not None:
        params.channel_lock = 1
        if lock.max_distance is not None:
            params.max_distance_known, params.max_distance = 1, lock.max_distance
    params.divergence, params.azimuth_range = endpoint.divergence
    if endpoint.zone_exclusion:
        zones = (ZoneStruct * len(endpoint.zone_exclusion))()
        for z, zone in zip(zones, endpoint.zone_exclusion):
            z.struct_size = C.sizeof(ZoneStruct)
            if isinstance(zone, PolarZone):
                z.min_elevation, z.max_elevation, z.min_azimuth, z.max_azimuth = (
                    zone.min_elevation, zone.max_elevation, zone.min_azimuth, zone.max_azimuth)
            else:
                z.kind = 1
                z.min_x, z.max_x, z.min_y, z.max_y, z.min_z, z.max_z = (
                    zone.min_x, zone.max_x, zone.min_y, zone.max_y, zone.min_z, zone.max_z)
        keep.append(zones)
        params.zones = Array(C.cast(zones, P), len(endpoint.zone_exclusion), C.sizeof(ZoneStruct))
    if endpoint.screen_ref is not None:
        reference = screen_struct(endpoint.screen_ref)
        keep.append(reference)
        params.screen_ref, params.reference_screen = 1, C.pointer(reference)
    params.screen_edge_horizontal, params.screen_edge_vertical = (EDGES.index(e) for e in endpoint.screen_edge_lock)
    return params


def filter_set(sets, name: str) -> BinauralFilterSet:
    if not sets:
        raise Error("binaural_filters", -10)
    for entry in sets:
        if name == entry.name:
            return entry
    raise ValueError(f"binaural filters must be one of {', '.join(s.name for s in sets)}")


def _set_named_filters(library, config, name: Optional[str], check_capabilities: bool) -> Optional[BinauralFilterSet]:
    try:
        sets = library.binaural_filters()
    except CapabilityError:
        if check_capabilities:
            raise
        # A query can still report the unavailable backend for this configuration.
        config.binaural_filters = name.encode() if name is not None else None
        return None
    if not sets and name is None:
        return None
    selected = filter_set(sets, "oar-ambient" if name is None else name)
    config.binaural_filters = selected.name.encode()
    return selected


def _set_external_filters(config, filters: tuple[Sequence[float], Sequence[float]]) -> None:
    """Keep both ACN/SN3D arrays on the ctypes config until the native call copies them."""
    left, right = filters
    count = len(left)
    if len(right) != count or count % 16 or not 16 <= count // 16 <= 2048:
        raise ValueError("each ear requires 16 responses of the same length, 16 to 2048 taps")
    ear = C.c_float * count
    config.binaural_left_acn = ear(*left)
    config.binaural_right_acn = ear(*right)
    config.binaural_values_per_ear = count


class Renderer:
    """A scene renderer (profile "scene", libear) or the native OAMD renderer
    (profile "oamd", optionally with a native_profile name) for one layout.

    For native OAMD, a sequence of 1 to 64 Speaker values selects
    ooa-polar-v1 and preserves the output order. Give each full-range
    speaker its (azimuth, elevation, distance) and each custom role a
    unique nonzero custom_id. Reported names follow the numeric roles.

    The renderer's epoch must match the frames'; reset(epoch) starts a new one.
    speakers gives the output order. Use as a context manager or call close().
    The scene profile's reproduction screen applies to ADM screenRef,
    screenEdgeLock and screen-linked physical points. Choose "default"
    (the BS.2076 screen), a PolarScreen or a CartesianScreen. None disables
    screen mapping and edge lock.

    Set decorrelate=True for ADM diffuse objects (BS.2127). This adds
    delay_samples of latency and drain() returns the remaining tail_samples.
    A diffuse object with decorrelation disabled raises ooa.Error.

    ABI 1.92 adds 7.1.6 (top sides) and 9.1.4 (front wides). Both deliver
    14 planes. For active ISF on those layouts or 9.1.6, ooa-isf-overlap-v1
    (ABI 1.93) uses an OOA approximation with the optional ISF tables.

    9.1 adds front wides to 7.1. The two extra speakers in 9.1.2 are top
    sides. 5.1.6 has top front, side and rear pairs. Use speakers to identify
    each plane, including the top front pair in 5.1.2-top-front and top
    side pair in 5.1.2.

    For scene loudspeakers, adapt_bed=True (ABI 1.22) routes unmatched bed
    channels by direction and omits LFE when the target has no LFE. By
    default all bed speakers must match the output by identity. ABI 1.135
    also accepts an ordered scene array with adapt_bed=True and at least
    one positioned custom speaker with a positive ID.

    adm_cartesian="polar" converts Cartesian positions to polar by default.
    Select "allocentric" for Cartesian Objects (ABI 1.56), "direct" for
    Cartesian DirectSpeakers or "all" for both (ABI 1.57). These modes
    apply to scene loudspeakers and binaural output. Cartesian speaker
    bounds and screen edge locks require "direct" or "all".

    Physical points use point_panner="ear" by default. Choose "psr-5.1"
    for 5.1 (ABI 1.54) or "psr-auto" for 7.1, 5.1.4 and 7.1.4 (ABI 1.55).
    ABI 1.56 adds near-field points and spread to both PSR modes.

    For scene HOA with a positive hoa_nfc_ref_dist, set hoa_playback_distance_m
    to the playback radius in metres (0.1 to 100, ABI 1.54). Zero leaves the
    playback distance unspecified.

    For a full DTS-UHD presentation (ABI 1.38), dts_target_loudness sets a
    target in [-40, 0] dB and dts_drc selects "low", "medium" or "high".
    Either option enables ooa_dts_uhd_v1. Pass the original DtsFrame to
    process() to retain programme-level metadata and check block.dts_playback.

    Layout "binaural" renders 48 kHz frames to the left and right ear through
    liboar (feature scene_binaural or oamd_binaural). The OAMD profile uses
    the selected native algorithm's 7.1.4 output as the virtual speaker feeds.
    speakers is empty. It filters blocks of binaural_block_samples (32 to
    16384, default 256), which adds that less one to delay_samples, and
    drain() returns the filters' tail. binaural_filters names the filter set
    (Library.binaural_filters(), default "oar-ambient"); select_filters()
    takes another for the frames that follow. Set cloneable=True to retain
    filter history for snapshots of a stationary binaural scene.
    clone_head_poses=True (ABI 1.97) also preserves listener motion and
    scheduled poses. This option includes filter history on its own.
    """

    @staticmethod
    def _config(library, layout: Union[str, Sequence[Speaker]], *, check_capabilities: bool,
                sample_rate: int, epoch: int = 0, profile: str = "scene", native_profile: Optional[str] = None,
                cold_start_first_target: bool = False, screen: Union[str, PolarScreen, CartesianScreen, None] = "default",
                decorrelate: bool = False, binaural_block_samples: Optional[int] = None,
                binaural_filters: Optional[str] = None, cloneable: bool = False, clone_head_poses: bool = False,
                adapt_bed: bool = False, dts_target_loudness: Optional[float] = None, dts_drc: Optional[str] = None,
                hoa_playback_distance_m: float = 0.0, point_panner: str = "ear", adm_cartesian: str = "polar"):
        if profile not in PROFILES:
            raise ValueError("profile must be scene or oamd")
        if native_profile is not None and (profile != "oamd" or native_profile not in NATIVE_PROFILES):
            raise ValueError(f"native_profile needs profile oamd and one of {', '.join(NATIVE_PROFILES)}")
        config = sized(RenderConfig)
        if isinstance(layout, str):
            if layout not in LAYOUTS:
                raise ValueError(f"layout must be one of {', '.join(LAYOUTS)}")
            if layout in ("7.1.6", "9.1.4") and library.abi < (1, 92):
                raise CapabilityError("layout_" + layout.replace(".", "_"))
            layout_id, channels = LAYOUTS[layout]
        else:
            if profile == "scene":
                if not adapt_bed:
                    raise ValueError("custom scene speakers require adapt_bed=True")
                if library.abi < (1, 135):
                    raise CapabilityError("scene_custom_array", recognized=False)
            layout = _set_custom_layout(config, layout, native_profile)
            layout_id, channels = LAYOUT_CUSTOM, len(layout)
            if profile == "oamd":
                native_profile = POLAR_PROFILE
            elif not any(output.name == "custom" for output in layout):
                raise ValueError("a scene array requires at least one custom speaker")
        if not (screen == "default" or screen is None or isinstance(screen, (PolarScreen, CartesianScreen))):
            raise ValueError('screen must be "default", None, a PolarScreen or a CartesianScreen')
        if (screen != "default" or decorrelate) and profile != "scene":
            raise ValueError("screen and decorrelate need profile scene")
        if cloneable and profile != "scene":
            raise ValueError("cloneable needs profile scene")
        binaural = layout == "binaural"
        scene_feature = "scene_binaural" if binaural else "scene_render"
        if clone_head_poses and (profile != "scene" or not binaural):
            raise ValueError("clone_head_poses requires profile scene and layout binaural")
        if adapt_bed and (profile != "scene" or binaural):
            raise ValueError("adapt_bed needs profile scene and a loudspeaker layout")
        if (binaural_block_samples is not None or binaural_filters is not None) and not binaural:
            raise ValueError("binaural_block_samples and binaural_filters need layout binaural")
        block = 256 if binaural_block_samples is None else unsigned("binaural_block_samples", binaural_block_samples, 32)
        if binaural and not 32 <= block <= 16384:
            raise ValueError("binaural_block_samples must be 32 to 16384")
        playback = dts_target_loudness is not None or dts_drc is not None
        if playback:
            if profile != "scene":
                raise ValueError("DTS playback requires profile scene")
            if dts_target_loudness is not None:
                if isinstance(dts_target_loudness, bool) or not isinstance(dts_target_loudness, (int, float)):
                    raise TypeError("dts_target_loudness must be a number")
                if not -40 <= dts_target_loudness <= 0:
                    raise ValueError("dts_target_loudness must be in -40..0")
                config.dts_playback.target_known = 1
                config.dts_playback.target_loudness = dts_target_loudness
            if dts_drc is not None:
                if dts_drc not in DTS_DRC_MODES[1:]:
                    raise ValueError("dts_drc must be low, medium or high")
                config.dts_playback.drc = DTS_DRC_MODES.index(dts_drc)
            config.required_flags = RENDER_DTS_UHD_V1
        config.hoa_playback_distance_m = _hoa_nonnegative("hoa_playback_distance_m", hoa_playback_distance_m)
        if config.hoa_playback_distance_m:
            if profile != "scene":
                raise ValueError("hoa_playback_distance_m requires profile scene")
            if not 0.1 <= config.hoa_playback_distance_m <= 100:
                raise ValueError("hoa_playback_distance_m must be zero or in 0.1..100")
            config.required_flags |= RENDER_HOA_NFC
        if point_panner == "psr-5.1":
            if profile != "scene" or layout != "5.1":
                raise ValueError("point_panner psr-5.1 requires profile scene and layout 5.1")
            config.required_flags |= RENDER_PSR_5_1
        elif point_panner == "psr-auto":
            if profile != "scene" or layout not in ("7.1", "5.1.4", "7.1.4"):
                raise ValueError("point_panner psr-auto requires profile scene and layout 7.1, 5.1.4 or 7.1.4")
            config.required_flags |= RENDER_PSR_AUTO
        elif point_panner != "ear":
            raise ValueError("point_panner must be ear, psr-5.1 or psr-auto")
        if adm_cartesian not in ("polar", "allocentric", "direct", "all"):
            raise ValueError("adm_cartesian must be polar, allocentric, direct or all")
        if adm_cartesian != "polar" and profile != "scene":
            raise ValueError(f"adm_cartesian {adm_cartesian} requires profile scene")
        if adm_cartesian in ("allocentric", "all"):
            config.required_flags |= RENDER_ADM_ALLOCENTRIC
        if adm_cartesian in ("direct", "all"):
            config.required_flags |= RENDER_ADM_ALLOCENTRIC_DIRECT
        if clone_head_poses:
            config.required_flags |= RENDER_CLONE_HEAD_POSES
        if cloneable:
            config.required_flags |= SCENE_CLONEABLE
        if adapt_bed:
            config.required_flags |= SCENE_ADAPT_BED
        config.profile = PROFILES[profile]
        config.sample_rate = unsigned("sample_rate", sample_rate, 32)
        config.epoch = unsigned("epoch", epoch, 64)
        config.layout = layout_id
        config.cold_start_first_target = int(bool(cold_start_first_target))
        if native_profile is not None:
            config.native_profile_known, config.native_profile = 1, NATIVE_PROFILES[native_profile]
        if screen is None:
            config.adm_screen_mode = 2
        elif screen != "default":
            reproduction = screen_struct(screen)
            config.adm_screen_mode, config.adm_screen = 1, C.pointer(reproduction)
        config.decorrelation = int(bool(decorrelate))
        # The cold-start query lets libooa report unavailable render paths.
        if check_capabilities:
            if playback and not library.can_render_dts_uhd_playback(scene_feature):
                raise CapabilityError("dts_uhd_playback_binaural" if binaural else "dts_uhd_playback")
            if config.hoa_playback_distance_m and not library.can_render_hoa_nfc(scene_feature):
                raise CapabilityError("hoa_nfc_binaural" if binaural else "hoa_nfc")
            if point_panner == "psr-5.1" and not library.can_render_psr_5_1():
                raise CapabilityError("psr_5_1")
            if point_panner == "psr-auto" and not library.can_render_psr_auto():
                raise CapabilityError("psr_auto")
            if adm_cartesian in ("allocentric", "all") and not library.can_render_adm_allocentric(scene_feature):
                raise CapabilityError("adm_allocentric_binaural" if binaural else "adm_allocentric")
            if adm_cartesian in ("direct", "all") and not library.can_render_adm_allocentric_direct(scene_feature):
                raise CapabilityError("adm_allocentric_direct_binaural" if binaural else "adm_allocentric_direct")
            if clone_head_poses and not library.can_clone_head_poses():
                raise CapabilityError("scene_binaural_pose_clone")
            if adapt_bed and not library.can_adapt_scene_bed():
                raise CapabilityError("scene_adapt_bed")
            if config.required_flags in (0, SCENE_CLONEABLE):
                library.require(f"{profile}_binaural" if binaural else f"{profile}_render")
            if cloneable:
                library._entry("renderer_clone")
            if native_profile is not None and not library._query(OAMD_RENDER, config.native_profile).supported:
                raise CapabilityError(native_profile)
        filters = None
        if binaural:
            config.binaural_block_samples = block
            filters = _set_named_filters(library, config, binaural_filters, check_capabilities)
        return config, layout, channels, filters

    def __init__(self, library, layout: Union[str, Sequence[Speaker]], *, sample_rate: int, **options):
        config, self.layout, channels, self.filters = self._config(
            library, layout, check_capabilities=True, sample_rate=sample_rate, **options)
        self.library = library
        self._handle = P()
        # The BS.2127 decorrelators: 512-tap filters, the rest delayed by half their length.
        self.delay_samples, self.tail_samples = (255, 511) if config.decorrelation else (0, 0)
        binaural = self.layout == "binaural"
        if binaural:
            # The filters follow the collection of whole blocks.
            latency = config.binaural_block_samples - 1
            self.delay_samples += latency
            self.tail_samples += (self.filters.length if self.filters else 8192) - 1 + latency
        status = _call(library, "renderer_create", C.addressof(config), C.byref(self._handle))
        if status != OK:
            raise Error("renderer_create", status)
        self._channels = channels
        speakers = []
        for c in range(0 if binaural else self._channels):
            view = sized(SpeakerView)
            status = _call(library, "renderer_speaker", self._handle, c, C.addressof(view))
            if status != OK:
                self._fail("renderer_speaker", status)
            speakers.append(speaker(view.speaker))
        self.speakers: Tuple[Speaker, ...] = tuple(speakers)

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

    def clone(self, epoch: int) -> Renderer:
        """Continue a live scene at the same sample in another epoch (ABI 1.10).
        For binaural scenes use clone_head_poses=True to preserve the trajectory.
        cloneable=True alone requires a stationary scene with no poses since reset.
        """
        copy = Renderer.__new__(Renderer)
        copy.library, copy._handle = self.library, P()
        status = self.library.call("renderer_clone", self._live(), unsigned("epoch", epoch, 64), C.byref(copy._handle))
        if status != OK:
            raise Error("renderer_clone", status)
        copy.layout, copy._channels, copy.speakers = self.layout, self._channels, self.speakers
        copy.delay_samples, copy.tail_samples, copy.filters = self.delay_samples, self.tail_samples, self.filters
        return copy

    def _fail(self, operation: str, status: int):
        d = sized(DiagnosticStruct)
        diagnostic = None
        if self._handle and _call(self.library, "renderer_diagnostic", self._handle, C.addressof(d)) == OK:
            diagnostic = _diagnostic(d)
        raise Error(operation, status, diagnostic)

    def select_filters(self, name: str) -> None:
        """Takes the named filter set of a binaural renderer for the frames that follow,
        also after reset(); the sound before rings out through the sets it entered.
        tail_samples follows the new set; drain() returns more while a longer one rings."""
        if self.filters is None:
            raise ValueError("select_filters needs layout binaural")
        filters = filter_set(self.library.binaural_filters(), name)
        status = _call(self.library, "renderer_set_binaural_filters", self._live(), filters.name.encode())
        if status != OK:
            raise Error("renderer_set_binaural_filters", status)
        self.tail_samples += filters.length - self.filters.length
        self.filters = filters

    def add_head_pose(self, sample: int, pose: Sequence[float]) -> None:
        """Adds the listener's head pose at a sample of the frames' clock to a binaural
        renderer: the unit quaternion (w, x, y, z) from the head's axes to the scene's,
        both x right, y front, z up. Turning left by a is (cos(a/2), 0, 0, sin(a/2)).
        Give poses in order of time, before the frames they apply to; the head turns
        from each to the next and stays after the last. reset() discards them."""
        add_head_pose(self, sample, pose)

    def process(self, frame: Union[NativeFrame, SceneFrame]) -> RenderedBlock:
        """Renders one whole frame into Python-owned planes."""
        if isinstance(frame, SceneFrame):
            with create_native(self.library, frame) as native:
                return self.process(native)
        handle = frame.handle(self.library)
        capacity = frame.info().sample_count
        return render_call(self.library, self._channels, capacity,
                           lambda buffer, result: _call(self.library, "renderer_process", self._live(), handle,
                                                        buffer, result),
                           lambda status: self._fail("renderer_process", status))

    def drain(self) -> Optional[RenderedBlock]:
        """Ends the input. A decorrelating or binaural renderer returns its tail
        after the last frame; otherwise there is none and this returns None."""
        if not self.tail_samples:
            result = sized(RenderResult)
            status = _call(self.library, "renderer_drain", self._live(), C.addressof(result))
            if status not in (OK, END):
                self._fail("renderer_drain", status)
            return None
        return render_call(self.library, self._channels, self.tail_samples,
                           lambda buffer, result: _call(self.library, "renderer_drain_audio", self._live(), buffer,
                                                        result),
                           lambda status: self._fail("renderer_drain_audio", status))

    def reset(self, epoch: int) -> None:
        """Clears the history and accepts frames of the given epoch."""
        status = _call(self.library, "renderer_reset", self._live(), unsigned("epoch", epoch, 64))
        if status != OK:
            self._fail("renderer_reset", status)
