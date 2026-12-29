# SPDX-License-Identifier: Apache-2.0
"""AC-4 ASF channels, direct objects and A-JOC on a serial worker."""
from __future__ import annotations

from array import array
import ctypes as C
from dataclasses import dataclass
from functools import partial
from typing import TYPE_CHECKING, Callable, Iterable, Iterator, Mapping

from . import (AC4_BIND_ZONES, AC4_DIRECT_DUAL_LFE, AC4_OAMD_LAYOUT_TRIM, AC4_OAMD_SCREEN_TRIM, AC4_WIDE_OBJECTS,
               Array, CapabilityError, F64, FEATURES, I64, OK, OUT_HEADER, P, U32, U64, unsigned)
from ._pcm import BLOCK_FIELDS, CONFIG_FIELDS, _PcmReader, config_for, copy_pcm
from .scene import SignalSlot, SlotStruct, copy_slots

if TYPE_CHECKING:
    from .ac4_scene import Ac4Screen

_AC4_ASF_MULTICHANNEL = 2
_AC4_ASF_SEVEN_CHANNELS = 4
_AC4_DIRECT_OBJECTS = 8
_AC4_BIND_OAMD = 16
_AC4_DIRECT_QMF = 4096
_AC4_BIND_DIVERGENCE = 16384
_AC4_HFR = 32768
_AC4_PRESENTATION_INDEX = 65536
_AC4_PRESENTATION_ID = 131072
_AC4_GROUPED_CHANNELS = 262144
_AC4_BIND_WIDTH = 524288
_AC4_BIND_ANCHORS = 1048576
_AC4_DIRECT_LFE = 2097152
_AC4_DIRECT_BIND_SLOTS = 8388608
_AC4_ALLOW_DISTRIBUTED_BEDS = 16777216
_AC4_AJOC_RATES = 256
_AC4_AJOC_QIN_ORDER = 2048
_AC4_AJOC_BIND_SLOTS = 4194304
_AJOC_MODES = {"main": (1, "ac4_ajoc_main"), "core": (32, "ac4_ajoc_core"), "objects": (64, "ac4_ajoc_objects"),
               "wet": (128, "ac4_ajoc_wet"), "adaptive": (512, "ac4_ajoc_adaptive"),
               "adaptive_core": (1024, "ac4_ajoc_adaptive_core")}
_OBJECT_LFE_COUNT = {0xffffffff: 0, 0xfffffffe: 1, 0xfffffffd: 2}
_LEGACY_MODES = {1: 0, 2: 1, 5: 3, 6: 4}
_SURROUND = ("L", "R", "C", "Ls", "Rs")
_SPEAKERS = {0: ("C",), 1: ("L", "R"),
             3: _SURROUND, 4: _SURROUND + ("LFE",),
             5: _SURROUND + ("Lb", "Rb"), 6: _SURROUND + ("Lb", "Rb", "LFE"),
             7: _SURROUND + ("Lw", "Rw"), 8: _SURROUND + ("Lw", "Rw", "LFE"),
             9: _SURROUND + ("Tfl", "Tfr"), 10: _SURROUND + ("Tfl", "Tfr", "LFE")}


class ObjectUpdate(C.Structure):
    _fields_ = [("signal_index", U32), ("sample_offset", U32), ("ramp_samples", U32), ("active", U32),
                ("gain", F64), ("priority", F64), ("x", F64), ("y", F64), ("z", F64)]


class Zone(C.Structure):
    _fields_ = [("zone_mask", U32), ("elevation", U32), ("snap", U32)]


class Width(C.Structure):
    _fields_ = [("x", F64), ("y", F64), ("z", F64)]


class Anchor(C.Structure):
    _fields_ = [("screen_factor", F64), ("depth_exponent", F64), ("distance_factor", F64)]


class Screen(C.Structure):
    _fields_ = [(name, F64) for name in ("origin_x", "origin_z", "width_ratio", "height_ratio")]


