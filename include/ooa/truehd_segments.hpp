// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace ooa {

// Host-fed DASH (ISO BMFF) segments of one mlpa track. The host parses the
// manifest and fetches bytes. The feed asks for segments, accepts them in any
// order and returns whole TrueHD AUs in playback order. Calls are serial.
enum class TruehdFeedStatus {
    ok,
    duplicate,    // Matches a retained segment or recent fingerprint. Ignored.
    stale,        // A ticket that is cancelled, superseded, dropped or unknown. Ignored.
    invalid_data, // Bytes that break the container or TrueHD rules.
    unsupported,  // Valid ISO BMFF outside this reader's scope.
    fetch_failed, // A segment ran out of attempts.
    invalid_call, // A call the current state does not allow.
};

struct TruehdFeedResult {
    TruehdFeedStatus status{};
    std::uint64_t segment{};     // Host segment number the result refers to.
    std::uint64_t byte_offset{}; // Inside that segment, or the initialization segment.
    unsigned attempts_left{};    // After a rejected delivery or a failed fetch.
    std::string message;
};

struct TruehdTrackFormat {
    std::uint32_t track_id{}, timescale{}; // Decode times and durations use this clock.
    unsigned sample_rate{}, frames_per_au{};
};

// One fetch the host should start. The ticket identifies this attempt.
struct TruehdSegmentRequest {
    std::uint64_t ticket{}, segment{};
    unsigned attempt{}; // 1 for the first fetch.
};

// Borrowed from the feed until the next call that changes it.
struct TruehdFeedUnit {
    std::span<const std::uint8_t> bytes; // One complete AU.
    std::uint64_t segment{}, segment_offset{}; // Location of the first byte, even across segments.
    std::uint64_t decode_time{}; // tfdt plus preceding durations, track clock.
    std::uint32_t duration{};
    std::uint64_t stretch{}; // Continuous timeline. Increments at each declared discontinuity.
    bool stretch_start{};    // First AU of a stretch. Restart the decoder before it.
    bool major_sync{};
};

class TruehdSegmentFeed {
  public:
    struct Limits {
        unsigned window = 4;       // Scheduled segments that may be in flight or held.
        unsigned max_attempts = 3; // Failed fetches and rejected deliveries per segment.
        std::size_t max_segment_bytes = std::size_t{16} << 20; // Each init or media segment.
    };

    TruehdSegmentFeed();
    explicit TruehdSegmentFeed(Limits limits);
    TruehdSegmentFeed(TruehdSegmentFeed&&) noexcept;
    TruehdSegmentFeed& operator=(TruehdSegmentFeed&&) noexcept;
    ~TruehdSegmentFeed();

    // ftyp and moov with mvex. A zero track_id selects the only mlpa track.
    // Edit lists other than the 1x zero placeholder are unsupported.
    // Each call invalidates outstanding tickets, even on failure.
    [[nodiscard]] TruehdFeedResult initialize(std::span<const std::uint8_t> init, std::uint32_t track_id = 0);
    [[nodiscard]] const std::optional<TruehdTrackFormat>& format() const noexcept;

    // Append a media segment in playback order. Numbers are the host's own
    // keys and must be unique among unfinished segments. A discontinuity
    // starts a new stretch: tfdt and mfhd restart and the first AU must be a
    // major sync. Without it, a tfdt that does not continue is an error.
    [[nodiscard]] TruehdFeedResult schedule(std::uint64_t segment, bool discontinuity = false);
    // Close scheduling. Drain next_unit() to detect a truncated final AU.
    void end_of_stream() noexcept;

    // The earliest needed segment in the window, or nothing to fetch now.
    [[nodiscard]] std::optional<TruehdSegmentRequest> next_request();
    // Delivery in any order. Bytes are copied. After consumption only the
    // size and hash of the last 4 * window + 16 segments remain for comparison.
    [[nodiscard]] TruehdFeedResult deliver(std::uint64_t ticket, std::span<const std::uint8_t> bytes);
    // Alternatively append this ticket's bytes in order, interleaving
    // tickets as needed. The final call validates the container. Further
    // chunks are stale. A failed or cancelled attempt discards every chunk.
    [[nodiscard]] TruehdFeedResult deliver_chunk(std::uint64_t ticket, std::span<const std::uint8_t> bytes, bool final);
    // The fetch failed. The segment is requested again until attempts run out.
    [[nodiscard]] TruehdFeedResult fail(std::uint64_t ticket);
    // The host abandoned the fetch. The segment is requested again, no attempt counted.
    [[nodiscard]] TruehdFeedResult cancel(std::uint64_t ticket);
    // Forget this scheduled segment and all later ones, e.g. before a seek.
    // Clears their errors. A segment already being returned must drain first.
    [[nodiscard]] TruehdFeedResult drop_from(std::uint64_t segment);

    // The next AU, or nothing while waiting, after an error or at the end.
    // Framing and clock checks run in playback order. A short prefix
    // may share its duration with samples carrying only its continuation.
    [[nodiscard]] std::optional<TruehdFeedUnit> next_unit();
    [[nodiscard]] const std::optional<TruehdFeedResult>& error() const noexcept;
    [[nodiscard]] bool finished() const noexcept;
    // Fragments matching one of the last 64 fingerprints of this stretch
    // are skipped. The count spans all stretches since initialize.
    [[nodiscard]] std::uint64_t duplicate_fragments() const noexcept;

  private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa
