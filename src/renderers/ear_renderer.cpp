// SPDX-License-Identifier: Apache-2.0
#include "ooa/renderer.hpp"
#include "../adm_screen.hpp"
#include "../sample_interpolation.hpp"

#include <ear/bs2051.hpp>
#include <ear/conversion.hpp>
#include <ear/decorrelate.hpp>
#include <ear/dsp/gain_interpolator.hpp>
#include <ear/exceptions.hpp>
#include <ear/gain_calculators.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <numbers>
#include <tuple>
#include <string_view>
#include <utility>

namespace ooa {
namespace {

using Gains = std::vector<float>;
using Planes = std::vector<std::vector<float>>;
using SampleIndex = ear::dsp::SampleIndex;

// All integer sample offsets in a window are exactly representable by the
// float interpolator, and its signed long subtraction fits even on LLP64.
constexpr std::uint32_t window_size = 1u << 24;

std::string_view ear_label(SpeakerRole role) noexcept {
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
    case top_front_left: return "U+030";
    case top_front_right: return "U-030";
    case top_side_left: return "U+090";
    case top_side_right: return "U-090";
    case top_rear_left: return "U+110";
    case top_rear_right: return "U-110";
    case wide_left: return "M+060";
    case wide_right: return "M-060";
    default: return {};
    }
}

// Keep libear's channel order: its BS.2051 triangulations use canonical
// indices. Map to the host order only when accumulating the output.
struct PannerLayout {
    ear::Layout layout;
    std::vector<std::size_t> target_indices;
};

// A target is matched to a BS.2051 layout, or to a base layout extended with
// channels of 9+10+3, by speaker identity. The labels of top front and top
// rear speakers depend on the layout: System D names them U±030 and U±110,
// System J (4+7+0, the 7.1.4 geometry) U±045 and U±135, whose ranges include
// the ±30 and ±135 degree positions of the 7.1.4 and 9.1.6 targets.
struct PannerProfile {
    const char* name;
    const char* base;
    std::array<const char*, 4> upper; // Channels taken from 9+10+3; null entries end the list.
    bool system_j_tops;
};

std::string_view profile_label(const PannerProfile& profile, SpeakerRole role) noexcept {
    if (profile.system_j_tops) {
        switch (role) {
        case SpeakerRole::top_front_left: return "U+045";
        case SpeakerRole::top_front_right: return "U-045";
        case SpeakerRole::top_rear_left: return "U+135";
        case SpeakerRole::top_rear_right: return "U-135";
        default: break;
        }
    }
    return ear_label(role);
}

std::optional<PannerLayout> panner_layout(const SpeakerLayout& target) {
    static const PannerProfile profiles[] = {
        {"0+2+0", "0+2+0", {}, false},
        {"0+5+0", "0+5+0", {}, false},
        {"2+5+0", "2+5+0", {}, false},
        {"0+7+0", "0+7+0", {}, false},
        {"4+5+0", "4+5+0", {}, false},
        {"ooa-512-side", "0+5+0", {"U+090", "U-090"}, false},
        {"ooa-712-side", "0+7+0", {"U+090", "U-090"}, false},
        {"4+7+0", "4+7+0", {}, true},
        // 9.1.6: 7.1.4 with front wide and top side pairs at M±060 and U±090.
        {"ooa-916", "4+7+0", {"M+060", "M-060", "U+090", "U-090"}, true},
    };
    for (const auto& profile : profiles) {
        auto layout = ear::getLayout(profile.base);
        if (profile.upper[0]) {
            auto upper = ear::getLayout("9+10+3");
            layout.name(profile.name);
            for (const auto* name : profile.upper)
                if (name) layout.channels().push_back(upper.channelWithName(name));
        }
        if (layout.channels().size() != target.size()) continue;
        std::vector<std::size_t> indices;
        for (auto& channel : layout.channels()) {
            auto found = std::find_if(target.begin(), target.end(), [&](const Speaker& speaker) {
                return profile_label(profile, speaker.role) == channel.name();
            });
            if (found == target.end()) break;
            indices.push_back(static_cast<std::size_t>(found - target.begin()));
            if (!channel.isLfe()) {
                // The direct panner consumes direction. Speaker distance is
                // preserved in the output descriptor for host calibration.
                channel.polarPosition({found->position->azimuth, found->position->elevation, 1.0});
            }
        }
        if (indices.size() != target.size()) continue;
        bool valid = true;
        layout.checkPositions([&](const std::string&) { valid = false; });
        if (valid) return PannerLayout{std::move(layout), std::move(indices)};
        return std::nullopt;
    }
    return std::nullopt;
}

struct ObjectBuffer {
    explicit ObjectBuffer(std::size_t channels, std::size_t samples)
        : planes(channels, std::vector<float>(samples)), pointers(channels) {}
    Planes planes;
    std::vector<float*> pointers;

    void apply(const float* input, std::size_t offset, std::size_t count, const Gains& first,
               const Gains& last, SampleIndex phase = 0, SampleIndex duration = 0) {
        using Dsp = ear::dsp::LinearInterpVector;
        while (count) {
            auto chunk = static_cast<SampleIndex>(std::min<std::size_t>(count, window_size));
            for (std::size_t c = 0; c < planes.size(); ++c) pointers[c] = planes[c].data() + offset;
            auto in = input + offset;
            if (duration == 0) {
                Dsp::apply_constant(&in, pointers.data(), 0, chunk, last);
            } else {
                Dsp::apply_interp(&in, pointers.data(), 0, chunk, phase, 0, duration, first, last);
                phase += chunk;
            }
            offset += chunk;
            count -= chunk;
        }
    }

