# SPDX-License-Identifier: Apache-2.0
"""Scene and native OAMD rendering through libooa's C interface.

Renderer.process() takes a NativeFrame, whose reference the caller keeps,
or a Python-owned SceneFrame, which is first recreated in libooa with
frame_create (beds, physical and ADM polar objects, ADM DirectSpeakers).
Every RenderedBlock it returns belongs to Python.
"""
from __future__ import annotations

import array
import ctypes as C
from dataclasses import dataclass
from typing import Optional, Tuple, Union

from . import (END, F64, I32, I64, OK, OUT_HEADER, P, STAGES, STATUS_NAMES, U32, U64, Array, ClosedError,
               DiagnosticStruct, Error, Range, Speaker, SpeakerStruct, sized, speaker, unsigned)
from .scene import (ADM_DIRECT_SPEAKER, EDGES, ELEMENT_KINDS, HOA_NORMALIZATIONS, IAMF_SHAPES, UPDATE_KINDS,
                    CartesianScreen, EndpointStruct, ExtentStruct, FractionStruct, HoaComponentStruct, IamfCurve,
                    IamfCurveStruct, IamfGainSubblockStruct, IamfGainTrackStruct, IamfPositionStruct, NativeFrame,
                    ObjectParamsStruct, OptionalDouble, PolarScreen, PolarZone, SceneFrame, ScreenStruct, Vec3,
                    ZoneStruct, screen_struct)

BUFFER_TOO_SMALL = -1
# Named layouts by the names the CLI uses: (ooa_layout value, channels).
LAYOUTS = {"2.0": (1, 2), "5.1": (2, 6), "5.1.2-top-front": (3, 8), "5.1.2": (4, 8), "7.1.2": (5, 10),
           "7.1": (6, 8), "5.1.4": (7, 10), "7.1.4": (8, 12), "9.1.6": (9, 16)}
PROFILES = {"scene": 0, "oamd": 1}
NATIVE_PROFILES = {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3}


class AudioBuffer(C.Structure):
    _fields_ = [("struct_size", U32), ("channel_count", U32), ("frame_capacity", U32),
                ("planes", C.POINTER(C.POINTER(C.c_float))), ("sample_strides", C.POINTER(U32))]


class RenderResult(C.Structure):
    _fields_ = OUT_HEADER + [("required_frames", U32), ("committed_frames", U32), ("output_frames", U32),
                             ("start_sample", I64), ("epoch", U64), ("codec_valid", Range), ("delay_samples", U32),
                             ("filter_tail", U32), ("native_profile_known", U32), ("native_profile", U32)]


class RenderConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("profile", U32), ("sample_rate", U32),
                ("epoch", U64), ("layout", U32), ("speakers", Array), ("screen_known", U32),
                ("screen_bottom_left", Vec3), ("screen_width", F64), ("screen_height", F64),
                ("cold_start_first_target", U32), ("reserved_v1_padding", U32), ("native_profile_known", U32),
                ("native_profile", U32), ("adm_screen_mode", U32), ("adm_screen_reserved", U32),
                ("adm_screen", C.POINTER(ScreenStruct)), ("decorrelation", U32), ("decorrelation_reserved", U32)]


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
    _fields_ = [("struct_size", U32), ("reserved", U32), ("azimuth", F64), ("elevation", F64), ("distance", F64),
                ("gain", F64), ("azimuth_min", OptionalDouble), ("azimuth_max", OptionalDouble),
                ("elevation_min", OptionalDouble), ("elevation_max", OptionalDouble),
                ("distance_min", OptionalDouble), ("distance_max", OptionalDouble), ("low_pass", OptionalDouble),
                ("high_pass", OptionalDouble), ("common_pack_id", C.c_char_p),
                ("speaker_labels", C.POINTER(C.c_char_p)), ("speaker_label_count", U64),
                ("cartesian", U32), ("cartesian_reserved", U32), ("cartesian_position", Vec3),
                ("gain_ramp", U32), ("gain_ramp_reserved", U32), ("ramp_begin_sample", I64),
                ("ramp_end_sample", I64), ("ramp_begin_fraction", FractionStruct), ("ramp_end_fraction", FractionStruct),
                ("ramp_first_gain", F64), ("screen_edge_horizontal", U32), ("screen_edge_vertical", U32)]


