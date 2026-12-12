// SPDX-License-Identifier: Apache-2.0
#ifndef OOA_OOA_H
#define OOA_OOA_H
#include <stdint.h>

#ifdef _WIN32
#define OOA_CALL __cdecl
#if defined(OOA_BUILD_SHARED)
#define OOA_PUBLIC __declspec(dllexport)
#else
#define OOA_PUBLIC
#endif
#elif defined(__GNUC__)
#define OOA_PUBLIC __attribute__((visibility("default")))
#define OOA_CALL
#else
#define OOA_PUBLIC
#define OOA_CALL
#endif
#ifdef __cplusplus
extern "C" {
#endif

#define OOA_ABI_MAJOR 1u
#define OOA_ABI_MINOR 5u
typedef int32_t ooa_status;
enum {
    OOA_OK = 0,
    OOA_NEED_INPUT = 1,
    OOA_NEED_OUTPUT = 2,
    OOA_END = 3,
    OOA_CONFIG_CHANGED = 4,
    OOA_BUFFER_TOO_SMALL = -1,
    OOA_INVALID_ARGUMENT = -2,
    OOA_INVALID_STATE = -3,
    OOA_UNSUPPORTED = -4,
    OOA_BINDING_UNRESOLVED = -5,
    OOA_CORRUPT = -6,
    OOA_TRUNCATED = -7,
    OOA_LIMIT_EXCEEDED = -8,
    OOA_DEPENDENCY_ERROR = -9,
    OOA_ABI_MISMATCH = -10,
    OOA_OUT_OF_MEMORY = -11,
    OOA_NOT_FOUND = -12,
    OOA_IO_ERROR = -13
};
typedef struct ooa_decoder ooa_decoder;
typedef struct ooa_frame ooa_frame;
typedef struct ooa_renderer ooa_renderer;

/* Extensible structures use natural alignment. Zero inputs, set struct_size to
   actual capacity. Required flags default to zero. Outputs preserve capacity and
   report the last complete field and full required size. Borrowed frame pointers
   remain valid while a reference is held. Session operations are worker-serial.
   Release all handles with the creating library before unloading it. */
#define OOA_OUT_HEADER uint32_t struct_size, written_size, required_size
/* A valid time denotes ticks * num / den seconds. Numerator and denominator
   must be positive. Both PTS and DTS may be negative. */
typedef struct {
    int64_t num, den;
} ooa_rational;
typedef struct {
    int64_t ticks;
    ooa_rational time_base;
    uint32_t valid, reserved;
} ooa_time;
/* stride is in bytes. Each entry carries its own struct_size <= stride.
   A zero count permits a null data pointer. */
typedef struct {
    const void* data;
    uint32_t count, stride;
} ooa_array;
/* Frame-relative half-open codec validity. Each unknown endpoint leaves that
   edge open for the host's source/container trim. */
typedef struct {
    uint32_t begin_known, end_known, begin, end;
} ooa_range;
typedef struct {
    uint32_t present, origin;
    double value;
} ooa_value;
typedef struct {
    double x, y, z;
} ooa_vec3;
enum { OOA_ACCESS_UNIT, OOA_BYTE_STREAM };
enum { OOA_INSPECT, OOA_BASE_AUDIO, OOA_COMPLETE_SCENE };
enum { OOA_CLIP_ENCODED_DOWNMIX, OOA_CLIP_ETSI_103420 };
enum { OOA_SCENE_PROFILE, OOA_OAMD_PROFILE, OOA_IAMF_PROFILE };
enum {
    OOA_NATIVE_RENDER_S420_S448_V1 = 0,
    OOA_NATIVE_RENDER_S420_S448_V2 = 1,
    OOA_NATIVE_RENDER_OOA_ROOM_V1 = 2,
    OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1 = 3
};
enum { OOA_SIGNAL_UNSHIFTED, OOA_SIGNAL_PHASE_48K_V1 };
enum {
    OOA_CARRIER_OK,
    OOA_CARRIER_MISSING_BOTH,
    OOA_CARRIER_MISSING_OAMD,
    OOA_CARRIER_MISSING_JOC,
    OOA_CARRIER_WRONG_OWNER,
    OOA_CARRIER_SPLIT_OWNERS,
    OOA_CARRIER_SPLIT_CONTAINERS,
    OOA_CARRIER_MISSING_GROUP,
    OOA_CARRIER_DIFFERENT_GROUPS,
    OOA_CARRIER_DUPLICATE_OAMD,
    OOA_CARRIER_DUPLICATE_JOC,
    OOA_CARRIER_AMBIGUOUS_PAYLOADS
};
enum { OOA_CARRIER_FRAME, OOA_CARRIER_SHORT_FRAME, OOA_CARRIER_SHIFTED_JOC, OOA_CARRIER_PARTIAL_JOC };
enum { OOA_MODE_DEFAULTS, OOA_MODE_FULL, OOA_MODE_REUSE, OOA_MODE_MIXED };
enum {
    OOA_ZONE_ALL,
    OOA_ZONE_EXCLUDE_BACK,
    OOA_ZONE_EXCLUDE_SIDE,
    OOA_ZONE_CENTRE_AND_BACK,
    OOA_ZONE_SCREEN_ONLY,
    OOA_ZONE_SURROUND_ONLY
};
enum { OOA_TRIM_DEFAULTS, OOA_TRIM_DISABLED, OOA_TRIM_CUSTOM, OOA_TRIM_RESERVED };
enum {
    OOA_ISSUE_UNKNOWN_ELEMENT,
    OOA_ISSUE_RESERVED_ALTERNATE,
    OOA_ISSUE_RESERVED_PROGRAM_CATEGORY,
    OOA_ISSUE_RESERVED_ISF,
    OOA_ISSUE_UNVERIFIED_NONSTANDARD_ORDER,
    OOA_ISSUE_RESERVED_ZONE,
    OOA_ISSUE_RESERVED_SIZE,
    OOA_ISSUE_RESERVED_WARP,
    OOA_ISSUE_RESERVED_TRIM,
    OOA_ISSUE_RESERVED_TRIM_GAIN,
    OOA_ISSUE_RESERVED_DIVERGENCE,
    OOA_ISSUE_MISSING_PREDECESSOR,
    OOA_ISSUE_MISSING_OBJECT_ELEMENT,
    OOA_ISSUE_AMBIGUOUS_OBJECT_ELEMENT,
    OOA_ISSUE_AMBIGUOUS_EXTENSION
};
enum {
    OOA_LAYOUT_CUSTOM,
    OOA_STEREO,
    OOA_5_1,
    OOA_5_1_2_TOP_FRONT,
    OOA_5_1_2_TOP_SIDE,
    OOA_7_1_2_TOP_SIDE,
    OOA_7_1,
    OOA_5_1_4,
    OOA_7_1_4,
    OOA_9_1_6,
    OOA_BINAURAL
};
enum {
    OOA_FRONT_LEFT,
    OOA_FRONT_RIGHT,
    OOA_CENTRE,
    OOA_LFE,
    OOA_SURROUND_LEFT,
    OOA_SURROUND_RIGHT,
    OOA_SIDE_LEFT,
    OOA_SIDE_RIGHT,
    OOA_REAR_LEFT,
    OOA_REAR_RIGHT,
    OOA_TOP_FRONT_LEFT,
    OOA_TOP_FRONT_RIGHT,
    OOA_TOP_SIDE_LEFT,
    OOA_TOP_SIDE_RIGHT,
    OOA_TOP_MIDDLE_LEFT,
    OOA_TOP_MIDDLE_RIGHT,
    OOA_TOP_REAR_LEFT,
    OOA_TOP_REAR_RIGHT,
    OOA_TOP_CENTRE,
    OOA_CUSTOM,
    OOA_BACK_CENTRE,
    OOA_FRONT_LEFT_OF_CENTRE,
    OOA_FRONT_RIGHT_OF_CENTRE,
    OOA_SURROUND_DIRECT_LEFT,
    OOA_SURROUND_DIRECT_RIGHT,
    OOA_WIDE_LEFT,
    OOA_WIDE_RIGHT,
    OOA_TOP_FRONT_CENTRE,
    OOA_TOP_SURROUND_LEFT,
    OOA_TOP_SURROUND_RIGHT,
    OOA_LFE2
};
/* ABI 1.5 adds OOA_HOA: higher-order Ambisonics components. */
enum { OOA_DIRECT_SPEAKERS, OOA_OBJECT, OOA_OAMD_BED, OOA_OAMD_ISF, OOA_OAMD_DYNAMIC, OOA_ADM_DIRECT_SPEAKER, OOA_HOA };
/* HOA normalisations (ITU-R BS.2076-2 section 9.2); FuMa up to order 3. */
enum { OOA_HOA_N3D, OOA_HOA_SN3D, OOA_HOA_FUMA };
/* ABI 1.5 adds OOA_ADM_CARTESIAN and OOA_IAMF_MOTION. */
enum { OOA_PHYSICAL_LINEAR, OOA_ADM_POLAR, OOA_OAMD_NATIVE, OOA_ADM_CARTESIAN, OOA_IAMF_MOTION };
enum { OOA_PREVIOUS, OOA_INITIAL, OOA_UPDATE, OOA_UNBOUND_UPDATE };
enum {
    OOA_SIGNALLED,
    OOA_DEFAULTED,
    OOA_PREVIOUS_OBJECT,
    OOA_PREVIOUS_UPDATE,
    OOA_MISSING_PREDECESSOR,
    OOA_RESERVED,
    OOA_UNRESOLVED_EXTENSION,
    OOA_PRECISION_UPDATE,
    OOA_AMBIGUOUS_PREDECESSOR
};
enum {
    OOA_STAGE_INPUT,
    OOA_STAGE_FRAMING,
    OOA_STAGE_BASE,
    OOA_STAGE_CARRIER,
    OOA_STAGE_JOC,
    OOA_STAGE_OAMD,
    OOA_STAGE_RECONSTRUCTION,
    OOA_STAGE_BINDING,
    OOA_STAGE_TIMELINE,
    OOA_STAGE_SCENE_RENDER,
    OOA_STAGE_OAMD_RENDER,
    OOA_STAGE_HOST_DELIVERY,
    OOA_STAGE_IAMF_OBU,
    OOA_STAGE_IAMF_CODEC,
    OOA_STAGE_IAMF_ELEMENT,
    OOA_STAGE_IAMF_BINDING,
    OOA_STAGE_OAR_RENDER
};
enum { OOA_CAP_DECODE, OOA_CAP_JOC, OOA_CAP_SCENE_RENDER, OOA_CAP_OAMD_RENDER, OOA_CAP_ISF, OOA_CAP_REALTIME,
       OOA_CAP_IAMF_DECODE, OOA_CAP_OAR_RENDER, OOA_CAP_ADM_READ };
/* For OOA_CAP_OAMD_RENDER, a known profile selects one algorithm. The query
   returns OOA_OK and supported=0 for unavailable IDs. Omitting the selection
   queries the default. Other features reject an explicit selection. */
typedef struct {
    uint32_t struct_size, feature, required_flags;
    uint32_t native_profile_known, native_profile;
} ooa_capability_query;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t supported;
    const char* library_version;
    uint32_t native_render_profile_known, native_render_profile;
} ooa_capability_info;
/* Omitted fields select AU input, inspect intent, Programme 1 (source ID 0),
   encoded-downmix clip interpretation, and epoch zero. */
