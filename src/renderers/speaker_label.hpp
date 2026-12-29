// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/scene_frame.hpp>
#include <optional>
#include <string_view>

namespace ooa::detail {

constexpr std::string_view normalise_speaker_label(std::string_view label) noexcept {
    constexpr std::string_view prefix = "urn:itu:bs:2051:", separator = ":speaker:";
    if (label.starts_with(prefix)) {
        const auto rest = label.substr(prefix.size());
        const auto end = rest.find_first_not_of("0123456789");
        if (end != std::string_view::npos && end > 0 && rest.substr(end).starts_with(separator))
            label = rest.substr(end + separator.size());
    }
    if (label == "LFE" || label == "LFEL") return "LFE1";
    if (label == "LFER") return "LFE2";
    return label;
}

inline std::optional<SpeakerRole> adm_lfe_role(const AdmDirectSpeaker& speaker) noexcept {
    for (const auto& raw : speaker.speaker_labels) {
        const auto label = normalise_speaker_label(raw);
        if (label == "LFE1") return SpeakerRole::lfe;
        if (label == "LFE2") return SpeakerRole::lfe2;
    }
    if (speaker.low_pass && *speaker.low_pass <= 120 && !speaker.high_pass) return SpeakerRole::lfe;
    return {};
}

// System J and its 7.1.6, 9.1.4 and 9.1.6 extensions use U±045 and U±135.
constexpr std::string_view speaker_label(SpeakerRole role, bool system_j_tops) noexcept {
    using enum SpeakerRole;
    switch (role) {
    case front_left: return "M+030";
    case front_right: return "M-030";
    case centre: return "M+000";
    case lfe: return "LFE1";
    case surround_left: return "M+110";
    case surround_right: return "M-110";
    case side_left: return "M+090";
    case side_right: return "M-090";
    case rear_left: return "M+135";
    case rear_right: return "M-135";
    case top_front_left: return system_j_tops ? "U+045" : "U+030";
    case top_front_right: return system_j_tops ? "U-045" : "U-030";
    case top_side_left: return "U+090";
    case top_side_right: return "U-090";
    case top_rear_left: return system_j_tops ? "U+135" : "U+110";
    case top_rear_right: return system_j_tops ? "U-135" : "U-110";
    case wide_left: return "M+060";
    case wide_right: return "M-060";
    case back_centre: return "M+180";
    case top_front_centre: return "U+000";
    case top_rear_centre: return "U+180";
    case top_centre: return "T+000";
    case bottom_front_centre: return "B+000";
    case bottom_front_left: return "B+045";
    case bottom_front_right: return "B-045";
    default: return {};
    }
}

} // namespace ooa::detail
