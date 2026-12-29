# SPDX-License-Identifier: Apache-2.0
"""Offline decoding and rendering through the versioned libooa C function table.

Frame copies and rendered PCM belong to Python. Native frames retain a libooa
reference for rendering until release() or the end of their context manager.
"""
from __future__ import annotations

import array
import ctypes as C
import dataclasses
from dataclasses import dataclass, field
from functools import cached_property
import os
from pathlib import Path
import sys
from typing import TYPE_CHECKING, Callable, Iterable, Iterator, Mapping, Sequence

if TYPE_CHECKING:
    from .ac4 import Ac4Playback, Ac4Reader
    from .ac4_scene import Ac4Screen
    from .adm import AdmTransport
    from .dts import DtsUhdSync, UhdAdjustment
    from .io import FileInfo, FilePcm, PcmCursor, RenderedFile, _FileIO
    from .mpegh import MpeghReader
    from .render import FrameRenderInfo
    from .scene import NativeFrame, SceneFrame
    from .truehd import SegmentFeed, TruehdReader

__all__ = ["Library", "Decoder", "StreamConfig", "Frame", "Speaker", "Error", "CapabilityError",
           "ClosedError", "END", "read_chunks", "ABI_MAJOR", "ABI_MINOR"]

ABI_MAJOR, ABI_MINOR = 1, 1

OK, NEED_INPUT, NEED_OUTPUT, END, CONFIG_CHANGED = 0, 1, 2, 3, 4
STATUS_NAMES = {0: "ok", 1: "need_input", 2: "need_output", 3: "end", 4: "config_changed",
                -1: "buffer_too_small", -2: "invalid_argument", -3: "invalid_state", -4: "unsupported",
                -5: "binding_unresolved", -6: "corrupt", -7: "truncated", -8: "limit_exceeded",
                -9: "dependency_error", -10: "abi_mismatch", -11: "out_of_memory", -12: "not_found",
                -13: "io_error", -1000: "cancelled"}
STAGES = ["input", "framing", "base", "carrier", "joc", "oamd", "reconstruction", "binding", "timeline",
          "scene_render", "oamd_render", "host_delivery", "iamf_obu", "iamf_codec", "iamf_element",
          "iamf_binding", "oar_render"]
# ooa_capability_query features in enum order, with the ABI minor that added each.
FEATURES = ["decode", "joc", "scene_render", "oamd_render", "isf", "realtime", "iamf_decode", "oar_render",
            "adm_read", "scene_binaural", "oamd_binaural", "oamd_prepare",
            "truehd_decode", "truehd_render", "truehd_isf", "truehd_binaural",
            "dts_decode", "dts_fixed_heights", "dts_uhd_objects", "ac4_asf", "ac4_asf_multichannel",
            "mpegh_fd", "ac4_asf_seven_channels", "mpegh_fd_dependent", "ac4_direct_objects", "ac4_oamd",
            "mpegh_fd_short", "ac4_ajoc_core", "ac4_ajoc_objects",
            "ac4_ajoc_wet", "mpegh_fd_kbd", "mpegh_fd_tns", "ac4_ajoc_rates", "mpegh_fd_separate",
            "mpegh_fd_bed", "mpegh_fd_objects", "ac4_ajoc_adaptive", "ac4_ajoc_adaptive_core",
            "mpegh_fd_spread", "ac4_direct_qmf", "mpegh_fd_hoa", "mpegh_fd_element_lengths",
            "mpegh_fd_mae", "mpegh_fd_mae_position", "mpegh_fd_mae_downmix", "ac4_oamd_precision",
            "ac4_oamd_zones", "mpegh_fd_hoa_higher", "ac4_oamd_divergence",
            "mpegh_fd_prediction", "ac4_ajoc_group_timing", "mpegh_fd_hoa_directions", "ac4_hfr",
            "ac4_presentation", "ac4_playback", "mpegh_fd_hoa_variable", "mpegh_fd_hoa_vectors",
            "ac4_grouped_channels", "ac4_embedded", "mpegh_fd_hoa_huffman",
            "ac4_oamd_width", "mpegh_fd_hoa_codebook", "ac4_oamd_anchors", "mpegh_fd_hoa_spatial_prediction",
            "dts_uhd_sync", "ac4_direct_lfe", "ac4_direct_substreams", "truehd_segments",
            "mpegh_fd_fdp", "mpegh_fd_bed_downmix", "ac4_ajoc_slots", "ac4_direct_slots",
            "ac4_distributed_beds", "ac4_ajoc_substreams", "ac4_ajoc_main", "ac4_main_groups"]
FEATURE_MINOR = {"iamf_decode": 3, "oar_render": 3, "adm_read": 4, "scene_binaural": 5,
                 "oamd_binaural": 6, "oamd_prepare": 6,
                 "truehd_decode": 7, "truehd_render": 7, "truehd_isf": 7, "truehd_binaural": 7,
                 "dts_decode": 8, "dts_fixed_heights": 8, "dts_uhd_objects": 8,
                 "ac4_asf": 61, "ac4_asf_multichannel": 62,
                 "mpegh_fd": 63, "ac4_asf_seven_channels": 63,
                 "mpegh_fd_dependent": 64, "ac4_direct_objects": 64, "ac4_oamd": 64,
                 "mpegh_fd_short": 65, "ac4_ajoc_core": 65, "ac4_ajoc_objects": 65,
                 "ac4_ajoc_wet": 66, "mpegh_fd_kbd": 66, "mpegh_fd_tns": 66, "ac4_ajoc_rates": 68,
                 "mpegh_fd_separate": 69, "mpegh_fd_bed": 70, "mpegh_fd_objects": 71,
                 "ac4_ajoc_adaptive": 72, "ac4_ajoc_adaptive_core": 73, "mpegh_fd_spread": 74,
                 "ac4_direct_qmf": 75, "mpegh_fd_hoa": 76, "mpegh_fd_element_lengths": 76,
                 "mpegh_fd_mae": 77, "mpegh_fd_mae_position": 78, "mpegh_fd_mae_downmix": 78,
                 "ac4_oamd_precision": 79, "ac4_oamd_zones": 80,
                 "mpegh_fd_hoa_higher": 82, "ac4_oamd_divergence": 82,
                 "mpegh_fd_prediction": 83, "ac4_ajoc_group_timing": 83, "mpegh_fd_hoa_directions": 83,
                 "ac4_hfr": 84, "ac4_presentation": 85, "ac4_playback": 86, "mpegh_fd_hoa_variable": 86,
                 "mpegh_fd_hoa_vectors": 87, "ac4_grouped_channels": 88, "ac4_embedded": 89,
                 "mpegh_fd_hoa_huffman": 89, "ac4_oamd_width": 90, "mpegh_fd_hoa_codebook": 90,
                 "ac4_oamd_anchors": 91, "mpegh_fd_hoa_spatial_prediction": 91, "dts_uhd_sync": 99,
                 "ac4_direct_lfe": 102, "ac4_direct_substreams": 103, "truehd_segments": 104,
                 "mpegh_fd_fdp": 105, "mpegh_fd_bed_downmix": 108, "ac4_ajoc_slots": 109, "ac4_direct_slots": 109,
                 "ac4_distributed_beds": 112, "ac4_ajoc_substreams": 131, "ac4_ajoc_main": 132,
                 "ac4_main_groups": 133}
OAMD_RENDER = FEATURES.index("oamd_render")
TRUEHD_RENDER = FEATURES.index("truehd_render")
# Selectable native OAMD rendering algorithms (ID 0 is historical and never supported).
NATIVE_RENDER_PROFILES = {"s420-s448-v2": 1, "ooa-room-v1": 2, "ooa-isf-reference-v1": 3,
                          "ooa-isf-916-approx-v1": 4, "ooa-isf-overlap-v1": 5, "ooa-polar-v1": 6}
ROLES = ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right", "side_left",
         "side_right", "rear_left", "rear_right", "top_front_left", "top_front_right", "top_side_left",
         "top_side_right", "top_middle_left", "top_middle_right", "top_rear_left", "top_rear_right",
         "top_centre", "custom", "back_centre", "front_left_of_centre", "front_right_of_centre",
         "surround_direct_left", "surround_direct_right", "wide_left", "wide_right", "top_front_centre",
         "top_surround_left", "top_surround_right", "lfe2", "top_rear_centre",
         "bottom_front_centre", "bottom_front_left", "bottom_front_right"]
ACCESS_UNIT, BYTE_STREAM = 0, 1
SCENE_CLONEABLE = 2
RENDER_CLONE_HEAD_POSES = 256
TRUEHD_NATIVE_RATES = 1
TRUEHD_CLONEABLE = 2
TRUEHD_CLONE_HEAD_POSES = 4
TRUEHD_FOURTH_96K = 8
TRUEHD_RENDER_96K = 16
MPEGH_FD_BED = 2
MPEGH_FD_OBJECTS = 4
MPEGH_FD_MAE = 16
MPEGH_FD_BED_22_2 = 4096
MPEGH_FD_OAM_REUSE = 8192
MPEGH_FD_BED_22_2_INDEXED = 16384
MPEGH_FD_EARCON = 32768
MPEGH_FD_OAM_PRIORITY = 65536
MPEGH_FD_OAM_GROUPS = 131072
MPEGH_FD_GROUP_SPREAD = 262144
MPEGH_FD_DOWNMIX_EQ = 524288
MPEGH_FD_ACTIVE_DOWNMIX = 4194304
MPEGH_FD_FIXED_SPREAD_REFRESH = 1048576
MPEGH_FD_METADATA_AT_END = 2097152
MPEGH_FD_OAM_PREROLL = 8388608
MPEGH_FD_BASELINE = 16777216
MPEGH_FD_GROUP_DOWNMIX = 33554432
MPEGH_FD_BED_GROUPS = 67108864
TRUEHD_EVOLUTION_PCM = 32
TRUEHD_EVOLUTION_48K = 64
JOC_PHASE_RATES = 1
JOC_PHASE_HALF_RATES = 2
IAMF_HEADPHONE_LAYERS = 1
OAR_EXTERNAL_FILTERS = 2
OAR_EXTENDED_TARGETS = 1  # OOA_CAP_OAR_RENDER query only.
ADM_OBJECT_CONTROLS = 512
TRUEHD_BINAURAL_96K = 128
TRUEHD_EXTERNAL_FILTERS = 256
AC4_BIND_ZONES = 8192
AC4_DIRECT_DUAL_LFE = 33554432
AC4_WIDE_OBJECTS = 67108864
AC4_OAMD_WARP = 134217728
AC4_OAMD_TRIM = 268435456
AC4_OAMD_LAYOUT_TRIM = 536870912
AC4_OAMD_SCREEN_TRIM = 1073741824
AC4_OAMD_BALANCE = 0x80000000
DTS_MODE1_SCENE = 8
DTS_HD_OBJECT_SCENE = 16
DTS_HD_EXPANDED_SOURCES = 32
DTS_NATIVE_CORE = 64
DTS_NATIVE_VQ = 128
DTS_NATIVE_X96 = 256
DTS_NATIVE_XCH = 512
DTS_NATIVE_HRA = 1024
DTS_NATIVE_EXPRESS = 2048
SCENE_ADAPT_BED = 4096
DTS_ACE_ENVELOPE_V1 = 4096  # ACE decoding and its capability query.
DTS_NATIVE_ACE = 8192
DTS_SELECT_EXPRESS_PRESENTATION = 16384
DTS_EXPRESS_LFE16 = 1  # ooa_dts_config only.
DTS_EXPRESS_LFE24 = 2  # ooa_dts_config only.
DTS_SELECT_EXSS_PRESENTATION = 0x40000000  # ooa_dts_config only.
DTS_EXSS_MIX_DRC_PERCENT = 0x20000000  # ooa_dts_config only.
DTS_EXSS_MIX_RESAMPLE = 0x10000000  # ooa_dts_config only.
DTS_ACE_CHANNEL_MASK = 0x01000000  # ooa_dts_config only.
DTS_NATIVE_XLL = 32768
DTS_NATIVE_AUTO = 16777216  # OOA_CAP_DTS_DECODE only.
DTS_NATIVE_XLL_CORE_DOUBLE_RATE = 0x00100000  # OOA_CAP_DTS_DECODE only.
DTS_UHD_INDEX_LAST = 65536
DTS_UHD_INDEX_COUNT = 131072
DTS_UHD_SOURCE_INDICES = {"last_index": DTS_UHD_INDEX_LAST, "count": DTS_UHD_INDEX_COUNT}
DTS_UHD_SCALE_TABLE_25 = 262144
DTS_UHD_SCALE_TEXT_19 = 524288
DTS_UHD_SCALES = {"table_25": DTS_UHD_SCALE_TABLE_25, "text_19": DTS_UHD_SCALE_TEXT_19}
FRAME_OUTPUT_GAINS = 1048576
DTS_SELECT_UHD_PRESENTATION = 2097152
DTS_UHD_NEW_POINT_DEFAULTS = 4194304
DTS_UHD_NEW_POINT_START = 8388608
DTS_UHD_NEW_POINTS = {"object_defaults": DTS_UHD_NEW_POINT_DEFAULTS, "point_start": DTS_UHD_NEW_POINT_START}
DTS_UHD_HOA = 33554432
DTS_UHD_BED_MASK_ORDER = 67108864
DTS_UHD_REM = 134217728
FRAME_LAYOUT_MIXES = 268435456
LAYOUT_MIX_SMOOTHING = 536870912
POINT_LAYOUT_MIXES = 1073741824
BASE_AUDIO = 1
INTENTS = {"inspect": 0, "base": 1, "scene": 2}
CLIP_ENCODED_DOWNMIX = 0

U32, U64, I32, I64, F64 = C.c_uint32, C.c_uint64, C.c_int32, C.c_int64, C.c_double
OUT_HEADER = [("struct_size", U32), ("written_size", U32), ("required_size", U32)]


class Rational(C.Structure):
    _fields_ = [("num", I64), ("den", I64)]


class Time(C.Structure):
    _fields_ = [("ticks", I64), ("time_base", Rational), ("valid", U32), ("reserved", U32)]


class Array(C.Structure):
    _fields_ = [("data", C.c_void_p), ("count", U32), ("stride", U32)]


class Range(C.Structure):
    _fields_ = [("begin_known", U32), ("end_known", U32), ("begin", U32), ("end", U32)]


class CapabilityQuery(C.Structure):
    _fields_ = [("struct_size", U32), ("feature", U32), ("required_flags", U32),
                ("native_profile_known", U32), ("native_profile", U32)]


