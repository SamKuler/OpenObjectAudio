// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "allocentric.hpp"
#include "speaker_label.hpp"
#include "../adm_screen.hpp"
#include "ooa/renderer.hpp"

#include <ear/conversion.hpp>
#include <ear/layout.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numbers>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::detail {

// BS.2127-1 §8. Keep the BS.2051 channel order throughout route selection.
// The host permutation and the block's gain envelope apply after this stage.
class AllocentricDirectPanner {
    using Name = std::string_view;
    static constexpr double half = std::numbers::sqrt2 / 2;
    struct Channel {
        std::size_t index;
        AllocentricPanner::Position position;
    };
    AllocentricPanner point_;
    std::vector<Channel> channels_;
    std::optional<std::size_t> lfe_;
    std::optional<AdmScreenEdges> screen_;

    std::optional<std::size_t> index(Name name) const noexcept {
        for (const auto& channel : channels_)
            if (channel.position.name == name) return channel.index;
        return {};
    }

    // §11.3 tables 15 and 16. The qualified layouts all have M±030,
    // at most one LFE, and no UH+180. Mirror the lateral rows by sign.
    bool common_route(Name pack, Name name, std::span<double> out) const noexcept {
        // BS.2076-3 §6 permits both cases for the hexadecimal digits.
        constexpr Name prefix = "AP_0001";
        constexpr unsigned layouts[]{0x01, 0x02, 0x03, 0x04, 0x05, 0x07, 0x08, 0x09, 0x0c, 0x0f, 0x10, 0x17};
        if (pack.size() != prefix.size() + 4 || !pack.starts_with(prefix)) return false;
        unsigned id{};
        const auto end = pack.data() + pack.size();
        if (std::from_chars(pack.data() + prefix.size(), end, id, 16).ptr != end ||
            std::ranges::find(layouts, id) == std::end(layouts))
            return false;
        const auto one = [&](Name target, double gain = 1.0) {
            const auto ch = index(target);
            if (!ch) return false;
            out[*ch] = gain;
            return true;
        };
        const auto pair = [&](Name a, Name b, double ga = half, double gb = half) {
            const auto first = index(a), second = index(b);
            if (!first || !second) return false;
            out[*first] = ga;
            out[*second] = gb;
            return true;
        };
        const bool system_h = id == 0x09;
        if (name == "LFE1" || name == "LFE2") {
            if (lfe_) out[*lfe_] = system_h || id == 0x07 ? half : 1.0;
            return true;
        }
        if (name == "U+000" && (pair("U+030", "U-030") || pair("U+045", "U-045"))) return true;
        if (name == "M+000" || name == "U+000" || name == "B+000")
            return one("M+000") || pair("M+030", "M-030");
        if (name == "U+180" || name == "UH+180" || name == "M+180")
            return (name != "M+180" && (pair("U+135", "U-135") || pair("U+110", "U-110"))) ||
                   pair("M+135", "M-135") || pair("M+110", "M-110") || pair("M+030", "M-030", .5, .5);
        if (name == "T+000") {
            // Front and rear pairs independently prefer the upper layer.
            if (!pair("U+045", "U-045", .5, .5) && !pair("U+030", "U-030", .5, .5))
                pair("M+030", "M-030", .5, .5);
            if (!pair("U+135", "U-135", .5, .5) && !pair("U+110", "U-110", .5, .5) &&
                !pair("M+135", "M-135", .5, .5))
                pair("M+110", "M-110", .5, .5);
            return true;
        }
        if (name.size() != 5 || (name[1] != '+' && name[1] != '-')) return false;
        const auto side = [right = name[1] == '-'](Name l, Name r) { return right ? r : l; };
        const Name front = side("M+030", "M-030"), lateral = side("M+090", "M-090");
        const Name surround = side("M+110", "M-110"), rear = side("M+135", "M-135");
        const Name u30 = side("U+030", "U-030"), u45 = side("U+045", "U-045");
        const Name u110 = side("U+110", "U-110"), u135 = side("U+135", "U-135");
        if (name == side("M+060", "M-060"))
            return one(name) || pair(front, surround, std::sqrt(2.0 / 3), std::sqrt(1.0 / 3)) ||
                   pair(front, lateral) || one(front);
        if (name == lateral)
            return one(name) || (system_h && pair(front, surround, std::sqrt(1.0 / 3), std::sqrt(2.0 / 3))) ||
                   pair(front, surround) || one(front, half);
        if (name == u30 || name == u45) return one(u30) || one(u45) || one(front);
        if (name == side("U+090", "U-090"))
            return one(name) || pair(u30, u110) || pair(u45, u135) || one(lateral) ||
                   pair(u30, surround) || pair(front, surround) || one(front, half);
        if (name == u110 || name == u135 || name == surround || name == rear)
            return (name[0] == 'U' && (one(u110) || one(u135))) ||
                   one(surround) || one(rear) || one(front, half);
        return name == side("B+045", "B-045") && one(front);
    }

