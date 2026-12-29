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
#define OOA_ABI_MINOR 135u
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
typedef struct ooa_render_plan ooa_render_plan;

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
/* ABI 1.27. Linear multiplier on the mix after object smoothing and
   before speaker delay or binaural filtering. List in strictly increasing
   order of positive full-band channel counts. Use the first threshold
   at or above the target (2 for headphones), or the last if exceeded. */
typedef struct {
    uint32_t struct_size, full_band_channels;
    double gain;
} ooa_output_gain;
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
    OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1 = 3,
    /* ABI 1.5: ISF reference v1 with an approximate 9.1.6 ISF matrix. */
    OOA_NATIVE_RENDER_OOA_ISF_916_APPROX_V1 = 4,
    /* ABI 1.93: OOA signed overlap from 7.1.4 for 7.1.6, 9.1.4 and 9.1.6.
       Active ISF requires OOA_CAP_ISF for JOC or OOA_CAP_TRUEHD_ISF for
       TrueHD. Other targets use ISF reference v1. */
    OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1 = 5,
    /* Explicit unit-sphere rendering. OOA_OAMD_PROFILE accepts 1..64 ordered
       speakers via OOA_LAYOUT_CUSTOM. Query the profile before use. */
    OOA_NATIVE_RENDER_OOA_POLAR_V1 = 6
};
/* Stream and frame signal_profile for reconstructed JOC. The original
   48 kHz response is unchanged. The other E-AC-3 rates use the same
   transition in Hz with coefficients fitted for the source clock. */
enum { OOA_SIGNAL_UNSHIFTED, OOA_SIGNAL_PHASE_48K_V1, OOA_SIGNAL_PHASE_HZ_V1 };
/* ABI 1.116. Query OOA_CAP_JOC with this flag alone for phase-shifted
   configurations 3 and 4 at 32, 44.1 and 48 kHz. Query only. */
enum { OOA_JOC_PHASE_RATES = 1u,
       /* ABI 1.125. Query alone for the same physical-frequency model
          at 16, 22.05 and 24 kHz. No resampling. Query only. */
       OOA_JOC_PHASE_HALF_RATES = 2u };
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
    OOA_BINAURAL,
    /* ABI 1.92. Fourteen channels with either top sides or front wides.
       Supported by scene and native OAMD renderers. OAR targets are separate. */
    OOA_7_1_6,
    OOA_9_1_4,
    OOA_9_1,
    OOA_9_1_2_TOP_SIDE,
    OOA_5_1_6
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
    OOA_LFE2,
    /* ABI 1.34. TS 103 491, Table 7-28. */
    OOA_TOP_REAR_CENTRE, OOA_BOTTOM_FRONT_CENTRE, OOA_BOTTOM_FRONT_LEFT, OOA_BOTTOM_FRONT_RIGHT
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
       OOA_CAP_IAMF_DECODE, OOA_CAP_OAR_RENDER, OOA_CAP_ADM_READ, OOA_CAP_SCENE_BINAURAL,
       OOA_CAP_OAMD_BINAURAL, OOA_CAP_OAMD_PREPARE,
       OOA_CAP_TRUEHD_DECODE, OOA_CAP_TRUEHD_RENDER, OOA_CAP_TRUEHD_ISF, OOA_CAP_TRUEHD_BINAURAL,
       OOA_CAP_DTS_DECODE, OOA_CAP_DTS_FIXED_HEIGHTS, OOA_CAP_DTS_UHD_OBJECTS,
       OOA_CAP_AC4_ASF, OOA_CAP_AC4_ASF_MULTICHANNEL, OOA_CAP_MPEGH_FD,
       OOA_CAP_AC4_ASF_SEVEN_CHANNELS, OOA_CAP_MPEGH_FD_DEPENDENT, OOA_CAP_AC4_DIRECT_OBJECTS,
       OOA_CAP_AC4_OAMD, OOA_CAP_MPEGH_FD_SHORT, OOA_CAP_AC4_AJOC_CORE,
       OOA_CAP_AC4_AJOC_OBJECTS, OOA_CAP_AC4_AJOC_WET, OOA_CAP_MPEGH_FD_KBD, OOA_CAP_MPEGH_FD_TNS,
       OOA_CAP_AC4_AJOC_RATES, OOA_CAP_MPEGH_FD_SEPARATE, OOA_CAP_MPEGH_FD_BED,
       OOA_CAP_MPEGH_FD_OBJECTS, OOA_CAP_AC4_AJOC_ADAPTIVE, OOA_CAP_AC4_AJOC_ADAPTIVE_CORE,
       OOA_CAP_MPEGH_FD_SPREAD, OOA_CAP_AC4_DIRECT_QMF,
       OOA_CAP_MPEGH_FD_HOA, OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS, OOA_CAP_MPEGH_FD_MAE,
       OOA_CAP_MPEGH_FD_MAE_POSITION, OOA_CAP_MPEGH_FD_MAE_DOWNMIX,
       OOA_CAP_AC4_OAMD_PRECISION, OOA_CAP_AC4_OAMD_ZONES,
       OOA_CAP_MPEGH_FD_HOA_HIGHER, OOA_CAP_AC4_OAMD_DIVERGENCE,
       OOA_CAP_MPEGH_FD_PREDICTION, OOA_CAP_AC4_AJOC_GROUP_TIMING, OOA_CAP_MPEGH_FD_HOA_DIRECTIONS,
       OOA_CAP_AC4_HFR, OOA_CAP_AC4_PRESENTATION, OOA_CAP_AC4_PLAYBACK, OOA_CAP_MPEGH_FD_HOA_VARIABLE,
       OOA_CAP_MPEGH_FD_HOA_VECTORS, OOA_CAP_AC4_GROUPED_CHANNELS,
       /* ABI 1.89. AC-4 bitstream version 1, configuration 7. Use the
          selected channel, direct object or A-JOC profile as usual. */
       OOA_CAP_AC4_EMBEDDED,
       /* Optional local tables, used with OOA_MPEGH_FD_HOA_VECTORS. */
       OOA_CAP_MPEGH_FD_HOA_HUFFMAN,
       /* ABI 1.90. Independent opt-ins for AC-4 and MPEG-H. */
       OOA_CAP_AC4_OAMD_WIDTH, OOA_CAP_MPEGH_FD_HOA_CODEBOOK,
       /* ABI 1.91. Spatial prediction uses the HOA direction table. */
       OOA_CAP_AC4_OAMD_ANCHORS, OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION,
       OOA_CAP_DTS_UHD_SYNC,
       /* ABI 1.102. Direct objects with a coded LFE, see OOA_AC4_DIRECT_LFE. */
       OOA_CAP_AC4_DIRECT_LFE,
       /* ABI 1.103. Query with zero flags. supported=1: OOA_AC4_DIRECT_OBJECTS
          also accepts a group of several direct object substreams
          (n_lf_substreams > 1), full-band signals in declaration order.
          supported=0: no direct objects, like OOA_CAP_AC4_DIRECT_OBJECTS.
          OOA_UNSUPPORTED (before 1.103): rely on one substream per group.
          No new flag; an LFE still needs OOA_CAP_AC4_DIRECT_LFE. */
       OOA_CAP_AC4_DIRECT_SUBSTREAMS,
       OOA_CAP_TRUEHD_SEGMENTS, /* ABI 1.104, zero flags, independent of rendering. */
       /* ABI 1.105. Optional local tables for frequency-domain prediction. */
       OOA_CAP_MPEGH_FD_FDP,
       /* ABI 1.108. Coded speaker-bed downmix. Query with zero flags for
          passive flat matrices. Query DOWNMIX_EQ and ACTIVE_DOWNMIX separately. */
       OOA_CAP_MPEGH_FD_BED_DOWNMIX,
       /* ABI 1.109. A-JOC Core and Full signal identities. Query with zero flags. */
       OOA_CAP_AC4_AJOC_SLOTS,
       /* ABI 1.109. Signal identities in direct AC-4 object groups. */
       OOA_CAP_AC4_DIRECT_SLOTS,
       /* ABI 1.112. Zero flags. Also query the selected slot mode. */
       OOA_CAP_AC4_DISTRIBUTED_BEDS,
       /* ABI 1.131. Query with zero flags for multiple A-JOC substreams
          within one group. Query adaptive Core or the selected Full mode separately. */
       OOA_CAP_AC4_AJOC_SUBSTREAMS,
       /* ABI 1.132. Query with zero flags for OOA_AC4_AJOC_MAIN.
          ABI 1.135 accepts OOA_AC4_DIRECT_DUAL_LFE as a separate subquery. */
       OOA_CAP_AC4_AJOC_MAIN,
       /* ABI 1.133. Query with zero flags for the grouped main programme. */
       OOA_CAP_AC4_MAIN_GROUPS };
/* ABI 1.6. OAMD_BINAURAL uses a native 7.1.4 render as headphone feeds.
   OAMD_PREPARE covers only the split loudspeaker path below. The general
   OOA_CAP_REALTIME remains false. Query OOA_CAP_OAMD_RENDER for algorithms. */
/* ABI 1.5 adds OOA_CAP_SCENE_BINAURAL: OOA_SCENE_PROFILE renders to
   OOA_BINAURAL through liboar's binaural renderer. */
/* A build query with zero flags and no profile returns OOA_OK with
   supported=1 (available) or 0 (disabled). OOA_UNSUPPORTED means the
   library does not recognise the feature ID. With required flags it can
   also mean an unsupported combination. Read info only on OOA_OK.
   For OOA_CAP_OAMD_RENDER and OOA_CAP_TRUEHD_RENDER, a known profile selects one algorithm. The query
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
    /* ABI 1.27. Borrowed ooa_output_gain entries. Empty means unity.
       Signal samples and per-object gains exclude this factor. */
    ooa_array output_gains;
} ooa_frame_info;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t signal_id;
    const float* samples;
    uint32_t sample_count, sample_stride;
} ooa_signal_view;
/* ABI 1.31. Replace the full-band contribution of a channel bed or HOA
   element over [begin,end) samples relative to the frame. Each term names
   a frame signal and an index in the output speaker array. Its signed
   linear gain includes the source gain. No LFE in the mix bus.
   ABI 1.33 also accepts OOA_OBJECT with only OOA_PHYSICAL_LINEAR motions
   and no IAMF gains. Each term must use the object's own signal. */
typedef struct {
    uint32_t struct_size, output;
    uint64_t signal_id;
    double gain;
} ooa_mix_term;
typedef struct {
    uint32_t struct_size, begin, end, extend, fallback;
    ooa_array speakers; /* ooa_speaker, order defines the output indices. */
    ooa_array terms;    /* ooa_mix_term. Missing terms target zero gain. */
} ooa_layout_mix;
/* ABI 1.34. Ascending, non-overlapping [begin,end) sample intervals
   relative to the frame start. Gaps are allowed. All angles are in
   degrees, from 0 to 360. */
typedef struct {
    uint32_t struct_size, begin, end;
    double first, second;
} ooa_point_spread;
/* OOA_OBJECT with only OOA_PHYSICAL_LINEAR motions and no IAMF gains.
   arc_cap 0 selects width and height, 1 selects a constant-latitude
   horizontal arc and a circular aperture. snap_angle is the full cone
   angle. Matching layout mixes replace panning over their intervals. */
typedef struct {
    uint32_t struct_size, arc_cap;
    double snap_angle;
    ooa_array excluded; /* Named full-band ooa_speaker entries. Positions are optional. */
    ooa_array spreads;  /* ooa_point_spread */
} ooa_point_controls;
/* ABI 1.35. Nonnegative, finite radii normalized to the unit sphere.
   Use ascending, non-overlapping [begin,end) sample intervals relative
   to the frame start. Gaps have radius and radius_aux equal to 1. */
typedef struct {
    uint32_t struct_size, begin, end;
    double radius, radius_aux;
} ooa_point_radius;
/* OOA_OBJECT with only OOA_PHYSICAL_LINEAR motions and no IAMF gains.
   With screen_linked = 1, width_azimuth is the screen's horizontal angle
   in degrees (0,180] and aspect_ratio is positive width/height.
   With screen_linked = 0, both screen values must be zero. */
typedef struct {
    uint32_t struct_size, screen_linked;
    double width_azimuth, aspect_ratio;
    ooa_array radii; /* ooa_point_radius */
} ooa_point_geometry;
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
    /* ABI 1.5: the IAMF gains of an OBJECT, a DIRECT_SPEAKERS bed or an HOA element,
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
    /* ABI 1.9: per-sample exponential smoothing of a physical object's
       loudspeaker gains. Each gain is lambda * previous + (1 - lambda) *
       target, where lambda = gain_smoothing in [0, 1). Zero applies the
       target immediately. The renderer retains the last physical gain
       vector by element_id across consecutive frames, starting from zero
       on reset or introduction. A nonzero value requires a view through
       this field, otherwise frame_element returns OOA_ABI_MISMATCH.
       ABI 1.32 also smooths signed gains of selected layout_mixes on
       OOA_DIRECT_SPEAKERS and OOA_HOA elements. History follows each
       (element_id, signal_id, output speaker) across contiguous matches,
       including the last gain when lambda is zero. Missing terms decay
       toward zero while their signals remain available. A missing signal
       drops its history. Unmatched intervals use ordinary rendering and
       clear this element's matrix history.
       ABI 1.33 physical objects use one gain history for both panning
       and matching layout mixes. Mix gains replace the panner targets,
       including the motion gain. */
    double gain_smoothing;
    /* ABI 1.29. Start this element's smoothing from zero at the start
       of this frame, even if its ID occurred in the preceding frame. */
    uint32_t reset_gain_history;
    /* ABI 1.31. ooa_layout_mix, valid while the frame lives.
       ABI 1.33 DTS-UHD type 6 points each carry their own signal's row.
       For type 7, slot zero holds the shared waveform's row even when
       temporarily inactive. Other slots carry empty rows for the same
       layouts and intervals so the renderer sums the shared feed once. */
    ooa_array layout_mixes;
    /* ABI 1.34. Optional, valid while the frame lives. A shorter view
       returns OOA_ABI_MISMATCH when controls are present. */
    const ooa_point_controls* point_controls;
#if UINTPTR_MAX == UINT32_MAX
    uint32_t reserved_after_controls; /* Covers possible ABI 1.34 tail padding. */
#endif
    /* ABI 1.35. Optional, valid while the frame lives. A shorter view
       returns OOA_ABI_MISMATCH when geometry is present. */
    const ooa_point_geometry* point_geometry;
    /* ABI 1.54. HOA production reference radius (metres), zero when absent.
       Nonzero requires a view that includes this field. */
    double hoa_nfc_ref_dist;
    /* ABI 1.117. Linear amplitudes in signal_ids order, valid while the
       frame lives. NULL for unity throughout. A non-NULL array has
       signal_count entries and requires a view through this field. */
    const double* hoa_component_gains;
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
    /* ABI 1.9: as in ooa_element_view. A shorter descriptor means zero.
       Nonzero requires OOA_FRAME_GAIN_SMOOTHING in ooa_frame_desc.required_flags
       and either OOA_OBJECT with only OOA_PHYSICAL_LINEAR motions or,
       since ABI 1.32, OOA_DIRECT_SPEAKERS or OOA_HOA with nonempty
       layout_mixes and OOA_FRAME_LAYOUT_MIXES. */
    double gain_smoothing;
    /* ABI 1.29. A reset (1) requires positive gain_smoothing and both
       OOA_FRAME_GAIN_SMOOTHING and OOA_FRAME_RESET_GAIN_HISTORY. */
    uint32_t reset_gain_history;
    ooa_array layout_mixes; /* ABI 1.31. Requires OOA_FRAME_LAYOUT_MIXES when populated. */
    /* ABI 1.34. Borrowed during frame_create. A non-null pointer
       requires OOA_FRAME_POINT_CONTROLS in ooa_frame_desc.required_flags. */
    const ooa_point_controls* point_controls;
#if UINTPTR_MAX == UINT32_MAX
    uint32_t reserved_after_controls; /* Covers possible ABI 1.34 tail padding. */
#endif
    /* ABI 1.35. Borrowed during frame_create. A non-null pointer
       requires OOA_FRAME_POINT_GEOMETRY in ooa_frame_desc.required_flags. */
    const ooa_point_geometry* point_geometry;
    /* ABI 1.54. Finite nonnegative radius in metres. A positive radius
       requires OOA_FRAME_HOA_NFC in ooa_frame_desc.required_flags. */
    double hoa_nfc_ref_dist;
    /* ABI 1.117. NULL means unity. Otherwise supply signal_count finite,
       nonnegative linear amplitudes in signal_ids order, borrowed during
       frame_create. Zero mutes the component input. Applied before NFC and
       HOA decoding. Requires OOA_FRAME_HOA_COMPONENT_GAIN. */
    const double* hoa_component_gains;
} ooa_element_desc;
/* Capability queries for OOA_CAP_DTS_UHD_OBJECTS, OOA_CAP_SCENE_RENDER
   and OOA_CAP_SCENE_BINAURAL accept OOA_FRAME_GAIN_SMOOTHING,
   OOA_SCENE_CLONEABLE, OOA_FRAME_RESET_GAIN_HISTORY,
   OOA_LAYOUT_MIX_SMOOTHING and OOA_POINT_LAYOUT_MIXES.
   DTS-UHD also accepts one optional selection (OOA_DTS_SELECT_OBJECTS or
   OOA_DTS_SELECT_UHD_PRESENTATION) and at most one flag each from
   OOA_DTS_UHD_INDEX_*, OOA_DTS_UHD_SCALE_* and OOA_DTS_UHD_NEW_POINT_*.
   DTS-UHD accepts OOA_DTS_UHD_BED_MASK_ORDER and query-only flags
   OOA_DTS_UHD_HOA and OOA_DTS_UHD_REM.
   Both scene renderers accept OOA_FRAME_OUTPUT_GAINS and
   OOA_FRAME_LAYOUT_MIXES in capability queries.
   Speaker scene rendering also accepts OOA_SCENE_ADAPT_BED.
   Older libraries reject unknown required flags. */