    template <class State>
    void apply_fractional(const float* input, const AdmRamp<State>& ramp,
                          std::int64_t origin, std::int64_t sample, std::int64_t stop,
                          const Gains& first, const Gains& last) {
        for (; sample < stop; ++sample) {
            const auto [from_begin, to_end] = detail::adm_ramp_distances(ramp, sample);
            // Use the shorter distance directly so very small gains survive
            // even when the phase measured from the other endpoint rounds to 1.
            const bool nearer_end = to_end < from_begin;
            const auto& from = nearer_end ? last : first;
            const auto& to = nearer_end ? first : last;
            const auto fraction = std::min(from_begin, to_end) / (from_begin + to_end);
            const auto offset = static_cast<std::size_t>(sample - origin);
            for (std::size_t c = 0; c < planes.size(); ++c) {
                const auto gain = std::lerp(static_cast<double>(from[c]),
                                            static_cast<double>(to[c]), fraction);
                planes[c][offset] = input[offset] * static_cast<float>(gain);
            }
        }
    }
};

void mix(const std::vector<float>& signal, std::vector<float>& out, float gain = 1.0f) {
    for (std::size_t i = 0; i < signal.size(); ++i) out[i] += signal[i] * gain;
}

bool finite_pcm(const Planes& planes) {
    return std::all_of(planes.begin(), planes.end(), [](const auto& plane) {
        return std::all_of(plane.begin(), plane.end(), [](float x) { return std::isfinite(x); });
    });
}

// Channels route by role. IAMF gains, summed in dB, scale every channel.
void render_bed(const DirectSpeakers& bed, const SceneFrame& frame, RenderedAudio& out) {
    std::vector<float> gain;
    if (!bed.iamf_gains.empty()) {
        gain.resize(out.info.sample_count);
        for (std::uint32_t n = 0; n < out.info.sample_count; ++n) {
            double db = 0.0;
            for (const auto& track : bed.iamf_gains) db += iamf_gain_db_at(track, out.info.start_sample + n);
            gain[n] = static_cast<float>(std::pow(10.0, db / 20.0));
        }
    }
    for (std::size_t i = 0; i < bed.layout.size(); ++i) {
        const auto role = bed.playback_role(i);
        auto target = std::find_if(out.layout.begin(), out.layout.end(), [&](const Speaker& speaker) {
            return role == speaker.role && bed.layout[i].custom_id == speaker.custom_id;
        });
        if (target == out.layout.end()) throw RenderError::missing_speaker;
        const auto& signal = frame.plane(bed.signals[i])->samples;
        auto& plane = out.planes[target - out.layout.begin()];
        if (gain.empty()) {
            mix(signal, plane);
        } else {
            for (std::size_t n = 0; n < signal.size(); ++n) plane[n] += signal[n] * gain[n];
        }
    }
}

void gains_at(const Gains& first, const Gains& last, std::uint64_t phase,
              std::uint64_t duration, Gains& out) {
    // Subtract in integer samples before converting to double, including
    // near the end of a ramp spanning more than 2^53 samples.
    const bool nearer_end = phase > duration / 2;
    const auto& from = nearer_end ? last : first;
    const auto& to = nearer_end ? first : last;
    const auto distance = nearer_end ? duration - phase : phase;
    const auto fraction = static_cast<double>(distance) / static_cast<double>(duration);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<float>(std::lerp(static_cast<double>(from[i]),
                                              static_cast<double>(to[i]), fraction));
}

} // namespace

// Whether angle x lies in the range running anticlockwise from start to end,
// within tol degrees (BS.2127; a range of a full turn holds every angle).
static bool inside_angle_range(double x, double start, double end, double tol) {
    const auto azimuth = [](double degrees) {
        const double wrapped = std::remainder(degrees, 360.0);
        return wrapped == 180.0 ? -180.0 : wrapped;
    };
    // Reduce the endpoints separately: even finite endpoints can overflow on subtraction.
    const double first = azimuth(start), last = azimuth(end);
    if (first == last && end > start) return true; // A positive whole number of turns.
    const double width = last < first ? (last + 360.0) - first : last - first;
    const double offset = std::remainder(x - first, 360.0);
    return (offset < -tol ? offset + 360.0 : offset) <= width + tol;
}

// Unit vector in the BS.2127 convention: azimuth left, elevation up, y front.
static std::array<double, 3> unit_vector(double azimuth, double elevation, double distance = 1.0) {
    const double a = azimuth * std::numbers::pi / 180.0, e = elevation * std::numbers::pi / 180.0;
    return {-std::sin(a) * std::cos(e) * distance, std::cos(a) * std::cos(e) * distance,
            std::sin(e) * distance};
}

