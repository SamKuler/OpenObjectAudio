# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC frequency-domain speaker channels, objects and HOA on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass
from functools import partial
from numbers import Real
from typing import Iterable, Iterator

from . import (F64, FEATURES, MPEGH_FD_ACTIVE_DOWNMIX, MPEGH_FD_BED, MPEGH_FD_BED_22_2, MPEGH_FD_BED_GROUPS,
               MPEGH_FD_DOWNMIX_EQ, MPEGH_FD_GROUP_SPREAD, MPEGH_FD_MAE, MPEGH_FD_METADATA_AT_END,
               MPEGH_FD_OBJECTS, NEED_INPUT, OK, OUT_HEADER, ROLES, U32, U64, CapabilityError, Speaker, sized, unsigned)
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, buffer_for, config_for, copy_pcm
from .scene import Element, Endpoint, ExtentStruct, HOA_NORMALIZATIONS, HoaComponent, SceneFrame, Update, _has_field

_MPEGH_FD_SPREAD = 8
_MPEGH_FD_HOA = 32
_MPEGH_FD_MAE_POSITION = 64
_MPEGH_FD_MAE_DOWNMIX = 128
_MPEGH_FD_HOA_HIGHER = 256
_MPEGH_FD_HOA_DIRECTIONS = 512
_MPEGH_FD_HOA_VECTORS = 1024
_MPEGH_FD_BED_DOWNMIX = 2048
_NONE = 0xffffffff
_SET_ON, _SET_MEMBER, _SET_GAIN, _SET_POSITION = 1, 2, 4, 8
_FLOAT32_MAX = float.fromhex("0x1.fffffep+127")
_OBJECT_ID_BASE = 0x100  # Bed group zero uses CICP speaker indices plus one.
_LABELS = {"front_left": "L", "front_right": "R", "centre": "C",
           "surround_left": "Ls", "surround_right": "Rs", "side_left": "Lss", "side_right": "Rss",
           "rear_left": "Lb", "rear_right": "Rb", "back_centre": "BC", "wide_left": "Lw", "wide_right": "Rw",
           "top_front_left": "Tfl", "top_front_right": "Tfr", "top_front_centre": "Tfc",
           "top_side_left": "Tsl", "top_side_right": "Tsr", "top_centre": "TC",
           "top_rear_left": "Tbl", "top_rear_right": "Tbr", "top_rear_centre": "Tbc",
           "bottom_front_centre": "Bfc", "bottom_front_left": "Bfl", "bottom_front_right": "Bfr"}
# CICP indices identify the two low-frequency roles even when LFE3 comes first.
_LFE_LABELS = {(3, "lfe"): "LFE", (26, "lfe"): "LFE2", (36, "lfe2"): "LFE3"}
_ROLES = {label: ROLES.index(name) for name, label in _LABELS.items()}
_ROLES.update({label: ROLES.index(name) for (_, name), label in _LFE_LABELS.items()})

# ISO/IEC 23008-3 Table 183. The role alone cannot distinguish U±110
# from U±135 or M±135 from M±150 when adapting to another layout.
_ANGLES = {
    0: (30, 0), 1: (-30, 0), 2: (0, 0), 4: (110, 0), 5: (-110, 0),
    8: (135, 0), 9: (-135, 0), 10: (180, 0), 13: (90, 0), 14: (-90, 0),
    15: (60, 0), 16: (-60, 0), 17: (30, 35), 18: (-30, 35), 19: (0, 35),
    20: (135, 35), 21: (-135, 35), 22: (180, 35), 23: (90, 35), 24: (-90, 35),
    25: (0, 90), 26: (45, -15), 27: (45, -15), 28: (-45, -15), 29: (0, -15),
    30: (110, 35), 31: (-110, 35), 32: (45, 35), 33: (-45, 35), 36: (-45, -15),
    41: (150, 0), 42: (-150, 0),
}


class Config(C.Structure):
    _fields_ = CONFIG_FIELDS + [("raw_config", C.POINTER(C.c_ubyte)), ("raw_config_bytes", U32),
                               ("reserved_after_config", U32), ("downmix_id", U32),
                               ("reserved_after_downmix_id", U32), ("downmix_layout", U32)]


