# SPDX-License-Identifier: Apache-2.0
"""Scene frames copied out of libooa into Python objects.

A SceneFrame owns its PCM and metadata. It stays valid after the frame,
the reader that delivered it, or the library itself is released.
"""
from __future__ import annotations

import array
import ctypes as C
from dataclasses import dataclass, field
from fractions import Fraction
from typing import Optional, Tuple, Union

from . import (F64, I32, I64, OUT_HEADER, P, U32, U64, Array, Error, FrameInfoStruct, SignalView, Speaker,
               SpeakerStruct, sized, speaker)

ELEMENT_KINDS = ["direct_speakers", "object", "oamd_bed", "oamd_isf", "oamd_dynamic", "adm_direct_speaker", "hoa"]
HOA_NORMALIZATIONS = ("n3d", "sn3d", "fuma")
UPDATE_KINDS = ["physical_linear", "adm_polar", "oamd_native", "adm_cartesian", "iamf_motion"]
ACTIVATIONS = ["previous", "initial", "update", "unbound_update"]
OBJECT, ADM_DIRECT_SPEAKER = 1, 5
ADM_POLAR, OAMD_NATIVE, ADM_CARTESIAN, IAMF_MOTION = 1, 2, 3, 4
# IAMF curve shapes (OOA_IAMF_STEP...) and position coordinates by their OOA_IAMF parameter type value.
IAMF_SHAPES = ("step", "linear", "bezier")
IAMF_COORDINATES = {1: "polar", 2: "cartesian"}


class Vec3(C.Structure):
    _fields_ = [("x", F64), ("y", F64), ("z", F64)]


class EndpointStruct(C.Structure):
    _fields_ = [("position", Vec3), ("gain", F64)]


class OutputGainStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("full_band_channels", U32), ("gain", F64)]


class SlotStruct(C.Structure):
    _fields_ = [(name, U32) for name in ("kind", "bed_instance", "bed_role", "isf_format", "isf_ring", "isf_number",
                                         "dynamic_ordinal")]


@dataclass(frozen=True)
class SignalSlot:
    """Native signal identity in PCM order. Kind indexes ELEMENT_KINDS."""
    kind: int
    bed_instance: int
    bed_role: int
    isf_format: int
    isf_ring: int
    isf_number: int
    dynamic_ordinal: int


def copy_slots(block) -> tuple[SignalSlot, ...]:
    return tuple(SignalSlot(s.kind, s.bed_instance, s.bed_role, s.isf_format, s.isf_ring,
                            s.isf_number, s.dynamic_ordinal)
                 for s in block.slots[:block.channels]) if block.slots else ()


class FractionStruct(C.Structure):
    _fields_ = [("numerator", U64), ("denominator", U64)]


class ExtentStruct(C.Structure):
    _fields_ = [("width", F64), ("height", F64), ("depth", F64)]


class ZoneStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("kind", U32)] + [(name, F64) for name in (
        "min_elevation", "max_elevation", "min_azimuth", "max_azimuth", "min_x", "max_x", "min_y", "max_y", "min_z",
        "max_z")]


class ScreenStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("kind", U32), ("aspect_ratio", F64), ("azimuth", F64), ("elevation", F64),
                ("distance", F64), ("width_azimuth", F64), ("centre", Vec3), ("width_x", F64)]


class ObjectParamsStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("channel_lock", U32), ("max_distance_known", U32), ("reserved", U32),
                ("max_distance", F64), ("divergence", F64), ("azimuth_range", F64), ("zones", Array),
                ("screen_ref", U32), ("screen_edge_horizontal", U32), ("screen_edge_vertical", U32),
                ("screen_reserved", U32), ("reference_screen", C.POINTER(ScreenStruct))]


# ooa_adm_screen kinds and OOA_ADM_EDGE values, in order.
SCREEN_KINDS = ("polar", "cartesian")
EDGES = (None, "left", "right", "top", "bottom")


class IamfCurveStruct(C.Structure):
    _fields_ = [("shape", U32), ("reserved", U32), ("start", F64), ("end", F64), ("control", F64),
                ("control_sample", I64)]


class IamfPositionStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("coordinates", U32), ("values", IamfCurveStruct * 3)]


class IamfGainSubblockStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("reserved", U32), ("begin_sample", I64), ("end_sample", I64),
                ("gain_db", IamfCurveStruct)]


class IamfGainTrackStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("reserved", U32), ("subblocks", Array)]


class HoaComponentStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("order", U32), ("degree", I32), ("reserved", I32)]


class MixTermStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("output", U32), ("signal_id", U64), ("gain", F64)]


class LayoutMixStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("begin", U32), ("end", U32), ("extend", U32), ("fallback", U32),
                ("speakers", Array), ("terms", Array)]


class PointSpreadStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("begin", U32), ("end", U32), ("first", F64), ("second", F64)]


class PointControlsStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("arc_cap", U32), ("snap_angle", F64), ("excluded", Array), ("spreads", Array)]


class PointRadiusStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("begin", U32), ("end", U32), ("radius", F64), ("radius_aux", F64)]


class PointGeometryStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("screen_linked", U32), ("width_azimuth", F64), ("aspect_ratio", F64),
                ("radii", Array)]


# Match both C element structures. 32-bit ABIs reserve a word after
# point_controls so geometry always starts beyond the ABI 1.34 tail padding.
ELEMENT_TAIL_FIELDS = [("point_controls", C.POINTER(PointControlsStruct))]
if C.sizeof(P) == 4:
    ELEMENT_TAIL_FIELDS.append(("reserved_after_controls", U32))
ELEMENT_TAIL_FIELDS.extend([("point_geometry", C.POINTER(PointGeometryStruct)), ("hoa_nfc_ref_dist", F64),
                            ("hoa_component_gains", C.POINTER(F64))])


class ElementView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("element_id", U64), ("kind", U32), ("surround_side_pair", U32), ("signal_ids", C.POINTER(U64)),
        ("signal_count", U32), ("speakers", Array), ("bed_instance", U32), ("bed_role", U32), ("isf_format", U32),
        ("isf_ring", U32), ("isf_number", U32), ("dynamic_ordinal", U32), ("lfe_bypass", U32), ("joc_row", U32),
        ("iamf_gains", Array), ("hoa_components", Array), ("hoa_normalization", U32), ("reserved_hoa", U32),
        ("gain_smoothing", F64), ("reset_gain_history", U32), ("layout_mixes", Array)] + ELEMENT_TAIL_FIELDS


class UpdateView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("element_id", U64), ("kind", U32), ("activation", U32), ("begin_sample", I64), ("end_sample", I64),
        ("first", EndpointStruct), ("last", EndpointStruct), ("source_index", U32), ("native_element_index", U32),
        ("native_update_index", U32), ("slot_index", U32), ("block_offset_factor", U32),
        ("payload_sample_offset", U32), ("ramp_samples", U32), ("native_state", P), ("effective_state", P),
        ("absolute_time_known", U32), ("slot_known", U32), ("slot", SlotStruct), ("begin_fraction", FractionStruct),
        ("end_fraction", FractionStruct), ("first_extent", ExtentStruct), ("last_extent", ExtentStruct),
        ("first_params", C.POINTER(ObjectParamsStruct)), ("last_params", C.POINTER(ObjectParamsStruct)),
        ("first_diffuse", F64), ("last_diffuse", F64), ("iamf_position", C.POINTER(IamfPositionStruct))]


class SourceView(C.Structure):
    _fields_ = OUT_HEADER + [
        ("access_unit", U64), ("source_byte_offset", U64), ("source_bit_offset", U64), ("applies_at", I64),
        ("coverage_end", I64), ("coverage_end_known", U32), ("word_swapped", U32), ("audio_owner", U32),
        ("intersects_frame", U32), ("prior_unknown_coverage", U32), ("object_count", U32), ("dynamic_count", U32),
        ("distribute_bed_channels", U32), ("alternate_ids_present", U32), ("payload", P), ("payload_bytes", U64),
        ("issue_count", U32), ("applies_at_known", U32), ("sample_offset_known", U32), ("sample_offset", U32),
        ("duration_known", U32), ("group_id_known", U32), ("duration", U64), ("group_id", U64),
        ("codec_data_known", U32), ("codec_data", U32), ("discard_unknown", U32), ("frame_aligned_known", U32),
        ("frame_aligned", U32), ("create_duplicate", U32), ("remove_duplicate", U32), ("priority_known", U32),
        ("priority", U32), ("proc_allowed_known", U32), ("proc_allowed", U32), ("content_description", U32),
        ("dynamic_only", U32), ("lfe_present", U32), ("isf_format_known", U32), ("isf_format", U32),
        ("reserved_bit_offset", U64), ("reserved_bit_count", U64)]


class IssueView(C.Structure):
    _fields_ = OUT_HEADER + [("issue", U32), ("payload_bit", U64)]


class OptionalDouble(C.Structure):
    _fields_ = [("present", U32), ("value", F64)]


