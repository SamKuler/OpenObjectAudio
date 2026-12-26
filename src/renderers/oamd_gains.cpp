// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <ranges>
#include <stdexcept>
#include <tuple>

namespace ooa {
using Role = SpeakerRole;

namespace oamd_render {
using Error = OamdRenderError;
using Label = OamdSpeaker;

std::optional<Target> qualify(SpeakerLayout layout) {
    using Layout = OamdLayout;
    constexpr struct {
        Layout preset;
        unsigned mid, top;
    } presets[]{
        {Layout::stereo, 0, 0},
        {Layout::surround_5_1, 2, 0},
        {Layout::surround_7_1, 4, 0},
        {Layout::surround_5_1_2_top_side, 2, 2},
        {Layout::surround_5_1_4, 2, 4},
        {Layout::surround_7_1_2_top_side, 4, 2},
        {Layout::surround_7_1_4, 4, 4},
        // Room subsets of the 22.2 speakers with optional wides and top sides.
        {Layout::surround_7_1_6, 4, 6},
        {Layout::surround_9_1_4, 6, 4},
        {Layout::surround_9_1_6, 6, 6},
        {Layout::surround_9_1, 6, 0},
        {Layout::surround_9_1_2_top_side, 6, 2},
        {Layout::surround_5_1_6, 2, 6},
        {Layout::surround_5_1_2_top_front, 2, 2},
    };
    for (auto [preset, mid, top] : presets) {
        if (!make_channel_permutation(make_oamd_layout(preset), layout)) continue;
        return Target{std::move(layout), {}, mid, top, OamdRenderer::profile, {}};
    }
    return {};
}

namespace {
bool uses_ooa_room_controls(const Target& target) {
    return target.polar || target.profile == OamdRenderProfile::ooa_room_v1 || uses_isf_reference(target.profile);
}

constexpr double half_pi = std::numbers::pi / 2;
constexpr double clamp01(double x) { return std::clamp(x, 0.0, 1.0); }

} // namespace

// S448 Annex A maps a qualified physical speaker identity to a panner coordinate.
XYZ coordinate(Role role) {
    switch (role) {
    case Role::front_left: return {0, 0, 0};
    case Role::front_right: return {1, 0, 0};
    case Role::centre: return {.5, 0, 0};
    case Role::surround_left:
    case Role::side_left: return {0, .5, 0};
    case Role::surround_right:
    case Role::side_right: return {1, .5, 0};
    case Role::rear_left: return {0, 1, 0};
    case Role::rear_right: return {1, 1, 0};
    case Role::top_front_left: return {.25, .25, 1};
    case Role::top_front_right: return {.75, .25, 1};
    case Role::top_side_left: return {.25, .5, 1};
    case Role::top_side_right: return {.75, .5, 1};
    case Role::top_rear_left: return {.25, .75, 1};
    case Role::top_rear_right: return {.75, .75, 1};
    // Table A.9 (22.2) panner targets.
    case Role::wide_left: return {0, .2929, 0};
    case Role::wide_right: return {1, .2929, 0};
    default: throw std::logic_error("unqualified panner target");
    }
}

namespace {
bool included(Role role, OamdZones zones) {
    if (role == Role::lfe) return false;
    if (coordinate(role)[2] == 1) return zones.elevation;
    const bool screen = role == Role::front_left || role == Role::front_right || role == Role::centre;
    const bool surround = role == Role::surround_left || role == Role::surround_right ||
                          role == Role::side_left || role == Role::side_right;
    // S420 Table A.7: wide speakers belong to the side zone only.
    const bool wide = role == Role::wide_left || role == Role::wide_right;
    const bool side = role == Role::side_left || role == Role::side_right || wide;
    const bool back = !screen && !side;
    switch (zones.horizontal) {
    case OamdHorizontalZone::all: return true;
    case OamdHorizontalZone::exclude_back: return !back;
    case OamdHorizontalZone::exclude_side: return !side;
    case OamdHorizontalZone::centre_and_back_only: return role == Role::centre || back;
    case OamdHorizontalZone::screen_only: return screen;
    case OamdHorizontalZone::surround_only: return surround;
    }
    return false;
}

} // namespace

PannerSpeakers panner_speakers(const Target& target, OamdZones zones) {
    PannerSpeakers speakers;
    for (std::size_t ch = 0; ch < target.layout.size(); ++ch) {
        const auto role = target.layout[ch].role;
        if (included(role, zones)) {
            speakers.positions.push_back(coordinate(role));
            speakers.channels.push_back(ch);
        }
    }
    return speakers;
}

namespace {
XYZ snap_to(const Targets& speakers, const XYZ& position) {
    // S448 §5.1.4 coordinate order, applied to the S420 eligible actual speakers.
    const auto rank = [&](const XYZ& q) {
        const double x = q[0] - position[0], y = q[1] - position[1], z = q[2] - position[2];
        return std::tuple{x * x / 16 + 4 * y * y + 32 * z * z, q != XYZ{.5, 0, 0}, -q[2], -q[1], q[0]};
    };
    return *std::ranges::min_element(speakers, {}, rank);
}

// S448 §5.2.2. Bracket X on each (Y,Z) row, Y on each Z plane, and Z globally.
Gains axis_gains(const Targets& speakers, unsigned axis, double value) {
    Gains gains;
    for (const XYZ& speaker : speakers) {
        double lower = -std::numeric_limits<double>::infinity(), upper = -lower;
        for (const XYZ& other : speakers) {
            if ((axis < 2 && speaker[2] != other[2]) || (axis == 0 && speaker[1] != other[1])) continue;
            if (other[axis] <= value) lower = std::max(lower, other[axis]);
            if (other[axis] >= value) upper = std::min(upper, other[axis]);
        }
        double gain = 0;
        if (speaker[axis] == lower || speaker[axis] == upper) {
            gain = 1;
            if (std::isfinite(lower) && std::isfinite(upper) && lower < upper) {
                const double angle = half_pi * (value - lower) / (upper - lower);
                gain = speaker[axis] == lower ? std::cos(angle) : std::sin(angle);
            }
        }
        gains.push_back(gain);
    }
    return gains;
}

} // namespace

Gains point_gains(const Targets& speakers, const XYZ& position) {
    auto result = axis_gains(speakers, 0, position[0]);
    for (unsigned axis = 1; axis != 3; ++axis) {
        const auto axis_gain = axis_gains(speakers, axis, position[axis]);
        for (std::size_t j = 0; j < result.size(); ++j) result[j] *= axis_gain[j];
    }
    return result;
}

namespace {
void normalize(Gains& gains) {
    double energy{};
    for (double x : gains) energy += x * x;
    const auto scale = std::max(1e-5, std::sqrt(energy));
    for (double& x : gains) x /= scale;
}

double scale_size(double v) {
    if (v < 1e-5) return 0;
    if (v <= .2) return 1.5 * v;
    if (v <= .5) return (7 * v) / 3 - 1. / 6;
    if (v <= .75) return 3.2 * v - .6;
    return 4 * v - 1.2;
}

// S448 §5.2.3 P7–P14. The separable grid accumulates the volume and its six
// faces in three one-dimensional integrations (40 x 40 x 20, no lower layer).
Gains extent_gains(const Targets& speakers, XYZ position, XYZ sizes) {
    constexpr std::array<int, 3> grid{40, 40, 20};
    for (double& v : sizes) v = scale_size(v);
    auto sorted = sizes;
    std::ranges::sort(sorted, std::greater<>{});
    const double effective = (6 * sorted[0] + 2 * sorted[1] + sorted[2]) / 9;
    const double power = 6 - 4 * std::max(0., effective - .5) / 2.3;
    const Gains point = point_gains(speakers, position);
    position[2] = std::max(0., position[2]);
    const auto n = speakers.size();
    std::array<Gains, 3> sums, edges;
    double fade = 1;
    for (unsigned d = 0; d < 3; ++d) {
        const double width = std::max(sizes[d], 2. / (grid[d] - 1));
        fade *= std::min(1., std::min(position[d], 1 - position[d]) / std::max(.2, width));
        sums[d].resize(n);
        edges[d].resize(n);
        for (int k = 0; k < grid[d]; ++k) {
            const double u = double(k) / (grid[d] - 1);
            const auto gains = axis_gains(speakers, d, u);
            const double weight = std::pow(10., -std::pow(1.5 * (u - position[d]) / width, 4));
            for (std::size_t j = 0; j < n; ++j) {
                const double v = std::pow(gains[j] * weight, power);
                sums[d][j] += v;
                if (k == 0 || k == grid[d] - 1) edges[d][j] += v;
            }
        }
    }
    Gains inside(n), boundary(n), combined(n);
    for (std::size_t j = 0; j < n; ++j) {
        inside[j] = std::pow(sums[0][j] * sums[1][j] * sums[2][j], 1 / power);
        for (unsigned d = 0; d < 3; ++d)
            boundary[j] += edges[d][j] * sums[(d + 1) % 3][j] * sums[(d + 2) % 3][j];
    }
    normalize(inside);
    normalize(boundary);
    for (std::size_t j = 0; j < n; ++j) combined[j] = std::pow(boundary[j] + fade * inside[j], 1 / power);
    normalize(combined);
    const double angle = half_pi * std::min(1., effective / .2);
    for (std::size_t j = 0; j < n; ++j)
        combined[j] = std::cos(angle) * point[j] + std::sin(angle) * combined[j];
    normalize(combined);
    return combined;
}

Gains panner(const Targets& speakers, XYZ position, const XYZ& size, double divergence) {
    if (divergence > 0) {
        const double offset = std::min({divergence / 2, position[0], 1 - position[0]});
        position[0] -= offset;
        auto gains = point_gains(speakers, position);
        position[0] += 2 * offset;
        const auto other = point_gains(speakers, position);
        for (std::size_t j = 0; j < gains.size(); ++j) gains[j] += other[j];
        normalize(gains);
        return gains;
    }
    return size == XYZ{} ? point_gains(speakers, position) : extent_gains(speakers, position, size);
}

} // namespace

double trim_db(const OamdTrimConfig& trim, const Target& target, const XYZ& position) {
    const auto [x, y, z] = position;
    if (trim.mode == OamdTrimMode::disabled) return 0;
    if (trim.mode == OamdTrimMode::custom) {
        const double centre = 1 - clamp01((std::max({std::abs(x - .5), y, std::abs(z)}) - .05) / .1);
        const double surround = trim.surround_db.value_or(0), height = trim.height_db.value_or(0);
        const double surround_weight = std::min(2 * y, 1.), height_weight = std::abs(z);
        const double centre_db = target.mid == 0 ? centre * trim.centre_db.value_or(0) : 0;
        if (uses_ooa_room_controls(target))
            return centre_db + std::max(surround * surround_weight + height * height_weight,
                                        std::min(surround, height));
        return centre_db + surround * surround_weight + height * height_weight;
    }
    // S448 Pseudocode 16.
    const double limit =
        std::min(0., -4.5 + 3 * std::min(1., target.mid / 4.) + 1.5 * std::min(1., target.top / 4.));
    return limit * clamp01(clamp01(y / .6) + clamp01((std::abs(z) - .2) / .8));
}

static double warped_y(double y, bool warp) { return warp ? std::min(1., 2 * y) : y; }

// Listener and top/bottom balance converge on the front or rear wall after warp.
double controlled_y(double y, bool warp, double balance) {
    return (1 - std::abs(balance)) * warped_y(y, warp) + std::max(balance, 0.);
}

namespace {
double room_y(const XYZ& position, bool warp, const OamdTrimConfig& trim) {
    const double balance = std::lerp(trim.balance_listener.value_or(0.), trim.balance_top_bottom.value_or(0.),
                                     std::abs(position[2]));
    return controlled_y(position[1], warp, balance);
}

// S420 Table B.10, transformed from ADM into native room coordinates.
// Source label positions differ from the S448 Annex A target coordinates.
std::optional<XYZ> bed_position(Label label) {
    constexpr double wide_y = (1. - .677419) / 2;
    switch (label) {
    case Label::left: return XYZ{0, 0, 0};
    case Label::right: return XYZ{1, 0, 0};
    case Label::centre: return XYZ{.5, 0, 0};
    case Label::left_surround: return XYZ{0, .5, 0};
    case Label::right_surround: return XYZ{1, .5, 0};
    case Label::left_back: return XYZ{0, 1, 0};
    case Label::right_back: return XYZ{1, 1, 0};
    case Label::top_front_left: return XYZ{0, 0, 1};
    case Label::top_front_right: return XYZ{1, 0, 1};
    case Label::top_side_left: return XYZ{0, .5, 1};
    case Label::top_side_right: return XYZ{1, .5, 1};
    case Label::top_back_left: return XYZ{0, 1, 1};
    case Label::top_back_right: return XYZ{1, 1, 1};
    case Label::left_wide: return XYZ{0, wide_y, 0};
    case Label::right_wide: return XYZ{1, wide_y, 0};
    default: return {};
    }
}

} // namespace

// S448 Table 6. For Ls/Rs the input bed's Lb/Rb pair controls the fold-down gain.
Gains bed_gains(const Target& target, const OamdBedSlot& bed, std::span<const OamdSlot> slots) {
    const auto has = [&](Label label) {
        return std::ranges::find(slots, OamdSlot{OamdBedSlot{bed.instance, label}}) != slots.end();
    };
    constexpr double m = std::numbers::sqrt2 / 2;
    const double g = has(Label::left_back) && has(Label::right_back) ? m : 1;
    Gains gains(target.layout.size());
    const auto send = [&](Role role, double gain) {
        const auto it = std::ranges::find(target.layout, role, &Speaker::role);
        if (it != target.layout.end()) gains[it - target.layout.begin()] = gain;
    };
    const auto label = bed.speaker;
    const bool left = label == Label::left || label == Label::left_surround || label == Label::left_back ||
                      label == Label::left_wide || label == Label::top_front_left ||
                      label == Label::top_side_left || label == Label::top_back_left;
    const auto front = left ? Role::front_left : Role::front_right;
    const auto surround = target.mid >= 4 ? (left ? Role::side_left : Role::side_right)
                                          : (left ? Role::surround_left : Role::surround_right);
    const auto rear = left ? Role::rear_left : Role::rear_right;
    const auto top_front = left ? Role::top_front_left : Role::top_front_right;
    const auto top_rear = left ? Role::top_rear_left : Role::top_rear_right;
    const auto top_side = left ? Role::top_side_left : Role::top_side_right;
    switch (label) {
    case Label::left:
    case Label::right: send(front, 1); break;
    case Label::centre:
        if (target.mid)
            send(Role::centre, 1);
        else {
            send(Role::front_left, m);
            send(Role::front_right, m);
        }
        break;
    case Label::lfe:
    case Label::lfe2: send(Role::lfe, 1); break;
    case Label::left_surround:
    case Label::right_surround:
        if (!target.mid)
            send(front, g * m);
        else
            send(surround, target.mid >= 4 ? 1 : g);
        break;
    case Label::left_back:
    case Label::right_back:
        if (!target.mid)
            send(front, .5);
        else if (target.mid >= 4)
            send(rear, 1);
        else
            send(surround, m);
        break;
    case Label::left_wide:
    case Label::right_wide:
        // Configuration 7 (22.2) routes Lw/Rw to their own speakers.
        if (target.mid == 6)
            send(left ? Role::wide_left : Role::wide_right, 1);
        else
            send(front, target.mid ? m : .5);
        break;
    default: {
        const bool side = label == Label::top_side_left || label == Label::top_side_right;
        const bool forward = label == Label::top_front_left || label == Label::top_front_right;
        const auto source = side ? top_side : forward ? top_front : top_rear;
        if (!target.mid)
            send(front, .5);
        else if (!target.top)
            send(surround, m);
        else if (target.top == 2) {
            // A single upper pair can be U±030 or U±090. Only a
            // matching source label reaches the pair at unity.
            const auto pair = std::ranges::find(target.layout, top_front, &Speaker::role) != target.layout.end()
                                  ? top_front : top_side;
            send(pair, source == pair ? 1 : m);
        } else if (target.top == 4 && side) {
            send(top_front, m);
            send(top_rear, m);
        } else
            send(source, 1);
    }
    }
    return gains;
}

namespace {
Error unavailable(OamdOrigin origin, OamdRenderDiagnostic& diagnostic) {
    diagnostic.property_origin = origin;
    return origin == OamdOrigin::reserved ? Error::reserved_metadata : Error::missing_metadata;
}

void apply_bed_controls(const Target& target, XYZ position, const OamdTrimConfig& trim, bool warp, Gains& row) {
    const double y = room_y(position, warp, trim);
    const double delta = y - position[1];
    if (delta != 0.) {
        const auto [speakers, channels] = panner_speakers(target, {OamdHorizontalZone::all, true});
        Gains energy(row.size());
        for (std::size_t i = 0; i < speakers.size(); ++i) {
            const double send = row[channels[i]];
            if (send == 0.) continue;
            auto translated = speakers[i];
            translated[1] = clamp01(translated[1] + delta);
            const auto weights = point_gains(speakers, translated);
            for (std::size_t j = 0; j < weights.size(); ++j) {
                const double gain = send * weights[j];
                energy[channels[j]] += gain * gain;
            }
        }
        std::ranges::transform(energy, row.begin(), [](double e) { return std::sqrt(e); });
    }
    position[1] = y;
    const double gain = std::pow(10., trim_db(trim, target, position) / 20);
    for (auto& value : row) value *= gain;
}

Error dynamic_gains(const Target& target, const std::optional<OamdTargetScreen>& screen,
                    const OamdObjectState& state, const OamdSlot& slot, const OamdTrimConfig& trim, bool warp,
                    Gains& result, OamdRenderDiagnostic& diagnostic) {
    const auto anchor = resolve_oamd_anchor(slot, state.position, state.screen);
    OamdRoomPoint room;
    if (const auto* failure = std::get_if<OamdCoordinateFailure>(&anchor)) {
        return failure->origin ? unavailable(*failure->origin, diagnostic) : Error::undefined_position;
    } else if (const auto* screen_anchor = std::get_if<OamdScreenAnchor>(&anchor)) {
        const auto resolved = resolve_oamd_screen(*screen_anchor, screen);
        if (const auto* issue = std::get_if<OamdCoordinateFailure>(&resolved)) {
            return issue->issue == OamdCoordinateIssue::target_screen_required ? Error::missing_screen
                                                                               : Error::undefined_position;
        }
        room = std::get<OamdRoomPoint>(resolved);
    } else if (const auto* ray = std::get_if<OamdInfiniteRay>(&anchor)) {
        room = ray->boundary;
    } else {
        room = std::get<OamdRoomPoint>(anchor);
    }
    if (!std::isfinite(room.x) || !std::isfinite(room.y) || !std::isfinite(room.z))
        return Error::numeric_overflow;
    // Saturate along the centre-to-source ray, preserving its direction. This
    // bounded panner has no radial attenuation. Warp uses the rear-wall limit.
    const double half_radius =
        std::max({std::abs(room.x - .5), std::abs(room.y - .5), std::abs(room.z) / 2, .5});
    const double scale = .5 / half_radius;
    XYZ position{.5 + (room.x - .5) * scale, .5 + (room.y - .5) * scale, room.z * scale};
    const bool room_controls = uses_ooa_room_controls(target);
    position[1] = room_controls ? room_y(position, warp, trim) : warped_y(position[1], warp);
    const auto controlled = position;
    if (!state.zones.value) return unavailable(state.zones.origin, diagnostic);
    if (!state.snap.value) return unavailable(state.snap.origin, diagnostic);
    const auto zones = *state.zones.value;
    if (!zones.elevation) {
        // The polar target may have lower speakers. Excluding the upper
        // zone must not move a source below the listener to the middle.
        if (target.polar) position[2] = std::min(0., position[2]);
        else if (target.top) position[2] = 0;
    }
    const bool snap = *state.snap.value;
    if (!snap) {
        if (!state.divergence.value) return unavailable(state.divergence.origin, diagnostic);
        if (!state.size.value && *state.divergence.value == 0)
            return unavailable(state.size.origin, diagnostic);
    }
    const auto size = state.size.value.value_or(XYZ{});
    const auto divergence = state.divergence.value.value_or(0.);
    if (target.polar) {
        result = polar_gains(target, position, zones, snap, size, divergence);
        if (result.empty()) return Error::empty_zone;
    } else {
        const auto [speakers, channels] = panner_speakers(target, zones);
        if (speakers.empty()) return Error::empty_zone;
        if (snap) position = snap_to(speakers, position);
        const auto gains = snap ? point_gains(speakers, position) : panner(speakers, position, size, divergence);
        result.assign(target.layout.size(), 0);
        for (std::size_t i = 0; i < channels.size(); ++i) result[channels[i]] = gains[i];
    }
    const double trim_gain = std::pow(10., trim_db(trim, target, room_controls ? controlled : position) / 20);
    for (auto& value : result) value *= trim_gain;
    return Error::none;
}
} // namespace

const OamdTrim* controls_of(const OamdFrame& native) {
    for (const auto& el : native.elements) {
        if (el.alternate_id) continue;
        if (const auto* trim = std::get_if<OamdTrim>(&el.data)) return trim;
    }
    return nullptr;
}

namespace {
OamdTrimConfig select_trim(const OamdTrim* trim, const Target& target, std::size_t slot) {
    OamdTrimConfig result{};
    if (trim) {
        if (!trim->disable_for_object.empty() && trim->disable_for_object[slot]) {
            result.mode = OamdTrimMode::disabled;
        } else if (trim->mode == OamdTrimMode::custom) {
            // S448 Table 7: rows num_mid 0, 2 or 3, at least 4; columns num_top 0, 2, more than 2.
            const unsigned row = target.mid == 0 ? 0 : target.mid < 4 ? 1 : 2;
            const unsigned column = target.top == 0 ? 0 : target.top <= 2 ? 1 : 2;
            result = trim->configs[row + 3 * column];
        } else
            result.mode = trim->mode;
    }
    return result;
}
} // namespace

std::pair<Error, std::optional<Target>> setup(OamdRenderConfig& config) {
    if (!OamdRenderer::supports_profile(config.profile)) return {Error::unsupported_profile, {}};
    if (config.sample_rate == 0) return {Error::invalid_sample_rate, {}};
    std::optional<Target> target;
    if (config.profile == OamdRenderProfile::ooa_polar_v1) {
        target.emplace().layout = std::move(config.target);
    } else {
        target = qualify(std::move(config.target));
    }
    if (!target) return {Error::invalid_layout, {}};
    target->profile = config.profile;
    if (config.screen) {
        const auto& s = *config.screen;
        if (!(s.width > 0 && s.height > 0) || !std::isfinite(s.bottom_left.x) ||
            !std::isfinite(s.bottom_left.y) || !std::isfinite(s.bottom_left.z) ||
            !std::isfinite(s.bottom_left.x + s.width) || !std::isfinite(s.bottom_left.z + s.height))
            return {Error::invalid_screen, {}};
    }
    const auto prepare = config.profile == OamdRenderProfile::ooa_polar_v1 ? prepare_polar : prepare_isf;
    if (const auto error = prepare(*target, config.isf_matrices); error != Error::none)
        return {error, {}};
    return {Error::none, std::move(target)};
}

Error check_source(const OamdFrame& native, OamdRenderDiagnostic& diagnostic) {
    bool has_update = false, has_trim = false;
    for (std::size_t i = 0; i < native.elements.size(); ++i) {
        const auto& el = native.elements[i];
        if (el.alternate_id) continue; // The bound presentation selects default element IDs.
        diagnostic.element_index = i;
        if (const auto* obj = std::get_if<OamdObjects>(&el.data)) {
            has_update |= !obj->updates.empty();
            if (obj->reserved.value_or(0)) return Error::reserved_metadata;
        } else if (const auto* trim = std::get_if<OamdTrim>(&el.data)) {
            if (has_trim) return Error::ambiguous_frame_controls;
            has_trim = true;
            if ((trim->mode == OamdTrimMode::custom && trim->configs.size() != 9) ||
                (!trim->disable_for_object.empty() &&
                 trim->disable_for_object.size() != native.program.slots.size()))
                return Error::invalid_bound_frame;
            if (trim->reserved || trim->mode == OamdTrimMode::reserved || trim->warp_mode > 3)
                return Error::reserved_metadata;
        } else if (!std::holds_alternative<OamdExtension>(el.data)) {
            return Error::unsupported_element;
        }
    }
    diagnostic.element_index.reset();
    for (const auto& issue : native.issues) {
        // These decoded properties carry a per-update origin and are checked at
        // the consumer of the value. A disabled tool needs no predecessor.
        if (issue.issue == OamdIssue::missing_predecessor || issue.issue == OamdIssue::reserved_divergence ||
            issue.issue == OamdIssue::reserved_zone || issue.issue == OamdIssue::reserved_size ||
            issue.issue == OamdIssue::reserved_alternate)
            continue;
        // TS 103 420 Table 32 reserves 1X. Preserve the code and use the unwarped position.
        if (issue.issue == OamdIssue::reserved_warp) continue;
        // The element scan already distinguished default from alternate elements.
        if (issue.issue == OamdIssue::unknown_element) continue;
        diagnostic.native_issue = issue;
        return Error::reserved_metadata;
    }
    if (has_trim && !has_update) return Error::ambiguous_frame_controls;
    return Error::none;
}

Error calculate(const Target& target, const std::optional<OamdTargetScreen>& screen,
                const OamdFrame& native, const OamdUpdate& update, const OamdFrame& control_frame,
                Matrix& gains, OamdRenderDiagnostic& diagnostic) {
    const auto* controls = controls_of(control_frame);
    // The OOA native profiles apply warp to 5.1.X only.
    const bool warp = target.mid == 2 && controls && controls->warp_mode == 1;
    const bool room_controls = uses_ooa_room_controls(target);
    const auto& objects = update.objects;
    gains.assign(objects.size(), std::vector<float>(target.layout.size()));
    for (std::size_t i = 0; i < objects.size(); ++i) {
        diagnostic.slot_index = i;
        const auto& state = objects[i];
        if (!state.active) continue;
        if (state.additional_table_data.bit_count) return Error::unsupported_element;
        if (!state.gain_db.value) return unavailable(state.gain_db.origin, diagnostic);
        const auto selected = select_trim(controls, target, i);
        if (!room_controls && (selected.balance_listener || selected.balance_top_bottom))
            return Error::unsupported_balance;
        const auto& slot = native.program.slots[i];
        Gains row;
        if (const auto* bed = std::get_if<OamdBedSlot>(&slot)) {
            const bool lfe = bed->speaker == Label::lfe || bed->speaker == Label::lfe2;
            if (warp && !room_controls && !lfe) return Error::unsupported_warp;
            if (target.polar) {
                if (lfe) {
                    row = polar_bed(target, bed->speaker, 0);
                } else {
                    auto p = bed_position(bed->speaker);
                    if (!p) return Error::invalid_bound_frame;
                    const double y = room_y(*p, warp, selected);
                    row = polar_bed(target, bed->speaker, y - (*p)[1]);
                    (*p)[1] = y;
                    const double trim = std::pow(10., trim_db(selected, target, *p) / 20);
                    for (auto& v : row) v *= trim;
                }
            } else {
                row = bed_gains(target, *bed, native.program.slots);
                if (room_controls && !lfe) {
                    const auto position = bed_position(bed->speaker);
                    if (!position) return Error::invalid_bound_frame;
                    apply_bed_controls(target, *position, selected, warp, row);
                }
            }
        } else if (const auto* isf = std::get_if<OamdIsfSlot>(&slot)) {
            const auto calculate_isf = target.polar ? polar_isf : isf_control_row;
            if (const auto error = calculate_isf(target, *isf, selected, warp, row); error != Error::none)
                return error;
        } else if (const auto err =
                       dynamic_gains(target, screen, state, slot, selected, warp, row, diagnostic);
                   err != Error::none) {
            return err;
        }
        const double gain = std::pow(10., *state.gain_db.value / 20);
        for (std::size_t ch = 0; ch < row.size(); ++ch) {
            const double value = row[ch] * gain;
            if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
                return Error::numeric_overflow;
            gains[i][ch] = static_cast<float>(value);
        }
    }
    return Error::none;
}
} // namespace oamd_render
} // namespace ooa
