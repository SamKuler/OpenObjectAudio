// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/adm_reader.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ooa {
namespace adm_detail { struct SerialDelivery; }

// ITU-R BS.2125 frame types. Each document of a divided frame carries one of
// its metadata chunks (BS.2125-1 A1.3.3).
enum class AdmSerialFrameType { header, full, intermediate, divided, all };
// frameFormat timeReference. With local, audioBlockFormat times are lstart
// and lduration from the frame start (BS.2125-1 Table 9, A1.4.9).
enum class AdmSerialTimeReference { total, local };
// changedIDs status; added is the Recommendation's "new".
enum class AdmSerialChangeStatus { added, changed, extended, expired };

struct AdmSerialChange {
    std::string id; // As authored, trimmed.
    AdmSerialChangeStatus status{};
};

struct AdmSerialFrameHeader {
    std::string frame_format_id; // As authored, trimmed.
    std::uint64_t counter{};     // The cumulative frame index, from one.
    AdmSerialFrameType type{};
    std::optional<std::string> flow_id;
    std::optional<std::uint64_t> count_to_full;
    AdmSerialTimeReference time_reference{}; // total when omitted.
    std::string start, duration; // Original time strings.
    // The frame's PCM on the programme sample clock: sample 0 is the selected
    // audioProgramme's start (time 0 without one).
    std::int64_t start_sample{};
    std::uint32_t sample_count{};
    std::vector<AdmSerialChange> changes; // Authored order.
    bool transport_tracks{};              // The frame carried the selected transportTrackFormat.
    // A divided frame's chunk: the zz index of frameFormatID (from one; the
    // last, equal to numMetadataChunks, holds the dynamic metadata),
    // numMetadataChunks, countToSameChunk and the chunkAdmElement names.
    std::optional<std::uint32_t> chunk;
    std::uint32_t chunk_count{}; // 0 on other frame types.
    std::optional<std::uint64_t> count_to_same_chunk;
    std::vector<std::string> chunk_elements;
};

enum class AdmSerialStatus {
    // The metadata continues from the previous frame (the same flow, the next
    // counter and a start at the previous end), or this is the first frame.
    presented,
    // A header, full or all frame, or a divided frame's last chunk once all
    // of its static chunks are known, that rebuilds the metadata after
    // waiting, a gap, a discontinuity, a new flow, reset() or a failed push().
    resynchronised,
    // No complete metadata: an intermediate frame without the continuous
    // state it updates, or the last chunk of a divided frame before every
    // static chunk has arrived. Its PCM yields scene frames without elements.
    waiting,
    // A static chunk of a divided frame, kept for the frame's last chunk.
    // The frame's PCM follows that chunk: sample_count and remaining() are
    // 0, start_sample is 0, the epoch and metadata() are unchanged.
    partial,
};

struct AdmSerialFrame {
    AdmSerialFrameHeader header;
    AdmSerialStatus status{};
    // Of the scene frames read for this frame. It advances whenever a frame
    // does not continue the previous one, as for a renderer reset.
    std::uint64_t epoch{};
};

struct AdmTransportLayout {
    std::string id;
    std::uint32_t channels{};
    bool has_chna{}; // Set by file readers for an interface with physical track assignments.
};

struct AdmTransportPcm {
    std::string_view transport_id;
    const float* interleaved{}; // frame_count * channels, borrowed for this read
    std::int64_t start_sample{};
    std::uint64_t epoch{};
    std::uint32_t sample_rate{}, channels{}, frame_count{};
};

struct AdmSerialOptions {
    std::uint32_t sample_rate{};
    // Interleaved PCM tracks; transport trackID n is track n (one-based).
    std::uint32_t channels{};
    std::optional<std::string> programme_id;
    // The transportTrackFormat to bind, by transportID. May be omitted when
    // frames carry only one.
    std::optional<std::string> transport_id;
    std::uint64_t epoch{};
    // AXML limits apply to each frame and to the accumulated document.
    AdmReaderLimits limits;
    // Two or more named inputs on a shared sample clock. Their configured
    // order defines global track numbers. channels may be zero to derive it.
    std::vector<AdmTransportLayout> transports;
    // Same values for every snapshot, including after resynchronisation.
    std::optional<AdmMatrixVariables> matrix_variables;
    // Buffered input uses write/write_multi and pull instead of read/read_multi.
    bool matrix_fir{};
    std::uint32_t matrix_max_delay_samples{}; // Per stage. Zero selects a quarter second.
    // Apply to the enabled coordinates of each snapshot, including after reset.
    AdmObjectControls object_controls;
};

struct AdmSerialOutput {
    std::shared_ptr<const SceneFrame> frame;
    std::shared_ptr<const AdmMetadata> metadata; // Snapshot at output time, null while waiting.
};