enum {
    /* ABI 1.9. Required in ooa_frame_desc for nonzero gain_smoothing. */
    OOA_FRAME_GAIN_SMOOTHING = 1u,
    /* ABI 1.10. Set in ooa_render_config.required_flags to retain history for
       stationary scene binaural playback. Speaker scenes and native DTS
       readers already retain the required state. */
    OOA_SCENE_CLONEABLE = 2u,
    /* ABI 1.11. Required in ooa_dts_config for explicit UHD object IDs. */
    OOA_DTS_SELECT_OBJECTS = 4u,
    /* ABI 1.13. Query OOA_CAP_DTS_DECODE for OOA_DTS_HD_MODE1_V1.
       This flag applies only to ooa_capability_query. */
    OOA_DTS_MODE1_SCENE = 8u,
    /* ABI 1.14. Query OOA_CAP_DTS_DECODE for OOA_DTS_HD_OBJECTS_V1.
       This flag applies only to ooa_capability_query. */
    OOA_DTS_HD_OBJECT_SCENE = 16u,
    /* ABI 1.15. Query OOA_CAP_DTS_DECODE with this flag alone. Set it
       in ooa_dts_config for OOA_DTS_HD_OBJECTS_V1 to enable expanded
       sources. Keep object_count zero. */
    OOA_DTS_HD_EXPANDED_SOURCES = 32u,
    /* ABI 1.17. Query OOA_CAP_DTS_DECODE with this flag alone for
       native presentations 5..8.
       ABI 1.18. Combine with OOA_SCENE_CLONEABLE to query dts_clone
       for supported native Core presentations. */
    OOA_DTS_NATIVE_CORE = 64u,
    /* ABI 1.18. Query OOA_CAP_DTS_DECODE with this flag alone for
       native Core ADPCM, high-frequency VQ and the 64x XLL LFE reference.
       This flag applies only to ooa_capability_query. */
    OOA_DTS_NATIVE_VQ = 128u,
    /* ABI 1.19. Query OOA_CAP_DTS_DECODE with this flag alone for
       OOA_DTS_NATIVE_96_24_V1. X96 requires the native Core VQ tables. */
    OOA_DTS_NATIVE_X96 = 256u,
    /* ABI 1.19. Query OOA_CAP_DTS_DECODE with this flag alone for
       OOA_DTS_NATIVE_ES_V1 with a discrete XCh extension. */
    OOA_DTS_NATIVE_XCH = 512u,
    /* ABI 1.20. Query OOA_CAP_DTS_DECODE with this flag alone for
       OOA_DTS_NATIVE_HRA_V1. */
    OOA_DTS_NATIVE_HRA = 1024u,
    /* ABI 1.21. Query OOA_CAP_DTS_DECODE with this flag alone for
       native LBR playback, independently of Core VQ. */
    OOA_DTS_NATIVE_EXPRESS = 2048u,
    /* ABI 1.22. Query OOA_CAP_SCENE_RENDER, then opt in through
       ooa_render_config.required_flags for OOA_SCENE_PROFILE speakers.
       Preserve matching bed roles. Pan missing directional channels
       from explicit or nominal positions. Route LFE to LFE1 if present,
       omit it otherwise. May be combined with OOA_SCENE_CLONEABLE.
       ABI 1.135 adds custom geometry with 1..64 outputs including a
       directional OOA_CUSTOM speaker, for beds, points and HOA. */
    OOA_SCENE_ADAPT_BED = 4096u,
    /* ABI 1.23. Query OOA_CAP_DTS_DECODE for the experimental Profile 2
       full mix. May be combined with OOA_SCENE_CLONEABLE. */
    OOA_DTS_NATIVE_ACE = 8192u,
    /* ABI 1.24. Query OOA_CAP_DTS_DECODE with this flag alone.
       Set the same flag in ooa_dts_config to select an independent
       ExSS 0 programme in either native Express presentation. */
    OOA_DTS_SELECT_EXPRESS_PRESENTATION = 16384u,
    /* ABI 1.25. Query OOA_CAP_DTS_DECODE for standalone XLL channel
       decoding. Combine with OOA_SCENE_CLONEABLE for checkpoints. */
    OOA_DTS_NATIVE_XLL = 32768u,
    /* ABI 1.101. Query OOA_CAP_DTS_DECODE for automatic native channel
       selection. Combine with OOA_SCENE_CLONEABLE for checkpoints. */
    OOA_DTS_NATIVE_AUTO = 16777216u,
    /* ABI 1.26. For OOA_CAP_DTS_UHD_OBJECTS and OOA_DTS_UHD_OBJECTS.
       Type 7 source index width for n points at an update. Omit both
       to require unambiguous syntax. Select at most one per reader. */
    OOA_DTS_UHD_INDEX_LAST = 65536u,   /* bit_width(n - 1) */
    OOA_DTS_UHD_INDEX_COUNT = 131072u, /* bit_width(n) */
    /* ABI 1.27. Explicit DTS-UHD presentation scales. Select one rule
       for OOA_DTS_UHD_OBJECTS and query OOA_CAP_DTS_UHD_OBJECTS with
       the same flag. With neither flag, an explicit table is unsupported. */
    OOA_DTS_UHD_SCALE_TABLE_25 = 262144u, /* TS 103 491 Table 7-5: code - 25 dB */
    OOA_DTS_UHD_SCALE_TEXT_19 = 524288u,  /* Clause 7.5.2.2: code - 19 dB */
    /* ABI 1.96. Query OOA_CAP_DTS_DECODE with this flag alone for
       the Annex D.9 double-rate Core reference used by XLL residuals.
       Core vector decoding and the lossy X96 extension have separate
       queries. This bit has a different meaning in frame/scene flags. */
    OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE = 1048576u,
    OOA_FRAME_OUTPUT_GAINS = 1048576u,
    /* ABI 1.28. Select a general-mix programme by its selectable ordinal. */
    OOA_DTS_SELECT_UHD_PRESENTATION = 2097152u,
    /* ABI 1.29. Type 7 indices first registered after the object's first
       tick. Use only with a known encoder convention. Without a flag the
       reader requires registration at object start. Returning points
       always retain their previous presence flags and position. */
    OOA_DTS_UHD_NEW_POINT_DEFAULTS = 4194304u, /* No position fields. Unit radius, zero angles. */
    OOA_DTS_UHD_NEW_POINT_START = 8388608u,    /* Each new point carries initial position fields. */
    OOA_FRAME_RESET_GAIN_HISTORY = 16777216u, /* ABI 1.29. Per-object smoothing reset in frame_create. */
    /* ABI 1.30. Query OOA_CAP_DTS_UHD_OBJECTS for type 4 adaptation to
       OOA_HOA. The reader follows the bitstream automatically. */
    OOA_DTS_UHD_HOA = 33554432u,
    /* ABI 1.31. Explicit XLL input convention for a channel-mask object.
       Waveforms follow Table 7-28 in increasing bit order, left before right.
       ABI 1.67: for native ACE only, confirm that REM input rows follow
       this order excluding LFE. Coded PCM order is still specified by ace. */
    OOA_DTS_UHD_BED_MASK_ORDER = 67108864u,
    /* Query only. For UHD objects: type 0/4 rendering exceptions with explicit
       zero smoothing. Include OOA_LAYOUT_MIX_SMOOTHING for nonzero smoothing.
       ABI 1.67: query DTS_DECODE with NATIVE_ACE | UHD_REM for ACE full-mix
       exceptions with explicit smoothing codes 0..31. */
    OOA_DTS_UHD_REM = 134217728u,
    /* Query scene rendering or require in ooa_frame_desc for nonempty
       layout_mixes. Do not set in ooa_render_config. */
    OOA_FRAME_LAYOUT_MIXES = 268435456u,
    /* ABI 1.32. Query only. Per-sample smoothing of layout mix gains. */
    OOA_LAYOUT_MIX_SMOOTHING = 536870912u,
    /* ABI 1.33. Query only. Physical point layout mixes, including DTS-UHD
       type 6 and 7 rendering exceptions. For frame_create continue to
       require OOA_FRAME_LAYOUT_MIXES and the flags for any smoothing. */
    OOA_POINT_LAYOUT_MIXES = 1073741824u
};
/* ABI 1.34. For frame_create only. Check abi_minor >= 34 alongside the
   required decoder or renderer capability. */
#define OOA_FRAME_POINT_CONTROLS UINT32_C(0x80000000)
/* ABI 1.35. Scoped to ooa_frame_desc.required_flags. For capabilities
   check abi_minor >= 35 alongside the required decoder or renderer feature.
   In DTS queries this bit continues to mean OOA_DTS_SELECT_OBJECTS. */
#define OOA_FRAME_POINT_GEOMETRY 4u
/* ABI 1.54. Scoped to the respective frame and renderer creation calls.
   Check abi_minor and the relevant scene capability before requesting NFC. */
#define OOA_FRAME_HOA_NFC 8u
#define OOA_RENDER_HOA_NFC 8u
/* ABI 1.54. Opt in at renderer_create for OOA_SCENE_PROFILE, OOA_5_1.
   Use PSR directional gains for physical points on the standard 5.1 bus.
   Other scene element types retain their normal rendering rules. */
#define OOA_RENDER_PSR_5_1 16u
/* ABI 1.55. Automatic virtual speakers on 7.1, 5.1.4 or 7.1.4.
   Scoped to renderer_create, OOA_SCENE_PROFILE. */
#define OOA_RENDER_PSR_AUTO 32u
/* ABI 1.56. Use allocentric gains for ADM Cartesian objects in a
   loudspeaker or binaural scene. Other coordinates retain their panner. */
#define OOA_RENDER_ADM_ALLOCENTRIC 64u
/* ABI 1.57. Use native Cartesian routes for ADM DirectSpeakers.
   Independent of the Cartesian Objects flag above. */
#define OOA_RENDER_ADM_ALLOCENTRIC_DIRECT 128u
/* ABI 1.97. Query OOA_CAP_SCENE_BINAURAL and set in ooa_render_config
   for OOA_SCENE_PROFILE, OOA_BINAURAL. Retain filter history, head turns
   and pending poses for renderer_clone. Implies OOA_SCENE_CLONEABLE. */
#define OOA_RENDER_CLONE_HEAD_POSES 256u
/* Set in frame_create when a Cartesian DirectSpeakers descriptor carries
   axis bounds or a screenEdgeLock. Older libraries reject this flag. */
#define OOA_FRAME_ADM_CARTESIAN_DIRECT 128u
/* ABI 1.117. Scoped to frame_create. Check abi_minor >= 117 and the
   desired scene rendering capability. Supply all HOA descriptors through
   hoa_component_gains. Non-unit gains cannot be combined with layout_mixes. */
#define OOA_FRAME_HOA_COMPONENT_GAIN 512u
typedef struct {
    uint32_t struct_size, required_flags;
    uint64_t epoch;
    uint32_t sample_rate, sample_count;
    int64_t start_sample;
    ooa_range codec_valid;
    ooa_array planes, elements;
    /* ABI 1.27. Set OOA_FRAME_OUTPUT_GAINS for a nonempty array of
       ooa_output_gain entries. The frame copies the table. */
    ooa_array output_gains;
} ooa_frame_desc;
/* ABI 1.38. Set only in ooa_render_config.required_flags for OOA_SCENE_PROFILE.
   Check abi_minor >= 38 and the relevant scene renderer and DTS decoder
   capabilities. Supports complete DTS-UHD XLL programmes and bound ACE full
   mixes. renderer_process returns OOA_UNSUPPORTED for object-ID selections. */
#define OOA_RENDER_DTS_UHD_V1 UINT32_C(0x80000000)
enum { OOA_DTS_DRC_OFF, OOA_DTS_DRC_LOW, OOA_DTS_DRC_MEDIUM, OOA_DTS_DRC_HIGH };
/* Set target_known to 1 for a finite target_loudness in [-40, 0] dB.
   Otherwise leave target_loudness at zero. The target and DRC mode may
   be selected independently. */
typedef struct {
    uint32_t target_known, drc;
    double target_loudness;
} ooa_dts_playback;
enum {
    OOA_DTS_DRC_DISABLED, /* DRC off. */
    OOA_DTS_DRC_MISSING,  /* Programme measurement unavailable. */
    OOA_DTS_DRC_PENDING,  /* Waiting for distributed metadata or PBR audio. */
    OOA_DTS_DRC_DEFAULT,  /* No custom curve for this mode. */
    OOA_DTS_DRC_NONE,     /* Explicit no-compression curve. */
    OOA_DTS_DRC_PRESET,   /* Named preset, bypassed. */
    OOA_DTS_DRC_APPLIED   /* Explicit parameters applied. */
};
/* active indicates a successfully processed input with the policy enabled.
   presentation_index is the XLL wire index or zero for an ACE full mix.
   Check loudness_known before reading measured_loudness. curve_index is
   valid for NONE (0), PRESET (1..14) and APPLIED (15). custom_smoothing
   is valid for APPLIED. The DRC range excludes normalization_db. All
   gains are in dB, with zero for bypass. */
typedef struct {
    uint32_t active, presentation_index, loudness_known, drc, drc_status, curve_index, custom_smoothing;
    double measured_loudness, normalization_db, drc_min_db, drc_max_db;
} ooa_dts_playback_info;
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
    /* ABI 1.5, OOA_SCENE_PROFILE: the playback screen for ADM screenRef
       and screenEdgeLock, and from 1.35 for linked physical points.
       OOA_ADM_SCREEN_DEFAULT uses the BS.2076 screen, OOA_ADM_SCREEN_GIVEN
       uses adm_screen, OOA_ADM_SCREEN_NONE disables screen mapping.
       An invalid screen returns OOA_INVALID_ARGUMENT. */
    uint32_t adm_screen_mode, adm_screen_reserved;
    const ooa_adm_screen* adm_screen;
    /* ABI 1.5, OOA_SCENE_PROFILE: 1 decorrelates the diffuse part of ADM
       objects (BS.2127). All output is then delayed by delay_samples (255) of
       ooa_render_result, and renderer_drain reports NEED_OUTPUT for the
       511-sample tail that renderer_drain_audio delivers. Without it a
       diffuse object returns OOA_UNSUPPORTED. Targets other than the named
       layouts return OOA_UNSUPPORTED. */
    uint32_t decorrelation, decorrelation_reserved;
    /* ABI 1.5, OOA_SCENE_PROFILE with layout OOA_BINAURAL: two outputs, the
       left and the right ear, at 48 kHz (other rates return OOA_UNSUPPORTED).
       The scene renders to the 9.1.6 virtual loudspeakers of liboar's
       binaural renderer, which filters blocks of binaural_block_samples, 32
       to 16384, or 256 for 0. Frames may have any length; collecting blocks
       delays the output by the block length less one, part of delay_samples
       in ooa_render_result. renderer_drain reports NEED_OUTPUT for the tail
       that renderer_drain_audio delivers. renderer_speaker returns
       OOA_UNSUPPORTED for an ear. Other layouts take 0.
       ABI 1.6 also accepts OOA_OAMD_PROFILE with OOA_BINAURAL at 48 kHz.
       Native options apply to a 7.1.4 stage. The ears use the matching
       virtual speaker roles. Samples outside codec_valid are muted before
       filtering. The returned interval describes input time; subtract
       delay_samples from start_sample to place the output on that clock. */
    uint32_t binaural_block_samples, binaural_reserved;
    /* ABI 1.5, with OOA_BINAURAL: the name of a filter set that the function
       binaural_filters lists, or NULL for oar-ambient. An unknown name, or any
       with another layout, returns OOA_INVALID_ARGUMENT. */
    const char* binaural_filters;
    /* ABI 1.38. With OOA_RENDER_DTS_UHD_V1, specify a target or a DRC
       mode, or both. Otherwise leave the entire group zero. */
    ooa_dts_playback dts_playback;
    /* ABI 1.54. With OOA_RENDER_HOA_NFC in required_flags, supply the
       equidistant loudspeaker radius in metres [0.1,100], including for a
       virtual speaker stage. Leave zero without that flag. */
    double hoa_playback_distance_m;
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
    /* ABI 1.38. Per-input report, inactive on drain. Check written_size
       for the complete group before reading it. */
    ooa_dts_playback_info dts_playback;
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
   when no layer covers the layout or when no playback mode is supplied. */
typedef struct ooa_iamf_reader ooa_iamf_reader;
typedef struct {
    uint32_t struct_size, required_flags, presentation_id_known, presentation_id;
    uint64_t epoch;
    int64_t start_sample;
    uint32_t playback_sound_system_known, playback_sound_system;
} ooa_iamf_config;
/* ABI 1.130. Query OOA_CAP_IAMF_DECODE with this flag alone. Set it on
   reader creation or reset with playback_sound_system_known = 0.
   Scalable elements in headphone mode 0 prefer the stereo layer. Modes
   1 and 2 use the highest layer. This selects source signals. Render
   the delivered elements separately with the binaural OAR target. */
enum { OOA_IAMF_HEADPHONE_LAYERS = 1u };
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
/* ABI 1.119. Query OOA_CAP_OAR_RENDER with this flag alone for the
   additional targets below and OOA_5_1_2_TOP_FRONT. Creation uses zero
   flags. Channels follow OAR output order, including the low-frequency
   planes. These target IDs are specific to ooa_oar_config. */
#define OOA_OAR_EXTENDED_TARGETS 1u
/* ABI 1.131. Query OOA_CAP_OAR_RENDER with this flag alone. Pass it
   to oar_create with OOA_BINAURAL and the two ACN arrays below. */
#define OOA_OAR_EXTERNAL_FILTERS 2u
enum {
    OOA_OAR_MONO = 256, OOA_OAR_3_1_2, OOA_OAR_7_1_2, OOA_OAR_7_1_5_4,
    OOA_OAR_10_2_9_3, OOA_OAR_SYSTEM_E, OOA_OAR_SYSTEM_F, OOA_OAR_SYSTEM_G
};
/* Original targets: OOA_STEREO, OOA_5_1, OOA_7_1, OOA_5_1_4, OOA_7_1_4,
   OOA_9_1_6 or OOA_BINAURAL. Sample rate and block size come from the frame. */
/* For an explicit selection check that the negotiated table covers
   binaural_filters. Earlier builds of ABI 1.5 only support the default.
   ABI 1.5 appends binaural_filters, with OOA_BINAURAL: the name of the filter
   set (see the function binaural_filters) for every element that passes the
   filters, or NULL for the one each element's binaural_filter_profile names.
   An unknown name, or any with another target, returns OOA_INVALID_ARGUMENT. */
typedef struct {
    uint32_t struct_size, required_flags, target, position_unit_samples;
    const char* binaural_filters;
    /* OOA_OAR_EXTERNAL_FILTERS. Leave binaural_filters NULL. Each ear
       supplies 16 consecutive ACN/SN3D impulse responses at 48 kHz.
       Count all float values in one ear (16 times 16..2048 taps).
       oar_create copies both arrays. Order 4 is unsupported. */
    const float *binaural_left_acn, *binaural_right_acn;
    uint32_t binaural_values_per_ear;
} ooa_oar_config;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t channel_count, delay_samples, tail_samples, position_update_samples;
} ooa_oar_info;

/* ABI 1.135. Pass exactly one configuration. mode selects a fresh worker
   renderer or the OAMD loudspeaker plan path. Both use the frame's actual
   elements and controls. All pointers are borrowed for this call only. */
enum { OOA_TRY_PROCESS, OOA_TRY_PREPARE };
typedef struct {
    uint32_t struct_size, mode;
    const ooa_render_config* render;
    const ooa_oar_config* oar;
} ooa_frame_render_query;
enum { OOA_SUPPORT_UNKNOWN, OOA_SUPPORT_YES, OOA_SUPPORT_NO };
typedef struct {
    OOA_OUT_HEADER;
    uint32_t support;
    ooa_status status; /* renderer status; UNKNOWN includes unresolved binding */
    uint32_t stage;
    int32_t detail;
    uint32_t channel_count, delay_samples, native_profile_known, native_profile;
    uint32_t element_known, slot_known, issue_known, native_issue;
    uint64_t element_index, slot_index;
} ooa_frame_render_info;
typedef struct {
    OOA_OUT_HEADER;
    const char* name;
    uint32_t speaker_known;
    ooa_speaker speaker;
} ooa_oar_channel_view;
/* ABI 1.5. One of the named sets of binaural impulse responses that liboar
   holds, count in all: for each ear and each Ambisonic order from 1 to
   ambisonic_order, length samples at sample_rate for every AmbiX component
   (ACN order, SN3D). sha256 is over the set's WAVE files, orders 1 to 4, left
   then right. source names the pinned project and revision. The strings are
   static. */
typedef struct {
    OOA_OUT_HEADER;
    const char *name, *description, *source, *sha256;
    uint32_t sample_rate, length, ambisonic_order, iamf_profile, count;
} ooa_binaural_filters_view;
/* ABI 1.5. The listener's head at a sample of the frames' clock
   (ooa_frame_info.start_sample): a unit quaternion, the rotation from the
   head's axes to the scene's, both x right, y front and z up. Turning the head
   by a to the left is w = cos(a/2), z = sin(a/2); raising the gaze
   x = sin(a/2); tilting the head towards the right shoulder y = sin(a/2). */
typedef struct {
    uint32_t struct_size, reserved;
    int64_t sample;
    double w, x, y, z;
} ooa_head_pose;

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
/* ABI 1.53. Fixed-stride array elements. IDs and descriptors are borrowed
   during the call. Each file's read_at and context remain borrowed until
   reader destruction. File or layout order defines the combined 1-based
   physical tracks, up to 65535 in total. */
