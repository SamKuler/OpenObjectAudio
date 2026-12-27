// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include "../nominal_speaker.hpp"

namespace ooa::oamd_render {
using Error = OamdRenderError;

struct PolarGeometry {
    struct Feed {
        XYZ direction;
        std::size_t channel;
        double angle;
        bool elevated;
    };
    std::vector<Feed> feeds;
    Target isf_room;
    std::vector<Gains> projection;
};

namespace {
XYZ unit(PolarPosition position) {
    position.distance = 1;
    const auto v = *to_cartesian(position);
    return {v.x, v.y, v.z};
}

bool eligible(const PolarGeometry::Feed& feed, OamdZones zones) {
    if (feed.elevated) return zones.elevation;
    const auto angle = feed.angle;
    switch (zones.horizontal) {
    case OamdHorizontalZone::all: return true;
    case OamdHorizontalZone::exclude_back: return angle < 110;
    case OamdHorizontalZone::exclude_side: return angle <= 45 || angle >= 110;
    case OamdHorizontalZone::centre_and_back_only: return angle <= 15 || angle >= 110;
    case OamdHorizontalZone::screen_only: return angle <= 45;
    case OamdHorizontalZone::surround_only: return angle > 45 && angle < 135;
    }
    return false;
}

void normalize(Gains& gains) {
    double energy{};
    for (double v : gains) energy += v * v;
    const double factor = 1 / std::sqrt(energy);
    for (auto& v : gains) v *= factor;
}

// Shepard weights on a unit sphere. Use squared chord distances rather
// than 2 - 2 dot(x,y), which loses precision near a speaker direction.
Gains distribute(const Target& target, XYZ source, OamdZones zones, double blur, bool snap) {
    const double radius = std::hypot(source[0], source[1], source[2]);
    if (radius > 1 || (snap && radius > 0))
        for (auto& component : source) component /= radius;
    constexpr double infinity = std::numeric_limits<double>::infinity();
    double nearest = infinity;
    Gains weights(target.layout.size(), infinity);
    for (const auto& feed : target.polar->feeds) {
        if (!eligible(feed, zones)) continue;
        double d = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const double delta = feed.direction[i] - source[i];
            d += delta * delta;
        }
        weights[feed.channel] = d;
        nearest = std::min(nearest, d);
    }
    if (nearest == infinity) return {};
    const bool direct = snap || nearest + blur <= 1e-24;
    for (double& d : weights)
        d = direct ? double(d <= nearest + 1e-14) : (nearest + blur) / (d + blur);
    normalize(weights);
    return weights;
}
constexpr OamdZones all{OamdHorizontalZone::all, true};
} // namespace

Error prepare_polar(Target& target, std::span<const OamdIsfMatrixView> tables) {
    if (target.layout.size() > OamdRenderer::max_outputs || !validate_layout(target.layout))
        return Error::invalid_layout;
    auto geometry = std::make_shared<PolarGeometry>();
    for (std::size_t i = 0; i < target.layout.size(); ++i) {
        const auto& s = target.layout[i];
        if (s.role == SpeakerRole::lfe || s.role == SpeakerRole::lfe2) continue;
        const auto& p = *s.position;
        const double angle = std::abs(p.azimuth);
        const bool elevated = p.elevation > 0;
        geometry->feeds.push_back({unit(p), i, angle, elevated});
        if (elevated) ++target.top;
        else if (angle > 45) ++target.mid;
    }
    if (geometry->feeds.empty()) return Error::invalid_layout;
    target.polar = geometry;


    // Signed ISF sends use a fixed virtual reference. Only this path
    // starts from a channel matrix. Point objects use every physical feed.
    auto& room = geometry->isf_room;
    room.layout = make_oamd_layout(OamdLayout::surround_7_1_4);
    // Matrix columns come from the virtual room. The trim class, including
    // centre trim for stereo, belongs to the physical playback target.
    room.mid = target.mid;
    room.top = target.top;
    room.profile = OamdRenderProfile::ooa_isf_reference_v1;
    const auto status = prepare_isf(room, tables);
    if (status != Error::none) return status;
    for (const auto& s : room.layout) {
        if (s.role == SpeakerRole::lfe) geometry->projection.emplace_back();
        else geometry->projection.push_back(distribute(target, unit(*s.position), all, 0, false));
    }
    return Error::none;
}

Gains polar_gains(const Target& target, XYZ position, OamdZones zones,
                  bool snap, const XYZ& size, double divergence) {
    const auto pan = [&](double x, double blur) {
        return distribute(target, {2 * x - 1, 1 - 2 * position[1], position[2]}, zones, blur, snap);
    };
    if (!snap && divergence > 0) {
        const double dx = std::min({divergence / 2, position[0], 1 - position[0]});
        auto gains = pan(position[0] - dx, 0);
        if (gains.empty()) return {};
        const auto other = pan(position[0] + dx, 0);
        for (std::size_t i = 0; i < gains.size(); ++i) gains[i] += other[i];
        normalize(gains);
        return gains;
    }
    return pan(position[0], size[0]*size[0] + size[1]*size[1] + size[2]*size[2]);
}

Gains polar_bed(const Target& target, OamdSpeaker label, double depth_shift) {
    // OAMD bed order. Use the physical nominal direction on a missing
    // full-band route. Never distribute the low-frequency feed to mains.
    using enum SpeakerRole;
    static constexpr std::array roles{
        front_left, front_right, centre, lfe, side_left, side_right, rear_left, rear_right,
        top_front_left, top_front_right, top_side_left, top_side_right, top_rear_left,
        top_rear_right, wide_left, wide_right, lfe2};
    const auto source = roles[static_cast<unsigned>(label)];
    const auto find = [&](SpeakerRole role) { return std::ranges::find(target.layout, role, &Speaker::role); };
    auto speaker = find(source);
    if (speaker == target.layout.end()) {
        if (source == side_left) speaker = find(surround_left);
        if (source == side_right) speaker = find(surround_right);
    }
    if (source == lfe || source == lfe2 || (speaker != target.layout.end() && depth_shift == 0)) {
        Gains row(target.layout.size());
        if (speaker != target.layout.end()) row[speaker - target.layout.begin()] = 1;
        return row;
    }
    auto direction = unit(speaker == target.layout.end()
                              ? *detail::nominal_speaker(source).position : *speaker->position);
    direction[1] = std::clamp(direction[1] - 2 * depth_shift, -1., 1.);
    return distribute(target, direction, all, 0, false);
}

Error IsfProjections::row(OamdIsfSlot slot, Gains& row, bool exempt) {
    if (!target_.polar) return project(target_, slot, row, exempt);
    const auto& geometry = *target_.polar;
    Gains sends;
    const auto status = project(geometry.isf_room, slot, sends, exempt);
    if (status != Error::none) return status;
    row.assign(target_.layout.size(), 0);
    for (std::size_t i = 0; i < sends.size(); ++i) {
        const auto& weights = geometry.projection[i];
        for (std::size_t ch = 0; ch < weights.size(); ++ch)
            row[ch] += sends[i] * weights[ch];
    }
    return Error::none;
}
} // namespace ooa::oamd_render
