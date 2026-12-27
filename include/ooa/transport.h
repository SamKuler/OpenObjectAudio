// SPDX-License-Identifier: Apache-2.0
#ifndef OOA_TRANSPORT_H
#define OOA_TRANSPORT_H

#include <stdint.h>

#if defined(_WIN32)
#define OOA_TRANSPORT_CALL __cdecl
#if defined(OOA_TRANSPORT_BUILD_SHARED)
#define OOA_TRANSPORT_PUBLIC __declspec(dllexport)
#else
#define OOA_TRANSPORT_PUBLIC __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define OOA_TRANSPORT_CALL
#define OOA_TRANSPORT_PUBLIC __attribute__((visibility("default")))
#else
#define OOA_TRANSPORT_CALL
#define OOA_TRANSPORT_PUBLIC
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OOA_TRANSPORT_ABI_MAJOR 1u
#define OOA_TRANSPORT_ABI_MINOR 10u

typedef int32_t ooa_transport_status;
enum {
    OOA_TRANSPORT_OK = 0,
    OOA_TRANSPORT_OUTPUT_FULL = 1, /* Drain queued frames and retry the same push or finish. */
    OOA_TRANSPORT_NEED_INPUT = 2,  /* No complete carrier frame is currently available. */
    OOA_TRANSPORT_END = 3,         /* Successful finish and all queued frames delivered. */
    OOA_TRANSPORT_INVALID_ARGUMENT = -1,
    OOA_TRANSPORT_INVALID_STATE = -2,
    OOA_TRANSPORT_REJECTED = -3,
    OOA_TRANSPORT_ABI_MISMATCH = -4,
    OOA_TRANSPORT_OUT_OF_MEMORY = -5,
    OOA_TRANSPORT_INTERNAL_ERROR = -6
};

enum {
    OOA_TRANSPORT_AC3 = 1,    /* One AC-3 frame or one six-block E-AC-3 AU. */
    OOA_TRANSPORT_DTS_CORE,   /* One normal DTS core frame. */
    OOA_TRANSPORT_DTS_HD,     /* DTS type IV, eight lanes. See below. */
    OOA_TRANSPORT_TRUEHD_MAT, /* One FBA AU per push, starting at a major sync. */
    /* ABI 1.2. Type IV single burst with two carrier lanes. Both HD
       modes accept a normal BE16 Core plus ExSS 0, or independent
       XLL/LBR in ExSS 0. The carrier rate is 4 times the 32, 44.1 or
       48 kHz clock. Eight lanes allow 512/1024 ticks per AU. Two lanes
       also allow 2048/4096 ticks, at a lower byte capacity per tick. */
    OOA_TRANSPORT_DTS_HD_2CH
};

typedef struct ooa_transport ooa_transport;

/* One complete IEC 61937 repetition period of interleaved little-endian
   16-bit carrier words. Treat bytes as compressed data, never as PCM. */
typedef struct {
    const uint8_t* bytes;
    uint32_t byte_count, carrier_rate_hz;
    uint16_t carrier_channels, carrier_frames;
    uint16_t pc, pd; /* Raw burst-info and type-specific length-code. */
} ooa_transport_burst;

/* Fixed ABI 1 layout. The caller owns this descriptor. Pointers borrow the
   handle until its next push, finish, reset or destroy. Consume all bursts
   in array order. REJECTED supplies a NUL-terminated diagnostic and the
   failing frame or boundary offset in bytes since creation or reset. */
typedef struct {
    ooa_transport_burst bursts[2];
    uint32_t burst_count;
    const char* error;
    uint64_t error_offset;
} ooa_transport_result;

/* ABI 1.3. Same lifetime as ooa_transport_result, with room for a
   complete Type IV profile 1 sequence. */
typedef struct {
    ooa_transport_burst bursts[8];
    uint32_t burst_count;
    const char* error;
    uint64_t error_offset;
} ooa_transport_sequence;

/* ABI 1.1. The clock counts interleaved carrier frames from zero after
   create/reset, including preambles and padding. Time in seconds is
   first_carrier_frame / (double)carrier_rate_hz. */
typedef struct {
    uint64_t first_carrier_frame;
    uint32_t carrier_rate_hz, carrier_channels;
    uint32_t carrier_frames, byte_count;
} ooa_transport_delivery;

/* ABI 1.5. Descriptor of the next unread IEC period. first_carrier_frame
   points to the next unread frame, even in a partially consumed period.
   carrier_frames is the full period length. Each source field is zero
   when carrier packing cannot establish that presentation property. */
typedef struct {
    uint64_t first_carrier_frame;
    uint32_t carrier_rate_hz, source_rate_hz, source_channels;
    uint16_t carrier_channels, carrier_frames, pc, pd;
} ooa_transport_period;