typedef struct {
    const char* transport_id;
    ooa_adm_input input;
} ooa_adm_file_transport;
typedef struct {
    const char* id;
    uint32_t channels;
} ooa_adm_transport_layout;
typedef struct {
    const char* transport_id;
    const float* interleaved; /* frame_count * channels floats, borrowed during read or write. */
    int64_t start_sample;
    uint64_t epoch;
    uint32_t sample_rate, channels, frame_count;
} ooa_adm_transport_pcm;
typedef struct {
    uint32_t struct_size;
    uint64_t max_axml_bytes, max_xml_expanded_name_bytes, max_xml_nodes, max_xml_depth,
        max_graph_depth, max_expanded_paths, max_time_digits, max_binding_work,
        max_compiled_blocks, max_compiled_items, max_endpoint_checks, max_frame_metadata_bytes,
        max_container_chunks;
    uint32_t max_chna_slots, max_ds64_entries;
    uint64_t max_pcm_bytes_per_read;
    uint64_t max_matrix_delay_bytes; /* Matrix history and FIR windows. Zero selects 16 MiB. */
} ooa_adm_limits;
/* ABI 1.58. Opt in to OOA's Matrix controls at file open or serial create.
   Values are decimal strings (linear gain, degrees, milliseconds). Names
   are case-sensitive. A leading '-' in an XML reference negates the value.
   Without FIR, phase must be an integral multiple of 180 degrees. An empty
   table enables constant phase. The array and strings are borrowed for the call. */
#define OOA_ADM_MATRIX_CONTROLS UINT32_C(64)
/* ABI 1.59. Seekable ADM files only. Enables Matrix controls and the
   centred OOA Hilbert FIR, with lookahead on each applied matrix stage.
   Positive phase advances a cosine. Output length and timestamps stay fixed. */
#define OOA_ADM_MATRIX_FIR UINT32_C(128)
/* ABI 1.60. Live S-ADM only. Enables Matrix controls and the centred
   Hilbert FIR. Use adm_serial_write[_multi], adm_serial_pull and
   adm_serial_finish to supply lookahead across continuous intervals. */
#define OOA_ADM_SERIAL_FIR UINT32_C(256)
typedef struct {
    const char *name, *value;
} ooa_adm_matrix_variable;
/* ABI 1.117. Query OOA_CAP_ADM_READ with this flag. Set it on a file
   or serial configuration to supply one value per (audioObjectID, parameter)
   during open/create. Values replace object defaults before range clipping.
   Serial snapshots only apply controls currently enabled by the presentation. */
#define OOA_ADM_OBJECT_CONTROLS UINT32_C(512)
enum {
    OOA_ADM_GAIN, OOA_ADM_MUTE, OOA_ADM_AZIMUTH, OOA_ADM_ELEVATION,
    OOA_ADM_DISTANCE, OOA_ADM_X, OOA_ADM_Y, OOA_ADM_Z, OOA_ADM_PARAMETER_COUNT
};
typedef struct {
    const char* object_id;
    uint32_t parameter;
    double value; /* Linear gain, mute (0/1), degrees or normalized coordinate offset. */
} ooa_adm_object_control;
typedef struct {
    uint32_t enabled;
    double value, minimum, maximum; /* Effective object value. Infinite ends are unbounded. */
} ooa_adm_control_range;

/* ABI 1.50. Serial ADM (S-ADM), one XML document per frame or divided
   chunk. Requires OOA_CAP_ADM_READ and the serial entries in ooa_api_v1.
   Strings and limits are borrowed for create only. Track IDs start at 1. */
typedef struct ooa_adm_serial_reader ooa_adm_serial_reader;
#define OOA_ADM_MULTI_TRANSPORT UINT32_C(32)
typedef struct {
    uint32_t struct_size, required_flags, sample_rate, channels;
    const char *programme_id, *transport_id;
    uint64_t epoch;
    const ooa_adm_limits* limits;
    /* ABI 1.53. Set OOA_ADM_MULTI_TRANSPORT in required_flags for two or
       more named inputs. Leave transport_id NULL. channels is the total,
       or zero to derive it from the list. Use the matching _multi entry. */
    const ooa_adm_transport_layout* transports;
    uint32_t transport_count;
    const ooa_adm_matrix_variable* matrix_variables;
    uint32_t matrix_variable_count;
    /* ABI 1.60. Required with OOA_ADM_SERIAL_FIR, ignored otherwise.
       Per-stage Matrix delay limit in samples. Zero selects sample_rate / 4. */
    uint32_t matrix_max_delay_samples;
    const ooa_adm_object_control* object_controls; /* ABI 1.117, OOA_ADM_OBJECT_CONTROLS */
    uint32_t object_control_count;
} ooa_adm_serial_config;
enum { OOA_ADM_SERIAL_HEADER, OOA_ADM_SERIAL_FULL, OOA_ADM_SERIAL_INTERMEDIATE,
       OOA_ADM_SERIAL_DIVIDED, OOA_ADM_SERIAL_ALL };
enum { OOA_ADM_SERIAL_TOTAL, OOA_ADM_SERIAL_LOCAL };
enum { OOA_ADM_SERIAL_ADDED, OOA_ADM_SERIAL_CHANGED, OOA_ADM_SERIAL_EXTENDED, OOA_ADM_SERIAL_EXPIRED };
enum { OOA_ADM_SERIAL_PRESENTED, OOA_ADM_SERIAL_RESYNCHRONISED, OOA_ADM_SERIAL_WAITING, OOA_ADM_SERIAL_PARTIAL };
/* Strings, changes and chunk elements are borrowed until the next push,
   reset or destruction. chunk is 1-based, zero outside divided frames. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t status, type, time_reference, transport_tracks;
    uint64_t epoch, counter;
    int64_t start_sample;
    uint32_t sample_count, chunk, chunk_count;
    uint32_t count_to_full_known, count_to_same_chunk_known;
    uint64_t count_to_full, count_to_same_chunk;
    const char *frame_format_id, *flow_id, *start, *duration;
    uint64_t change_count, chunk_element_count;
} ooa_adm_serial_view;
/* ABI 1.51. Select one independent file description via ooa_adm_config.required_flags.
   Zero chooses AXML, BXML, SXML, then CHNA alone, in that order.
   Older libraries reject explicit selection. */
#define OOA_ADM_SELECT_AXML UINT32_C(2)
#define OOA_ADM_SELECT_BXML UINT32_C(4)
#define OOA_ADM_SELECT_SXML UINT32_C(8)
/* ABI 1.52. Require transport_id and the SXML carrier. Libraries through
   1.51 reject this flag so explicit requests cannot select a default track. */
#define OOA_ADM_SELECT_TRANSPORT UINT32_C(16)
/* Borrowed strings valid during this call. name is NULL if absent.
   Return OOA_OK to continue, or an error status to stop enumeration. */
typedef ooa_status (OOA_CALL *ooa_adm_transport_callback)(void* context, const char* id, const char* name,
                                                         uint32_t track_count, uint32_t uid_count);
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
    const char* transport_id; /* ABI 1.52, borrowed during open, requires OOA_ADM_SELECT_TRANSPORT. */
    const ooa_adm_matrix_variable* matrix_variables; /* ABI 1.58, OOA_ADM_MATRIX_CONTROLS */
    uint32_t matrix_variable_count;
    const ooa_adm_object_control* object_controls; /* ABI 1.117, OOA_ADM_OBJECT_CONTROLS */
    uint32_t object_control_count;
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
/* ABI 1.51. With OOA_CAP_ADM_READ, plain BXML and SXML are available.
   Query this feature with the following flag for gzip support. */
#define OOA_ADM_XML_GZIP UINT32_C(1)
enum { OOA_ADM_XML_NONE, OOA_ADM_XML_AXML, OOA_ADM_XML_BXML, OOA_ADM_XML_SXML, OOA_ADM_XML_SERIAL };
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
    /* ABI 1.51. For BXML, axml contains decoded XML. For SXML and live
       serial input it contains the accumulated ADM snapshot. SXML file
       snapshots follow the last successful read or seek, initially the
       first complete frame. Index is one-based, including static chunks.
       Counts are zero for other carriers. */
    uint32_t xml_carrier, xml_compressed;
    uint64_t serial_documents, serial_document;
    /* ABI 1.52. Effective S-ADM transportID, or NULL without a transport mapping. */
    const char* transport_id;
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
    /* ABI 1.53. Source transport and 1-based local track, NULL and zero
       when absent. The metadata snapshot owns the ID. */
    const char* transport_id;
    uint32_t transport_track;
    /* ABI 1.54. Matrix output channel, or NULL for an ordinary binding.
       A pre-applied row identifies its source track and has no terms. */
    const char* matrix_channel_id;
    uint64_t matrix_term_count;
    uint64_t matrix_block_count; /* ABI 1.55. Zero for static rows and pre-applied PCM. */
    /* ABI 1.56. Linked encode pack for a decode matrix, otherwise NULL. */
    const char* matrix_encode_pack_id;
    /* ABI 1.57. Encoding rows for timed or FIR chains, including retained SXML buses. */
    uint64_t matrix_bus_count;
} ooa_adm_binding_view;
/* ABI 1.56. Provenance of a raw input expanded through an encode matrix.
   The grouping index refers to the unexpanded term within the decode block. */
typedef struct {
    const char* channel_id; /* Intermediate channel, NULL for a single stage. */
    uint64_t decode_term_index;
    double coefficient_gain, block_gain;
    uint64_t delay_samples;
    double decode_coefficient_gain, start_decode_coefficient_gain;
    uint64_t decode_delay_samples;
} ooa_adm_matrix_encoding;
typedef struct {
    OOA_OUT_HEADER;
    const char *channel_id, *uid, *transport_id;
    uint32_t physical_track_known, physical_track, chna_row_known, chna_row, transport_track;
    double gain; /* Signed linear coefficient, including the matrix block gain. */
    /* ABI 1.55. Integer delay, then separate coefficient endpoints.
       gain above is the combined target at the end of the ramp. */
    uint64_t delay_samples;
    double coefficient_gain, start_coefficient_gain;
    /* ABI 1.56. For flattened paths only, fields above combine gains and delays. */
    ooa_adm_matrix_encoding encoding;
    /* ABI 1.57. When set, the input is a bus in the same binding. */
    uint32_t bus_index_known;
    uint64_t bus_index;
    /* ABI 1.59. Residual degrees in [-90, 90]. The gain endpoints already
       include any polarity inversion. Zero requires no quadrature signal. */
    double phase_degrees;
} ooa_adm_matrix_term_view;
typedef struct {
    OOA_OUT_HEADER;
    const char* channel_id;
    uint64_t matrix_term_count, matrix_block_count;
} ooa_adm_matrix_bus_view;
typedef struct {
    OOA_OUT_HEADER;
    uint64_t first_term, term_count;
    int64_t begin_sample, end_sample, interpolation_end_sample;
    ooa_sample_fraction begin_fraction, end_fraction, interpolation_end_fraction;
    double start_gain, gain;
} ooa_adm_matrix_block_view;
enum { OOA_ADM_OBJECT_PATH, OOA_ADM_PACK_PATH };
/* ABI 1.5 appends alternative_value_set: on an object path, the object's
   alternativeValueSet that the programme or content activates on this path,
   whose values replace the object's own; NULL when none. */
typedef struct {
    OOA_OUT_HEADER;
    const char *id;
    uint64_t occurrence;  /* object references only, zero for pack path */
    const char* alternative_value_set;
    /* ABI 1.117. On an object path, the effective permissions and values
       after alternative selection. Coordinate axes still require matching
       Objects blocks. Read only when written_size includes the whole array. */
    ooa_adm_control_range parameters[OOA_ADM_PARAMETER_COUNT];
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
   X/Y/Z as authored in cartesian_position. In this case the polar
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
    /* ABI 1.5: polar screenEdgeLock. ABI 1.57: also Cartesian X/Z. */
    uint32_t screen_edge_horizontal, screen_edge_vertical;
    /* ABI 1.57. Missing Cartesian bounds use the nominal coordinate. */
    ooa_adm_optional_double x_min, x_max, y_min, y_max, z_min, z_max;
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
    /* ABI 1.57. Missing Cartesian bounds use the nominal coordinate. */
    ooa_adm_optional_double x_min, x_max, y_min, y_max, z_min, z_max;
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

/* ABI 1.7. Serial worker, aligned FBA starting with a major sync.
   Explicitly select presentation 0..3 on four-substream inputs. Layout
   OOA_TRUEHD_SIGNALS returns the selected presentation's PCM. Only the
   fourth presentation accepts a named native speaker layout, OOA_TRUEHD_CUSTOM
   or OOA_BINAURAL.
   A null binaural_filters selects the default unless external filters
   are requested. create copies the name or both sets of coefficients. */
typedef struct ooa_truehd_reader ooa_truehd_reader;
enum { OOA_TRUEHD_TWO, OOA_TRUEHD_SIX, OOA_TRUEHD_EIGHT, OOA_TRUEHD_FOURTH, OOA_TRUEHD_AUTO };
enum { OOA_TRUEHD_SIGNALS = 0, OOA_TRUEHD_CUSTOM = 16 };
/* Set required_flags on OOA_CAP_TRUEHD_DECODE and truehd_create to
   opt in to 44.1/48 kHz and their 2x/4x rates for presentations 0..2.
   ABI 1.110: OOA_TRUEHD_FOURTH_96K on that same query and on truehd_create
   enables 48/96 kHz fourth-presentation source signals (up to 80 frames).
   Use it alone with OOA_TRUEHD_FOURTH and OOA_TRUEHD_SIGNALS. OAMD timing
   fields stay in bitstream units.
   ABI 1.111: OOA_TRUEHD_RENDER_96K on OOA_CAP_TRUEHD_RENDER and truehd_create
   enables 48/96 kHz speaker rendering for the fourth presentation, including
   custom arrays (up to 80 frames). Inner OAMD updates and ramps use a
   48 kHz time base. Without an explicit Evolution clock, 96 kHz requires
   zero outer offset and no explicit duration. When the authoring clock is
   known, add one of EVOLUTION_PCM (outer offsets and durations in source
   samples) or EVOLUTION_48K (in 48 kHz ticks) to the render rate flag on
   both calls.
   ABI 1.114: OOA_TRUEHD_BINAURAL_96K on OOA_CAP_TRUEHD_BINAURAL and
   truehd_create accepts a 48 or 96 kHz fourth presentation and delivers
   48 kHz stereo. The same optional Evolution clocks apply. At 96 kHz the
   rendered 7.1.4 bed is low-pass filtered and decimated before headphone
   processing. Delay includes 40 extra output frames. Pose times and
   output_sample use the 48 kHz clock starting at floor(first restart / 2).
   ABI 1.134: OOA_TRUEHD_EXTERNAL_FILTERS on OOA_CAP_TRUEHD_BINAURAL
   and truehd_create selects host-supplied third-order filters. Alone,
   this requires a source at binaural_sample_rate (48000 or 96000 Hz).
   A 96 kHz bank runs on the original 96 kHz clock, including head poses,
   restart time, output timestamps and the 255-sample block delay.
   Add OOA_TRUEHD_BINAURAL_96K only with a 48 kHz bank to accept 48 or
   96 kHz sources and deliver 48 kHz as above. Both modes accepting
   96 kHz sources allow one explicit Evolution clock.
   Without a rate or external-filter flag rendering requires 48 kHz.
   Set OOA_TRUEHD_CLONEABLE on OOA_CAP_TRUEHD_BINAURAL and truehd_create
   to retain filter history for state recovery. Older libraries return
   OOA_UNSUPPORTED for these flags. ABI 1.106: OOA_TRUEHD_CLONE_HEAD_POSES
   on the same query and on truehd_create also retains head turns and
   pending poses (truehd_add_head_pose); it implies OOA_TRUEHD_CLONEABLE. */
enum { OOA_TRUEHD_NATIVE_RATES = 1u, OOA_TRUEHD_CLONEABLE = 2u, OOA_TRUEHD_CLONE_HEAD_POSES = 4u,
       OOA_TRUEHD_FOURTH_96K = 8u, OOA_TRUEHD_RENDER_96K = 16u,
       OOA_TRUEHD_EVOLUTION_PCM = 32u, OOA_TRUEHD_EVOLUTION_48K = 64u,
       OOA_TRUEHD_BINAURAL_96K = 128u, OOA_TRUEHD_EXTERNAL_FILTERS = 256u };
enum { OOA_TRUEHD_MAX_AU_FRAMES = 160 };
typedef struct {
    uint32_t struct_size, required_flags, presentation, layout;
    uint64_t epoch;
    uint32_t native_profile_known, native_profile, cold_start_first_target, screen_known;
    ooa_vec3 screen_bottom_left;
    double screen_width, screen_height;
    const char* binaural_filters;
    /* With 1, an omitted outer offset denotes zero unless frame_aligned
       is explicitly false. Only for known encoder conventions. */
    uint32_t assume_au_offset;
    /* ABI 1.107. OOA_TRUEHD_CUSTOM requires native_profile_known = 1 and
       OOA_NATIVE_RENDER_OOA_POLAR_V1. Supply 1..64 ooa_speaker entries in
       output plane order. create copies them. Leave empty for other layouts. */
    ooa_array speakers;
    /* ABI 1.134. With OOA_TRUEHD_EXTERNAL_FILTERS use OOA_BINAURAL and
       leave binaural_filters NULL. Each ear supplies 16 consecutive
       ACN/SN3D impulse responses of equal length L (16..2048 finite
       floats, earliest tap first). Set binaural_values_per_ear = 16*L
       and binaural_sample_rate to the filter rate in Hz. The tail has
       delay_samples + L - 1 output frames. Otherwise leave all four zero. */
    const float *binaural_left_acn, *binaural_right_acn;
    uint32_t binaural_values_per_ear, binaural_sample_rate;
} ooa_truehd_config;
/* All pointers borrow from the reader until its next push, finish, reset
   or destroy. Each plane contains frames contiguous floats. Unrendered
   samples are exact signed 24-bit values divided by 2^23. speaker_roles
   identifies each speaker plane. Raw fourth signals have slots instead,
   and oamd holds any new payload on this AU. Ears are left then right,
   with neither speaker_roles nor slots. output_sample uses the unwrapped
   restart clock converted to the output rate. Subtract delay_samples for
   the audible sample position, which may be negative during preroll.
   A filter tail has no source AU and can exceed OOA_TRUEHD_MAX_AU_FRAMES. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t epoch, source_byte_offset;
    int64_t output_sample;
    uint32_t sample_rate, frames, channels, presentation, substream_mask, layout;
    uint32_t delay_samples, filter_tail;
    const float* const* planes;
    const uint32_t* speaker_roles;
    const ooa_slot* slots;
    const uint8_t* oamd;
    uint32_t oamd_bytes, offset_known, sample_offset, uninterpreted_extra;
    /* ABI 1.114. Original AU clock, length and unwrapped first sample,
       before any output rate conversion. All three are zero for a tail. */
    uint32_t source_sample_rate, source_frames;
    int64_t source_sample;
} ooa_truehd_block;

/* ABI 1.104. Host-fed fragmented MP4 (mlpa). The host owns the manifest,
   fetches and playback clock. All operations on a feed are worker-serial. */
