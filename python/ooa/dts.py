# SPDX-License-Identifier: Apache-2.0
"""Read DTS channel beds, experimental DTS-HD scenes, DTS-UHD point objects, Ambisonics and ACE full mixes."""
from __future__ import annotations

import ctypes as C
from dataclasses import dataclass
from itertools import islice
from typing import Iterable, Iterator

from . import (ACCESS_UNIT, BYTE_STREAM, DTS_ACE_CHANNEL_MASK, DTS_ACE_ENVELOPE_V1,
               DTS_EXPRESS_LFE16, DTS_EXPRESS_LFE24, DTS_EXSS_MIX_DRC_PERCENT, DTS_EXSS_MIX_RESAMPLE,
               DTS_HD_EXPANDED_SOURCES, DTS_SELECT_EXPRESS_PRESENTATION, DTS_SELECT_EXSS_PRESENTATION,
               DTS_SELECT_UHD_PRESENTATION, DTS_UHD_BED_MASK_ORDER, DTS_UHD_NEW_POINTS, DTS_UHD_SCALES,
               DTS_UHD_SOURCE_INDICES, END, F64, I64, NEED_INPUT, OK, OUT_HEADER, P, U32, U64,
               Array, CapabilityError, ClosedError, Error, Speaker, SpeakerStruct, _decoder_diagnostic,
               signed, sized, speaker, unsigned)
from .scene import NativeFrame, _has_field

PROFILES = ("unknown", "core", "es", "core_96_24", "hd_hra", "hd_ma", "hd_ma_x", "hd_ma_x_imax", "express",
            "uhd_xll", "uhd_ace", "exss_mix")
NATIVE_PRESENTATIONS = {"native_core_v1": 5, "native_xll_core_v1": 6, "native_hd_objects_v1": 7,
                        "native_fixed_heights_v1": 8, "native_96_24_v1": 9, "native_es_v1": 10,
                        "native_hra_v1": 11, "native_express_v1": 12, "native_ace_v1": 13, "native_xll_v1": 14,
                        "native_express_stereo_v1": 15, "native_mono_a_v1": 16, "native_mono_b_v1": 17,
                        "native_exss_mix_v1": 18, "native_auto_v1": 19}
EXPRESS_PRESENTATIONS = ("native_express_v1", "native_express_stereo_v1")
PRESENTATIONS = {"auto": 0, "compatibility_bed": 1, "uhd_objects": 2, "hd_mode1_v1": 3, "hd_objects_v1": 4,
                 **NATIVE_PRESENTATIONS}
HD_FOLDS = {1: "explicit", 2: "position", 3: "components", 4: "mixed"}
HD_STATIC_FIELDS = 1
HD_CORE_RESIDUAL = 2
HD_XLL_MUTED = 4
HD_XLL_FADE_IN = 8
UHD_SCALE_MODES = {flag: name for name, flag in DTS_UHD_SCALES.items()}
SELECT_OBJECTS = 4
MAX_OBJECT_IDS = 32
UHD_ADJUSTMENTS = 0x80000000  # dts_create only.
UHD_OBJECT_COUNT = 224  # 224..255 are group IDs.
ACE_MAX_CHANNELS = 10
ACE_UNKNOWN_ROLE = 0xFFFFFFFF  # OOA_DTS_ACE_UNKNOWN_ROLE
ACE_PREDICTIONS = ("uniform11", "unary21")
ACE_SPECTRAL_PROFILES = {0: "default", DTS_ACE_ENVELOPE_V1: "envelope_v1"}
ACE_BINDINGS = ("unique", "partial", "external")


class AceOptions(C.Structure):
    _fields_ = [("prediction", U32), ("source_count", U32), ("source_roles", U32 * ACE_MAX_CHANNELS)]


class UhdAdjustmentStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("object_id", U32), ("gain_db", F64),
                ("azimuth_delta", F64), ("elevation_delta", F64)]


class Config(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("input_mode", U32), ("presentation", U32),
                ("epoch", U64), ("start_sample", I64), ("source_byte_offset", U64),
                ("object_count", U32), ("object_ids", C.c_uint8 * MAX_OBJECT_IDS), ("ace", AceOptions),
                ("express_presentation", U32), ("uhd_presentation", U32), ("uhd_adjustments", Array),
                ("exss_presentation", U32), ("exss_mix_drc_percent", U32), ("ace_channel_mask", U32)]


class UhdClockStruct(C.Structure):
    _fields_ = [(name, U32) for name in ("rate_hz", "duration_ticks", "sync_frame",
                                         "time_code_present", "time_code_hi", "time_code_lo")]


@dataclass(frozen=True)
class DtsUhdClock:
    """Physical AU timing. The raw optional 36-bit time code is separate from start_sample."""
    rate_hz: int
    duration_ticks: int
    sync_frame: bool
    time_code: int | None


def _uhd_clock(view) -> DtsUhdClock | None:
    if not _has_field(view, "uhd_clock") or not view.uhd_clock.rate_hz:
        return None
    c = view.uhd_clock
    stamp = (c.time_code_hi << 32) | c.time_code_lo if c.time_code_present else None
    return DtsUhdClock(c.rate_hz, c.duration_ticks, bool(c.sync_frame), stamp)


class UhdSyncStruct(C.Structure):
    _fields_ = OUT_HEADER + [("offset", U32), ("required_bytes", U32), ("frame_bytes", U32),
                             ("ftoc_bytes", U32), ("full_channel", U32), ("sample_rate", U32),
                             ("sample_count", U32), ("uhd_clock", UhdClockStruct)]


@dataclass(frozen=True)
class DtsUhdSync:
    """Result of Library.dts_uhd_find_sync. All byte offsets refer to the supplied window.

    ooa.OK locates the first supported sync AU. frame_bytes is its physical
    size including the FTOC. full_channel distinguishes a full channel mix
    from a general mix. Decoding the payload is a separate operation.
    ooa.NEED_INPUT gives the offset of the suffix to retain and the total
    required_bytes from that offset. At EOF, ooa.END skips the entire window.
    """
    status: int
    offset: int
    required_bytes: int
    frame_bytes: int
    ftoc_bytes: int
    full_channel: bool
    sample_rate: int
    sample_count: int
    uhd_clock: DtsUhdClock | None = None


class UhdStudio(C.Structure):
    _fields_ = [("radius_m", C.c_uint8), ("horizontal_angle_deg", C.c_uint8), ("aspect_ratio", C.c_uint8)]


class UhdObjectStruct(C.Structure):
    _fields_ = [(name, U32) for name in (
        "struct_size", "object_id", "presentation_index", "object_type", "importance",
        "loudness_present", "loudness_code", "match_replaced", "match_similar",
        "interactive", "limits_present", "max_boost_db", "max_attenuation_db",
        "max_azimuth_delta", "max_elevation_delta")] + [("integrated_loudness", F64)]


class UhdMeasurementStruct(C.Structure):
    _fields_ = [("loudness_code", U32), ("asset_type", U32), ("measurement_type", U32),
                ("integrated_loudness", F64)]