class Block(C.Structure):
    _fields_ = BLOCK_FIELDS + [
        ("frame_rate_index", U32), ("sequence_counter", U32), ("independent", U32),
        ("lookahead_access_units", U32), ("input_dialnorm_dbfs", F64), ("drc_present", U32),
        ("dialogue_present", U32), ("emdf_payloads", U32), ("reserved_after_emdf", U32),
        ("channel_mode", U32), ("reserved_after_channel_mode", U32), ("object_update_count", U32),
        ("object_updates", C.POINTER(ObjectUpdate)), ("object_zones", C.POINTER(Zone)),
        ("object_divergence", C.POINTER(F64)), ("rate_fraction", U32), ("audio_frame_rate_index", U32),
        ("presentation_index", U32), ("presentation_count", U32), ("presentation_id", U32),
        ("presentation_id_present", U32), ("object_widths", C.POINTER(Width)),
        ("object_anchors", C.POINTER(Anchor)), ("slots", C.POINTER(SlotStruct)),
        ("distribute_bed_channels", U32), ("channel_signal_mask", U64)]


class Interval(C.Structure):
    _fields_ = OUT_HEADER + [("selected_id", U32), ("start_sample", I64), ("sample_rate", U32),
                            ("frames", U32), ("blocks", Array)]


@dataclass(frozen=True)
class Ac4ObjectUpdate:
    """OAMD state for one signal. Coordinates apply only to dynamic points."""

    signal_index: int
    sample_offset: int
    ramp_samples: int
    active: bool
    gain: float
    priority: float
    x: float
    y: float
    z: float
    zone_mask: int = 0
    elevation: bool = True
    snap: bool = False
    divergence: float = 0.0
    width: tuple[float, float, float] = (0.0, 0.0, 0.0)
    screen_factor: float = 0.0
    depth_exponent: float = 0.0
    distance_factor: float = 0.0


@dataclass(frozen=True)
class Ac4Block:
    """One audio frame. pcm owns frames * channels floats in speaker or object order.

    rate_fraction counts transmission AUs in this block. access_unit,
    source_byte_offset, sequence_counter, frame_rate_index and independent
    describe the first AU. independent reports its global I-frame flag.
    A selected presentation can start independently even if another
    needs earlier AUs. source_bytes covers all of them. The audio clock
    uses audio_frame_rate_index. lookahead_access_units bounds steady-state
    read-ahead in transmission AUs after the first. Splices and finish
    can deliver earlier. presentation_index and presentation_count refer
    to the first AU's TOC. presentation_id is None for an anonymous entry
    or a library older than ABI 1.85. With bind_slots=True, slots[i]
    identifies PCM channel i, including any leading LFE and LFE2 signals.
    In grouped main mode (ABI 1.133), bit i of channel_signal_mask marks
    a channel-coded source for slots[i], including its LFE. Other modes
    return zero. A bed declared by object metadata remains object-coded.
    distribute_bed_channels is the distribution flag of the selected
    bed, False for other signals and for libraries before ABI 1.112.
    trim_layout selects the loudspeaker configuration for dynamic
    point trim and balance, or None for layout-independent binding.
    trim_screen holds the optional playback screen used for those gains.
    Positions include warp and balance, before screen scaling.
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
    frame_rate_index: int
    sequence_counter: int
    independent: bool
    lookahead_access_units: int
    input_dialnorm_dbfs: float
    drc_present: bool
    dialogue_present: bool
    emdf_payloads: int
    channel_mode: int
    object_updates: tuple[Ac4ObjectUpdate, ...] = ()
    oamd_bound: bool = False
    rate_fraction: int = 1
    audio_frame_rate_index: int | None = None
    presentation_index: int = 0
    presentation_count: int = 1
    presentation_id: int | None = None
    slots: tuple[SignalSlot, ...] = ()
    distribute_bed_channels: bool = False
    trim_layout: str | None = None
    trim_screen: Ac4Screen | None = None
    channel_signal_mask: int = 0

    def __post_init__(self):
        # Blocks constructed with the original positional arguments use one clock.
        if self.audio_frame_rate_index is None:
            object.__setattr__(self, "audio_frame_rate_index", self.frame_rate_index)

    @property
    def speakers(self) -> tuple[str, ...]:
        """Speaker identities in PCM order, or an empty tuple for object signals."""
        return () if self.channel_mode in _OBJECT_LFE_COUNT else _SPEAKERS[self.channel_mode]

    @property
    def object_count(self) -> int:
        """Bound signal count including leading LFEs and fixed channels in grouped main output."""
        return self.channels if self.channel_mode in _OBJECT_LFE_COUNT else 0

    @property
    def channel_signal_count(self) -> int:
        """Channel-coded signals within grouped main output, including their LFE."""
        return self.channel_signal_mask.bit_count()

    @property
    def object_signal_count(self) -> int:
        """Object-coded signals, including declared beds, ISF and their LFE."""
        return self.object_count - self.channel_signal_count

    @property
    def lfe_count(self) -> int:
        """Leading low-frequency signals (0, 1 or 2). Zero for channel output."""
        return _OBJECT_LFE_COUNT.get(self.channel_mode, 0)

    @property
    def lfe_first(self) -> bool:
        """True when the first signal carries LFE, including a channel group LFE."""
        return self.lfe_count > 0


@dataclass(frozen=True)
class Ac4Interval:
    """A common sample range, with complete audio frames in time order for each ID.

    Each block owns its PCM and updates. Update offsets refer to that block's
    start_sample, which may be later than the start of the interval.
    """

    selected_id: int
    start_sample: int
    sample_rate: int
    frames: int
    programs: Mapping[int, tuple[Ac4Block, ...]]

    @property
    def selected(self) -> tuple[Ac4Block, ...]:
        """Audio frames for the presentation selected when this interval was delivered."""
        return self.programs[self.selected_id]

    @property
    def lookahead_access_units(self) -> int:
        """Steady-state read-ahead in transmission AUs after the interval's first AU."""
        last = max(block.access_unit + block.lookahead_access_units
                   for blocks in self.programs.values() for block in blocks)
        return last - self.selected[0].access_unit