typedef struct {
    uint32_t struct_size, required_flags, input_mode, intent, presentation_source_id, clip_policy;
    uint64_t epoch;
} ooa_decoder_config;
typedef struct {
    uint32_t struct_size, required_flags;
    const uint8_t* bytes;
    uint64_t byte_count, epoch;
    uint32_t offset_known;
    uint64_t source_byte_offset;
    ooa_time pts, dts;
} ooa_input;
typedef struct {
    uint32_t struct_size, role, custom_id, position_known;
    double azimuth, elevation, distance;
} ooa_speaker;
typedef struct {
    OOA_OUT_HEADER;
    ooa_speaker speaker;
} ooa_speaker_view;
/* Native OAMD bed labels and ISF ring identities (ETSI TS 103 420). */
enum {
    OOA_BED_LEFT,
    OOA_BED_RIGHT,
    OOA_BED_CENTRE,
    OOA_BED_LFE,
    OOA_BED_LEFT_SURROUND,
    OOA_BED_RIGHT_SURROUND,
    OOA_BED_LEFT_BACK,
    OOA_BED_RIGHT_BACK,
    OOA_BED_TOP_FRONT_LEFT,
    OOA_BED_TOP_FRONT_RIGHT,
    OOA_BED_TOP_SIDE_LEFT,
    OOA_BED_TOP_SIDE_RIGHT,
    OOA_BED_TOP_BACK_LEFT,
    OOA_BED_TOP_BACK_RIGHT,
    OOA_BED_LEFT_WIDE,
    OOA_BED_RIGHT_WIDE,
    OOA_BED_LFE2
};
enum { OOA_RING_MIDDLE, OOA_RING_UPPER, OOA_RING_LOWER, OOA_RING_ZENITH };
typedef struct {
    uint32_t kind, bed_instance, bed_role, isf_format, isf_ring, isf_number, dynamic_ordinal;
} ooa_slot;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t config_id, epoch, access_unit, source_byte_offset;
    int64_t start_sample;
    uint32_t sample_rate, presentation_source_id, profile;
    uint32_t max_block_samples, signal_count, element_count;
    ooa_array speakers;
    ooa_time pts;
    uint32_t delay_samples, tail_samples;
    uint64_t presentation_id;
    uint32_t downmix_known, downmix_config, signal_profile_known, signal_profile;
    const ooa_slot* slots;
    uint32_t slot_count;
} ooa_stream_config;
/* Message is borrowed until the next mutable call on this instance. */
typedef struct {
    OOA_OUT_HEADER;
    ooa_status status;
    uint32_t stage;
    int32_t detail;
    uint64_t epoch;
    uint32_t byte_known, bit_known, au_known, sample_known;
    uint64_t source_byte_offset, source_bit_offset, access_unit;
    int64_t sample;
    const char* message;
    uint32_t element_known, slot_known, issue_known, origin_known;
    uint64_t element_index, slot_index, issue_bit;
    uint32_t native_issue, property_origin;
    uint32_t backend_known, backend_stage, backend_status;
    int32_t backend_detail;
} ooa_diagnostic;
/* inspect source range within the owning raw blob's normalized syncframe.
   blob_index refers to frame_blob; subtract its source_bit_offset to locate
   the first payload bit in the blob bytes. error_bit uses the same syncframe
   origin. A parser may report its first missing bit at the exclusive end. */
typedef struct {
    uint32_t known, blob_index, word_swapped, error_bit_known;
    uint64_t source_byte_offset, source_bit_offset, bit_count, error_bit;
} ooa_payload_location;
/* pts is media time of the first delivered sample. source_pts and dts belong
   to the most recent input anchor within the owning AU. Byte-stream callers
   can supply new anchors at primary time group starts. start_sample is the signed epoch sample clock.
   The JOC delay is already reflected in start_sample. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t epoch;
    uint32_t sample_rate, sample_count;
    int64_t start_sample;
    ooa_range codec_valid;
    uint32_t profile, signal_count, element_count, update_count, blob_count;
    uint64_t access_unit, source_byte_offset;
    ooa_time pts, dts;
    uint32_t source_known, intent, presentation_source_id, filter_tail, delay_samples, tail_samples;
    uint32_t source_count, control_count, gain_count;
    uint32_t base_decoded, joc_decoded, oamd_decoded, signals_reconstructed, scene_bound;
    uint64_t sequence, config_id, presentation_id;
    uint32_t carrier_status, strict_wrapper, carrier_timing_known, carrier_timing;
    uint32_t downmix_known, downmix_config, signal_profile;
    ooa_time source_pts;
    uint32_t joc_error_known, joc_error, oamd_error_known, oamd_error;
    ooa_payload_location inspect_joc_source, inspect_oamd_source;
    /* Valid when source_known. Set if any selected E-AC-3 syncframe in the owning group asserted type A. */
    uint32_t eac3_extension_type_a;
} ooa_frame_info;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t signal_id;
    const float* samples;
    uint32_t sample_count, sample_stride;
} ooa_signal_view;
/* speakers uses ooa_speaker; slot fields describe native bed instance/role,
   ISF format/ring/one-based number, or dynamic zero-based ordinal. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t element_id;
    uint32_t kind, surround_side_pair;
    const uint64_t* signal_ids;
    uint32_t signal_count;
    ooa_array speakers;
    uint32_t bed_instance, bed_role, isf_format, isf_ring, isf_number, dynamic_ordinal;
    uint32_t lfe_bypass, joc_row;
    /* ABI 1.5: the IAMF gains of an OBJECT or a DIRECT_SPEAKERS bed,
       ooa_iamf_gain_track entries whose values in dB sum to the gain of its
       signals at each sample; empty is unity. Valid while the frame lives.
       An element with gains reports ABI_MISMATCH to a view that ends before
       this array. */
    ooa_array iamf_gains;
    /* ABI 1.5: an OOA_HOA element's ooa_hoa_component for each of its
       signals, in signal_ids order, and their OOA_HOA_* normalisation; other
       kinds have none. An HOA element reports ABI_MISMATCH to a view that
       ends before them. */
    ooa_array hoa_components;
    uint32_t hoa_normalization, reserved_hoa;
} ooa_element_view;
/* PHYSICAL_LINEAR uses Cartesian x right, y front, z up; ADM_POLAR uses
   azimuth in degrees (left positive), elevation in degrees, and distance;
   ADM_CARTESIAN uses the ADM X right, Y front, Z up as authored, the
   loudspeaker cube spanning -1 to 1 on each axis. */