class UhdDrcProfileStruct(C.Structure):
    _fields_ = [("curve_present", U32), ("curve_index", U32), ("curve_code", U32), ("smoothing_present", U32),
                ("smoothing_codes", U32 * 6), ("curve_parameters", F64 * 7), ("smoothing_parameters", F64 * 6)]


class UhdStaticMetadataStruct(C.Structure):
    _fields_ = [(name, U32) for name in (
        "struct_size", "presentation_index", "packet_count", "packet_bytes", "packets_received",
        "update", "reused", "complete", "nominal", "measurement_count", "available_measurements",
        "offline_present", "offline")] + [("measurements", UhdMeasurementStruct * 16),
                                        ("profiles", UhdDrcProfileStruct * 3)]


class UhdPbrStruct(C.Structure):
    _fields_ = [(name, U32) for name in (
        "enabled", "sync_present", "sync_offset_bytes", "initial_delay_frames",
        "buffer_bytes", "payload_bytes", "buffered_bytes", "muted")]


class ExssSelection(C.Structure):
    _fields_ = [("present", U32), ("presentation", U32), ("asset", U32)]


class ExssDrcStruct(C.Structure):
    _fields_ = [("requested_percent", U32), ("asset_mask", U32), ("rev2_mask", U32), ("custom_mask", U32)]


class ExssXllStruct(C.Structure):
    _fields_ = [("asset_mask", U32), ("core_mask", U32), ("muted_mask", U32), ("fade_in_mask", U32)]


class Info(C.Structure):
    _fields_ = OUT_HEADER + [("profile", U32), ("compatibility_fallback", U32),
                             ("standard_heights", U32), ("access_unit_bytes", U32),
                             ("available_ids", U32 * 8), ("active_ids", U32 * 8), ("hd_fold", U32),
                             ("hd_declarations", U32), ("hd_position_mask", U32), ("hd_au_flags", U32),
                             ("uhd_scale_mode", U32), ("uhd_scale_mask", U32), ("uhd_scale_codes", U32 * 4),
                             ("uhd_presentation_count", U32), ("uhd_selectable_mask", U32),
                             ("uhd_presentation_mask", U32), ("uhd_presentation_index", U32),
                             ("uhd_waveform_count", U32), ("uhd_studios", UhdStudio * 32),
                             ("uhd_default_representation", U32), ("uhd_default_channel_mask", U32),
                             ("uhd_objects", Array), ("uhd_static_metadata", Array), ("uhd_pbr", UhdPbrStruct),
                             ("core_padding_samples", U32), ("reserved_after_padding", U32), ("exss", ExssSelection),
                             ("exss_asset_mask", U32), ("exss_drc", ExssDrcStruct), ("exss_xll", ExssXllStruct),
                             ("exss_core_aus", U32), ("exss_mix_lookahead_samples", U32),
                             ("uhd_clock", UhdClockStruct)]


class AceInfo(C.Structure):
    _fields_ = OUT_HEADER + [
        ("prediction", U32), ("binding", U32), ("lookahead_samples", U32), ("channel_count", U32),
        ("coded_known_mask", U32), ("coded_roles", U32 * ACE_MAX_CHANNELS),
        ("declared", SpeakerStruct * ACE_MAX_CHANNELS), ("sync_frame", U32), ("allocation_models", U32 * 6),
        ("streams_with_spare_bytes", U32), ("nonzero_spare_streams", U32), ("max_spare_bits", U32),
        ("over_budget_streams", U32), ("max_deficit_bits", U32), ("spectral_profile", U32)]


@dataclass(frozen=True)
class DtsAceInfo:
    """ACE metadata for the delivered AU. coded_roles gives speaker role codes
    in encoded order, with None for unknown roles. declared follows the channel
    mask. Only external binding reorders the PCM into declaration order.
    spectral_profile is "default" for libraries earlier than ABI 1.98.
    """
    prediction: str
    binding: str
    lookahead_samples: int
    coded_known_mask: int
    coded_roles: tuple[int | None, ...]
    declared: tuple[Speaker, ...]
    sync_frame: bool
    allocation_models: tuple[int, ...]
    streams_with_spare_bytes: int
    nonzero_spare_streams: int
    max_spare_bits: int
    over_budget_streams: int
    max_deficit_bits: int
    spectral_profile: str = "default"

    @property
    def channel_count(self) -> int:
        return len(self.coded_roles)


@dataclass(frozen=True)
class DtsUhdStudio:
    """Reference monitoring environment for one AP. aspect_ratio is the Table 7-17 index."""
    presentation_index: int
    radius_m: int
    horizontal_angle_deg: int
    aspect_ratio: int


@dataclass(frozen=True)
class UhdAdjustment:
    """Per-object gain in dB (-200 mutes) and offsets in degrees, positive left and up."""
    object_id: int
    gain_db: float = 0.0
    azimuth_delta: float = 0.0
    elevation_delta: float = 0.0


@dataclass(frozen=True)
class DtsUhdObject:
    """Authored metadata shared by all points of an object. Check DtsInfo.active_ids for activity."""
    object_id: int
    presentation_index: int
    object_type: int
    importance: int
    loudness_code: int | None = None
    integrated_loudness: float | None = None
    match_replaced: bool | None = None
    match_similar: bool | None = None
    interactive: bool = False
    limits_present: bool = False
    max_boost_db: int = 0
    max_attenuation_db: int = 0
    max_azimuth_delta: int = 0
    max_elevation_delta: int = 0


@dataclass(frozen=True)
class DtsUhdMeasurement:
    """Integrated loudness for one asset type within an audio presentation."""
    loudness_code: int
    asset_type: int
    measurement_type: int
    integrated_loudness: float


@dataclass(frozen=True)
class DtsUhdDrcProfile:
    """Signalled curve and smoothing data, in TS 103 491 Tables 7-15 and 7-8 order."""
    curve_index: int | None = None
    curve_code: int | None = None
    curve_parameters: tuple[float, ...] = ()
    smoothing_codes: tuple[int, ...] | None = None
    smoothing_parameters: tuple[float, ...] = ()


@dataclass(frozen=True)
class DtsUhdStaticMetadata:
    """Snapshot of one presentation. measurement_count is declared, len(measurements) is available."""
    presentation_index: int
    packet_count: int
    packet_bytes: int
    packets_received: int
    update: bool
    reused: bool
    complete: bool
    nominal: bool
    measurement_count: int
    offline: bool | None
    measurements: tuple[DtsUhdMeasurement, ...]
    profiles: tuple[DtsUhdDrcProfile, ...]


@dataclass(frozen=True)
class DtsUhdPbr:
    """Physical XLL payload and queue state after this AU. A muted frame retains its time interval."""
    sync_present: bool
    sync_offset_bytes: int | None
    initial_delay_frames: int | None
    buffer_bytes: int | None
    payload_bytes: int
    buffered_bytes: int
    muted: bool


@dataclass(frozen=True)
class DtsExssDrc:
    """Pre-mix dynamic range controls for one AU. Bit i denotes logical asset i."""
    requested_percent: int
    asset_mask: int   # Assets supplying their own DRC coefficients.
    rev2_mask: int    # Subset using Rev2 coefficients.
    custom_mask: int  # Mixing stages supplying a shared custom coefficient.