class Offset(C.Structure):
    _fields_ = [("azimuth", C.c_float), ("elevation", C.c_float), ("distance_factor", C.c_float)]


class PositionInfo(C.Structure):
    _fields_ = [("allow_position", U32), ("current", Offset), ("minimum", Offset), ("maximum", Offset)]


class Control(C.Structure):
    _fields_ = [("id", U32), ("switch_group", U32), ("fields", U32), ("on", U32),
                ("member", U32), ("gain_db", C.c_float)]


class Selection(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("preset_id", U32),
                ("control_count", U32), ("controls", C.POINTER(Control)), ("positions", C.POINTER(Offset))]


class Group(C.Structure):
    _fields_ = [("id", U32), ("switch_id", U32), ("signal_mask", U32), ("on", U32), ("selected", U32),
                ("allow_on_off", U32), ("allow_member", U32), ("allow_gain", U32), ("gain_db", C.c_float),
                ("min_gain_db", C.c_float), ("max_gain_db", C.c_float)]


class Interaction(C.Structure):
    _fields_ = OUT_HEADER + [("scene_id", U32), ("preset_id", U32), ("group_count", U32), ("preset_count", U32),
                            ("groups", C.POINTER(Group)), ("preset_ids", C.POINTER(U32)),
                            ("downmix_id", U32), ("positions", C.POINTER(PositionInfo))]


class ObjectPoint(C.Structure):
    _fields_ = [("azimuth", F64), ("elevation", F64), ("radius", F64), ("gain", F64)]


class ObjectUpdate(C.Structure):
    _fields_ = [("signal_index", U32), ("begin_sample", U32), ("end_sample", U32),
                ("first", ObjectPoint), ("last", ObjectPoint)]


class ObjectSpread(C.Structure):
    _fields_ = [("first", ExtentStruct), ("last", ExtentStruct)]


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("label", U64), ("independent", U32), ("preroll_count", U32), ("trim_start", U32), ("trim_end", U32),
        ("cicp_layout", U32), ("cicp_speakers", C.POINTER(U32)), ("speaker_roles", C.POINTER(U32)),
        ("object_count", U32), ("object_update_count", U32), ("object_updates", C.POINTER(ObjectUpdate)),
        ("uniform_spread", U32), ("reserved_after_spread", U32), ("object_spreads", C.POINTER(ObjectSpread)),
        ("hoa_order", U32), ("hoa_normalization", U32), ("uniform_spread_mask", U32),
        ("bed_group_start_mask", U32)]


@dataclass(frozen=True)
class MpeghControl:
    """Override one group or switch by ID. Only switches accept a member group ID.

    Gain is absolute in dB. Position replaces the preset offset with (azimuth
    degrees, elevation degrees, distance factor). Omitted fields retain the
    preset or group default.
    """

    id: int
    switch_group: bool = False
    on: bool | None = None
    member: int | None = None
    gain_db: float | None = None
    position: tuple[float, float, float] | None = None


@dataclass(frozen=True)
class MpeghGroup:
    """State and permissions for a group of zero-based source signals.

    With downmix_layout, signal_indices address the inputs to the matrix.
    With HOA, the index after the beds and objects covers the entire field.
    A switch keeps its selected member while muted. Gain limits apply to user
    controls when allow_gain is true. The lower limit may be negative infinity.
    With positions enabled, position and its limits use the same units as
    MpeghControl.position. Otherwise all three tuples are None.
    """

    id: int
    switch_id: int | None
    signal_indices: tuple[int, ...]
    on: bool
    selected: bool
    allow_on_off: bool
    allow_member: bool
    allow_gain: bool
    gain_db: float
    min_gain_db: float
    max_gain_db: float
    allow_position: bool = False
    position: tuple[float, float, float] | None = None
    min_position: tuple[float, float, float] | None = None
    max_position: tuple[float, float, float] | None = None


@dataclass(frozen=True)
class MpeghInteraction:
    """Snapshot of the current MAE scene, effective groups and available preset IDs."""

    scene_id: int | None
    preset_id: int | None
    groups: tuple[MpeghGroup, ...]
    preset_ids: tuple[int, ...]
    downmix_id: int | None = None


