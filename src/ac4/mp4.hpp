// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/coded_audio_track.hpp"
#include "presentation.hpp"

#include <optional>
#include <vector>

namespace ooa::ac4 {

using mp4::ReadAt;
using Mp4Result = mp4::AudioResult;
using Mp4Sample = mp4::AudioSample;
using Mp4Edit = mp4::AudioEdit;

struct Mp4Config {
    // TS 103 190-2 E.11.1. One entry per substream, in the order of the
    // TOC's ac4_substream_group_info.
    struct Substream {
        bool ajoc{}, static_downmix{}, bed{}, dynamic{}, isf{};
        unsigned downmix{}, upmix{}, rate_shift{}, channel_groups{};
    };
    struct Group {
        bool present{}, hsf{}, channels{};
        unsigned count{};
        std::optional<unsigned> content_classifier;
        std::vector<Substream> substreams;
    };
    struct Presentation {
        unsigned index{}, version{}, config{}, md_compat{};
        std::vector<Group> groups; // In presentation order (E.10.1).
        std::optional<unsigned> id, channel_mode, core_mode;
        unsigned factor{}, fraction{1}, channel_groups{};
        bool enabled{true}, valid_id{true}, core_differs{}, multi_pid{};
    };
    unsigned dsi_version{}, bitstream_version{}, sample_rate{}, frame_rate_index{}, presentations{};
    // Known DSI v1 records sorted by effective ID. index retains the
    // original ordinal including records skipped through pres_bytes.
    std::vector<Presentation> v1_programs;
};

// After detailed read_sample, resolve an explicit zero-based index in
// DSI v1 or in the TOC for a version-0 DSI.
[[nodiscard]] PresentationSelection select_presentation(const Mp4Config& config, const Ac4Inspection& info,
                                                         std::optional<unsigned> index,
                                                         std::optional<unsigned> id,
                                                         bool validate_assignment = false) noexcept;

using Mp4Track = mp4::AudioTrack<Mp4Config>;

struct Mp4Summary : mp4::AudioSummary {
    bool ac4{};
};

struct Mp4File : mp4::AudioFile<Mp4Track, Mp4Summary> {
    bool ac4_entry_seen{};
};

// Index in coded order. Per-track errors remain in all_tracks.
[[nodiscard]] Mp4File read_mp4(std::uint64_t size, const ReadAt& read);

// Pass a sample from the indexed track. On success framed holds one AC40
// sync frame. Detailed inspection also resolves its substream directory.
[[nodiscard]] Mp4Result read_sample(const Mp4Track& track, const Mp4Sample& sample,
                                    const ReadAt& read, std::vector<std::uint8_t>& framed,
                                    Ac4Inspection& info, bool detailed);

} // namespace ooa::ac4