typedef struct {
    ooa_vec3 position;
    double gain;
} ooa_endpoint;
typedef struct { uint64_t numerator, denominator; } ooa_sample_fraction;
/* ADM object size of an endpoint. ADM_POLAR: width and height in degrees
   (0 to 360), depth in distance units. ADM_CARTESIAN: width along x, depth
   along y and height along z, each 0 to 1. All zero is a point source. */
typedef struct { double width, height, depth; } ooa_extent;
/* ABI 1.5. One ADM zoneExclusion zone. OOA_ADM_POLAR_ZONE bounds elevation
   and azimuth in degrees, the azimuth range running anticlockwise from
   min_azimuth to max_azimuth; OOA_ADM_CARTESIAN_ZONE bounds x, y and z of the
   nominal loudspeaker direction. The other kind's fields are zero. */
enum { OOA_ADM_POLAR_ZONE, OOA_ADM_CARTESIAN_ZONE };
typedef struct {
    uint32_t struct_size, kind;
    double min_elevation, max_elevation, min_azimuth, max_azimuth;
    double min_x, max_x, min_y, max_y, min_z, max_z;
} ooa_adm_zone;
/* ABI 1.5. An ADM screen: a programme's audioProgrammeReferenceScreen, or the
   screen a scene renderer reproduces to. aspect_ratio is width over height.
   OOA_ADM_POLAR_SCREEN gives the centre's azimuth and elevation (degrees,
   left and up positive) and distance (0 to 1) and the azimuth opening angle
   of the width (0 to 180); OOA_ADM_CARTESIAN_SCREEN the centre's X/Y/Z (each
   within [-1, 1]) and the width along X (0 to 2). The other kind's fields
   are zero. A screen reaching behind the listener or over a pole has no
   edges and is invalid. */
enum { OOA_ADM_POLAR_SCREEN, OOA_ADM_CARTESIAN_SCREEN };
typedef struct {
    uint32_t struct_size, kind;
    double aspect_ratio;
    double azimuth, elevation, distance, width_azimuth;
    ooa_vec3 centre;
    double width_x;
} ooa_adm_screen;
/* ABI 1.5. ADM screenEdgeLock edges: horizontal NONE, LEFT or RIGHT; vertical
   NONE, TOP or BOTTOM. */
enum { OOA_ADM_EDGE_NONE, OOA_ADM_EDGE_LEFT, OOA_ADM_EDGE_RIGHT, OOA_ADM_EDGE_TOP, OOA_ADM_EDGE_BOTTOM };
/* ABI 1.5. ADM object processing of an ADM_POLAR endpoint beyond position,
   gain and size. channel_lock 1 moves the object to the nearest loudspeaker,
   or to the nearest within max_distance when max_distance_known (Cartesian
   distance, loudspeakers at unit distance). divergence (0 to 1) splits it
   into a centre source and two azimuth_range degrees (0 to 180) to either
   side. zones lists the ooa_adm_zone entries of zoneExclusion in authored
   order. screen_ref 1 makes the position relative to reference_screen, the
   programme's reference screen (NULL: the BS.2076 default screen);
   screen_edge_horizontal and screen_edge_vertical give screenEdgeLock. All
   zero means none; a shorter structure lacks the later fields. */
typedef struct {
    uint32_t struct_size, channel_lock;
    uint32_t max_distance_known, reserved;
    double max_distance;
    double divergence, azimuth_range;
    ooa_array zones;
    uint32_t screen_ref, screen_edge_horizontal, screen_edge_vertical, screen_reserved;
    const ooa_adm_screen* reference_screen;
} ooa_adm_object_params;
/* ABI 1.5. One animated value of an IAMF parameter subblock (IAMF section
   7.5) over the begin and end samples of its owner. shape OOA_IAMF_STEP holds
   start; OOA_IAMF_LINEAR moves to end in proportion to the sample;
   OOA_IAMF_BEZIER follows the quadratic Bezier through (begin, start),
   (control_sample, control) and (end, end), whose sample time is itself that
   Bezier, solved for each sample. After the end the value is end (STEP:
   start). A control point at relative time 0 arrives as LINEAR. */
typedef struct {
    uint32_t shape, reserved;
    double start, end, control;
    int64_t control_sample;
} ooa_iamf_curve;
/* ABI 1.5. The position of an OOA_IAMF_MOTION over its begin and end
   samples, held after the end. coordinates OOA_IAMF_POLAR: azimuth and
   elevation in degrees (left and up positive) and the normalized distance
   (0 to 1); LINEAR moves the direction along the shortest great circle and
   the distance linearly (IAMF section 7.5.2), and the three values share
   one shape other than BEZIER. OOA_IAMF_CARTESIAN: x right, y front and z
   up within -1 to 1, each following its own curve; all three STEP or none. */
typedef struct {
    uint32_t struct_size, coordinates;
    ooa_iamf_curve values[3];
} ooa_iamf_position;
/* ABI 1.5. One subblock of an IAMF gain in dB. */
typedef struct {
    uint32_t struct_size, reserved;
    int64_t begin_sample, end_sample;
    ooa_iamf_curve gain_db;
} ooa_iamf_gain_subblock;
/* ABI 1.5. One IAMF gain over a frame (an element mix gain, element gain
   offset or output mix gain): subblocks of ooa_iamf_gain_subblock in time
   order, each beginning where the previous ends, the first at or before the
   frame start and the last ending at or after its end. */
typedef struct {
    uint32_t struct_size, reserved;
    ooa_array subblocks;
} ooa_iamf_gain_track;
/* ABI 1.5. The real spherical harmonic of one HOA signal: order n and degree
   m with |m| <= n (ACN = n * n + n + m). */
typedef struct {
    uint32_t struct_size, order;
    int32_t degree, reserved;
} ooa_hoa_component;
/* ABI 1.5 appends the fractions: an ADM_POLAR or ADM_CARTESIAN endpoint lies
   its fraction (numerator below denominator) before begin_sample or
   end_sample, as in ooa_update_view. Zero fractions and shorter structures
   mean integer endpoints; other kinds take none. The sizes follow, also ABI
   1.5: shorter structures mean point sources, and other kinds take none.
   Last come the ADM_POLAR endpoints' processing parameters, borrowed during
   frame_create; NULL or a shorter structure means none. */