def _updates(block: Block):
    zones = (block.written_size >= Block.object_zones.offset + Block.object_zones.size and block.object_zones)
    divergence = (block.written_size >= Block.object_divergence.offset + Block.object_divergence.size
                  and block.object_divergence)
    widths = (block.written_size >= Block.object_widths.offset + Block.object_widths.size and block.object_widths)
    anchors = (block.written_size >= Block.object_anchors.offset + Block.object_anchors.size and block.object_anchors)
    for i in range(block.object_update_count):
        u = block.object_updates[i]
        z = zones[i] if zones else Zone(0, 1, 0)
        w = widths[i] if widths else Width()
        a = anchors[i] if anchors else Anchor()
        yield Ac4ObjectUpdate(u.signal_index, u.sample_offset, u.ramp_samples, bool(u.active),
                              u.gain, u.priority, u.x, u.y, u.z, z.zone_mask, bool(z.elevation), bool(z.snap),
                              divergence[i] if divergence else 0.0, (w.x, w.y, w.z),
                              a.screen_factor, a.depth_exponent, a.distance_factor)


def _copy(block: Block, *, oamd_bound: bool, trim_layout: str | None, trim_screen: Ac4Screen | None) -> Ac4Block:
    # ABI 1.61/1.62 have exactly one layout for each supported output width.
    mode = (block.channel_mode if block.written_size >= Block.channel_mode.offset + Block.channel_mode.size
            else _LEGACY_MODES[block.channels])
    updates = tuple(_updates(block)) if oamd_bound else ()
    has_clocks = block.written_size >= Block.audio_frame_rate_index.offset + Block.audio_frame_rate_index.size
    has_presentation = block.written_size >= Block.presentation_id_present.offset + Block.presentation_id_present.size
    distribution = Block.distribute_bed_channels
    mask = Block.channel_signal_mask
    return Ac4Block(block.epoch, block.access_unit, block.source_byte_offset, block.start_sample,
                    block.sample_rate, block.frames, block.channels, copy_pcm(block), block.source_bytes,
                    block.frame_rate_index, block.sequence_counter, bool(block.independent),
                    block.lookahead_access_units, block.input_dialnorm_dbfs, bool(block.drc_present),
                    bool(block.dialogue_present), block.emdf_payloads, mode, updates, oamd_bound,
                    block.rate_fraction if has_clocks else 1, block.audio_frame_rate_index if has_clocks else None,
                    block.presentation_index if has_presentation else 0,
                    block.presentation_count if has_presentation else 1,
                    block.presentation_id if has_presentation and block.presentation_id_present else None,
                    copy_slots(block) if block.written_size >= Block.slots.offset + Block.slots.size else (),
                    block.written_size >= distribution.offset + distribution.size and bool(block.distribute_bed_channels),
                    trim_layout, trim_screen,
                    block.channel_signal_mask if block.written_size >= mask.offset + mask.size else 0)