@dataclass(frozen=True)
class DtsExssXll:
    """XLL contributions to one mixed AU. Bit i denotes logical asset i."""
    asset_mask: int    # Active assets carrying XLL.
    core_mask: int     # Playing the compatible Core during XLL recovery.
    muted_mask: int    # Standalone assets waiting for a lossless frame.
    fade_in_mask: int  # Standalone assets fading in after a stream switch.


@dataclass(frozen=True)
class DtsInfo:
    """Backend profile and the actual presentation delivered for one output frame."""
    profile: str
    compatibility_fallback: bool
    standard_heights: bool
    access_unit_bytes: int
    available_ids: tuple[int, ...] | None = None
    active_ids: tuple[int, ...] | None = None
    hd_fold: str | None = None
    hd_declarations: int | None = None
    hd_position_ids: tuple[int, ...] | None = None
    hd_static_fields: bool | None = None
    hd_core_residual: bool | None = None
    xll_muted: bool = False
    xll_fade_in: bool = False
    uhd_scale_mode: str | None = None
    uhd_scale_mask: int = 0
    uhd_scale_codes: tuple[int | None, ...] = (None,) * 4  # 2, 5, 7, 11 full-band channels.
    uhd_presentation_count: int | None = None
    uhd_selectable_indices: tuple[int, ...] | None = None
    uhd_presentation_indices: tuple[int, ...] | None = None  # AP and dependencies, or APs matching object IDs.
    uhd_presentation_index: int | None = None  # Raw AP index, absent for explicit object selection.
    uhd_waveform_count: int | None = None  # Original XLL waveforms across all APs, excluding derived planes.
    uhd_studios: tuple[DtsUhdStudio, ...] = ()  # Explicit references in participating APs, in wire order.
    uhd_default_representation: int | None = None  # Annex B type for this AU, 0 for a bed or undetermined.
    uhd_default_channel_mask: int | None = None  # Table B-5 speaker bits for a pure default bed.
    uhd_objects: tuple[DtsUhdObject, ...] = ()
    uhd_static_metadata: tuple[DtsUhdStaticMetadata, ...] = ()
    uhd_pbr: DtsUhdPbr | None = None
    core_padding_samples: int = 0  # Alignment at the output rate, included in sample_count.
    exss_presentation: int | None = None  # Explicit ExSS presentation index.
    exss_asset: int | None = None  # Lowest active logical ID, independent of descriptor order.
    exss_asset_mask: int | None = None  # For exss_mix, bit i denotes logical asset i.
    exss_drc: DtsExssDrc | None = None
    exss_xll: DtsExssXll | None = None
    exss_core_aus: int = 0  # Physical AUs in an embedded Core frame. Zero when absent or unavailable.
    exss_mix_lookahead_samples: int = 0  # Filter lookahead at the output rate, already time-aligned.
    uhd_clock: DtsUhdClock | None = None  # ABI 1.122. Includes ACE lookahead and XLL PBR startup.


def _drc_profile(p: UhdDrcProfileStruct) -> DtsUhdDrcProfile:
    index = p.curve_index if p.curve_present else None
    return DtsUhdDrcProfile(index, p.curve_code if index == 15 else None,
                            tuple(p.curve_parameters) if index == 15 else (),
                            tuple(p.smoothing_codes) if p.smoothing_present else None,
                            tuple(p.smoothing_parameters) if p.smoothing_present else ())


def _uhd_static_metadata(values: Array) -> tuple[DtsUhdStaticMetadata, ...]:
    result = []
    for i in range(values.count):
        r = UhdStaticMetadataStruct.from_address(values.data + i * values.stride)
        measurements = tuple(DtsUhdMeasurement(m.loudness_code, m.asset_type, m.measurement_type, m.integrated_loudness)
                             for m in r.measurements[:r.available_measurements])
        result.append(DtsUhdStaticMetadata(
            r.presentation_index, r.packet_count, r.packet_bytes, r.packets_received,
            bool(r.update), bool(r.reused), bool(r.complete), bool(r.nominal), r.measurement_count,
            bool(r.offline) if r.offline_present else None, measurements,
            tuple(_drc_profile(p) for p in r.profiles) if r.complete else ()))
    return tuple(result)


def _uhd_objects(values: Array) -> tuple[DtsUhdObject, ...]:
    rows = (UhdObjectStruct.from_address(values.data + i * values.stride) for i in range(values.count))
    return tuple(DtsUhdObject(
        r.object_id, r.presentation_index, r.object_type, r.importance,
        r.loudness_code if r.loudness_present else None,
        r.integrated_loudness if r.loudness_present else None,
        bool(r.match_replaced) if r.loudness_present else None,
        bool(r.match_similar) if r.loudness_present else None,
        bool(r.interactive), bool(r.limits_present), r.max_boost_db, r.max_attenuation_db,
        r.max_azimuth_delta, r.max_elevation_delta) for r in rows)


def _ids(words) -> tuple[int, ...]:
    return tuple(32 * index + bit for index, word in enumerate(words)
                 for bit in range(word.bit_length()) if word & (1 << bit))


def _ace_frame_info(library, frame) -> AceInfo | None:
    """Read the ACE record of a borrowed frame, or None for other sources."""
    info = sized(AceInfo)
    status = library.call("dts_ace_frame_info", frame, C.byref(info))
    if status == -12:  # OOA_NOT_FOUND
        return None
    if status != OK:
        raise Error("dts_ace_frame_info", status)
    return info