class CapabilityInfo(C.Structure):
    _fields_ = OUT_HEADER + [("supported", U32), ("library_version", C.c_char_p),
                             ("native_render_profile_known", U32), ("native_render_profile", U32)]


class DecoderConfig(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("input_mode", U32), ("intent", U32),
                ("presentation_source_id", U32), ("clip_policy", U32), ("epoch", U64)]


class Input(C.Structure):
    _fields_ = [("struct_size", U32), ("required_flags", U32), ("bytes", C.c_void_p), ("byte_count", U64),
                ("epoch", U64), ("offset_known", U32), ("source_byte_offset", U64), ("pts", Time),
                ("dts", Time)]


class SpeakerStruct(C.Structure):
    _fields_ = [("struct_size", U32), ("role", U32), ("custom_id", U32), ("position_known", U32),
                ("azimuth", F64), ("elevation", F64), ("distance", F64)]


class StreamConfigStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("config_id", U64), ("epoch", U64), ("access_unit", U64), ("source_byte_offset", U64),
        ("start_sample", I64), ("sample_rate", U32), ("presentation_source_id", U32), ("profile", U32),
        ("max_block_samples", U32), ("signal_count", U32), ("element_count", U32), ("speakers", Array),
        ("pts", Time), ("delay_samples", U32), ("tail_samples", U32), ("presentation_id", U64),
        ("downmix_known", U32), ("downmix_config", U32), ("signal_profile_known", U32), ("signal_profile", U32),
        ("slots", C.c_void_p), ("slot_count", U32)]


class DiagnosticStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("status", I32), ("stage", U32), ("detail", I32), ("epoch", U64), ("byte_known", U32),
        ("bit_known", U32), ("au_known", U32), ("sample_known", U32), ("source_byte_offset", U64),
        ("source_bit_offset", U64), ("access_unit", U64), ("sample", I64), ("message", C.c_char_p),
        ("element_known", U32), ("slot_known", U32), ("issue_known", U32), ("origin_known", U32),
        ("element_index", U64), ("slot_index", U64), ("issue_bit", U64), ("native_issue", U32),
        ("property_origin", U32), ("backend_known", U32), ("backend_stage", U32), ("backend_status", U32),
        ("backend_detail", I32)]


class PayloadLocation(C.Structure):
    _fields_ = [("known", U32), ("blob_index", U32), ("word_swapped", U32), ("error_bit_known", U32),
                ("source_byte_offset", U64), ("source_bit_offset", U64), ("bit_count", U64), ("error_bit", U64)]


class FrameInfoStruct(C.Structure):
    _fields_ = OUT_HEADER + [
        ("epoch", U64), ("sample_rate", U32), ("sample_count", U32), ("start_sample", I64),
        ("codec_valid", Range), ("profile", U32), ("signal_count", U32), ("element_count", U32),
        ("update_count", U32), ("blob_count", U32), ("access_unit", U64), ("source_byte_offset", U64),
        ("pts", Time), ("dts", Time), ("source_known", U32), ("intent", U32), ("presentation_source_id", U32),
        ("filter_tail", U32), ("delay_samples", U32), ("tail_samples", U32), ("source_count", U32),
        ("control_count", U32), ("gain_count", U32), ("base_decoded", U32), ("joc_decoded", U32),
        ("oamd_decoded", U32), ("signals_reconstructed", U32), ("scene_bound", U32), ("sequence", U64),
        ("config_id", U64), ("presentation_id", U64), ("carrier_status", U32), ("strict_wrapper", U32),
        ("carrier_timing_known", U32), ("carrier_timing", U32), ("downmix_known", U32),
        ("downmix_config", U32), ("signal_profile", U32), ("source_pts", Time), ("joc_error_known", U32),
        ("joc_error", U32), ("oamd_error_known", U32), ("oamd_error", U32),
        ("inspect_joc_source", PayloadLocation), ("inspect_oamd_source", PayloadLocation),
        ("eac3_extension_type_a", U32), ("output_gains", Array)]


class SignalView(C.Structure):
    _fields_ = OUT_HEADER + [("signal_id", U64), ("samples", C.POINTER(C.c_float)), ("sample_count", U32),
                             ("sample_stride", U32)]


P = C.c_void_p
# Function table entries in ooa_api_v1 order with the ABI minor that added each.
# Only the signatures used here are typed; the ABI 1.1 ones are required, later
# ones are available when the loaded library implements their ABI.
TABLE = [
    ("query_capability", (I32, P, P), 1), ("decoder_create", (I32, P, P), 1), ("decoder_destroy", (None, P), 1),
    ("decoder_push", (I32, P, P, P), 1), ("decoder_receive", (I32, P, P), 1), ("decoder_finish", (I32, P), 1),
    ("decoder_reset", (I32, P, U64), 1), ("decoder_pending_config", (I32, P, P), 1),
    ("decoder_accept_config", (I32, P, U64, U64), 1), ("decoder_diagnostic", (I32, P, P), 1),
    ("frame_create", None, 1), ("frame_retain", None, 1), ("frame_release", (None, P), 1),
    ("frame_info", (I32, P, P), 1), ("frame_signal", (I32, P, U32, P), 1), ("frame_element", (I32, P, U32, P), 1),
    ("frame_update", (I32, P, U32, P), 1), ("frame_blob", None, 1), ("renderer_create", None, 1),
    ("renderer_destroy", None, 1), ("renderer_process", None, 1), ("renderer_drain", None, 1),
    ("renderer_reset", None, 1), ("renderer_diagnostic", None, 1), ("frame_source", None, 1),
    ("frame_issue", None, 1), ("frame_control", None, 1), ("frame_gain", None, 1), ("renderer_speaker", None, 1),
    ("access_unit_probe", None, 2), ("iamf_presentations", None, 3), ("iamf_reader_create", None, 3),
    ("iamf_reader_destroy", None, 3), ("iamf_reader_push", None, 3), ("iamf_reader_receive", None, 3),
    ("iamf_reader_finish", None, 3), ("iamf_reader_reset", None, 3), ("iamf_reader_diagnostic", None, 3),
    ("iamf_frame", None, 3), ("iamf_element", None, 3), ("iamf_parameter", None, 3), ("iamf_subblock", None, 3),
    ("oar_create", None, 3), ("oar_info", None, 3), ("oar_channel", None, 3), ("renderer_drain_audio", None, 3),
    ("adm_reader_open", (I32, P, P, P, P), 4), ("adm_reader_destroy", (None, P), 4),
    ("adm_reader_read", (I32, P, U32, P, P), 4), ("adm_reader_seek", (I32, P, U64, U64, P), 4),
    ("adm_reader_position", (I32, P, P), 4), ("adm_reader_metadata", (I32, P, P), 4),
    ("adm_metadata_release", (None, P), 4), ("adm_metadata_info", (I32, P, P), 4),
    ("adm_programme", (I32, P, U64, P), 4), ("adm_binding", (I32, P, U64, P), 4),
    ("adm_binding_path", (I32, P, U64, U32, U64, P), 4), ("adm_direct_speaker", (I32, P, U32, P), 4),
    ("iamf_catalogue_create", None, 5), ("iamf_catalogue_release", None, 5), ("iamf_catalogue_info", None, 5),
    ("iamf_codec", None, 5), ("iamf_audio_element", None, 5), ("iamf_presentation", None, 5),
    ("iamf_sub_mix", None, 5), ("iamf_mix_element", None, 5), ("iamf_mix_layout", None, 5),
    ("iamf_mp4_open", None, 5), ("iamf_mp4_release", None, 5), ("iamf_mp4_info", None, 5),
    ("iamf_mp4_track", None, 5), ("iamf_mp4_sample", None, 5), ("iamf_mp4_edit", None, 5),
    ("iamf_mp4_locate", None, 5), ("adm_complementary_group", (I32, P, U64, P), 5),
    ("binaural_filters", None, 5), ("renderer_set_binaural_filters", None, 5), ("renderer_add_head_pose", None, 5),
    ("render_plan_create", (I32, P), 6), ("render_plan_destroy", (None, P), 6),
    ("renderer_prepare", (I32, P, P, P, P), 6), ("render_plan_execute", (I32, P, P, P), 6),
    ("truehd_create", (I32, P, P), 7), ("truehd_destroy", (None, P), 7), ("truehd_push", (I32, P, P, U32, P, P), 7),
    ("truehd_finish", (I32, P, P), 7), ("truehd_reset", (I32, P, U64), 7), ("truehd_clone", (I32, P, U64, P), 7),
    ("truehd_diagnostic", (I32, P, P), 7),
    ("dts_create", (I32, P, P), 8), ("dts_destroy", (None, P), 8),
    ("dts_push", (I32, P, P, U32, P, P), 8), ("dts_finish", (I32, P, P), 8),
    ("dts_reset", (I32, P, U64, I64, U64), 8), ("dts_diagnostic", (I32, P, P), 8),
    ("dts_frame_info", (I32, P, P), 8),
    ("dts_clone", (I32, P, U64, P), 10), ("renderer_clone", (I32, P, U64, P), 10),
    ("dts_preroll", (I32, P, P, U32), 12), ("dts_ace_frame_info", (I32, P, P), 23),
    ("adm_serial_create", (I32, P, P, P), 50), ("adm_serial_destroy", (None, P), 50),
    ("adm_serial_push", (I32, P, P, U64, P, P), 50), ("adm_serial_read", (I32, P, P, U32, P, P), 50),
    ("adm_serial_remaining", (I32, P, P), 50), ("adm_serial_reset", (I32, P), 50),
    ("adm_serial_metadata", (I32, P, P), 50), ("adm_serial_change", (I32, P, U64, P, P), 50),
    ("adm_serial_chunk_element", (I32, P, U64, P), 50),
    ("adm_file_transports", (I32, P, P, P, P, P), 52),
    ("adm_reader_open_multi", (I32, P, U32, P, P, P), 53),
    ("adm_serial_read_multi", (I32, P, P, U32, U32, P, P), 53),
    ("adm_matrix_term", (I32, P, U64, U64, P), 54),
    ("adm_matrix_block", (I32, P, U64, U64, P), 55),
    ("adm_matrix_bus", (I32, P, U64, U64, P), 57),
    ("adm_matrix_bus_term", (I32, P, U64, U64, U64, P), 57),
    ("adm_matrix_bus_block", (I32, P, U64, U64, U64, P), 57),
    ("adm_serial_write", (I32, P, P, U32, P, P), 60),
    ("adm_serial_write_multi", (I32, P, P, U32, U32, P, P), 60),
    ("adm_serial_pull", (I32, P, U32, P, P, P), 60),
    ("adm_serial_finish", (I32, P, P), 60),
    ("ac4_create", (I32, P, P), 61), ("ac4_destroy", (None, P), 61),
    ("ac4_push", (I32, P, P, U32, P, P), 61), ("ac4_finish", (I32, P, P), 61),
    ("ac4_reset", (I32, P, U64), 61), ("ac4_diagnostic", (I32, P, P), 61),
    ("mpegh_create", (I32, P, P), 63), ("mpegh_destroy", (None, P), 63),
    ("mpegh_push", (I32, P, P, U32, P, P), 63), ("mpegh_finish", (I32, P, P), 63),
    ("mpegh_reset", (I32, P, U64), 63), ("mpegh_diagnostic", (I32, P, P), 63),
    ("mpegh_interaction", (I32, P, P), 77), ("mpegh_select", (I32, P, P), 77),
    ("ac4_point_gains", (I32, U32, P, P, P, U32), 80),
    ("ac4_divergence_gains", (I32, U32, P, P, F64, P, U32), 82),
    ("ac4_playback_create", (I32, Array, P), 86), ("ac4_playback_destroy", (None, P), 86),
    ("ac4_playback_push", (I32, P, P, U32, P, P), 86), ("ac4_playback_finish", (I32, P, P), 86),
    ("ac4_playback_reset", (I32, P, U64), 86), ("ac4_playback_diagnostic", (I32, P, P), 86),
    ("ac4_playback_select", (I32, P, U32), 86),
    ("ac4_width_gains", (I32, U32, P, P, F64, P, P, U32), 90),
    ("ac4_anchor_gains", (I32, U32, P, P, F64, P, P, P, P, U32), 91),
    ("dts_uhd_find_sync", (I32, P, U32, U32, P), 99),
    ("dts_uhd_recover_sync", (I32, P, U32, U32, U32, P), 100),
    ("truehd_feed_create", (I32, P, P), 104),
    ("truehd_feed_destroy", (None, P), 104),
    ("truehd_feed_initialize", (I32, P, P, U32, U32, P), 104),
    ("truehd_feed_schedule", (I32, P, U64, U32), 104),
    ("truehd_feed_finish", (I32, P), 104),
    ("truehd_feed_next_request", (I32, P, P), 104),
    ("truehd_feed_deliver", (I32, P, U64, P, U32, U32), 104),
    ("truehd_feed_fail", (I32, P, U64), 104),
    ("truehd_feed_cancel", (I32, P, U64), 104),
    ("truehd_feed_drop_from", (I32, P, U64), 104),
    ("truehd_feed_next_unit", (I32, P, P), 104),
    ("truehd_feed_info", (I32, P, P), 104),
    ("truehd_add_head_pose", (I32, P, P), 106),
    ("ac4_slot_gains", (I32, U32, P, U32, U32, P, U32), 109),
    ("adm_serial_set_object_controls", (I32, P, P, U32, P), 117),
    ("oar_set_speaker_target", None, 119), ("query_frame_render", (I32, P, P, P), 135)]


class Table(C.Structure):
    _fields_ = OUT_HEADER + [("abi_major", U32), ("abi_minor", U32), ("reserved", U32)] + [
        (name, P) for name, _, _ in TABLE]


REQUIRED = [name for name, signature, minor in TABLE if signature and minor <= ABI_MINOR]
MINORS = {name: minor for name, _, minor in TABLE}


def unsigned(name: str, value, bits: int) -> int:
    """Checks an integer against its C type so ctypes never truncates it."""
    if not isinstance(value, int) or isinstance(value, bool):
        raise TypeError(f"{name} must be an integer")
    if not 0 <= value < (1 << bits):
        raise ValueError(f"{name} must be in 0..{(1 << bits) - 1}")
    return value


def signed(name: str, value, bits: int) -> int:
    if not isinstance(value, int) or isinstance(value, bool):
        raise TypeError(f"{name} must be an integer")
    limit = 1 << (bits - 1)
    if not -limit <= value < limit:
        raise ValueError(f"{name} must fit int{bits}")
    return value