def _copy_interval(interval: Interval, *, copies: Mapping[int, Callable[[Block], Ac4Block]]) -> Ac4Interval:
    programs = {identifier: [] for identifier in copies}
    blocks = interval.blocks
    for index in range(blocks.count):
        block = Block.from_address(blocks.data + index * blocks.stride)
        identifier = block.presentation_id
        programs[identifier].append(copies[identifier](block))
    return Ac4Interval(interval.selected_id, interval.start_sample, interval.sample_rate, interval.frames,
                       {identifier: tuple(frames) for identifier, frames in programs.items()})


class Config(C.Structure):
    _fields_ = CONFIG_FIELDS + [("presentation", U32), ("trim_layout", U32), ("trim_screen", Screen)]

    @classmethod
    def make(cls, library, *, input_mode: str = "byte_stream", epoch: int = 0,
             multichannel: bool = False, seven_channels: bool = False, grouped_channels: bool = False,
             direct_objects: bool = False, bind_oamd: bool = False, ajoc: str | None = None,
             qin_order: bool = False, bind_slots: bool = False, allow_distributed_beds: bool = False,
             direct_qmf: bool = False, direct_lfe: bool = False, direct_dual_lfe: bool = False,
             bind_zones: bool = False, bind_divergence: bool = False, bind_width: bool = False,
             bind_anchors: bool = False, hfr: bool = False, wide_objects: bool = False,
             trim_layout: str | None = None, trim_screen: Ac4Screen | None = None,
             presentation_index: int | None = None, presentation_id: int | None = None):
        config = config_for(cls, input_mode, epoch)
        for name, value in (("multichannel", multichannel), ("seven_channels", seven_channels),
                            ("grouped_channels", grouped_channels), ("direct_objects", direct_objects), ("bind_oamd", bind_oamd),
                            ("qin_order", qin_order), ("bind_slots", bind_slots),
                            ("allow_distributed_beds", allow_distributed_beds), ("wide_objects", wide_objects),
                            ("direct_qmf", direct_qmf), ("direct_lfe", direct_lfe),
                            ("direct_dual_lfe", direct_dual_lfe), ("bind_zones", bind_zones),
                            ("bind_divergence", bind_divergence), ("bind_width", bind_width),
                            ("bind_anchors", bind_anchors), ("hfr", hfr)):
            if not isinstance(value, bool):
                raise TypeError(f"{name} must be a boolean")
        if direct_qmf and not direct_objects:
            raise ValueError("direct_qmf requires direct_objects")
        if direct_lfe and not direct_objects:
            raise ValueError("direct_lfe requires direct_objects")
        if direct_dual_lfe and not (bind_slots and (direct_lfe or ajoc == "main")):
            raise ValueError("direct_dual_lfe requires bind_slots=True and either direct_lfe=True or ajoc='main'")
        if qin_order and ajoc != "adaptive_core":
            raise ValueError("qin_order requires ajoc='adaptive_core'")
        bound = bind_oamd or ajoc not in (None, "core")
        if bind_slots and not bound:
            raise ValueError("bind_slots requires bound direct objects, adaptive Core or Full A-JOC")
        if wide_objects and (not bind_slots or ajoc == "adaptive_core"):
            raise ValueError("wide_objects requires bind_slots=True with direct objects or Full A-JOC")
        if allow_distributed_beds and not bind_slots:
            raise ValueError("allow_distributed_beds requires bind_slots=True")
        feature = "ac4_asf"
        if ajoc is not None:
            if not isinstance(ajoc, str):
                raise TypeError("ajoc must be a string or None")
            if ajoc not in _AJOC_MODES:
                raise ValueError(f"ajoc must be one of {', '.join(_AJOC_MODES)}")
            if multichannel or seven_channels or direct_objects or bind_oamd:
                raise ValueError("ajoc is mutually exclusive with channel, direct_objects and bind_oamd options")
            if ajoc == "main" and not bind_slots:
                raise ValueError("ajoc='main' requires bind_slots=True")
            config.required_flags, feature = _AJOC_MODES[ajoc]
            if qin_order:
                config.required_flags |= _AC4_AJOC_QIN_ORDER
            if bind_slots:
                config.required_flags |= _AC4_AJOC_BIND_SLOTS
                if ajoc != "main":
                    feature = "ac4_ajoc_slots"
            if ajoc in ("objects", "wet", "adaptive") and library._capability(FEATURES.index("ac4_ajoc_rates")).supported:
                config.required_flags |= _AC4_AJOC_RATES
        elif bind_oamd and not direct_objects:
            raise ValueError("bind_oamd requires direct_objects")
        elif direct_objects:
            if multichannel or seven_channels:
                raise ValueError("direct_objects is mutually exclusive with multichannel and seven_channels")
            config.required_flags = _AC4_DIRECT_OBJECTS
            feature = "ac4_direct_objects"
            if bind_oamd:
                config.required_flags |= _AC4_BIND_OAMD
                feature = "ac4_oamd"
            if direct_qmf:
                config.required_flags |= _AC4_DIRECT_QMF
                feature = "ac4_direct_qmf"
        elif seven_channels:
            config.required_flags = _AC4_ASF_SEVEN_CHANNELS
            feature = "ac4_asf_seven_channels"
        elif multichannel:
            config.required_flags = _AC4_ASF_MULTICHANNEL
            feature = "ac4_asf_multichannel"
        if wide_objects:
            if direct_objects and not library.can_decode_ac4_direct_wide_objects():
                raise CapabilityError("ac4_direct_wide_objects", recognized=library.abi >= (1, 119))
            if ajoc and not library.can_decode_ac4_ajoc_wide_objects():
                raise CapabilityError("ac4_ajoc_wide_objects", recognized=library.abi >= (1, 119))
            config.required_flags |= AC4_WIDE_OBJECTS
        if direct_dual_lfe:
            if ajoc == "main":
                info = library._probe(FEATURES.index("ac4_ajoc_main"), required_flags=AC4_DIRECT_DUAL_LFE)
                if info is None or not info.supported:
                    raise CapabilityError("ac4_main_dual_lfe", recognized=info is not None)
            elif not library.can_decode_ac4_direct_dual_lfe():
                raise CapabilityError("ac4_direct_dual_lfe", recognized=library.abi >= (1, 115))
            config.required_flags |= AC4_DIRECT_DUAL_LFE
        if allow_distributed_beds:
            library.require("ac4_distributed_beds")
            config.required_flags |= _AC4_ALLOW_DISTRIBUTED_BEDS
        if direct_objects and bind_slots:
            library.require("ac4_direct_slots")
            config.required_flags |= _AC4_DIRECT_BIND_SLOTS
        if grouped_channels:
            if direct_objects or ajoc not in (None, "main"):
                raise ValueError("grouped_channels requires channel output or ajoc='main'")
            if ajoc == "main":
                feature = "ac4_main_groups"
            else:
                library.require("ac4_grouped_channels")
            config.required_flags |= _AC4_GROUPED_CHANNELS
        if presentation_index is not None and presentation_id is not None:
            raise ValueError("presentation_index and presentation_id are mutually exclusive")
        if presentation_index is not None or presentation_id is not None:
            if presentation_index is not None:
                config.presentation = unsigned("presentation_index", presentation_index, 32)
                config.required_flags |= _AC4_PRESENTATION_INDEX
            else:
                config.presentation = unsigned("presentation_id", presentation_id, 32)
                config.required_flags |= _AC4_PRESENTATION_ID
            library.require("ac4_presentation")
        if hfr:
            if not grouped_channels and not direct_objects and ajoc is None:
                raise ValueError("hfr requires grouped_channels, direct_objects or ajoc")
            library.require("ac4_hfr")
            config.required_flags |= _AC4_HFR
        if trim_layout is not None:
            from .render import LAYOUTS
            if not bound:
                raise ValueError("trim_layout requires bound direct or A-JOC objects")
            if not isinstance(trim_layout, str) or trim_layout == "binaural" or trim_layout not in LAYOUTS:
                raise ValueError("trim_layout requires a named loudspeaker layout")
            if not library.can_decode_ac4_oamd_layout_trim():
                raise CapabilityError("ac4_oamd_layout_trim", recognized=library.abi >= (1, 125))
            config.required_flags |= AC4_OAMD_LAYOUT_TRIM
            config.trim_layout = LAYOUTS[trim_layout][0]
        if trim_screen is not None:
            from .ac4_scene import Ac4Screen
            if not isinstance(trim_screen, Ac4Screen):
                raise TypeError("trim_screen must be an Ac4Screen")
            if trim_layout is None or not bind_anchors:
                raise ValueError("trim_screen requires trim_layout and bind_anchors=True")
            if not library.can_decode_ac4_oamd_screen_trim():
                raise CapabilityError("ac4_oamd_screen_trim", recognized=library.abi >= (1, 129))
            config.required_flags |= AC4_OAMD_SCREEN_TRIM
            config.trim_screen = trim_screen.native()
        if bind_zones or bind_divergence or bind_width or bind_anchors:
            if not bound:
                raise ValueError("spatial properties require bound direct or A-JOC objects")
            if bind_anchors:
                library.require("ac4_oamd_anchors")
                config.required_flags |= _AC4_BIND_ANCHORS
                bind_width = True
            if bind_width:
                library.require("ac4_oamd_width")
                config.required_flags |= _AC4_BIND_WIDTH
            if bind_divergence or bind_width:
                library.require("ac4_oamd_divergence")
                config.required_flags |= _AC4_BIND_DIVERGENCE
            library.require("ac4_oamd_zones")
            config.required_flags |= AC4_BIND_ZONES
        if direct_lfe:
            library.require("ac4_direct_lfe")
            config.required_flags |= _AC4_DIRECT_LFE
        library.require(feature)
        return config, partial(_copy, oamd_bound=bound, trim_layout=trim_layout, trim_screen=trim_screen)