CARTESIAN_BOUNDS = ("x_min", "x_max", "y_min", "y_max", "z_min", "z_max")
DIRECT_SPEAKER_FIELDS = [
    ("azimuth", F64), ("elevation", F64), ("distance", F64), ("gain", F64),
    ("azimuth_min", OptionalDouble), ("azimuth_max", OptionalDouble), ("elevation_min", OptionalDouble),
    ("elevation_max", OptionalDouble), ("distance_min", OptionalDouble), ("distance_max", OptionalDouble),
    ("low_pass", OptionalDouble), ("high_pass", OptionalDouble), ("common_pack_id", C.c_char_p),
    ("speaker_labels", C.POINTER(C.c_char_p)), ("speaker_label_count", U64),
    ("cartesian", U32), ("cartesian_reserved", U32), ("cartesian_position", Vec3),
    ("gain_ramp", U32), ("gain_ramp_reserved", U32), ("ramp_begin_sample", I64), ("ramp_end_sample", I64),
    ("ramp_begin_fraction", FractionStruct), ("ramp_end_fraction", FractionStruct), ("ramp_first_gain", F64),
    ("screen_edge_horizontal", U32), ("screen_edge_vertical", U32)
] + [(name, OptionalDouble) for name in CARTESIAN_BOUNDS]


class AdmDirectSpeakerView(C.Structure):
    _fields_ = OUT_HEADER + [("signal_id", U64)] + DIRECT_SPEAKER_FIELDS


def _text(value: Optional[bytes]) -> Optional[str]:
    return value.decode("utf-8", errors="replace") if value is not None else None


def _optional(value: OptionalDouble) -> Optional[float]:
    return value.value if value.present else None


@dataclass(frozen=True)
class GainRamp:
    """BS.2076-3 jumpPosition gain automation: the gain moves from first_gain to the speaker's
    gain between the exact times and holds after; the integer samples are their ceilings."""
    begin_sample: int
    end_sample: int
    begin_time: Fraction
    end_time: Fraction
    first_gain: float


@dataclass(frozen=True)
class AdmDirectSpeaker:
    """An ADM DirectSpeakers channel. Cartesian blocks use the authored X/Y/Z.
    ABI 1.57 adds optional limits on each axis and screen edge locks on X/Z.
    An absent limit uses the nominal coordinate.
    """
    signal_id: int
    azimuth: float  # Degrees, left positive.
    elevation: float  # Degrees, up positive.
    distance: float
    gain: float  # Linear amplitude.
    azimuth_range: Tuple[Optional[float], Optional[float]]  # (min, max); None keeps the nominal coordinate.
    elevation_range: Tuple[Optional[float], Optional[float]]
    distance_range: Tuple[Optional[float], Optional[float]]
    low_pass: Optional[float]  # Hz.
    high_pass: Optional[float]
    common_pack_id: Optional[str]
    labels: Tuple[str, ...]  # Authored order.
    cartesian: Optional[Tuple[float, float, float]] = None  # X right, Y front, Z up.
    gain_ramp: Optional[GainRamp] = None
    # screenEdgeLock: (None, "left" or "right"), (None, "top" or "bottom").
    screen_edge_lock: Tuple[Optional[str], Optional[str]] = (None, None)
    x_min: Optional[float] = None
    x_max: Optional[float] = None
    y_min: Optional[float] = None
    y_max: Optional[float] = None
    z_min: Optional[float] = None
    z_max: Optional[float] = None


@dataclass(frozen=True)
class NativeSlot:
    """Where a native OAMD element sits: bed instance and role, ISF format, ring and
    one-based number, or the zero-based dynamic ordinal; its LFE bypass and JOC row."""
    bed_instance: int
    bed_role: int
    isf_format: int
    isf_ring: int
    isf_number: int
    dynamic_ordinal: int
    lfe_bypass: bool
    joc_row: int


@dataclass(frozen=True)
class IamfCurve:
    """One animated value of an IAMF subblock (IAMF section 7.5) over its owner's begin and end samples:
    step holds start, linear moves to end, bezier follows the quadratic Bezier through the control
    point at control_sample."""
    shape: str  # One of IAMF_SHAPES.
    start: float
    end: float
    control: float = 0.0
    control_sample: int = 0


@dataclass(frozen=True)
class IamfPosition:
    """An iamf_motion update's position: polar azimuth, elevation (degrees) and normalized distance,
    moving linearly along the great circle, or Cartesian x, y, z each on its own curve."""
    coordinates: str  # "polar" or "cartesian".
    values: Tuple[IamfCurve, IamfCurve, IamfCurve]


@dataclass(frozen=True)
class IamfGainSubblock:
    begin_sample: int
    end_sample: int
    gain_db: IamfCurve