@dataclass(frozen=True)
class MpeghObjectPoint:
    """OAM endpoint. Angles are in degrees, positive left and up. Radius and gain are linear."""

    azimuth: float
    elevation: float
    radius: float
    gain: float

    # OAM half-angles in degrees and linear depth. Uniform OAM carries only width.
    spread: tuple[float, float, float] = (0., 0., 0.)

    def _endpoint(self, uniform: bool | None) -> Endpoint:
        width, height, depth = self.spread
        # ADM extent uses full angular widths. Keep the point projection at unit radius.
        extent = (2*width, 2*(width if uniform else height), depth)
        return Endpoint((self.azimuth, self.elevation, 1.), self.gain, extent)


@dataclass(frozen=True)
class MpeghObjectUpdate:
    """One object's ramp over [begin_sample, end_sample) in the untrimmed 1,024-sample AU.

    signal_index is the zero-based interleaved PCM index, including any preceding bed.
    For retained sample j, interpolate the two speaker gain vectors at
    (trim_start + j - begin_sample + 1) / (end_sample - begin_sample).
    """

    signal_index: int
    begin_sample: int
    end_sample: int
    first: MpeghObjectPoint
    last: MpeghObjectPoint


@dataclass(frozen=True)
class MpeghBlock:
    """One outer AU with trimmed PCM and effective object updates, even after a full trim.

    cicp_speakers and speakers identify the leading bed channels by CICP index and name.
    In 22.2, LFE2 (26) and LFE3 (36) map to the scene roles lfe and lfe2.
    cicp_layout describes the output, including any selected bed downmix.
    It is zero for an explicit list, flexible bed, multiple channel groups or object-only AU.
    With separate_beds, bed_group_starts gives the first channel offset of each bed
    in PCM order. It is empty without grouping or when there are no beds. Object
    signals follow the bed in the interleaved PCM. In MAE mode, PCM already
    includes group gains and mutes. In spread mode, object_uniform_spreads
    holds one flag per object in PCM order, excluding the bed. uniform_spread
    is the common flag or None for mixed or absent spread.
    An HOA field occupies the final (hoa_order + 1)**2 channels in ACN order,
    starting with W, Y, Z, X. Any beds and dry objects precede the field.
    """

    epoch: int
    access_unit: int
    source_byte_offset: int
    start_sample: int
    sample_rate: int
    frames: int
    channels: int
    pcm: array
    source_bytes: int
    label: int
    independent: bool
    preroll_count: int
    trim_start: int
    trim_end: int
    cicp_layout: int = 2
    cicp_speakers: tuple[int, ...] = (0, 1)
    speakers: tuple[str, ...] = ("L", "R")
    object_count: int = 0
    object_updates: tuple[MpeghObjectUpdate, ...] = ()
    uniform_spread: bool | None = None
    hoa_order: int = 0
    hoa_normalization: str | None = None
    object_uniform_spreads: tuple[bool, ...] = ()
    bed_group_starts: tuple[int, ...] = ()

    def __post_init__(self):
        modes = self.object_uniform_spreads
        if modes:
            if len(modes) != self.object_count:
                raise ValueError("object_uniform_spreads requires one flag per object")
            common = modes[0] if modes.count(modes[0]) == self.object_count else None
            object.__setattr__(self, "uniform_spread", common)
        elif self.uniform_spread is not None:
            # Legacy callers supplied one flag for the whole block.
            object.__setattr__(self, "object_uniform_spreads", (self.uniform_spread,) * self.object_count)

    @property
    def bed_channels(self) -> int:
        return self.channels - self.object_count - _hoa_channels(self.hoa_order)

    def _bed(self, number: int, start: int, stop: int) -> Element:
        channels = []
        speakers = self.speakers[start:stop]
        indices = self.cicp_speakers[start:stop]
        # Preserve the original first-bed and object IDs. Later groups use
        # the high bits to distinguish speakers at matching positions.
        ids = tuple((number << 16) + index + 1 for index in indices)
        for index, label in zip(indices, speakers):
            role = _ROLES[label]
            position = None if index == 3 else (*_ANGLES[index], 1.)
            channels.append(Speaker(role, ROLES[role], 0, position))
        # A single 7.1 layout may split the ±110° pair and rear pair
        # across groups. With multiple candidate pairs use only this
        # group's labels to resolve the reference.
        sides = False
        if "Ls" in speakers or "Rs" in speakers:
            surround = {"Ls", "Rs", "Lb", "Rb"}
            labels = speakers if any(self.speakers.count(s) > 1 for s in surround) else self.speakers
            sides = surround.issubset(labels) and {"Lss", "Rss"}.isdisjoint(labels)
        return Element(number + 1, "direct_speakers", ids, tuple(channels), surround_side_pair=sides)

    def _motions(self, ids: tuple[int, ...]) -> tuple[Update, ...]:
        # OAM reaches the target on the final sample of each interval. Anchor
        # both ends one sample earlier to retain that phase through a trim.
        origin = self.start_sample - self.trim_start - 1
        modes, bed = self.object_uniform_spreads, self.bed_channels
        initial, updates = {}, []
        for u in self.object_updates:
            begin, end = origin + u.begin_sample, origin + u.end_sample
            if begin >= self.start_sample + self.frames:
                break
            element = ids[u.signal_index]
            uniform = modes[u.signal_index - bed] if modes else None
            at_start = begin <= self.start_sample
            motion = Update(element, "adm_polar", "initial" if at_start else "update", begin, end,
                            u.first._endpoint(uniform), u.last._endpoint(uniform), begin, end)
            if at_start:
                initial[element] = motion
            else:
                updates.append(motion)
        return (*initial.values(), *updates)

    def scene(self) -> SceneFrame | None:
        """Copy the retained bed, objects or sound field to an OOA scene. Fully trimmed AUs have no scene.

        OOA interpolates speaker gains between unit-distance polar endpoints. The effective
        radius remains available in object_updates. OAM gain stays in the updates.
        """
        if not self.frames:
            return None
        planes = tuple(self.pcm[i::self.channels] for i in range(self.channels))
        elements = []
        if self.bed_channels:
            starts = self.bed_group_starts or (0,)
            stops = (*starts[1:], self.bed_channels)
            elements = [self._bed(i, start, stop) for i, (start, stop) in enumerate(zip(starts, stops))]
        # Reserve the next speaker group for ACNs. Object IDs are independent
        # of both the bed count and the field's transport width.
        base = len(elements) << 16
        for index in range(self.object_count):
            signal = _OBJECT_ID_BASE + index
            elements.append(Element(signal, "object", (signal,), ()))
        if self.hoa_order:
            components = tuple(HoaComponent(n, m) for n in range(self.hoa_order + 1) for m in range(-n, n+1))
            field_ids = tuple(base + c.acn + 1 for c in components)
            elements.append(Element(len(elements) + 1, "hoa", field_ids, (),
                                    hoa_components=components, hoa_normalization=self.hoa_normalization))
        ids = tuple(signal for element in elements for signal in element.signal_ids)
        return SceneFrame(self.epoch, self.sample_rate, self.start_sample, self.frames,
                          (0, self.frames), ids, planes, tuple(elements), self._motions(ids))