// Experimental serial ADM (ITU-R BS.2125) reader. Each S-ADM frame describes
// the PCM of its own interval on the programme clock; the PCM arrives apart
// from the metadata, as interleaved float tracks. push() takes one frame and
// read() then takes exactly that frame's PCM, in one or more calls, before
// the next push(). Frames must be contiguous and numbered by one; anything
// else, and any failed push(), drops the continuous state until the next
// header, full or all frame, or the next complete divided frame. Supports
// timeReference total and local (fixed for a flow), all five frame types and
// one or more transports. A divided frame is pushed as one document per chunk,
// in index order; static chunks return partial, and the last chunk combines
// the latest copy of every static chunk into a complete frame and takes the
// frame's PCM. A local block keeps its frame start plus lstart, and its rtime
// is that time less the programme start and its object's start, recomputed
// from the kept time at each update so the offset applies once; metadata()
// holds rtime and duration, never lstart or lduration. Errors use
// AdmReaderError; misuse of the call order is invalid_argument and keeps
// the state. Serialize calls on one worker.
class AdmSerialReader final {
public:
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReader> create(AdmSerialOptions options);
    OOA_CPP_PUBLIC ~AdmSerialReader() noexcept;
    AdmSerialReader(const AdmSerialReader&) = delete;
    AdmSerialReader& operator=(const AdmSerialReader&) = delete;

    // Applies one frame document. The previous frame's PCM must be consumed.
    OOA_CPP_PUBLIC AdmSerialFrame push(std::string_view frame);
    // Replace the settings for future snapshots. A bad request leaves the
    // previous settings and any pending audio intact. An empty map clears.
    OOA_CPP_PUBLIC void set_object_controls(AdmObjectControls controls);
    // interleaved holds max_frames * channels samples continuing the current
    // frame's PCM. Returns at most max_frames and fewer at a scene boundary
    // or at the frame end; null once the frame's PCM is consumed.
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const SceneFrame> read(const float* interleaved,
                                                                       std::uint32_t max_frames);
    // One block per configured interface in any order, all at the next
    // unread sample and epoch. Advance each block by the returned length.
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const SceneFrame> read_multi(
        std::span<const AdmTransportPcm> inputs, std::uint32_t max_frames);
    // In buffered mode advance input by the accepted count, then pull all
    // available output. Zero with remaining input requests a pull first.
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t write(const float* interleaved, std::uint32_t max_frames);
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t write_multi(
        std::span<const AdmTransportPcm> inputs, std::uint32_t max_frames);
    // Preview the next output. Commit only after successfully taking ownership.
    // An empty frame needs more input until finish() has sealed the last segment.
    [[nodiscard]] OOA_CPP_PUBLIC AdmSerialOutput pull(std::uint32_t max_frames);
    OOA_CPP_PUBLIC void commit_pull() noexcept;
    OOA_CPP_PUBLIC void finish();
    // True once input is sealed. Call pull until it returns an empty frame.
    [[nodiscard]] OOA_CPP_PUBLIC bool finished() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC bool buffered() const noexcept;
    // Samples of the current frame not yet read.
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t remaining() const noexcept;
    // Drops the metadata state, any kept divided chunks and any unread PCM:
    // the next frame presented is a header, full or all frame or a complete
    // divided frame.
    OOA_CPP_PUBLIC void reset() noexcept;
    // The accumulated AXML that the current frame presents, if any.
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const AdmMetadata> metadata() const noexcept;

private:
    friend struct adm_detail::SerialDelivery;
    struct Impl;
    explicit AdmSerialReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// Offline receive side of an S-ADM carriage. BS.2125-1 leaves transport open
// (A1.1); this is OOA's convention for a captured sequence of fragments. A
// frame document, or one chunk document of a divided frame, is split into
// one or more fragments with consecutive sequence numbers; its first fragment
// sets first and its last sets last. Every fragment of one frame, including
// all chunks of a divided frame, carries the media timestamp of the frame's
// first PCM sample.
struct AdmSerialFragment {
    std::uint64_t sequence{};  // Modulo 2^sequence_bits. Gaps must be under half a cycle.
    std::uint64_t timestamp{}; // Media ticks (PCM samples by default), modulo 2^timestamp_bits.
    std::int64_t arrival{};    // Receive time in samples at sample_rate, non-decreasing.
    bool first{}, last{};
    std::string_view payload;  // Copied.
};

struct AdmSerialReceiverOptions {
    std::uint32_t sample_rate{};
    std::uint32_t sequence_bits = 16;  // 8 to 64.
    std::uint32_t timestamp_bits = 32; // 16 to 64.
    // Fragments held behind a missing one. One more declares the gap lost.
    std::uint32_t max_reorder = 64;
    // Samples of arrival time a gap stays open after the first fragment
    // behind it. At expiry a missing fragment is late. Zero selects a fifth
    // of a second.
    std::uint64_t timeout{};
    // A gap expires when held and partly assembled payloads exceed this
    // many bytes. Zero selects max_axml_bytes, which also bounds a document.
    std::size_t max_pending_bytes{};
    AdmReaderLimits limits;
};

// One simultaneous reading of the transport timestamp and the PCM clock.
// The timestamp is unwrapped. By default the first document starts within
// half a cycle of this reading. Arrival and timeout stay in PCM samples.
struct AdmSerialMediaClock {
    std::uint32_t ticks_per_second{};
    std::int64_t timestamp{};
    std::int64_t pcm_sample{};
};

// Simultaneous readings for a measured clock span. Both readings are
// unwrapped, even when the media timestamp wraps between observations.
struct AdmSerialClockPoint {
    std::int64_t timestamp{};
    std::int64_t pcm_sample{};
};

// A simultaneous wire and PCM reading, independent of fragment arrival.
struct AdmSerialClockReading {
    std::uint64_t timestamp{}; // Modulo 2^timestamp_bits, as in AdmSerialFragment.
    std::int64_t pcm_sample{};
};

// A counter sampled against a common monotonic clock, independently of
// fragment arrival. The media and PCM counters may be sampled at different times.
struct AdmSerialClockObservation {
    std::int64_t capture_time{}; // Same origin and units in both traces.
    std::int64_t position{};     // Unwrapped media ticks or recording samples.
};

enum class AdmSerialDeliveryKind {
    document,  // Push to AdmSerialReader, then read pcm_count samples from pcm_start.
    lost,      // Sequence numbers given up.
    duplicate, // A fragment already held or released.
    late,      // A lost sequence number, or one older than the retained history.
    dropped,   // Fragments or a document that must not reach the reader.
};
enum class AdmSerialLossReason { timeout, reorder_limit, byte_limit, finish };
enum class AdmSerialDropReason {
    incomplete,      // Lost fragments may belong to it, or it lacks a first or last fragment.
    timestamp,       // Fragments or chunks disagree, or a frame exceeds the configured clock tolerance.
    oversized,       // Larger than max_axml_bytes.
    invalid,         // Invalid frame header or unrepresentable time (see message).
    repeated,        // Its frame or chunk was already delivered, or comes before one.
    overlap,         // Its PCM starts before the previous frame's PCM ends.
    damaged_frame,   // A chunk of a divided frame whose other chunks may be lost.
};

struct AdmSerialDelivery {
    AdmSerialDeliveryKind kind{};
    // The first sequence number as sent. count is the number of fragments,
    // lost sequence numbers, or one.
    std::uint64_t sequence{}, count{};
    std::optional<AdmSerialLossReason> loss;
    std::optional<AdmSerialDropReason> drop;
    std::string message;