class DtsFrame(NativeFrame):
    """One native reference. copy() gives the scene and PCM as a Python-owned SceneFrame."""

    def dts_info(self) -> DtsInfo:
        info = sized(Info)
        status = self.library.call("dts_frame_info", self.handle(), C.byref(info))
        if status != OK:
            raise Error("dts_frame_info", status)
        profile = PROFILES[info.profile] if info.profile < len(PROFILES) else str(info.profile)
        available = active = None
        # HD object scenes keep the channel backend's profile and report their point indices.
        if _has_field(info, "active_ids") and (profile == "uhd_xll" or any(info.available_ids)):
            available, active = _ids(info.available_ids), _ids(info.active_ids)
        fold = HD_FOLDS.get(info.hd_fold) if _has_field(info, "hd_fold") else None
        declarations = position_ids = None
        static_fields = core_residual = None
        if _has_field(info, "hd_declarations") and info.hd_declarations:
            declarations = info.hd_declarations
            if _has_field(info, "hd_position_mask"):
                position_ids = _ids((info.hd_position_mask,))
        flags = 0
        if _has_field(info, "hd_au_flags"):
            flags = info.hd_au_flags
            if declarations:
                static_fields = bool(flags & HD_STATIC_FIELDS)
                core_residual = bool(flags & HD_CORE_RESIDUAL)
        scale_mode, scale_mask, scale_codes = None, 0, (None,) * 4
        if _has_field(info, "uhd_scale_codes") and info.uhd_scale_mode:
            scale_mode = UHD_SCALE_MODES.get(info.uhd_scale_mode, str(info.uhd_scale_mode))
            scale_mask = info.uhd_scale_mask
            scale_codes = tuple(c if scale_mask & (1 << i) else None for i, c in enumerate(info.uhd_scale_codes))
        count = selectable = selected = index = waveforms = representation = channel_mask = None
        studios = objects = static_metadata = ()
        pbr = None
        if profile == "uhd_xll" and _has_field(info, "uhd_waveform_count"):
            count = info.uhd_presentation_count
            selectable = _ids((info.uhd_selectable_mask,))
            selected = _ids((info.uhd_presentation_mask,))
            if info.uhd_presentation_index != 0xffffffff:
                index = info.uhd_presentation_index
            waveforms = info.uhd_waveform_count
            if _has_field(info, "uhd_studios"):
                studios = tuple(DtsUhdStudio(i, s.radius_m, s.horizontal_angle_deg, s.aspect_ratio)
                                for i, s in enumerate(info.uhd_studios) if s.radius_m)
            if _has_field(info, "uhd_default_representation"):
                representation = info.uhd_default_representation
            if self.library.abi >= (1, 31) and _has_field(info, "uhd_default_channel_mask"):
                channel_mask = info.uhd_default_channel_mask
            if _has_field(info, "uhd_objects"):
                objects = _uhd_objects(info.uhd_objects)
            if _has_field(info, "uhd_pbr") and info.uhd_pbr.enabled:
                r = info.uhd_pbr
                pbr = DtsUhdPbr(bool(r.sync_present), r.sync_offset_bytes if r.sync_present else None,
                                r.initial_delay_frames if r.sync_present else None, r.buffer_bytes or None,
                                r.payload_bytes, r.buffered_bytes, bool(r.muted))
        if profile in ("uhd_xll", "uhd_ace") and _has_field(info, "uhd_static_metadata"):
            static_metadata = _uhd_static_metadata(info.uhd_static_metadata)
        exss = info.exss if _has_field(info, "exss") and info.exss.present else None
        # The mask occupies ABI 1.42 tail padding on 64-bit hosts.
        asset_mask = drc = xll = None
        lookahead = 0
        if profile == "exss_mix":
            if self.library.abi >= (1, 43) and _has_field(info, "exss_asset_mask"):
                asset_mask = info.exss_asset_mask
            if self.library.abi >= (1, 44) and _has_field(info, "exss_drc"):
                values = info.exss_drc
                drc = DtsExssDrc(values.requested_percent, values.asset_mask, values.rev2_mask, values.custom_mask)
            if self.library.abi >= (1, 45) and _has_field(info, "exss_xll"):
                states = info.exss_xll
                xll = DtsExssXll(states.asset_mask, states.core_mask, states.muted_mask, states.fade_in_mask)
            # On 64-bit hosts this field occupies ABI 1.48 tail padding.
            if self.library.abi >= (1, 49) and _has_field(info, "exss_mix_lookahead_samples"):
                lookahead = info.exss_mix_lookahead_samples
        return DtsInfo(profile, bool(info.compatibility_fallback), bool(info.standard_heights), info.access_unit_bytes,
                       available, active, fold, declarations, position_ids, static_fields, core_residual,
                       bool(flags & HD_XLL_MUTED), bool(flags & HD_XLL_FADE_IN), scale_mode, scale_mask, scale_codes,
                       uhd_presentation_count=count, uhd_selectable_indices=selectable,
                       uhd_presentation_indices=selected, uhd_presentation_index=index, uhd_waveform_count=waveforms,
                       uhd_studios=studios, uhd_default_representation=representation,
                       uhd_default_channel_mask=channel_mask, uhd_objects=objects, uhd_static_metadata=static_metadata,
                       uhd_pbr=pbr, core_padding_samples=info.core_padding_samples
                       if _has_field(info, "core_padding_samples") else 0,
                       exss_presentation=exss.presentation if exss is not None else None,
                       exss_asset=exss.asset if exss is not None else None, exss_asset_mask=asset_mask,
                       exss_drc=drc, exss_xll=xll, exss_core_aus=info.exss_core_aus
                       if self.library.abi >= (1, 46) and _has_field(info, "exss_core_aus") else 0,
                       exss_mix_lookahead_samples=lookahead, uhd_clock=_uhd_clock(info))

    def ace_info(self) -> DtsAceInfo:
        """Copy the ACE channel mapping and allocation statistics (ABI 1.23).
        Other profiles raise ooa.Error with status not_found.
        """
        info = _ace_frame_info(self.library, self.handle())
        if info is None:
            raise Error("dts_ace_frame_info", -12)
        roles = tuple(info.coded_roles[i] if info.coded_known_mask & (1 << i) else None
                      for i in range(info.channel_count))
        profile = (info.spectral_profile if self.library.abi >= (1, 98) and _has_field(info, "spectral_profile")
                   else 0)
        return DtsAceInfo(ACE_PREDICTIONS[info.prediction], ACE_BINDINGS[info.binding], info.lookahead_samples,
                          info.coded_known_mask, roles, tuple(speaker(s) for s in info.declared[:info.channel_count]),
                          bool(info.sync_frame), tuple(info.allocation_models), info.streams_with_spare_bytes,
                          info.nonzero_spare_streams, info.max_spare_bits, info.over_budget_streams,
                          info.max_deficit_bits, ACE_SPECTRAL_PROFILES[profile])


def _timeline(epoch: int, start_sample: int, source_byte_offset: int):
    return (unsigned("epoch", epoch, 64), signed("start_sample", start_sample, 64),
            unsigned("source_byte_offset", source_byte_offset, 64))


def _buffer(data):
    view = memoryview(data).cast("B")
    size = unsigned("byte_count", len(view), 32)
    return (C.c_ubyte * size).from_buffer_copy(view)


def _sync_result(status, out, start=0):
    if status not in (OK, NEED_INPUT, END):
        raise Error("dts_uhd_find_sync", status)
    return DtsUhdSync(status, start + out.offset, out.required_bytes, out.frame_bytes, out.ftoc_bytes,
                      bool(out.full_channel), out.sample_rate, out.sample_count, _uhd_clock(out))


def _scan_uhd(library, buffer, size, start, at_end):
    out = sized(UhdSyncStruct)
    ptr = C.cast(buffer, P).value + start if start else buffer
    status = library.call("dts_uhd_find_sync", ptr, size - start, at_end, C.byref(out))
    return _sync_result(status, out, start)