def _hoa_channels(order: int) -> int:
    return (order + 1)**2 if order else 0


def _boolean(name: str, value: bool) -> bool:
    if not isinstance(value, bool):
        raise TypeError(f"{name} must be a boolean")
    return value


def _float32(name: str, value: float) -> float:
    if isinstance(value, bool) or not isinstance(value, Real):
        raise TypeError(f"{name} must be a real number")
    if not -_FLOAT32_MAX <= value <= _FLOAT32_MAX:
        raise ValueError(f"{name} must be a finite float32")
    return float(value)


def _control(value: MpeghControl) -> tuple[Control, Offset | None]:
    if not isinstance(value, MpeghControl):
        raise TypeError("controls requires ooa.mpegh.MpeghControl entries")
    row = Control(unsigned("id", value.id, 32), _boolean("switch_group", value.switch_group))
    if value.on is not None:
        row.fields |= _SET_ON
        row.on = _boolean("on", value.on)
    if value.member is not None:
        row.fields |= _SET_MEMBER
        row.member = unsigned("member", value.member, 32)
    if value.gain_db is not None:
        row.fields |= _SET_GAIN
        row.gain_db = _float32("gain_db", value.gain_db)
    if value.position is None:
        return row, None
    if not isinstance(value.position, tuple):
        raise TypeError("position must be a tuple")
    if len(value.position) != 3:
        raise ValueError("position requires azimuth, elevation and distance factor")
    row.fields |= _SET_POSITION
    return row, Offset(*(_float32(f"position[{i}]", v) for i, v in enumerate(value.position)))


