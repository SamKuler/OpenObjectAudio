// SPDX-License-Identifier: Apache-2.0
#ifndef OOA_IO_H
#define OOA_IO_H
#include <ooa/ooa.h>

#if defined(_WIN32)
#if defined(OOA_IO_BUILD_SHARED)
#define OOA_IO_PUBLIC __declspec(dllexport)
#else
#define OOA_IO_PUBLIC __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define OOA_IO_PUBLIC __attribute__((visibility("default")))
#else
#define OOA_IO_PUBLIC
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OOA_IO_ABI_MAJOR 1u
#define OOA_IO_ABI_MINOR 8u
#define OOA_IO_AUTO_STREAM UINT32_MAX
#define OOA_IO_ALL_FRAMES UINT64_MAX
#define OOA_IO_CANCELLED (-1000)

typedef struct ooa_pcm_cursor ooa_pcm_cursor;
typedef ooa_status (OOA_CALL *ooa_io_core)(uint32_t, uint32_t, uint32_t, void*);
typedef uint32_t (OOA_CALL *ooa_io_cancel)(void* user);

/* Zero structures, set struct_size. All paths and strings are UTF-8. Keep
   both modules loaded through close(). Keep the source file unchanged.
   No call may re-enter the same cursor. */
typedef struct {
    uint32_t struct_size, written_size, required_size;
    uint32_t offset_known;
    uint64_t source_byte_offset;
    char operation[64], message[384];
    uint32_t core_known, core_stage; /* OOA_STAGE_* when supplied by the core */
    int32_t detail;
    uint32_t bit_known;
    uint64_t source_bit_offset;
} ooa_io_error;

typedef struct {
    uint32_t struct_size, index, sample_rate, channels, is_default;
    const char *codec, *language, *title;
} ooa_io_stream;

typedef struct {
    uint32_t struct_size, stream, programme, sample_rate, dependents;
} ooa_io_programme;

/* The probe callbacks borrow each record only until they return. Audio
   stream indices count every container stream. Zero rates and channel
   counts are unknown. Return OOA_OK to continue or an error to abort. */
typedef ooa_status (OOA_CALL *ooa_io_stream_fn)(void*, const ooa_io_stream*);
typedef ooa_status (OOA_CALL *ooa_io_programme_fn)(void*, const ooa_io_programme*);
typedef struct {
    uint32_t struct_size, stream, programme_known, programme;
    void* user;
    ooa_io_stream_fn on_stream;
    ooa_io_programme_fn on_programme;
} ooa_io_probe_config;

enum { OOA_IO_TRUEHD_CONTINUOUS, OOA_IO_TRUEHD_SEGMENT, OOA_IO_TRUEHD_ALL_SEGMENTS };

typedef struct {
    uint32_t struct_size, stream, programme, layout; /* TrueHD: 0 (auto) or OOA_TRUEHD_FOURTH */
    /* ABI 1.1. Optional caller-selected local TrueHD index, borrowed for
       the duration of open or render_file. NULL keeps it in memory. */
    const char* index_path;
    /* ABI 1.3. OOA_LAYOUT_CUSTOM selects OOA_NATIVE_RENDER_OOA_POLAR_V1
       for JOC and TrueHD. Supply 1..64 ooa_speaker entries in PCM order.
       open copies the array. Leave it empty for named layouts and ears. */
    ooa_array speakers;
    /* Request file ABI 1.4 before using either of the following fields.
       Earlier file libraries can ignore this suffix. For TrueHD speakers,
       zero keeps the 48 kHz limit.
       OOA_TRUEHD_RENDER_96K enables 48/96 kHz with core ABI 1.111.
       Optionally add one of OOA_TRUEHD_EVOLUTION_PCM or
       OOA_TRUEHD_EVOLUTION_48K for a known outer metadata clock.
       File ABI 1.5 and core ABI 1.114: OOA_BINAURAL takes
       OOA_TRUEHD_BINAURAL_96K instead of OOA_TRUEHD_RENDER_96K,
       with the same optional Evolution clock. It accepts 48/96 kHz
       sources and returns 48 kHz stereo. Zero requires 48 kHz input. */
    uint32_t truehd_render_flags;
    /* Same 0/1 convention as ooa_truehd_config.assume_au_offset.
       Leave both TrueHD fields zero for other codecs. */
    uint32_t truehd_assume_au_offset;
    /* Request file ABI 1.6 for independent TrueHD programmes in Matroska.
       OOA_IO_TRUEHD_CONTINUOUS (zero): require the original continuous track.
       OOA_IO_TRUEHD_SEGMENT: select truehd_segment, numbered from zero.
       OOA_IO_TRUEHD_ALL_SEGMENTS: join audible PCM without timestamp gaps.
       Leave truehd_segment zero except for OOA_IO_TRUEHD_SEGMENT. Each
       programme has its own decoder, decimation phase and filter history.
       The programme field above continues to select the presentation. */
    uint32_t truehd_segment_mode, truehd_segment;
    /* File ABI 1.7 and core ABI 1.134. Set OOA_TRUEHD_EXTERNAL_FILTERS
       in truehd_render_flags for OOA_BINAURAL. Supply the two ACN/SN3D
       arrays described by ooa_truehd_config. open copies them. The filter
       rate selects the source and output rate (48000 or 96000 Hz).
       With 48000, add OOA_TRUEHD_BINAURAL_96K to also accept 96 kHz
       sources. Leave all four fields zero for other modes. */
    const float *binaural_left_acn, *binaural_right_acn;
    uint32_t binaural_values_per_ear, binaural_sample_rate;
    /* Request file ABI 1.8 before selecting an OOA_NATIVE_RENDER_* algorithm.
       JOC and TrueHD use this choice for the full file, including binaural
       rendering, seeks and range exports. Set native_profile_known to 1 to
       select native_profile. Zero keeps the core default on named layouts
       and ears. Custom layouts always use OOA_NATIVE_RENDER_OOA_POLAR_V1. */
    uint32_t native_profile_known, native_profile;
} ooa_io_config;

typedef struct {
    uint32_t struct_size, written_size, required_size;
    uint32_t stream, programme, layout, sample_rate, channels, frame_count_known;
    uint64_t frame_count;
    /* ABI 1.3 extends the original 16 entries to 64. Provide room for
       at least max(16, channels) complete speakers. written_size respects
       struct_size. required_size is the full current structure size.
       OOA_BINAURAL: left and right ear, roles OOA_FRONT_LEFT/RIGHT. */
    ooa_speaker speakers[64];
} ooa_io_info;

typedef struct {
    uint32_t struct_size, written_size, required_size;
    uint32_t frames;
    uint64_t start_sample;
} ooa_io_block;

/* TrueHD file index and decoder costs. Counts measure elementary bytes,
   not container headers or physical device I/O. Preroll counts skipped
   PCM at the output rate, including filter delay compensation. */
typedef struct {
    uint32_t struct_size, written_size, required_size, index_reused;
    uint64_t scan_bytes, read_bytes, preroll_frames, checkpoints;
} ooa_io_stats;

/* ABI 1.2. Synchronous file rendering on a host worker. The callback
   borrows all pointers until return. samples contains frames * channels
   interleaved floats. roles lists OOA_FRONT_LEFT etc. in output order.
   start_sample counts output frames from zero, after trimming and edits.
   Return OOA_OK to continue, OOA_IO_CANCELLED to stop, or a negative
   status to propagate a sink failure. Earlier blocks remain delivered. */
typedef struct {
    uint32_t struct_size, sample_rate, channels, frames;
    uint64_t start_sample;
    const uint32_t* roles;
    const float* samples;
} ooa_io_pcm;
typedef ooa_status (OOA_CALL *ooa_io_pcm_fn)(void* user, const ooa_io_pcm* block);

enum { OOA_IO_MIX_COMBINED, OOA_IO_MIX_MAIN, OOA_IO_MIX_ASSOCIATED };
enum { OOA_IO_SELECT_AUTO, OOA_IO_SELECT_INDEX, OOA_IO_SELECT_ID };
typedef struct {
    uint64_t au;
    uint32_t mode;
    uint32_t reserved;
} ooa_io_mix_switch;

typedef struct {
    uint32_t struct_size, stream; /* OOA_IO_AUTO_STREAM for raw, MP4 track index otherwise */
    uint32_t selector, presentation; /* OOA_IO_SELECT_* */
    uint32_t mode, movie_time; /* OOA_IO_MIX_*, movie edits require MP4 and no preroll */
    double associated_gain_db; /* -infinity .. 0 */
    uint64_t preroll; /* access units */
    const ooa_io_mix_switch* switches; /* strictly increasing AU positions */
    uint32_t switch_count;
} ooa_io_ac4_mix_config;

typedef struct {
    /* OOA_IO_AUTO_STREAM for raw or .dtshd. A container stream index
       selects the coded sequence, before movie edits and packet trims. */
    uint32_t struct_size, stream;
    uint32_t presentation, external_presentation;
    uint32_t drc_percent; /* 0..100 */
    uint64_t preroll; /* main access units */
    const char* external_path; /* optional raw DTS or .dtshd */
} ooa_io_dts_mix_config;

#define OOA_IO_BRANCH_START UINT32_MAX
#define OOA_IO_BRANCH_END (UINT32_MAX - 1u)
typedef struct {
    uint32_t from_entry, to_entry; /* BRANCHPT indices or START/END, half-open */
} ooa_io_branch;

typedef struct {
    uint32_t struct_size, presentation; /* zero-based ExSS programme */
    uint32_t profile, layout; /* DTS native presentation, output OOA_* layout */
    uint32_t adapt_bed, start_at_xll;
    const ooa_io_branch* branches;
    uint32_t branch_count;
} ooa_io_dts_branch_config;

typedef struct {
    uint32_t abi_major, abi_minor, written_size;
    /* Local files. probe enumerates audio streams, then optionally the first
       complete E-AC-3 AU. TrueHD has no E-AC-3 programme records.
       Passing a null error sink is valid. */
    ooa_status (OOA_CALL *probe)(ooa_io_core, const char* path, const ooa_io_probe_config*, ooa_io_error*);
    ooa_status (OOA_CALL *open)(ooa_io_core, const char* path, const ooa_io_config*, ooa_pcm_cursor**,
                                ooa_io_info*, ooa_io_error*);
    /* Worker-serial. At most frame_capacity frames in the caller's buffer.
       OOA_OK returns a nonempty block. OOA_END means clean, drained EOF.
       Decode failures persist until a successful seek or close. */
    ooa_status (OOA_CALL *read)(ooa_pcm_cursor*, const ooa_audio_buffer*, ooa_io_block*, ooa_io_error*);
    /* Zero-based audible PCM frames. On success the next read starts here.
       A failed seek leaves the previous playback state intact. */
    ooa_status (OOA_CALL *seek)(ooa_pcm_cursor*, uint64_t sample, ooa_io_cancel, void* user, ooa_io_error*);
    void (OOA_CALL *close)(ooa_pcm_cursor*);
    /* Independent reader. Destination must be new. frame_count may be
       OOA_IO_ALL_FRAMES. The returned info describes the written interval. */
    ooa_status (OOA_CALL *render_file)(ooa_io_core, const char* path, const char* output, const ooa_io_config*,
                                       uint64_t start_sample, uint64_t frame_count, ooa_io_info*, ooa_io_error*);
    /* ABI 1.1. Reports TrueHD costs, OOA_UNSUPPORTED for other codecs. */
    ooa_status (OOA_CALL *stats)(const ooa_pcm_cursor*, ooa_io_stats*);
    /* ABI 1.2. Configuration arrays and paths are borrowed through return.
       A build without the relevant backend returns OOA_UNSUPPORTED. */
    ooa_status (OOA_CALL *ac4_mix)(const char* path, const ooa_io_ac4_mix_config*,
                                   ooa_io_pcm_fn, void* user, ooa_io_error*);
    ooa_status (OOA_CALL *dts_mix)(const char* path, const ooa_io_dts_mix_config*,
                                   ooa_io_pcm_fn, void* user, ooa_io_error*);
    ooa_status (OOA_CALL *dts_branch)(ooa_io_core, const char* path, const ooa_io_dts_branch_config*,
                                      ooa_io_pcm_fn, void* user, ooa_io_error*);
} ooa_io_api_v1;

OOA_IO_PUBLIC ooa_status OOA_CALL ooa_io_get_api(uint32_t major, uint32_t minimum_minor,
                                                  uint32_t table_size, void* out_table);
#ifdef __cplusplus
}
#endif
#endif