typedef struct {
    uint32_t struct_size, kind;
    int64_t begin_sample, end_sample;
    ooa_endpoint first, last;
    ooa_sample_fraction begin_fraction, end_fraction;
    ooa_extent first_extent, last_extent;
    const ooa_adm_object_params *first_params, *last_params;
    /* ABI 1.5: ADM diffuse (0 to 1) of ADM_POLAR and ADM_CARTESIAN endpoints,
       the share of the power a renderer decorrelates. Shorter structures mean
       none; physical motions take none. */
    double first_diffuse, last_diffuse;
    /* ABI 1.5: the position of an OOA_IAMF_MOTION, borrowed during
       frame_create; first and last are not read for that kind. */
    const ooa_iamf_position* iamf_position;
} ooa_motion;
/* Native values preserve missing values, origins, coarse and differential coded
   operands, refinement in fifth-steps and the alternative temporal divergence. */
typedef struct {
    uint32_t active, basic_mode, render_mode, basic_mask_known, basic_mask, render_mask_known, render_mask;
    uint32_t gain_previous_object, divergence_reused;
    ooa_value gain_db, priority, divergence, divergence_temporal, snap;
    uint32_t temporal_candidate_known, position_known, position_origin, differential;
    ooa_vec3 position;
    int32_t coarse[3];
    ooa_value distance_factor;
    uint32_t delta_known;
    int32_t delta[3];
    ooa_value delta_distance;
    uint32_t precision_known;
    int32_t precision_fifths[3];
    uint32_t base_known, base_origin, base_differential;
    int32_t base_coarse[3];
    ooa_value base_distance;
    uint32_t zones_known, zones_origin, horizontal_zone, elevation_zone;
    uint32_t size_known, size_origin;
    ooa_vec3 size;
    uint32_t screen_known, screen_origin, screen_referenced;
    double screen_factor, depth_factor;
    uint64_t additional_bit_offset, additional_bit_count;
} ooa_oamd_state;
/* An unbound inspect update has element_id zero and a null effective_state.
   OAMD states are indexed by native slot. The current and previous snapshots
   retain their original activation times, including those before this frame. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t element_id;
    uint32_t kind, activation;
    int64_t begin_sample, end_sample;
    ooa_endpoint first, last;
    uint32_t source_index, native_element_index, native_update_index, slot_index;
    uint32_t block_offset_factor, payload_sample_offset, ramp_samples;
    const ooa_oamd_state *native_state, *effective_state;
    uint32_t absolute_time_known, slot_known;
    ooa_slot slot;
    /* ADM_POLAR and ADM_CARTESIAN times are begin_sample/end_sample less
       these fractions. */
    ooa_sample_fraction begin_fraction, end_fraction;
    /* ABI 1.5: ADM endpoint sizes, as in ooa_motion. An extended endpoint
       reports ABI_MISMATCH to a view that ends before them. */
    ooa_extent first_extent, last_extent;
    /* ABI 1.5: ADM_POLAR processing parameters, NULL when an endpoint has
       none; valid while the frame lives. An endpoint with parameters reports
       ABI_MISMATCH to a view that ends before these pointers. */
    const ooa_adm_object_params *first_params, *last_params;
    /* ABI 1.5: ADM diffuse as in ooa_motion. A diffuse endpoint reports
       ABI_MISMATCH to a view that ends before these fields. */
    double first_diffuse, last_diffuse;
    /* ABI 1.5: an OOA_IAMF_MOTION's position, valid while the frame lives;
       NULL for other kinds. first and last then hold its start and end values
       with gain 1. The motion reports ABI_MISMATCH to a view that ends before
       this pointer. */
    const ooa_iamf_position* iamf_position;
} ooa_update_view;
typedef struct {
    OOA_OUT_HEADER;
    const char* format_namespace;
    uint64_t version, payload_id, access_unit;
    uint64_t source_byte_offset, source_bit_offset, bit_count;
    const uint8_t* bytes;
    uint64_t byte_count;
    uint32_t word_swapped;
} ooa_blob_view;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t access_unit, source_byte_offset, source_bit_offset;
    int64_t applies_at, coverage_end;
    uint32_t coverage_end_known, word_swapped;
    uint32_t audio_owner, intersects_frame, prior_unknown_coverage;
    uint32_t object_count, dynamic_count, distribute_bed_channels, alternate_ids_present;
    const uint8_t* payload;
    uint64_t payload_bytes;
    uint32_t issue_count;
    uint32_t applies_at_known;
    uint32_t sample_offset_known, sample_offset, duration_known, group_id_known;
    uint64_t duration, group_id;
    uint32_t codec_data_known, codec_data, discard_unknown;
    uint32_t frame_aligned_known, frame_aligned, create_duplicate, remove_duplicate;
    uint32_t priority_known, priority, proc_allowed_known, proc_allowed;
    uint32_t content_description, dynamic_only, lfe_present, isf_format_known, isf_format;
    uint64_t reserved_bit_offset, reserved_bit_count;
} ooa_source_view;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t issue;
    uint64_t payload_bit;
} ooa_issue_view;
typedef struct {
    uint32_t mode;
    ooa_value centre_db, surround_db, height_db, balance_top_bottom, balance_listener;
} ooa_trim_config;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t source_index, native_element_index, id, alternate_id, discard_unknown;
    uint64_t body_bit_offset, body_bit_count;
    uint32_t trim_present, warp_mode, trim_mode, trim_reserved;
    const ooa_trim_config* trim_configs;
    uint32_t trim_count;
    const uint8_t* disable_for_object;
    uint32_t disable_count;
} ooa_control_view;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t kind, applied, policy;
    double linear;
    uint32_t raw_x, raw_y;
    uint32_t ramp_known;
    double start_linear;
    int64_t begin_sample, end_sample;
    /* A clip record exposes the parsed raw_x/raw_y operands and selected policy.
       linear is valid when applied is set. ramp_known covers the start and
       sample bounds. Backend records: parameter holds the configured control;
       applied is zero for disabled DRC, dialnorm and heavy compression. */
    uint32_t parameter_known;
    double parameter;
} ooa_gain_view;
enum { OOA_GAIN_CLIP, OOA_GAIN_DRC_SCALE, OOA_GAIN_TARGET_LEVEL, OOA_GAIN_HEAVY_COMPRESSION };
typedef struct {
    uint32_t struct_size;
    uint64_t signal_id;
    const float* samples;
    uint32_t sample_stride;
} ooa_plane_desc;
typedef struct ooa_adm_direct_speaker_desc ooa_adm_direct_speaker_desc;
/* ABI 1.5 appends adm_direct_speaker: an OOA_ADM_DIRECT_SPEAKER element names
   one signal and its native fields, without speakers or motions. */
typedef struct {
    uint32_t struct_size, kind;
    uint64_t element_id;
    const uint64_t* signal_ids;
    uint32_t signal_count;
    ooa_array speakers, motions;
    uint32_t surround_side_pair;
    const ooa_adm_direct_speaker_desc* adm_direct_speaker;
    /* ABI 1.5: the IAMF gains of an OBJECT, a DIRECT_SPEAKERS bed or an HOA
       element as in ooa_element_view, borrowed during frame_create. */
    ooa_array iamf_gains;
    /* ABI 1.5: an OOA_HOA element names its signals with one
       ooa_hoa_component each, in signal_ids order, and their normalisation,
       without speakers or motions. */
    ooa_array hoa_components;
    uint32_t hoa_normalization, reserved_hoa;
} ooa_element_desc;
typedef struct {
    uint32_t struct_size, required_flags;
    uint64_t epoch;
    uint32_t sample_rate, sample_count;
    int64_t start_sample;
    ooa_range codec_valid;
    ooa_array planes, elements;
} ooa_frame_desc;
/* Custom targets supply actual speaker roles and geometry in PCM order.
   Named layouts expand the published nominal geometry. Screen bottom-left,
   width and height use OAMD room coordinates (x right, y rear, z up).
   The optional verified ISF matrix set is compiled into the renderer. */