typedef struct ooa_truehd_feed ooa_truehd_feed;
typedef struct {
    uint32_t struct_size, window, max_attempts, max_segment_bytes; /* Zero selects 4, 3, 16 MiB. */
} ooa_truehd_feed_config;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t track_id, timescale, sample_rate, frames_per_au;
} ooa_truehd_feed_format;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t attempt; /* one-based */
    uint64_t ticket, segment;
} ooa_truehd_feed_request;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t byte_count;
    const uint8_t* bytes; /* Borrowed until the next mutating call. */
    uint64_t segment, segment_offset; /* first byte, even across segments */
    uint64_t decode_time, stretch;
    uint32_t duration, stretch_start, major_sync; /* time and duration use track ticks */
} ooa_truehd_feed_unit;
enum { OOA_TRUEHD_WHOLE_SEGMENT, OOA_TRUEHD_MORE_CHUNKS, OOA_TRUEHD_LAST_CHUNK };
enum { OOA_TRUEHD_FEED_NORMAL, OOA_TRUEHD_FEED_DUPLICATE, OOA_TRUEHD_FEED_STALE };
typedef struct {
    OOA_OUT_HEADER;
    ooa_status status;
    uint32_t disposition, attempts_left; /* after a rejection or failed fetch */
    uint64_t segment, byte_offset, duplicate_fragments;
    const char* message; /* UTF-8, borrowed until the next mutating call */
} ooa_truehd_feed_info;


/* ABI 1.61. Optional Part 1 SIMPLE / ASF reader, pre-gain PCM.
   OOA_ACCESS_UNIT accepts one raw_ac4_frame per push (one MP4 sample).
   OOA_BYTE_STREAM accepts arbitrary chunks of AC40/AC41 sync frames.
   A reader has one sample rate, transmission frame rate, rate fraction
   and channel layout per epoch.
   ABI 1.83. Query OOA_CAP_AC4_AJOC_GROUP_TIMING with zero flags.
   A-JOC object outputs follow the signalled group OAMD schedule
   automatically when selected by the stream. */
typedef struct ooa_ac4_reader ooa_ac4_reader;
/* Set ooa_ac4_config.required_flags after querying with zero flags.
   Zero accepts only mono and stereo. Reset preserves the choice. */
enum {
    /* ABI 1.132. Select the main presentation's object groups, including
       at least one A-JOC Full group. Also set OOA_AC4_AJOC_BIND_SLOTS.
       Returns time-aligned Full and direct signals with sg_gain applied.
       Object gains remain in the updates. Rate indices 0..13, optional HFR.
       ABI 1.133. After querying OOA_CAP_AC4_MAIN_GROUPS, add
       OOA_AC4_GROUPED_CHANNELS to MAIN and BIND_SLOTS to accept direct
       object groups without A-JOC and SIMPLE/ASF channels alongside
       objects. Each channel has a fixed speaker slot with unit gain. */
    OOA_AC4_AJOC_MAIN = 1u,
    /* ABI 1.62. Query OOA_CAP_AC4_ASF_MULTICHANNEL for 5.0 and 5.1. */
    OOA_AC4_ASF_MULTICHANNEL = 2u,
    /* ABI 1.63. Query OOA_CAP_AC4_ASF_SEVEN_CHANNELS for modes 5-10.
       Implies MULTICHANNEL. Supply an output prefix through channel_mode. */
    OOA_AC4_ASF_SEVEN_CHANNELS = 4u,
    /* ABI 1.64. Query OOA_CAP_AC4_DIRECT_OBJECTS. For raw signals omit BIND_OAMD
       and supply a block through channel_mode. Object signals are in coded order. */
    OOA_AC4_DIRECT_OBJECTS = 8u,
    /* Query OOA_CAP_AC4_OAMD. Combine only with DIRECT_OBJECTS and
       supply a block through object_updates. ABI 1.79: query
       OOA_CAP_AC4_OAMD_PRECISION with zero flags for per-object
       fifth-step position refinement. All supported OAMD paths use it
       automatically and retain the existing normalized coordinates. */
    OOA_AC4_BIND_OAMD = 16u,
    /* ABI 1.65. The A-JOC output modes are mutually exclusive. Query the
       corresponding OOA_CAP_AC4_AJOC_* feature with zero flags.
       CORE returns the static 5.0/5.1 downmix through channel_mode.
       OBJECTS returns dry reconstructed signals with OAMD and requires
       a block through object_updates. Drain delayed PCM with ac4_finish. */
    OOA_AC4_AJOC_CORE = 32u,
    OOA_AC4_AJOC_OBJECTS = 64u,
    /* ABI 1.66. Select after querying OOA_CAP_AC4_AJOC_WET.
       Accept both dry and decorrelated A-JOC matrices. The same
       object_updates prefix and delayed delivery rules apply. A 5.1
       downmix returns OOA_AC4_OBJECT_SIGNALS_LFE_FIRST. */
    OOA_AC4_AJOC_WET = 128u,
    /* ABI 1.68. Query OOA_CAP_AC4_AJOC_RATES with zero flags. Combine
       with OBJECTS, WET or ADAPTIVE for audio frame rate indices 0..12.
       Up to three audio frames may be pending. Call ac4_finish until OOA_END. */
    OOA_AC4_AJOC_RATES = 256u,
    /* ABI 1.72. Query OOA_CAP_AC4_AJOC_ADAPTIVE with zero flags.
       Reconstruct objects from an adaptive downmix with dry or wet
       matrices. Supply a block through object_updates. Updates bind
       to reconstructed signals, with any dedicated LFE first. */
    OOA_AC4_AJOC_ADAPTIVE = 512u,
    /* ABI 1.73. Query OOA_CAP_AC4_AJOC_ADAPTIVE_CORE with zero flags.
       Delivers the adaptive downmix with its own bound OAMD, LFE first
       if present. All supported frame rates use the Full QMF clock.
       Supply a block through object_updates and drain until OOA_END. */
    OOA_AC4_AJOC_ADAPTIVE_CORE = 1024u,
    /* Only with ADAPTIVE_CORE, required above three full-band inputs.
       Select Qin order for the first OAMD assignment. Move the final
       pair (even) or triple (odd) to the front of the full-band tracks. */
    OOA_AC4_AJOC_QIN_ORDER = 2048u,
    /* ABI 1.75. Query OOA_CAP_AC4_DIRECT_QMF with zero flags.
       Use only with DIRECT_OBJECTS, optionally with BIND_OAMD.
       Align direct signals to the A-JOC QMF clock at all frame rates.
       Allow 1 to 3 audio frames of lookahead and drain until OOA_END. */
    OOA_AC4_DIRECT_QMF = 4096u,
    /* ABI 1.80. Query OOA_CAP_AC4_OAMD_ZONES with zero flags.
       Requires DIRECT_OBJECTS with BIND_OAMD, or an A-JOC object
       output including ADAPTIVE_CORE. Supply a block through object_zones. */
    OOA_AC4_BIND_ZONES = 8192u,
    /* ABI 1.82. Query OOA_CAP_AC4_OAMD_DIVERGENCE with zero flags.
       Combine with BIND_ZONES. Supply a block through object_divergence. */
    OOA_AC4_BIND_DIVERGENCE = 16384u,
    /* ABI 1.84. Query OOA_CAP_AC4_HFR with zero flags. Combine with
       DIRECT_OBJECTS, GROUPED_CHANNELS or one A-JOC mode for frames split
       across 2 or 4 transmission AUs as well as ordinary frames. For
       fragmented OBJECTS, WET or ADAPTIVE also set OOA_AC4_AJOC_RATES.
       Supply a block through audio_frame_rate_index on push and finish. */
    OOA_AC4_HFR = 32768u,
    /* ABI 1.85. Query OOA_CAP_AC4_PRESENTATION with zero flags. Select
       one presentation within the enabled channel, direct object or
       A-JOC profile. The selectors are mutually exclusive
       and can be combined with HFR. Supply config through
       presentation and blocks through presentation_id_present on push
       and finish. With neither selector, the TOC must have a single
       presentation. Missing or ambiguous selections return OOA_UNSUPPORTED. */
    OOA_AC4_PRESENTATION_INDEX = 65536u,
    OOA_AC4_PRESENTATION_ID = 131072u,
    /* ABI 1.88. Query OOA_CAP_AC4_GROUPED_CHANNELS with zero flags.
       Accept a version-1 presentation in bitstream version 2 or,
       with OOA_CAP_AC4_EMBEDDED, version 1, with one local
       channel-coded SIMPLE/ASF substream. Existing channel
       width options still apply. Add HFR for two or four fragments. */
    OOA_AC4_GROUPED_CHANNELS = 262144u,
    /* ABI 1.90. Query OOA_CAP_AC4_OAMD_WIDTH with zero flags. Add to
       BIND_DIVERGENCE and BIND_ZONES. Supply the block through object_widths. */
    OOA_AC4_BIND_WIDTH = 524288u,
    /* ABI 1.91. Query OOA_CAP_AC4_OAMD_ANCHORS with zero flags. Requires
       BIND_WIDTH and its prerequisites. Supply the block through object_anchors. */
    OOA_AC4_BIND_ANCHORS = 1048576u,
    /* ABI 1.102. Query OOA_CAP_AC4_DIRECT_LFE with zero flags. Requires
       DIRECT_OBJECTS and combines with its options, HFR and the selectors.
       ABI 1.102 covers b_lfe in the first direct substream. With
       OOA_CAP_AC4_DIRECT_SUBSTREAMS (ABI 1.103), any dynamic substream
       can signal it. For a bed LFE also set DIRECT_BIND_SLOTS (ABI 1.109).
       OOA_AC4_OBJECT_SIGNALS_LFE_FIRST puts the LFE at signal 0 and
       preserves the order of the full-band signals.
       A second LFE needs DIRECT_DUAL_LFE. Groups without an LFE keep
       OBJECT_SIGNALS. Without this flag a direct LFE returns
       OOA_UNSUPPORTED. */
    OOA_AC4_DIRECT_LFE = 2097152u,
    /* ABI 1.109. Bind the signalled bed or ISF prefix and dynamic suffix.
       ADAPTIVE_CORE uses the downmix assignment and requires QIN_ORDER
       above three full-band inputs. OBJECTS, WET and ADAPTIVE use the
       independent upmix assignment. Supply a block through slots. */
    OOA_AC4_AJOC_BIND_SLOTS = 4194304u,
    /* ABI 1.109. Bind a direct group's declared signal identities.
       Requires DIRECT_OBJECTS and BIND_OAMD. Supply a block through slots.
       A bed with one LFE also requires DIRECT_LFE. Its first substream
       must carry the LFE and cover its position in the bed assignment
       (TS 103 190-2 clauses 6.3.2.10.4 to 6.3.2.10.6). The LFE keeps
       its bed instance at signal 0 in slots, updates and PCM. */
    OOA_AC4_DIRECT_BIND_SLOTS = 8388608u,
    /* ABI 1.112. Allow a bed with channel distribution enabled. Requires
       DIRECT_BIND_SLOTS or AJOC_BIND_SLOTS and an output block through
       distribute_bed_channels. Each role in the named layouts has one
       speaker, so ac4_slot_gains applies the usual bed matrix. The host
       owns any distribution across multiple speakers for one role. */
    OOA_AC4_ALLOW_DISTRIBUTED_BEDS = 16777216u,
    /* ABI 1.115. Query OOA_CAP_AC4_DIRECT_LFE with this flag alone.
       For ac4_create, add it to DIRECT_LFE and DIRECT_BIND_SLOTS.
       Accept a single bed declaring LFE and LFE2 in its first and
       second direct substreams (TS 103 190-2 clause 6.3.2.10.6).
       Ordinary single-LFE and full-band groups keep their layouts.
       ABI 1.135 main programme: add this bit to OOA_AC4_AJOC_MAIN and
       OOA_AC4_AJOC_BIND_SLOTS. Omit DIRECT_LFE and DIRECT_BIND_SLOTS. */
    OOA_AC4_DIRECT_DUAL_LFE = 33554432u,
    /* ABI 1.119. Query OOA_CAP_AC4_DIRECT_SLOTS or OOA_CAP_AC4_AJOC_SLOTS
       with this flag alone. For ac4_create, add it to DIRECT_BIND_SLOTS
       or to AJOC_BIND_SLOTS with a Full mode. At md_compat 7 the selected
       group may then deliver up to 30 full-band signals, including the
       complete SR15.9.5.1 ISF. Existing LFE options and ordering apply. */
    OOA_AC4_WIDE_OBJECTS = 67108864u,
    /* ABI 1.123. Query OOA_CAP_AC4_OAMD with this flag alone for
       front-to-back scaling of dynamic points with trim disabled. The
       scaled positions must stay within the room. Query the selected
       direct or A-JOC decoder separately. Query only. */
    OOA_AC4_OAMD_WARP = 134217728u,
    /* ABI 1.124. Query OOA_CAP_AC4_OAMD with this flag alone for
       layout-independent surround and height trim on dynamic points.
       Query only. The OAMD binding applies supported trim automatically. */
    OOA_AC4_OAMD_TRIM = 268435456u,
    /* ABI 1.125. Query OOA_CAP_AC4_OAMD with this flag alone. For
       bound direct or A-JOC objects, set this flag and trim_layout
       to include the selected layout's trim in object_updates[].gain.
       Without an explicit trim declaration this applies default trim.
       Use the same layout for speaker gains. PCM stays pre-gain.
       ABI 1.127: combine with OOA_AC4_BIND_ZONES in the capability
       query to check trim evaluated at the snapped speaker position. */
    OOA_AC4_OAMD_LAYOUT_TRIM = 536870912u,
    /* ABI 1.129. Query OOA_CAP_AC4_OAMD with this flag alone. Set
       together with OOA_AC4_OAMD_LAYOUT_TRIM and OOA_AC4_BIND_ANCHORS
       to compute layout trim at screen-anchored positions. */
    OOA_AC4_OAMD_SCREEN_TRIM = 1073741824u
};
/* ABI 1.130. Query OOA_CAP_AC4_OAMD with this flag alone. Binding
   applies OOA room-v1 front/back balance to supported dynamic points
   before screen mapping, snapping and gain trim. Query only. */
#define OOA_AC4_OAMD_BALANCE UINT32_C(0x80000000)
#define OOA_AC4_OBJECT_SIGNALS UINT32_MAX
#define OOA_AC4_OBJECT_SIGNALS_LFE_FIRST (UINT32_MAX - 1u)
#define OOA_AC4_OBJECT_SIGNALS_DUAL_LFE_FIRST (UINT32_MAX - 2u)
/* Playback screen centre and scale in AC-4 room coordinates.
   X spans [0,1] and Z spans [-1,1]. Each ratio is in (0,1].
   A full screen has origin (0.5,0) and ratios (1,1). */
typedef struct {
    double origin_x, origin_z, width_ratio, height_ratio;
} ooa_ac4_screen;
typedef struct {
    uint32_t struct_size, required_flags, input_mode;
    uint64_t epoch;
    /* ABI 1.85. Zero-based index in the full TOC or unique signalled
       presentation ID, according to required_flags. Zero is valid for both. */
    uint32_t presentation;
    /* ABI 1.125. Named speaker layout, e.g. OOA_5_1_4. Read only
       with OOA_AC4_OAMD_LAYOUT_TRIM. Reset retains this choice. */
    uint32_t trim_layout;
    /* ABI 1.129. Read only with OOA_AC4_OAMD_SCREEN_TRIM. Supply the
       same playback geometry to ac4_anchor_gains when rendering. */
    ooa_ac4_screen trim_screen;
} ooa_ac4_config;
/* ABI 1.64. Each update addresses one zero-based interleaved signal.
   PCM offsets are relative to this block. Positions are room coordinates
   from left to right, front to back and down to up. Gain is linear.
   In LFE_FIRST mode signal zero carries LFE, with no spatial coordinates.
   Apply its timed gain and activity to the LFE feed only. */
typedef struct {
    uint32_t signal_index, sample_offset, ramp_samples, active;
    double gain, priority, x, y, z;
} ooa_ac4_object_update;
/* TS 103 190-2 tables 103 and 104. zone_mask codes 0..5 have the
   names OOA_ZONE_ALL through OOA_ZONE_SURROUND_ONLY. The AC-4 speaker
   assignments follow table A.29. elevation and snap are Boolean. */
enum { OOA_AC4_ZONE_PROSCENIUM_ONLY = 6 };
typedef struct {
    uint32_t zone_mask, elevation, snap;
} ooa_ac4_zone;
/* TS 103 190-2 tables 105 and 106. Normalized width on the left-right,
   front-back and vertical axes. Uniform width has three equal components. */
typedef struct {
    double x, y, z;
} ooa_ac4_width;
/* TS 103 190-2 tables 105, 107, 108. screen_factor in [0,1]. A zero
   factor means room coordinates and depth_exponent = 0. Otherwise the
   exponent is in (0,2]. distance_factor is zero when absent or greater
   than 1, including +infinity for b_obj_at_infinity. Distance is metadata only. */
typedef struct {
    double screen_factor, depth_exponent, distance_factor;
} ooa_ac4_anchor;
/* The reader owns pcm and all object arrays until its next push, finish,
   reset or destroy. frames counts samples per channel. Interleaved channel order:
   1: C. 2: L,R. 5: L,R,C,Ls,Rs. 6: L,R,C,Ls,Rs,LFE.
   start_sample and access_unit count from zero after create/reset.
   source_byte_offset counts input bytes, excluding any container headers.
   Each block carries one complete audio frame and its metadata. For
   split frames, access_unit, source_byte_offset, frame_rate_index,
   sequence_counter and independent refer to the first transmission AU.
   independent reports the global I-frame flag. A selected presentation
   can start independently while another requires earlier AUs.
   source_bytes sums the input bytes across all AUs of the audio frame.
   lookahead_access_units is the steady-state bound in transmission AUs
   following the first, (F - 1) + F * L for rate_fraction F and codec
   lookahead L in audio frames. Splices and finish may deliver earlier.
   The output sample clock is unchanged. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t epoch, access_unit, source_byte_offset;
    int64_t start_sample;
    uint32_t sample_rate, frames, channels;
    const float* pcm;
    uint32_t source_bytes, frame_rate_index, sequence_counter, independent, lookahead_access_units;
    double input_dialnorm_dbfs;
    uint32_t drc_present, dialogue_present, emdf_payloads;
    /* ABI 1.63. Preserve the ABI 1.62 tail padding on 64-bit targets.
       Modes 0,1,3,4 denote mono, stereo, 5.0 and 5.1. Modes 5-10 use
       L,R,C,Ls,Rs then Lb,Rb (5/6), Lw,Rw (7/8) or Tfl,Tfr (9/10).
       Even modes in this range append LFE as the eighth channel.
       OOA_AC4_OBJECT_SIGNALS (1.64): channels counts interleaved
       direct or reconstructed object signals, without a speaker map.
       OOA_AC4_OBJECT_SIGNALS_LFE_FIRST (1.66): channels includes
       one LFE signal followed by 1 to 17 full-band object signals.
       ABI 1.102: also direct objects with OOA_AC4_DIRECT_LFE.
       OOA_AC4_OBJECT_SIGNALS_DUAL_LFE_FIRST (1.115): signals 0 and 1
       are LFE and LFE2 of the same bed, followed by 1 to 17 full-band
       signals. With OOA_AC4_WIDE_OBJECTS the full-band limit rises to
       30 for direct and Full outputs. PCM, slots and updates share this order. */
    uint32_t reserved_after_emdf, channel_mode;
    /* ABI 1.64. Preserve 1.63 tail padding. Updates are in time order
       then signal order. With bound or reconstructed objects, retain values until
       the next update, including in a block without new updates. */
    uint32_t reserved_after_channel_mode, object_update_count;
    const ooa_ac4_object_update* object_updates;
    /* ABI 1.80. With BIND_ZONES one entry per update, in the same
       order. NULL without opt-in or updates. Ignore for dedicated LFE. */
    const ooa_ac4_zone* object_zones;
    /* ABI 1.82. With BIND_DIVERGENCE one value in [0,1] per update,
       before snap or room-edge limiting. NULL without opt-in or updates.
       Ignore for dedicated LFE. */
    const double* object_divergence;
    /* ABI 1.84. Number of transmission AUs per audio frame (1, 2, 4)
       and its audio frame rate index. Ordinary frames report 1 and
       frame_rate_index, including when HFR is enabled. */
    uint32_t rate_fraction, audio_frame_rate_index;
    /* ABI 1.85. Selected zero-based index and total presentation count
       in the first transmission AU's TOC. Read presentation_id only
       when presentation_id_present is set. */
    uint32_t presentation_index, presentation_count, presentation_id, presentation_id_present;
    /* ABI 1.90. With BIND_WIDTH one entry per update, before snap.
       NULL without opt-in or updates. Dedicated LFE has zero width. */
    const ooa_ac4_width* object_widths;
    /* ABI 1.91. One anchor per update with BIND_ANCHORS, otherwise NULL.
       Ignore for dedicated LFE. Same lifetime and order as object_updates. */
    const ooa_ac4_anchor* object_anchors;
    /* ABI 1.109. With AJOC_BIND_SLOTS or DIRECT_BIND_SLOTS, one
       identity per PCM channel, in interleaved
       signal order, including the separate LFE first when present.
       Same lifetime as pcm. object_updates index these slots. Only dynamic
       slots carry positions. Apply activity and gain to all slot kinds.
       NULL unless requested. Read interval blocks using blocks.stride. */
    const ooa_slot* slots;
    /* ABI 1.112. Effective distribution flag of the selected bed in this
       audio block. Zero for presentations without a selected bed. */
    uint32_t distribute_bed_channels;
    /* ABI 1.133. With AJOC_MAIN and GROUPED_CHANNELS, supply through
       this field. Bit i identifies a channel-coded signal at slots[i],
       including its LFE after reordering. The other slots carry object
       audio, including beds declared in OAMD. Zero in all other modes. */
    uint64_t channel_signal_mask;
} ooa_ac4_block;

/* ABI 1.86. A group of independently decoded presentations on a common
   transport clock. blocks borrows ooa_ac4_block entries in configuration
   order, then time order. Each ID covers the entire half-open interval
   [start_sample, start_sample + frames). All block data, including PCM and
   object updates, remains valid until push, finish, reset or destroy.
   Block lookahead excludes waiting for other programs. From the first AU,
   the steady-state input horizon ends at the maximum of access_unit +
   lookahead_access_units across all blocks. For errors localized to one
   program the diagnostic element_index refers to its configuration slot.
   Maintain a separate rendering history for each ID before routing the
   selected bus. The decoder leaves the choice of fade to the host. */
typedef struct ooa_ac4_playback ooa_ac4_playback;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t selected_id;
    int64_t start_sample;
    uint32_t sample_rate, frames;
    ooa_array blocks;
} ooa_ac4_interval;

/* ABI 1.63. Optional MPEG-H LC frequency-domain stereo reader.
   OOA_BYTE_STREAM takes MHAS chunks with in-band configuration.
   OOA_ACCESS_UNIT takes one bare mha1 frame per push. Supply the raw
   MPEG-H configuration payload at create time, excluding box headers
   and the configuration record wrapper. The reader retains its own copy.
   OOA_CAP_MPEGH_FD_DEPENDENT (1.64) permits dependent frames after an
   independent AU. Preserve all intervening AUs, including fully trimmed
   ones. Decode from an independent entry point to restore state on seek.
   OOA_CAP_MPEGH_FD_SHORT (1.65) covers transitions and grouped eight-short
   windows within the same 1024-sample AU clock.
   OOA_CAP_MPEGH_FD_KBD and OOA_CAP_MPEGH_FD_TNS (1.66) cover Kaiser-Bessel
   derived windows and temporal noise shaping, selected by the bitstream.
   OOA_CAP_MPEGH_FD_SEPARATE (1.69) permits separate channel windows and
   transitions back to common windows with distinct previous slopes.
   OOA_CAP_MPEGH_FD_PREDICTION (1.83) covers bitstream-selected stereo
   prediction in channel pairs. Query with zero flags.
   OOA_CAP_MPEGH_FD_FDP (1.105) reports a build with the local FDP
   tables. Dependent long windows with fdp_data_present then decode in
   every mode. Without it they fail with OOA_UNSUPPORTED. Query with zero
   flags. Libraries before 1.105 do not report this.
   ABI 1.70. Query OOA_CAP_MPEGH_FD_BED with zero flags. Set
   OOA_MPEGH_FD_BED on creation for SCE, CPE and LFE elements. A zero
   flag set selects a single stereo pair. See BED_GROUPS for ABI 1.129.
   Bed mode requires output capacity through speaker_roles.
   ABI 1.71. Query OOA_CAP_MPEGH_FD_OBJECTS with zero flags. Create
   with OOA_MPEGH_FD_OBJECTS alone to receive point object groups
   with low-delay metadata, optionally preceded by a loudspeaker bed.
   This mode requires output capacity through object_updates. */
/* ABI 1.74. Query OOA_CAP_MPEGH_FD_SPREAD with zero flags. Combine
   OOA_MPEGH_FD_SPREAD with OOA_MPEGH_FD_OBJECTS to receive the spread
   of each object. Supply a block through object_spreads. */
/* ABI 1.76. Query OOA_CAP_MPEGH_FD_HOA with zero flags. Set
   OOA_MPEGH_FD_HOA alone for a first-order ambient sound field.
   Supply a block through hoa_normalization. All FD modes parse channel
   element lengths when signalled in the stream. Query this separately
   with OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS and zero flags. */
/* ABI 1.131. Query OOA_CAP_MPEGH_FD_HOA with OOA_MPEGH_FD_BED alone.
   Set BED | HOA to decode speaker groups followed by one HOA group.
   Each PCM frame starts with the discrete speakers and ends with
   (hoa_order + 1)^2 ACN/N3D channels. */
/* ABI 1.132. Query OOA_CAP_MPEGH_FD_HOA with OOA_MPEGH_FD_OBJECTS
   alone. Create with OBJECTS | HOA for an optional speaker prefix,
   dry object signals, then one HOA group. */
/* ABI 1.133. Query OOA_CAP_MPEGH_FD_HOA with OOA_MPEGH_FD_MAE
   alone. Add MAE to HOA, BED | HOA or OBJECTS | HOA. Use group
   selection and gain to control the entire sound field. */
enum { OOA_MPEGH_FD_BED = 2u, OOA_MPEGH_FD_OBJECTS = 4u, OOA_MPEGH_FD_SPREAD = 8u,
       OOA_MPEGH_FD_MAE = 16u, OOA_MPEGH_FD_HOA = 32u,
       /* ABI 1.78. Both options require MAE. Query the corresponding
          OOA_CAP_MPEGH_FD_MAE_* feature with zero flags. POSITION
          also requires OBJECTS. MAE_DOWNMIX selects preset conditions.
          With BED_DOWNMIX (ABI 1.130) it also selects a matrix ID. */
       OOA_MPEGH_FD_MAE_POSITION = 64u, OOA_MPEGH_FD_MAE_DOWNMIX = 128u,
       /* ABI 1.82. Query OOA_CAP_MPEGH_FD_HOA_HIGHER with zero flags.
          Combine with HOA to allow fixed ambient orders 1, 2 and 3.
          With ABI 1.86 query OOA_CAP_MPEGH_FD_HOA_VARIABLE to also
          accept additional ambient ACNs with these same flags.
          Directional slots still require HOA_DIRECTIONS. */
       OOA_MPEGH_FD_HOA_HIGHER = 256u,
       /* ABI 1.83. Query OOA_CAP_MPEGH_FD_HOA_DIRECTIONS with zero flags.
          Combine with HOA and HOA_HIGHER for directional synthesis.
          Query OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION for prediction.
          Supply the same output prefix through hoa_normalization. */
       OOA_MPEGH_FD_HOA_DIRECTIONS = 512u,
       /* ABI 1.87. Query OOA_CAP_MPEGH_FD_HOA_VECTORS with zero flags.
          Combine with HOA and HOA_HIGHER for scalar-quantized vectors
          (NbitsQ=5) or any stream with no fixed slots (MinAmbHoaOrder=-1).
          With OOA_CAP_MPEGH_FD_HOA_HUFFMAN this also accepts NbitsQ=6..15.
          With OOA_CAP_MPEGH_FD_HOA_CODEBOOK this also accepts supported
          NbitsQ=4 dictionaries. Direction slots and dictionary 0 also
          need HOA_DIRECTIONS. Transport count may
          be smaller than the number of reconstructed ACN components. */
       OOA_MPEGH_FD_HOA_VECTORS = 1024u,
       /* ABI 1.108. Combine with BED to apply one coded matrix.
          Output PCM, layout, speaker indices and roles describe the target.
          ABI 1.130: query OOA_CAP_MPEGH_FD_BED_DOWNMIX with OOA_MPEGH_FD_MAE
          alone for interactive source groups. On creation combine BED,
          BED_DOWNMIX and MAE. The matrix ID selects preset conditions. */
       OOA_MPEGH_FD_BED_DOWNMIX = 2048u,
       /* ABI 1.111. Query OOA_CAP_MPEGH_FD_BED with this flag alone.
          Combine only with OOA_MPEGH_FD_BED on creation to accept CICP 13
          (LC Level 4, 24 channels) in addition to the smaller layouts.
          CICP indices 26 and 36 always map to OOA_LFE and OOA_LFE2,
          respectively. Use cicp_speakers to distinguish feeds at
          identical angles and to follow the declared channel order. */
       OOA_MPEGH_FD_BED_22_2 = 4096u,
       /* ABI 1.112. Query OOA_CAP_MPEGH_FD_OBJECTS with this flag alone
          to check for dependent AUs with absent or zero-length OAM.
          Object readers reuse the last complete subframe schedule.
          Query only. Creation still uses the ordinary object options. */
       OOA_MPEGH_FD_OAM_REUSE = 8192u,
       /* ABI 1.113. Query OOA_CAP_MPEGH_FD_BED with this flag alone for
          a full set of 24 explicit CICP speaker indices equivalent to
          layout 13. Use BED | BED_22_2 for direct output, or BED |
          BED_DOWNMIX for a coded matrix. Query only. */
       OOA_MPEGH_FD_BED_22_2_INDEXED = 16384u,
       /* ABI 1.113. Query OOA_CAP_MPEGH_FD with this flag alone for raw
          MHAS main programme decoding alongside label 2049 earcons.
          The reader validates the earcons and delivers main audio only.
          Query only. Creation uses the ordinary FD options. */
       OOA_MPEGH_FD_EARCON = 32768u,
       /* ABI 1.115. Query OOA_CAP_MPEGH_FD_OBJECTS with this flag alone
          for OAM carrying dynamic object priorities. The decoder keeps all
          objects and applies their signalled gains. Since ABI 1.121, query
          OOA_CAP_MPEGH_FD_SPREAD with this flag alone for absolute
          three-axis updates with dynamic priorities. Query only. */
       OOA_MPEGH_FD_OAM_PRIORITY = 65536u,
       /* ABI 1.117. Query OOA_CAP_MPEGH_FD_OBJECTS with this flag alone
          for consecutive object groups with independent update clocks.
          Updates use the global signal index. Query only. */
       OOA_MPEGH_FD_OAM_GROUPS = 131072u,
       /* ABI 1.118. Query OOA_CAP_MPEGH_FD_SPREAD with this flag alone.
          On creation add it to OBJECTS | SPREAD for independent group
          modes. Requires output through uniform_spread_mask. Without it
          all groups must use the same spread encoding. */
       OOA_MPEGH_FD_GROUP_SPREAD = 262144u,
       /* ABI 1.120. Query OOA_CAP_MPEGH_FD_BED_DOWNMIX with this flag
          alone. On creation add it to BED | BED_DOWNMIX to allow frequency-
          dependent input equalizers. Such a matrix delays delivery by one
          outer AU. Flat passive matrices still deliver each AU immediately. */
       OOA_MPEGH_FD_DOWNMIX_EQ = 524288u,
       /* ABI 1.122. Query OOA_CAP_MPEGH_FD_SPREAD with this flag alone.
          Absolute updates of fixed spread reset the width of updated
          objects and retain their height and depth. Query only. */
       OOA_MPEGH_FD_FIXED_SPREAD_REFRESH = 1048576u,
       /* ABI 1.123. Query OOA_CAP_MPEGH_FD_OBJECTS or OOA_CAP_MPEGH_FD_HOA
          with this flag alone. Add to object or HOA reader options to use
          OOA's completion-AU timing for consecutive dependent fragments.
          Earlier AUs repeat authored OAM targets or hold the last gain
          exponents of a fully fixed ambient field. With ABI 1.128,
          query OOA_CAP_MPEGH_FD_HOA_VARIABLE with this same flag to
          hold variable HOA slot endpoints between fragments. */
       OOA_MPEGH_FD_METADATA_AT_END = 2097152u,
       /* ABI 1.124. Query OOA_CAP_MPEGH_FD_BED_DOWNMIX with this flag
          alone. Add to BED | BED_DOWNMIX to allow authored active matrices
          with one AU of lookahead. Passive input keeps its original timing.
          Frequency-selective input EQ still requires DOWNMIX_EQ. */
       OOA_MPEGH_FD_ACTIVE_DOWNMIX = 4194304u,
       /* ABI 1.125. Query OOA_CAP_MPEGH_FD_OBJECTS with this flag alone.
          An independent AU with one embedded AudioPreRoll AU can reuse
          an omitted or zero-length OAM group. During playback its authored
          schedule and fixed flags must match the live history. Query only. */
       OOA_MPEGH_FD_OAM_PREROLL = 8388608u,
       /* ABI 1.126. Query OOA_CAP_MPEGH_FD with this flag alone for the
          48 kHz Baseline Levels 1-4 FD subset (beds and objects), including
          compatible LC signalling. The configuration selects the profile. */
       OOA_MPEGH_FD_BASELINE = 16777216u,
       /* ABI 1.127. Query OOA_CAP_MPEGH_FD_BED_DOWNMIX with this flag
          alone for authored matrices addressing multiple channel groups.
          Query only. Use the existing bed downmix options for playback. */
       OOA_MPEGH_FD_GROUP_DOWNMIX = 33554432u,
       /* ABI 1.129. Query OOA_CAP_MPEGH_FD_BED or OOA_CAP_MPEGH_FD_OBJECTS
          with this flag alone for multiple discrete channel groups with
          distinct speaker identities. To keep the source groups separate
          and allow a speaker in multiple groups, also set this flag on
          creation. Supply a block through bed_group_start_mask.
          Incompatible with authored bed downmix. */
       OOA_MPEGH_FD_BED_GROUPS = 67108864u };
typedef struct ooa_mpegh_reader ooa_mpegh_reader;
typedef struct {
    uint32_t struct_size, required_flags, input_mode;
    uint64_t epoch;
    const uint8_t* raw_config;
    uint32_t raw_config_bytes;
    /* ABI 1.78. Supply downmix_id (0..127) with MAE_DOWNMIX. */
    uint32_t reserved_after_config, downmix_id;
    /* ABI 1.108. With BED_DOWNMIX supply the target CICP layout (1..63).
       The matrix must be unique for this layout and, when supplied,
       the MAE_DOWNMIX ID (ABI 1.130). */
    uint32_t reserved_after_downmix_id, downmix_layout;
} ooa_mpegh_config;
/* ABI 1.71. Angles in degrees, positive left/up. Radius and gain are
   linear. A zero-spread point uses the direction and gain for playback. */
typedef struct {
    double azimuth, elevation, radius, gain;
} ooa_mpegh_object_point;
/* signal_index addresses the interleaved PCM from zero. For a retained
   sample j, k = trim_start + j. In [begin_sample,end_sample) interpolate
   speaker gains from first to last at (k - begin + 1) / (end - begin). */
typedef struct {
    uint32_t signal_index, begin_sample, end_sample;
    ooa_mpegh_object_point first, last;
} ooa_mpegh_object_update;
/* OAM half-angles (degrees) and linear depth, before renderer projection.
   Uniform spread carries width only. Height and depth then equal zero. */
typedef struct { ooa_extent first, last; } ooa_mpegh_object_spread;
/* Interleaved PCM and all arrays are borrowed until the next push, finish, reset
   or destroy. start_sample counts retained frames from zero per epoch.
   trim_start and trim_end count discarded samples per channel. Source
   ranges cover the complete MHAS frame packet including its header, or
   the bare AU for mha1 (label zero). access_unit counts outer AUs only. */
typedef struct {
    OOA_OUT_HEADER;
    uint64_t epoch, access_unit, source_byte_offset;
    int64_t start_sample;
    uint32_t sample_rate, frames, channels;
    const float* pcm;
    uint32_t source_bytes;
    uint64_t label;
    uint32_t independent, preroll_count, trim_start, trim_end;
    /* ABI 1.70. CICP layout ID, or zero for explicit, flexible, unmerged
       multi-group or object-only input.
       Both arrays describe only the speaker prefix in PCM order.
       The first gives exact CICP indices, the second OOA_FRONT_LEFT etc.
       The prefix ends before the first object or HOA component. */
    uint32_t cicp_layout;
    const uint32_t* cicp_speakers;
    const uint32_t* speaker_roles;
    /* ABI 1.71. Dry object signals follow the speaker channels. With no
       bed, cicp_layout is zero and the two speaker pointers are NULL.
       Updates cover the full 1024-sample AU even when fully trimmed,
       ordered by begin_sample then signal_index. */
    uint32_t object_count, object_update_count;
    const ooa_mpegh_object_update* object_updates;
    /* ABI 1.74. In spread mode, one entry per object_updates element
       in the same order and on the same untrimmed clock. Otherwise NULL. */
    uint32_t uniform_spread, reserved_after_spread;
    const ooa_mpegh_object_spread* object_spreads;
    /* ABI 1.76. Order 1 returns four ACN/N3D components (W,Y,Z,X).
       HOA_HIGHER allows orders 2 and 3 with 9 and 16 components.
       With HOA the last H = (hoa_order + 1)^2 channels are reconstructed
       components. Without HOA both H and hoa_order are zero. The first
       channels - H - object_count slots hold the speaker signals. PCM
       stride is channels, independent of the encoded transport count. */
    uint32_t hoa_order, hoa_normalization;
    /* ABI 1.118. With GROUP_SPREAD bit i is 1 for width-only coding
       on object i (signal_index minus the speaker count), otherwise
       W, H and D are independent. uniform_spread is 1 iff all objects
       use width-only coding. The mask is zero unless requested. */
    uint32_t uniform_spread_mask;
    /* ABI 1.129. With OOA_MPEGH_FD_BED_GROUPS, bit i marks the first
       signal of each channel group in PCM order. The first bed signal
       starts group zero. Speakers are unique within each group. Zero
       for no bed or when the grouping flag was omitted. */
    uint32_t bed_group_start_mask;
} ooa_mpegh_block;

/* ABI 1.77. Opt in with OOA_MPEGH_FD_MAE plus BED or OBJECTS
   (with optional SPREAD). ABI 1.133 also allows HOA with or without
   preceding speakers and objects. Query OOA_CAP_MPEGH_FD_MAE with zero flags.
   A complete scene must precede the first AU. The initial selection is
   the lowest preset ID if present, otherwise the signalled defaults.
   PCM includes the selected group gains. Apply the independent OAM
   endpoint gains at rendering time. */
#define OOA_MPEGH_NONE UINT32_MAX
enum { OOA_MPEGH_SET_ON = 1u, OOA_MPEGH_SET_MEMBER = 2u, OOA_MPEGH_SET_GAIN = 4u,
       OOA_MPEGH_SET_POSITION = 8u };
/* ABI 1.78. Absolute offsets relative to each object's OAM coordinates.
   Degrees positive left/up. The distance factor multiplies the radius.
   The unit-distance loudspeaker projection consumes the angles. */
