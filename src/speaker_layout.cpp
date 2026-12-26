// SPDX-License-Identifier: Apache-2.0
#include "ooa/speaker_layout.hpp"
#include "nominal_speaker.hpp"
#include "polar_angles.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace ooa {
namespace {
constexpr double radians = std::numbers::pi / 180.0;

bool same_identity(const Speaker& a, const Speaker& b) noexcept {
    return a.role == b.role && a.custom_id == b.custom_id;
}

bool valid_role(SpeakerRole role) noexcept {
    return role >= SpeakerRole::front_left && role <= SpeakerRole::bottom_front_right;
}

bool is_lfe(SpeakerRole role) noexcept {
    return role == SpeakerRole::lfe || role == SpeakerRole::lfe2;
}

bool same_position(const Speaker& a, const Speaker& b) noexcept {
    if (a.position.has_value() != b.position.has_value()) return false;
    if (!a.position) return true;
    const auto ac = *to_cartesian(*a.position);
    const auto bc = *to_cartesian(*b.position);
    // Compare normalized positions to avoid overflowing a distance subtraction.
    const double scale = std::max(a.position->distance, b.position->distance);
    return std::hypot(ac.x / scale - bc.x / scale,
                      ac.y / scale - bc.y / scale,
                      ac.z / scale - bc.z / scale) <= 1e-9;
}
} // namespace

bool is_valid(CartesianPosition p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

bool is_valid(PolarPosition p) noexcept {
    return std::isfinite(p.azimuth) && p.azimuth >= -180.0 && p.azimuth <= 180.0
        && std::isfinite(p.elevation) && p.elevation >= -90.0 && p.elevation <= 90.0
        && std::isfinite(p.distance) && p.distance >= 0.0;
}

std::optional<CartesianPosition> to_cartesian(PolarPosition p) noexcept {
    if (!is_valid(p)) return std::nullopt;
    const double horizontal = p.distance * std::cos(p.elevation * radians);
    return CartesianPosition{-horizontal * std::sin(p.azimuth * radians),
                              horizontal * std::cos(p.azimuth * radians),
                              p.distance * std::sin(p.elevation * radians)};
}

std::optional<PolarPosition> to_polar(CartesianPosition p) noexcept {
    if (!is_valid(p)) return std::nullopt;
    const double distance = std::hypot(p.x, p.y, p.z);
    if (!std::isfinite(distance)) return std::nullopt;
    if (distance == 0.0) return PolarPosition{0.0, 0.0, 0.0};
    const auto [az, el] = detail::polar_angles(p);
    return PolarPosition{az, el, distance};
}

SpeakerLayout make_layout(LayoutPreset preset) {
    using detail::nominal_speaker;
    SpeakerLayout speakers{nominal_speaker(SpeakerRole::front_left), nominal_speaker(SpeakerRole::front_right)};
    if (preset == LayoutPreset::stereo) return speakers;
    speakers.push_back(nominal_speaker(SpeakerRole::centre));
    speakers.push_back(nominal_speaker(SpeakerRole::lfe));
    if (preset == LayoutPreset::surround_7_1_2_top_side) {
        speakers.push_back(nominal_speaker(SpeakerRole::side_left));
        speakers.push_back(nominal_speaker(SpeakerRole::side_right));
        speakers.push_back(nominal_speaker(SpeakerRole::rear_left));
        speakers.push_back(nominal_speaker(SpeakerRole::rear_right));
    } else {
        speakers.push_back(nominal_speaker(SpeakerRole::surround_left));
        speakers.push_back(nominal_speaker(SpeakerRole::surround_right));
    }
    switch (preset) {
    case LayoutPreset::surround_5_1:
        break;
    case LayoutPreset::itu_2_5_0:
        speakers.push_back(nominal_speaker(SpeakerRole::top_front_left));
        speakers.push_back(nominal_speaker(SpeakerRole::top_front_right));
        break;
    case LayoutPreset::surround_5_1_2_top_side:
    case LayoutPreset::surround_7_1_2_top_side:
        speakers.push_back(nominal_speaker(SpeakerRole::top_side_left));
        speakers.push_back(nominal_speaker(SpeakerRole::top_side_right));
        break;
    default:
        throw std::invalid_argument("unknown speaker layout preset");
    }
    return speakers;
}

LayoutValidation validate_layout(std::span<const Speaker> layout, LayoutPurpose purpose) noexcept {
    if (layout.empty()) return {LayoutError::empty, 0};
    for (std::size_t i = 0; i < layout.size(); ++i) {
        const auto& speaker = layout[i];
        if (!valid_role(speaker.role)
            || ((speaker.role == SpeakerRole::custom) != (speaker.custom_id != 0)))
            return {LayoutError::invalid_identity, i};
        const bool requires_position = speaker.role == SpeakerRole::custom ||
            (purpose == LayoutPurpose::rendering_target && !is_lfe(speaker.role));
        if (!speaker.position && requires_position)
            return {LayoutError::missing_position, i};
        if (speaker.position && (!is_valid(*speaker.position) || speaker.position->distance == 0.0))
            return {LayoutError::invalid_position, i};
        for (std::size_t j = 0; j < i; ++j)
            if (same_identity(speaker, layout[j])) return {LayoutError::duplicate_identity, i};
    }
    return {};
}

ChannelPermutation make_channel_permutation(std::span<const Speaker> source,
                                            std::span<const Speaker> target) {
    if (!validate_layout(source)) return {MappingError::invalid_source, {}};
    if (!validate_layout(target)) return {MappingError::invalid_target, {}};
    if (source.size() != target.size()) return {MappingError::channel_count_mismatch, {}};
    ChannelPermutation result;
    result.source_for_target.reserve(target.size());
    for (const auto& speaker : target) {
        const auto it = std::find_if(source.begin(), source.end(), [&](const auto& candidate) {
            return same_identity(candidate, speaker);
        });
        if (it == source.end()) return {MappingError::missing_identity, {}};
        // LFE is a dedicated signal, so routing follows its identity. Physical
        // subwoofer placement is handled by calibration and bass management.
        if (!is_lfe(speaker.role) && !same_position(*it, speaker))
            return {MappingError::geometry_mismatch, {}};
        result.source_for_target.push_back(static_cast<std::size_t>(it - source.begin()));
    }
    return result;
}

} // namespace ooa