typedef struct {
    uint32_t struct_size, required_flags, profile, sample_rate;
    uint64_t epoch;
    uint32_t layout;
    ooa_array speakers;
    uint32_t screen_known;
    ooa_vec3 screen_bottom_left;
    double screen_width, screen_height;
    uint32_t cold_start_first_target;
    uint32_t reserved_v1_padding;
    /* OOA_OAMD_PROFILE defaults to S420_S448_V2. Set known to 1 and supply
       the full native_profile field to select an algorithm. An unavailable
       selection or a selection on OOA_SCENE_PROFILE returns OOA_UNSUPPORTED. */
    uint32_t native_profile_known, native_profile;
    /* ABI 1.5, OOA_SCENE_PROFILE: the reproduction screen for ADM screenRef
       and screenEdgeLock. OOA_ADM_SCREEN_DEFAULT is the BS.2076 default
       screen, OOA_ADM_SCREEN_GIVEN the one in adm_screen, and with
       OOA_ADM_SCREEN_NONE neither changes a position. An invalid screen
       returns OOA_INVALID_ARGUMENT. */
    uint32_t adm_screen_mode, adm_screen_reserved;
    const ooa_adm_screen* adm_screen;
    /* ABI 1.5, OOA_SCENE_PROFILE: 1 decorrelates the diffuse part of ADM
       objects (BS.2127). All output is then delayed by delay_samples (255) of
       ooa_render_result, and renderer_drain reports NEED_OUTPUT for the
       511-sample tail that renderer_drain_audio delivers. Without it a
       diffuse object returns OOA_UNSUPPORTED. Targets other than the named
       layouts return OOA_UNSUPPORTED. */
    uint32_t decorrelation, decorrelation_reserved;
} ooa_render_config;
enum { OOA_ADM_SCREEN_DEFAULT, OOA_ADM_SCREEN_GIVEN, OOA_ADM_SCREEN_NONE };
/* Each channel needs (frame_capacity-1)*sample_stride+1 writable floats when
   capacity is positive. Samples may be interleaved via disjoint stride
   sequences. Destination samples must be distinct from each other and from
   the immutable input frame. */
typedef struct {
    uint32_t struct_size, channel_count, frame_capacity;
    float* const* planes;
    const uint32_t* sample_strides; /* NULL = all 1 */
} ooa_audio_buffer;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t required_frames, committed_frames, output_frames;
    int64_t start_sample;
    uint64_t epoch;
    ooa_range codec_valid;
    uint32_t delay_samples, filter_tail;
    /* Actual native renderer instance, when present. */
    uint32_t native_profile_known, native_profile;
} ooa_render_result;

/* ABI 1.2: the access unit at the start of an E-AC-3/AC-3 byte stream, framed
   as the byte-stream decoder frames it, and the programmes it carries (ETSI TS
   102 366 F.2). bytes must start at a syncframe of independent substream 0.
   at_end says that no bytes follow; otherwise the unit is complete only once
   the next unit's first syncframe header is in bytes. A host lists the
   programmes of a stream with the first unit and finds where later units
   start for seeking; nothing is decoded and no state is kept. */
typedef struct {
    uint32_t struct_size, required_flags;
    const uint8_t* bytes;
    uint64_t byte_count;
    uint32_t at_end, reserved;
} ooa_probe_input;
enum { OOA_PROGRAMME_INDEPENDENT, OOA_PROGRAMME_CONVERTED_FROM_AC3, OOA_PROGRAMME_AC3_CORE };
/* Programme ID i is presentation_source_id i of ooa_decoder_config. */
typedef struct {
    uint32_t stream_type, dependent_substreams;
} ooa_programme_info;
/* On OK every field describes the unit. NEED_INPUT asks for more bytes.
   TRUNCATED, CORRUPT or UNSUPPORTED report the failing syncframe's offset in
   error_byte_offset (and the end of bytes for an incomplete unit). */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t byte_count;
    uint32_t sample_rate, sample_count, syncframe_count, time_groups;
    uint32_t programme_count, dependent_substreams;
    ooa_programme_info programmes[8];
    uint64_t error_byte_offset;
} ooa_access_unit_info;

/* ABI 1.3. Raw descriptor OBUs followed by temporal units. Zero config selects
   the first presentation. start_sample is the media sample of the first input
   unit, including any preroll. reset starts a new descriptor generation.
   ABI 1.5 appends the playback layout as an IAMF sound_system (IAMF 3.7.5).
   A scalable channel element uses the matching layer or the first layer
   covering the playback layout's horizontal, LFE and height channels
   (IAMF 7.2), plus bottom channel coverage in OOA. It uses the highest layer
   when no layer covers the layout or when playback_sound_system_known is 0. */
typedef struct ooa_iamf_reader ooa_iamf_reader;
typedef struct {
    uint32_t struct_size, required_flags, presentation_id_known, presentation_id;
    uint64_t epoch;
    int64_t start_sample;
    uint32_t playback_sound_system_known, playback_sound_system;
} ooa_iamf_config;
enum { OOA_IAMF_CHANNEL, OOA_IAMF_SCENE, OOA_IAMF_OBJECT };
enum { OOA_IAMF_ELEMENT_GAIN, OOA_IAMF_POSITION, OOA_IAMF_OUTPUT_GAIN };
enum { OOA_IAMF_MIX_GAIN, OOA_IAMF_POLAR, OOA_IAMF_CARTESIAN };
enum { OOA_IAMF_STEP, OOA_IAMF_LINEAR, OOA_IAMF_BEZIER };
/* Native counts. frame_info.element_count counts generic scene elements.
   binding_message, signal pointers and all frame views live with the frame. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t element_count, sub_mix_count;
    ooa_status binding_status;
    const char* binding_message;
} ooa_iamf_frame_view;
/* first_signal indexes frame_signal. element_id and loudspeaker_layout are
   original IAMF IDs; zero is a valid ID. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t element_id, type, sub_mix, first_signal, signal_count;
    uint32_t loudspeaker_layout_known, loudspeaker_layout;
    uint32_t headphones_rendering_mode, binaural_filter_profile, position_known;
    uint32_t gain_offset_known;
    double gain_offset_db;
} ooa_iamf_element_view;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t id, rate, type, defaulted, subblock_count;
} ooa_iamf_parameter_view;
typedef struct {
    double start, end, control, control_relative_time;
} ooa_iamf_animated_value;
/* Half-open epoch sample interval and original parameter-clock ticks.
   values[object][component]: gain in dB, polar degrees (left/up positive)
   and normalized distance, or normalized Cartesian x/y/z. ABI 1.5 appends
   control_samples: for a BEZIER subblock the epoch sample of each value's
   control point (IAMF section 7.5.3), otherwise begin_sample. A control point
   at relative time 0 makes that value's curve linear. */
typedef struct {
    OOA_OUT_HEADER;
    int64_t begin_sample, end_sample, block_start_sample;
    uint64_t begin_tick, duration_ticks;
    uint32_t animation, count;
    ooa_iamf_animated_value values[2][3];
    int64_t control_samples[2][3];
} ooa_iamf_subblock_view;
/* target uses OOA_STEREO, OOA_5_1, OOA_7_1, OOA_5_1_4, OOA_7_1_4,
   OOA_9_1_6 or OOA_BINAURAL. Sample rate and block size come from the frame. */
typedef struct {
    uint32_t struct_size, required_flags, target, position_unit_samples;
} ooa_oar_config;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t channel_count, delay_samples, tail_samples, position_update_samples;
} ooa_oar_info;
typedef struct {
    OOA_OUT_HEADER;
    const char* name;
    uint32_t speaker_known;
    ooa_speaker speaker;
} ooa_oar_channel_view;

/* Read an entire nonempty byte range or return a non-OK status. The context and
   callback remain borrowed until reader destruction. Input/config descriptors
   and programme_id are borrowed only during open. */
typedef struct ooa_adm_reader ooa_adm_reader;
typedef struct ooa_adm_metadata ooa_adm_metadata;
typedef ooa_status (OOA_CALL *ooa_adm_read_at)(void* context, uint64_t offset, uint8_t* dst, uint64_t size);
typedef struct {
    uint32_t struct_size, required_flags;
    void* context;
    ooa_adm_read_at read_at;
    uint64_t byte_count;  /* Fixed source extent, at most INT64_MAX. */
} ooa_adm_input;
typedef struct {
    uint32_t struct_size;
    uint64_t max_axml_bytes, max_xml_expanded_name_bytes, max_xml_nodes, max_xml_depth,
        max_graph_depth, max_expanded_paths, max_time_digits, max_binding_work,
        max_compiled_blocks, max_compiled_items, max_endpoint_checks, max_frame_metadata_bytes,
        max_container_chunks;
    uint32_t max_chna_slots, max_ds64_entries;
    uint64_t max_pcm_bytes_per_read;
} ooa_adm_limits;
/* ABI 1.5 appends complementary_objects: at most one audioObject ID per
   complementary group (audioComplementaryObjectIDRef), the member presented
   instead of the group's default; borrowed during open. Before sending a
   nonempty choice, verify that the negotiated ooa_api_v1 written_size covers
   adm_complementary_group and that its pointer is non-NULL. An ID outside the
   groups, a second choice in one group or a choice that the presentation does
   not reach returns OOA_INVALID_ARGUMENT. */
