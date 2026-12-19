// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace cli {
struct PacketCodec;

struct AudioSlice {
    unsigned frames;
    bool keep;
};

// TS 102 114 E.2. The first coded asset describes the sample entry
// even when the selected programme has a different output clock.
struct DtsSampleEntry {
    unsigned rate, construction, groups;
    bool multiple;
};

// Complete coded AUs in Matroska or MP4. Demux the original media timeline
// (PacketCodec::ignore_editlist) so cuts are applied after decoding.
class TimedAudioInput {
  public:
    static bool recognizes(std::istream& input);
    struct AuClock {
        unsigned rate, frames;
        std::optional<DtsSampleEntry> dts{};
    };
    using ResolveClock = std::function<AuClock(std::span<const std::uint8_t>, int container_rate)>;
    TimedAudioInput(const std::filesystem::path& path, std::optional<unsigned> stream_index,
                    PacketCodec codec, const ResolveClock& resolve);
    ~TimedAudioInput();
    unsigned stream_index() const;
    unsigned sample_rate() const;
    unsigned container_sample_rate() const;
    unsigned frames_per_au() const;
    // Silent output frames that a leading MP4 empty edit places before the
    // first media sample. Only TrueHD tracks accept such an edit.
    std::int64_t leading_silence() const;
    bool matroska() const;
    std::pair<int, int> time_base() const;

    // For the latest packet, before edits. Laces share one Block position
    // and an individual packet may have no timestamp (AV_NOPTS_VALUE).
    std::int64_t packet_position() const;
    std::int64_t packet_pts() const;
    std::int64_t packet_samples() const;

    // The bytes belong to the demuxer until the next read. An empty span is EOF.
    std::span<const std::uint8_t> next();
    // Consume one run of delay-compensated PCM before any user range.
    // Packet cuts remain queued through the final filter drain.
    AudioSlice take(unsigned frames);

  protected:
    struct State;
    explicit TimedAudioInput(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};
} // namespace cli