class Ac4Reader(_PcmReader[Ac4Block]):
    """Supply AC40/AC41 sync frame chunks or one raw_ac4_frame per MP4 sample.

    For A-JOC, choose the 5.0/5.1 downmix ('core') or reconstructed objects
    with bound OAMD. 'objects' accepts dry matrices on a 5.0 downmix. 'wet'
    also accepts decorrelated contributions and 5.1 downmixes with LFE.
    'adaptive' requires an adaptive downmix and supports both dry and wet
    reconstruction (ABI 1.72).
    Object reconstruction modes automatically enable frame
    rate indices 0–12 when the library reports "ac4_ajoc_rates" (ABI 1.68).
    'main' (ABI 1.132) requires bind_slots=True. This joins A-JOC Full
    and direct groups of a main programme on the QMF clock. Group gains
    are applied to PCM. Object activity and gains remain in the updates.
    With grouped_channels=True (ABI 1.133), the main programme can also
    contain direct objects alone or mix channel groups and object groups.
    Each channel group is a separate fixed bed with unit routing gains.
    The leading LFE can belong to a channel group or an object group.
    In 'main', set direct_dual_lfe=True to accept the two low-frequency
    channels of one direct bed. The pair occupies signals 0 and 1.
    'adaptive_core' delivers the downmix with its own OAMD on the same
    clock at all rates. Only this mode accepts qin_order=True, required for
    four or more full-band signals in matrix input order (ABI 1.73).
    Add bind_slots=True (ABI 1.109) to identify each signal in Ac4Block.slots
    and accept a bed or ISF prefix. This follows the downmix assignment in
    'adaptive_core' and the reconstructed rows in 'objects', 'wet' and 'adaptive'.
    For either A-JOC or direct beds, allow_distributed_beds=True requires
    bind_slots=True and ABI 1.112. The default rejects distributed beds.
    With direct_objects=True, add direct_qmf=True for the same QMF clock
    as A-JOC, with or without separate OAMD (ABI 1.75).
    For direct signals, combine bind_oamd=True and bind_slots=True to
    identify beds, ISF and dynamic points in group declaration order
    (ac4_direct_slots). With bind_slots=True, wide_objects=True supports
    direct or Full A-JOC groups with up to 30 full-band signals, including
    SR15.9.5.1, at md_compat 7 (ABI 1.119).
    Add direct_lfe=True to accept one LFE in the
    group. A bed must include its LFE in the first substream of that bed.
    ABI 1.102 accepts b_lfe in the first direct substream. With
    ac4_direct_substreams (ABI 1.103), any dynamic substream may signal it.
    Add direct_dual_lfe=True to direct_lfe=True and bind_slots=True to
    accept LFE and LFE2 in the first two substreams of one bed (ABI 1.115).
    lfe_count gives the number of leading low-frequency signals. PCM,
    slots and updates use signal 0 for LFE and signal 1 for LFE2.
    With ac4_oamd_precision (ABI 1.79), fine positions are applied
    automatically to bound OAMD coordinates, in the same room units.
    With bound objects, set bind_zones=True (ABI 1.80) to receive
    zone_mask, elevation and snap for each update. Without it, active
    points must use the unrestricted speaker set and no snap.
    Set bind_divergence=True (ABI 1.82) to receive divergence in [0, 1]
    for each update. This also enables bind_zones.
    Set bind_anchors=True (ABI 1.91) for screen_factor, depth_exponent and
    distance_factor. Missing values are zero. Distance may be positive
    infinity. This includes bind_width. Combine with trim_layout and
    trim_screen=Ac4Screen(...) (ABI 1.129) to evaluate object trim at
    the position on the playback screen. Reset keeps this geometry.
    Set bind_width=True (ABI 1.90) to receive normalized X, Y, Z widths
    in update.width. This also enables bind_divergence and bind_zones.
    Set grouped_channels=True (ABI 1.88) to accept a channel-coded group
    in bitstream version 2. Channel width limits also apply to these groups.
    With ac4_embedded (ABI 1.89), groups, direct objects and A-JOC may also
    use the version-1 presentation inside bitstream version 1 configuration 7.
    Set hfr=True with grouped_channels, direct_objects or any A-JOC mode to
    accept audio frames spanning 2 or 4 transmission AUs. Each push
    still consumes at most one AU. Ordinary frames use rate_fraction=1.
    Set presentation_index to a zero-based TOC position or presentation_id
    to a unique signalled ID for channels, direct objects or A-JOC (ABI 1.85).
    The default requires a single presentation. Reset preserves the selector.
    QMF processing can delay up to three audio frames. Call finish() until
    ooa.END or use decode() to drain all remaining blocks.
    """

    def __init__(self, library, **options):
        config, copy = Config.make(library, **options)
        super().__init__(library, "ac4", C.byref(config), config.epoch, Block, copy)

    def decode(self, chunks: Iterable[bytes], *, preroll: int = 0) -> Iterator[Ac4Block]:
        """Skip the first preroll audio frames since create/reset, preserving all clocks."""
        preroll = unsigned("preroll", preroll, 64)
        # The fraction is constant within an epoch, including across splices.
        for block in super().decode(chunks):
            if block.access_unit // block.rate_fraction >= preroll:
                yield block