def find_uhd_sync(library, data, *, at_end: bool = False, expected_offset: int = 0) -> DtsUhdSync:
    if not isinstance(at_end, bool):
        raise TypeError("at_end must be a boolean")
    unsigned("expected_offset", expected_offset, 32)
    library.require("dts_uhd_sync")
    view = memoryview(data).cast("B")
    size = unsigned("byte_count", len(view), 32)
    if expected_offset > size:
        raise ValueError("expected_offset exceeds the supplied byte window")
    # Pin immutable input and snapshot mutable data once for all candidate probes.
    buffer = C.c_char_p(data if isinstance(data, bytes) else bytes(view))
    if expected_offset:
        if "dts_uhd_recover_sync" in library._calls:
            out = sized(UhdSyncStruct)
            status = library.call("dts_uhd_recover_sync", buffer, size, expected_offset, at_end, C.byref(out))
            return _sync_result(status, out)
        forward = _scan_uhd(library, buffer, size, expected_offset, at_end)
        if forward.offset == expected_offset:
            if forward.status == NEED_INPUT:
                # Keep the old payload while this exact candidate is unresolved.
                required = expected_offset + forward.required_bytes
                if required >= 1 << 32:
                    raise Error("dts_uhd_find_sync", -8)  # OOA_LIMIT_EXCEEDED on the next window.
                return DtsUhdSync(NEED_INPUT, 0, required, 0, 0, False, 0, 0)
            return forward

    # A short physical packet may have consumed part of the next sync.
    # Advance past only the marker of an earlier, fully contained AU.
    start = 0
    while True:
        candidate = _scan_uhd(library, buffer, size, start, at_end)
        if candidate.status != OK or candidate.offset + candidate.frame_bytes > expected_offset:
            return candidate
        start = candidate.offset + 4


def _adjustments(values: Iterable[UhdAdjustment]) -> Array:
    items = list(islice(values, UHD_OBJECT_COUNT + 1))
    if not 1 <= len(items) <= UHD_OBJECT_COUNT:
        raise ValueError(f"uhd_adjustments must contain 1 to {UHD_OBJECT_COUNT} entries")
    rows = (UhdAdjustmentStruct * len(items))()
    seen = set()
    for row, item in zip(rows, items):
        if not isinstance(item, UhdAdjustment):
            raise TypeError("uhd_adjustments requires ooa.dts.UhdAdjustment entries")
        oid = unsigned("object ID", item.object_id, 8)
        if oid >= UHD_OBJECT_COUNT or oid in seen:
            raise ValueError("uhd_adjustments requires distinct object IDs in 0..223")
        seen.add(oid)
        row.struct_size, row.object_id = C.sizeof(row), oid
        for name, low, high in (("gain_db", -200, 12), ("azimuth_delta", -180, 180), ("elevation_delta", -180, 180)):
            value = getattr(item, name)
            if isinstance(value, bool) or not isinstance(value, (int, float)):
                raise TypeError(f"{name} must be a number")
            if not low <= value <= high:
                raise ValueError(f"{name} must be in {low}..{high}")
            setattr(row, name, value)
    return Array(C.cast(rows, P), len(rows), C.sizeof(UhdAdjustmentStruct))


class DtsReader:
    """Serial worker for a raw DTS stream or one complete access unit per push.

    For uhd_objects, uhd_presentation selects a zero-based ordinal among selectable
    audio presentations (ABI 1.28). The first selectable presentation is the default.
    DtsInfo reports the corresponding raw bitstream indices.
    Alternatively, object_ids selects 1–32 distinct bitstream object or group IDs
    before group masks apply. Reset and clone keep the selection.
    Type 7 indices use automatic width detection by default. For a known encoder,
    uhd_source_index="last_index" uses (n - 1).bit_length() and "count" uses
    n.bit_length() for n active points. Both overrides require ABI 1.26.
    uhd_new_points="strict" requires registration at object start. For new
    indices introduced later, ABI 1.29 can assume a front-centre position
    without position bits ("object_defaults") or read each new point's
    initial position fields ("point_start"). Choose a known encoder convention.
    uhd_scale="strict" rejects explicit presentation scales. With ABI 1.27,
    "table_25" and "text_19" map codes to dB relative to 25 and 19 respectively.
    Source PCM is unchanged. The scene renderer applies the selected output gain.
    From ABI 1.30, uhd_objects also delivers type 4 sound fields as HOA
    elements. Their ACN/SN3D planes include object gain and adaptation.
    With ABI 1.31, uhd_bed_order="mask" binds type 0 channels in Table
    7-28 order, low bit first and left before right. Use it only for a
    known channel order. The default "strict" accepts unambiguous mono.
    ABI 1.36 accepts one UhdAdjustment per distinct object ID (0..223).
    The decoder checks the stream's limits when the object becomes active.
    Reset and clone preserve the adjustments.
    ABI 1.37 reports static loudness and DRC parameters for XLL presentations
    and ACE full mixes in DtsInfo.uhd_static_metadata. They leave PCM unchanged.
    ABI 1.39 automatically buffers XLL streams with peak bit rate smoothing.
    DtsInfo.uhd_pbr.muted marks initial empty scenes. Keep their sample count.
    hd_mode1_v1 requires a 7.1.4 bed with explicit fold rows. hd_objects_v1 also
    accepts a 5.1 bed or position-based folds and enables expanded sources when
    available (ABI 1.15). Both support preroll and deliver all points.
    auto selects the available channel bed and unfolds supported fixed
    heights. compatibility_bed keeps the encoded bed. The explicit native
    presentations (ABI 1.17) select Core, XLL, fixed 7.1.4 or HD objects.
    native_auto_v1 (ABI 1.101) selects a channel bed from the first
    complete AU, including preroll. Core, ES, 96/24, HRA, Core-backed
    or independent XLL and Express each require their native decoder.
    For ExSS, use exss_presentation to select a single asset programme.
    Clone preserves the selection. A change of codec requires reset().
    Supported fixed heights unfold automatically. Request HD objects,
    dual mono or mixes explicitly.
    ABI 1.41 adds native_mono_a_v1 and native_mono_b_v1 to select one
    programme from a dual-mono Core. DtsInfo.core_padding_samples counts
    the trailing alignment samples included in a Core termination frame.
    ABI 1.42 accepts exss_presentation (0..7) for native Core, HD, XLL
    and Express readers. The programme must select one independent asset.
    DtsInfo.exss_asset reports its logical ID across changes in wire order.
    ABI 1.43 adds native_exss_mix_v1 for programmes with multiple active
    assets. Supply exss_presentation even for programme zero. The result
    is one speaker bed with DtsInfo.exss_asset_mask identifying the inputs.
    ABI 1.44 accepts exss_mix_drc_percent (integer 0..100) for that mix.
    None uses the decoder default (100 on ABI 1.44). Zero disables pre-mix
    DRC. DtsInfo.exss_drc identifies the controls used for this AU.
    ABI 1.45 exposes XLL recovery per mixed asset. DtsInfo.exss_xll
    identifies the assets playing Core, waiting silently or fading in.
    While XLL is buffering, native_xll_core_v1 and native_hd_objects_v1
    can deliver a same-rate Core or ES bed with compatibility_fallback.
    Read the current frame's speakers. For fixed heights or a higher
    XLL rate, preroll the initial delay before requesting output.
    ABI 1.46 reassembles embedded Core frames from 1, 2, 4 or 8 physical
    ExSS AUs. DtsInfo.exss_core_aus counts the contributing AUs.
    ABI 1.47 aligns XLL Core, HRA and multi-asset mixes at common Core
    boundaries. The frame covers 1..8 regular AUs, excluding preroll.
    ABI 1.48 adds fixed heights and HD objects to grouped delivery.
    Positions are updated at each physical interval. On a chain of ExSS
    substreams, select the highest directory's presentation. Asset masks
    use bit 8 * substream + local ID.
    ABI 1.49 accepts exss_mix_resample=True for native_exss_mix_v1 with
    48/96 kHz assets. ABI 1.50 also accepts 44.1/88.2 kHz. ABI 1.94
    accepts all combinations within a single family (kHz):
    8/16/32/64/128, 22.05/44.1/88.2/176.4 or 12/24/48/96/192.
    An external primary Core also permits 11.025 kHz output.
    The lowest active ID in the first AU (including preroll) sets the
    output rate. With ABI 1.124 a later primary may have another rate.
    The reader reports the longest filter lookahead among the converted
    voices of each output group, in output samples.
    Each frame waits for the next complete group. Drain the last frame
    with finish() or decode(). The filter lookahead in DtsInfo is already
    accounted for in the delivered timeline.
    ABI 1.18 reports native ADPCM/high-frequency VQ and clone support separately.
    native_96_24_v1 (ABI 1.19) requires X96 and delivers 88.2 or 96 kHz.
    native_es_v1 (ABI 1.19) requires XCh and delivers a separate back centre.
    native_hra_v1 (ABI 1.20) requires a supported DTS-HD High Resolution Audio
    extension and delivers a named channel bed with profile hd_hra.
    native_express_v1 (ABI 1.21) decodes standalone ExSS 0 into a named channel
    bed. By default it requires one presentation and one LBR asset. With ABI
    1.24, express_presentation selects index 0..7 in the presentation table.
    The selection survives reset and clone. Start with decoder initialization,
    either in preroll or the first regular unit. For a known LFE ADPCM
    predictor width, express_lfe_bits=16 or 24 (ABI 1.128) overrides the
    LBR declaration for this reader. The ExSS precision limit still applies.
    native_express_stereo_v1 (ABI 1.40) selects the same programme's embedded
    FL/FR mix. An asset without the stereo downmix flag returns unsupported.
    native_ace_v1 (ABI 1.23) decodes experimental DTS-UHD ACE with one AU
    of lookahead. ace_prediction selects uniform11 (default) or unary21.
    Independently, ace_spectral_profile="envelope_v1" (ABI 1.98) selects
    per-bin-tail refinement, centered partitioning, envelope masking and LTS
    reuse. None and "default" keep the original spectral settings.
    With ABI 1.81, ace_channel_mask supplies the nonzero 32-bit udts
    Table B-5 mask. Each sync AU must match it. This can select between
    overlapping metadata headers. Coded order remains independent.
    ace_source_order supplies one speaker role code per coded signal.
    With ABI 1.95, use None for unknown slots. The decoder infers stereo
    partners and unique remaining assignments. A partial binding keeps
    PCM in coded order without scene elements. A fully resolved source
    order delivers PCM in declared speaker order.
    For ACE, uhd_bed_order='mask' confirms that REM input rows follow
    the declared speaker mask with LFE excluded, independently of PCM order.
    native_xll_v1 (ABI 1.25) decodes a single independent XLL asset without
    Core, up to eight channels. Check dts_info().xll_muted during startup
    or a stream change and xll_fade_in when the new stream becomes audible.
    """

    def __init__(self, library, *, input_mode: str = "byte_stream", presentation: str = "auto",
                 object_ids: Iterable[int] | None = None, epoch: int = 0, start_sample: int = 0,
                 source_byte_offset: int = 0, ace_prediction: str | None = None,
                 ace_spectral_profile: str | None = None,
                 ace_source_order: Iterable[int | None] | None = None, ace_channel_mask: int | None = None,
                 express_presentation: int | None = None, express_lfe_bits: int | None = None,
                 exss_presentation: int | None = None, exss_mix_drc_percent: int | None = None,
                 exss_mix_resample: bool = False,
                 uhd_source_index: str = "auto", uhd_scale: str = "strict", uhd_presentation: int | None = None,
                 uhd_new_points: str = "strict", uhd_bed_order: str = "strict",
                 uhd_adjustments: Iterable[UhdAdjustment] | None = None):
        self.library, self._handle = library, P()
        if input_mode not in ("byte_stream", "access_unit"):
            raise ValueError("input_mode must be byte_stream or access_unit")
        if presentation not in PRESENTATIONS:
            raise ValueError(f"presentation must be one of {', '.join(PRESENTATIONS)}")
        if presentation != "native_ace_v1" and (
                ace_prediction is not None or ace_spectral_profile is not None or
                ace_source_order is not None or ace_channel_mask is not None):
            raise ValueError("ACE options require native_ace_v1")
        config = sized(Config)
        if exss_presentation is not None:
            if presentation not in NATIVE_PRESENTATIONS or presentation == "native_ace_v1":
                raise ValueError("exss_presentation requires a native Core, HD, XLL or Express reader")
            if express_presentation is not None:
                raise ValueError("exss_presentation and express_presentation are mutually exclusive")
            config.exss_presentation = unsigned("exss_presentation", exss_presentation, 3)
            config.required_flags = DTS_SELECT_EXSS_PRESENTATION
        elif presentation == "native_exss_mix_v1":
            raise ValueError("native_exss_mix_v1 requires exss_presentation")
        elif express_presentation is not None:
            if presentation not in EXPRESS_PRESENTATIONS:
                raise ValueError("express_presentation requires a native Express presentation")
            config.express_presentation = unsigned("express_presentation", express_presentation, 3)
            config.required_flags = DTS_SELECT_EXPRESS_PRESENTATION
        if express_lfe_bits is not None:
            if presentation != "native_express_v1":
                raise ValueError("express_lfe_bits requires presentation='native_express_v1'")
            if unsigned("express_lfe_bits", express_lfe_bits, 32) not in (16, 24):
                raise ValueError("express_lfe_bits must be 16 or 24")
            config.required_flags |= DTS_EXPRESS_LFE16 if express_lfe_bits == 16 else DTS_EXPRESS_LFE24
        if exss_mix_drc_percent is not None:
            if presentation != "native_exss_mix_v1":
                raise ValueError("exss_mix_drc_percent requires presentation='native_exss_mix_v1'")
            if not isinstance(exss_mix_drc_percent, int) or isinstance(exss_mix_drc_percent, bool):
                raise TypeError("exss_mix_drc_percent must be an integer")
            if not 0 <= exss_mix_drc_percent <= 100:
                raise ValueError("exss_mix_drc_percent must be in 0..100")
            config.required_flags |= DTS_EXSS_MIX_DRC_PERCENT
            config.exss_mix_drc_percent = exss_mix_drc_percent
        if not isinstance(exss_mix_resample, bool):
            raise TypeError("exss_mix_resample must be a boolean")
        if exss_mix_resample:
            if presentation != "native_exss_mix_v1":
                raise ValueError("exss_mix_resample requires presentation='native_exss_mix_v1'")
            config.required_flags |= DTS_EXSS_MIX_RESAMPLE
        if uhd_presentation is not None:
            if presentation != "uhd_objects":
                raise ValueError("uhd_presentation requires presentation='uhd_objects'")
            if object_ids is not None:
                raise ValueError("uhd_presentation and object_ids are mutually exclusive")
            config.uhd_presentation = unsigned("uhd_presentation", uhd_presentation, 5)
            config.required_flags = DTS_SELECT_UHD_PRESENTATION
        elif object_ids is not None:
            if presentation != "uhd_objects":
                raise ValueError("object_ids requires presentation='uhd_objects'")
            ids = [unsigned("object ID", i, 8) for i in islice(object_ids, MAX_OBJECT_IDS + 1)]
            if not 1 <= len(ids) <= MAX_OBJECT_IDS or len(ids) != len(set(ids)):
                raise ValueError(f"object_ids must contain 1 to {MAX_OBJECT_IDS} distinct IDs")
            config.required_flags = SELECT_OBJECTS
            config.object_count = len(ids)
            config.object_ids[:len(ids)] = ids
        if uhd_source_index != "auto":
            if presentation != "uhd_objects":
                raise ValueError("uhd_source_index requires presentation='uhd_objects'")
            if uhd_source_index not in DTS_UHD_SOURCE_INDICES:
                raise ValueError("uhd_source_index must be auto, last_index or count")
            config.required_flags |= DTS_UHD_SOURCE_INDICES[uhd_source_index]
        if uhd_new_points != "strict":
            if presentation != "uhd_objects":
                raise ValueError("uhd_new_points requires presentation='uhd_objects'")
            if uhd_new_points not in DTS_UHD_NEW_POINTS:
                raise ValueError("uhd_new_points must be strict, object_defaults or point_start")
            config.required_flags |= DTS_UHD_NEW_POINTS[uhd_new_points]
        if uhd_bed_order != "strict":
            if presentation not in ("uhd_objects", "native_ace_v1"):
                raise ValueError("uhd_bed_order requires uhd_objects or native_ace_v1")
            if uhd_bed_order != "mask":
                raise ValueError("uhd_bed_order must be strict or mask")
            config.required_flags |= DTS_UHD_BED_MASK_ORDER
        if uhd_scale != "strict":
            if presentation != "uhd_objects":
                raise ValueError("uhd_scale requires presentation='uhd_objects'")
            if uhd_scale not in DTS_UHD_SCALES:
                raise ValueError("uhd_scale must be strict, table_25 or text_19")
            config.required_flags |= DTS_UHD_SCALES[uhd_scale]
        if uhd_adjustments is not None:
            if presentation != "uhd_objects":
                raise ValueError("uhd_adjustments requires presentation='uhd_objects'")
            config.uhd_adjustments = _adjustments(uhd_adjustments)
            config.required_flags |= UHD_ADJUSTMENTS
        if presentation == "hd_mode1_v1":
            if not library.can_decode_dts_mode1():
                raise CapabilityError(presentation)
        elif presentation == "hd_objects_v1":
            if not library.can_decode_dts_hd_objects():
                raise CapabilityError(presentation)
            if library.can_decode_dts_hd_expanded_sources():
                config.required_flags = DTS_HD_EXPANDED_SOURCES
        elif presentation == "native_auto_v1":
            if not library.can_decode_dts_native_auto():
                raise CapabilityError(presentation)
        elif presentation in ("native_mono_a_v1", "native_mono_b_v1"):
            if not library.can_decode_dts_native_dual_mono():
                raise CapabilityError(presentation)
        elif presentation == "native_96_24_v1":
            if not library.can_decode_dts_native_x96():
                raise CapabilityError(presentation)
        elif presentation == "native_es_v1":
            if not library.can_decode_dts_native_xch():
                raise CapabilityError(presentation)
        elif presentation == "native_hra_v1":
            if not library.can_decode_dts_native_hra():
                raise CapabilityError(presentation)
        elif presentation == "native_xll_v1":
            if not library.can_decode_dts_native_xll():
                raise CapabilityError(presentation)
        elif presentation in EXPRESS_PRESENTATIONS:
            if express_lfe_bits is not None:
                if not library.can_override_dts_express_lfe_bits():
                    raise CapabilityError("dts_express_lfe_bits")
            elif presentation == "native_express_stereo_v1":
                if not library.can_decode_dts_native_express_stereo():
                    raise CapabilityError(presentation)
            elif not library.can_decode_dts_native_express():
                raise CapabilityError(presentation)
            if express_presentation is not None and not library.can_select_dts_express_presentation():
                raise CapabilityError("dts_express_presentation_selection")
        elif presentation == "native_ace_v1":
            if ace_prediction is not None:
                if ace_prediction not in ACE_PREDICTIONS:
                    raise ValueError(f"ace_prediction must be one of {', '.join(ACE_PREDICTIONS)}")
                config.ace.prediction = ACE_PREDICTIONS.index(ace_prediction)
            if ace_spectral_profile is not None and ace_spectral_profile not in ACE_SPECTRAL_PROFILES.values():
                raise ValueError("ace_spectral_profile must be default or envelope_v1")
            if ace_spectral_profile == "envelope_v1":
                if not library.can_decode_dts_native_ace_envelope_v1():
                    raise CapabilityError("dts_native_ace_envelope_v1")
                config.required_flags |= DTS_ACE_ENVELOPE_V1
            if ace_source_order is not None:
                roles = [ACE_UNKNOWN_ROLE if role is None else unsigned("ACE source role", role, 32)
                         for role in islice(ace_source_order, ACE_MAX_CHANNELS + 1)]
                if not 1 <= len(roles) <= ACE_MAX_CHANNELS:
                    raise ValueError(f"ace_source_order must contain 1 to {ACE_MAX_CHANNELS} speaker roles")
                if ACE_UNKNOWN_ROLE in roles and not library.can_decode_dts_native_ace_partial_order():
                    raise CapabilityError("dts_native_ace_partial_order")
                config.ace.source_count = len(roles)
                config.ace.source_roles[:len(roles)] = roles
            if ace_channel_mask is not None:
                config.ace_channel_mask = unsigned("ace_channel_mask", ace_channel_mask, 32)
                if not config.ace_channel_mask:
                    raise ValueError("ace_channel_mask must be nonzero")
                if not library.can_decode_dts_native_ace_channel_mask():
                    raise CapabilityError("dts_native_ace_channel_mask")
                config.required_flags |= DTS_ACE_CHANNEL_MASK
            elif ace_spectral_profile != "envelope_v1" and not library.can_decode_dts_native_ace():
                raise CapabilityError(presentation)
            if uhd_bed_order == "mask" and not library.can_decode_dts_native_ace_rem():
                raise CapabilityError("dts_native_ace_rem")
        elif presentation == "native_exss_mix_v1":
            if exss_mix_resample:
                if not library.can_decode_dts_exss_mix_resample():
                    raise CapabilityError("dts_exss_mix_resample")
            elif exss_mix_drc_percent is None:
                if not library.can_decode_dts_native_exss_mix():
                    raise CapabilityError(presentation)
            elif not library.can_set_dts_exss_mix_drc():
                raise CapabilityError("dts_exss_mix_drc")
        elif presentation in NATIVE_PRESENTATIONS:
            if not library.can_decode_dts_native_core():
                raise CapabilityError(presentation)
        else:
            library.require("dts_uhd_objects" if presentation == "uhd_objects" else "dts_decode")
            if uhd_presentation is not None and not library.can_select_dts_uhd_presentation():
                raise CapabilityError("dts_uhd_presentation_selection")
            if uhd_source_index != "auto" and not library.can_select_dts_uhd_source_index(uhd_source_index):
                raise CapabilityError("dts_uhd_source_index")
            if uhd_new_points != "strict" and not library.can_select_dts_uhd_new_points(uhd_new_points):
                raise CapabilityError("dts_uhd_new_points")
            if uhd_bed_order == "mask" and not library.can_select_dts_uhd_bed_mask_order():
                raise CapabilityError("dts_uhd_bed_mask_order")
            if uhd_scale != "strict" and not library.can_select_dts_uhd_presentation_scale(uhd_scale):
                raise CapabilityError("dts_uhd_presentation_scale")
            if uhd_adjustments is not None and not library.can_adjust_dts_uhd_objects():
                raise CapabilityError("dts_uhd_adjustments")
        if (exss_presentation is not None and presentation != "native_exss_mix_v1"
                and not library.can_select_dts_exss_presentation()):
            raise CapabilityError("dts_exss_presentation_selection")
        config.input_mode = BYTE_STREAM if input_mode == "byte_stream" else ACCESS_UNIT
        config.presentation = PRESENTATIONS[presentation]
        config.epoch, config.start_sample, config.source_byte_offset = _timeline(epoch, start_sample, source_byte_offset)
        status = library.call("dts_create", C.byref(config), C.byref(self._handle))
        if status != OK:
            raise Error("dts_create", status)
        self.epoch = config.epoch
        self._pending = None
        self._iterator = None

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
        """Destroy the reader. Delivered frames retain their own references."""
        if self._handle:
            handle, self._handle = self._handle, P()
            self._pending = self._iterator = None
            self.library.call("dts_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("DTS reader is closed")
        return self._handle

    def diagnostic(self) -> dict:
        return _decoder_diagnostic(self.library, "dts_diagnostic", self._live())

    def clone(self, epoch: int) -> DtsReader:
        """Copy a live reader. For auto, compatibility_bed, hd_mode1_v1 and
        hd_objects_v1, check library.can_clone("dts_decode") before cloning.
        The copy includes preroll history, partial AUs and the rest of decode()'s current chunk.
        Each reader needs its own subsequent chunks. A manual push() leaves its suffix
        with the caller. The epoch changes; byte, AU and sample positions are preserved.
        """
        copy = DtsReader.__new__(DtsReader)
        copy.library, copy._handle = self.library, P()
        copy.epoch = unsigned("epoch", epoch, 64)
        status = self.library.call("dts_clone", self._live(), copy.epoch, C.byref(copy._handle))
        if status != OK:
            raise Error("dts_clone", status)
        # The buffer is an owned, read-only copy. Advancing replaces the (buffer, offset) pair.
        copy._pending, copy._iterator = self._pending, None
        return copy

    def _fail(self, operation, status):
        try:
            diagnostic = self.diagnostic()
            # The reader keeps the stream error across later invalid calls.
            if diagnostic["status"] != status:
                diagnostic = None
        except Error:
            diagnostic = None
        raise Error(operation, status, diagnostic)

    def preroll(self, access_unit: bytes | bytearray | memoryview) -> None:
        """Decode one complete AU into history without advancing the output timeline (ABI 1.12).

        In either input mode, supply earlier AUs in order before the first push or finish
        after creation or reset. The configured sample and byte offset refer to the first regular AU.
        For compatible Core and dual mono, prime through the final fragment.
        XLL Core, HRA and mixed presentations (ABI 1.47), and native HD objects
        and fixed heights (ABI 1.48), can start within a group.
        UHD objects (ABI 1.39) start at a sync AU. Supply physical packets in transmission
        order for PBR. Renderer smoothing, DRC and binaural history are separate.
        """
        buffer = _buffer(access_unit)
        status = self.library.call("dts_preroll", self._live(), buffer, len(buffer))
        if status != OK:
            self._fail("dts_preroll", status)

    def _push_at(self, buffer, offset):
        consumed, out = U32(), P()
        size = len(buffer) - offset
        status = self.library.call("dts_push", self._live(), C.byref(buffer, offset) if size else None,
                                   size, C.byref(consumed), C.byref(out))
        if status not in (OK, NEED_INPUT):
            self._fail("dts_push", status)
        return consumed.value, DtsFrame(self.library, out) if status == OK else None

    def _pending_frame(self):
        if self._pending is None:
            return None
        buffer, offset = self._pending
        used, frame = self._push_at(buffer, offset)
        offset += used
        self._pending = (buffer, offset) if offset < len(buffer) else None
        return frame

    def push(self, data: bytes | bytearray | memoryview) -> tuple[int, DtsFrame | None]:
        """Return (bytes consumed, frame or None). Resubmit the unconsumed suffix."""
        frame = self._pending_frame()
        if frame is not None:
            return 0, frame
        return self._push_at(_buffer(data), 0)

    def finish(self) -> DtsFrame | int:
        """Deliver one remaining frame per call, then return ooa.END."""
        frame = self._pending_frame()
        if frame is not None:
            return frame
        out = P()
        status = self.library.call("dts_finish", self._live(), C.byref(out))
        if status == END:
            return END
        if status != OK:
            self._fail("dts_finish", status)
        return DtsFrame(self.library, out)

    def reset(self, *, epoch: int | None = None, start_sample: int = 0, source_byte_offset: int = 0) -> None:
        """Clear decoding history and start a new timeline with the same presentation and input mode."""
        if epoch is None:
            epoch = (self.epoch + 1) % (1 << 64)
        timeline = _timeline(epoch, start_sample, source_byte_offset)
        status = self.library.call("dts_reset", self._live(), *timeline)
        if status != OK:
            self._fail("dts_reset", status)
        self.epoch = epoch
        self._pending = self._iterator = None

    def decode(self, chunks: Iterable[bytes]) -> Iterator[DtsFrame]:
        """Feed each chunk, retry any unconsumed bytes and drain at EOF. Release each yielded frame."""
        self._live()
        if self._iterator is not None:
            raise RuntimeError("a decode iterator is already active on this DTS reader")
        token = self._iterator = object()
        try:
            inputs = iter(chunks)
            while self._iterator is token:
                if self._pending is None:
                    try:
                        chunk = next(inputs)
                    except StopIteration:
                        break
                    self._pending = _buffer(chunk), 0
                frame = self._pending_frame()
                if frame is not None:
                    yield frame
            while self._iterator is token:
                frame = self.finish()
                if frame is END:
                    return
                yield frame
        finally:
            if self._iterator is token:
                self._iterator = None