def _optional_id(value: int) -> int | None:
    return None if value == _NONE else value


def _offset(p: Offset) -> tuple[float, float, float]:
    return p.azimuth, p.elevation, p.distance_factor


def _group(g: Group, p: PositionInfo | None) -> MpeghGroup:
    indices = tuple(i for i in range(g.signal_mask.bit_length()) if g.signal_mask & (1 << i))
    fields = (g.id, _optional_id(g.switch_id), indices, bool(g.on), bool(g.selected),
              bool(g.allow_on_off), bool(g.allow_member), bool(g.allow_gain),
              g.gain_db, g.min_gain_db, g.max_gain_db)
    if p is None:
        return MpeghGroup(*fields)
    return MpeghGroup(*fields, bool(p.allow_position), _offset(p.current), _offset(p.minimum), _offset(p.maximum))


def _point(p: ObjectPoint, extent: ExtentStruct | None) -> MpeghObjectPoint:
    spread = (extent.width, extent.height, extent.depth) if extent is not None else (0., 0., 0.)
    return MpeghObjectPoint(p.azimuth, p.elevation, p.radius, p.gain, spread)


def _copy(block: Block, *, separate_beds: bool = False) -> MpeghBlock:
    fields = (block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
              block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
              block.label, bool(block.independent), block.preroll_count, block.trim_start, block.trim_end)
    if not _has_field(block, "speaker_roles"):
        return MpeghBlock(*fields)  # ABI 1.63–1.69 deliver only CICP 2.
    order = block.hoa_order if _has_field(block, "hoa_normalization") else 0
    objects, updates, modes = 0, (), ()
    if _has_field(block, "object_updates") and block.object_count:
        objects = block.object_count
        spreads = block.object_spreads if _has_field(block, "object_spreads") else None
        if spreads:
            # ABI 1.74 supplies a common flag. ABI 1.118 adds bits in
            # object order, independent of the number of subframe updates.
            mask = block.uniform_spread_mask if _has_field(block, "uniform_spread_mask") else 0
            modes = tuple(bool(block.uniform_spread or (mask & (1 << i))) for i in range(objects))
        updates = tuple(MpeghObjectUpdate(u.signal_index, u.begin_sample, u.end_sample,
                                          _point(u.first, spreads[i].first if spreads else None),
                                          _point(u.last, spreads[i].last if spreads else None))
                        for i, u in enumerate(block.object_updates[:block.object_update_count]))
    bed = range(block.channels - objects - _hoa_channels(order))
    indices = tuple(block.cicp_speakers[i] for i in bed)
    roles = (ROLES[block.speaker_roles[i]] for i in bed)
    speakers = tuple(_LABELS[role] if role in _LABELS else _LFE_LABELS[index, role]
                     for index, role in zip(indices, roles))
    starts = tuple(i for i in bed if block.bed_group_start_mask & (1 << i)) if separate_beds else ()
    return MpeghBlock(*fields, block.cicp_layout, indices, speakers, objects, updates,
                      hoa_order=order, hoa_normalization=HOA_NORMALIZATIONS[block.hoa_normalization] if order else None,
                      object_uniform_spreads=modes, bed_group_starts=starts)


