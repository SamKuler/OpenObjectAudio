// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "timed_audio.hpp"
#include <stdexcept>

using TruehdSlice = cli::AudioSlice;

class TruehdContainer : private cli::TimedAudioInput {
  public:
    struct SegmentNotFound : std::runtime_error {
        SegmentNotFound() : std::runtime_error("TrueHD segment not found") {}
    };
    using TimedAudioInput::recognizes;
    TruehdContainer(const std::filesystem::path& path, std::optional<unsigned> stream_index,
                    std::optional<unsigned> segment = {}, bool binaural_96k = false);
    ~TruehdContainer();
    // For an explicitly selected Matroska segment, available after the first next().
    std::optional<std::int64_t> segment_pts() const;
    // Continue from a verified Matroska programme boundary after next() returned EOF.
    bool next_segment();

    using TimedAudioInput::stream_index;
    using TimedAudioInput::matroska;
    using TimedAudioInput::time_base;
    // Nominal prefix, before the first next().
    std::uint64_t leading_silence() const;
    // Total before the first take(), trailing silence after the final drain.
    std::uint64_t remaining_silence() const;
    // Positions, cuts and replays use the output clock. Count a split
    // AU here even while its first bytes await the next packet.
    using TimedAudioInput::media_position;
    // Media position immediately after the last complete AU returned by next().
    std::int64_t delivered_position() const;
    using TimedAudioInput::replay_starts;
    using TimedAudioInput::pass_done;
    using TimedAudioInput::replay;
    using TimedAudioInput::take;

    // Whole AUs only. An AU split across Matroska frames or MP4 samples is
    // reassembled, and the bytes remain valid until the next call. An empty
    // span is EOF. The sink receives each packet's physical ranges in order.
    using TimedAudioInput::PacketSink;
    std::span<const std::uint8_t> next(const PacketSink& sink = {});

    // The demuxed packet that holds an AU's first byte. packet counts the
    // track's packets from zero, offset is the AU's byte within it.
    struct AuSource {
        std::uint64_t packet, offset;
        std::int64_t position;
        std::optional<std::int64_t> pts;
    };
    // For a single forward pass, query the start offsets reported by the decoder.
    std::optional<AuSource> source(std::uint64_t elementary);
};