static double separation(const std::array<double, 3>& a, const std::array<double, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

struct EarRenderer::ObjectPanner {
    // A directional loudspeaker of the panner layout, by index into its gains.
    struct Loudspeaker {
        std::size_t channel;
        double azimuth, elevation; // Real position.
        std::array<double, 3> position;
    };

    ObjectPanner(const ear::Layout& layout, std::vector<std::size_t> target_indices,
                 std::optional<detail::AdmScreenEdges> screen_edges)
        : calculator(layout), targets(std::move(target_indices)),
          direct(targets.size()), diffuse(targets.size()), screen(screen_edges) {
        for (std::size_t c = 0; c < layout.channels().size(); ++c) {
            const auto& channel = layout.channels()[c];
            if (channel.isLfe()) continue;
            const auto p = channel.polarPosition();
            loudspeakers.push_back({c, p.azimuth, p.elevation, unit_vector(p.azimuth, p.elevation)});
            const auto n = channel.polarPositionNominal();
            nominal.push_back({c, n.azimuth, n.elevation, unit_vector(n.azimuth, n.elevation)});
        }
        groups = exclusion_groups(nominal);
        // Equally near loudspeakers resolve to the lowest absolute elevation,
        // then elevation, absolute azimuth, azimuth and channel order (BS.2127
        // channel lock). The channel makes the order total, so no stable sort
        // and no temporary buffer is needed.
        std::sort(loudspeakers.begin(), loudspeakers.end(), [](const auto& a, const auto& b) {
            return std::tuple(std::abs(a.elevation), a.elevation, std::abs(a.azimuth), a.azimuth, a.channel) <
                   std::tuple(std::abs(b.elevation), b.elevation, std::abs(b.azimuth), b.azimuth, b.channel);
        });
    }

    ear::GainCalculatorObjects calculator;
    std::vector<std::size_t> targets;
    std::vector<double> direct, diffuse;
    std::optional<detail::AdmScreenEdges> screen; // Of the reproduction screen.
    // BS.2127 splits an object's gains into a direct part, scaled by
    // sqrt(1 - diffuse), and a diffuse part, scaled by sqrt(diffuse).
    enum class Part { direct, diffuse } part = Part::direct;
    double share(double diffuse_value) const {
        return part == Part::direct ? std::sqrt(1.0 - diffuse_value) : std::sqrt(diffuse_value);
    }
    std::vector<Loudspeaker> loudspeakers; // In channel lock priority order.
    std::vector<double> power, moved;
    std::vector<float> scaled; // An object's signal with its IAMF gains.
    // Directional loudspeakers at their nominal positions, in channel order, and
    // for each the groups of others to take its power when it is excluded.
    struct Nominal {
        std::size_t channel;
        double azimuth, elevation;
        std::array<double, 3> position;
    };
    std::vector<Nominal> nominal;
    std::vector<std::vector<std::vector<std::size_t>>> groups;

    // For each loudspeaker, the others in BS.2127 zone exclusion priority:
    // by layer change (up before down), crossing between front and back,
    // distance and front-back distance; keys equal within 1e-6 share a group.
    static std::vector<std::vector<std::vector<std::size_t>>> exclusion_groups(const std::vector<Nominal>& speakers) {
        constexpr double eps = 1e-6;
        constexpr int layer_priority[4][4] = {{0, 1, 2, 3}, {3, 0, 1, 2}, {3, 2, 0, 1}, {3, 2, 1, 0}};
        const auto layer = [](double elevation) {
            return elevation < -10.0 ? 0 : elevation < 10.0 ? 1 : elevation < 75.0 ? 2 : 3;
        };
        const auto sign = [](double x) { return x > eps ? 1 : x < -eps ? -1 : 0; };
        using Key = std::array<double, 4>;
        std::vector<std::vector<std::vector<std::size_t>>> result;
        for (const auto& from : speakers) {
            std::vector<std::pair<Key, std::vector<std::size_t>>> unique;
            for (std::size_t j = 0; j < speakers.size(); ++j) {
                const auto& to = speakers[j];
                const Key key{double(layer_priority[layer(from.elevation)][layer(to.elevation)]),
                              double(std::abs(sign(from.position[1]) - sign(to.position[1]))),
                              separation(from.position, to.position), std::abs(from.position[1] - to.position[1])};
                const auto same = std::find_if(unique.begin(), unique.end(), [&](const auto& group) {
                    for (std::size_t k = 0; k < key.size(); ++k)
                        if (!(std::abs(key[k] - group.first[k]) < eps)) return false;
                    return true;
                });
                if (same == unique.end())
                    unique.push_back({key, {j}});
                else
                    same->second.push_back(j);
            }
            // Distinct groups have distinct keys, so the order is total.
            std::sort(unique.begin(), unique.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            auto& ordered = result.emplace_back();
            for (auto& group : unique) ordered.push_back(std::move(group.second));
        }
        return result;
    }

    // The loudspeaker a channel-locked position moves to, if any lies within
    // max_distance. Distances within 1e-5 of the nearest count as equal.
    const Loudspeaker* lock(const std::array<double, 3>& position, const AdmChannelLock& lock) const {
        constexpr double tolerance = 1e-5;
        const Loudspeaker* nearest = nullptr;
        double nearest_distance = std::numeric_limits<double>::infinity();
        for (const auto& speaker : loudspeakers) {
            const auto d = separation(position, speaker.position);
            if (lock.max_distance && !(d < *lock.max_distance + tolerance)) continue;
            nearest_distance = std::min(nearest_distance, d);
        }
        for (const auto& speaker : loudspeakers) {
            const auto d = separation(position, speaker.position);
            if (lock.max_distance && !(d < *lock.max_distance + tolerance)) continue;
            if (d < nearest_distance + tolerance) {
                nearest = &speaker; // The first in priority order.
                break;
            }
        }
        return nearest;
    }

    // libear spreads an extended source over its polar extent; depth renders it
    // at the distances d -/+ depth / 2 and combines the two. Distance changes no
    // gain: below 1 it widens the extent (BS.2127 extent modification), so a
    // nearer point source spreads and a source at the origin fills every direction.
    void calculate(double azimuth, double elevation, double gain, const AdmExtent& extent = {},
                   double distance = 1.0) {
        ear::ObjectsTypeMetadata metadata;
        metadata.position = ear::PolarPosition{azimuth, elevation, distance};
        metadata.gain = gain;
        metadata.width = extent.width;
        metadata.height = extent.height;
        metadata.depth = extent.depth;
        calculator.calculate(metadata, direct, diffuse);
    }

    bool reproduces_speaker_directions(const ear::Layout& layout) {
        // The backend builds regions from nominal facets and real positions.
        // Installation angle limits alone do not detect overlapping regions.
        for (std::size_t i = 0; i < layout.channels().size(); ++i) {
            const auto& channel = layout.channels()[i];
            if (channel.isLfe()) continue;
            const auto p = channel.polarPosition();
            calculate(p.azimuth, p.elevation, 1.0);
            for (std::size_t c = 0; c < direct.size(); ++c)
                if (!(std::abs(direct[c] - (i == c ? 1.0 : 0.0)) <= 1e-6)) return false;
        }
        return true;
    }

    void gains(double azimuth, double elevation, double gain, Gains& out, const AdmExtent& extent = {},
               double distance = 1.0) {
        calculate(azimuth, elevation, gain, extent, distance);
        for (std::size_t c = 0; c < direct.size(); ++c) {
            if (!(std::abs(direct[c]) <= std::numeric_limits<float>::max()))
                throw RenderError::numeric_overflow;
            out[c] = static_cast<float>(direct[c]);
        }
    }

    // BS.2127 screen scaling and screen edge lock act on the position vector
    // before channel lock: a screen-related position maps its azimuth and
    // elevation piecewise linearly from the reference screen's edges (and
    // +-180, +-90) to the reproduction screen's; a locked coordinate then takes
    // the reproduction screen's edge. The distance is kept.
    void place_on_screen(const AdmPolarState& state, double& azimuth, double& elevation, double& distance) const {
        using enum AdmScreenEdge;
        const auto& lock = state.screen_edge_lock;
        if (!screen || (!state.screen_ref && lock.horizontal == none && lock.vertical == none)) return;
        const auto v = detail::adm_vector(azimuth, elevation, distance);
        azimuth = detail::adm_azimuth(v);
        elevation = detail::adm_elevation(v);
        distance = std::hypot(v[0], v[1], v[2]);
        const auto& to = *screen;
        if (state.screen_ref) {
            const auto from = detail::adm_screen_edges(*state.screen_ref);
            if (!from) throw RenderError::invalid_screen;
            azimuth = detail::adm_interpolate(azimuth, {-180.0, from->right_azimuth, from->left_azimuth, 180.0},
                                              {-180.0, to.right_azimuth, to.left_azimuth, 180.0});
            elevation = detail::adm_interpolate(elevation, {-90.0, from->bottom_elevation, from->top_elevation, 90.0},
                                                {-90.0, to.bottom_elevation, to.top_elevation, 90.0});
            if (lock.horizontal != none || lock.vertical != none) {
                // Edge lock reads the scaled position back from its vector.
                const auto scaled = detail::adm_vector(azimuth, elevation, distance);
                azimuth = detail::adm_azimuth(scaled);
                elevation = detail::adm_elevation(scaled);
                distance = std::hypot(scaled[0], scaled[1], scaled[2]);
            }
        }
        if (lock.horizontal == left) azimuth = to.left_azimuth;
        if (lock.horizontal == right) azimuth = to.right_azimuth;
        if (lock.vertical == top) elevation = to.top_elevation;
        if (lock.vertical == bottom) elevation = to.bottom_elevation;
    }

    void gains(const AdmPolarState& state, Gains& out) {
        double azimuth = state.azimuth, elevation = state.elevation, distance = state.distance;
        const double gain = state.gain * share(state.diffuse);
        place_on_screen(state, azimuth, elevation, distance);
        if (state.channel_lock) {
            if (const auto* speaker = lock(unit_vector(azimuth, elevation, distance), *state.channel_lock)) {
                // The locked source takes the loudspeaker's position at unit distance.
                azimuth = speaker->azimuth;
                elevation = speaker->elevation;
                distance = 1.0;
            }
        }
        if (state.divergence.value == 0.0 && state.zone_exclusion.empty()) {
            gains(azimuth, elevation, gain, out, state.extent, distance);
            return;
        }
        if (state.divergence.value == 0.0) {
            calculate(azimuth, elevation, 1.0, state.extent, distance);
            power.resize(direct.size());
            for (std::size_t c = 0; c < direct.size(); ++c) power[c] = direct[c] * direct[c];
        } else {
            diverge(azimuth, elevation, distance, state);
        }
        if (!state.zone_exclusion.empty()) exclude(state.zone_exclusion);
        for (std::size_t c = 0; c < power.size(); ++c) {
            const double value = std::sqrt(power[c]) * gain;
            if (!(std::abs(value) <= std::numeric_limits<float>::max())) throw RenderError::numeric_overflow;
            out[c] = static_cast<float>(value);
        }
    }

    // BS.2127 zone exclusion. A directional loudspeaker is excluded when its
    // nominal position lies in a zone (1e-6 tolerance; loudspeakers at the poles
    // match any azimuth range). Each loudspeaker's power then moves to the first
    // of its priority groups with a loudspeaker left, shared equally. When no
    // loudspeaker or all are excluded, nothing changes.
    void exclude(const std::vector<AdmZone>& zones) {
        constexpr double eps = 1e-6;
        std::vector<char> excluded(nominal.size());
        for (std::size_t i = 0; i < nominal.size(); ++i) {
            const auto& n = nominal[i];
            for (const auto& zone : zones) {
                excluded[i] |= std::visit([&](const auto& z) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(z)>, AdmPolarZone>)
                        return n.elevation - eps < z.max_elevation && n.elevation + eps > z.min_elevation &&
                               (std::abs(n.elevation) > 90.0 - eps ||
                                inside_angle_range(n.azimuth, z.min_azimuth, z.max_azimuth, eps));
                    else
                        return n.position[0] - eps < z.max_x && n.position[1] - eps < z.max_y &&
                               n.position[2] - eps < z.max_z && n.position[0] + eps > z.min_x &&
                               n.position[1] + eps > z.min_y && n.position[2] + eps > z.min_z;
                }, zone);
            }
        }
        const auto count = std::count(excluded.begin(), excluded.end(), 1);
        if (count == 0 || count == static_cast<std::ptrdiff_t>(excluded.size())) return;
        moved.assign(power.size(), 0.0);
        for (std::size_t i = 0; i < nominal.size(); ++i) {
            for (const auto& group : groups[i]) {
                const auto kept = std::count_if(group.begin(), group.end(), [&](auto j) { return !excluded[j]; });
                if (!kept) continue;
                for (const auto j : group)
                    if (!excluded[j]) moved[nominal[j].channel] += power[nominal[i].channel] / double(kept);
                break;
            }
        }
        power.swap(moved);
    }

    // BS.2127 object divergence: a centre source with weight (1 - v) / (v + 1)
    // and two with weight v / (v + 1), turned azimuth_range degrees to either
    // side within the object's own coordinate system (front towards the
    // object, right horizontal), at the same distance and size. Each is panned
    // and the weighted gain powers summed.
    void diverge(double azimuth, double elevation, double distance, const AdmPolarState& state) {
        const double value = state.divergence.value;
        const double side = value / (value + 1.0), centre = (1.0 - value) / (value + 1.0);
        const auto right = unit_vector(azimuth - 90.0, 0.0), front = unit_vector(azimuth, elevation);
        const double range = state.divergence.azimuth_range * std::numbers::pi / 180.0;
        power.assign(direct.size(), 0.0);
        const auto add = [&](double weight, double source_azimuth, double source_elevation) {
            calculate(source_azimuth, source_elevation, 1.0, state.extent, distance);
            for (std::size_t c = 0; c < direct.size(); ++c) power[c] += weight * direct[c] * direct[c];
        };
        add(centre, azimuth, elevation);
        for (const double turn : {range, -range}) {
            const double x = -std::sin(turn) * distance, y = std::cos(turn) * distance;
            const std::array<double, 3> p{x * right[0] + y * front[0], x * right[1] + y * front[1],
                                          x * right[2] + y * front[2]};
            add(side, std::atan2(-p[0], p[1]) * 180.0 / std::numbers::pi,
                std::atan2(p[2], std::hypot(p[0], p[1])) * 180.0 / std::numbers::pi);
        }
    }

    // BS.2127 section 10 converts the position and the size with it. The
    // converted distance is max(|x|, |y|, |z|), taken exactly so that the cube
    // surface stays at unit distance.
    void gains(const AdmCartesianState& state, Gains& out) {
        const auto& e = state.extent;
        const auto [p, size] = ear::conversion::extentCartToPolar({state.x, state.y, state.z},
                                                                  {e.width, e.height, e.depth});
        const auto distance = std::max({std::abs(state.x), std::abs(state.y), std::abs(state.z)});
        gains(p.azimuth, p.elevation, state.gain * share(state.diffuse), out, {size.width, size.height, size.depth},
              distance);
    }

    void gains(const ObjectState& state, Gains& out) {
        if (part == Part::diffuse) { // Physical objects have no diffuse part.
            std::fill(out.begin(), out.end(), 0.0f);
            return;
        }
        const auto p = state.position;
        const auto scale = std::max({std::abs(p.x), std::abs(p.y), std::abs(p.z)});
        if (scale == 0.0) throw RenderError::undefined_physical_direction;
        const auto direction = *to_polar({p.x / scale, p.y / scale, p.z / scale});
        gains(direction.azimuth, direction.elevation, state.gain, out);
    }

    template <class State>
    void render(const AdmRamp<State>& ramp, const float* input, ObjectBuffer& out,
                std::int64_t origin, std::int64_t sample, std::int64_t stop) {
        Gains last(targets.size());
        gains(ramp.last, last);
        if (sample < ramp.end_sample) {
            Gains first(targets.size());
            gains(ramp.first, first);
            if (detail::has_fractional_endpoints(ramp)) {
                const auto ramp_stop = std::min(stop, ramp.end_sample);
                out.apply_fractional(input, ramp, origin, sample, ramp_stop, first, last);
                sample = ramp_stop;
            } else {
                Gains a(targets.size()), b(targets.size());
                const auto duration = detail::sample_distance(ramp.begin_sample, ramp.end_sample);
                // Align DSP windows to the original ramp to preserve the
                // endpoint values and local phase after reframing.
                while (sample < std::min(stop, ramp.end_sample)) {
                    const auto phase = detail::sample_distance(ramp.begin_sample, sample);
                    const auto offset = phase % window_size;
                    const auto window_end = std::min<std::uint64_t>(window_size, duration - (phase - offset));
                    // The set bits in window_end partition this window into
                    // descending powers of two. Its highest bit differing from
                    // offset selects the subwindow containing this sample.
                    const auto length = std::bit_floor(offset ^ window_end);
                    const auto local = offset % length;
                    const auto base = phase - local;
                    const auto count = std::min<std::uint64_t>(length - local, stop - sample);
                    gains_at(first, last, base, duration, a);
                    gains_at(first, last, base + length, duration, b);
                    out.apply(input, sample - origin, count, a, b, static_cast<SampleIndex>(local),
                              static_cast<SampleIndex>(length));
                    sample += static_cast<std::int64_t>(count);
                }
            }
        }
        out.apply(input, sample - origin, stop - sample, last, last);
    }

    void render(const PhysicalRamp& ramp, const float* input, ObjectBuffer& out,
                std::int64_t origin, std::int64_t sample, std::int64_t stop) {
        Gains values(targets.size());
        for (; sample < std::min(stop, ramp.end_sample); ++sample) {
            gains(sample_physical(ramp, sample), values);
            auto offset = static_cast<std::size_t>(sample - origin);
            for (std::size_t c = 0; c < values.size(); ++c)
                out.planes[c][offset] = input[offset] * values[c];
        }
        if (sample < stop) {
            gains(ramp.last, values);
            out.apply(input, sample - origin, stop - sample, values, values);
        }
    }

    // IAMF positions take the panning of their polar or Cartesian position at
    // the sample, as ADM point sources without other processing.
    void gains(const IamfPositionRamp& ramp, std::int64_t sample, Gains& out) {
        const auto p = iamf_position_at(ramp, sample);
        if (ramp.coordinates == IamfCoordinates::polar)
            gains(AdmPolarState{p[0], p[1], p[2]}, out);
        else
            gains(AdmCartesianState{p[0], p[1], p[2]}, out);
    }

    // A moving position pans at every sample until its subblock ends; a held
    // one, or the end it reaches, pans once.
    void render(const IamfPositionRamp& ramp, const float* input, ObjectBuffer& out,
                std::int64_t origin, std::int64_t sample, std::int64_t stop) {
        Gains values(targets.size());
        if (ramp.values[0].shape != IamfCurveShape::step) {
            for (; sample < std::min(stop, ramp.end_sample); ++sample) {
                gains(ramp, sample, values);
                const auto offset = static_cast<std::size_t>(sample - origin);
                for (std::size_t c = 0; c < values.size(); ++c)
                    out.planes[c][offset] = input[offset] * values[c];
            }
        }
        if (sample < stop) {
            gains(ramp, std::max(sample, ramp.end_sample), values);
            out.apply(input, sample - origin, stop - sample, values, values);
        }
    }

    static bool diffuse_motion(const ObjectMotion& motion) {
        return std::visit([](const auto& ramp) {
            using Ramp = std::decay_t<decltype(ramp)>;
            if constexpr (std::is_same_v<Ramp, PhysicalRamp> || std::is_same_v<Ramp, IamfPositionRamp>)
                return false;
            else
                return ramp.first.diffuse > 0.0 || ramp.last.diffuse > 0.0;
        }, motion);
    }

    // The direct part mixes into out, the diffuse part into the diffuse bus,
    // which only a decorrelating renderer has.
    // The object's signal scaled by its IAMF gains, or the plane itself.
    const float* input_of(const MonoObject& object, const SceneFrame& frame, const FrameInfo& info) {
        const auto* samples = frame.plane(object.signal)->samples.data();
        if (object.iamf_gains.empty()) return samples;
        scaled.resize(info.sample_count);
        for (std::uint32_t n = 0; n < info.sample_count; ++n) {
            double db = 0.0;
            for (const auto& track : object.iamf_gains) db += iamf_gain_db_at(track, info.start_sample + n);
            scaled[n] = static_cast<float>(double(samples[n]) * std::pow(10.0, db / 20.0));
        }
        return scaled.data();
    }

    void render(const MonoObject& object, const SceneFrame& frame, ObjectBuffer& buffer, RenderedAudio& out,
                Planes* diffuse_bus) {
        part = Part::direct;
        const auto* input = input_of(object, frame, out.info);
        render_part(object, input, buffer, out);
        for (std::size_t c = 0; c < targets.size(); ++c) mix(buffer.planes[c], out.planes[targets[c]]);
        if (!diffuse_motion(object.initial) &&
            std::none_of(object.updates.begin(), object.updates.end(), diffuse_motion))
            return;
        if (!diffuse_bus) throw RenderError::diffuse_without_decorrelation;
        part = Part::diffuse;
        render_part(object, input, buffer, out);
        part = Part::direct;
        for (std::size_t c = 0; c < targets.size(); ++c) mix(buffer.planes[c], (*diffuse_bus)[targets[c]]);
    }

    void render_part(const MonoObject& object, const float* input, ObjectBuffer& buffer, const RenderedAudio& out) {
        const auto origin = out.info.start_sample;
        const ObjectMotion* active = &object.initial;
        auto begin = origin;
        auto render_until = [&](std::int64_t stop) {
            std::visit([&](const auto& ramp) { render(ramp, input, buffer, origin, begin, stop); },
                       *active);
            begin = stop;
        };
        for (const auto& update : object.updates) {
            render_until(std::visit([](const auto& ramp) { return ramp.begin_sample; }, update));
            active = &update;
        }
        render_until(origin + out.info.sample_count);
    }
};

