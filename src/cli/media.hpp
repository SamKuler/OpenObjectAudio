// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../container/pcm_edits.hpp"
#include "../container/reader.hpp"
#include "matroska_timing.hpp"
#include "wave.hpp"
#include <ooa/eac3_stream_framer.hpp>
#include <ooa/ooa.h>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace cli {

struct InputError : std::runtime_error {
    ooa_status status;
    const char *stage;
    std::optional<uint64_t> offset;
    InputError(ooa_status code, const char *operation, std::optional<uint64_t> pos, const std::string &message)
        : std::runtime_error(message), status(code), stage(operation), offset(pos) {}
};

// A malformed first header can fail before the programme reader receives any bytes.
struct RawHeaderError : InputError {
    ooa::Eac3Error detail;
    RawHeaderError(ooa_status code, ooa::Eac3Error error, const char *message)
        : InputError(code, "framing", 0, message), detail(error) {}
};

struct Packet {
    std::vector<uint8_t> bytes;
    ooa::container::Packet info;
};

class InputContext {
  public:
    const ooa::container::AudioFile &file() const { return *reader_->file; }
    const char *name() const;
    bool raw_eac3() const { return kind_ == Kind::eac3; }
    bool raw() const { return kind_ == Kind::ac3 || raw_eac3(); }
    bool mov() const { return kind_ == Kind::mov; }
    bool matroska() const { return kind_ == Kind::mkv; }
    explicit operator bool() const { return bool(source_); }
    void reset() {
        reader_.reset();
        source_.reset();
    }

  private:
    friend class InputFile;
    friend InputContext open_input(const std::filesystem::path &path);
    enum class Kind { ac3, eac3, wav, mov, mkv };
    Kind kind_{};
    // Reader borrows a stream whose address must survive moves of the cursor.
    std::unique_ptr<std::ifstream> source_;
    std::optional<ooa::container::Reader> reader_;
    uint64_t position_{}, remaining_{};
};
InputContext open_input(const std::filesystem::path &path);
bool supported_audio(const ooa::container::AudioTrack &track);

struct PacketSamples {
    int64_t count{};
    std::optional<uint64_t> first_primary; // Byte offset within this demuxed packet.
    int rate{}; // PCM clock of the mapped primary frames, or -1 for a change within the packet.
    int64_t block_leading{}, block_trailing{};
};

class InputFile {
  public:
    InputFile(const std::filesystem::path &path, std::optional<unsigned> stream_index);
    InputFile(InputContext input, std::optional<unsigned> stream_index);
    // Coded-stream tools consume demuxed payloads directly, without sample
    // mapping or trimming. Choose this or read() for the lifetime of the input.
    bool read_demuxed(Packet &packet);
    bool read(Packet &packet, PacketSamples &samples);
    const ooa::container::AudioTrack &stream() const { return track_; }
    const char *format() const { return context_.name(); }
    bool raw() const { return context_.raw(); }
    bool mov() const { return context_.mov(); }
    bool matroska() const { return context_.matroska(); }
    ooa::time::Base time_base() const;
    ooa_time start() const;
    ooa_time duration() const;
    // Single edits already shift the input clock. For other movies leave
    // packet timestamps intact and offset the decoder by the first tfdt.
    int64_t frame_origin_ticks() const {
        return mov() && !media_start_ ? *track_.packets.front().pts : 0;
    }
    uint64_t initial_padding() const;
    // Simple source intersections work across decoder configuration changes.
    // Replays and gaps require explicit destinations in the output WAVE.
    const ooa::mp4::PcmTimeline *placements() const;
    int64_t movie_frames() const { return movie_->frames; }
    // A movie packet owns a complete AU. No pending lace or partial
    // syncframe can survive a rewind of this packet index.
    void rewind_movie() { packet_index_ = 0; }
    ooa::mp4::Window movie_window() const { return movie_->cuts.front().media; }

  private:
    struct PendingPacket {
        Packet packet;
        uint64_t begin, end;
        PacketSamples samples;
    };
    bool queue_packet();
    void map_samples(std::span<const uint8_t> bytes);
    void apply_block_padding(size_t laces);

    InputContext context_;
    ooa::container::AudioTrack track_;
    size_t packet_index_{};
    std::optional<MatroskaClock> clock_;
    std::optional<ooa::mp4::PcmTimeline> movie_;
    int64_t media_start_{};
    ooa::Eac3StreamFramer framer_;
    std::deque<PendingPacket> pending_;
    size_t ready_{};
    uint64_t packet_end_{}, framed_end_{};
};
} // namespace cli
