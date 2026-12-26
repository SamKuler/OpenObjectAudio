// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/pcm_edits.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ooa::container {
struct AudioTrack;
}

namespace cli {

// Payload boundaries of the movie metadata, even when mdat comes first.
std::pair<std::int64_t, std::int64_t> movie_metadata_range(std::ifstream& file, std::int64_t bytes);

struct AudioSlice {
    unsigned frames;
    bool keep;
    // Empty edits play before this run, without consuming coded frames.
    std::uint64_t silence_before{};
};

// Complete coded packets in Matroska or MP4. Edits apply to the decoded
// samples on the selected presentation's PCM clock.
class TimedAudioInput {
  public:
    static bool recognizes(std::istream& input);
    struct AuClock {
        unsigned rate, frames;
    };
    using ResolveClock = std::function<AuClock(std::span<const std::uint8_t>, const ooa::container::AudioTrack&,
                                               bool movie)>;
    using CountPacket = std::function<std::int64_t(std::span<const std::uint8_t>, std::int64_t position,
                                                   AuClock, const ooa::container::AudioTrack&, bool queue)>;
    TimedAudioInput(const std::filesystem::path& path, std::optional<unsigned> stream_index,
                    const ResolveClock& resolve, CountPacket count);
    ~TimedAudioInput();
    unsigned stream_index() const;
    unsigned sample_rate() const;
    unsigned container_sample_rate() const;
    bool matroska() const;
    std::pair<int, int> time_base() const;

    // Laces share a Block position. Later timestamps require a declared duration.
    std::int64_t packet_position() const;
    std::optional<std::int64_t> packet_pts() const;
    // Physical file ranges in decoded packet byte order, once per lace.
    using PacketSink = std::function<void(std::uint64_t file_offset, std::size_t bytes)>;
    void map_packet(const PacketSink& sink) const;
    std::int64_t packet_samples() const;

    // Media frames demuxed so far, through the latest packet.
    std::int64_t media_position() const;

    // A DTS export can place the same decoded interval at multiple movie
    // offsets. Seek indexes already know the decoded length after preroll.
    bool has_dts_placements() const;
    std::optional<ooa::mp4::PcmTimeline> dts_placements(std::int64_t preroll,
                                                        std::optional<std::int64_t> decoded = {}) const;

    // MP4 edits that repeat or go back to earlier media, in output order.
    // replay_starts() gives the first media frame of each later pass. Once
    // pass_done(), a worker restored at media frame from, whose original
    // has decoded through frontier, starts the next pass with replay().
    // After the last pass, replay(frontier, frontier, delay) resumes the
    // original worker for the hidden remainder of the track.
    std::vector<std::int64_t> replay_starts() const;
    bool pass_done() const;
    void replay(std::int64_t from, std::int64_t frontier, unsigned delay);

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