typedef struct { float azimuth, elevation, distance_factor; } ooa_mpegh_offset;
typedef struct {
    uint32_t allow_position;
    ooa_mpegh_offset current, minimum, maximum;
} ooa_mpegh_position_info;
/* Address a group or a switch by ID. Only switches accept SET_MEMBER.
   For a switch member use switch_group=1 and the switch ID. Supply at
   most one record per target. Gain is absolute, in dB. */
typedef struct {
    uint32_t id, switch_group, fields, on, member;
    float gain_db;
} ooa_mpegh_control;
typedef struct {
    uint32_t struct_size, required_flags, preset_id, control_count;
    const ooa_mpegh_control* controls;
    /* ABI 1.78. When any control has SET_POSITION, supply one entry
       per control. Only entries with the flag are read. */
    const ooa_mpegh_offset* positions;
} ooa_mpegh_selection;
/* signal_mask bit i selects metadata element i before any coded downmix.
   Speakers and objects each occupy one bit. A terminal HOA group uses
   one more bit for all of its ACN channels (ABI 1.133).
   switch_id is OOA_MPEGH_NONE for independent groups.
   selected retains the member even when muted.
   min_gain_db can be negative infinity. The gain limits apply to user
   controls only. Check allow_gain before using them. */
typedef struct {
    uint32_t id, switch_id, signal_mask, on, selected;
    uint32_t allow_on_off, allow_member, allow_gain;
    float gain_db, min_gain_db, max_gain_db;
} ooa_mpegh_group;
typedef struct {
    OOA_OUT_HEADER;
    uint32_t scene_id, preset_id, group_count, preset_count;
    const ooa_mpegh_group* groups;
    const uint32_t* preset_ids;
    /* ABI 1.78. MAE_POSITION requires capacity through positions.
       positions[i] describes groups[i]. Otherwise positions is NULL.
       MAE_DOWNMIX and BED_DOWNMIX (ABI 1.130) each require capacity
       through downmix_id. It reports the selected ID, including an
       automatically chosen matrix, or OOA_MPEGH_NONE without either. */
    uint32_t downmix_id;
    const ooa_mpegh_position_info* positions;
} ooa_mpegh_interaction;

/* ABI 1.8. A DTS reader returns owned OOA_SCENE_PROFILE frames.
   Split Core access units can accumulate until a complete frame is ready.
   AUTO and COMPATIBILITY_BED return named DirectSpeakers.
   FIXED_HEIGHTS denotes the verified 48 kHz 7.1.4 presentation.
   OOA_CAP_DTS_UHD_OBJECTS independently indicates support for the
   general-mix UHD XLL point subset. Select it explicitly with
   OOA_DTS_UHD_OBJECTS. It does not require the Core/HD decode backend. */
typedef struct ooa_dts_reader ooa_dts_reader;
enum {
    OOA_DTS_AUTO, OOA_DTS_COMPATIBILITY_BED, OOA_DTS_UHD_OBJECTS,
    /* ABI 1.13. Experimental OOA XLLX mode 1 model. Each complete scene
       has a 7.1.4 bed (element 1) and points at one position per AU.
       Point index n maps to element and signal ID 0x100 + n.
       Set required_flags and object_count to zero. */
    OOA_DTS_HD_MODE1_V1,
    /* ABI 1.14. Experimental HD objects v1 extends the Mode 1 subset
       with a 5.1 bed and one D0 point, or a 7.1.4 bed and two Mode 0
       D1 points. Use the same point IDs and read hd_fold on each AU.
       ABI 1.15 adds D0 front components and D4 points only when the
       reader sets OOA_DTS_HD_EXPANDED_SOURCES. */
    OOA_DTS_HD_OBJECTS_V1 = 4,
    /* ABI 1.17. Each AU must carry a supported Core. Native Core modes
       take zero flags by default or OOA_DTS_SELECT_EXSS_PRESENTATION
       from ABI 1.42. Keep object_count zero.
       The HD object presentation includes expanded
       sources and uses the same point IDs as HD_OBJECTS_V1. During XLL
       buffering or stream switches the native XLL bed and object readers
       can return the current same-rate Core or ES bed. Check each frame's
       compatibility_fallback, intent and speaker roles. Fixed heights and
       higher-rate XLL use explicit preroll for initial buffering. */
    OOA_DTS_NATIVE_CORE_V1 = 5,       /* Core channels. */
    OOA_DTS_NATIVE_XLL_CORE_V1 = 6,   /* XLL bed with Core residual support. */
    OOA_DTS_NATIVE_HD_OBJECTS_V1 = 7, /* XLL bed and separate HD objects. */
    OOA_DTS_NATIVE_FIXED_HEIGHTS_V1 = 8, /* Fixed 7.1.4 only, no compatibility fallback. */
    /* ABI 1.19. Requires an X96 extension. Delivers 88.2 or 96 kHz channels
       normalized from signed Q23 and reports OOA_DTS_96_24. */
    OOA_DTS_NATIVE_96_24_V1 = 9,
    /* ABI 1.19. Requires XCh and reports OOA_DTS_ES. */
    OOA_DTS_NATIVE_ES_V1 = 10,
    /* ABI 1.20. Named bed (OOA_DTS_HD_HRA) from supported extension
       components. XXCH and XBR retain the Core rate. An ExSS asset
       must signal that rate (no 11.025 kHz code). X96 requires a
       44.1 or 48 kHz Core and doubles the output rate. */
    OOA_DTS_NATIVE_HRA_V1 = 11,
    /* ABI 1.21. Standalone ExSS 0 with a single LBR asset by default.
       Begin with decoder initialization. Reports OOA_DTS_EXPRESS and
       supports snapshots. Keep object_count zero. See express_presentation
       for explicit programme selection from ABI 1.24. */
    OOA_DTS_NATIVE_EXPRESS_V1 = 12,
    /* ABI 1.23. Experimental native UHD ACE. One AU of lookahead.
       Channel PCM is available even with incomplete speaker binding. */
    OOA_DTS_NATIVE_ACE_V1 = 13,
    /* ABI 1.25. Standalone ExSS 0 with an independent XLL bed, no Core.
       Optional exss_presentation from ABI 1.42. Reports OOA_DTS_HD_MA.
       See hd_au_flags for scheduled mute and stream-switch fade-in. */
    OOA_DTS_NATIVE_XLL_V1 = 14,
    /* ABI 1.40 with OOA_DTS_NATIVE_EXPRESS. Decode the selected LBR
       asset's embedded stereo pair as FL/FR, reporting OOA_DTS_EXPRESS.
       Requires LBR_FLAG_STEREO_DOWNMIX. Missing mix: OOA_UNSUPPORTED.
       Programme selection, preroll and cloning follow the original bed. */
    OOA_DTS_NATIVE_EXPRESS_STEREO_V1 = 15,
    /* ABI 1.41 with OOA_DTS_NATIVE_CORE. Select A or B from AMODE 1.
       Output centre and optional separate LFE.
       Other AMODE values return OOA_UNSUPPORTED. */
    OOA_DTS_NATIVE_MONO_A_V1 = 16,
    OOA_DTS_NATIVE_MONO_B_V1 = 17,
    /* ABI 1.43. Select an ExSS 0 programme with multiple active
       assets via OOA_DTS_SELECT_EXSS_PRESENTATION. Requires native
       Core and each contributing bed's decoder. Delivers the authored
       speaker mix at the common PCM clock. */
    OOA_DTS_NATIVE_EXSS_MIX_V1 = 18,
    /* ABI 1.101. Select the native channel decoder from the first AU.
       Unfold verified fixed heights and otherwise deliver the channel bed.
       Reset before changing presentation. Query OOA_DTS_NATIVE_AUTO. */
    OOA_DTS_NATIVE_AUTO_V1 = 19
};
/* ABI 1.14. How HD point contributions were removed from the bed. */
enum {
    OOA_DTS_FOLD_NONE = 0,     /* Channel or UHD presentation. */
    OOA_DTS_FOLD_EXPLICIT = 1, /* Fold rows carried in the AU. */
    OOA_DTS_FOLD_POSITION = 2, /* Approximate VBAP gains from point positions. */
    /* ABI 1.15. Expanded HD sources, also included in native HD objects. */
    OOA_DTS_FOLD_COMPONENTS = 3, /* One declaration with separate C, L, R planes. */
    OOA_DTS_FOLD_MIXED = 4       /* Explicit rows and approximate position gains. */
};
/* ABI 1.16. Bits in ooa_dts_info.hd_au_flags only. */
enum {
    /* This AU supplies the static ExSS mapping. Audio and inverse fold
       history may still be required. */
    OOA_DTS_HD_STATIC_FIELDS = 1u,
    /* At least one main XLL channel codes a difference from the Core.
       Reproducing continuous PCM may require all preceding AUs. */
    OOA_DTS_HD_CORE_RESIDUAL = 2u,
    /* ABI 1.25. Standalone XLL. Mutually exclusive. A scheduled
       mute occupies the declared interval and has base_decoded=0.
       The first playable AU after a stream ID change ramps to unity.
       ABI 1.45: a mix sets each flag only when it applies to every
       active asset. See exss_xll for individual assets. */
    OOA_DTS_HD_XLL_MUTED = 4u,
    OOA_DTS_HD_XLL_FADE_IN = 8u
};
enum { OOA_DTS_MAX_OBJECT_IDS = 32 };
enum {
    OOA_DTS_UNKNOWN, OOA_DTS_CORE, OOA_DTS_ES, OOA_DTS_96_24,
    OOA_DTS_HD_HRA, OOA_DTS_HD_MA, OOA_DTS_HD_MA_X, OOA_DTS_HD_MA_X_IMAX, OOA_DTS_EXPRESS,
    OOA_DTS_UHD_XLL, OOA_DTS_UHD_ACE, OOA_DTS_EXSS_MIX
};
enum { OOA_DTS_ACE_MAX_CHANNELS = 10 };
enum { OOA_DTS_ACE_UNIFORM11, OOA_DTS_ACE_UNARY21 };
enum { OOA_DTS_ACE_UNIQUE, OOA_DTS_ACE_PARTIAL, OOA_DTS_ACE_EXTERNAL };
/* ABI 1.23. An inline group, read only when fully covered by the
   enclosing configuration. Zero selects Table 9-56 and coded order.
   UNARY21 selects the experimental predictive allocation syntax.
   Supply every role in coded order, low frequency, individual mono
   streams, then left/right pairs from the stereo streams. In ABI 1.65
   this order can also distinguish two valid metadata header layouts.
   ABI 1.95 accepts UNKNOWN_ROLE in unconfirmed slots. A unique assignment
   returns EXTERNAL in declared order. Otherwise PARTIAL preserves coded
   order and marks each resolved slot in coded_known_mask. */
#define OOA_DTS_ACE_UNKNOWN_ROLE UINT32_MAX
typedef struct {
    uint32_t prediction, source_count;
    uint32_t source_roles[OOA_DTS_ACE_MAX_CHANNELS];
} ooa_dts_ace_options;
/* ABI 1.81. Reader flag for OOA_DTS_NATIVE_ACE_V1. Requires the
   ace_channel_mask field below. Query OOA_DTS_NATIVE_ACE and check
   abi_minor >= 81. This bit in frame_create has a separate meaning. */
#define OOA_DTS_ACE_CHANNEL_MASK UINT32_C(0x01000000)
/* ABI 1.98. Experimental ACE spectral profile: envelope masking,
   per-bin first refinement including the uncoded tail, and centered
   long-window partitions. The prediction code remains an independent
   choice. Query OOA_CAP_DTS_DECODE with OOA_DTS_NATIVE_ACE | this flag.
   Set this flag in ooa_dts_config.required_flags for native ACE. */
#define OOA_DTS_ACE_ENVELOPE_V1 UINT32_C(0x00001000)
/* ABI 1.36. Use this bit only in ooa_dts_config.required_flags for
   OOA_DTS_UHD_OBJECTS. Check abi_minor >= 36 and OOA_CAP_DTS_UHD_OBJECTS
   for availability. */
#define OOA_DTS_UHD_ADJUSTMENTS UINT32_C(0x80000000)
/* ABI 1.42. Scoped to ooa_dts_config.required_flags. For ExSS 0
   programme selection check abi_minor >= 42 and the requested native
   decoder capability. In queries this bit retains OOA_POINT_LAYOUT_MIXES. */
#define OOA_DTS_SELECT_EXSS_PRESENTATION UINT32_C(0x40000000)
/* ABI 1.128. Scoped to ooa_dts_config.required_flags for
   OOA_DTS_NATIVE_EXPRESS_V1. Check abi_minor >= 128 and query
   OOA_CAP_DTS_DECODE with OOA_DTS_NATIVE_EXPRESS alone. For a known
   LFE ADPCM predictor width, set one flag. The default uses the LBR
   declaration. Either programme selector may accompany the override.
   Reset and clone preserve it. The ExSS precision limit still applies. */
#define OOA_DTS_EXPRESS_LFE16 UINT32_C(0x00000001)
#define OOA_DTS_EXPRESS_LFE24 UINT32_C(0x00000002)
/* ABI 1.44. Reader configuration only. Combine with
   OOA_DTS_SELECT_EXSS_PRESENTATION for OOA_DTS_NATIVE_EXSS_MIX_V1.
   Check abi_minor >= 44 and the native Core decoder capability.
   Capability queries keep the OOA_LAYOUT_MIX_SMOOTHING meaning. */
#define OOA_DTS_EXSS_MIX_DRC_PERCENT UINT32_C(0x20000000)
/* ABI 1.49. Reader configuration only. Allow 48/96 kHz ExSS assets
   sharing a frame duration to mix at the first AU's primary rate.
   From ABI 1.124 a later primary can have a different asset rate.
   Output stays on the initial clock, including when primed by preroll.
   ABI 1.50 also supports 44.1/88.2 kHz within that clock family.
   ABI 1.94 supports all pairs or combinations within one of these
   families (kHz): 8/16/32/64/128, 22.05/44.1/88.2/176.4, 12/24/48/96/192.
   An implicit external primary Core may also output 11.025 kHz
   in the 44.1 kHz family. Each asset keeps its rate and needs its own decoder.
   Requires OOA_DTS_NATIVE_EXSS_MIX_V1 and OOA_DTS_SELECT_EXSS_PRESENTATION.
   Check abi_minor >= 49 and OOA_DTS_NATIVE_CORE before opting in. */
#define OOA_DTS_EXSS_MIX_RESAMPLE UINT32_C(0x10000000)
/* One adjustment per distinct object ID (0..223). All values are finite.
   gain_db in [-200,12], with -200 denoting mute. Deltas in [-180,180]
   degrees, positive left and up. At each active occurrence, a request
   for a noninteractive object or outside its limits yields OOA_INVALID_ARGUMENT. */
typedef struct {
    uint32_t struct_size, object_id;
    double gain_db, azimuth_delta, elevation_delta;
} ooa_dts_uhd_adjustment;
/* Default: one complete access unit per push, automatic presentation.
   The sample clock and byte positions start at the supplied origins.
   Input is untrimmed. Supply codec history before the intended playback point. */
typedef struct {
    uint32_t struct_size, required_flags, input_mode, presentation;
    uint64_t epoch;
    int64_t start_sample;
    uint64_t source_byte_offset;
    /* ABI 1.11. For OOA_DTS_UHD_OBJECTS, include in required_flags
       OOA_DTS_SELECT_OBJECTS and list 1..32 distinct object (0..223)
       or group (224..255) IDs. This replaces defaults before group masks
       are applied. Missing IDs contribute no elements. Selection stays
       fixed across reset and clone. Zero count without the selection flag
       uses defaults. ABI 1.26 index flags also persist across reset and clone.
       ABI 1.15. OOA_DTS_HD_OBJECTS_V1 accepts either zero flags or
       OOA_DTS_HD_EXPANDED_SOURCES, both with zero object_count. */
    uint32_t object_count;
    uint8_t object_ids[OOA_DTS_MAX_OBJECT_IDS];
    /* ABI 1.23. OOA_DTS_NATIVE_ACE_V1 only. Keep object_count zero.
       Options: OOA_DTS_UHD_BED_MASK_ORDER (1.67) for REM rows,
       OOA_DTS_ACE_CHANNEL_MASK (1.81) for the declared speakers,
       OOA_DTS_ACE_ENVELOPE_V1 (1.98) for the spectral profile. */
    ooa_dts_ace_options ace;
    /* ABI 1.24. Zero-based ExSS 0 presentation, 0..7, read only with
       OOA_DTS_SELECT_EXPRESS_PRESENTATION. The selected presentation
       must activate a single independent LBR asset. The selection
       persists across reset and clone. Older structs may have padding
       at this offset, so a zero flag always ignores this field. */
    uint32_t express_presentation;
    /* ABI 1.28. OOA_DTS_UHD_OBJECTS with OOA_DTS_SELECT_UHD_PRESENTATION.
       Zero-based ordinal among selectable presentations (0..31). Defaults
       to the first. Mutually exclusive with OOA_DTS_SELECT_OBJECTS.
       Without the flag this field is ignored, including old tail padding. */
    uint32_t uhd_presentation;
    /* ABI 1.36. With OOA_DTS_UHD_ADJUSTMENTS, supply 1..224
       ooa_dts_uhd_adjustment entries. dts_create copies the values.
       Reset and clone preserve them. Otherwise leave the array empty. */
    ooa_array uhd_adjustments;
    /* ABI 1.42. With OOA_DTS_SELECT_EXSS_PRESENTATION, select one
       independent ExSS 0 programme (0..7) with a native Core, Express
       or standalone XLL reader. ABI 1.43 also uses this field for a
       multi-asset mix. Keep object_count zero. The programme
       survives reset. A clone also retains the bound logical asset ID.
       ABI 1.48 selects from the highest directory in an ordered ExSS
       chain, with up to eight asset descriptors on a common clock. */
    uint32_t exss_presentation;
    /* ABI 1.44. Requested pre-mix dynamic range compression, 0..100.
       Without OOA_DTS_EXSS_MIX_DRC_PERCENT the default is 100 and
       this field is ignored, including padding in older clients. */
    uint32_t exss_mix_drc_percent;
    /* ABI 1.81. With OOA_DTS_ACE_CHANNEL_MASK, supply the nonzero
       udts Table B-5 mask, one bit per speaker. Constrains every sync
       AU, including preroll. The coded order still comes from the
       stream or ace.source_roles. Ignored without the flag. */
    uint32_t ace_channel_mask;
} ooa_dts_config;
/* Explicit programme selection, including the 1.24 Express selector.
   asset is the logical asset index, independent of descriptor order.
   For ExSS chains (ABI 1.48) the index and corresponding bits in
   exss_asset_mask, exss_drc and exss_xll are 8 * substream + local ID. */
typedef struct {
    uint32_t present, presentation, asset;
} ooa_dts_exss_selection;
/* ABI 1.44. Asset IDs that supplied compression codes for this AU.
   rev2_mask is a subset of asset_mask. custom_mask identifies the
   mixing stages supplying a common code for both inputs. */
typedef struct {
    uint32_t requested_percent, asset_mask, rev2_mask, custom_mask;
} ooa_dts_exss_drc;
/* ABI 1.45. Per-AU XLL delivery in an ExSS mix, by logical asset ID.
   asset_mask covers all active XLL assets. core_mask and muted_mask
   identify compatible Core playback and standalone waiting respectively.
   fade_in_mask marks the first standalone output after a stream switch. */
typedef struct {
    uint32_t asset_mask, core_mask, muted_mask, fade_in_mask;
} ooa_dts_exss_xll;
/* ABI 1.29. Reference monitoring environment (TS 103 491 §7.8.3).
   Values are metres (3..18), degrees (30..180) and Table 7-17 index
   (0 flat, 1 scope, 2 HDTV, 3 full). A zero radius marks an empty entry. */
typedef struct {
    uint8_t radius_m, horizontal_angle_deg, aspect_ratio;
} ooa_dts_uhd_studio;
/* ABI 1.36. Authored metadata for one object, including all its points.
   presentation_index is the wire index. object_type is the content
   descriptor (e.g. 6 for dialogue). Check loudness_present before
   reading the 6-bit code, BS.1770 integrated loudness or matching flags.
   For interactive objects the four limits include defaults when
   limits_present is zero. A max_attenuation_db of 200 allows mute.
   Angular limits are one-sided magnitudes in degrees. */
typedef struct {
    uint32_t struct_size, object_id, presentation_index, object_type, importance;
    uint32_t loudness_present, loudness_code, match_replaced, match_similar;
    uint32_t interactive, limits_present, max_boost_db, max_attenuation_db;
    uint32_t max_azimuth_delta, max_elevation_delta;
    double integrated_loudness;
} ooa_dts_uhd_object;
/* ABI 1.37. Fixed inline records in ooa_dts_uhd_static_metadata.
   Measurements describe the authored asset before playback adjustments. */
typedef struct {
    uint32_t loudness_code, asset_type, measurement_type;
    double integrated_loudness;
} ooa_dts_uhd_measurement;
/* For curve_present and curve_index == 15, curve_code carries 15 bits
   and curve_parameters follow TS 103 491 Table 7-15. With smoothing_present,
   the six entries follow Table 7-8 order (fast/slow attack, fast/slow
   release, then attack and release thresholds in the power domain). */
typedef struct {
    uint32_t curve_present, curve_index, curve_code, smoothing_present;
    uint32_t smoothing_codes[6];
    double curve_parameters[7], smoothing_parameters[6];
} ooa_dts_uhd_drc_profile;
/* One selectable presentation in wire order. measurement_count is the
   declared count. Read only available_measurements rows, starting with
   the first measurement during assembly. A complete set can be reused
   before all packets arrive. Profiles are ordered low, medium, high,
   and valid only when complete. Read offline only when offline_present is set.
   ACE full mixes use one inline packet (packet_bytes = 0). */
typedef struct {
    uint32_t struct_size, presentation_index, packet_count, packet_bytes, packets_received;
    uint32_t update, reused, complete, nominal;
    uint32_t measurement_count, available_measurements, offline_present, offline;
    ooa_dts_uhd_measurement measurements[16];
    ooa_dts_uhd_drc_profile profiles[3];
} ooa_dts_uhd_static_metadata;
/* ABI 1.39. DTS-UHD XLL peak bit rate smoothing, TS 103 491 §6.4.16.
   With sync_present, sync_offset_bytes locates the sync word within
   this audio payload and initial_delay_frames is its declared delay.
   buffer_bytes is the capacity (zero until known), payload_bytes the
   transmitted audio size, buffered_bytes the retained size after this AU.
   muted marks a scheduled silent frame during initial acquisition. */
typedef struct {
    uint32_t enabled, sync_present, sync_offset_bytes, initial_delay_frames;
    uint32_t buffer_bytes, payload_bytes, buffered_bytes, muted;
} ooa_dts_uhd_pbr;
/* ABI 1.122. DTS-UHD decoder clock for this physical AU, TS 103 491
   §6.4.6.4-9. Duration in seconds is duration_ticks / rate_hz. The PCM
   clock may run faster. Only explicit updates have time_code_present.
   The raw 36-bit timestamp is ((uint64_t) time_code_hi << 32) | time_code_lo.
   Retain the four-byte alignment of the original sync locator. */
typedef struct {
    uint32_t rate_hz, duration_ticks, sync_frame, time_code_present;
    uint32_t time_code_hi, time_code_lo;
} ooa_dts_uhd_clock;
/* profile identifies the channel decoder label or native UHD XLL. standard_heights confirms four
   reconstructed height signals on this frame. compatibility_fallback reports
   known profile fallback or initial residual recovery, not sample accuracy. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t profile, compatibility_fallback, standard_heights, access_unit_bytes;
    /* ABI 1.11. UHD object and group IDs including inherited definitions
       for decoded presentations. In multi-presentation object-list mode,
       skipped presentations contribute their currently packed IDs only.
       ID n is bit (n % 32) of word (n / 32). active_ids reports effective
       activity after selection and group masks. All HD object presentations
       mark the delivered point indices in both sets, including each
       component of an expanded source. Channel presentations leave
       both sets empty. */
    uint32_t available_ids[8], active_ids[8];
    /* ABI 1.14. OOA_DTS_FOLD_* for this AU, independent of standard_heights. */
    uint32_t hd_fold;
    /* ABI 1.15. HD source declarations before expansion, and one bit per
       delivered point index using position-derived inverse folding.
       Both fields are zero for channel and UHD presentations. */
    uint32_t hd_declarations, hd_position_mask;
    /* ABI 1.16. Per-AU flags for HD objects and, from ABI 1.25,
       standalone XLL. Read only when written_size covers this field. */
    uint32_t hd_au_flags;
    /* ABI 1.27. Explicit DTS-UHD scales only. Mode is the selected
       OOA_DTS_UHD_SCALE_* flag. Bit i marks code i present, in order
       2, 5, 7, 11 full-band channels. See ooa_frame_info.output_gains
       for resolved multipliers. All fields zero without a table. */
    uint32_t uhd_scale_mode, uhd_scale_mask, uhd_scale_codes[4];
    /* ABI 1.28. General mix only. Indices and mask bits here refer to
       wire order including nonselectable presentations. presentation_mask
       includes direct dependencies. In object-list mode index is UINT32_MAX
       and the mask identifies presentations containing requested IDs.
       waveform_count covers all XLL channels before selection. */
    uint32_t uhd_presentation_count, uhd_selectable_mask, uhd_presentation_mask;
    uint32_t uhd_presentation_index, uhd_waveform_count;
    /* ABI 1.29. Explicit studio metadata of participating presentations
       by wire index. Check written_size for the entire array. Source
       positions remain normalized to the authored sphere. */
    ooa_dts_uhd_studio uhd_studios[32];
    /* ABI 1.30. Active content of this AU when decoding the default
       presentation (TS 103 491 Table B-8): 4 HOA, 6 points, 7 mixed.
       Zero for other selections, no active elements or other profiles.
       uhd_waveform_count excludes derived bed and ACN planes. */
    uint32_t uhd_default_representation;
    /* ABI 1.31. Table B-5 mask of an active channel-only default mix.
       When representation is zero a nonzero mask identifies type 0.
       Check abi_minor >= 31 as well as written_size. This member can
       occupy the previous structure's tail padding. */
    uint32_t uhd_default_channel_mask;
    /* ABI 1.36. Frame-owned ooa_dts_uhd_object entries for decoded
       objects, excluding groups. Use active_ids to check activity.
       Check written_size for the complete array descriptor. */
    ooa_array uhd_objects;
    /* ABI 1.37. Frame-owned ooa_dts_uhd_static_metadata entries for
       participating XLL presentations or the ACE full mix. Metadata
       follows the delivered PCM, including ACE lookahead and drain.
       These descriptors leave PCM unchanged. */
    ooa_array uhd_static_metadata;
    /* ABI 1.39. Check written_size for this entire group. A muted AU
       keeps its sample interval and object metadata, with base_decoded
       and scene_bound both zero. All fields are zero outside UHD PBR. */
    ooa_dts_uhd_pbr uhd_pbr;
    /* ABI 1.41. Alignment samples following a native Core termination
       window, per channel at the output rate. Included in sample_count.
       Zero on normal frames and on all other carriers. */
    uint32_t core_padding_samples;
    uint32_t reserved_after_padding; /* Preserve the complete ABI 1.41 prefix on 64-bit hosts. */
    /* ABI 1.42. Check written_size for the complete group. */
    ooa_dts_exss_selection exss;
    /* ABI 1.43. OOA_DTS_EXSS_MIX only. Each set bit identifies a
       contributing asset. exss.asset is the lowest active ID. Check
       abi_minor and written_size: this may occupy old tail padding. */
    uint32_t exss_asset_mask;
    /* ABI 1.44. OOA_DTS_EXSS_MIX only. Check written_size for the whole group. */
    ooa_dts_exss_drc exss_drc;
    /* ABI 1.45. OOA_DTS_EXSS_MIX only. Check written_size for the whole group. */
    ooa_dts_exss_xll exss_xll;
    /* ABI 1.46. Physical ExSS AUs contributing to a native embedded Core
       output. ABI 1.47 includes aligned XLL, HRA and split mixes. Count
       1..8 excludes preroll. Zero for paths without grouped Core delivery.
       access_unit_bytes spans the group, including its ExSS headers. */
    uint32_t exss_core_aus;
    /* ABI 1.49. Maximum FIR lookahead in output samples, zero without
       conversion. Each filter spans 72 samples on the lower clock
       in the 44.1 kHz family, 40 in the 32 and 48 kHz families.
       Multiply by the conversion ratio for upsampling.
       Already compensated in the PCM timeline. Check abi_minor and
       written_size before reading. */
    uint32_t exss_mix_lookahead_samples;
    /* ABI 1.122. Check written_size for the entire group. Follows
       the delivered ACE or XLL frame, including muted PBR intervals.
       Zero for other formats. start_sample stays on the PCM clock. */
    ooa_dts_uhd_clock uhd_clock;
} ooa_dts_info;

/* ABI 1.23. One record per output AU, including the last drained AU.
   declared[] is in mask order. Bit n of coded_known_mask marks a valid
   coded_roles[n]. UNIQUE keeps coded order. EXTERNAL outputs in declared
   order. PARTIAL exposes coded planes only, with signal IDs 1..channel_count,
   no elements and scene_bound=0. Rendering requires complete binding.
   The allocation statistics describe this AU's full-range coded streams. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t prediction, binding, lookahead_samples, channel_count, coded_known_mask;
    uint32_t coded_roles[OOA_DTS_ACE_MAX_CHANNELS];
    ooa_speaker declared[OOA_DTS_ACE_MAX_CHANNELS];
    uint32_t sync_frame, allocation_models[6];
    uint32_t streams_with_spare_bytes, nonzero_spare_streams, max_spare_bits;
    uint32_t over_budget_streams, max_deficit_bits;
    /* ABI 1.98. Zero for the original profile or OOA_DTS_ACE_ENVELOPE_V1.
       Check abi_minor and written_size before reading. */
    uint32_t spectral_profile;
} ooa_dts_ace_info;

/* ABI 1.99. offset is the discardable prefix of this window. On NEED_INPUT
   retain the suffix and extend it to required_bytes total. On OK, frame_bytes
   is the physical AU length starting at offset, including PBR smoothing.
   full_channel selects the full channel-based (1) or general (0) mix. */
typedef struct {
    OOA_OUT_HEADER;
    uint32_t offset, required_bytes, frame_bytes, ftoc_bytes;
    uint32_t full_channel, sample_rate, sample_count;
    /* ABI 1.122. Check written_size for the entire group. Populated
       on OOA_OK, zero on OOA_NEED_INPUT and OOA_END. */
    ooa_dts_uhd_clock uhd_clock;
} ooa_dts_uhd_sync;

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
    /* ABI 1.5. The filter sets from index 0; an index past the last returns
       OOA_INVALID_ARGUMENT and a library without liboar OOA_UNSUPPORTED. */
    ooa_status(OOA_CALL* binaural_filters)(uint32_t index, ooa_binaural_filters_view*);
    /* Takes the named filter set of a scene or native OAMD renderer for
       OOA_BINAURAL from the next frame on: the sound of the frames that follow
       passes it, and the sound before rings out through the sets it entered.
       The tail that renderer_drain reports covers both. The set stays in
       effect across renderer_reset. An unknown name returns
       OOA_INVALID_ARGUMENT and changes nothing; other renderers return
       OOA_UNSUPPORTED. */
    ooa_status(OOA_CALL* renderer_set_binaural_filters)(ooa_renderer*, const char* name);
    /* Adds a head pose to a renderer for OOA_BINAURAL, of scene, OAMD or
       oar_create: sources keep their place in the scene while the head turns,
       except IAMF elements that are head-locked or rendered as stereo. Give
       poses in order of time, in advance of the frames they apply to; one for
       the last one's sample replaces it. Between two the head turns by the
       shortest way at constant speed, before the first it holds that one and
       after the last it stays. liboar takes the pose at the end of each block
       and turns there from the last block's in steps of 32 samples; it leaves
       turns below one degree for later (1.0001 degrees for scene filters).
       renderer_reset discards the
       poses; without any the head looks along y. A quaternion whose length is
       not 1 (within 0.001), a sample before the last one's or a nonzero
       reserved field returns OOA_INVALID_ARGUMENT, and a renderer for
       loudspeakers OOA_UNSUPPORTED. A failed or drained binaural renderer
       returns OOA_INVALID_STATE until reset. */
    ooa_status(OOA_CALL* renderer_add_head_pose)(ooa_renderer*, const ooa_head_pose*);
    /* ABI 1.6. A worker owns each plan. Create, prepare, replace and destroy
       on the worker. Serialize all uses of a given plan. Separate plans may
       execute while the worker prepares later frames on the same renderer. */
    ooa_status(OOA_CALL* render_plan_create)(ooa_render_plan**);
    void(OOA_CALL* render_plan_destroy)(ooa_render_plan*);
    /* OOA_OAMD_PROFILE loudspeakers only. Success advances the renderer by
       one frame and retains its PCM until the next prepare or destroy.
       required_frames and timing describe the plan; no samples are written.
       Failure empties the plan. Completed plans survive renderer reset and
       destruction. Hosts discard stale epochs before handing off to audio. */
    ooa_status(OOA_CALL* renderer_prepare)(ooa_renderer*, const ooa_frame*, ooa_render_plan*, ooa_render_result*);
    /* Execute only is callback-safe: no allocation, release, I/O or locks.
       Writes one complete frame, including preroll. A short buffer is
       retryable. On numeric overflow discard all output. Execution can be
       repeated and never advances the renderer. */
    ooa_status(OOA_CALL* render_plan_execute)(const ooa_render_plan*, const ooa_audio_buffer*, ooa_render_result*);
    /* ABI 1.7. Output block capacity must cover planes. OOA_OK delivers
       one block. Resubmit the unconsumed suffix. OOA_NEED_INPUT requests
       another chunk. Call finish until OOA_END, including after the last
       PCM block. Only binaural finish can deliver a filter tail. Stream
       failures persist until reset. clone resumes at the next unconsumed
       byte under a new epoch. For binaural output, enable
       OOA_TRUEHD_CLONEABLE at creation to retain the pending response. */
    ooa_status(OOA_CALL* truehd_create)(const ooa_truehd_config*, ooa_truehd_reader**);
    void(OOA_CALL* truehd_destroy)(ooa_truehd_reader*);
    ooa_status(OOA_CALL* truehd_push)(ooa_truehd_reader*, const uint8_t*, uint32_t byte_count,
                                    uint32_t* consumed_bytes, ooa_truehd_block*);
    ooa_status(OOA_CALL* truehd_finish)(ooa_truehd_reader*, ooa_truehd_block*);
    ooa_status(OOA_CALL* truehd_reset)(ooa_truehd_reader*, uint64_t new_epoch);
    ooa_status(OOA_CALL* truehd_clone)(const ooa_truehd_reader*, uint64_t new_epoch, ooa_truehd_reader**);
    ooa_status(OOA_CALL* truehd_diagnostic)(const ooa_truehd_reader*, ooa_diagnostic*);
    /* ABI 1.8. Worker-serial. OOA_BYTE_STREAM accepts arbitrary nonempty
       chunks. consumed_bytes includes retained lookahead. Resubmit the suffix
       after OOA_OK. OOA_NEED_INPUT accepts all bytes. In OOA_ACCESS_UNIT mode
       supply one exact packet. Only OOA_OK on push/finish returns a frame.
       ABI 1.46: a split embedded Core returns OOA_NEED_INPUT until its
       last AU, then delivers the full Core at the first AU's origin.
       ABI 1.47: XLL Core, HRA and multi-asset mixes release at a common
       Core boundary. Preroll may end within the group. Only regular AUs
       contribute to the frame origin, length, asset masks and byte count.
       ABI 1.48 extends aligned delivery to native HD objects and fixed
       heights. Object motion updates retain physical AU start samples.
       The static flag refers to the first regular AU, residual use and
       position masks cover all regular intervals. A changing fold method
       reports OOA_DTS_FOLD_MIXED.
       With OOA_DTS_EXSS_MIX_RESAMPLE, a mixed-rate programme holds
       one complete group for lookahead (a single AU without splits).
       The next complete group releases it. Finish emits the last group.
       Source byte positions, AU counts and samples describe the released
       group. Equal-rate programmes retain immediate delivery.
       Call finish until OOA_END. Reset after a stream error or discontinuity.
       Delivered frames survive reset and destruction. dts_frame_info returns
       OOA_NOT_FOUND on frames produced by other sources. */
    ooa_status(OOA_CALL* dts_create)(const ooa_dts_config*, ooa_dts_reader**);
    void(OOA_CALL* dts_destroy)(ooa_dts_reader*);
    ooa_status(OOA_CALL* dts_push)(ooa_dts_reader*, const uint8_t*, uint32_t byte_count,
                                 uint32_t* consumed_bytes, ooa_frame**);
    ooa_status(OOA_CALL* dts_finish)(ooa_dts_reader*, ooa_frame**);
    ooa_status(OOA_CALL* dts_reset)(ooa_dts_reader*, uint64_t epoch, int64_t start_sample,
                                  uint64_t source_byte_offset);
    ooa_status(OOA_CALL* dts_diagnostic)(const ooa_dts_reader*, ooa_diagnostic*);
    ooa_status(OOA_CALL* dts_frame_info)(const ooa_frame*, ooa_dts_info*);
    /* ABI 1.10. Serial worker snapshots. Preserve clocks and history,
       changing just the epoch. The copy has independent ownership, including
       any partial input or pending audio. Release with the usual destroy
       function. The source must be live. Errors clear the destination.
       dts_clone accepts OOA_DTS_UHD_OBJECTS and, since ABI 1.18, supported
       native Core presentations. ABI 1.23 adds native ACE including its
       pending output AU. It preserves decoder history, preroll
       phase and partial input. These readers return OOA_INVALID_STATE once
       draining or after a stream error. For AUTO and COMPATIBILITY_BED,
       query OOA_CAP_DTS_DECODE with OOA_SCENE_CLONEABLE alone. For HD
       objects add the corresponding scene flag to the query.
       renderer_clone accepts scene speakers and stationary scene binaural
       with OOA_SCENE_CLONEABLE. A scene binaural renderer with poses
       since reset requires OOA_RENDER_CLONE_HEAD_POSES (ABI 1.97). */
    ooa_status(OOA_CALL* dts_clone)(const ooa_dts_reader*, uint64_t new_epoch, ooa_dts_reader**);
    ooa_status(OOA_CALL* renderer_clone)(const ooa_renderer*, uint64_t new_epoch, ooa_renderer**);
    /* ABI 1.12. With the selected Core/HD capability, submit preceding AUs in
       order after create/reset and before any push/finish. One complete
       AU per call in either input mode. Updates decoder history only.
       No PCM is delivered and the first regular AU keeps the configured
       byte and sample origins. Reset after any stream error.
       ABI 1.39 also accepts OOA_DTS_UHD_OBJECTS from a sync AU, including
       PBR acquisition. Renderer history requires a separate checkpoint. */
    ooa_status(OOA_CALL* dts_preroll)(ooa_dts_reader*, const uint8_t*, uint32_t byte_count);
    /* ABI 1.23. OOA_NOT_FOUND for other frames. ACE accepts dts_preroll
       in both input modes. The first regular AU needs a successor or
       dts_finish. Lookahead never shifts timestamps or adds PCM samples. */
    ooa_status(OOA_CALL* dts_ace_frame_info)(const ooa_frame*, ooa_dts_ace_info*);
    /* ABI 1.50. Worker-serial. Push a complete document, then supply that
       interval's interleaved float PCM before the next push. PARTIAL holds
       a static chunk with no PCM. WAITING consumes PCM with no elements
       and scene_bound=0, preserving the presentation clock.
       After a failed document, resume at a full frame or a complete set of
       chunks. A premature push leaves unread PCM intact. */
    ooa_status(OOA_CALL* adm_serial_create)(const ooa_adm_serial_config*, ooa_adm_serial_reader**, ooa_adm_diagnostic*);
    void(OOA_CALL* adm_serial_destroy)(ooa_adm_serial_reader*);
    ooa_status(OOA_CALL* adm_serial_push)(ooa_adm_serial_reader*, const uint8_t* xml, uint64_t bytes,
                                         ooa_adm_serial_view*, ooa_adm_diagnostic*);
    /* Synchronous mode. Supply max_frames * channels floats. Advance by
       the returned frame's sample_count. OOA_END marks a drained interval. */
    ooa_status(OOA_CALL* adm_serial_read)(ooa_adm_serial_reader*, const float* pcm, uint32_t max_frames,
                                         ooa_frame**, ooa_adm_diagnostic*);
    /* Samples still required for the current input interval in either mode. */
    ooa_status(OOA_CALL* adm_serial_remaining)(const ooa_adm_serial_reader*, uint32_t*);
    ooa_status(OOA_CALL* adm_serial_reset)(ooa_adm_serial_reader*);
    /* Current input snapshot. Release with adm_metadata_release.
       OOA_NOT_FOUND while absent. */
    ooa_status(OOA_CALL* adm_serial_metadata)(const ooa_adm_serial_reader*, ooa_adm_metadata**);
    /* Zero-based in authored order. Out-of-range indices return OOA_NOT_FOUND. */
    ooa_status(OOA_CALL* adm_serial_change)(const ooa_adm_serial_reader*, uint64_t index, const char** id, uint32_t* status);
    ooa_status(OOA_CALL* adm_serial_chunk_element)(const ooa_adm_serial_reader*, uint64_t index, const char** name);
    /* ABI 1.52. Enumerate declarations in the first SXML frame, in document
       order. No programme selection or PCM decoding. Synchronous on the
       caller's worker. A non-OK callback result is returned immediately. */
    ooa_status(OOA_CALL* adm_file_transports)(const ooa_adm_input*, const ooa_adm_limits*,
                                            ooa_adm_transport_callback, void* context, ooa_adm_diagnostic*);
    /* ABI 1.53. Open at least two synchronised file transports. The first
       supplies SXML. Use required_flags=0 or OOA_ADM_SELECT_SXML and
       leave transport_id NULL. */
    ooa_status(OOA_CALL* adm_reader_open_multi)(const ooa_adm_file_transport*, uint32_t count, const ooa_adm_config*,
                                              ooa_adm_reader**, ooa_adm_diagnostic*);
    /* Supply one block per configured transport in any order, all at the
       next unread sample and epoch. Advance by the returned sample_count.
       A drained interval returns OOA_END and accepts NULL with count=0. */
    ooa_status(OOA_CALL* adm_serial_read_multi)(ooa_adm_serial_reader*, const ooa_adm_transport_pcm*, uint32_t count,
                                              uint32_t max_frames, ooa_frame**, ooa_adm_diagnostic*);
    /* ABI 1.54. One term of a Direct Matrix output in authored order.
       Indices start at zero. The metadata snapshot owns all strings. */
    ooa_status(OOA_CALL* adm_matrix_term)(const ooa_adm_metadata*, uint64_t binding_index, uint64_t term_index,
                                         ooa_adm_matrix_term_view*);
    /* ABI 1.55. Block indices and first_term are zero-based. The interval
       is [begin,end) in absolute samples, subtracting the fractions. */
    ooa_status(OOA_CALL* adm_matrix_block)(const ooa_adm_metadata*, uint64_t binding_index, uint64_t block_index,
                                          ooa_adm_matrix_block_view*);
    /* ABI 1.57. Bus indices are local to a binding, and term and block
       indices are local to a bus. The snapshot owns all returned strings. */
    ooa_status(OOA_CALL* adm_matrix_bus)(const ooa_adm_metadata*, uint64_t binding_index, uint64_t bus_index,
                                        ooa_adm_matrix_bus_view*);
    ooa_status(OOA_CALL* adm_matrix_bus_term)(const ooa_adm_metadata*, uint64_t binding_index, uint64_t bus_index,
                                             uint64_t term_index, ooa_adm_matrix_term_view*);
    ooa_status(OOA_CALL* adm_matrix_bus_block)(const ooa_adm_metadata*, uint64_t binding_index, uint64_t bus_index,
                                              uint64_t block_index, ooa_adm_matrix_block_view*);
    /* ABI 1.60. OOA_ADM_SERIAL_FIR mode only. Supply PCM as for read or
       read_multi. Advance all inputs by *consumed on OOA_OK. OOA_END means
       the current interval was already supplied. On OOA_NEED_OUTPUT, pull
       before retrying the same input. A new clock seals the preceding segment. */
    ooa_status(OOA_CALL* adm_serial_write)(ooa_adm_serial_reader*, const float* pcm, uint32_t max_frames,
                                          uint32_t* consumed, ooa_adm_diagnostic*);
    ooa_status(OOA_CALL* adm_serial_write_multi)(ooa_adm_serial_reader*, const ooa_adm_transport_pcm*, uint32_t count,
                                                uint32_t max_frames, uint32_t* consumed, ooa_adm_diagnostic*);
    /* On OOA_OK, release *out with frame_release. Optional *metadata belongs
       to this output interval and uses adm_metadata_release. WAITING frames
       have NULL metadata and scene_bound=0. OOA_NEED_INPUT requests more PCM,
       a new document or finish. OOA_END means all finished output was delivered. */
    ooa_status(OOA_CALL* adm_serial_pull)(ooa_adm_serial_reader*, uint32_t max_frames, ooa_frame** out,
                                         ooa_adm_metadata** metadata, ooa_adm_diagnostic*);
    /* After supplying all PCM, finish once or repeatedly and pull until
       OOA_END. Call adm_serial_reset before starting a new stream. */
    ooa_status(OOA_CALL* adm_serial_finish)(ooa_adm_serial_reader*, ooa_adm_diagnostic*);
    /* ABI 1.61. Push consumes at most one AU, or part of a sync frame.
       Advance by *consumed on OOA_OK (one block) or OOA_NEED_INPUT (partial
       input or resampler priming). Supply an output prefix through pcm.
       Finish returns one block per call until OOA_END. Reset after a
       stream error or before supplying a new stream after finish. */
    ooa_status(OOA_CALL* ac4_create)(const ooa_ac4_config*, ooa_ac4_reader**);
    void(OOA_CALL* ac4_destroy)(ooa_ac4_reader*);
    ooa_status(OOA_CALL* ac4_push)(ooa_ac4_reader*, const uint8_t*, uint32_t count,
                                   uint32_t* consumed, ooa_ac4_block*);
    ooa_status(OOA_CALL* ac4_finish)(ooa_ac4_reader*, ooa_ac4_block*);
    ooa_status(OOA_CALL* ac4_reset)(ooa_ac4_reader*, uint64_t epoch);
    ooa_status(OOA_CALL* ac4_diagnostic)(const ooa_ac4_reader*, ooa_diagnostic*);
    /* ABI 1.63. Worker-serial. Push consumes up to one MHAS packet or
       one bare AU. Advance by *consumed on OOA_OK or OOA_NEED_INPUT.
       Supply an output prefix through pcm. OOA_OK includes fully trimmed
       AUs (zero frames). With an active matrix or frequency-dependent input
       EQ the first AU returns OOA_NEED_INPUT. Each later AU returns its
       predecessor's PCM, timing and source information. Finish checks for
       incomplete input, then returns OOA_OK for any pending final AU and
       OOA_END when empty. Reset discards pending audio and starts a new
       epoch, retaining the input mode and any out-of-band config. */
    ooa_status(OOA_CALL* mpegh_create)(const ooa_mpegh_config*, ooa_mpegh_reader**);
    void(OOA_CALL* mpegh_destroy)(ooa_mpegh_reader*);
    ooa_status(OOA_CALL* mpegh_push)(ooa_mpegh_reader*, const uint8_t*, uint32_t count,
                                     uint32_t* consumed, ooa_mpegh_block*);
    ooa_status(OOA_CALL* mpegh_finish)(ooa_mpegh_reader*, ooa_mpegh_block*);
    ooa_status(OOA_CALL* mpegh_reset)(ooa_mpegh_reader*, uint64_t epoch);
    ooa_status(OOA_CALL* mpegh_diagnostic)(const ooa_mpegh_reader*, ooa_diagnostic*);
    /* ABI 1.77. Return NEED_INPUT until the MAE scene is available.
       Interaction arrays are borrowed until the next reader operation.
       Absent scene, preset or switch IDs use OOA_MPEGH_NONE. Presets
       follow declaration order and may require unsupported tools. */
    ooa_status(OOA_CALL* mpegh_interaction)(ooa_mpegh_reader*, ooa_mpegh_interaction*);
    /* Replace the complete selection for the next AU. OOA_MPEGH_NONE
       starts from group defaults. Errors preserve the current selection.
       Raw reset retains the selection. MHAS reset discards the scene. */
    ooa_status(OOA_CALL* mpegh_select)(ooa_mpegh_reader*, const ooa_mpegh_selection*);
    /* ABI 1.80. OOA allocentric point target on a worker thread.
       Requires AC4_OAMD_ZONES. Pass a named loudspeaker layout and
       its exact channel count. Writes linear amplitude gains including
       activity and object gain, before ramps. For full-band signals only. */
    ooa_status(OOA_CALL* ac4_point_gains)(uint32_t layout, const ooa_ac4_object_update* point,
                                          const ooa_ac4_zone* zone, double* gains, uint32_t channels);
    /* ABI 1.82. Worker-thread point target with horizontal divergence
       in [0,1]. Requires AC4_OAMD_DIVERGENCE. Same output contract as
       ac4_point_gains. Snap takes precedence over divergence. */
    ooa_status(OOA_CALL* ac4_divergence_gains)(uint32_t layout, const ooa_ac4_object_update* point,
                                               const ooa_ac4_zone* zone, double divergence,
                                               double* gains, uint32_t channels);
    /* ABI 1.86. Worker thread only. Query OOA_CAP_AC4_PLAYBACK.
       Supply one or more ooa_ac4_config entries with unique explicit IDs,
       identical input_mode and epoch. All requested streams must decode.
       The first ID starts selected. Select changes the next undelivered
       interval, including during drain. Unknown IDs return OOA_NOT_FOUND.
       Reset preserves selection. Supply output through blocks. Push consumes
       at most one transmission AU. Finish repeatedly until OOA_END. */
    ooa_status(OOA_CALL* ac4_playback_create)(ooa_array configs, ooa_ac4_playback**);
    void(OOA_CALL* ac4_playback_destroy)(ooa_ac4_playback*);
    ooa_status(OOA_CALL* ac4_playback_push)(ooa_ac4_playback*, const uint8_t*, uint32_t count,
                                            uint32_t* consumed, ooa_ac4_interval*);
    ooa_status(OOA_CALL* ac4_playback_finish)(ooa_ac4_playback*, ooa_ac4_interval*);
    ooa_status(OOA_CALL* ac4_playback_reset)(ooa_ac4_playback*, uint64_t epoch);
    ooa_status(OOA_CALL* ac4_playback_diagnostic)(const ooa_ac4_playback*, ooa_diagnostic*);
    ooa_status(OOA_CALL* ac4_playback_select)(ooa_ac4_playback*, uint32_t presentation_id);
    /* ABI 1.90. OOA allocentric extent on each divergence branch.
       Width components are in [0,1]. Snap takes priority over both.
       Zero width gives ac4_divergence_gains. Worker thread only. */
    ooa_status(OOA_CALL* ac4_width_gains)(uint32_t layout, const ooa_ac4_object_update* point,
                                         const ooa_ac4_zone* zone, double divergence,
                                         const ooa_ac4_width* width, double* gains, uint32_t channels);
    /* ABI 1.91. Apply TS 103 448 screen scaling before speaker gains.
       A screen anchor disables snap. NULL screen selects full room size.
       Worker thread only. */
    ooa_status(OOA_CALL* ac4_anchor_gains)(uint32_t layout, const ooa_ac4_object_update* point,
                                          const ooa_ac4_zone* zone, double divergence,
                                          const ooa_ac4_width* width, const ooa_ac4_anchor* anchor,
                                          const ooa_ac4_screen* screen, double* gains, uint32_t channels);
    /* ABI 1.99. Worker thread, stateless. Query OOA_CAP_DTS_UHD_SYNC with
       zero flags. Search raw bytes for the first supported sync AU after
       loss of framing. at_end=1 skips incomplete candidates and returns END
       if none remain. Supply out through required_bytes or later. A sync AU
       establishes framing only. Reset the reader with a new source clock
       and apply the codec's preroll before using PCM. */
    ooa_status(OOA_CALL* dts_uhd_find_sync)(const uint8_t* data, uint32_t byte_count,
                                           uint32_t at_end, ooa_dts_uhd_sync* out);
    /* ABI 1.100. Same capability and output as dts_uhd_find_sync. Include the
       previous physical AU in the window. expected_offset is the suspected
       boundary in [0, byte_count]. Prefer an exact sync, then one crossing
       the boundary, then a later sync. Zero selects ordinary search.
       On NEED_INPUT discard out->offset bytes, reduce expected_offset by
       that count (floor at zero), and extend the suffix to required_bytes.
       LIMIT_EXCEEDED means the retained window would exceed UINT32_MAX. */
    ooa_status(OOA_CALL* dts_uhd_recover_sync)(const uint8_t* data, uint32_t byte_count,
                                              uint32_t expected_offset, uint32_t at_end,
                                              ooa_dts_uhd_sync* out);
    /* ABI 1.104. Host-fed TrueHD. The config is optional. initialize takes
       a complete init segment (track 0 selects the sole mlpa track) and
       invalidates old tickets. Schedule unique pending keys in playback
       order; finish seals scheduling, then drain next_unit through OOA_END.
       A pull without work returns OOA_NEED_INPUT. Supply full output
       records: a short record never consumes a ticket or an AU.
       deliver copies bytes, one whole segment or ordered chunks per ticket.
       fail consumes an attempt, cancel does not. Query info after calls for
       retries, ignored duplicates/stale tickets (OOA_OK) and errors.
       drop_from removes an unplayed suffix and reopens scheduling.
       At stretch_start reset the decoder before pushing the borrowed AU. */
    ooa_status(OOA_CALL* truehd_feed_create)(const ooa_truehd_feed_config*, ooa_truehd_feed**);
    void(OOA_CALL* truehd_feed_destroy)(ooa_truehd_feed*);
    ooa_status(OOA_CALL* truehd_feed_initialize)(ooa_truehd_feed*, const uint8_t*, uint32_t byte_count,
                                                  uint32_t track_id, ooa_truehd_feed_format*);
    ooa_status(OOA_CALL* truehd_feed_schedule)(ooa_truehd_feed*, uint64_t segment, uint32_t discontinuity);
    ooa_status(OOA_CALL* truehd_feed_finish)(ooa_truehd_feed*);
    ooa_status(OOA_CALL* truehd_feed_next_request)(ooa_truehd_feed*, ooa_truehd_feed_request*);
    ooa_status(OOA_CALL* truehd_feed_deliver)(ooa_truehd_feed*, uint64_t ticket, const uint8_t*,
                                               uint32_t byte_count, uint32_t mode);
    ooa_status(OOA_CALL* truehd_feed_fail)(ooa_truehd_feed*, uint64_t ticket);
    ooa_status(OOA_CALL* truehd_feed_cancel)(ooa_truehd_feed*, uint64_t ticket);
    ooa_status(OOA_CALL* truehd_feed_drop_from)(ooa_truehd_feed*, uint64_t segment);
    ooa_status(OOA_CALL* truehd_feed_next_unit)(ooa_truehd_feed*, ooa_truehd_feed_unit*);
    ooa_status(OOA_CALL* truehd_feed_info)(const ooa_truehd_feed*, ooa_truehd_feed_info*);
    /* ABI 1.106. Worker-serial. Adds a head pose to a TrueHD reader for
       OOA_BINAURAL, with the semantics of renderer_add_head_pose. sample is
       on the bed clock at the headphone input (48 kHz, or 96 kHz with
       a 96 kHz external bank since ABI 1.134). Schedule each pose
       at its audible position without adding filter or resampler latency.
       Subtract delay_samples from output_sample to locate delivered audio.
       truehd_reset discards the poses and
       truehd_clone copies them. A reader with poses since creation or reset
       clones only with OOA_TRUEHD_CLONE_HEAD_POSES, else OOA_UNSUPPORTED.
       A bad quaternion, an earlier sample than the last one's or a nonzero
       reserved field returns OOA_INVALID_ARGUMENT and keeps the trajectory;
       other layouts return OOA_UNSUPPORTED. After finish OOA_INVALID_STATE,
       after a stream error that error until reset. */
    ooa_status(OOA_CALL* truehd_add_head_pose)(ooa_truehd_reader*, const ooa_head_pose*);
    /* ABI 1.109. Worker-thread routing for a bed or ISF signal. Supply
       the block's complete slot array. Returns channels signed amplitude
       gains in layout order, before timed activity and gain. Requires
       native OAMD rendering and, for ISF, a matching standard matrix.
       Use ac4_point_gains and its extensions for dynamic slots.
       On single-LFE layouts both LFE and LFE2 rows address that output
       at unity. The host chooses how to combine them or route each
       low-frequency signal separately using its bed_role. */
    ooa_status(OOA_CALL* ac4_slot_gains)(uint32_t layout, const ooa_slot* slots,
                                        uint32_t signal_count, uint32_t signal_index,
                                        double* gains, uint32_t channels);
    /* ABI 1.117. Replace the S-ADM control set for subsequent metadata
       snapshots. Count zero clears it. Already accepted frames, including
       FIR-delayed output, keep their own settings. On failure the previous
       set remains active. The array and IDs are borrowed for this call. */
    ooa_status(OOA_CALL* adm_serial_set_object_controls)(ooa_adm_serial_reader*, const ooa_adm_object_control*,
                                                        uint32_t count, ooa_adm_diagnostic*);
    /* ABI 1.119. Worker-only speaker-to-speaker change. Borrow the last
       successfully rendered IAMF frame from the same reader generation.
       Its output is discarded during priming. On success re-query oar_info
       and oar_channel (old channel names expire) before the next block.
       The frame clock is unchanged. Failure keeps the old target. */
    ooa_status(OOA_CALL* oar_set_speaker_target)(ooa_renderer*, uint32_t target, const ooa_frame* previous);
    /* ABI 1.135. Worker only, potentially as expensive as one render.
       A fresh renderer tries one immutable frame without advancing any live
       instance. Read info on OOA_OK. YES covers this frame from cold start,
       not future input or real-time safety. NO includes invalid combinations.
       Unresolved binding or state yields UNKNOWN. Allocation, backend and ABI
       failures are returned directly. Output counts are valid on YES. */
    ooa_status(OOA_CALL* query_frame_render)(const ooa_frame*, const ooa_frame_render_query*, ooa_frame_render_info*);
} ooa_api_v1;
OOA_PUBLIC ooa_status OOA_CALL ooa_get_api(uint32_t required_major, uint32_t minimum_minor, uint32_t table_size,
                                           void* out_table);
#undef OOA_OUT_HEADER
#ifdef __cplusplus
}
#endif
#endif