/* ABI 1.9. Evidence from this period only. Zero means unestablished.
   Neither flag verifies JOC coefficients, rendering or sink support. */
enum {
    /* Single six-block E-AC-3 programme, valid syncframe CRCs. Only
       the metadata owner declares Type A (0x01, complexity 1..16). */
    OOA_TRANSPORT_EAC3_TYPE_A = 1u,
    /* Also has one auxiliary EMDF container with grouped OAMD/JOC,
       matching JOC downmix, declared rows, OAMD slots and LFE. */
    OOA_TRANSPORT_EAC3_JOC_AUX = 2u
};
typedef struct {
    ooa_transport_period period;
    uint32_t flags;
    /* Effective E-AC-3 programme locations, TS 102 366 Table E.1.4.
       Zero for other formats, dual mono or an ambiguous presentation. */
    uint16_t eac3_channel_map;
} ooa_transport_period_info;

/* ABI 1.6. Serial worker-thread receiver for little-endian IEC 61937
   DTS Type IV periods. Both multi-burst mappings are experimental. */
typedef struct ooa_transport_receiver ooa_transport_receiver;
enum {
    OOA_TRANSPORT_DTS_IV_HD = 0,
    OOA_TRANSPORT_DTS_IV_RAW = 1,
    OOA_TRANSPORT_DTS_IV_FEFE = 2
};

/* One complete compressed AU. Pointers are borrowed until the next
   receive, reset or destroy. byte_offset locates this AU's first Pa.
   The carrier clock starts at zero. carrier_frames covers all bursts of
   this AU. Only profile 1 reports delay_factor and nominal_delay_frames
   (AU duration plus decoder latency). These are zero for profile 0.
   pause_carrier_frames counts actual interleaved carrier frames in
   the pause before this AU, including any frame-aligned remainder.
   first_gap_samples is the first pause's PCM hint.
   The first END also reports any trailing pause in these fields. */
typedef struct {
    const uint8_t* bytes;
    const char* error;
    uint64_t byte_offset, first_carrier_frame, pause_carrier_frames;
    uint32_t first_gap_samples, consumed_bytes, byte_count;
    uint32_t carrier_rate_hz, carrier_channels, carrier_frames;
    uint32_t bursts_per_au, delay_factor, nominal_delay_frames, mapping;
} ooa_transport_access_unit;

/* ABI 1.7. byte_offset stays absolute from creation/reset. Each newly
   acquired segment starts at carrier frame zero and requires a fresh
   decoder. segment_index starts at zero. discarded_bytes counts input
   skipped before this AU, including any prefix before the first Pa. */
typedef struct {
    ooa_transport_access_unit unit;
    uint64_t segment_index, discarded_bytes;
} ooa_transport_sync_unit;

/* ABI 1.8. Absolute capture position of Pa. missing_carrier_frames
   sums gaps in the supplied clock since the previous emitted AU.
   byte_offset and discarded_bytes count only physically supplied bytes. */
typedef struct {
    ooa_transport_sync_unit sync;
    uint64_t capture_first_carrier_frame, missing_carrier_frames;
} ooa_transport_timed_unit;

/* ABI 1.10. Primary service of a little-endian IEC 61937 carrier.
   Select the data type to recover, independent of the sender format IDs. */
enum {
    OOA_TRANSPORT_IEC_AC3 = 1,
    OOA_TRANSPORT_IEC_EAC3 = 21,
    OOA_TRANSPORT_IEC_TRUEHD = 22
};

/* One validated carrier period. The bytes are elementary compressed audio,
   borrowed until the next receive, reset or destroy. AC-3 and E-AC-3
   return one complete AU. MAT returns all FBA units completed in this
   period, including any continuation from an earlier period. A period
   containing only the start of a unit has zero bytes and access_units.
   info.period.first_carrier_frame starts at zero in each segment.
   byte_offset counts supplied bytes from the beginning of the capture.
   stop, pause_carrier_frames and first_gap_samples describe the preceding
   pause train, or the trailing train on the first END. */
typedef struct {
    const uint8_t* bytes;
    const char* error;
    uint64_t byte_offset, segment_index, discarded_bytes;
    uint64_t capture_first_carrier_frame, missing_carrier_frames, pause_carrier_frames;
    uint32_t first_gap_samples, consumed_bytes, byte_count, access_units, stop;
    /* MAT recovery only. abandoned_bytes counts FBA bytes carried over
       from a previous validated period but lost at a discontinuity.
       acquisition_skip is the physical distance from the end of the MAT
       prefix to the acquired major, including stuffing and any divider. */
    uint32_t abandoned_bytes, acquisition_skip;
    ooa_transport_period_info info;
} ooa_transport_received_period;