class MpeghReader(_PcmReader[MpeghBlock]):
    """Supply MHAS chunks, or pass the raw MPEG-H config and one bare mha1 AU per push.

    Start each epoch with an independent AU. Libraries with mpegh_fd_dependent
    retain decoding history across AUs, including those fully trimmed in MHAS.
    Window switching (mpegh_fd_short), KBD windows (mpegh_fd_kbd), temporal
    noise shaping (mpegh_fd_tns), separate channel windows (mpegh_fd_separate)
    and stereo prediction (mpegh_fd_prediction) follow the bitstream.
    Each channel delivers 1,024 samples per AU before trimming.
    The default accepts one stereo pair. Use bed=True
    for a coded speaker bed or objects=True for low-delay point objects with
    an optional preceding speaker bed. Add spread=True to decode OAM spread
    and project it onto the polar extents of the output scene. ABI 1.118
    can use a different spread mode for each group. Use hoa=True for
    an ACN/N3D sound field. Combine with bed=True for one or more
    preceding speaker groups (ABI 1.131), or with objects=True for dry
    objects and optional preceding beds (ABI 1.132). Read hoa_order on each block (1 in
    ABI 1.76, 1 to 3 in ABI 1.82). With mpegh_fd_hoa_directions (ABI 1.83),
    the reader also synthesizes directional signals into the same interleaved
    components. With mpegh_fd_hoa_vectors (ABI 1.87) it accepts NbitsQ=5
    vectors and configurations without fixed ambient channels.
    The optional mpegh_fd_hoa_huffman capability (ABI 1.89) adds NbitsQ=6..15.
    With mpegh_fd_hoa_codebook (ABI 1.90) it accepts supported NbitsQ=4
    dictionaries. Dictionary 0 also needs mpegh_fd_hoa_directions.
    With mpegh_fd_hoa_spatial_prediction (ABI 1.91), direction slots also
    support full-band spatial prediction.
    Libraries reporting mpegh_fd_fdp (ABI 1.105) carry the local FDP tables
    and decode flagged dependent long windows in every mode. For
    feature_support("mpegh_fd_fdp"), False means this AU is unsupported.
    None means the loaded library predates the query and may carry the tables.
    With mae=True, a complete scene must precede the first AU.
    With hoa=True (ABI 1.133), MAE controls all ACN components together.
    The initial selection uses the lowest preset ID, or the group defaults
    if the scene has no presets. Reset keeps the selection in raw access unit
    mode and clears the scene in MHAS mode. Add positions=True for MAE offsets
    on objects. A downmix_id selects matching preset conditions or falls back
    to the base conditions. Without downmix_layout the source slots stay intact.
    With bed=True alone, the 22.2 extension (ABI 1.111) delivers all 24
    channels of a CICP 13 bed. With can_decode_mpegh_bed_22_2_indexed()
    (ABI 1.113), an explicit list of those indices keeps its declared order,
    including mirrored pairs. Its cicp_layout is zero.
    With bed=True, downmix_layout selects a coded
    matrix by target CICP layout (1..63, ABI 1.108). The target must have
    fewer channels than the source. Reset retains the target.
    With mae=True (ABI 1.130), group gains are applied before the matrix.
    The selected matrix ID determines the preset conditions. An explicit
    downmix_id must match a matrix for the requested layout.
    Frequency-dependent input EQ (downmix_eq=True, ABI 1.120) and
    active processing (active_downmix=True, ABI 1.124) each require
    explicit selection when signalled. They share one AU of lookahead.
    Call finish() until END to collect the last AU,
    or use decode() for automatic draining. Reset drops the pending AU.
    For sources authored with completion-AU timing, metadata_at_end=True
    applies dependent OAM or HOA fragments on their last AU. Variable HOA
    slots require can_decode_mpegh_variable_hoa_at_end() (ABI 1.128).
    A partial update at finish is reported as truncated (ABI 1.123).
    """

    def __init__(self, library, *, input_mode: str = "byte_stream", epoch: int = 0,
                 raw_config: bytes | bytearray | memoryview | None = None,
                 bed: bool = False, objects: bool = False, spread: bool = False, hoa: bool = False,
                 mae: bool = False, positions: bool = False, downmix_id: int | None = None,
                 downmix_layout: int | None = None, downmix_eq: bool = False,
                 active_downmix: bool = False, metadata_at_end: bool = False, separate_beds: bool = False):
        config = config_for(Config, input_mode, epoch)
        for name, value in (("bed", bed), ("objects", objects), ("spread", spread), ("hoa", hoa),
                            ("separate_beds", separate_beds),
                            ("mae", mae), ("positions", positions), ("downmix_eq", downmix_eq),
                            ("active_downmix", active_downmix), ("metadata_at_end", metadata_at_end)):
            _boolean(name, value)
        if objects and bed:
            raise ValueError("objects requires bed=False")
        if hoa and downmix_layout is not None:
            raise ValueError("hoa requires downmix_layout=None")
        if separate_beds and (not (bed or objects) or downmix_layout is not None):
            raise ValueError("separate_beds requires bed=True or objects=True without downmix_layout")
        if metadata_at_end and not (objects or hoa):
            raise ValueError("metadata_at_end requires objects=True or hoa=True")
        if spread and not objects:
            raise ValueError("spread requires objects=True")
        if mae and not (bed or objects or hoa):
            raise ValueError("mae requires bed=True, objects=True or hoa=True")
        if positions and not (mae and objects):
            raise ValueError("positions requires mae=True and objects=True")
        if downmix_id is not None:
            config.downmix_id = unsigned("downmix_id", downmix_id, 7)
            if not mae:
                raise ValueError("downmix_id requires mae=True")
        if downmix_eq and downmix_layout is None:
            raise ValueError("downmix_eq requires downmix_layout")
        if active_downmix and downmix_layout is None:
            raise ValueError("active_downmix requires downmix_layout")
        feature = "mpegh_fd"
        if downmix_layout is not None:
            if not bed:
                raise ValueError("downmix_layout requires bed=True")
            config.downmix_layout = unsigned("downmix_layout", downmix_layout, 6)
            if not config.downmix_layout:
                raise ValueError("downmix_layout must be positive")
            config.required_flags = MPEGH_FD_BED | _MPEGH_FD_BED_DOWNMIX
            feature = "mpegh_fd_bed_downmix"
            if mae and not library.can_decode_mpegh_mae_downmix_matrix():
                raise CapabilityError("mpegh_fd_mae_downmix_matrix", recognized=library.abi >= (1, 130))
            if downmix_eq:
                if not library.can_decode_mpegh_downmix_eq():
                    raise CapabilityError("mpegh_fd_downmix_eq", recognized=library.abi >= (1, 120))
                config.required_flags |= MPEGH_FD_DOWNMIX_EQ
            if active_downmix:
                if not library.can_decode_mpegh_active_downmix():
                    raise CapabilityError("mpegh_fd_active_downmix", recognized=library.abi >= (1, 124))
                config.required_flags |= MPEGH_FD_ACTIVE_DOWNMIX
        elif hoa:
            config.required_flags, feature = _MPEGH_FD_HOA, "mpegh_fd_hoa"
            if mae and not library.can_decode_mpegh_mae_hoa():
                raise CapabilityError("mpegh_fd_mae_hoa", recognized=library.abi >= (1, 133))
            if bed:
                if not library.can_decode_mpegh_bed_hoa():
                    raise CapabilityError("mpegh_fd_bed_hoa", recognized=library.abi >= (1, 131))
                config.required_flags |= MPEGH_FD_BED
            if objects and not library.can_decode_mpegh_object_hoa():
                raise CapabilityError("mpegh_fd_object_hoa", recognized=library.abi >= (1, 132))
            if library._capability(FEATURES.index("mpegh_fd_hoa_higher")).supported:
                config.required_flags |= _MPEGH_FD_HOA_HIGHER
                if library._capability(FEATURES.index("mpegh_fd_hoa_directions")).supported:
                    config.required_flags |= _MPEGH_FD_HOA_DIRECTIONS
                if library._capability(FEATURES.index("mpegh_fd_hoa_vectors")).supported:
                    config.required_flags |= _MPEGH_FD_HOA_VECTORS
        elif bed:
            config.required_flags, feature = MPEGH_FD_BED, "mpegh_fd_bed"
            if not mae and library.can_decode_mpegh_bed_22_2():
                config.required_flags |= MPEGH_FD_BED_22_2
        if objects:
            config.required_flags |= MPEGH_FD_OBJECTS
            feature = "mpegh_fd_objects"
            if spread:
                config.required_flags |= _MPEGH_FD_SPREAD
                feature = "mpegh_fd_spread"
                if library.can_decode_mpegh_group_spread():
                    config.required_flags |= MPEGH_FD_GROUP_SPREAD
        if separate_beds:
            supported = library.can_decode_mpegh_bed_groups() if bed else library.can_decode_mpegh_object_bed_groups()
            if not supported:
                name = "mpegh_fd_bed_groups" if bed else "mpegh_fd_object_bed_groups"
                raise CapabilityError(name, recognized=library.abi >= (1, 129))
            config.required_flags |= MPEGH_FD_BED_GROUPS
        if metadata_at_end:
            if hoa and not library.can_decode_mpegh_hoa_at_end():
                raise CapabilityError("mpegh_fd_hoa_at_end", recognized=library.abi >= (1, 123))
            if objects and not library.can_decode_mpegh_oam_at_end():
                raise CapabilityError("mpegh_fd_oam_at_end", recognized=library.abi >= (1, 123))
            config.required_flags |= MPEGH_FD_METADATA_AT_END
        if mae:
            config.required_flags |= MPEGH_FD_MAE
            feature = "mpegh_fd_mae"
        if positions:
            library.require("mpegh_fd_mae_position")
            config.required_flags |= _MPEGH_FD_MAE_POSITION
        if downmix_id is not None:
            library.require("mpegh_fd_mae_downmix")
            config.required_flags |= _MPEGH_FD_MAE_DOWNMIX
        if raw_config is not None:
            data = buffer_for(raw_config)
            config.raw_config, config.raw_config_bytes = data, len(data)
        library.require(feature)
        super().__init__(library, "mpegh", C.byref(config), config.epoch, Block,
                         partial(_copy, separate_beds=separate_beds))

    def decode(self, chunks: Iterable[bytes], *, preroll: int = 0) -> Iterator[MpeghBlock]:
        """Decode through EOF. Keep output AU numbers >= preroll on the original sample clock."""
        preroll = unsigned("preroll", preroll, 64)
        for block in super().decode(chunks):
            if block.access_unit >= preroll:
                yield block

    def interaction(self) -> MpeghInteraction | None:
        """Copy the MAE scene and selection, or return None while awaiting scene input."""
        info = sized(Interaction)
        status = self.library.call("mpegh_interaction", self._live(), C.byref(info))
        if status == NEED_INPUT:
            return None
        if status != OK:
            self._fail("mpegh_interaction", status)
        positions = downmix_id = None
        if info.written_size >= Interaction.downmix_id.offset + Interaction.downmix_id.size:
            downmix_id = _optional_id(info.downmix_id)
        if info.written_size >= Interaction.positions.offset + Interaction.positions.size:
            positions = info.positions
        groups = tuple(_group(g, positions[i] if positions else None)
                       for i, g in enumerate(info.groups[:info.group_count]))
        return MpeghInteraction(_optional_id(info.scene_id), _optional_id(info.preset_id),
                                groups, tuple(info.preset_ids[:info.preset_count]), downmix_id)

    def select(self, *, preset_id: int | None = None, controls: Iterable[MpeghControl] = ()) -> None:
        """Atomically replace the selection for the next AU. Apply controls to the
        preset or, with None, to the signalled group defaults. Supply at most
        one control per target.
        """
        selection = sized(Selection)
        selection.preset_id = _NONE if preset_id is None else unsigned("preset_id", preset_id, 32)
        if preset_id == _NONE:
            raise ValueError("preset_id 0xffffffff is reserved for None")
        rows = tuple(_control(item) for item in controls)
        if rows:
            selection.control_count = unsigned("control_count", len(rows), 32)
            entries, offsets = zip(*rows)
            selection.controls = (Control * len(rows))(*entries)
            if any(offset is not None for offset in offsets):
                if self.library.abi < (1, 78):
                    raise CapabilityError("mpegh_fd_mae_position")
                selection.positions = (Offset * len(rows))(*(p or Offset() for p in offsets))
        status = self.library.call("mpegh_select", self._live(), C.byref(selection))
        if status != OK:
            self._fail("mpegh_select", status)