// BS.2127 decorrelation: each output channel's diffuse sum passes through
// its own random-phase all-pass FIR filter (libear's design, 512 taps), and
// all other sound through a delay of (512 - 1) / 2 samples to stay aligned.
// The history carries both across frames; a frame commits it only once its
// output is accepted.
// Higher-order Ambisonics as ITU-R BS.2127 decodes it (EAR's AllRAD design,
// F. Zotter and M. Frank, JAES 60(10), 2012): the point source panner's gains
// G(p) at the nodes p of a quadrature on the sphere give the decode matrix
// D = sum_p w_p G(p) Y(p)^T for the N3D real spherical harmonics Y of the
// element's components (BS.2076-2 section 9.1), scaled so that the mean output
// power sum_p w_p |D Y(p)|^2 is one, then each column converted from N3D to
// the element's normalisation. The point source gains are libear's object
// gains of a point at p, which BS.2127 defines by the same panner. EAR's
// quadrature is a 5200-point spherical 100-design whose source does not state
// terms of use; this one is computed: 51 Gauss-Legendre nodes in
// sin(elevation) by 102 equally spaced azimuths, exact for spherical
// harmonics up to degree 101. LFE outputs take nothing.
struct EarRenderer::HoaDecoder {
    struct Node {
        double azimuth, elevation, weight; // Degrees; the weights sum to one.
    };

    HoaDecoder(const ear::Layout& layout, std::vector<std::size_t> target_indices)
        : calculator(layout), targets(std::move(target_indices)), channels(layout.channels().size()) {
        constexpr int nodes = 51, azimuths = 2 * nodes;
        for (int i = 1; i <= nodes; ++i) {
            // Newton's method on the Legendre polynomial P_51 from the usual estimate.
            double x = std::cos(std::numbers::pi * (i - 0.25) / (nodes + 0.5)), derivative = 0;
            for (int step = 0; step < 100; ++step) {
                double p0 = 1, p1 = x;
                for (int l = 2; l <= nodes; ++l) {
                    const double p2 = ((2.0 * l - 1) * x * p1 - (l - 1.0) * p0) / l;
                    p0 = p1;
                    p1 = p2;
                }
                derivative = nodes * (x * p1 - p0) / (x * x - 1);
                const double dx = p1 / derivative;
                x -= dx;
                if (std::abs(dx) < 1e-16) break;
            }
            const double weight = 2 / ((1 - x * x) * derivative * derivative);
            for (int j = 0; j < azimuths; ++j)
                quadrature.push_back({360.0 * j / azimuths, std::asin(x) * 180 / std::numbers::pi,
                                      weight / 2 / azimuths});
        }
    }