/* Serial worker-thread API. Packing can allocate. No devices are opened.
   push borrows exactly one complete AU for this call. OK consumes it even
   when burst_count is zero. finish flushes in one call and is idempotent
   on success. Carrier rate and E-AC-3 blocks per syncframe remain fixed
   until reset. Reset after stream failure or before starting another stream. */
typedef struct {
    uint32_t written_size, abi_major, abi_minor;
    ooa_transport_status(OOA_TRANSPORT_CALL* create)(uint32_t format, ooa_transport** out);
    ooa_transport_status(OOA_TRANSPORT_CALL* push)(ooa_transport*, const uint8_t* au,
                                                  uint32_t byte_count, ooa_transport_result*);
    ooa_transport_status(OOA_TRANSPORT_CALL* finish)(ooa_transport*, ooa_transport_result*);
    ooa_transport_status(OOA_TRANSPORT_CALL* reset)(ooa_transport*);
    void(OOA_TRANSPORT_CALL* destroy)(ooa_transport*);

    /* ABI 1.1. Optional bounded output, in whole periods. Configure before
       the first push or after reset. Zero disables it. MAT needs at least
       two slots. The producer retains the 1.0 result views; use either the
       views or the output queue for delivery. OUTPUT_FULL consumes nothing.
       Stop both threads before prepare_output, reset or destroy. Reset
       clears the queue and clock, retaining the selected capacity. */
    ooa_transport_status(OOA_TRANSPORT_CALL* prepare_output)(ooa_transport*, uint16_t capacity_periods);

    /* One consumer may read concurrently with a single push/finish producer.
       No allocation or blocking. Copies whole carrier frames, up to the
       capacity or the currently published prefix. On OK, byte_count may be
       short; the remainder is untouched. On other statuses, out is zeroed
       and dst is untouched. Never send IEC data to a PCM mixer. */
    ooa_transport_status(OOA_TRANSPORT_CALL* read_output)(ooa_transport*, uint8_t* dst,
                                                        uint32_t capacity_bytes, ooa_transport_delivery* out);

    /* ABI 1.3. Experimental raw DTS-UHD multi-burst mapping, starting at
       a sync AU. Choose 2 or 8 carrier channels. bursts_per_au and
       delay_factor independently take 1, 2, 4 or 8. When enabled the
       queue must hold at least one whole sequence. Use push_sequence
       instead of push. finish and reset retain their existing types. */
    ooa_transport_status(OOA_TRANSPORT_CALL* create_dts_uhd)(uint32_t carrier_channels,
        uint32_t bursts_per_au, uint32_t delay_factor, ooa_transport** out);
    /* Accepts all handle types. OUTPUT_FULL leaves the AU unconsumed. */
    ooa_transport_status(OOA_TRANSPORT_CALL* push_sequence)(ooa_transport*, const uint8_t* au,
        uint32_t byte_count, ooa_transport_sequence*);

    /* ABI 1.4. Supply complete DTS AUs to push. Extract the selected
       presentation's backward-compatible Core as IEC type I, II or III.
       Index 0..7, fixed until destroy. A standalone Core uses index 0.
       An embedded Core split across AUs returns zero bursts until the
       complete frame arrives. finish rejects an incomplete frame. */
    ooa_transport_status(OOA_TRANSPORT_CALL* create_dts_compatible)(uint32_t presentation, ooa_transport** out);

    /* ABI 1.5. Experimental DTS-UHD FEFE mapping. Same parameters and
       push_sequence contract as create_dts_uhd. Each MBControl byte is
       followed by 01, six zero bytes, FE FE, the big-endian 16-bit
       fragment length and the fragment. Pd counts all 12 header bytes
       and the fragment, excluding word padding. */
    ooa_transport_status(OOA_TRANSPORT_CALL* create_dts_uhd_fefe)(uint32_t carrier_channels,
        uint32_t bursts_per_au, uint32_t delay_factor, ooa_transport** out);
    /* Single queue consumer, like read_output. Copies metadata without
       consuming any bytes. No allocation or lock. Returns NEED_INPUT or
       END for an empty queue. Reset and destruction require quiescence. */
    ooa_transport_status(OOA_TRANSPORT_CALL* peek_output)(ooa_transport*, ooa_transport_period* out);

    /* ABI 1.6. Start at a complete sequence with decoder synchronization.
       Feed arbitrary byte chunks. OK returns one AU and consumes only the
       prefix reported in consumed_bytes. Resubmit the suffix. NEED_INPUT
       consumes the entire chunk. A zero byte count signals EOF and returns
       END (repeatable) or REJECTED. On REJECTED, byte_offset locates the
       bad period or sequence, or EOF for unfinished XLL acquisition.
       error names the failure. Reset clears the clock and framing history
       before reuse or after stream failure.
       Receiver calls can allocate and belong on a worker thread. */
    ooa_transport_status(OOA_TRANSPORT_CALL* create_dts_receiver)(ooa_transport_receiver** out);
    ooa_transport_status(OOA_TRANSPORT_CALL* receive_dts)(ooa_transport_receiver*, const uint8_t* data,
        uint32_t byte_count, ooa_transport_access_unit* out);
    ooa_transport_status(OOA_TRANSPORT_CALL* reset_receiver)(ooa_transport_receiver*);
    void(OOA_TRANSPORT_CALL* destroy_receiver)(ooa_transport_receiver*);

    /* ABI 1.7. Optional search and reacquisition. Keep the same receive
       mode until reset. OK can consume zero new bytes while draining
       buffered AUs. Reoffer the unconsumed suffix. With a non-NULL
       pointer and zero bytes, poll for buffered AUs until NEED_INPUT.
       NULL and zero bytes signal EOF. Repeat that call until END or
       REJECTED. The first END reports any unrecovered suffix in
       discarded_bytes. An input without a valid AU is REJECTED. */
    ooa_transport_status(OOA_TRANSPORT_CALL* receive_dts_sync)(ooa_transport_receiver*, const uint8_t* data,
        uint32_t byte_count, ooa_transport_sync_unit* out);

    /* ABI 1.8. Worker-thread search with a capture clock. Use one
       receiver mode until reset. Supply whole LE16 carrier frames
       (2 or 8 lanes at 128000, 176400 or 192000 Hz), fixed geometry,
       and ordered, non-overlapping blocks with byte_count equal to
       2 * carrier_channels * carrier_frames. The first position is
       arbitrary. Bad blocks consume nothing (INVALID_ARGUMENT).
       A valid AU with different geometry returns REJECTED.
       A forward gap drains complete buffered AUs before starting
       cold acquisition. Reoffer any unconsumed suffix with its
       adjusted first frame and counts, even when consumed_bytes is zero.
       Non-NULL data with NULL block polls. NULL/NULL signals EOF. The
       first END includes trailing discarded bytes and missing frames. */
    ooa_transport_status(OOA_TRANSPORT_CALL* receive_dts_timed)(ooa_transport_receiver*, const uint8_t* data,
        const ooa_transport_delivery* block, ooa_transport_timed_unit* out);

    /* ABI 1.9. Same queue, cursor and thread rules as peek_output.
       Copies the period and its flags together. A partial read updates
       only the cursor within the period. On failure or empty, out is zero. */
    ooa_transport_status(OOA_TRANSPORT_CALL* peek_output_info)(ooa_transport*, ooa_transport_period_info* out);

    /* ABI 1.10. Use OOA_TRANSPORT_IEC_* with create_period_receiver.
       Reuse reset_receiver and destroy_receiver. Choose one receive mode
       until reset, which keeps the selected type. These calls run on a
       serial worker thread. Reoffer the unconsumed suffix after OK.
       NULL data with zero length (NULL block for timed) signals EOF.
       Poll with non-NULL data and zero bytes to drain buffered periods.
       Strict input starts at Pa. STOP starts a new segment. */
    ooa_transport_status(OOA_TRANSPORT_CALL* create_period_receiver)(uint32_t data_type,
        ooa_transport_receiver** out);
    ooa_transport_status(OOA_TRANSPORT_CALL* receive_period)(ooa_transport_receiver*, const uint8_t* data,
        uint32_t byte_count, ooa_transport_received_period* out);
    /* Search starting at any byte. A new segment begins after lost sync.
       For MAT, acquisition requires an independently decodable period.
       Check discarded_bytes on OK and on the first END. */
    ooa_transport_status(OOA_TRANSPORT_CALL* receive_period_sync)(ooa_transport_receiver*, const uint8_t* data,
        uint32_t byte_count, ooa_transport_received_period* out);
    /* Same clock and suffix rules as receive_dts_timed. AC-3 uses two
       lanes at 32/44.1/48 kHz, E-AC-3 two at 128/176.4/192 kHz, MAT
       eight at 176.4/192 kHz. Only this mode reports capture times and
       missing frames. A capture gap resets the elementary stream history. */
    ooa_transport_status(OOA_TRANSPORT_CALL* receive_period_timed)(ooa_transport_receiver*, const uint8_t* data,
        const ooa_transport_delivery* block, ooa_transport_received_period* out);
} ooa_transport_api_v1;

/* Returns the largest complete table fitting table_size (at least the
   requested version). abi_minor describes the table actually written.
   On failure out_table is untouched. Release handles
   before unloading this library. */
OOA_TRANSPORT_PUBLIC ooa_transport_status OOA_TRANSPORT_CALL
ooa_transport_get_api(uint32_t required_major, uint32_t minimum_minor, uint32_t table_size, void* out_table);

#ifdef __cplusplus
}
#endif
#endif