typedef struct {
    uint32_t struct_size, required_flags;
    const char* programme_id;
    uint64_t epoch;
    const ooa_adm_limits* limits;
    const char* const* complementary_objects;
    uint32_t complementary_object_count, complementary_reserved;
} ooa_adm_config;
enum { OOA_ADM_STAGE_CONTAINER, OOA_ADM_STAGE_XML, OOA_ADM_STAGE_BINDING, OOA_ADM_STAGE_TIMELINE, OOA_ADM_STAGE_READER };
/* Byte offsets use the container or AXML origin. XML lines are one-based,
   columns and CHNA rows are zero-based. Callback I/O reports the first byte
   of the requested range. */
typedef struct {
    OOA_OUT_HEADER;
    ooa_status status;
    uint32_t stage, byte_known, xml_line_known, xml_column_known, chna_row_known;
    uint64_t byte_offset, xml_line, xml_column;
    uint32_t chna_row;
    uint64_t message_bytes;  /* Full UTF-8 message length excluding NUL. */
    char message[256];       /* Always NUL terminated when written. */
} ooa_adm_diagnostic;
enum { OOA_PCM_INTEGER, OOA_PCM_FLOAT };
/* bits_per_sample is the container word. ABI 1.5 appends sample_format
   (OOA_PCM_INTEGER or OOA_PCM_FLOAT) and the bits carrying signal, which an
   integer word may pad below. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t sample_rate, channels, bits_per_sample, declared_programme_frames_known, explicit_version_known, explicit_version;
    uint64_t source_frames, readable_frames, declared_programme_frames, programme_count, element_count;
    const char *profile, *selected_programme;
    const uint8_t* axml;
    uint64_t axml_bytes;
    uint32_t sample_format, valid_bits_per_sample;
    /* ABI 1.5: 1 when a selected Objects block has a nonzero diffuse, which a
       scene renderer renders only with decorrelation. */
    uint32_t diffuse, diffuse_reserved;
    /* ABI 1.5: complementary groups the presentation reaches; see
       adm_complementary_group. */
    uint64_t complementary_group_count;
} ooa_adm_metadata_view;
typedef struct {
    OOA_OUT_HEADER;
    const char *id, *name, *start, *end;
} ooa_adm_programme_view;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t element_id, signal_id;
    const char *content_id, *channel_id, *uid;
    uint64_t content_occurrence, object_path_count, pack_path_count, pack_instance, slot;
    uint32_t physical_track_known, physical_track, chna_row_known, chna_row;
} ooa_adm_binding_view;
enum { OOA_ADM_OBJECT_PATH, OOA_ADM_PACK_PATH };
/* ABI 1.5 appends alternative_value_set: on an object path, the object's
   alternativeValueSet that the programme or content activates on this path,
   whose values replace the object's own; NULL when none. */
typedef struct {
    OOA_OUT_HEADER;
    const char *id;
    uint64_t occurrence;  /* object references only, zero for pack path */
    const char* alternative_value_set;
} ooa_adm_path_view;
/* ABI 1.5. A set of mutually exclusive objects that the presentation reaches:
   members lists the default first and the others in authored order;
   selected is the default or the member ooa_adm_config chose. */
typedef struct {
    OOA_OUT_HEADER;
    const char* const* members;
    uint64_t member_count;
    const char* selected;
} ooa_adm_complementary_group_view;
typedef struct { uint32_t present; double value; } ooa_adm_optional_double;
/* ABI 1.5. The fields of ooa_adm_direct_speaker_view, as a host creates an
   ADM DirectSpeakers element: polar position (degrees, left and up positive),
   linear amplitude gain, optional bounds and frequencies (Hz), an optional
   common pack ID and the speaker labels in authored order. Strings are copied
   during frame_create. A Cartesian block sets cartesian to 1 and gives the ADM
   X/Y/Z as authored in cartesian_position; it has no bounds, and the polar
   position is not used (a reader leaves it at 0, 0, 1). */
struct ooa_adm_direct_speaker_desc {
    uint32_t struct_size, reserved;
    double azimuth, elevation, distance, gain;
    ooa_adm_optional_double azimuth_min, azimuth_max, elevation_min, elevation_max,
        distance_min, distance_max, low_pass, high_pass;
    const char* common_pack_id;
    const char* const* speaker_labels;
    uint64_t speaker_label_count;
    uint32_t cartesian, cartesian_reserved;
    ooa_vec3 cartesian_position;
    /* ABI 1.5: BS.2076-3 jumpPosition gain automation. When gain_ramp is 1 the
       gain moves linearly from ramp_first_gain at ramp_begin_sample to gain at
       ramp_end_sample, each less its fraction as in ooa_update_view, and holds
       after; the routing is the same throughout. */
    uint32_t gain_ramp, gain_ramp_reserved;
    int64_t ramp_begin_sample, ramp_end_sample;
    ooa_sample_fraction ramp_begin_fraction, ramp_end_fraction;
    double ramp_first_gain;
    /* ABI 1.5: screenEdgeLock of a polar position, as OOA_ADM_EDGE values. */
    uint32_t screen_edge_horizontal, screen_edge_vertical;
};
typedef struct {
    OOA_OUT_HEADER;
    uint64_t signal_id;
    double azimuth, elevation, distance, gain;
    ooa_adm_optional_double azimuth_min, azimuth_max, elevation_min, elevation_max,
        distance_min, distance_max, low_pass, high_pass;
    const char* common_pack_id;
    const char* const* speaker_labels;
    uint64_t speaker_label_count;
    /* ABI 1.5 appends the Cartesian, gain ramp and screen edge fields
       described for the desc. A Cartesian, ramped or edge-locked block
       reports ABI_MISMATCH to a view that ends before its fields. */
    uint32_t cartesian, cartesian_reserved;
    ooa_vec3 cartesian_position;
    uint32_t gain_ramp, gain_ramp_reserved;
    int64_t ramp_begin_sample, ramp_end_sample;
    ooa_sample_fraction ramp_begin_fraction, ramp_end_fraction;
    double ramp_first_gain;
    uint32_t screen_edge_horizontal, screen_edge_vertical;
} ooa_adm_direct_speaker_view;

/* ABI 1.5. The descriptor OBUs at the start of an IA sequence, whatever their
   codecs, and what the reader makes of each mix presentation, before anything
   is decoded. The probe bytes begin the stream; at_end says that no bytes
   follow. NEED_INPUT asks for more bytes. The catalogue copies what it
   reports; view pointers stay valid until iamf_catalogue_release. */