class ElementDesc(C.Structure):
    _fields_ = [("struct_size", U32), ("kind", U32), ("element_id", U64), ("signal_ids", C.POINTER(U64)),
                ("signal_count", U32), ("speakers", Array), ("motions", Array), ("surround_side_pair", U32),
                ("adm_direct_speaker", C.POINTER(DirectSpeakerDesc)), ("iamf_gains", Array),
                ("hoa_components", Array), ("hoa_normalization", U32), ("reserved_hoa", U32)]


class FrameDesc(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("epoch", U64), ("sample_rate", U32),
                ("sample_count", U32), ("start_sample", I64), ("codec_valid", Range), ("planes", Array),
                ("elements", Array)]


SIGNATURES = {
    "frame_create": (I32, P, P), "renderer_create": (I32, P, P), "renderer_destroy": (None, P),
    "renderer_process": (I32, P, P, P, P), "renderer_drain_audio": (I32, P, P, P), "renderer_drain": (I32, P, P),
    "renderer_reset": (I32, P, U64), "renderer_diagnostic": (I32, P, P), "renderer_speaker": (I32, P, U32, P)}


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
class RenderedBlock:
    """Rendered PCM owned by Python, one array('f') per output channel."""
    start_sample: int
    codec_valid: Tuple[Optional[int], Optional[int]]  # Frame-relative; None is an open edge.
    planes: Tuple[array.array, ...]
    native_profile: Optional[int] = None  # The native OAMD algorithm that rendered it, when one did.

    @property
    def sample_count(self) -> int:
        return len(self.planes[0]) if self.planes else 0

    def valid(self) -> Tuple[array.array, ...]:
        """The planes cut to codec_valid."""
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
                             result.native_profile if result.native_profile_known else None)
    fail(BUFFER_TOO_SMALL)


