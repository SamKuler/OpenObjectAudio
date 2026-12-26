// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>
#include <ooa/speaker_layout.hpp>

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace cli {

// Indexed by the speaker role shared by the C API and SpeakerRole.
// The two output formats keep their established spellings.
struct SpeakerNames {
    const char *full;
    const char *stream{};
};

inline constexpr SpeakerNames speaker_names[] = {
    {"front_left", "FL"},
    {"front_right", "FR"},
    {"centre", "FC"},
    {"lfe", "LFE"},
    {"surround_left", "Ls"},
    {"surround_right", "Rs"},
    {"side_left", "Lss"},
    {"side_right", "Rss"},
    {"rear_left", "Lsr"},
    {"rear_right", "Rsr"},
    {"top_front_left", "TFL"},
    {"top_front_right", "TFR"},
    {"top_side_left"},
    {"top_side_right"},
    {"top_middle_left", "TML"},
    {"top_middle_right", "TMR"},
    {"top_rear_left", "TBL"},
    {"top_rear_right", "TBR"},
    {"top_centre", "TC"},
    {"custom"},
    {"back_centre", "BC"},
    {"front_left_of_centre", "FLC"},
    {"front_right_of_centre", "FRC"},
    {"surround_direct_left"},
    {"surround_direct_right"},
    {"wide_left", "WL"},
    {"wide_right", "WR"},
    {"top_front_centre", "TFC"},
    {"top_surround_left"},
    {"top_surround_right"},
    {"lfe2", "LFE2"},
    {"top_rear_centre", "TBC"},
    {"bottom_front_centre", "BFC"},
    {"bottom_front_left", "BFL"},
    {"bottom_front_right", "BFR"},
};

inline const char *speaker_name(uint32_t role) {
    return role < std::size(speaker_names) ? speaker_names[role].full : "unknown";
}

inline const char *stream_speaker_name(ooa::SpeakerRole role) {
    const auto i = static_cast<uint32_t>(role);
    if (i >= std::size(speaker_names) || !speaker_names[i].stream)
        throw std::runtime_error("unknown output speaker");
    return speaker_names[i].stream;
}

// Grouping and pair confirmation depend on the AU and belong to the decoder.
inline std::vector<ooa::SpeakerRole> source_order(std::string_view names, std::size_t limit) {
    std::vector<ooa::SpeakerRole> source;
    for (;;) {
        if (source.size() == limit)
            throw std::invalid_argument("too many source roles");
        const auto end = names.find(',');
        const auto name = names.substr(0, end);
        auto role = ooa::SpeakerRole::custom;
        if (name != "_") {
            const auto it = std::ranges::find_if(speaker_names, [&](const SpeakerNames &s) {
                return s.stream && (name == s.stream || name == s.full);
            });
            if (it == std::end(speaker_names))
                throw std::invalid_argument("expects speaker names from inspect or streams inspect, or _ for unknown slots");
            role = static_cast<ooa::SpeakerRole>(it - std::begin(speaker_names));
        }
        source.push_back(role);
        if (end == names.npos) return source;
        names.remove_prefix(end + 1);
    }
}

inline std::vector<ooa::SpeakerRole> ace_source_order(std::string_view names) {
    return source_order(names, OOA_DTS_ACE_MAX_CHANNELS);
}

} // namespace cli