@dataclass(frozen=True)
class HoaComponent:
    """The real spherical harmonic of one HOA signal: order n and degree m, |m| <= n."""
    order: int
    degree: int
    gain: float = 1.0  # Linear amplitude applied to this component before NFC and decoding.

    @property
    def acn(self) -> int:
        return self.order * self.order + self.order + self.degree


@dataclass(frozen=True)
class MixTerm:
    """A frame signal scaled by a signed linear gain and routed to one bus speaker."""
    signal_id: int
    output: int  # Zero-based index in LayoutMix.speakers.
    gain: float


@dataclass(frozen=True)
class LayoutMix:
    """Full-band replacement for a bed, HOA element or physical point over frame-relative samples [begin, end)."""
    begin: int
    end: int
    speakers: Tuple[Speaker, ...]
    terms: Tuple[MixTerm, ...] = ()  # An empty mix targets zero for all coefficients.
    extend: bool = False  # Accept output layouts with additional full-band speakers.
    fallback: bool = False  # Use only if no primary mix matches.


@dataclass(frozen=True)
class PointSpread:
    """A pair of angles in degrees over frame-relative samples [begin, end)."""
    begin: int
    end: int
    first: float
    second: float


@dataclass(frozen=True)
class PointControls:
    """Physical point controls. Spread angles are width and height, or latitude arc and cap opening."""
    arc_cap: bool = False
    snap_angle: float = 0.0  # Full opening in degrees. The snap radius is half this angle.
    excluded: Tuple[Speaker, ...] = ()
    spreads: Tuple[PointSpread, ...] = ()


@dataclass(frozen=True)
class PointScreen:
    """Reference screen centred in front of the listener. Width is the full opening angle in degrees."""
    width_azimuth: float
    aspect_ratio: float


@dataclass(frozen=True)
class PointRadius:
    """Two normalized source distances over frame-relative samples [begin, end)."""
    begin: int
    end: int
    radius: float
    radius_aux: float


@dataclass(frozen=True)
class PointGeometry:
    """Optional reference screen and radial extent. Gaps use unit distance."""
    screen: Optional[PointScreen] = None
    radii: Tuple[PointRadius, ...] = ()


@dataclass(frozen=True)
class Element:
    id: int
    kind: str  # One of ELEMENT_KINDS.
    signal_ids: Tuple[int, ...]
    speakers: Tuple[Speaker, ...]  # Beds: one per signal.
    adm_direct_speaker: Optional[AdmDirectSpeaker] = None
    surround_side_pair: bool = False  # A bed whose surround pair plays on the side speakers.
    native_slot: Optional[NativeSlot] = None  # OAMD beds, ISF and dynamic objects.
    # IAMF gains in dB, one tuple of contiguous subblocks per gain; their sum scales the signal.
    iamf_gains: Tuple[Tuple[IamfGainSubblock, ...], ...] = ()
    # HOA elements: one component per signal, and their normalisation (one of HOA_NORMALIZATIONS).
    hoa_components: Tuple[HoaComponent, ...] = ()
    hoa_normalization: Optional[str] = None
    gain_smoothing: float = 0.0  # Previous-sample weight for physical panning gains or layout mix coefficients.
    reset_gain_history: bool = False  # Start this element's smoothed gains at zero for this frame.
    layout_mixes: Tuple[LayoutMix, ...] = ()
    point_controls: Optional[PointControls] = None
    point_geometry: Optional[PointGeometry] = None
    hoa_nfc_ref_dist: float = 0.0  # HOA near-field compensation reference distance in metres. Zero disables it.


@dataclass(frozen=True)
class ChannelLock:
    """ADM channelLock: move to the nearest loudspeaker, within max_distance if given."""
    max_distance: Optional[float] = None


@dataclass(frozen=True)
class PolarZone:
    """ADM zoneExclusion zone in degrees; the azimuth range runs anticlockwise from min to max."""
    min_elevation: float
    max_elevation: float
    min_azimuth: float
    max_azimuth: float


@dataclass(frozen=True)
class CartesianZone:
    """ADM zoneExclusion zone bounding x, y and z of the nominal loudspeaker direction."""
    min_x: float
    max_x: float
    min_y: float
    max_y: float
    min_z: float
    max_z: float


@dataclass(frozen=True)
class PolarScreen:
    """An ADM screen by its centre (degrees, distance 0 to 1) and azimuth opening angle of
    the width (0 to 180); aspect_ratio is width over height. The defaults give the BS.2076
    default screen."""
    aspect_ratio: float = 1.78
    azimuth: float = 0.0
    elevation: float = 0.0
    distance: float = 1.0
    width_azimuth: float = 58.0


@dataclass(frozen=True)
class CartesianScreen:
    """An ADM screen by its centre X, Y, Z (each within [-1, 1]) and width along X (0 to 2)."""
    aspect_ratio: float
    x: float
    y: float
    z: float
    width_x: float