    ear::GainCalculatorObjects calculator;
    std::vector<std::size_t> targets; // Target index of each panner channel.
    std::size_t channels;
    std::vector<Node> quadrature;
    std::vector<double> virtual_gains; // [node][channel], computed on first use.
    using Key = std::pair<HoaNormalization, std::vector<std::pair<std::uint32_t, std::int32_t>>>;
    std::map<Key, std::vector<double>> designs; // [channel][component] per component set.
    std::vector<float> gain;

    static double factorial_ratio(std::uint32_t n, std::uint32_t m) { // (n - m)! / (n + m)!
        double ratio = 1;
        for (std::uint32_t k = n - m + 1; k <= n + m; ++k) ratio /= k;
        return ratio;
    }
    static double norm(HoaNormalization normalization, std::uint32_t n, std::uint32_t m) {
        const double sn3d = std::sqrt(factorial_ratio(n, m));
        if (normalization == HoaNormalization::n3d) return std::sqrt(2.0 * n + 1) * sn3d;
        if (normalization == HoaNormalization::sn3d) return sn3d;
        // FuMa (BS.2076-2 section 9.2), relative to SN3D, orders up to 3.
        static constexpr double fuma[4][4]{{0.70710678118654752, 0, 0, 0},
                                           {1, 1, 0, 0},
                                           {1, 1.15470053837925153, 1.15470053837925153, 0},
                                           {1, 1.18585412256843390, 1.34164078649987382, 1.26491106406735174}};
        return fuma[n][m] * sn3d;
    }

    const std::vector<double>& design(const HoaScene& hoa) {
        Key key{hoa.normalization, {}};
        std::uint32_t top = 0;
        for (const auto& c : hoa.components) {
            key.second.push_back({c.order, c.degree});
            top = std::max(top, c.order);
        }
        if (auto found = designs.find(key); found != designs.end()) return found->second;
        if (virtual_gains.empty()) {
            virtual_gains.reserve(quadrature.size() * channels);
            std::vector<double> direct(channels), diffuse(channels);
            for (const auto& node : quadrature) {
                ear::ObjectsTypeMetadata metadata;
                metadata.position = ear::PolarPosition{node.azimuth, node.elevation, 1};
                calculator.calculate(metadata, direct, diffuse);
                virtual_gains.insert(virtual_gains.end(), direct.begin(), direct.end());
            }
        }
        const std::size_t count = hoa.components.size();
        std::vector<double> d(channels * count), y(count), legendre((top + 1) * (top + 1));
        // The N3D harmonics of the components at node p, into y.
        const auto harmonics = [&](const Node& node) {
            // P_n^m(sin elevation) without the Condon-Shortley phase, by the
            // usual recurrences in n for each m.
            const double x = std::sin(node.elevation * std::numbers::pi / 180), s = std::sqrt((1 - x) * (1 + x));
            double diagonal = 1;
            for (std::uint32_t m = 0; m <= top; ++m) {
                if (m > 0) diagonal *= (2.0 * m - 1) * s;
                legendre[m * (top + 1) + m] = diagonal;
                if (m + 1 <= top) legendre[(m + 1) * (top + 1) + m] = x * (2.0 * m + 1) * diagonal;
                for (std::uint32_t n = m + 2; n <= top; ++n)
                    legendre[n * (top + 1) + m] = ((2.0 * n - 1) * x * legendre[(n - 1) * (top + 1) + m] -
                                                   (n + m - 1.0) * legendre[(n - 2) * (top + 1) + m]) / (n - m);
            }
            const double azimuth = node.azimuth * std::numbers::pi / 180;
            for (std::size_t k = 0; k < count; ++k) {
                const auto& c = hoa.components[k];
                const auto m = static_cast<std::uint32_t>(std::abs(c.degree));
                const double angle = c.degree > 0   ? std::numbers::sqrt2 * std::cos(m * azimuth)
                                     : c.degree < 0 ? std::numbers::sqrt2 * std::sin(m * azimuth)
                                                    : 1.0;
                y[k] = norm(HoaNormalization::n3d, c.order, m) * legendre[c.order * (top + 1) + m] * angle;
            }
        };
        for (std::size_t p = 0; p < quadrature.size(); ++p) {
            harmonics(quadrature[p]);
            const double* g = &virtual_gains[p * channels];
            for (std::size_t ch = 0; ch < channels; ++ch)
                for (std::size_t k = 0; k < count; ++k) d[ch * count + k] += quadrature[p].weight * g[ch] * y[k];
        }
        double power = 0;
        for (const auto& node : quadrature) {
            harmonics(node);
            double sum = 0;
            for (std::size_t ch = 0; ch < channels; ++ch) {
                double out = 0;
                for (std::size_t k = 0; k < count; ++k) out += d[ch * count + k] * y[k];
                sum += out * out;
            }
            power += node.weight * sum;
        }
        const double scale = 1 / std::sqrt(power);
        for (std::size_t k = 0; k < count; ++k) {
            const auto& c = hoa.components[k];
            const auto m = static_cast<std::uint32_t>(std::abs(c.degree));
            const double conversion = norm(HoaNormalization::n3d, c.order, m) / norm(hoa.normalization, c.order, m);
            for (std::size_t ch = 0; ch < channels; ++ch) d[ch * count + k] *= scale * conversion;
        }
        return designs.emplace(std::move(key), std::move(d)).first->second;
    }

    // Each component's signal, scaled by the element's IAMF gains, through its
    // column of the decode matrix.
    void render(const HoaScene& hoa, const SceneFrame& frame, RenderedAudio& out) {
        const auto& d = design(hoa);
        const auto& info = out.info;
        gain.clear();
        if (!hoa.iamf_gains.empty()) {
            gain.resize(info.sample_count);
            for (std::uint32_t n = 0; n < info.sample_count; ++n) {
                double db = 0.0;
                for (const auto& track : hoa.iamf_gains) db += iamf_gain_db_at(track, info.start_sample + n);
                gain[n] = static_cast<float>(std::pow(10.0, db / 20.0));
            }
        }
        const std::size_t count = hoa.components.size();
        for (std::size_t k = 0; k < count; ++k) {
            const auto& signal = frame.plane(hoa.components[k].signal)->samples;
            for (std::size_t ch = 0; ch < channels; ++ch) {
                const auto coefficient = static_cast<float>(d[ch * count + k]);
                if (coefficient == 0) continue;
                auto& plane = out.planes[targets[ch]];
                if (gain.empty()) {
                    for (std::size_t n = 0; n < signal.size(); ++n) plane[n] += coefficient * signal[n];
                } else {
                    for (std::size_t n = 0; n < signal.size(); ++n) plane[n] += coefficient * (gain[n] * signal[n]);
                }
            }
        }
    }
};