def create_native(library, frame: SceneFrame) -> NativeFrame:
    """Recreates a Python-owned SceneFrame in libooa (frame_create copies everything)."""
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
    for i, element in enumerate(frame.elements):
        if element.kind not in ("direct_speakers", "object", "adm_direct_speaker", "hoa"):
            raise ValueError(f"frame_create cannot describe {element.kind} elements; render the native frame")
        ids = (U64 * len(element.signal_ids))(*element.signal_ids)
        desc = ElementDesc(C.sizeof(ElementDesc), ELEMENT_KINDS.index(element.kind), element.id,
                           C.cast(ids, C.POINTER(U64)), len(element.signal_ids))
        desc.surround_side_pair = int(element.surround_side_pair)
        keep.append(ids)
        if element.kind == "direct_speakers":
            speakers = (SpeakerStruct * len(element.speakers))()
            for n, s in enumerate(element.speakers):
                speakers[n].struct_size = C.sizeof(SpeakerStruct)
                speakers[n].role, speakers[n].custom_id = s.role, s.custom_id
                if s.position is not None:
                    speakers[n].position_known = 1
                    speakers[n].azimuth, speakers[n].elevation, speakers[n].distance = s.position
            keep.append(speakers)
            desc.speakers = Array(C.cast(speakers, P), len(element.speakers), C.sizeof(SpeakerStruct))
        elif element.kind == "object":
            updates = [u for u in frame.updates if u.element_id == element.id]
            motions = (Motion * len(updates))()
            for n, u in enumerate(updates):
                m = motions[n]
                m.struct_size, m.kind = C.sizeof(Motion), UPDATE_KINDS.index(u.kind)
                m.begin_sample, m.end_sample = u.begin_sample, u.end_sample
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
                    for name, integer, exact in (("begin_fraction", u.begin_sample, u.begin_time),
                                                 ("end_fraction", u.end_sample, u.end_time)):
                        part = integer - exact
                        setattr(m, name, FractionStruct(part.numerator, part.denominator if part else 1))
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
                components[n] = HoaComponentStruct(C.sizeof(HoaComponentStruct), c.order, c.degree, 0)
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
                spec.ramp_begin_sample, spec.ramp_end_sample = r.begin_sample, r.end_sample
                for name, integer, exact in (("ramp_begin_fraction", r.begin_sample, r.begin_time),
                                             ("ramp_end_fraction", r.end_sample, r.end_time)):
                    part = integer - exact
                    setattr(spec, name, FractionStruct(part.numerator, part.denominator if part else 1))
            spec.screen_edge_horizontal, spec.screen_edge_vertical = (EDGES.index(e) for e in d.screen_edge_lock)
            keep.extend((labels, spec))
            desc.adm_direct_speaker = C.pointer(spec)
        if element.iamf_gains:  # Objects, beds and HOA elements.
            tracks = (IamfGainTrackStruct * len(element.iamf_gains))()
            for t, gain in enumerate(element.iamf_gains):
                subblocks = (IamfGainSubblockStruct * len(gain))()
                for n, b in enumerate(gain):
                    subblocks[n] = IamfGainSubblockStruct(C.sizeof(IamfGainSubblockStruct), 0, b.begin_sample,
                                                          b.end_sample, _iamf_curve_struct(b.gain_db))
                keep.append(subblocks)
                tracks[t] = IamfGainTrackStruct(C.sizeof(IamfGainTrackStruct), 0,
                                                Array(C.cast(subblocks, P), len(gain), C.sizeof(IamfGainSubblockStruct)))
            keep.append(tracks)
            desc.iamf_gains = Array(C.cast(tracks, P), len(element.iamf_gains), C.sizeof(IamfGainTrackStruct))
        elements[i] = desc
    desc = sized(FrameDesc)
    desc.epoch, desc.sample_rate, desc.sample_count, desc.start_sample = (frame.epoch, frame.sample_rate,
                                                                          sample_count, frame.start_sample)
    begin, end = frame.codec_valid
    desc.codec_valid = Range(begin is not None, end is not None, begin or 0, end or 0)
    desc.planes = Array(C.cast(planes, P), plane_count, C.sizeof(PlaneDesc))
    desc.elements = Array(C.cast(elements, P), len(frame.elements), C.sizeof(ElementDesc))
    out = P()
    status = _call(library, "frame_create", C.addressof(desc), C.byref(out))
    if status != OK:
        raise Error("frame_create", status)
    return NativeFrame(library, out)


def _iamf_curve_struct(curve: IamfCurve) -> IamfCurveStruct:
    return IamfCurveStruct(IAMF_SHAPES.index(curve.shape), 0, curve.start, curve.end, curve.control,
                           curve.control_sample)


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