def screen_struct(screen: Union[PolarScreen, CartesianScreen]) -> ScreenStruct:
    s = ScreenStruct()
    s.struct_size = C.sizeof(ScreenStruct)
    s.aspect_ratio = screen.aspect_ratio
    if isinstance(screen, PolarScreen):
        s.azimuth, s.elevation, s.distance, s.width_azimuth = (screen.azimuth, screen.elevation, screen.distance,
                                                               screen.width_azimuth)
    else:
        s.kind = 1
        s.centre, s.width_x = Vec3(screen.x, screen.y, screen.z), screen.width_x
    return s


def _screen(s: ScreenStruct) -> Union[PolarScreen, CartesianScreen]:
    if s.kind == 0:
        return PolarScreen(s.aspect_ratio, s.azimuth, s.elevation, s.distance, s.width_azimuth)
    return CartesianScreen(s.aspect_ratio, s.centre.x, s.centre.y, s.centre.z, s.width_x)


def _edges(horizontal: int, vertical: int) -> Tuple[Optional[str], Optional[str]]:
    name = lambda v: EDGES[v] if v < len(EDGES) else str(v)  # noqa: E731
    return name(horizontal), name(vertical)


@dataclass(frozen=True)
class Endpoint:
    position: Tuple[float, float, float]  # Physical x, y, z, ADM azimuth, elevation, distance, or ADM X, Y, Z.
    gain: float
    # ADM width, height, depth: degrees and distance for polar, 0 to 1 for Cartesian.
    extent: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    channel_lock: Optional[ChannelLock] = None  # ADM polar endpoints only.
    divergence: Tuple[float, float] = (0.0, 0.0)  # ADM polar objectDivergence value and azimuth range.
    zone_exclusion: Tuple[Union[PolarZone, CartesianZone], ...] = ()  # ADM polar endpoints only.
    # ADM polar endpoints only: the reference screen of a screen-related position, and
    # screenEdgeLock as (None, "left" or "right"), (None, "top" or "bottom").
    screen_ref: Optional[Union[PolarScreen, CartesianScreen]] = None
    screen_edge_lock: Tuple[Optional[str], Optional[str]] = (None, None)
    diffuse: float = 0.0  # ADM endpoints: the share of the power a renderer decorrelates.


@dataclass(frozen=True)
class Update:
    """A timed motion of an element: a ramp from first to last."""
    element_id: int
    kind: str  # One of UPDATE_KINDS.
    activation: str  # One of ACTIVATIONS.
    begin_sample: Optional[int]  # Integer sample positions; None when not representable.
    end_sample: Optional[int]
    first: Endpoint
    last: Endpoint
    # Exact endpoints: begin_sample and end_sample less the ADM polar fractions.
    begin_time: Optional[Fraction] = None
    end_time: Optional[Fraction] = None
    source_index: Optional[int] = None  # OAMD updates: the source carrying them and their ramp.
    ramp_samples: Optional[int] = None
    iamf_position: Optional[IamfPosition] = None  # iamf_motion updates; first and last hold its ends.


@dataclass(frozen=True)
class Source:
    """A native metadata payload (OAMD) that the frame's scene comes from."""
    access_unit: int
    source_byte_offset: int
    source_bit_offset: int
    applies_at: Optional[int]  # Sample where its metadata takes effect.
    coverage_end: Optional[int]
    audio_owner: bool  # It belongs to the access unit that carried the frame's audio.
    object_count: int
    dynamic_count: int
    lfe_present: bool
    isf_format: Optional[int]
    payload: bytes = field(repr=False)
    issues: Tuple[Tuple[int, int], ...] = ()  # (OOA_ISSUE_* code, payload bit)


@dataclass(frozen=True)
class SceneFrame:
    """A scene frame owned by Python: PCM planes in signal order, elements and updates."""
    epoch: int
    sample_rate: int
    start_sample: int
    sample_count: int  # Also when no signal is active, as in a gap between objects.
    codec_valid: Tuple[Optional[int], Optional[int]]  # Frame-relative valid range; None is an open edge.
    signal_ids: Tuple[int, ...]
    planes: Tuple[array.array, ...] = field(repr=False)
    elements: Tuple[Element, ...] = ()
    updates: Tuple[Update, ...] = ()
    sources: Tuple[Source, ...] = ()
    binding_unresolved: bool = False  # Decoder PCM with an incomplete signal-to-speaker mapping.
    output_gains: Tuple[Tuple[int, float], ...] = ()  # Full-band channel thresholds and linear gains.

    def plane(self, signal_id: int) -> array.array:
        return self.planes[self.signal_ids.index(signal_id)]