struct EarRenderer::Decorrelator {
    struct History {
        std::vector<std::vector<float>> direct, diffuse; // Last delay and length - 1 inputs.
        std::vector<std::size_t> quiet; // Trailing zero diffuse inputs, at most length - 1 counted.
    };

    Decorrelator(const ear::Layout& layout, const std::vector<std::size_t>& targets, std::size_t channels)
        : filters(channels), delay(static_cast<std::size_t>(ear::decorrelatorCompensationDelay())) {
        // Every target channel is a panner channel, so each gets a filter.
        auto designed = ear::designDecorrelators<float>(layout);
        for (std::size_t c = 0; c < targets.size(); ++c) filters[targets[c]] = std::move(designed[c]);
        length = filters.empty() ? 0 : filters.front().size();
        history.direct.assign(channels, std::vector<float>(delay));
        history.diffuse.assign(channels, std::vector<float>(length - 1));
        history.quiet.assign(channels, length - 1);
    }

    std::vector<std::vector<float>> filters; // In target channel order.
    std::size_t delay{}, length{};
    History history;

    void clear() noexcept {
        for (auto& line : history.direct) std::fill(line.begin(), line.end(), 0.0f);
        for (auto& line : history.diffuse) std::fill(line.begin(), line.end(), 0.0f);
        std::fill(history.quiet.begin(), history.quiet.end(), length - 1);
    }

    // The direct bus is checked before the delay. The first tap consumes each
    // diffuse input immediately, so the output check also guards its history.
    std::optional<History> apply(Planes& planes, const Planes& diffuse) const {
        History next = history;
        for (std::size_t ch = 0; ch < planes.size(); ++ch) {
            auto& plane = planes[ch];
            const auto n = plane.size();
            std::vector<float> line = history.direct[ch];
            line.insert(line.end(), plane.begin(), plane.end());
            std::copy(line.begin(), line.begin() + static_cast<std::ptrdiff_t>(n), plane.begin());
            next.direct[ch].assign(line.end() - static_cast<std::ptrdiff_t>(delay), line.end());

            const auto& input = diffuse[ch];
            const auto last = std::find_if(input.rbegin(), input.rend(), [](float x) { return x != 0.0f; });
            const auto trailing = static_cast<std::size_t>(last - input.rbegin());
            next.quiet[ch] = std::min(length - 1, trailing == n ? history.quiet[ch] + n : trailing);
            if (trailing == n && history.quiet[ch] >= length - 1)
                continue; // Nothing within reach of the filter: its output and history stay zero.
            std::vector<float> x = history.diffuse[ch];
            x.insert(x.end(), input.begin(), input.end());
            const auto& h = filters[ch];
            for (std::size_t i = 0; i < n; ++i) {
                double sum = 0.0;
                const float* newest = x.data() + (length - 1) + i;
                for (std::size_t k = 0; k < length; ++k) sum += double(h[k]) * double(newest[-std::ptrdiff_t(k)]);
                plane[i] += static_cast<float>(sum);
                if (!std::isfinite(plane[i])) return std::nullopt;
            }
            next.diffuse[ch].assign(x.end() - static_cast<std::ptrdiff_t>(length - 1), x.end());
        }
        return next;
    }
};

struct EarRenderer::AdmDirectPanner {
    AdmDirectPanner(const ear::Layout& layout, std::vector<std::size_t> target_indices,
                    std::optional<detail::AdmScreenEdges> screen_edges)
        : calculator(layout), targets(std::move(target_indices)), gains(targets.size()), screen(screen_edges) {}

    ear::GainCalculatorDirectSpeakers calculator;
    std::vector<std::size_t> targets;
    std::vector<double> gains;
    std::optional<detail::AdmScreenEdges> screen; // Of the reproduction screen.

    void render(const AdmDirectSpeaker& speaker, const SceneFrame& frame, RenderedAudio& out) {
        // A Cartesian nominal position takes the BS.2127 section 10 conversion;
        // labels and pack rules still route first.
        const auto p = speaker.cartesian
                           ? ear::conversion::pointCartToPolar(
                                 {speaker.cartesian->x, speaker.cartesian->y, speaker.cartesian->z})
                           : ear::PolarPosition{speaker.position.azimuth, speaker.position.elevation,
                                                speaker.position.distance};
        ear::PolarSpeakerPosition position{p.azimuth, p.elevation, p.distance};
        // BS.2127 moves the nominal position, not its bounds, to the screen
        // edges once label routing has not applied; the calculator routes
        // labels first and uses the position only after them.
        if (screen && !speaker.cartesian) {
            using enum AdmScreenEdge;
            const auto& lock = speaker.screen_edge_lock;
            if (lock.horizontal == left) position.azimuth = screen->left_azimuth;
            if (lock.horizontal == right) position.azimuth = screen->right_azimuth;
            if (lock.vertical == top) position.elevation = screen->top_elevation;
            if (lock.vertical == bottom) position.elevation = screen->bottom_elevation;
        }
        if (speaker.azimuth_min) position.azimuthMin = *speaker.azimuth_min;
        if (speaker.azimuth_max) position.azimuthMax = *speaker.azimuth_max;
        if (speaker.elevation_min) position.elevationMin = *speaker.elevation_min;
        if (speaker.elevation_max) position.elevationMax = *speaker.elevation_max;
        if (speaker.distance_min) position.distanceMin = *speaker.distance_min;
        if (speaker.distance_max) position.distanceMax = *speaker.distance_max;

        ear::DirectSpeakersTypeMetadata metadata;
        metadata.position = position;
        metadata.speakerLabels = speaker.speaker_labels;
        if (speaker.common_pack_id) metadata.audioPackFormatID = *speaker.common_pack_id;
        if (speaker.low_pass) metadata.channelFrequency.lowPass = *speaker.low_pass;
        if (speaker.high_pass) metadata.channelFrequency.highPass = *speaker.high_pass;
        try {
            calculator.calculate(metadata, gains, [](const ear::Warning&) {});
        } catch (const ear::adm_error&) {
            // The pinned calculator rejects an absent common-pack label before
            // resolving routes, and reports an origin only if fallback is needed.
            if (speaker.common_pack_id && speaker.speaker_labels.empty())
                throw RenderError::unsupported_adm_direct_speaker;
            throw RenderError::undefined_physical_direction;
        } catch (const ear::invalid_argument&) {
            throw RenderError::unsupported_adm_direct_speaker;
        }

        const auto& input = frame.plane(speaker.signal)->samples;
        const double peak = speaker.gain_ramp ? std::max(speaker.gain_ramp->first, speaker.gain) : speaker.gain;
        for (std::size_t c = 0; c < targets.size(); ++c) {
            if (!(std::abs(gains[c] * peak) <= std::numeric_limits<float>::max()))
                throw RenderError::numeric_overflow;
        }
        if (!speaker.gain_ramp) {
            for (std::size_t c = 0; c < targets.size(); ++c) {
                const auto gain = static_cast<float>(gains[c] * speaker.gain);
                if (gain != 0.0f) mix(input, out.planes[targets[c]], gain);
            }
            return;
        }
        // The routing holds; the block gain follows the ramp sample by sample,
        // measured from its original endpoints so any frame split renders alike.
        const auto& ramp = *speaker.gain_ramp;
        const auto start = frame.data().info.start_sample;
        for (std::size_t n = 0; n < input.size(); ++n) {
            const double gain =
                std::lerp(ramp.first, ramp.last, gain_ramp_fraction(ramp, start + static_cast<std::int64_t>(n)));
            for (std::size_t c = 0; c < targets.size(); ++c)
                out.planes[targets[c]][n] += input[n] * static_cast<float>(gains[c] * gain);
        }
    }
};

