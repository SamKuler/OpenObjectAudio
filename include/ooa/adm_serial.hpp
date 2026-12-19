// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/adm_reader.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ooa {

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
};

// Experimental serial ADM (ITU-R BS.2125) reader. Each S-ADM frame describes
// the PCM of its own interval on the programme clock; the PCM arrives apart
// from the metadata, as interleaved float tracks. push() takes one frame and
// read() then takes exactly that frame's PCM, in one or more calls, before
// the next push(). Frames must be contiguous and numbered by one; anything
// else, and any failed push(), drops the continuous state until the next
// header, full or all frame, or the next complete divided frame. Supports
// timeReference total and local (fixed for a flow), all five frame types and
// a single transport. A divided frame is pushed as one document per chunk,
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
    // interleaved holds max_frames * channels samples continuing the current
    // frame's PCM. Returns at most max_frames and fewer at a scene boundary
    // or at the frame end; null once the frame's PCM is consumed.
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const SceneFrame> read(const float* interleaved,
                                                                       std::uint32_t max_frames);
    // Samples of the current frame not yet read.
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t remaining() const noexcept;
    // Drops the metadata state, any kept divided chunks and any unread PCM:
    // the next frame presented is a header, full or all frame or a complete
    // divided frame.
    OOA_CPP_PUBLIC void reset() noexcept;
    // The accumulated AXML that the current frame presents, if any.
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const AdmMetadata> metadata() const noexcept;

private:
    struct Impl;
    explicit AdmSerialReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace ooa