    // Documents, and dropped documents whose header was read.
    std::string document;
    // Unwrapped media ticks. Without a clock anchor the initial timestamp
    // uses the wire value (signed for 64 bits).
    // Later timestamps use the nearest wrap relative to the previous PCM
    // end by default. See set_frame_clock_tolerance for long gaps.
    std::int64_t timestamp{};
    std::optional<std::string> flow_id;
    std::uint64_t counter{};
    std::optional<std::uint32_t> chunk;
    std::uint32_t chunk_count{};
    AdmSerialFrameType type{};
    // The frame start and duration in samples on the frame's own time base.
    std::int64_t frame_start{};
    std::uint32_t frame_samples{};
    // The frame's PCM at sample_rate. A divided frame's static chunks
    // take none. pcm_skip media samples between the previous frame's PCM and
    // this frame's belong to no delivered frame, unknown before the first.
    std::int64_t pcm_start{};
    std::uint32_t pcm_count{};
    std::optional<std::int64_t> pcm_skip;
    // pcm_start - frame_start changed since the previous document.
    bool realigned{};
};

// Restores transport order within a bounded window, assembles documents,
// gives up gaps after a timeout or when a bound is reached, and keeps from the
// reader any document that could present incomplete metadata. The reader
// itself recovers at the next header, full or all frame, or complete divided
// frame. The first fragments wait as a gap would, so the start may arrive
// out of order too. Arrival times drive the timeout, so a capture replays
// exactly. Errors use AdmReaderError with invalid_argument. Serialize calls.
class AdmSerialReceiver final {
public:
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReceiver> create(AdmSerialReceiverOptions options);
    // Round from the fixed anchor to the nearest sample (ties go later).
    // A tick half a timestamp cycle from the wrap reference is ambiguous
    // and drops the document with AdmSerialDropReason::timestamp.
    // If several samples share a tick, prefer the same flow's previous
    // PCM-to-frame offset when it matches the tick without overlap.
    // No drift estimation or PCM resampling.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReceiver> create_with_clock(
        AdmSerialReceiverOptions options, AdmSerialMediaClock clock);
    // Use (last.pcm_sample - first.pcm_sample) / (last.timestamp - first.timestamp)
    // as the samples-per-tick ratio, including outside the measured span.
    // Both clocks must advance. The default first timestamp is within half
    // a cycle of first. Rounding and coarse ticks follow create_with_clock.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReceiver> create_with_clock_span(
        AdmSerialReceiverOptions options, AdmSerialClockPoint first, AdmSerialClockPoint last);
    // Interpolate between consecutive observations of the two clocks. Supply
    // at least two readings, strictly increasing on both axes. The first and
    // last intervals also set the rates outside the observed range. The
    // receiver copies the calibration. Wraps and ties follow create_with_clock_span.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReceiver> create_with_clock_points(
        AdmSerialReceiverOptions options, std::span<const AdmSerialClockPoint> points);
    // Interpolate each clock on its own observation intervals. Both fields
    // must increase strictly within each trace (at least two points each).
    // Extend each outer interval and round only the final counter. The first
    // media reading anchors the default timestamp cycle. Both traces are copied.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReceiver> create_with_clock_traces(
        AdmSerialReceiverOptions options, std::span<const AdmSerialClockObservation> media,
        std::span<const AdmSerialClockObservation> pcm);
    // Supply the unwrapped first point and one or more subsequent wire
    // readings. Predict each interval from the nominal ticks_per_second,
    // rounding half ticks later. The measured interval must be within
    // max_tick_error ticks of that prediction, strictly under half a cycle.
    // The resulting points follow create_with_clock_points. Split captures
    // at clock resets; a whole-cycle error is invisible on the wire.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmSerialReceiver> create_with_clock_readings(
        AdmSerialReceiverOptions options, AdmSerialMediaClock first,
        std::span<const AdmSerialClockReading> readings, std::uint64_t max_tick_error);
    OOA_CPP_PUBLIC ~AdmSerialReceiver() noexcept;
    AdmSerialReceiver(const AdmSerialReceiver&) = delete;
    AdmSerialReceiver& operator=(const AdmSerialReceiver&) = delete;

    // For recordings whose frame clock continues across gaps, predict the
    // next timestamp from the frame start and the same flow's last PCM
    // offset. Accept a wire timestamp within max_tick_error of that prediction
    // (strictly under half a cycle). nullopt restores the previous-PCM-end
    // rule and clears a pending anchor. Changes apply at document completion
    // and retain the last delivered frame.
    OOA_CPP_PUBLIC void set_frame_clock_tolerance(std::optional<std::uint64_t> max_tick_error);

    // Simultaneous S-ADM and recording positions in samples at sample_rate.
    // frame_sample uses the absolute frameFormat start clock. Predict the
    // next new frame from this pair, including on first entry or a flow change.
    // A matching tick selects the measured sample even if that causes an
    // overlap drop. A different tick within tolerance selects its nearest sample.
    // A drop or a continuation chunk leaves the pair pending. The accepted
    // frame sets the new offset and subsequent frames keep max_tick_error.
    OOA_CPP_PUBLIC void set_frame_clock_anchor(std::int64_t frame_sample, std::int64_t pcm_sample,
                                               std::uint64_t max_tick_error);

    // Start a new capture segment on the same recording sample timeline.
    // Call on a fresh receiver after draining previous with finish(). Copies
    // the last delivery and PCM end for replay, overlap, skip and realignment
    // checks. Sequences, arrival times, calibration and frame-clock cues are
    // local to each receiver. The first document takes its PCM position
    // from the new calibration; use set_frame_clock_anchor to resolve a
    // coarse tick. A cut may hide metadata, so a divided frame at entry
    // must start at chunk 1. Keep the same AdmSerialReader.
    OOA_CPP_PUBLIC void resume_recording(const AdmSerialReceiver& previous);

    // Deliveries in transport order, including gaps the arrival time expires.
    [[nodiscard]] OOA_CPP_PUBLIC std::vector<AdmSerialDelivery> receive(const AdmSerialFragment& fragment);
    // Expires gaps at an arrival time without a fragment.
    [[nodiscard]] OOA_CPP_PUBLIC std::vector<AdmSerialDelivery> advance(std::int64_t arrival);
    // Gives up every gap, releases what is held and drops an unfinished
    // document. Later fragments continue the same sequence.
    [[nodiscard]] OOA_CPP_PUBLIC std::vector<AdmSerialDelivery> finish();

private:
    struct Impl;
    explicit AdmSerialReceiver(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace ooa