typedef struct ooa_iamf_catalogue ooa_iamf_catalogue;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t primary_profile, additional_profile, codec_count, element_count, presentation_count, reserved;
    uint64_t descriptor_bytes; /* Where the first data OBU begins. */
} ooa_iamf_catalogue_view;
/* codec is the IAMF codec_id four-character code (ipcm, Opus, mp4a, fLaC);
   decoded says whether this library decodes it. LPCM and FLAC carry their own
   rate and sample size, AAC-LC its rate when its decoder config is one IAMF
   allows; Opus is timed at 48 kHz. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t id, samples_per_frame;
    const char* codec;
    int32_t roll_distance;
    uint32_t decoded, sample_rate_known, sample_rate, sample_size_known, sample_size;
} ooa_iamf_codec_view;
/* type is OOA_IAMF_CHANNEL, OOA_IAMF_SCENE or OOA_IAMF_OBJECT. channels count
   the highest layer, the objects or the ambisonics output; a channel element
   gives its layers and the highest layer's IAMF loudspeaker_layout. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t id, type, codec_config_id, channels, layers, loudspeaker_layout_known, loudspeaker_layout;
    uint32_t substream_count;
    const uint32_t* substreams;
} ooa_iamf_audio_element_view;
typedef struct {
    const char *language, *text;
} ooa_iamf_label;
/* support is OOA_OK when an ooa_iamf_reader created for this presentation
   configures it from these descriptors; otherwise it is the status the reader
   reports, with its stage (OOA_STAGE_IAMF_*), element and message. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t id, label_count, sub_mix_count;
    const ooa_iamf_label* labels;
    ooa_status support;
    uint32_t support_stage, support_element_known, support_element;
    const char* support_message;
} ooa_iamf_presentation_view;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t element_count, layout_count, output_mix_gain_parameter_id;
    double default_output_mix_gain_db;
} ooa_iamf_sub_mix_view;
/* annotations hold one string per presentation label, in label order. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t element_id, headphones_rendering_mode, binaural_filter_profile, mix_gain_parameter_id;
    double default_mix_gain_db;
    const char* const* annotations;
    uint32_t annotation_count;
} ooa_iamf_mix_element_view;
/* layout_type 2 names the IAMF sound_system of a loudspeaker layout, 3 is binaural. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t layout_type, sound_system_known, sound_system;
} ooa_iamf_layout_view;

/* ABI 1.5. IAMF tracks of an ISO base media file (IAMF section 6), read through
   the read_at contract of ooa_adm_input. Zero limits select the defaults.
   Opening reads only box structure and sample tables. For each run of
   consecutive samples sharing a sample entry, the host feeds that entry's
   descriptors followed by the sample bytes to an ooa_iamf_reader. A successful
   open returns a handle listing every track, including when iamf_track_count
   (the readable IAMF track count) is zero.
   Each unreadable IAMF track has its own diagnostic in its view. The handle
   keeps copies and needs no callback after open. */