    CartesianPosition nominal(const AdmDirectSpeaker& speaker) const {
        using enum AdmScreenEdge;
        const auto p = *speaker.cartesian;
        const auto lock = speaker.screen_edge_lock;
        if (!screen_ || (lock.horizontal == none && lock.vertical == none)) return p;
        auto polar = ear::conversion::pointCartToPolar({p.x, p.y, p.z});
        if (lock.horizontal == left) polar.azimuth = screen_->left_azimuth;
        if (lock.horizontal == right) polar.azimuth = screen_->right_azimuth;
        if (lock.vertical == top) polar.elevation = screen_->top_elevation;
        if (lock.vertical == bottom) polar.elevation = screen_->bottom_elevation;
        // §§7.3.3.2, 7.3.4. Compensate the wider upper front pair.
        if (index("U+045")) {
            const double a = adm_interpolate(polar.elevation, {-90, 0, 30, 90}, {30, 30, 20, 30});
            polar.azimuth = adm_interpolate(polar.azimuth, {-180, -30, 30, 180}, {-180, -a, a, 180});
        }
        const auto shifted = ear::conversion::pointPolarToCart(polar);
        return {shifted.X, shifted.Y, shifted.Z};
    }

    // §8.5. Explicit bounds are absolute. Only missing endpoints follow
    // the screen-shifted position. A tie within tolerance invokes the PSP.
    std::optional<std::size_t> closest(const AdmDirectSpeaker& s, CartesianPosition p) const noexcept {
        constexpr double eps = 1e-5;
        const Channel* best = nullptr;
        const Channel* second = nullptr;
        const double scale = std::max({1.0, std::abs(p.x), std::abs(p.y), std::abs(p.z)});
        const CartesianPosition n{p.x / scale, p.y / scale, p.z / scale};
        // Order by (distance² - |p|²) / scale, keeping the speaker
        // differences even when a nominal position is far outside the cube.
        const auto score = [&](const Channel& channel) {
            const auto& v = channel.position;
            return (v.x * v.x + v.y * v.y + v.z * v.z) / scale - 2 * (v.x * n.x + v.y * n.y + v.z * n.z);
        };
        for (const auto& channel : channels_) {
            const auto& v = channel.position;
            if (v.x + eps < s.x_min.value_or(p.x) || v.x - eps > s.x_max.value_or(p.x) ||
                v.y + eps < s.y_min.value_or(p.y) || v.y - eps > s.y_max.value_or(p.y) ||
                v.z + eps < s.z_min.value_or(p.z) || v.z - eps > s.z_max.value_or(p.z))
                continue;
            if (!best || score(channel) < score(*best)) {
                second = best;
                best = &channel;
            } else if (!second || score(channel) < score(*second)) {
                second = &channel;
            }
        }
        if (!best) return {};
        if (second) {
            const auto distance = [&](const Channel& channel) {
                const auto& v = channel.position;
                return std::hypot(v.x / scale - n.x, v.y / scale - n.y, v.z / scale - n.z);
            };
            // d2² - d1² = (d2 - d1)(d2 + d1); compare in distance units.
            if (score(*second) - score(*best) < eps * (distance(*best) + distance(*second))) return {};
        }
        return best->index;
    }

public:
    AllocentricDirectPanner(const ear::Layout& layout, std::optional<AdmScreenEdges> screen) : screen_(screen) {
        channels_.reserve(layout.channels().size());
        for (std::size_t c = 0; c < layout.channels().size(); ++c) {
            const auto& channel = layout.channels()[c];
            if (channel.isLfe()) lfe_ = c;
            else channels_.push_back({c, point_.add(c, channel.name())});
        }
    }

    void gains(const AdmDirectSpeaker& speaker, std::span<double> out) const {
        std::ranges::fill(out, 0.0);
        const auto& labels = speaker.speaker_labels;
        if (speaker.common_pack_id) {
            if (labels.empty()) throw RenderError::unsupported_adm_direct_speaker;
            if (common_route(*speaker.common_pack_id, normalise_speaker_label(labels.front()), out)) return;
        }
        // §§6.3, 8.2. On these layouts every LFE match or fallback
        // resolves to the single LFE1 output, or silence on stereo.
        if (adm_lfe_role(speaker)) {
            if (lfe_) out[*lfe_] = 1;
            return;
        }
        for (const auto& label : labels) {
            if (const auto c = index(normalise_speaker_label(label))) {
                out[*c] = 1;
                return;
            }
        }
        const auto p = nominal(speaker);
        if (const auto c = closest(speaker, p)) out[*c] = 1;
        else point_.gains({p.x, p.y, p.z}, out);
    }
};

} // namespace ooa::detail