def _check(operation: str, status: int) -> None:
    if status != 0:
        raise Error(operation, status)


def copy_plane(view: SignalView, count: int) -> array.array:
    values = array.array("f")
    stride = view.sample_stride or 1
    if stride == 1:
        if count:
            values.frombytes(C.string_at(view.samples, count * C.sizeof(C.c_float)))
    else:
        values.extend(view.samples[i * stride] for i in range(count))
    return values


def _direct_speaker(library, frame, index: int) -> AdmDirectSpeaker:
    v = sized(AdmDirectSpeakerView)
    _check("adm_direct_speaker", library.call("adm_direct_speaker", frame, index, C.addressof(v)))
    labels = tuple(_text(v.speaker_labels[i]) for i in range(v.speaker_label_count))
    return AdmDirectSpeaker(v.signal_id, v.azimuth, v.elevation, v.distance, v.gain,
                            (_optional(v.azimuth_min), _optional(v.azimuth_max)),
                            (_optional(v.elevation_min), _optional(v.elevation_max)),
                            (_optional(v.distance_min), _optional(v.distance_max)),
                            _optional(v.low_pass), _optional(v.high_pass), _text(v.common_pack_id), labels,
                            (v.cartesian_position.x, v.cartesian_position.y, v.cartesian_position.z)
                            if v.cartesian else None,
                            GainRamp(v.ramp_begin_sample, v.ramp_end_sample,
                                     v.ramp_begin_sample - _fraction(v.ramp_begin_fraction),
                                     v.ramp_end_sample - _fraction(v.ramp_end_fraction), v.ramp_first_gain)
                            if v.gain_ramp else None, _edges(v.screen_edge_horizontal, v.screen_edge_vertical),
                            *(_optional(getattr(v, name)) if _has_field(v, name) else None for name in CARTESIAN_BOUNDS))


def _fraction(f: FractionStruct) -> Fraction:
    return Fraction(f.numerator, f.denominator) if f.numerator else Fraction(0)


def _has_field(value: C.Structure, name: str) -> bool:
    field = getattr(type(value), name)
    # Output views report bytes written. Borrowed inputs carry their own size.
    return field.offset + field.size <= getattr(value, "written_size", value.struct_size)


def _endpoint(e: EndpointStruct, extent: Optional[ExtentStruct] = None, params=None, diffuse: float = 0.0) -> Endpoint:
    size = (extent.width, extent.height, extent.depth) if extent is not None else (0.0, 0.0, 0.0)
    lock, divergence, zones, reference, edges = None, (0.0, 0.0), [], None, (None, None)
    if params:
        p = params.contents
        if _has_field(p, "channel_lock") and p.channel_lock:
            lock = ChannelLock(p.max_distance if _has_field(p, "max_distance") and p.max_distance_known else None)
        divergence = (p.divergence if _has_field(p, "divergence") else 0.0,
                      p.azimuth_range if _has_field(p, "azimuth_range") else 0.0)
        if _has_field(p, "zones"):
            for i in range(p.zones.count):
                z = ZoneStruct.from_address(p.zones.data + i * p.zones.stride)
                zones.append(PolarZone(z.min_elevation, z.max_elevation, z.min_azimuth, z.max_azimuth) if z.kind == 0
                             else CartesianZone(z.min_x, z.max_x, z.min_y, z.max_y, z.min_z, z.max_z))
        if _has_field(p, "screen_ref") and p.screen_ref:
            screen = p.reference_screen if _has_field(p, "reference_screen") else None
            reference = _screen(screen.contents) if screen else PolarScreen()
        horizontal = p.screen_edge_horizontal if _has_field(p, "screen_edge_horizontal") else 0
        vertical = p.screen_edge_vertical if _has_field(p, "screen_edge_vertical") else 0
        edges = _edges(horizontal, vertical)
    return Endpoint((e.position.x, e.position.y, e.position.z), e.gain, size, lock, divergence, tuple(zones),
                    reference, edges, diffuse)


def _iamf_curve(c: IamfCurveStruct) -> IamfCurve:
    return IamfCurve(IAMF_SHAPES[c.shape] if c.shape < len(IAMF_SHAPES) else str(c.shape), c.start, c.end, c.control,
                     c.control_sample)


def _iamf_gains(gains: Array) -> Tuple[Tuple[IamfGainSubblock, ...], ...]:
    tracks = []
    for t in range(gains.count):
        track = IamfGainTrackStruct.from_address(gains.data + t * gains.stride)
        subblocks = track.subblocks
        tracks.append(tuple(
            IamfGainSubblock(b.begin_sample, b.end_sample, _iamf_curve(b.gain_db))
            for b in (IamfGainSubblockStruct.from_address(subblocks.data + n * subblocks.stride)
                      for n in range(subblocks.count))))
    return tuple(tracks)