typedef struct ooa_iamf_mp4 ooa_iamf_mp4;
typedef struct {
    uint32_t struct_size, required_flags;
    void* context;
    ooa_adm_read_at read_at;
    uint64_t byte_count;
    uint64_t max_box_bytes, max_samples; /* 'moov' and each 'moof' in memory; samples per track. */
    uint32_t max_depth, reserved;
} ooa_iamf_mp4_input;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t movie_timescale, track_count, iamf_track_count, reserved;
} ooa_iamf_mp4_view;
/* index is the track's position in 'moov'. readable marks an IAMF track whose
   samples can be read; the fields from timescale on describe it. status, error
   offset and message say why another IAMF track cannot be read. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t index, track_id, iamf, readable;
    ooa_status status;
    uint32_t sample_entry_count;
    uint64_t error_offset;
    const char* message;
    const char* handler;
    const char* const* sample_entries;
    uint32_t timescale, fragmented;
    uint64_t sample_count;
    uint32_t edit_count, roll_known;
    int32_t roll_distance;
    uint32_t roll_implied;
    uint64_t roll_samples;
    const uint8_t* descriptors;
    uint64_t descriptor_bytes, descriptors_offset; /* Of the first sample entry. */
} ooa_iamf_mp4_track_view;
/* Offset in the file; duration and decode time in the track timescale, the
   duration without samples trimmed at the end (IAMF section 6.2.2). entry is
   the sample's 'stsd' entry (from 0) and descriptors its configOBUs, owned by
   the handle: where consecutive samples change entry, a new IA sequence
   begins with that entry's descriptors (IAMF section 6.2.3). */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t size, duration;
    uint64_t offset, decode_time;
    uint32_t entry, reserved;
    const uint8_t* descriptors;
    uint64_t descriptor_bytes, descriptors_offset;
} ooa_iamf_mp4_sample_view;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t segment_duration; /* Movie timescale. */
    int64_t media_time;        /* Track timescale; -1 marks an empty edit. */
} ooa_iamf_mp4_edit_view;
/* sample holds decode_time (the last one starting at or before it); decoding
   from preroll_sample, |roll_distance| samples earlier (IAMF section 3.5) but
   not before the first sample of its run of one sample entry, makes the frames
   from sample on exact. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t sample, preroll_sample, preroll_decode_time;
} ooa_iamf_mp4_locate_view;

/* create/receive clear the output handle before validation. Frame getters,
   retain and release may run concurrently while the caller owns a reference.
   pending_config views survive repeated reads and finish until their pending
   event is accepted, reset, destroyed or fails. Renderer process commits a
   whole frame. BUFFER_TOO_SMALL reports required_frames for a retry. Drain
   closes a renderer without a pending tail and returns END; one with a tail
   (OAR, or a decorrelating scene renderer after a frame) reports NEED_OUTPUT
   and renderer_drain_audio delivers it. All processing is worker-side. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t abi_major, abi_minor, reserved;
    ooa_status(OOA_CALL* query_capability)(const ooa_capability_query*, ooa_capability_info*);
    ooa_status(OOA_CALL* decoder_create)(const ooa_decoder_config*, ooa_decoder**);
    void(OOA_CALL* decoder_destroy)(ooa_decoder*);
    ooa_status(OOA_CALL* decoder_push)(ooa_decoder*, const ooa_input*, uint64_t*);
    ooa_status(OOA_CALL* decoder_receive)(ooa_decoder*, ooa_frame**);
    ooa_status(OOA_CALL* decoder_finish)(ooa_decoder*);
    ooa_status(OOA_CALL* decoder_reset)(ooa_decoder*, uint64_t);
    ooa_status(OOA_CALL* decoder_pending_config)(const ooa_decoder*, ooa_stream_config*);
    ooa_status(OOA_CALL* decoder_accept_config)(ooa_decoder*, uint64_t, uint64_t);
    ooa_status(OOA_CALL* decoder_diagnostic)(const ooa_decoder*, ooa_diagnostic*);
    ooa_status(OOA_CALL* frame_create)(const ooa_frame_desc*, ooa_frame**);
    void(OOA_CALL* frame_retain)(const ooa_frame*);
    void(OOA_CALL* frame_release)(const ooa_frame*);
    ooa_status(OOA_CALL* frame_info)(const ooa_frame*, ooa_frame_info*);
    ooa_status(OOA_CALL* frame_signal)(const ooa_frame*, uint32_t, ooa_signal_view*);
    ooa_status(OOA_CALL* frame_element)(const ooa_frame*, uint32_t, ooa_element_view*);
    ooa_status(OOA_CALL* frame_update)(const ooa_frame*, uint32_t, ooa_update_view*);
    ooa_status(OOA_CALL* frame_blob)(const ooa_frame*, uint32_t, ooa_blob_view*);
    ooa_status(OOA_CALL* renderer_create)(const ooa_render_config*, ooa_renderer**);
    void(OOA_CALL* renderer_destroy)(ooa_renderer*);
    ooa_status(OOA_CALL* renderer_process)(ooa_renderer*, const ooa_frame*, const ooa_audio_buffer*,
                                           ooa_render_result*);
    ooa_status(OOA_CALL* renderer_drain)(ooa_renderer*, ooa_render_result*);
    ooa_status(OOA_CALL* renderer_reset)(ooa_renderer*, uint64_t);
    ooa_status(OOA_CALL* renderer_diagnostic)(const ooa_renderer*, ooa_diagnostic*);
    ooa_status(OOA_CALL* frame_source)(const ooa_frame*, uint32_t, ooa_source_view*);
    ooa_status(OOA_CALL* frame_issue)(const ooa_frame*, uint32_t source, uint32_t index, ooa_issue_view*);
    ooa_status(OOA_CALL* frame_control)(const ooa_frame*, uint32_t, ooa_control_view*);
    ooa_status(OOA_CALL* frame_gain)(const ooa_frame*, uint32_t, ooa_gain_view*);
    ooa_status(OOA_CALL* renderer_speaker)(const ooa_renderer*, uint32_t, ooa_speaker_view*);
    /* ABI 1.2 */
    ooa_status(OOA_CALL* access_unit_probe)(const ooa_probe_input*, ooa_access_unit_info*);
    /* ABI 1.3. On BUFFER_TOO_SMALL, presentations writes the needed count. */
    ooa_status(OOA_CALL* iamf_presentations)(const ooa_probe_input*, uint32_t* ids, uint32_t capacity, uint32_t* count);
    ooa_status(OOA_CALL* iamf_reader_create)(const ooa_iamf_config*, ooa_iamf_reader**);
    void(OOA_CALL* iamf_reader_destroy)(ooa_iamf_reader*);
    /* Advance by consumed_bytes. NEED_OUTPUT: receive before retrying the
       suffix. OK: all bytes accepted and a frame is ready. NEED_INPUT: all
       bytes accepted, no frame yet. Finish then receive through END. */
    ooa_status(OOA_CALL* iamf_reader_push)(ooa_iamf_reader*, const uint8_t*, uint32_t byte_count, uint32_t* consumed_bytes);
    ooa_status(OOA_CALL* iamf_reader_receive)(ooa_iamf_reader*, ooa_frame**);
    ooa_status(OOA_CALL* iamf_reader_finish)(ooa_iamf_reader*);
    ooa_status(OOA_CALL* iamf_reader_reset)(ooa_iamf_reader*, const ooa_iamf_config*);
    ooa_status(OOA_CALL* iamf_reader_diagnostic)(const ooa_iamf_reader*, ooa_diagnostic*);
    ooa_status(OOA_CALL* iamf_frame)(const ooa_frame*, ooa_iamf_frame_view*);
    ooa_status(OOA_CALL* iamf_element)(const ooa_frame*, uint32_t index, ooa_iamf_element_view*);
    /* ELEMENT_GAIN/POSITION index a native element; OUTPUT_GAIN indexes a sub-mix. */
    ooa_status(OOA_CALL* iamf_parameter)(const ooa_frame*, uint32_t scope, uint32_t owner_index, ooa_iamf_parameter_view*);
    ooa_status(OOA_CALL* iamf_subblock)(const ooa_frame*, uint32_t scope, uint32_t owner_index, uint32_t index, ooa_iamf_subblock_view*);
    /* The frame supplies the selected presentation and decoder generation.
       Diagnostic is optional. A create failure's message has static lifetime. */
    ooa_status(OOA_CALL* oar_create)(const ooa_oar_config*, const ooa_frame*, ooa_renderer**, ooa_diagnostic*);
    ooa_status(OOA_CALL* oar_info)(const ooa_renderer*, ooa_oar_info*);
    ooa_status(OOA_CALL* oar_channel)(const ooa_renderer*, uint32_t index, ooa_oar_channel_view*);
    /* Returns OK once when tail PCM exists, then END. Output begins after the
       last full process block. The response to the last valid input ends at
       that valid range's exclusive end plus tail_samples. Insufficient capacity
       reports required_frames and preserves the tail for a retry. */
    ooa_status(OOA_CALL* renderer_drain_audio)(ooa_renderer*, const ooa_audio_buffer*, ooa_render_result*);
    /* ABI 1.4. A NULL config or a zero limit selects the reader defaults. Optional diagnostic
       storage belongs to the caller. A successful read transfers one frame ref.
       END and failure return no frame. Seek accepts readable EOF. After an I/O
       error, seek to the current position to resume there with the chosen epoch.
       Each metadata query returns an independently owned handle; its view
       pointers remain valid until adm_metadata_release. Native DirectSpeakers
       use the same element index as frame_element. */
    ooa_status(OOA_CALL* adm_reader_open)(const ooa_adm_input*, const ooa_adm_config*, ooa_adm_reader**, ooa_adm_diagnostic*);
    void(OOA_CALL* adm_reader_destroy)(ooa_adm_reader*);
    ooa_status(OOA_CALL* adm_reader_read)(ooa_adm_reader*, uint32_t max_frames, ooa_frame**, ooa_adm_diagnostic*);
    ooa_status(OOA_CALL* adm_reader_seek)(ooa_adm_reader*, uint64_t sample, uint64_t new_epoch, ooa_adm_diagnostic*);
    ooa_status(OOA_CALL* adm_reader_position)(const ooa_adm_reader*, uint64_t* sample);
    ooa_status(OOA_CALL* adm_reader_metadata)(const ooa_adm_reader*, ooa_adm_metadata**);
    void(OOA_CALL* adm_metadata_release)(ooa_adm_metadata*);
    ooa_status(OOA_CALL* adm_metadata_info)(const ooa_adm_metadata*, ooa_adm_metadata_view*);
    ooa_status(OOA_CALL* adm_programme)(const ooa_adm_metadata*, uint64_t index, ooa_adm_programme_view*);
    ooa_status(OOA_CALL* adm_binding)(const ooa_adm_metadata*, uint64_t index, ooa_adm_binding_view*);
    ooa_status(OOA_CALL* adm_binding_path)(const ooa_adm_metadata*, uint64_t binding_index, uint32_t kind, uint64_t index, ooa_adm_path_view*);
    ooa_status(OOA_CALL* adm_direct_speaker)(const ooa_frame*, uint32_t element_index, ooa_adm_direct_speaker_view*);
    /* ABI 1.5. Create and open clear the output handle. Their optional
       diagnostic reports a failure; its message stays valid until the next
       catalogue create or MP4 open on the same thread. Indices start at 0. */
    ooa_status(OOA_CALL* iamf_catalogue_create)(const ooa_probe_input*, ooa_iamf_catalogue**, ooa_diagnostic*);
    void(OOA_CALL* iamf_catalogue_release)(ooa_iamf_catalogue*);
    ooa_status(OOA_CALL* iamf_catalogue_info)(const ooa_iamf_catalogue*, ooa_iamf_catalogue_view*);
    ooa_status(OOA_CALL* iamf_codec)(const ooa_iamf_catalogue*, uint32_t index, ooa_iamf_codec_view*);
    ooa_status(OOA_CALL* iamf_audio_element)(const ooa_iamf_catalogue*, uint32_t index, ooa_iamf_audio_element_view*);
    ooa_status(OOA_CALL* iamf_presentation)(const ooa_iamf_catalogue*, uint32_t index, ooa_iamf_presentation_view*);
    ooa_status(OOA_CALL* iamf_sub_mix)(const ooa_iamf_catalogue*, uint32_t presentation, uint32_t index,
                                       ooa_iamf_sub_mix_view*);
    ooa_status(OOA_CALL* iamf_mix_element)(const ooa_iamf_catalogue*, uint32_t presentation, uint32_t sub_mix,
                                           uint32_t index, ooa_iamf_mix_element_view*);
    ooa_status(OOA_CALL* iamf_mix_layout)(const ooa_iamf_catalogue*, uint32_t presentation, uint32_t sub_mix,
                                          uint32_t index, ooa_iamf_layout_view*);
    ooa_status(OOA_CALL* iamf_mp4_open)(const ooa_iamf_mp4_input*, ooa_iamf_mp4**, ooa_diagnostic*);
    void(OOA_CALL* iamf_mp4_release)(ooa_iamf_mp4*);
    ooa_status(OOA_CALL* iamf_mp4_info)(const ooa_iamf_mp4*, ooa_iamf_mp4_view*);
    ooa_status(OOA_CALL* iamf_mp4_track)(const ooa_iamf_mp4*, uint32_t index, ooa_iamf_mp4_track_view*);
    /* track is the 'moov' position of a readable IAMF track. */
    ooa_status(OOA_CALL* iamf_mp4_sample)(const ooa_iamf_mp4*, uint32_t track, uint64_t index, ooa_iamf_mp4_sample_view*);
    ooa_status(OOA_CALL* iamf_mp4_edit)(const ooa_iamf_mp4*, uint32_t track, uint32_t index, ooa_iamf_mp4_edit_view*);
    /* NOT_FOUND when decode_time lies at or after the end of the last sample. */
    ooa_status(OOA_CALL* iamf_mp4_locate)(const ooa_iamf_mp4*, uint32_t track, uint64_t decode_time,
                                          ooa_iamf_mp4_locate_view*);
    /* View pointers remain valid until adm_metadata_release. */
    ooa_status(OOA_CALL* adm_complementary_group)(const ooa_adm_metadata*, uint64_t index,
                                                  ooa_adm_complementary_group_view*);
} ooa_api_v1;
OOA_PUBLIC ooa_status OOA_CALL ooa_get_api(uint32_t required_major, uint32_t minimum_minor, uint32_t table_size,
                                           void* out_table);
#undef OOA_OUT_HEADER
#ifdef __cplusplus
}
#endif
#endif