def sized(kind):
    value = kind()
    value.struct_size = C.sizeof(kind)
    return value


class Error(RuntimeError):
    """A libooa call failed. diagnostic holds the decoder's report when one exists."""

    def __init__(self, operation: str, status: int, diagnostic: dict | None = None):
        self.operation, self.status, self.diagnostic = operation, status, diagnostic
        name = STATUS_NAMES.get(status, str(status))
        detail = ""
        if diagnostic:
            detail = f" at {diagnostic['stage']} stage"
            if diagnostic.get("message"):
                detail += f": {diagnostic['message']}"
        super().__init__(f"{operation} returned {name} ({status}){detail}")

    @property
    def status_name(self) -> str:
        return STATUS_NAMES.get(self.status, str(self.status))


class CapabilityError(Error):
    """The loaded library lacks a module that the operation requires."""

    def __init__(self, feature: str, *, recognized: bool = True):
        self.recognized = recognized
        message = (f"libooa was built without the {feature} module" if recognized else
                   f"the loaded libooa does not recognize the {feature} query")
        RuntimeError.__init__(self, message)
        self.operation, self.status, self.diagnostic, self.feature = "query_capability", -4, None, feature


class ClosedError(RuntimeError):
    pass


@dataclass(frozen=True)
class Speaker:
    role: int
    name: str
    custom_id: int
    position: tuple[float, float, float] | None  # azimuth, elevation, distance when known.


@dataclass(frozen=True)
class StreamConfig:
    config_id: int
    epoch: int  # The epoch accepted for this configuration.
    sample_rate: int
    programme: int  # Native independent programme ID (presentation_source_id).
    presentation_id: int
    speakers: tuple[Speaker, ...]
    signal_count: int
    access_unit: int
    source_byte_offset: int
    start_sample: int
    delay_samples: int
    tail_samples: int
    profile: int = 0  # The render profile the frames need: 0 scene, 1 native OAMD.


@dataclass(frozen=True)
class Frame:
    """PCM owned by Python: one array('f') per signal, in the configuration's speaker order."""
    config: StreamConfig
    epoch: int
    sample_rate: int
    start_sample: int  # Source sample clock of the first sample.
    signal_ids: tuple[int, ...]
    planes: tuple[array.array, ...] = field(repr=False)
    codec_valid: tuple[int | None, int | None]  # Frame-relative valid range; None = open edge.
    access_unit: int | None
    source_byte_offset: int | None
    filter_tail: bool

    @property
    def sample_count(self) -> int:
        return len(self.planes[0]) if self.planes else 0

    @property
    def speakers(self) -> tuple[Speaker, ...]:
        return self.config.speakers


def speaker(entry: SpeakerStruct) -> Speaker:
    name = ROLES[entry.role] if entry.role < len(ROLES) else "unknown"
    position = (entry.azimuth, entry.elevation, entry.distance) if entry.position_known else None
    return Speaker(entry.role, name, entry.custom_id, position)