EarRenderer::EarRenderer(SpeakerLayout target, std::uint32_t sample_rate, std::uint64_t epoch,
                         const EarRendererOptions& options)
    : target_(std::move(target)), sample_rate_(sample_rate), epoch_(epoch) {
    const auto screen = options.screen ? detail::adm_screen_edges(*options.screen) : std::nullopt;
    if (auto layout = panner_layout(target_)) {
        try {
            auto panner = std::make_unique<ObjectPanner>(layout->layout, layout->target_indices, screen);
            if (panner->reproduces_speaker_directions(layout->layout)) {
                objects_ = std::move(panner);
                hoa_ = std::make_unique<HoaDecoder>(layout->layout, layout->target_indices);
            }
        } catch (const ear::invalid_argument&) {
            // The backend found an uncovered direction during setup. Native
            // bed routing remains available on this validated target.
        }
        if (options.decorrelate)
            decorrelator_ = std::make_unique<Decorrelator>(layout->layout, layout->target_indices, target_.size());
        adm_direct_ = std::make_unique<AdmDirectPanner>(layout->layout, std::move(layout->target_indices), screen);
    }
}

EarRenderer::~EarRenderer() = default;

RendererSetup EarRenderer::create(SpeakerLayout target, std::uint32_t sample_rate, std::uint64_t epoch,
                                  EarRendererOptions options) {
    if (!validate_layout(target)) return {RenderError::invalid_layout, {}};
    if (sample_rate == 0) return {RenderError::invalid_sample_rate, {}};
    if (options.screen && !is_valid(*options.screen)) return {RenderError::invalid_screen, {}};
    // Decorrelation filters are designed for BS.2051 loudspeaker names.
    if (options.decorrelate && !panner_layout(target)) return {RenderError::unsupported_object_layout, {}};
    try {
        auto renderer =
            std::unique_ptr<EarRenderer>(new EarRenderer(std::move(target), sample_rate, epoch, options));
        return {RenderError::none, std::move(renderer)};
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        return {RenderError::backend_failure, {}};
    }
}

bool EarRenderer::supports_objects() const noexcept { return objects_ != nullptr; }
bool EarRenderer::supports_hoa() const noexcept { return hoa_ != nullptr; }
bool EarRenderer::supports_adm_direct_speakers() const noexcept { return adm_direct_ != nullptr; }

RenderResult EarRenderer::process(const SceneFrame& frame) {
    const auto& data = frame.data();
    const auto& info = data.info;
    if (drained_) return {RenderError::drained, {}};
    if (epoch_ != info.epoch) return {RenderError::epoch_mismatch, {}};
    if (sample_rate_ != info.sample_rate) return {RenderError::sample_rate_mismatch, {}};
    if (next_sample_ && *next_sample_ != info.start_sample) return {RenderError::discontinuity, {}};
    RenderedAudio out{info, target_, Planes(target_.size(), std::vector<float>(info.sample_count))};
    std::optional<Planes> diffuse;
    if (decorrelator_) diffuse.emplace(target_.size(), std::vector<float>(info.sample_count));
    std::optional<ObjectBuffer> buffer;
    for (const auto& element : data.elements) {
        try {
            if (const auto* object = std::get_if<MonoObject>(&element.content)) {
                if (!objects_) return {RenderError::unsupported_object_layout, {}, element.id};
                if (!buffer) buffer.emplace(target_.size(), info.sample_count);
                objects_->render(*object, frame, *buffer, out, diffuse ? &*diffuse : nullptr);
            } else if (const auto* bed = std::get_if<DirectSpeakers>(&element.content)) {
                render_bed(*bed, frame, out);
            } else if (const auto* hoa = std::get_if<HoaScene>(&element.content)) {
                if (!hoa_) return {RenderError::unsupported_hoa, {}, element.id};
                hoa_->render(*hoa, frame, out);
            } else {
                if (!adm_direct_) return {RenderError::unsupported_adm_direct_speaker, {}, element.id};
                adm_direct_->render(std::get<AdmDirectSpeaker>(element.content), frame, out);
            }
        } catch (RenderError error) {
            return {error, {}, element.id};
        } catch (const ear::invalid_argument&) {
            return {RenderError::unsupported_object_layout, {}, element.id};
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception&) {
            return {RenderError::backend_failure, {}, element.id};
        }
    }
    if (!finite_pcm(out.planes)) return {RenderError::numeric_overflow, {}};
    if (decorrelator_) {
        auto history = decorrelator_->apply(out.planes, *diffuse);
        if (!history) return {RenderError::numeric_overflow, {}};
        decorrelator_->history = std::move(*history);
    }
    next_sample_ = info.start_sample + info.sample_count;
    return {RenderError::none, std::move(out)};
}

std::uint32_t EarRenderer::delay_samples() const noexcept {
    return decorrelator_ ? static_cast<std::uint32_t>(decorrelator_->delay) : 0;
}

std::uint32_t EarRenderer::tail_samples() const noexcept {
    return decorrelator_ ? static_cast<std::uint32_t>(decorrelator_->length - 1) : 0;
}

std::uint32_t EarRenderer::pending_tail_samples() const noexcept {
    return next_sample_ && !drained_ ? tail_samples() : 0;
}

RenderResult EarRenderer::flush() {
    if (drained_) return {RenderError::drained, {}};
    if (!decorrelator_ || !next_sample_) {
        drained_ = true;
        return {RenderError::none, {}};
    }
    const auto tail = tail_samples();
    FrameInfo info{epoch_, sample_rate_, *next_sample_, tail, {}};
    RenderedAudio out{info, target_, Planes(target_.size(), std::vector<float>(tail))};
    auto history = decorrelator_->apply(out.planes, Planes(target_.size(), std::vector<float>(tail)));
    if (!history) return {RenderError::numeric_overflow, {}};
    decorrelator_->history = std::move(*history);
    drained_ = true;
    return {RenderError::none, std::move(out)};
}

void EarRenderer::reset(std::uint64_t epoch) noexcept {
    epoch_ = epoch;
    next_sample_.reset();
    drained_ = false;
    if (decorrelator_) decorrelator_->clear();
}

} // namespace ooa