class Ac4Playback(_PcmReader[Ac4Interval]):
    """Decode registered AC-4 presentations on one input clock (ABI 1.86).

    The first ID starts selected. select() applies at the next undelivered
    interval, including during drain. reset() keeps the choice and clears
    every program's history. Advance a separate object renderer per ID.
    """

    def __init__(self, library, configs: Mapping[int, Mapping[str, object]], *,
                 input_mode: str = "byte_stream", epoch: int = 0):
        library.require("ac4_playback")
        if not isinstance(configs, Mapping):
            raise TypeError("configs must map presentation IDs to AC-4 reader options")
        if not configs:
            raise ValueError("at least one presentation ID is required")
        entries = []
        copies = {}
        for identifier, options in configs.items():
            if identifier is None:
                raise TypeError("presentation_id must be an integer")
            if not isinstance(options, Mapping):
                raise TypeError("each presentation requires a mapping of AC-4 reader options")
            if options.keys() & {"presentation_id", "presentation_index", "input_mode", "epoch"}:
                raise ValueError("set presentation IDs as keys and input_mode and epoch on the playback session")
            config, copies[identifier] = Config.make(library, input_mode=input_mode, epoch=epoch,
                                                     presentation_id=identifier, **options)
            entries.append(config)
        self._ids = tuple(copies)
        native = (Config * len(entries))(*entries)
        array_view = Array(C.cast(native, P), len(native), C.sizeof(Config))
        super().__init__(library, "ac4_playback", array_view, epoch, Interval, partial(_copy_interval, copies=copies))

    def select(self, presentation_id: int) -> None:
        """Choose a registered ID for the next interval. Earlier intervals retain their selection."""
        status = self.library.call("ac4_playback_select", self._live(),
                                   unsigned("presentation_id", presentation_id, 32))
        if status != OK:
            self._fail("ac4_playback_select", status)

    def diagnostic(self) -> dict:
        """Include the failing presentation ID for errors local to one program."""
        report = super().diagnostic()
        if "element" in report:
            report["presentation_id"] = self._ids[report["element"]]
        return report