class Library:
    """An explicitly loaded libooa. The wrapper needs the ABI 1.1 function table;
    abi holds the (major, minor) ABI that the loaded library implements."""

    def __init__(self, path: str | os.PathLike):
        self.path = Path(path)
        if not self.path.is_file():
            raise FileNotFoundError(f"libooa not found: {self.path}")
        # Keep optional modules beside the loaded core even after a working-directory change.
        absolute = self.path.absolute()
        self._directory = absolute.parent
        self._dll = C.CDLL(str(absolute))
        entry = self._dll.ooa_get_api
        entry.argtypes = [U32, U32, U32, P]
        entry.restype = I32
        table = sized(Table)
        status = entry(ABI_MAJOR, ABI_MINOR, C.sizeof(table), C.byref(table))
        if status != OK:
            raise Error("ooa_get_api", status)
        last = getattr(Table, REQUIRED[-1])
        if table.abi_major != ABI_MAJOR or table.abi_minor < ABI_MINOR or table.written_size < last.offset + last.size:
            raise Error("ooa_get_api", -10)
        self.abi = (table.abi_major, table.abi_minor)
        self._table = table
        self._calls = {}
        for name, signature, minor in TABLE:
            field = getattr(Table, name)
            if signature is None or table.abi_minor < minor or table.written_size < field.offset + field.size:
                continue
            pointer = getattr(table, name)
            if not pointer:
                raise Error("ooa_get_api", -10)
            restype, *argtypes = signature
            self._calls[name] = C.CFUNCTYPE(restype, *argtypes)(pointer)
        self.version = (self._query(0).library_version or b"").decode()

    @classmethod
    def from_prefix(cls, prefix: str | os.PathLike) -> "Library":
        """Loads the shared library of an installed SDK prefix."""
        prefix = Path(prefix)
        patterns = {"darwin": ["lib/libooa.dylib"], "win32": ["bin/ooa.dll", "bin/libooa.dll"]}.get(
            sys.platform, ["lib/libooa.so", "lib64/libooa.so"])
        if sys.platform.startswith("linux"):
            import sysconfig
            multiarch = sysconfig.get_config_var("MULTIARCH")
            if multiarch:
                patterns.extend([f"lib/{multiarch}/libooa.so", f"lib/{multiarch}/libooa.so.0"])
        for pattern in patterns:
            if (prefix / pattern).is_file():
                return cls(prefix / pattern)
        raise FileNotFoundError(f"no libooa under {prefix}")

    @cached_property
    def _file_io(self) -> _FileIO:
        from .io import _FileIO
        return _FileIO(self._directory, self._dll, self.abi)

    @property
    def io_abi(self) -> tuple[int, int]:
        """Load libooa_io beside this core and return the file component's ABI."""
        return self._file_io.abi

    def probe(self, path: str | os.PathLike, *, stream: int | None = None,
              programme: int | None = None) -> FileInfo:
        """List audio streams by container index, using the optional libooa_io."""
        return self._file_io.probe(path, stream, programme)

    def open(self, path: str | os.PathLike, *, layout: str | Sequence[Speaker], stream: int | None = None,
             programme: int | None = None, index_path: str | os.PathLike | None = None,
             native_rates: bool = False, evolution_clock: str | None = None,
             assume_au_offset: bool = False, segment: int | str | None = None,
             external_filters: tuple[Sequence[float], Sequence[float]] | None = None,
             binaural_sample_rate: int | None = None, native_profile: str | None = None) -> PcmCursor:
        """Open a worker-serial PCM cursor for one programme and output layout.
        native_profile selects the OAMD algorithm for JOC or TrueHD, including
        the virtual speakers used for binaural playback (file ABI 1.8).
        An ordered speaker sequence selects polar rendering (libooa_io ABI 1.3).
        For TrueHD, the default and programme=3 select the fourth presentation.
        Pass index_path to persist a TrueHD seek index (libooa_io ABI 1.1).
        For Matroska TrueHD, pass a zero-based segment number or "all" to
        concatenate the audible ranges (file ABI 1.6). None keeps a continuous clock.
        native_rates=True enables TrueHD 96 kHz speaker output (file ABI 1.4, core
        ABI 1.111) or 96 kHz input for 48 kHz binaural output (file ABI 1.5, core
        ABI 1.114). External binaural filters and their sample rate require file
        ABI 1.7 and core ABI 1.134. A 96000 Hz bank takes 96 kHz input at its
        original rate. Filter format, evolution_clock and assume_au_offset
        follow truehd_reader()."""
        from .io import PcmCursor
        return PcmCursor(self._file_io, path, layout, stream, programme, index_path,
                         native_rates, evolution_clock, assume_au_offset, segment, external_filters,
                         binaural_sample_rate, native_profile)

    def render_file(self, src: str | os.PathLike, dst: str | os.PathLike, *, layout: str | Sequence[Speaker],
                    stream: int | None = None, programme: int | None = None, start_sample: int = 0,
                    frame_count: int | None = None, index_path: str | os.PathLike | None = None,
                    native_rates: bool = False, evolution_clock: str | None = None,
                    assume_au_offset: bool = False, segment: int | str | None = None,
                    external_filters: tuple[Sequence[float], Sequence[float]] | None = None,
                    binaural_sample_rate: int | None = None, native_profile: str | None = None) -> RenderedFile:
        """Export a range of the output timeline to a new float32 WAVE file.
        Programme selection, native_profile, timing, filters, segment and index_path follow open().
        start_sample and frame_count use the output sample rate."""
        return self._file_io.render_file(src, dst, layout, stream, programme, start_sample, frame_count, index_path,
                                         native_rates, evolution_clock, assume_au_offset, segment, external_filters,
                                         binaural_sample_rate, native_profile)

    def ac4_mix(self, path: str | os.PathLike, *, stream: int | None = None,
                presentation_index: int | None = None, presentation_id: int | None = None,
                mode: str = "combined", associated_gain_db: float = 0.0,
                switches: Iterable[tuple[int, str]] = (), preroll: int = 0, movie_time: bool = False,
                on_block: Callable[[FilePcm], bool | None] | None = None) -> FilePcm | None:
        """Mix AC-4 main and associated audio through libooa_io 1.2.
        Modes are combined, main and associated. Switches apply in transmission AU order.
        Return all PCM, or deliver owned blocks to on_block and return None.
        Returning False from on_block raises ooa.Error with status_name 'cancelled'."""
        return self._file_io.ac4_mix(path, stream, presentation_index, presentation_id, mode,
                                     associated_gain_db, switches, preroll, movie_time, on_block)

    def dts_mix(self, path: str | os.PathLike, *, stream: int | None = None, presentation: int = 0,
                external_path: str | os.PathLike | None = None, external_presentation: int = 0,
                drc_percent: int = 100, preroll: int = 0,
                on_block: Callable[[FilePcm], bool | None] | None = None) -> FilePcm | None:
        """Mix a DTS ExSS programme and an optional external programme through libooa_io 1.2.
        Preroll counts main access units. PCM delivery and cancellation follow ac4_mix()."""
        return self._file_io.dts_mix(path, stream, presentation, external_path, external_presentation,
                                     drc_percent, preroll, on_block)

    def dts_branch(self, path: str | os.PathLike, *, branches: Iterable[tuple[int | str, int | str]],
                   layout: str, presentation: int = 0, profile: str = "native_auto_v1",
                   adapt_bed: bool = False, start_at_xll: bool = False,
                   on_block: Callable[[FilePcm], bool | None] | None = None) -> FilePcm | None:
        """Render a .dtshd path of half-open BRANCHPT intervals through libooa_io 1.2.
        Use entry indices, 'start' or 'end'. PCM delivery and cancellation follow ac4_mix()."""
        return self._file_io.dts_branch(path, branches, layout, presentation, profile,
                                        adapt_bed, start_at_xll, on_block)

    def _entry(self, name: str):
        entry = self._calls.get(name)
        if entry is None:  # The loaded library predates the entry's ABI.
            raise Error(name, -10)
        return entry

    def call(self, name: str, *args):
        return self._entry(name)(*args)

    def call_typed(self, name: str, signature, *args):
        """Calls a table entry with the given (restype, *argtypes); abi_mismatch when
        the loaded library predates the entry."""
        entry = self._calls.get(name)
        if entry is None:
            field = getattr(Table, name)
            pointer = getattr(self._table, name)
            if self.abi[1] < MINORS[name] or self._table.written_size < field.offset + field.size or not pointer:
                raise Error(name, -10)
            restype, *argtypes = signature
            entry = self._calls[name] = C.CFUNCTYPE(restype, *argtypes)(pointer)
        return entry(*args)

    def _query(self, feature: int, profile: int | None = None, *, required_flags: int = 0) -> CapabilityInfo:
        query, info = sized(CapabilityQuery), sized(CapabilityInfo)
        query.feature = feature
        query.required_flags = required_flags
        if profile is not None:
            query.native_profile_known, query.native_profile = 1, profile
        status = self.call("query_capability", C.addressof(query), C.addressof(info))
        if status != OK:
            raise Error("query_capability", status)
        return info

    def _probe(self, feature: int, *, required_flags: int = 0) -> CapabilityInfo | None:
        minor = FEATURE_MINOR.get(FEATURES[feature], 0)
        if self.abi[1] < minor:
            return None
        try:
            return self._query(feature, required_flags=required_flags)
        except Error as error:
            if error.status == -4:  # Unknown feature or flag combination.
                return None
            raise

    def _capability(self, feature: int, *, required_flags: int = 0) -> CapabilityInfo:
        # Boolean gates for optional entry points require a positive answer.
        return self._probe(feature, required_flags=required_flags) or CapabilityInfo()

    def feature_support(self, name: str) -> bool | None:
        """True for available, False for disabled, None for a query unknown to the loaded library."""
        info = self._probe(FEATURES.index(name))
        return bool(info.supported) if info is not None else None

    def capabilities(self) -> dict[str, bool]:
        """Modules compiled into this binary, one entry per feature of its query."""
        return {name: bool(self._capability(index).supported) for index, name in enumerate(FEATURES)}

    def can_decode_iamf_headphone_layers(self) -> bool:
        """Select scalable layers per element for headphone playback (ABI 1.130)."""
        return self.abi >= (1, 130) and bool(self._capability(
            FEATURES.index("iamf_decode"), required_flags=IAMF_HEADPHONE_LAYERS).supported)

    def can_render_oar_external_filters(self) -> bool:
        """Use host-supplied ACN/SN3D ear filters with OarRenderer (ABI 1.131)."""
        return self.abi >= (1, 131) and bool(self._capability(
            FEATURES.index("oar_render"), required_flags=OAR_EXTERNAL_FILTERS).supported)

    def can_render_oar_extended_targets(self) -> bool:
        """Whether OarRenderer accepts the additional IAMF loudspeaker targets of ABI 1.119."""
        return self.abi >= (1, 119) and bool(self._capability(
            FEATURES.index("oar_render"), required_flags=OAR_EXTENDED_TARGETS).supported)

    def can_reuse_mpegh_oam(self) -> bool:
        """Whether dependent object AUs can reuse the previous OAM subframe schedule."""
        return self.abi >= (1, 112) and bool(self._capability(
            FEATURES.index("mpegh_fd_objects"), required_flags=MPEGH_FD_OAM_REUSE).supported)

    def can_reuse_mpegh_oam_preroll(self) -> bool:
        """Whether an independent AU can reuse matching OAM from one embedded preroll AU."""
        return self.abi >= (1, 125) and bool(self._capability(
            FEATURES.index("mpegh_fd_objects"), required_flags=MPEGH_FD_OAM_PREROLL).supported)

    def can_decode_mpegh_oam_groups(self) -> bool:
        """Whether multiple object groups can have independent OAM update periods."""
        return self.abi >= (1, 117) and bool(self._capability(
            FEATURES.index("mpegh_fd_objects"), required_flags=MPEGH_FD_OAM_GROUPS).supported)

    def can_decode_mpegh_oam_at_end(self) -> bool:
        """Whether dependent OAM fragments may update objects on the completion AU."""
        return self.abi >= (1, 123) and bool(self._capability(
            FEATURES.index("mpegh_fd_objects"), required_flags=MPEGH_FD_METADATA_AT_END).supported)

    def can_decode_mpegh_hoa_at_end(self) -> bool:
        """Whether fixed ambient HOA fragments may update gains on the completion AU."""
        return self.abi >= (1, 123) and bool(self._capability(
            FEATURES.index("mpegh_fd_hoa"), required_flags=MPEGH_FD_METADATA_AT_END).supported)

    def can_decode_mpegh_variable_hoa_at_end(self) -> bool:
        """Whether dependent HOA fragments can hold variable slot endpoints until completion."""
        return self.abi >= (1, 128) and bool(self._capability(
            FEATURES.index("mpegh_fd_hoa_variable"), required_flags=MPEGH_FD_METADATA_AT_END).supported)

    def can_decode_mpegh_fixed_spread_refresh(self) -> bool:
        """Whether absolute OAM updates can refresh fixed nonzero spread."""
        return self.abi >= (1, 122) and bool(self._capability(
            FEATURES.index("mpegh_fd_spread"), required_flags=MPEGH_FD_FIXED_SPREAD_REFRESH).supported)

    def can_decode_mpegh_spread_priority(self) -> bool:
        """Whether three-axis absolute OAM updates can carry dynamic priorities."""
        return self.abi >= (1, 121) and bool(self._capability(
            FEATURES.index("mpegh_fd_spread"), required_flags=MPEGH_FD_OAM_PRIORITY).supported)

    def can_decode_mpegh_group_spread(self) -> bool:
        """Whether OAM groups can mix uniform and three-axis spread in one scene."""
        return self.abi >= (1, 118) and bool(self._capability(
            FEATURES.index("mpegh_fd_spread"), required_flags=MPEGH_FD_GROUP_SPREAD).supported)

    def can_decode_mpegh_downmix_eq(self) -> bool:
        """Whether a coded bed matrix can apply frequency-dependent input EQ."""
        return self.abi >= (1, 120) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed_downmix"), required_flags=MPEGH_FD_DOWNMIX_EQ).supported)

    def can_decode_mpegh_active_downmix(self) -> bool:
        """Accept authored active speaker-bed matrices (ABI 1.124)."""
        return self.abi >= (1, 124) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed_downmix"), required_flags=MPEGH_FD_ACTIVE_DOWNMIX).supported)

    def can_decode_mpegh_bed_hoa(self) -> bool:
        """Decode discrete speaker groups followed by one HOA group (ABI 1.131)."""
        return self.abi >= (1, 131) and bool(self._capability(
            FEATURES.index("mpegh_fd_hoa"), required_flags=MPEGH_FD_BED).supported)

    def can_decode_mpegh_mae_hoa(self) -> bool:
        """Apply MAE group selection and gain to an HOA field (ABI 1.133)."""
        return self.abi >= (1, 133) and bool(self._capability(
            FEATURES.index("mpegh_fd_hoa"), required_flags=MPEGH_FD_MAE).supported)

    def can_decode_mpegh_object_hoa(self) -> bool:
        """Decode dry objects and an HOA field, with optional speakers (ABI 1.132)."""
        return self.abi >= (1, 132) and bool(self._capability(
            FEATURES.index("mpegh_fd_hoa"), required_flags=MPEGH_FD_OBJECTS).supported)

    def can_decode_mpegh_bed_groups(self) -> bool:
        """Decode multiple channel groups with distinct speakers (ABI 1.129)."""
        return self.abi >= (1, 129) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed"), required_flags=MPEGH_FD_BED_GROUPS).supported)

    def can_decode_mpegh_object_bed_groups(self) -> bool:
        """Decode multiple channel groups before object signals (ABI 1.129)."""
        return self.abi >= (1, 129) and bool(self._capability(
            FEATURES.index("mpegh_fd_objects"), required_flags=MPEGH_FD_BED_GROUPS).supported)

    def can_decode_mpegh_mae_downmix_matrix(self) -> bool:
        """Apply MAE source controls before a coded bed downmix (ABI 1.130)."""
        return self.abi >= (1, 130) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed_downmix"), required_flags=MPEGH_FD_MAE).supported)

    def can_decode_mpegh_group_downmix(self) -> bool:
        """Decode an authored downmix from multiple channel groups (ABI 1.127)."""
        return self.abi >= (1, 127) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed_downmix"), required_flags=MPEGH_FD_GROUP_DOWNMIX).supported)

    def can_decode_mpegh_oam_priority(self) -> bool:
        """Whether the MPEG-H FD object reader accepts dynamic priority while retaining all objects."""
        return self.abi >= (1, 115) and bool(self._capability(
            FEATURES.index("mpegh_fd_objects"), required_flags=MPEGH_FD_OAM_PRIORITY).supported)

    def can_decode_mpegh_bed_22_2(self) -> bool:
        """Return whether a plain MPEG-H bed reader can deliver CICP 13 in 24-channel order."""
        return self.abi >= (1, 111) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed"), required_flags=MPEGH_FD_BED_22_2).supported)

    def can_decode_mpegh_bed_22_2_indexed(self) -> bool:
        """Whether a 22.2 source can use an explicit list of CICP speaker indices."""
        return self.abi >= (1, 113) and bool(self._capability(
            FEATURES.index("mpegh_fd_bed"), required_flags=MPEGH_FD_BED_22_2_INDEXED).supported)

    def can_decode_mpegh_fd_baseline(self) -> bool:
        """Whether the library reads the 48 kHz Baseline Levels 1-4 FD subset."""
        return self.abi >= (1, 126) and bool(self._capability(
            FEATURES.index("mpegh_fd"), required_flags=MPEGH_FD_BASELINE).supported)

    def can_decode_mpegh_fd_with_earcons(self) -> bool:
        """Whether the FD reader can decode the MHAS main programme alongside label 2049 earcons."""
        return self.abi >= (1, 113) and bool(self._capability(
            FEATURES.index("mpegh_fd"), required_flags=MPEGH_FD_EARCON).supported)

    def _dts_capability(self, minor: int, flag: int) -> bool:
        return self.abi >= (1, minor) and bool(self._capability(
            FEATURES.index("dts_decode"), required_flags=flag).supported)

    def can_decode_dts_mode1(self) -> bool:
        """Whether this library supports the experimental hd_mode1_v1 presentation."""
        return self._dts_capability(13, DTS_MODE1_SCENE)

    def can_decode_dts_hd_objects(self) -> bool:
        """Whether this library supports the experimental hd_objects_v1 presentation."""
        return self._dts_capability(14, DTS_HD_OBJECT_SCENE)

    def can_decode_dts_hd_expanded_sources(self) -> bool:
        """Whether hd_objects_v1 can expand LCR sources and decode mixed D4 points."""
        return self._dts_capability(15, DTS_HD_EXPANDED_SOURCES)

    def can_decode_dts_native_core(self) -> bool:
        """Whether native Core, Core-backed XLL, fixed-height and HD object readers are available."""
        return self._dts_capability(17, DTS_NATIVE_CORE)

    def can_decode_dts_native_auto(self) -> bool:
        """Whether native_auto_v1 can select a channel decoder from the first AU."""
        return self._dts_capability(101, DTS_NATIVE_AUTO)

    def can_clone_dts_native_auto(self) -> bool:
        """Whether native_auto_v1 can snapshot detection and decoder history."""
        return "dts_clone" in self._calls and self._dts_capability(101, DTS_NATIVE_AUTO | SCENE_CLONEABLE)

    def can_decode_dts_native_dual_mono(self) -> bool:
        """Whether a native reader can select programme A or B from AMODE 1."""
        return self._dts_capability(41, DTS_NATIVE_CORE)

    def can_decode_dts_native_core_termination(self) -> bool:
        """Whether native Core supports partial groups and alignment at the end of a sequence."""
        return self._dts_capability(41, DTS_NATIVE_CORE)

    def can_decode_dts_native_xll(self) -> bool:
        """Whether native_xll_v1 decodes an independent XLL bed without a Core stream."""
        return self._dts_capability(25, DTS_NATIVE_XLL)

    def can_decode_dts_native_xll_core_double_rate(self) -> bool:
        """Whether Annex D.9 synthesis is available for double-rate XLL Core references."""
        return self._dts_capability(96, DTS_NATIVE_XLL_CORE_DOUBLE_RATE)

    def can_clone_dts_native_xll(self) -> bool:
        """Whether native_xll_v1 can snapshot buffered audio and stream transitions."""
        return "dts_clone" in self._calls and self._dts_capability(25, DTS_NATIVE_XLL | SCENE_CLONEABLE)

    def can_decode_dts_native_vq(self) -> bool:
        """Whether native Core decoding includes ADPCM and high-frequency vector quantization."""
        return self._dts_capability(18, DTS_NATIVE_VQ)

    def can_decode_dts_native_x96(self) -> bool:
        """Whether native_96_24_v1 can decode the Core X96 extension."""
        return self._dts_capability(19, DTS_NATIVE_X96)

    def can_decode_dts_native_xch(self) -> bool:
        """Whether native_es_v1 can decode the Core XCh extension."""
        return self._dts_capability(19, DTS_NATIVE_XCH)

    def can_decode_dts_native_hra(self) -> bool:
        """Whether native_hra_v1 can decode DTS-HD High Resolution Audio beds."""
        return self._dts_capability(20, DTS_NATIVE_HRA)

    def can_decode_dts_native_express(self) -> bool:
        """Whether native_express_v1 can decode DTS Express (LBR) channel beds."""
        return self._dts_capability(21, DTS_NATIVE_EXPRESS)

    def can_override_dts_express_lfe_bits(self) -> bool:
        """Whether native_express_v1 accepts a known LFE ADPCM predictor width."""
        return self._dts_capability(128, DTS_NATIVE_EXPRESS)

    def can_decode_dts_native_express_stereo(self) -> bool:
        """Whether the reader can select an embedded LBR stereo mix."""
        return self._dts_capability(40, DTS_NATIVE_EXPRESS)

    def can_select_dts_express_presentation(self) -> bool:
        """Whether native_express_v1 can select an ExSS presentation by index."""
        return self._dts_capability(24, DTS_SELECT_EXPRESS_PRESENTATION)

    def can_select_dts_exss_presentation(self) -> bool:
        """Whether ExSS 0 selection is available. Query the native decoder separately."""
        return self.abi >= (1, 42) and (self.can_decode_dts_native_xll() or self.can_decode_dts_native_core()
                                       or self.can_decode_dts_native_express())

    def can_decode_dts_native_exss_mix(self) -> bool:
        """Whether native_exss_mix_v1 can mix the assets of a selected ExSS 0 programme."""
        return self._dts_capability(43, DTS_NATIVE_CORE)

    def can_set_dts_exss_mix_drc(self) -> bool:
        """Whether the native ExSS mixer accepts a pre-mix DRC percentage."""
        return self._dts_capability(44, DTS_NATIVE_CORE)

    def can_decode_dts_exss_mix_xll(self) -> bool:
        """Whether the native ExSS mixer can buffer delayed XLL assets."""
        return self._dts_capability(45, DTS_NATIVE_CORE)

    def can_decode_dts_exss_core_span(self) -> bool:
        """Whether native Core readers can reassemble a frame spanning several ExSS AUs."""
        return self._dts_capability(46, DTS_NATIVE_CORE)

    def can_decode_dts_exss_core_alignment(self) -> bool:
        """Whether split Core frames can drive XLL, mixed assets and available HRA decoders."""
        return self._dts_capability(47, DTS_NATIVE_CORE)

    def can_decode_dts_exss_core_spatial(self) -> bool:
        """Whether split Core frames can feed native HD objects and fixed heights."""
        return self._dts_capability(48, DTS_NATIVE_CORE)

    def can_decode_dts_exss_mix_resample(self) -> bool:
        """Whether the native ExSS mixer can resample supplementary assets.

        ABI 1.49 covers 48/96 kHz, 1.50 adds 44.1/88.2 kHz and 1.94
        supports all combinations within one family (kHz):
        8/16/32/64/128, 22.05/44.1/88.2/176.4 or 12/24/48/96/192.
        An external primary Core also permits 11.025 kHz output.
        """
        return self._dts_capability(49, DTS_NATIVE_CORE)

    def _dts_uhd_capability(self, minor: int, flag: int) -> bool:
        return self.abi >= (1, minor) and bool(self._capability(
            FEATURES.index("dts_uhd_objects"), required_flags=flag).supported)

    def can_select_dts_uhd_presentation(self) -> bool:
        """Whether uhd_objects accepts an ordinal among selectable audio presentations."""
        return self._dts_uhd_capability(28, DTS_SELECT_UHD_PRESENTATION)

    def can_decode_dts_uhd_hoa(self) -> bool:
        """Whether uhd_objects can deliver type 4 Ambisonic elements in ACN/SN3D form."""
        return self._dts_uhd_capability(30, DTS_UHD_HOA)

    def can_select_dts_uhd_bed_mask_order(self) -> bool:
        """Whether uhd_objects accepts the channel-mask order convention for type 0 beds."""
        return self._dts_uhd_capability(31, DTS_UHD_BED_MASK_ORDER)

    def can_decode_dts_uhd_rem(self) -> bool:
        """Whether uhd_objects can deliver rendering exception matrices as layout mixes."""
        return self._dts_uhd_capability(31, DTS_UHD_REM)

    def can_decode_dts_uhd_rem_smoothing(self) -> bool:
        """Whether uhd_objects accepts explicit nonzero smoothing for rendering exceptions."""
        return self._dts_uhd_capability(32, LAYOUT_MIX_SMOOTHING)

    def can_decode_dts_uhd_point_rem(self) -> bool:
        """Whether uhd_objects can deliver rendering exceptions for type 6 and 7 points."""
        return self._dts_uhd_capability(33, POINT_LAYOUT_MIXES)

    def can_decode_dts_uhd_point_controls(self) -> bool:
        """Whether uhd_objects delivers point snapping, speaker exclusions and spread."""
        return self._dts_uhd_capability(34, 0)

    def can_decode_dts_uhd_point_geometry(self) -> bool:
        """Whether uhd_objects delivers point reference screens and radial intervals."""
        return self._dts_uhd_capability(35, 0)

    def can_decode_dts_uhd_object_metadata(self) -> bool:
        """Whether uhd_objects reports authored object loudness and interaction limits."""
        return self._dts_uhd_capability(36, 0)

    def can_adjust_dts_uhd_objects(self) -> bool:
        """Whether dts_reader accepts user adjustments for interactive UHD objects."""
        return self._dts_uhd_capability(36, 0)

    def can_decode_dts_uhd_static_metadata(self) -> bool:
        """Whether uhd_objects reports distributed loudness and DRC metadata for presentations."""
        return self._dts_uhd_capability(37, 0)

    def can_decode_dts_uhd_pbr(self) -> bool:
        """Whether uhd_objects buffers peak-bit-rate smoothed XLL payloads."""
        return self._dts_uhd_capability(39, 0)

    def _dts_uhd_modes(self, minor: int, choices: dict[str, int], mode: str | None) -> bool:
        if mode is not None and mode not in choices:
            raise ValueError(f"mode must be {' or '.join(choices)}")
        flags = choices.values() if mode is None else (choices[mode],)
        return all(self._dts_uhd_capability(minor, flag) for flag in flags)

    def can_select_dts_uhd_source_index(self, mode: str | None = None) -> bool:
        """Query a type 7 index convention, or both when mode is omitted."""
        return self._dts_uhd_modes(26, DTS_UHD_SOURCE_INDICES, mode)

    def can_select_dts_uhd_new_points(self, mode: str | None = None) -> bool:
        """Query an initialization convention for new type 7 points, or both when omitted."""
        return self._dts_uhd_modes(29, DTS_UHD_NEW_POINTS, mode)

    def can_select_dts_uhd_presentation_scale(self, mode: str | None = None) -> bool:
        """Query an explicit presentation scale mapping, or both when mode is omitted."""
        return self._dts_uhd_modes(27, DTS_UHD_SCALES, mode)

    def _scene_capability(self, feature: str, minor: int, flag: int) -> bool:
        if feature not in ("scene_render", "scene_binaural"):
            raise ValueError("feature must be scene_render or scene_binaural")
        return self.abi >= (1, minor) and bool(self._capability(FEATURES.index(feature), required_flags=flag).supported)

    def can_render_output_gains(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer applies the frame's layout-dependent gain."""
        return self._scene_capability(feature, 27, FRAME_OUTPUT_GAINS)

    def can_render_layout_mixes(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer can apply per-element layout-specific mixes."""
        return self._scene_capability(feature, 31, FRAME_LAYOUT_MIXES)

    def can_render_layout_mix_smoothing(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer can smooth per-signal, per-speaker mix coefficients."""
        return self._scene_capability(feature, 32, LAYOUT_MIX_SMOOTHING)

    def can_render_point_layout_mixes(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer can replace physical point panning with layout mixes."""
        return self._scene_capability(feature, 33, POINT_LAYOUT_MIXES)

    def can_render_point_controls(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer applies the spatial controls of physical points."""
        return self._scene_capability(feature, 34, 0)

    def can_render_point_geometry(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer applies reference screen and radius geometry to points."""
        return self._scene_capability(feature, 35, 0)

    def can_render_hoa_nfc(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer accepts a playback distance for HOA near-field compensation."""
        return self._scene_capability(feature, 54, 0)

    def can_render_adm_allocentric(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer offers allocentric panning of Cartesian ADM objects."""
        return self._scene_capability(feature, 56, 0)

    def can_render_adm_allocentric_direct(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer offers Cartesian routing of ADM DirectSpeakers."""
        return self._scene_capability(feature, 57, 0)

    def can_render_psr_5_1(self) -> bool:
        """Whether the standard 5.1 scene layout offers PSR panning for physical points."""
        return self._scene_capability("scene_render", 54, 0)

    def can_render_psr_auto(self) -> bool:
        """Whether the scene renderer offers PSR panning for 7.1, 5.1.4 and 7.1.4."""
        return self._scene_capability("scene_render", 55, 0)

    def ac4_direct_object_substreams(self) -> str:
        """Return "unavailable" without AC-4 direct objects, "single" for
        direct-object builds before ABI 1.103, or "multiple" for libraries
        advertising several substreams per group. Full-band signals follow
        declaration order.
        With ac4_direct_lfe, "multiple" allows one LFE in any substream."""
        if not self.feature_support("ac4_direct_objects"):
            return "unavailable"
        return "multiple" if self.feature_support("ac4_direct_substreams") else "single"

    def can_decode_ac4_main_dual_lfe(self) -> bool:
        """Whether an AC-4 main programme can carry a dual-LFE direct bed."""
        return self.abi >= (1, 135) and bool(self._capability(
            FEATURES.index("ac4_ajoc_main"), required_flags=AC4_DIRECT_DUAL_LFE).supported)

    def can_decode_ac4_direct_dual_lfe(self) -> bool:
        """Whether direct AC-4 beds can deliver LFE and LFE2 with separate signal identities."""
        return self.abi >= (1, 115) and bool(self._capability(
            FEATURES.index("ac4_direct_lfe"), required_flags=AC4_DIRECT_DUAL_LFE).supported)

    def can_decode_ac4_oamd_warp(self) -> bool:
        """Return support for in-room AC-4 OAMD Y scaling with trim disabled."""
        return self.abi >= (1, 123) and bool(self._capability(
            FEATURES.index("ac4_oamd"), required_flags=AC4_OAMD_WARP).supported)

    def can_decode_ac4_oamd_trim(self) -> bool:
        """Apply layout-independent OAMD surround and height trim (ABI 1.124)."""
        return self.abi >= (1, 124) and bool(self._capability(
            FEATURES.index("ac4_oamd"), required_flags=AC4_OAMD_TRIM).supported)

    def can_decode_ac4_oamd_layout_trim(self) -> bool:
        """Apply default and custom AC-4 trim for a named speaker layout (ABI 1.125)."""
        return self.abi >= (1, 125) and bool(self._capability(
            FEATURES.index("ac4_oamd"), required_flags=AC4_OAMD_LAYOUT_TRIM).supported)

    def can_decode_ac4_oamd_balance(self) -> bool:
        """Bind front/back balance using the OOA room-v1 rule (ABI 1.130)."""
        return self.abi >= (1, 130) and bool(self._capability(
            FEATURES.index("ac4_oamd"), required_flags=AC4_OAMD_BALANCE).supported)

    def can_decode_ac4_oamd_screen_trim(self) -> bool:
        """Evaluate layout trim using the playback screen (ABI 1.129)."""
        return self.abi >= (1, 129) and bool(self._capability(
            FEATURES.index("ac4_oamd"), required_flags=AC4_OAMD_SCREEN_TRIM).supported)

    def can_decode_ac4_oamd_snap_trim(self) -> bool:
        """Apply AC-4 trim at the snapped speaker position (ABI 1.127)."""
        return self.abi >= (1, 127) and bool(self._capability(
            FEATURES.index("ac4_oamd"), required_flags=AC4_OAMD_LAYOUT_TRIM | AC4_BIND_ZONES).supported)

    def can_decode_ac4_direct_wide_objects(self) -> bool:
        """Whether bound direct AC-4 groups can deliver up to 30 full-band signals."""
        return self.abi >= (1, 119) and bool(self._capability(
            FEATURES.index("ac4_direct_slots"), required_flags=AC4_WIDE_OBJECTS).supported)

    def can_decode_ac4_ajoc_wide_objects(self) -> bool:
        """Whether Full A-JOC reconstruction can deliver up to 30 full-band signals."""
        return self.abi >= (1, 119) and bool(self._capability(
            FEATURES.index("ac4_ajoc_slots"), required_flags=AC4_WIDE_OBJECTS).supported)

    def can_render_psr_extent(self) -> bool:
        """Whether PSR panning handles near-field points and spread."""
        return self._scene_capability("scene_render", 56, 0)

    def can_render_dts_uhd_playback(self, feature: str = "scene_render") -> bool:
        """Whether the scene renderer accepts the ooa_dts_uhd_v1 playback policy."""
        return self._scene_capability(feature, 38, 0) and self._dts_uhd_capability(38, 0)

    def can_decode_dts_native_ace(self) -> bool:
        """Whether native_ace_v1 can deliver DTS-UHD ACE PCM and its channel binding."""
        return "dts_ace_frame_info" in self._calls and self._dts_capability(23, DTS_NATIVE_ACE)

    def can_decode_dts_native_ace_channel_mask(self) -> bool:
        """Whether native_ace_v1 can check a udts Table B-5 mask at every sync AU."""
        return self.abi >= (1, 81) and self.can_decode_dts_native_ace()

    def can_decode_dts_native_ace_partial_order(self) -> bool:
        """Whether native_ace_v1 accepts unknown slots in ace_source_order."""
        return self.abi >= (1, 95) and self.can_decode_dts_native_ace()

    def can_decode_dts_native_ace_envelope_v1(self) -> bool:
        """Whether the ACE reader can select the envelope_v1 spectral profile."""
        return "dts_ace_frame_info" in self._calls and self._dts_capability(98, DTS_NATIVE_ACE | DTS_ACE_ENVELOPE_V1)

    def can_decode_dts_native_ace_rem(self) -> bool:
        """Whether ACE can bind rendering exception rows in declared mask order."""
        return "dts_ace_frame_info" in self._calls and self._dts_capability(67, DTS_NATIVE_ACE | DTS_UHD_REM)

    def can_clone_dts_native_ace(self) -> bool:
        """Whether the ACE reader can snapshot its history and pending access unit."""
        return "dts_ace_frame_info" in self._calls and self._dts_capability(23, DTS_NATIVE_ACE | SCENE_CLONEABLE)

    def can_clone_dts_native_core(self) -> bool:
        """Whether the native Core backend can snapshot its supported presentations."""
        return "dts_clone" in self._calls and self._dts_capability(18, DTS_NATIVE_CORE | SCENE_CLONEABLE)

    def can_adapt_scene_bed(self) -> bool:
        """Whether the scene renderer can adapt a channel bed to another speaker layout."""
        return self.abi >= (1, 22) and bool(self._capability(
            FEATURES.index("scene_render"), required_flags=SCENE_ADAPT_BED).supported)

    def can_read_adm_sxml(self) -> bool:
        """Whether the file reader decodes serial ADM in BW64 SXML."""
        return self.abi >= (1, 51) and bool(self._capability(FEATURES.index("adm_read")).supported)

    def can_read_adm_transports(self) -> bool:
        """Whether the file reader can list and select SXML transport mappings."""
        return self.abi >= (1, 52) and "adm_file_transports" in self._calls and self.can_read_adm_sxml()

    def can_read_adm_multi_transport(self) -> bool:
        """Whether file and serial readers can combine synchronised S-ADM transports."""
        return (self.abi >= (1, 53) and "adm_reader_open_multi" in self._calls
                and "adm_serial_read_multi" in self._calls and self.can_read_adm_serial())

    def can_read_adm_matrix(self) -> bool:
        """Whether the ADM reader exposes Direct Matrix bindings and their source coefficients."""
        return (self.abi >= (1, 54) and "adm_matrix_term" in self._calls
                and bool(self._capability(FEATURES.index("adm_read")).supported))

    def can_read_adm_matrix_timing(self) -> bool:
        """Whether the ADM reader exposes matrix blocks, gain endpoints and input delays."""
        return self.abi >= (1, 55) and "adm_matrix_block" in self._calls and self.can_read_adm_matrix()

    def can_read_adm_matrix_chain(self) -> bool:
        """Whether the ADM reader supports linked Encode and Decode Matrix packs."""
        return self.abi >= (1, 56) and self.can_read_adm_matrix_timing()

    def can_read_adm_matrix_dynamic(self) -> bool:
        """Whether the ADM reader supports timed Encode buses feeding a Decode Matrix."""
        return self.abi >= (1, 57) and "adm_matrix_bus_block" in self._calls and self.can_read_adm_matrix_chain()

    def can_read_adm_object_controls(self) -> bool:
        """Whether the ADM reader accepts per-object gain, mute and position settings."""
        return self.abi >= (1, 117) and bool(self._capability(
            FEATURES.index("adm_read"), required_flags=ADM_OBJECT_CONTROLS).supported)

    def can_read_adm_matrix_controls(self) -> bool:
        """Whether ADM readers accept half-turn phase shifts and named matrix variables."""
        return self.abi >= (1, 58) and self.can_read_adm_matrix_dynamic()

    def can_read_adm_matrix_fir(self) -> bool:
        """Whether ADM file readers can approximate matrix phase shifts with an FIR filter."""
        return self.abi >= (1, 59) and self.can_read_adm_matrix_controls()

    def can_read_adm_serial_fir(self) -> bool:
        """Whether buffered S-ADM input supports matrix phase shifts across intervals."""
        return self.abi >= (1, 60) and "adm_serial_finish" in self._calls and self.can_read_adm_multi_transport()

    def can_read_adm_xml_gzip(self) -> bool:
        """Whether compressed BXML and SXML payloads can be read."""
        return self.abi >= (1, 51) and bool(
            self._capability(FEATURES.index("adm_read"), required_flags=1).supported)

    def can_read_adm_serial(self) -> bool:
        """Whether the ADM reader accepts S-ADM documents and interleaved PCM."""
        # The final serial entry marks a complete prefix of the negotiated table.
        return self.abi >= (1, 50) and "adm_serial_chunk_element" in self._calls and bool(
            self._capability(FEATURES.index("adm_read")).supported)

    def can_clone(self, feature: str) -> bool:
        """Whether this library supports snapshots of the given reader or scene renderer."""
        if feature in ("dts_decode", "dts_uhd_objects"):
            entry = "dts_clone"
        elif feature in ("scene_render", "scene_binaural"):
            entry = "renderer_clone"
        else:
            raise ValueError("feature must be dts_decode, dts_uhd_objects, scene_render or scene_binaural")
        return entry in self._calls and bool(self._capability(FEATURES.index(feature),
                                                             required_flags=SCENE_CLONEABLE).supported)

    def can_clone_head_poses(self) -> bool:
        """Whether binaural scene snapshots can retain head motion and queued poses."""
        return "renderer_clone" in self._calls and self._scene_capability(
            "scene_binaural", 97, RENDER_CLONE_HEAD_POSES)

    def _truehd_96k(self, feature: str, flags: int) -> bool | None:
        minor = {"truehd_decode": 110, "truehd_render": 111, "truehd_binaural": 114}[feature]
        if self.abi < (1, minor):
            return None
        info = self._probe(FEATURES.index(feature), required_flags=flags)
        return bool(info.supported) if info is not None else None

    def can_render_truehd_external_filters(self) -> bool:
        """Use host-supplied TrueHD binaural filters at 48 or 96 kHz (ABI 1.134)."""
        return self.abi >= (1, 134) and bool(self._capability(
            FEATURES.index("truehd_binaural"), required_flags=TRUEHD_EXTERNAL_FILTERS).supported)

    def can_render_truehd_binaural_96k(self) -> bool:
        """Whether a 96 kHz fourth presentation can feed 48 kHz binaural output."""
        return bool(self._truehd_96k("truehd_binaural", TRUEHD_BINAURAL_96K))

    def can_clone_truehd_head_poses(self) -> bool:
        """Whether a TrueHD binaural reader can clone its head motion and pending poses."""
        return "truehd_add_head_pose" in self._calls and bool(self._capability(
            FEATURES.index("truehd_binaural"), required_flags=TRUEHD_CLONE_HEAD_POSES).supported)

    def capability_report(self) -> dict:
        """The library's ABI, version, modules and native rendering algorithms:
        the same fields as `ooa capabilities` prints for this library."""
        entries = [self._probe(index) for index in range(len(FEATURES))]
        features = {name: info is not None and bool(info.supported) for name, info in zip(FEATURES, entries)}
        unrecognized = [name for name, info in zip(FEATURES, entries) if info is None]

        def profiles(index: int):
            default = entries[index]
            if default is None or not default.supported:
                return None, {}
            supported = {}
            for name, profile in NATIVE_RENDER_PROFILES.items():
                info = self._query(index, profile)
                if info.supported:
                    supported[name] = info.native_render_profile
            return (default.native_render_profile if default.native_render_profile_known else None), supported

        def truehd_rates(feature: str, flag: int):
            if not features[feature]:
                return []
            return [48000, 96000] if self._truehd_96k(feature, flag) else [48000]

        joc_rates = []
        if features["joc"]:
            joc = FEATURES.index("joc")
            if self.abi >= (1, 125) and self._capability(joc, required_flags=JOC_PHASE_HALF_RATES).supported:
                joc_rates.extend((16000, 22050, 24000))
            if self.abi >= (1, 116) and self._capability(joc, required_flags=JOC_PHASE_RATES).supported:
                joc_rates.extend((32000, 44100))
            joc_rates.append(48000)
        native, native_profiles = profiles(OAMD_RENDER)
        truehd, truehd_profiles = profiles(TRUEHD_RENDER)
        uhd = self.can_clone("dts_uhd_objects")
        return {"abi_major": self.abi[0], "abi_minor": self.abi[1], "library_version": self.version,
                "unrecognized_features": unrecognized,
                "joc_phase_rates": joc_rates,
                "iamf_headphone_layers": self.can_decode_iamf_headphone_layers(),
                "oar_external_filters": self.can_render_oar_external_filters(),
                "oar_extended_targets": self.can_render_oar_extended_targets(),
                "adm_serial_read": self.can_read_adm_serial(),
                "adm_sxml": self.can_read_adm_sxml(),
                "adm_transports": self.can_read_adm_transports(),
                "adm_multi_transport": self.can_read_adm_multi_transport(),
                "adm_matrix": self.can_read_adm_matrix(),
                "adm_matrix_timing": self.can_read_adm_matrix_timing(),
                "adm_matrix_chain": self.can_read_adm_matrix_chain(),
                "adm_matrix_dynamic": self.can_read_adm_matrix_dynamic(),
                "adm_object_controls": self.can_read_adm_object_controls(),
                "adm_matrix_controls": self.can_read_adm_matrix_controls(),
                "adm_matrix_fir": self.can_read_adm_matrix_fir(),
                "adm_serial_fir": self.can_read_adm_serial_fir(),
                "adm_xml_gzip": self.can_read_adm_xml_gzip(),
                "scene_adapt_bed": self.can_adapt_scene_bed(),
                "scene_binaural_pose_clone": self.can_clone_head_poses(),
                "hoa_nfc": self.can_render_hoa_nfc(),
                "hoa_nfc_binaural": self.can_render_hoa_nfc("scene_binaural"),
                "adm_allocentric": self.can_render_adm_allocentric(),
                "adm_allocentric_binaural": self.can_render_adm_allocentric("scene_binaural"),
                "adm_allocentric_direct": self.can_render_adm_allocentric_direct(),
                "adm_allocentric_direct_binaural": self.can_render_adm_allocentric_direct("scene_binaural"),
                "psr_5_1": self.can_render_psr_5_1(),
                "psr_auto": self.can_render_psr_auto(),
                "psr_extent": self.can_render_psr_extent(),
                "ac4_direct_object_substreams": self.ac4_direct_object_substreams(),
                "frame_render_query": "query_frame_render" in self._calls,
                "scene_custom_array": self.abi >= (1, 135) and self.can_adapt_scene_bed(),
                "ac4_main_dual_lfe": self.can_decode_ac4_main_dual_lfe(),
                "ac4_direct_dual_lfe": self.can_decode_ac4_direct_dual_lfe(),
                "ac4_oamd_warp": self.can_decode_ac4_oamd_warp(),
                "ac4_oamd_trim": self.can_decode_ac4_oamd_trim(),
                "ac4_oamd_layout_trim": self.can_decode_ac4_oamd_layout_trim(),
                "ac4_oamd_balance": self.can_decode_ac4_oamd_balance(),
                "ac4_oamd_screen_trim": self.can_decode_ac4_oamd_screen_trim(),
                "ac4_oamd_snap_trim": self.can_decode_ac4_oamd_snap_trim(),
                "ac4_direct_wide_objects": self.can_decode_ac4_direct_wide_objects(),
                "ac4_ajoc_wide_objects": self.can_decode_ac4_ajoc_wide_objects(),
                "dts_clone": self.can_clone("dts_decode"),
                "dts_hd_mode1_v1": self.can_decode_dts_mode1(),
                "dts_hd_objects_v1": self.can_decode_dts_hd_objects(),
                "dts_hd_expanded_sources": self.can_decode_dts_hd_expanded_sources(),
                "dts_native_core": self.can_decode_dts_native_core(),
                "dts_native_auto": self.can_decode_dts_native_auto(),
                "dts_native_auto_clone": self.can_clone_dts_native_auto(),
                "dts_native_dual_mono": self.can_decode_dts_native_dual_mono(),
                "dts_native_core_termination": self.can_decode_dts_native_core_termination(),
                "dts_native_xll": self.can_decode_dts_native_xll(),
                "dts_native_xll_core_double_rate": self.can_decode_dts_native_xll_core_double_rate(),
                "dts_native_xll_clone": self.can_clone_dts_native_xll(),
                "dts_native_vq": self.can_decode_dts_native_vq(),
                "dts_native_x96": self.can_decode_dts_native_x96(),
                "dts_native_xch": self.can_decode_dts_native_xch(),
                "dts_native_hra": self.can_decode_dts_native_hra(),
                "dts_native_express": self.can_decode_dts_native_express(),
                "dts_express_lfe_bits": self.can_override_dts_express_lfe_bits(),
                "dts_native_express_stereo": self.can_decode_dts_native_express_stereo(),
                "dts_express_presentation_selection": self.can_select_dts_express_presentation(),
                "dts_exss_presentation_selection": self.can_select_dts_exss_presentation(),
                "dts_native_exss_mix": self.can_decode_dts_native_exss_mix(),
                "dts_exss_mix_drc": self.can_set_dts_exss_mix_drc(),
                "dts_exss_mix_xll": self.can_decode_dts_exss_mix_xll(),
                "dts_exss_core_span": self.can_decode_dts_exss_core_span(),
                "dts_exss_core_alignment": self.can_decode_dts_exss_core_alignment(),
                "dts_exss_core_spatial": self.can_decode_dts_exss_core_spatial(),
                "dts_exss_mix_resample": self.can_decode_dts_exss_mix_resample(),
                "dts_native_ace": self.can_decode_dts_native_ace(),
                "dts_native_ace_channel_mask": self.can_decode_dts_native_ace_channel_mask(),
                "dts_native_ace_partial_order": self.can_decode_dts_native_ace_partial_order(),
                "dts_native_ace_envelope_v1": self.can_decode_dts_native_ace_envelope_v1(),
                "dts_native_ace_rem": self.can_decode_dts_native_ace_rem(),
                "dts_native_ace_clone": self.can_clone_dts_native_ace(),
                "dts_native_clone": self.can_clone_dts_native_core(),
                "dts_uhd_presentation_selection": self.can_select_dts_uhd_presentation(),
                "dts_uhd_source_index": self.can_select_dts_uhd_source_index(),
                "dts_uhd_new_points": self.can_select_dts_uhd_new_points(),
                "dts_uhd_presentation_scale": self.can_select_dts_uhd_presentation_scale(),
                "dts_uhd_hoa": self.can_decode_dts_uhd_hoa(),
                "dts_uhd_bed_mask_order": self.can_select_dts_uhd_bed_mask_order(),
                "dts_uhd_rem": self.can_decode_dts_uhd_rem(),
                "dts_uhd_rem_smoothing": self.can_decode_dts_uhd_rem_smoothing(),
                "dts_uhd_point_rem": self.can_decode_dts_uhd_point_rem(),
                "dts_uhd_point_controls": self.can_decode_dts_uhd_point_controls(),
                "dts_uhd_point_geometry": self.can_decode_dts_uhd_point_geometry(),
                "dts_uhd_object_metadata": self.can_decode_dts_uhd_object_metadata(),
                "dts_uhd_adjustments": self.can_adjust_dts_uhd_objects(),
                "dts_uhd_static_metadata": self.can_decode_dts_uhd_static_metadata(),
                "dts_uhd_pbr": self.can_decode_dts_uhd_pbr(),
                "dts_uhd_playback": self.can_render_dts_uhd_playback(),
                "dts_uhd_playback_binaural": self.can_render_dts_uhd_playback("scene_binaural"),
                "dts_uhd_seek": uhd and self.can_clone("scene_render"),
                "dts_uhd_binaural_seek": uhd and self.can_clone("scene_binaural"),
                "native_render_profile": native, "native_render_profiles": native_profiles,
                "mpegh_fd_bed_22_2": self.can_decode_mpegh_bed_22_2(),
                "mpegh_fd_oam_reuse": self.can_reuse_mpegh_oam(),
                "mpegh_fd_oam_preroll": self.can_reuse_mpegh_oam_preroll(),
                "mpegh_fd_oam_priority": self.can_decode_mpegh_oam_priority(),
                "mpegh_fd_oam_groups": self.can_decode_mpegh_oam_groups(),
                "mpegh_fd_group_spread": self.can_decode_mpegh_group_spread(),
                "mpegh_fd_spread_priority": self.can_decode_mpegh_spread_priority(),
                "mpegh_fd_oam_at_end": self.can_decode_mpegh_oam_at_end(),
                "mpegh_fd_hoa_at_end": self.can_decode_mpegh_hoa_at_end(),
                "mpegh_fd_hoa_variable_at_end": self.can_decode_mpegh_variable_hoa_at_end(),
                "mpegh_fd_fixed_spread_refresh": self.can_decode_mpegh_fixed_spread_refresh(),
                "mpegh_fd_downmix_eq": self.can_decode_mpegh_downmix_eq(),
                "mpegh_fd_active_downmix": self.can_decode_mpegh_active_downmix(),
                "mpegh_fd_bed_hoa": self.can_decode_mpegh_bed_hoa(),
                "mpegh_fd_mae_hoa": self.can_decode_mpegh_mae_hoa(),
                "mpegh_fd_object_hoa": self.can_decode_mpegh_object_hoa(),
                "mpegh_fd_bed_groups": self.can_decode_mpegh_bed_groups(),
                "mpegh_fd_object_bed_groups": self.can_decode_mpegh_object_bed_groups(),
                "mpegh_fd_mae_downmix_matrix": self.can_decode_mpegh_mae_downmix_matrix(),
                "mpegh_fd_group_downmix": self.can_decode_mpegh_group_downmix(),
                "mpegh_fd_bed_22_2_indexed": self.can_decode_mpegh_bed_22_2_indexed(),
                "mpegh_fd_baseline": self.can_decode_mpegh_fd_baseline(),
                "mpegh_fd_earcon": self.can_decode_mpegh_fd_with_earcons(),
                "truehd_fourth_rates": truehd_rates("truehd_decode", TRUEHD_FOURTH_96K),
                "truehd_speaker_rates": truehd_rates("truehd_render", TRUEHD_RENDER_96K),
                "truehd_external_filters": self.can_render_truehd_external_filters(),
                "truehd_binaural_input_rates": truehd_rates("truehd_binaural", TRUEHD_BINAURAL_96K),
                "truehd_binaural_head_poses": self.can_clone_truehd_head_poses(),
                "truehd_render_profile": truehd, "truehd_render_profiles": truehd_profiles, "features": features}

    def require(self, feature: str) -> None:
        supported = self.feature_support(feature)
        if not supported:
            raise CapabilityError(feature, recognized=supported is not None)

    def decoder(self, *, programme: int = 0, input_mode: str = "byte_stream", epoch: int = 1,
                intent: str = "base", native: bool = False) -> "Decoder":
        return Decoder(self, programme=programme, input_mode=input_mode, epoch=epoch, intent=intent, native=native)

    def truehd_reader(self, *, presentation: str | None = None, layout: str | Sequence[Speaker] | None = None,
                      epoch: int = 0, native_rates: bool = False, cloneable: bool = False,
                      native_profile: str | None = None, binaural_filters: str | None = None,
                      cold_start_first_target: bool = False, assume_au_offset: bool = False,
                      evolution_clock: str | None = None, clone_head_poses: bool = False,
                      external_filters: tuple[Sequence[float], Sequence[float]] | None = None,
                      binaural_sample_rate: int | None = None) -> "TruehdReader":
        """Read raw TrueHD chunks or a media-segment feed into owned planar PCM blocks.
        Select two, six, eight, fourth or auto. A target layout selects fourth by default.
        A speaker sequence selects ooa-polar-v1 and requires ABI 1.107.
        Without a layout, select a presentation explicitly on four-substream inputs.
        With native_rates=True, compatibility presentations accept their native rates.
        Fourth-presentation 96 kHz requires ABI 1.110 for source signals or ABI 1.111
        for speakers. ABI 1.114 also accepts a 96 kHz source for 48 kHz binaural output.
        For external_filters, set binaural_sample_rate to 48000 or 96000 (ABI 1.134).
        A 96 kHz bank takes a 96 kHz fourth presentation and retains its sample rate.
        At 96 kHz the bed uses the 48 kHz OAMD clock for updates and ramps.
        The default accepts a zero Evolution offset and no explicit duration.
        For a known source, set evolution_clock to "pcm" or "metadata-48k" to
        interpret the outer offset and duration in that time base.
        clone_head_poses=True enables snapshots including queued poses (ABI 1.106)."""
        from .truehd import TruehdReader
        return TruehdReader(self, presentation, layout, epoch, native_rates, cloneable,
                            native_profile, binaural_filters, cold_start_first_target, assume_au_offset,
                            evolution_clock, clone_head_poses, external_filters, binaural_sample_rate)

    def truehd_feed(self, init, *, track_id: int = 0, window: int = 4, max_attempts: int = 3,
                    max_segment_bytes: int = 16 << 20) -> "SegmentFeed":
        """Open a TrueHD media-segment feed from a complete MP4 initialization segment."""
        from .truehd import SegmentFeed
        return SegmentFeed(self, init, track_id=track_id, window=window, max_attempts=max_attempts,
                           max_segment_bytes=max_segment_bytes)

    def ac4_reader(self, *, input_mode: str = "byte_stream", epoch: int = 0,
                   multichannel: bool = False, seven_channels: bool = False, grouped_channels: bool = False,
                   direct_objects: bool = False, bind_oamd: bool = False,
                   ajoc: str | None = None, qin_order: bool = False, bind_slots: bool = False,
                   allow_distributed_beds: bool = False, direct_qmf: bool = False, direct_lfe: bool = False,
                   direct_dual_lfe: bool = False, wide_objects: bool = False,
                   bind_zones: bool = False, bind_divergence: bool = False,
                   bind_width: bool = False, bind_anchors: bool = False, hfr: bool = False,
                   trim_layout: str | None = None, trim_screen: Ac4Screen | None = None,
                   presentation_index: int | None = None, presentation_id: int | None = None) -> Ac4Reader:
        """Read AC-4 channels or objects. A-JOC modes include static or adaptive Core and Full outputs.
        With bind_slots=True (ABI 1.109), ajoc="adaptive_core" identifies downmix
        signals and requires qin_order=True for four or more full-band inputs.
        Full modes "objects", "wet" and "adaptive" identify reconstructed
        signals in upmix order, with the separate LFE first when present.
        For direct_objects=True, use bind_oamd=True and bind_slots=True
        together to identify static and dynamic signals (ac4_direct_slots).
        For direct or Full A-JOC signals, add wide_objects=True to bind_slots=True
        for up to 30 full-band outputs at md_compat 7 (ABI 1.119).
        For direct or A-JOC signals, add allow_distributed_beds=True to
        bind_slots=True to accept the bed distribution flag (ABI 1.112).
        Ac4Block.distribute_bed_channels reports the selected bed's declaration.
        Use bind_anchors=True (ABI 1.91) on bound objects for screen mapping,
        distance metadata, width, divergence and zones.
        Set trim_layout to the playback layout (ABI 1.125) to include the
        selected trim in each dynamic update's gain. Missing trim metadata
        then selects default attenuation. Render to the same layout.
        For screen-anchored trim, set trim_screen to an Ac4Screen with
        bind_anchors=True and trim_layout (ABI 1.129).
        ABI 1.130 applies front/back balance to bound dynamic objects using
        the OOA room-v1 rule before screen mapping, snapping and gain trim.
        With ac4_ajoc_group_timing (ABI 1.83), object updates follow the group OAMD
        schedule when selected by the stream. Set hfr=True (ABI 1.84) to accept
        fragmented direct object or A-JOC frames. grouped_channels=True (ABI 1.88)
        accepts grouped channel beds and can also use hfr=True. With ac4_embedded
        (ABI 1.89), version-1 presentations can also occur in bitstream version 1. For a multi-presentation TOC,
        supply a zero-based presentation_index or a unique presentation_id (ABI 1.85).
        direct_lfe=True (ABI 1.102) accepts an LFE in the first direct object
        substream. With ac4_direct_substreams (ABI 1.103), any one substream
        may carry it. The LFE is always delivered as signal 0.
        Add direct_dual_lfe=True to direct_lfe=True and bind_slots=True for
        a bed carrying both LFE and LFE2 as signals 0 and 1 (ABI 1.115)."""
        from .ac4 import Ac4Reader
        return Ac4Reader(self, input_mode=input_mode, epoch=epoch, multichannel=multichannel,
                         seven_channels=seven_channels, grouped_channels=grouped_channels,
                         direct_objects=direct_objects, bind_oamd=bind_oamd,
                         ajoc=ajoc, qin_order=qin_order, bind_slots=bind_slots,
                         allow_distributed_beds=allow_distributed_beds, wide_objects=wide_objects,
                         direct_qmf=direct_qmf, direct_lfe=direct_lfe, direct_dual_lfe=direct_dual_lfe,
                         bind_zones=bind_zones, bind_divergence=bind_divergence, bind_width=bind_width,
                         bind_anchors=bind_anchors, hfr=hfr, trim_layout=trim_layout, trim_screen=trim_screen,
                         presentation_index=presentation_index,
                         presentation_id=presentation_id)

    def ac4_playback(self, configs: Mapping[int, Mapping[str, object]], *,
                     input_mode: str = "byte_stream", epoch: int = 0) -> Ac4Playback:
        """Decode AC-4 presentations together and select by ID at interval boundaries (ABI 1.86).
        Map each explicit ID to its ac4_reader signal options. The first ID starts selected.
        """
        from .ac4 import Ac4Playback
        return Ac4Playback(self, configs, input_mode=input_mode, epoch=epoch)

    def mpegh_reader(self, *, input_mode: str = "byte_stream", epoch: int = 0,
                     raw_config: bytes | bytearray | memoryview | None = None,
                     bed: bool = False, objects: bool = False, spread: bool = False, hoa: bool = False,
                     mae: bool = False, positions: bool = False, downmix_id: int | None = None,
                     downmix_layout: int | None = None, downmix_eq: bool = False,
                     active_downmix: bool = False, metadata_at_end: bool = False,
                     separate_beds: bool = False) -> MpeghReader:
        """Read MPEG-H FD stereo, a speaker bed (bed=True, ABI 1.70), or point objects
        with optional preceding beds (objects=True, ABI 1.71). Set separate_beds=True
        to preserve groups with repeated speakers (ABI 1.129). LC and Baseline
        (ABI 1.126) are selected by the stream configuration. From ABI 1.125
        an access point may reuse matching OAM from its embedded AU. For object spread,
        use objects=True, spread=True (ABI 1.74). This also enables per-group
        spread modes when available (ABI 1.118). Use hoa=True alone for an LC ACN/N3D
        sound field (first order in ABI 1.76, up to third order in ABI 1.82).
        Enable metadata_at_end only for sources that apply fragmented OAM
        or HOA updates on the completing AU (OOA, ABI 1.123). For variable
        HOA slots, first check can_decode_mpegh_variable_hoa_at_end() (ABI 1.128).
        This also enables directional synthesis when mpegh_fd_hoa_directions
        is available (ABI 1.83), and direct scalar vectors and layouts
        without fixed slots with mpegh_fd_hoa_vectors (ABI 1.87).
        With mpegh_fd_hoa_huffman (ABI 1.89) it also accepts NbitsQ=6..15.
        With mpegh_fd_hoa_codebook (ABI 1.90) it accepts supported NbitsQ=4 codebooks.
        Directional signals support full-band spatial prediction with
        mpegh_fd_hoa_spatial_prediction (ABI 1.91). Frequency-domain prediction
        requires local tables, reported by mpegh_fd_fdp since ABI 1.105.
        Add mae=True to bed or objects mode for interactive groups, switches
        and presets (ABI 1.77). With MAE,
        positions=True enables object offsets and downmix_id selects the preset
        conditions for an ID in 0..127 (ABI 1.78).
        With bed=True, downmix_layout selects a coded matrix by target CICP
        layout, e.g. 2 for stereo (ABI 1.108). With mae=True (ABI 1.130),
        group masks address the original signals. The matrix ID selects
        preset conditions and downmix_id can select among matrices. Add
        downmix_eq=True for frequency-dependent input EQ (ABI 1.120).
        active_downmix=True allows active processing when signalled (ABI 1.124).
        Active processing and frequency-dependent EQ share one AU of lookahead."""
        from .mpegh import MpeghReader
        return MpeghReader(self, input_mode=input_mode, epoch=epoch, raw_config=raw_config,
                           bed=bed, objects=objects, spread=spread, hoa=hoa, mae=mae, separate_beds=separate_beds,
                           positions=positions, downmix_id=downmix_id, downmix_layout=downmix_layout,
                           downmix_eq=downmix_eq, active_downmix=active_downmix, metadata_at_end=metadata_at_end)

    def renderer(self, layout: str | Sequence[Speaker], *, sample_rate: int, epoch: int = 0, profile: str = "scene",
                 native_profile: str | None = None, cold_start_first_target: bool = False, screen="default",
                 decorrelate: bool = False, binaural_block_samples: int | None = None,
                 binaural_filters: str | None = None, cloneable: bool = False,
                 clone_head_poses: bool = False, adapt_bed: bool = False,
                 dts_target_loudness: float | None = None, dts_drc: str | None = None,
                 hoa_playback_distance_m: float = 0.0, point_panner: str = "ear",
                 adm_cartesian: str = "polar"):
        """Create a renderer for a preset or ordered speaker array. See ooa.render.Renderer."""
        from .render import Renderer
        return Renderer(self, layout, sample_rate=sample_rate, epoch=epoch, profile=profile,
                        native_profile=native_profile, cold_start_first_target=cold_start_first_target,
                        screen=screen, decorrelate=decorrelate, binaural_block_samples=binaural_block_samples,
                        binaural_filters=binaural_filters, cloneable=cloneable,
                        clone_head_poses=clone_head_poses, adapt_bed=adapt_bed,
                        dts_target_loudness=dts_target_loudness, dts_drc=dts_drc,
                        hoa_playback_distance_m=hoa_playback_distance_m, point_panner=point_panner,
                        adm_cartesian=adm_cartesian)

    def query_frame_render(self, frame: NativeFrame | SceneFrame, layout: str | Sequence[Speaker], *,
                           mode: str = "process", profile: str = "scene", **options) -> FrameRenderInfo:
        """Try one immutable frame on a fresh worker renderer (ABI 1.135).

        For scene and oamd, options match renderer() and default to the frame's
        sample rate and epoch. For oar, use an original IAMF frame and
        ooa.iamf.OarRenderer options. mode="prepare" tries a native OAMD
        speaker plan. A successful query covers this cold start only.
        """
        from .render import _query_frame_render
        return _query_frame_render(self, frame, layout, mode, profile, options)

    def binaural_filters(self):
        """The named sets of binaural filters in the library (feature oar_render), as
        ooa.render.BinauralFilterSet."""
        from .render import binaural_filters
        return binaural_filters(self)

    def iamf_reader(self, *, presentation: int | None = None, epoch: int = 0, start_sample: int = 0,
                    target: str | None = None):
        """Read raw IAMF bytes. Pass the playback target to select scalable layers."""
        from .iamf import IamfReader
        return IamfReader(self, presentation=presentation, epoch=epoch, start_sample=start_sample, target=target)

    def dts_uhd_find_sync(self, data: bytes | bytearray | memoryview, *, at_end: bool = False,
                          expected_offset: int = 0) -> DtsUhdSync:
        """Locate a complete sync AU in a raw DTS-UHD byte window (ABI 1.99).

        After a framing error, include the preceding AU and pass the expected
        boundary in bytes relative to data. Prefer an exact match, then a sync
        crossing that boundary, then a later sync. On ooa.NEED_INPUT discard
        result.offset bytes, subtract that count from expected_offset (floor
        at zero) and append more data. Set at_end=True for the final window.
        ABI 1.100 performs boundary recovery in one native call. Earlier
        tables use the same selection rules over the ABI 1.99 search.
        """
        from .dts import find_uhd_sync
        return find_uhd_sync(self, data, at_end=at_end, expected_offset=expected_offset)

    def dts_reader(self, *, input_mode: str = "byte_stream", presentation: str = "auto",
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
        """Read DTS (ABI 1.8), including UHD ID selection (1.11), HD objects (1.13+),
        native Core (1.17+), native Express (1.21), experimental UHD ACE (1.23),
        Express programme selection (1.24), standalone XLL (1.25), UHD type 7
        source index widths (1.26), UHD presentation scale mappings (1.27),
        selectable UHD audio presentations (1.28), type 7 point initialization (1.29),
        type 4 Ambisonic scenes (1.30), type 0 channel beds and layout mixes (1.31),
        explicit rendering exception smoothing (1.32), point layout mixes (1.33),
        point spatial controls (1.34), point reference screens and radii (1.35),
        object metadata and user adjustments (1.36), presentation loudness and DRC metadata (1.37),
        UHD XLL peak bit rate buffering and decoder preroll (1.39),
        embedded Express stereo mixes (1.40), dual mono and Core termination (1.41),
        native ExSS 0 programme selection (1.42), multi-asset mixing (1.43),
        pre-mix dynamic range control (1.44), delayed XLL assets in mixes (1.45),
        embedded Core frames spanning several ExSS AUs (1.46) and
        split Core alignment for XLL, XXCH and multi-asset mixes (1.47).
        ABI 1.48 adds split Core spatial presentations, multiple ExSS
        substreams, per-asset compression and active XLL replacement sets.
        ABI 1.49 adds opt-in 48/96 kHz ExSS mixing with exss_mix_resample.
        ABI 1.50 also accepts 44.1/88.2 kHz with the same option.
        ABI 1.94 accepts lower and higher rates in each clock family.
        See can_decode_dts_exss_mix_resample() for the supported rates.
        ABI 1.81 accepts a udts Table B-5 ace_channel_mask for native_ace_v1.
        ABI 1.95 accepts None for unknown roles in a full-length ace_source_order.
        ABI 1.98 adds ace_spectral_profile="envelope_v1" independently of ace_prediction.
        ABI 1.101 adds presentation="native_auto_v1" for automatic native channel decoding.
        ABI 1.128 accepts express_lfe_bits=16 or 24 for native_express_v1.
        """
        from .dts import DtsReader
        return DtsReader(self, input_mode=input_mode, presentation=presentation, object_ids=object_ids, epoch=epoch,
                         start_sample=start_sample, source_byte_offset=source_byte_offset,
                         ace_prediction=ace_prediction, ace_spectral_profile=ace_spectral_profile,
                         ace_source_order=ace_source_order,
                         ace_channel_mask=ace_channel_mask, express_presentation=express_presentation,
                         express_lfe_bits=express_lfe_bits, exss_presentation=exss_presentation,
                         exss_mix_drc_percent=exss_mix_drc_percent, exss_mix_resample=exss_mix_resample,
                         uhd_source_index=uhd_source_index,
                         uhd_scale=uhd_scale, uhd_presentation=uhd_presentation, uhd_new_points=uhd_new_points,
                         uhd_bed_order=uhd_bed_order, uhd_adjustments=uhd_adjustments)

    def adm_transports(self, source) -> tuple[AdmTransport, ...]:
        """List the first SXML frame's transport declarations in document order (ABI 1.52)."""
        from .adm import adm_transports
        return adm_transports(self, source)

    def adm_reader(self, source, *, programme: str | None = None, epoch: int = 0, complementary_objects=(),
                   xml_carrier: str | None = None, transport_id: str | None = None,
                   matrix_variables: Mapping[str, float | str] | None = None, matrix_fir: bool = False,
                   object_controls: Mapping[str, Mapping[str, float | bool]] | None = None):
        """Opens an ADM/BW64 source (a path, a bytes-like object or a seekable binary
        file). ABI 1.51 accepts xml_carrier="axml", "bxml" or "sxml" to select a
        specific metadata chunk. ABI 1.52 accepts transport_id to select an SXML
        mapping. ABI 1.58 accepts matrix_variables={} for half-turn phase shifts
        or a mapping of names to values. ABI 1.59 adds matrix_fir=True for
        approximate phase shifts. ABI 1.117 adds object_controls keyed by
        audioObjectID. See ooa.adm.AdmReader for units."""
        from .adm import AdmReader
        return AdmReader(self, source, programme=programme, epoch=epoch, complementary_objects=complementary_objects,
                         xml_carrier=xml_carrier, transport_id=transport_id, matrix_variables=matrix_variables,
                         matrix_fir=matrix_fir, object_controls=object_controls)

    def adm_multi_reader(self, sources: Mapping[str, object], *, programme: str | None = None,
                         epoch: int = 0, complementary_objects=(),
                         matrix_variables: Mapping[str, float | str] | None = None, matrix_fir: bool = False,
                         object_controls: Mapping[str, Mapping[str, float | bool]] | None = None):
        """Open synchronised WAVE sources keyed by transport ID (ABI 1.53).
        The first source supplies SXML. Mapping order defines the global track numbers.
        matrix_variables (ABI 1.58) and matrix_fir (ABI 1.59) apply to the shared
        matrix across all sources. object_controls follows adm_reader() (ABI 1.117)."""
        from .adm import AdmReader
        return AdmReader(self, sources, programme=programme, epoch=epoch,
                         complementary_objects=complementary_objects, matrix_variables=matrix_variables,
                         matrix_fir=matrix_fir, object_controls=object_controls, _multi=True)

    def adm_serial_reader(self, *, sample_rate: int, channels: int | None = None, programme: str | None = None,
                          transport_id: str | None = None, epoch: int = 0, transports: Mapping[str, int] | None = None,
                          matrix_variables: Mapping[str, float | str] | None = None, matrix_fir: bool = False,
                          matrix_max_delay_samples: int = 0,
                          object_controls: Mapping[str, Mapping[str, float | bool]] | None = None):
        """Read S-ADM frames with separate interleaved float32 PCM (ABI 1.50).
        For synchronised inputs pass transports={id: channels, ...} and use read_multi() (ABI 1.53).
        matrix_variables applies to all pushed documents (ABI 1.58). With matrix_fir=True,
        use write() or write_multi(), pull() and finish() (ABI 1.60). object_controls
        follows adm_reader() and applies per snapshot (ABI 1.117)."""
        from .adm import AdmSerialReader
        return AdmSerialReader(self, sample_rate=sample_rate, channels=channels, programme=programme,
                               transport_id=transport_id, epoch=epoch, transports=transports,
                               matrix_variables=matrix_variables, matrix_fir=matrix_fir,
                               matrix_max_delay_samples=matrix_max_delay_samples, object_controls=object_controls)


def _decoder_diagnostic(library: Library, operation: str, handle) -> dict:
    d = sized(DiagnosticStruct)
    status = library.call(operation, handle, C.addressof(d))
    if status != OK:
        raise Error(operation, status)
    known = lambda flag, value: value if flag else None  # noqa: E731
    result = {"status": d.status, "status_name": STATUS_NAMES.get(d.status, str(d.status)),
              "stage": STAGES[d.stage] if d.stage < len(STAGES) else str(d.stage), "detail": d.detail,
              "epoch": d.epoch, "byte": known(d.byte_known, d.source_byte_offset),
              "bit": known(d.bit_known, d.source_bit_offset), "access_unit": known(d.au_known, d.access_unit),
              "sample": known(d.sample_known, d.sample),
              "message": d.message.decode(errors="replace") if d.message else None}
    if d.element_known:
        result["element"] = d.element_index
    if d.backend_known:
        result["backend"] = {"stage": d.backend_stage, "status": d.backend_status, "detail": d.backend_detail}
    return result


class Decoder:
    """An E-AC-3/AC-3 decoding session. Use as a context manager or call close().

    Low-level steps mirror the C API: push() returns the accepted byte count and
    stops early under backpressure; receive() yields frames, configuration events,
    None for more input, or END. decode() drives that loop for whole inputs.

    intent "base" decodes the base channels into Frame copies; "scene" decodes the
    complete scene (JOC objects with their OAMD metadata) and "inspect" the
    metadata, both into ooa.scene.SceneFrame copies. native=True hands out
    ooa.scene.NativeFrame references instead, which renderers consume.
    """

    def __init__(self, library: Library, *, programme: int = 0, input_mode: str = "byte_stream", epoch: int = 1,
                 intent: str = "base", native: bool = False):
        if input_mode not in ("byte_stream", "access_unit"):
            raise ValueError("input_mode must be byte_stream or access_unit")
        if intent not in INTENTS:
            raise ValueError("intent must be base, scene or inspect")
        self.intent, self.native = intent, bool(native)
        programme, epoch = unsigned("programme", programme, 32), unsigned("epoch", epoch, 64)
        library.require("decode")
        self.library = library
        self.programme = programme
        self.epoch = epoch
        self._accepted = 0
        self._ended = False
        self._configs: dict[int, StreamConfig] = {}
        self._handle = P()
        config = sized(DecoderConfig)
        config.input_mode = BYTE_STREAM if input_mode == "byte_stream" else ACCESS_UNIT
        config.intent = INTENTS[intent]
        config.presentation_source_id = programme
        config.clip_policy = CLIP_ENCODED_DOWNMIX
        config.epoch = epoch
        status = library.call("decoder_create", C.addressof(config), C.byref(self._handle))
        if status != OK:
            raise Error("decoder_create", status)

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
        """Destroys the session. Repeated calls do nothing; delivered frames stay valid."""
        if self._handle:
            handle, self._handle = self._handle, P()
            self.library.call("decoder_destroy", handle)

    def _live(self):
        if not self._handle:
            raise ClosedError("decoder is closed")
        return self._handle

    def diagnostic(self) -> dict:
        return _decoder_diagnostic(self.library, "decoder_diagnostic", self._live())

    def _fail(self, operation: str, status: int):
        try:
            diagnostic = self.diagnostic()
        except Error:
            diagnostic = None
        raise Error(operation, status, diagnostic)

    def push(self, data: bytes | bytearray | memoryview, *, source_byte_offset: int | None = None) -> int:
        """Offers bytes and returns how many were accepted. Fewer than len(data)
        means backpressure: receive() until it asks for input, then push the rest."""
        self._live()
        view = memoryview(data).cast("B")
        buffer = (C.c_char * len(view)).from_buffer_copy(view) if len(view) else None
        return self._push_at(buffer, 0, len(view), source_byte_offset)

    def _push_at(self, buffer, offset: int, length: int, source_byte_offset: int | None = None) -> int:
        """Pushes buffer[offset:offset+length] without copying it again."""
        handle = self._live()
        item = sized(Input)
        item.bytes = C.addressof(buffer) + offset if length else None
        item.byte_count = length
        item.epoch = self.epoch
        if source_byte_offset is not None:
            item.offset_known = 1
            item.source_byte_offset = unsigned("source_byte_offset", source_byte_offset, 64)
        consumed = U64()
        status = self.library.call("decoder_push", handle, C.addressof(item), C.byref(consumed))
        if status not in (OK, NEED_INPUT, NEED_OUTPUT):
            self._fail("decoder_push", status)
        if consumed.value > length:
            raise Error("decoder_push", -2)
        return consumed.value

    def finish(self) -> None:
        """Marks end of input. Keep calling receive() until it returns END."""
        status = self.library.call("decoder_finish", self._live())
        if status != OK:
            self._fail("decoder_finish", status)

    def reset(self, epoch: int) -> None:
        """Clears decoding history, keeps the programme selection and starts a new epoch.
        Frames delivered before the reset keep their own configuration objects."""
        epoch = unsigned("epoch", epoch, 64)
        status = self.library.call("decoder_reset", self._live(), epoch)
        if status != OK:
            self._fail("decoder_reset", status)
        self.epoch = epoch
        self._accepted = 0
        self._configs.clear()

    def pending_config(self) -> StreamConfig:
        raw = sized(StreamConfigStruct)
        status = self.library.call("decoder_pending_config", self._live(), C.addressof(raw))
        if status != OK:
            self._fail("decoder_pending_config", status)
        speakers = []
        for index in range(raw.speakers.count):
            entry = SpeakerStruct.from_address(raw.speakers.data + index * raw.speakers.stride)
            speakers.append(speaker(entry))
        return StreamConfig(raw.config_id, self.epoch, raw.sample_rate, raw.presentation_source_id,
                            raw.presentation_id, tuple(speakers), raw.signal_count, raw.access_unit,
                            raw.source_byte_offset, raw.start_sample, raw.delay_samples, raw.tail_samples,
                            raw.profile)

    def accept_config(self, config: StreamConfig, epoch: int | None = None) -> StreamConfig:
        """Accepts a pending configuration. The first one keeps the creation (or reset)
        epoch; later ones default to the next epoch, wrapping from 2**64 - 1 to 0 like
        the 64-bit epoch counter of the CLI and C API."""
        if epoch is None:
            epoch = self.epoch if not self._accepted else (self.epoch + 1) % (1 << 64)
        epoch = unsigned("epoch", epoch, 64)
        status = self.library.call("decoder_accept_config", self._live(), config.config_id, epoch)
        if status != OK:
            self._fail("decoder_accept_config", status)
        self.epoch = epoch
        self._accepted += 1
        accepted = dataclasses.replace(config, epoch=epoch)
        # The previous configuration's frames, filter tail included, precede this
        # event, and every delivered Frame holds its own configuration.
        self._configs = {config.config_id: accepted}
        return accepted

    def receive(self):
        """Returns a Frame, a pending StreamConfig to accept, None when more input
        is needed, or the END constant after finish()."""
        out = P()
        status = self.library.call("decoder_receive", self._live(), C.byref(out))
        if status == NEED_INPUT:
            return None
        if status == END:
            return END
        if status == CONFIG_CHANGED:
            return self.pending_config()
        if status != OK:
            self._fail("decoder_receive", status)
        if self.native:
            from .scene import NativeFrame
            return NativeFrame(self.library, out)  # The caller now owns this reference.
        try:
            if self.intent != "base":
                from .scene import copy_frame
                return copy_frame(self.library, out)
            return self._copy(out)
        finally:
            self.library.call("frame_release", out)

    def _copy(self, frame) -> Frame:
        info = sized(FrameInfoStruct)
        status = self.library.call("frame_info", frame, C.addressof(info))
        if status != OK:
            raise Error("frame_info", status)
        planes, ids = [], []
        for index in range(info.signal_count):
            view = sized(SignalView)
            status = self.library.call("frame_signal", frame, index, C.addressof(view))
            if status != OK:
                raise Error("frame_signal", status)
            stride = view.sample_stride or 1
            values = array.array("f")
            if stride == 1:
                if view.sample_count:
                    values.frombytes(C.string_at(view.samples, view.sample_count * C.sizeof(C.c_float)))
            else:
                values.extend(view.samples[i * stride] for i in range(view.sample_count))
            planes.append(values)
            ids.append(view.signal_id)
        valid = info.codec_valid
        config = self._configs.get(info.config_id)
        if config is None:
            raise Error("frame_info", -3)
        return Frame(config, info.epoch, info.sample_rate, info.start_sample, tuple(ids), tuple(planes),
                     (valid.begin if valid.begin_known else None, valid.end if valid.end_known else None),
                     info.access_unit if info.source_known else None,
                     info.source_byte_offset if info.source_known else None, bool(info.filter_tail))

    def _drain(self) -> Iterator:
        """Yields until the decoder asks for input or ends; sets _ended at END."""
        self._ended = False
        while True:
            event = self.receive()
            if event is None:
                return
            if event is END:
                self._ended = True
                return
            if isinstance(event, StreamConfig):
                yield self.accept_config(event)
            else:
                yield event

    def decode(self, chunks: Iterable[bytes]) -> Iterator[StreamConfig | Frame]:
        """Decodes byte chunks to the end of input, accepting each configuration.
        Yields every accepted StreamConfig followed by its frames."""
        for chunk in chunks:
            view = memoryview(chunk).cast("B")
            if not len(view):
                continue
            buffer = (C.c_char * len(view)).from_buffer_copy(view)
            offset = 0
            while offset < len(view):
                used = self._push_at(buffer, offset, len(view) - offset)
                offset += used
                delivered = 0
                for event in self._drain():
                    delivered += 1
                    yield event
                if used == 0 and delivered == 0:
                    raise Error("decoder_push", -3)
        self.finish()
        while True:
            delivered = 0
            for event in self._drain():
                delivered += 1
                yield event
            if self._ended:
                return
            if delivered == 0:
                raise Error("decoder_receive", -3)  # Input requested after finish.


def read_chunks(path: str | os.PathLike, size: int = 1 << 16) -> Iterator[bytes]:
    with open(path, "rb") as source:
        while chunk := source.read(size):
            yield chunk