def _speakers(values: Array) -> Tuple[Speaker, ...]:
    return tuple(speaker(SpeakerStruct.from_address(values.data + i * values.stride)) for i in range(values.count))


def _layout_mixes(values: Array) -> Tuple[LayoutMix, ...]:
    mixes = []
    for i in range(values.count):
        mix = LayoutMixStruct.from_address(values.data + i * values.stride)
        terms = mix.terms
        entries = (MixTermStruct.from_address(terms.data + n * terms.stride) for n in range(terms.count))
        mixes.append(LayoutMix(mix.begin, mix.end, _speakers(mix.speakers),
                               tuple(MixTerm(t.signal_id, t.output, t.gain) for t in entries),
                               bool(mix.extend), bool(mix.fallback)))
    return tuple(mixes)


def _point_controls(element: ElementView) -> Optional[PointControls]:
    if not _has_field(element, "point_controls") or not element.point_controls:
        return None
    controls = element.point_controls.contents
    a = controls.spreads
    rows = (PointSpreadStruct.from_address(a.data + i * a.stride) for i in range(a.count))
    return PointControls(bool(controls.arc_cap), controls.snap_angle, _speakers(controls.excluded),
                         tuple(PointSpread(s.begin, s.end, s.first, s.second) for s in rows))


def _point_geometry(element: ElementView) -> Optional[PointGeometry]:
    if not _has_field(element, "point_geometry") or not element.point_geometry:
        return None
    geometry = element.point_geometry.contents
    screen = PointScreen(geometry.width_azimuth, geometry.aspect_ratio) if geometry.screen_linked else None
    a = geometry.radii
    rows = (PointRadiusStruct.from_address(a.data + i * a.stride) for i in range(a.count))
    return PointGeometry(screen, tuple(PointRadius(r.begin, r.end, r.radius, r.radius_aux) for r in rows))