class Renderer:
    """A scene renderer (profile "scene", libear) or the native OAMD renderer
    (profile "oamd", optionally with a native_profile name) for one layout.

    The renderer's epoch must match the frames'; reset(epoch) starts a new one.
    speakers gives the output order. Use as a context manager or call close().
    The scene profile's screen is the reproduction screen for ADM screenRef and
    screenEdgeLock: "default" (the BS.2076 default screen), a PolarScreen or
    CartesianScreen, or None, with which neither changes a position. With
    decorrelate the scene profile renders ADM diffuse (BS.2127): its output is
    delayed by delay_samples and drain() returns the tail_samples after the
    last frame; without it a diffuse object raises ooa.Error.
    """

    def __init__(self, library, layout: str, *, sample_rate: int, epoch: int = 0, profile: str = "scene",
                 native_profile: Optional[str] = None, cold_start_first_target: bool = False,
                 screen: Union[str, PolarScreen, CartesianScreen, None] = "default", decorrelate: bool = False):
        if layout not in LAYOUTS:
            raise ValueError(f"layout must be one of {', '.join(LAYOUTS)}")
        if profile not in PROFILES:
            raise ValueError("profile must be scene or oamd")
        if native_profile is not None and (profile != "oamd" or native_profile not in NATIVE_PROFILES):
            raise ValueError(f"native_profile needs profile oamd and one of {', '.join(NATIVE_PROFILES)}")
        if not (screen == "default" or screen is None or isinstance(screen, (PolarScreen, CartesianScreen))):
            raise ValueError('screen must be "default", None, a PolarScreen or a CartesianScreen')
        if (screen != "default" or decorrelate) and profile != "scene":
            raise ValueError("screen and decorrelate need profile scene")
        library.require("scene_render" if profile == "scene" else "oamd_render")
        self.library = library
        self.layout = layout
        self._handle = P()
        config = sized(RenderConfig)
        config.profile = PROFILES[profile]
        config.sample_rate = unsigned("sample_rate", sample_rate, 32)
        config.epoch = unsigned("epoch", epoch, 64)
        config.layout = LAYOUTS[layout][0]
        config.cold_start_first_target = int(bool(cold_start_first_target))
        if native_profile is not None:
            config.native_profile_known, config.native_profile = 1, NATIVE_PROFILES[native_profile]
        if screen is None:
            config.adm_screen_mode = 2
        elif screen != "default":
            reproduction = screen_struct(screen)
            config.adm_screen_mode, config.adm_screen = 1, C.pointer(reproduction)
        config.decorrelation = int(bool(decorrelate))
        # The BS.2127 decorrelators: 512-tap filters, the rest delayed by half their length.
        self.delay_samples, self.tail_samples = (255, 511) if decorrelate else (0, 0)
        status = _call(library, "renderer_create", C.addressof(config), C.byref(self._handle))
        if status != OK:
            raise Error("renderer_create", status)
        speakers = []
        for c in range(LAYOUTS[layout][1]):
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

    def _fail(self, operation: str, status: int):
        d = sized(DiagnosticStruct)
        diagnostic = None
        if self._handle and _call(self.library, "renderer_diagnostic", self._handle, C.addressof(d)) == OK:
            diagnostic = _diagnostic(d)
        raise Error(operation, status, diagnostic)

    def process(self, frame: Union[NativeFrame, SceneFrame]) -> RenderedBlock:
        """Renders one whole frame into Python-owned planes."""
        if isinstance(frame, SceneFrame):
            with create_native(self.library, frame) as native:
                return self.process(native)
        capacity = frame.info().sample_count
        handle = frame.handle()
        return render_call(self.library, len(self.speakers), capacity,
                           lambda buffer, result: _call(self.library, "renderer_process", self._live(), handle,
                                                        buffer, result),
                           lambda status: self._fail("renderer_process", status))

    def drain(self) -> Optional[RenderedBlock]:
        """Ends the input. A decorrelating scene renderer returns its tail after the last
        frame; otherwise there is none and this returns None."""
        if not self.tail_samples:
            result = sized(RenderResult)
            status = _call(self.library, "renderer_drain", self._live(), C.addressof(result))
            if status not in (OK, END):
                self._fail("renderer_drain", status)
            return None
        return render_call(self.library, len(self.speakers), self.tail_samples,
                           lambda buffer, result: _call(self.library, "renderer_drain_audio", self._live(), buffer,
                                                        result),
                           lambda status: self._fail("renderer_drain_audio", status))

    def reset(self, epoch: int) -> None:
        """Clears the history and accepts frames of the given epoch."""
        status = _call(self.library, "renderer_reset", self._live(), unsigned("epoch", epoch, 64))
        if status != OK:
            self._fail("renderer_reset", status)