def copy_frame(library, frame) -> SceneFrame:
    """Copies a borrowed native frame; the caller keeps and releases its reference."""
    info = sized(FrameInfoStruct)
    _check("frame_info", library.call("frame_info", frame, C.addressof(info)))
    # Empty scenes are valid. Preserve a missing speaker mapping only when
    # the decoder explicitly reports a partial binding for this PCM.
    unresolved = False
    if info.signal_count and not info.element_count and "dts_ace_frame_info" in library._calls:
        from .dts import ACE_BINDINGS, _ace_frame_info
        ace = _ace_frame_info(library, frame)
        unresolved = ace is not None and ACE_BINDINGS[ace.binding] == "partial"
    planes, ids = [], []
    for i in range(info.signal_count):
        view = sized(SignalView)
        _check("frame_signal", library.call("frame_signal", frame, i, C.addressof(view)))
        planes.append(copy_plane(view, view.sample_count))
        ids.append(view.signal_id)
    elements = []
    for i in range(info.element_count):
        e = sized(ElementView)
        _check("frame_element", library.call("frame_element", frame, i, C.addressof(e)))
        speakers = _speakers(e.speakers)
        kind = ELEMENT_KINDS[e.kind] if e.kind < len(ELEMENT_KINDS) else str(e.kind)
        direct = _direct_speaker(library, frame, i) if e.kind == ADM_DIRECT_SPEAKER else None
        slot = None
        if kind.startswith("oamd_"):
            slot = NativeSlot(e.bed_instance, e.bed_role, e.isf_format, e.isf_ring, e.isf_number, e.dynamic_ordinal,
                              bool(e.lfe_bypass), e.joc_row)
        components, normalization = (), None
        if kind == "hoa":
            gains = e.hoa_component_gains if _has_field(e, "hoa_component_gains") else None
            rows = (HoaComponentStruct.from_address(e.hoa_components.data + n * e.hoa_components.stride)
                    for n in range(e.hoa_components.count))
            components = tuple(HoaComponent(c.order, c.degree, gains[n] if gains else 1.0)
                               for n, c in enumerate(rows))
            normalization = HOA_NORMALIZATIONS[e.hoa_normalization]
        elements.append(Element(e.element_id, kind, tuple(e.signal_ids[n] for n in range(e.signal_count)),
                                speakers, direct, bool(e.surround_side_pair), slot, _iamf_gains(e.iamf_gains),
                                components, normalization, e.gain_smoothing if _has_field(e, "gain_smoothing") else 0.0,
                                _has_field(e, "reset_gain_history") and bool(e.reset_gain_history),
                                _layout_mixes(e.layout_mixes) if _has_field(e, "layout_mixes") else (),
                                _point_controls(e), _point_geometry(e),
                                e.hoa_nfc_ref_dist if _has_field(e, "hoa_nfc_ref_dist") else 0.0))
    updates = []
    for i in range(info.update_count):
        u = sized(UpdateView)
        _check("frame_update", library.call("frame_update", frame, i, C.addressof(u)))
        known = bool(u.absolute_time_known)
        begin = u.begin_sample if known else None
        end = u.end_sample if known else None
        begin_time = end_time = None
        if known:
            begin_time, end_time = Fraction(begin), Fraction(end)
            if u.kind in (ADM_POLAR, ADM_CARTESIAN):
                begin_time -= _fraction(u.begin_fraction)
                end_time -= _fraction(u.end_fraction)
        native = u.kind == OAMD_NATIVE
        position = None
        if u.iamf_position:
            p = u.iamf_position.contents
            position = IamfPosition(IAMF_COORDINATES.get(p.coordinates, str(p.coordinates)),
                                    tuple(_iamf_curve(v) for v in p.values))
        updates.append(Update(u.element_id, UPDATE_KINDS[u.kind] if u.kind < len(UPDATE_KINDS) else str(u.kind),
                              ACTIVATIONS[u.activation] if u.activation < len(ACTIVATIONS) else str(u.activation),
                              begin, end, _endpoint(u.first, u.first_extent, u.first_params, u.first_diffuse),
                              _endpoint(u.last, u.last_extent, u.last_params, u.last_diffuse),
                              begin_time, end_time,
                              u.source_index if native else None, u.ramp_samples if native else None, position))
    sources = []
    for i in range(info.source_count):
        s = sized(SourceView)
        _check("frame_source", library.call_typed("frame_source", (I32, P, U32, P), frame, i, C.addressof(s)))
        issues = []
        for n in range(s.issue_count):
            v = sized(IssueView)
            _check("frame_issue", library.call_typed("frame_issue", (I32, P, U32, U32, P), frame, i, n,
                                                     C.addressof(v)))
            issues.append((v.issue, v.payload_bit))
        sources.append(Source(s.access_unit, s.source_byte_offset, s.source_bit_offset,
                              s.applies_at if s.applies_at_known else None,
                              s.coverage_end if s.coverage_end_known else None, bool(s.audio_owner), s.object_count,
                              s.dynamic_count, bool(s.lfe_present), s.isf_format if s.isf_format_known else None,
                              C.string_at(s.payload, s.payload_bytes) if s.payload and s.payload_bytes else b"",
                              tuple(issues)))
    output_gains = []
    if _has_field(info, "output_gains"):
        gains = info.output_gains
        for i in range(gains.count):
            item = OutputGainStruct.from_address(gains.data + i * gains.stride)
            output_gains.append((item.full_band_channels, item.gain))
    valid = info.codec_valid
    return SceneFrame(info.epoch, info.sample_rate, info.start_sample, info.sample_count,
                      (valid.begin if valid.begin_known else None, valid.end if valid.end_known else None),
                      tuple(ids), tuple(planes), tuple(elements), tuple(updates), tuple(sources), unresolved,
                      tuple(output_gains))


class NativeFrame:
    """One reference to a libooa frame, kept until release().

    Renderers consume native frames. copy() returns a SceneFrame that Python
    owns; the native frame's own views are valid only while it is held.
    """

    def __init__(self, library, handle):
        self.library = library
        self._handle = handle  # The reference handed over by the delivering call.

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.release()

    def __del__(self):
        try:
            self.release()
        except Exception:
            pass

    @property
    def released(self) -> bool:
        return not self._handle

    def handle(self, library=None):
        """Borrow the frame pointer for its owner or another wrapper of the same loaded library."""
        if not self._handle:
            from . import ClosedError
            raise ClosedError("frame is released")
        if library is not None and library._dll._handle != self.library._dll._handle:
            raise ValueError("native frame belongs to a different loaded libooa. Use its original library, "
                             "or pass frame.copy() to a compatible scene renderer.")
        return self._handle

    def release(self) -> None:
        """Drops this reference; copies made earlier stay valid."""
        if self._handle:
            handle, self._handle = self._handle, None
            self.library.call("frame_release", handle)

    def info(self) -> FrameInfoStruct:
        """The output_gains array borrows this frame's storage. Use copy() to retain its values."""
        info = sized(FrameInfoStruct)
        _check("frame_info", self.library.call("frame_info", self.handle(), C.addressof(info)))
        return info

    def copy(self) -> SceneFrame:
        return copy_frame(self.library, self.handle())
