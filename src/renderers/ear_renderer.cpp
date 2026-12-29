// SPDX-License-Identifier: Apache-2.0
#include "ooa/renderer.hpp"
#include "hoa_nfc.hpp"
#include "layout_mix.hpp"
#include "mix_levels.hpp"
#include "allocentric.hpp"
#include "speaker_label.hpp"
#include "shepard.hpp"
#include "allocentric_direct.hpp"
#include "psr_motion.hpp"
#include "../adm_screen.hpp"
#include "../hoa_basis.hpp"
#include "../nominal_speaker.hpp"
#include "../polar_angles.hpp"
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
#include <numeric>
#include <span>
#include <tuple>
#include <string_view>
#include <utility>
#include <variant>

namespace ooa {
namespace {

using Gains = std::vector<float>;
using Planes = std::vector<std::vector<float>>;
using SampleIndex = ear::dsp::SampleIndex;

// All integer sample offsets in a window are exactly representable by the
// float interpolator, and its signed long subtraction fits even on LLP64.
constexpr std::uint32_t window_size = 1u << 24;

// Unit vector in the BS.2127 convention: azimuth left, elevation up, y front.
static std::array<double, 3> unit_vector(double azimuth, double elevation, double distance = 1.0) {
    const double a = azimuth * std::numbers::pi / 180.0, e = elevation * std::numbers::pi / 180.0;
    return {-std::sin(a) * std::cos(e) * distance, std::cos(a) * std::cos(e) * distance,
            std::sin(e) * distance};
}

// A custom scene has no nominal BS.2051 facets. Its measured directions
// serve as both the reference and the playback positions.
struct PolarScene {
    struct Feed {
        std::array<double, 3> direction;
        std::size_t channel;
    };
    SpeakerLayout speakers;
    std::vector<Feed> feeds;

    explicit PolarScene(const SpeakerLayout& target) : speakers(target) {
        for (std::size_t i = 0; i < speakers.size(); ++i) {
            if (detail::subwoofer(speakers[i])) continue;
            const auto& p = *speakers[i].position;
            feeds.push_back({unit_vector(p.azimuth, p.elevation), i});
        }
    }

    void pan(double azimuth, double elevation, double distance, std::span<double> out) const {
        const auto position = unit_vector(azimuth, elevation, std::min(distance, 1.0));
        detail::shepard_gains(feeds, [](const Feed&) { return true; }, position, 0, false, out);
    }

    void direct(const AdmDirectSpeaker& source, const ear::PolarSpeakerPosition& position,
                std::span<double> out) const;
};

// Keep libear's channel order: its BS.2051 triangulations use canonical
// indices. Map to the host order only when accumulating the output.
struct PannerLayout {
    std::variant<ear::Layout, PolarScene> layout;
    std::vector<std::size_t> target_indices;
    std::optional<detail::AdmScreenEdges> screen{};
    bool adm_allocentric{};
    bool adm_allocentric_direct{};
    bool psr_5_1{};
    std::optional<detail::PsrLayout> psr_auto;
};

// The fold matrices are in host plane order. Both the role order and the
// directions matter, as other presets share the same channel counts.
std::optional<detail::PsrLayout> auto_layout(const SpeakerLayout& target) {
    using enum SpeakerRole;
    using enum detail::PsrLayout;
    constexpr std::array seven{front_left, front_right, centre, lfe, side_left, side_right, rear_left, rear_right};
    constexpr std::array five{front_left, front_right, centre, lfe, surround_left, surround_right};
    constexpr std::array heights{top_front_left, top_front_right, top_rear_left, top_rear_right};
    const auto matches = [](const Speaker& a, SpeakerRole b) {
        if (a.role != b) return false;
        if (b == lfe) return true;
        const auto expected = detail::nominal_speaker(b);
        return a.position->azimuth == expected.position->azimuth && a.position->elevation == expected.position->elevation;
    };
    if (std::ranges::equal(target, seven, matches)) return surround_7_1;
    const auto speakers = std::span(target);
    if (speakers.size() < heights.size() || !std::ranges::equal(speakers.last(heights.size()), heights, matches))
        return {};
    const auto base = speakers.first(speakers.size() - heights.size());
    if (std::ranges::equal(base, five, matches)) return surround_5_1_4;
    if (std::ranges::equal(base, seven, matches)) return surround_7_1_4;
    return {};
}

// A target is matched to a BS.2051 layout, or to a base layout extended with
// channels of 9+10+3, by speaker identity. The labels of top front and top
// rear speakers depend on the layout: System D names them U±030 and U±110,
// System J (4+7+0, the 7.1.4 geometry) U±045 and U±135, whose ranges include
// the ±30 and ±135 degree positions of 7.1.4 and its extended rooms.
struct PannerProfile {
    const char* name;
    const char* base;
    std::array<const char*, 4> extra; // Channels taken from 9+10+3; null entries end the list.
    bool system_j_tops;
};

std::optional<PannerLayout> panner_layout(const SpeakerLayout& target, const EarRendererOptions& options) {
    if (std::ranges::find(target, SpeakerRole::custom, &Speaker::role) != target.end()) {
        if (!options.adapt_bed || target.size() > 64 || options.decorrelate ||
            options.adm_allocentric || options.adm_allocentric_direct) return {};
        std::vector<std::size_t> indices(target.size());
        std::iota(indices.begin(), indices.end(), std::size_t{0});
        return PannerLayout{PolarScene(target), std::move(indices)};
    }
    static const PannerProfile profiles[] = {
        {"0+2+0", "0+2+0", {}, false},
        {"0+5+0", "0+5+0", {}, false},
        {"2+5+0", "2+5+0", {}, false},
        {"0+7+0", "0+7+0", {}, false},
        {"4+5+0", "4+5+0", {}, false},
        {"ooa-512-side", "0+5+0", {"U+090", "U-090"}, false},
        {"ooa-712-side", "0+7+0", {"U+090", "U-090"}, false},
        {"4+7+0", "4+7+0", {}, true},
        // Extend each base by speaker identity, even when the channel counts match.
        {"ooa-716", "4+7+0", {"U+090", "U-090"}, true},
        {"ooa-914", "4+7+0", {"M+060", "M-060"}, true},
        {"ooa-916", "4+7+0", {"M+060", "M-060", "U+090", "U-090"}, true},
        {"ooa-516", "4+5+0", {"U+090", "U-090"}, false},
        {"ooa-91", "0+7+0", {"M+060", "M-060"}, false},
        {"ooa-912-side", "0+7+0", {"M+060", "M-060", "U+090", "U-090"}, false},
    };
    for (const auto& profile : profiles) {
        auto layout = ear::getLayout(profile.base);
        if (profile.extra[0]) {
            auto extended = ear::getLayout("9+10+3");
            layout.name(profile.name);
            for (const auto* name : profile.extra)
                if (name) layout.channels().push_back(extended.channelWithName(name));
        }
        if (layout.channels().size() != target.size()) continue;
        std::vector<std::size_t> indices;
        for (auto& channel : layout.channels()) {
            auto found = std::find_if(target.begin(), target.end(), [&](const Speaker& speaker) {
                return detail::speaker_label(speaker.role, profile.system_j_tops) == channel.name();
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

struct ObjectGains {
    double lambda{};
    std::span<double> previous;
};

struct ObjectBuffer {
    explicit ObjectBuffer(std::size_t channels, std::size_t samples)
        : planes(channels, std::vector<float>(samples)), pointers(channels) {}
    Planes planes;
    std::vector<float*> pointers;

    // Smooth the gain on each feed, even while its input waveform is silent.
    // A step holds the target throughout the interval, not the filter output.
    void physical(const float* input, std::size_t offset, std::size_t count, const Gains& target,
                  ObjectGains gains) {
        if (gains.lambda == 0.0) {
            if (count == 1) {
                for (std::size_t c = 0; c < target.size(); ++c)
                    planes[c][offset] = input[offset] * target[c];
            } else {
                apply(input, offset, count, target, target);
            }
            return;
        }
        filter(input, offset, count, target, gains);
    }

    // A physical target and a signed matrix row share the same per-feed
    // state, including either side of a transition within a single frame.
    template<class T>
    void filter(const float* input, std::size_t offset, std::size_t count, const std::vector<T>& target,
                ObjectGains gains) {
        const auto [lambda, previous] = gains;
        for (std::size_t c = 0; c < target.size(); ++c) {
            const double step = (1.0 - lambda) * target[c];
            double g = previous[c];
            for (std::size_t i = offset; i < offset + count; ++i) {
                g = step + lambda * g;
                planes[c][i] = static_cast<float>(input[i] * g);
            }
            previous[c] = g;
        }
    }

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

bool apply_output_gain(Planes& planes, double gain) {
    for (auto& plane : planes) {
        if (gain == 1.0) {
            if (!std::ranges::all_of(plane, [](float v) { return std::isfinite(v); })) return false;
            continue;
        }
        for (auto& sample : plane) {
            const double value = sample * gain;
            if (!(std::abs(value) <= std::numeric_limits<float>::max())) return false;
            sample = static_cast<float>(value);
        }
    }
    return true;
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

static double separation(const std::array<double, 3>& a, const std::array<double, 3>& b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

namespace {

// Physical objects, ADM endpoints and the HOA quadrature all use the
// same point-source gains. The Panner owns the immutable geometry.
struct PointCalculator {
    const PolarScene* polar;
    std::optional<ear::GainCalculatorObjects> ear_points;

    explicit PointCalculator(const PannerLayout& profile)
        : polar(std::get_if<PolarScene>(&profile.layout)) {
        if (!polar) ear_points.emplace(std::get<ear::Layout>(profile.layout));
    }

    void calculate(double azimuth, double elevation, double gain, const AdmExtent& extent,
                   double distance, std::vector<double>& direct, std::vector<double>& diffuse) {
        if (polar) {
            if (extent.width || extent.height || extent.depth) throw RenderError::unsupported_object_layout;
            polar->pan(azimuth, elevation, distance, direct);
            for (auto& g : direct) g *= gain;
            return;
        }
        ear::ObjectsTypeMetadata metadata;
        metadata.position = ear::PolarPosition{azimuth, elevation, distance};
        metadata.gain = gain;
        metadata.width = extent.width;
        metadata.height = extent.height;
        metadata.depth = extent.depth;
        ear_points->calculate(metadata, direct, diffuse);
    }
};

struct ObjectCalculator {
    using History = std::map<ElementId, std::vector<double>>;

    // Each physical object owns one row for the duration of this frame.
    // Reuse storage in any order. The committed map alone supplies past gains.
    struct PendingGains {
        History rows, spare;

        std::vector<double>& add(ElementId id) {
            if (spare.empty()) return rows[id];
            auto node = spare.extract(spare.begin());
            node.key() = id;
            return rows.insert(std::move(node)).position->second;
        }
    };

    // A directional loudspeaker of the panner layout, by index into its gains.
    struct Loudspeaker {
        std::size_t channel;
        double azimuth, elevation; // Real position.
        std::array<double, 3> position;
    };

    explicit ObjectCalculator(const PannerLayout& profile)
        : calculator(profile), targets(profile.target_indices),
          direct(targets.size()), diffuse(targets.size()), screen(profile.screen) {
        if (calculator.polar) {
            for (const auto& feed : calculator.polar->feeds) {
                const auto& p = *calculator.polar->speakers[feed.channel].position;
                loudspeakers.push_back({feed.channel, p.azimuth, p.elevation, feed.direction});
                nominal.push_back({feed.channel, p.azimuth, p.elevation, feed.direction});
            }
        } else {
            const auto& layout = std::get<ear::Layout>(profile.layout);
            if (profile.adm_allocentric) allocentric.emplace();
            if (profile.psr_5_1 || profile.psr_auto) psr_motion = std::make_unique<detail::psr::Motion>(profile.psr_auto);
            for (std::size_t c = 0; c < layout.channels().size(); ++c) {
                const auto& channel = layout.channels()[c];
                if (channel.isLfe()) continue;
                if (allocentric) allocentric->add(c, channel.name());
                const auto p = channel.polarPosition();
                loudspeakers.push_back({c, p.azimuth, p.elevation, unit_vector(p.azimuth, p.elevation)});
                const auto n = channel.polarPositionNominal();
                nominal.push_back({c, n.azimuth, n.elevation, unit_vector(n.azimuth, n.elevation)});
            }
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

    PointCalculator calculator;
    std::optional<detail::AllocentricPanner> allocentric;
    std::vector<std::size_t> targets;
    std::vector<double> direct, diffuse;
    std::optional<detail::AdmScreenEdges> screen; // Of the reproduction screen.
    static constexpr unsigned tracks = 4;
    static constexpr unsigned tile = 4;
    std::unique_ptr<detail::psr::Motion> psr_motion;
    // BS.2127 splits an object's gains into a direct part, scaled by
    // sqrt(1 - diffuse), and a diffuse part, scaled by sqrt(diffuse).
    enum class Part { direct, diffuse } part = Part::direct;
    double share(double diffuse_value) const {
        return part == Part::direct ? std::sqrt(1.0 - diffuse_value) : std::sqrt(diffuse_value);
    }
    std::vector<Loudspeaker> loudspeakers; // In channel lock priority order.
    std::vector<double> power, moved;
    Gains physical_values;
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

    // Round trips through Cartesian coordinates can move a point by a
    // few ulps at an angular boundary. Both screen edges are inclusive.
    static bool contains(const detail::AdmScreenEdges& area, double az, double el) {
        constexpr double eps = 1e-10;
        return az >= area.right_azimuth - eps && az <= area.left_azimuth + eps &&
               el >= area.bottom_elevation - eps && el <= area.top_elevation + eps;
    }

    // The loudspeaker a channel-locked position moves to, if any lies within
    // max_distance. Distances within 1e-5 of the nearest count as equal.
    const Loudspeaker* lock(const std::array<double, 3>& position, const AdmChannelLock& lock,
                            std::span<const char> excluded = {}, double tolerance = 1e-5,
                            bool on_screen = false) const {
        const Loudspeaker* nearest = nullptr;
        double nearest_distance = std::numeric_limits<double>::infinity();
        const auto distance = [&](const Loudspeaker& speaker) {
            if ((!excluded.empty() && excluded[speaker.channel]) ||
                (on_screen && !contains(*screen, speaker.azimuth, speaker.elevation)))
                return std::numeric_limits<double>::infinity();
            const auto d = separation(position, speaker.position);
            return lock.max_distance && d >= *lock.max_distance + tolerance
                       ? std::numeric_limits<double>::infinity() : d;
        };
        for (const auto& speaker : loudspeakers)
            nearest_distance = std::min(nearest_distance, distance(speaker));
        for (const auto& speaker : loudspeakers) {
            const auto d = distance(speaker);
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
        calculator.calculate(azimuth, elevation, gain, extent, distance, direct, diffuse);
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
        direct_gains(1., out);
    }

    void direct_gains(double scale, Gains& out) const {
        for (std::size_t c = 0; c < direct.size(); ++c) {
            const auto value = direct[c] * scale;
            if (!(std::abs(value) <= std::numeric_limits<float>::max()))
                throw RenderError::numeric_overflow;
            out[c] = static_cast<float>(value);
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
        power_gains(gain, out);
    }

    void power_gains(double gain, Gains& out) const {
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
        std::vector<char> excluded(targets.size());
        for (std::size_t i = 0; i < nominal.size(); ++i) {
            const auto& n = nominal[i];
            for (const auto& zone : zones) {
                excluded[n.channel] |= std::visit([&](const auto& z) {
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
        if (count == 0 || count == static_cast<std::ptrdiff_t>(nominal.size())) return;
        redistribute(excluded);
    }

    // Channel indices include LFE. Priority groups only contain full-band speakers.
    void redistribute(std::span<const char> excluded) {
        moved.assign(power.size(), 0.0);
        for (std::size_t i = 0; i < nominal.size(); ++i) {
            for (const auto& group : groups[i]) {
                const auto kept = std::count_if(group.begin(), group.end(), [&](auto j) {
                    return !excluded[nominal[j].channel];
                });
                if (!kept) continue;
                for (const auto j : group)
                    if (!excluded[nominal[j].channel])
                        moved[nominal[j].channel] += power[nominal[i].channel] / double(kept);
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
    void via_polar(const AdmCartesianState& state, Gains& out) {
        const auto& e = state.extent;
        const auto [p, size] = ear::conversion::extentCartToPolar({state.x, state.y, state.z},
                                                                  {e.width, e.height, e.depth});
        const auto distance = std::max({std::abs(state.x), std::abs(state.y), std::abs(state.z)});
        gains(p.azimuth, p.elevation, state.gain * share(state.diffuse), out, {size.width, size.height, size.depth},
              distance);
    }

    void gains(const AdmCartesianState& state, Gains& out) {
        if (!allocentric) return via_polar(state, out);
        allocentric->gains(state, direct);
        direct_gains(state.gain * share(state.diffuse), out);
    }

    struct PointPanning {
        double snap_chord{};
        bool arc_cap{};
        std::vector<char> excluded;
        PointSpread spread{};
        PointRadius radius{};
        std::optional<detail::AdmScreenEdges> reference{};
#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
        const detail::psr::Motion::Window* window{};
        unsigned track{};
#endif
    };

    // OOA screen mapping is local to the authored rectangle. Positions
    // outside it keep their direction and their normal snap candidates.
    bool place_point(const PointPanning& controls, double& az, double& el) const {
        if (!controls.reference || !contains(*controls.reference, az, el)) return false;
        const auto& from = *controls.reference;
        const auto fraction = [](double angle, double half) {
            return half > 0 ? std::clamp(0.5 + 0.5 * (angle / half), 0.0, 1.0) : 0.5;
        };
        az = std::lerp(screen->right_azimuth, screen->left_azimuth, fraction(az, from.left_azimuth));
        el = std::lerp(screen->bottom_elevation, screen->top_elevation, fraction(el, from.top_elevation));
        return true;
    }

    std::optional<std::pair<double, double>> point_angles(const ObjectState& state, const PointPanning& controls,
                                                          const PhysicalRamp& path) const {
        const auto p = state.position;
        const auto scale = std::max({std::abs(p.x), std::abs(p.y), std::abs(p.z)});
        if (scale == 0.0) return std::nullopt;
        auto [az, el] = detail::polar_angles({p.x / scale, p.y / scale, p.z / scale});
        // A rectangular spread is oriented along the path's meridian. At
        // a pole recover it from the authored endpoints, even after a seek.
        if (psr_motion && !controls.arc_cap && controls.spread.second > 0 &&
            p.x == 0 && p.y == 0 && path.begin_sample < path.end_sample) {
            const auto& a = path.first.position;
            const auto& b = path.last.position;
            const auto& axis = (a.x || a.y) ? a : b;
            if (axis.x || axis.y) az = std::atan2(-axis.x, axis.y) * 180 / std::numbers::pi;
        }
        const bool linked = place_point(controls, az, el);
        if (controls.snap_chord > 0) {
            if (const auto* speaker = lock(unit_vector(az, el), AdmChannelLock{controls.snap_chord},
                                           controls.excluded, 1e-12, linked)) {
                az = speaker->azimuth;
                el = speaker->elevation;
            }
        }
        return std::pair{az, el};
    }

    auto point_angles(const MonoObject& object, const PointPanning& controls, std::int64_t sample) const {
        // Point controls require physical motion throughout the frame.
        const auto& ramp = std::get<PhysicalRamp>(motion_at(object, sample));
        return point_angles(sample_physical(ramp, sample), controls, ramp);
    }

    struct PhysicalSpan {
        const MonoObject& object;
        std::int64_t end; // Next angular, radial or matrix boundary, or frame end.
    };

    void gains(const ObjectState& state, Gains& out, const PointPanning& controls, const PhysicalRamp& path,
               PhysicalSpan span, std::int64_t sample) {
        if (part == Part::diffuse) { // Physical objects have no diffuse part.
            std::fill(out.begin(), out.end(), 0.0f);
            return;
        }
        const auto apply_psr = [&](const detail::PsrExtentPower& result) {
            power.resize(targets.size());
            for (std::size_t c = 0; c < targets.size(); ++c) power[c] = result.power[targets[c]];
            if (!controls.excluded.empty()) redistribute(controls.excluded);
            power_gains(state.gain / result.scale_radius, out);
        };
#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
        if (controls.window) return apply_psr(controls.window->at(controls.track, sample));
#endif
        const auto angles = point_angles(state, controls, path);
        if (!angles) throw RenderError::undefined_physical_direction;
        const auto [az, el] = *angles;
        const auto& spread = controls.spread;
        const double arc = controls.arc_cap ? spread.first : 0;
        const AdmExtent extent{controls.arc_cap ? spread.second : spread.first, spread.second, 0};
        const auto& radial = controls.radius;
        const bool interval = radial.radius != radial.radius_aux;
        if (psr_motion) {
            const auto& result = psr_motion->get(az, el, controls.arc_cap, spread, radial, sample, span.end,
                [&](std::int64_t at) { return point_angles(span.object, controls, at); });
            return apply_psr(result);
        }
        // OOA radial rule: EAR distance-dependent width inside the unit
        // sphere, inverse-distance pressure outside. Average endpoint
        // powers for radial spread, including at the listener.
        if (!arc && !interval && controls.excluded.empty()) {
            gains(az, el, state.gain / std::max(1.0, radial.radius), out, extent, std::min(1.0, radial.radius));
            return;
        }
        // OOA's arc/cap rule uses equal-power midpoint quadrature at
        // constant latitude. The circular cap uses the EAR polar panner.
        const auto steps = std::max(1, static_cast<int>(std::ceil(arc / 10.0)));
        power.assign(targets.size(), 0.0);
        // Keep the common attenuation out of the squared terms. A large
        // source gain and a large radius can have a finite, audible ratio.
        const double scale_radius = std::max(1.0, std::min(radial.radius, radial.radius_aux));
        const auto add_radius = [&](double radius) {
            const double gain = scale_radius / std::max(1.0, radius);
            for (int i = 0; i < steps; ++i) {
                const auto sample = std::remainder(az + arc * ((i + .5) / steps - .5), 360.0);
                calculate(sample, el, gain, extent, std::min(1.0, radius));
                for (std::size_t c = 0; c < power.size(); ++c)
                    power[c] += direct[c] * direct[c] / (interval ? 2 * steps : steps);
            }
        };
        add_radius(radial.radius);
        if (interval) add_radius(radial.radius_aux);
        if (!controls.excluded.empty()) redistribute(controls.excluded);
        power_gains(state.gain / scale_radius, out);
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

    static bool same_position(CartesianPosition a, CartesianPosition b) {
        return a.x == b.x && a.y == b.y && a.z == b.z;
    }

    void render(const PhysicalRamp& ramp, const float* input, ObjectBuffer& out,
                std::int64_t origin, std::int64_t sample, std::int64_t stop, const PointPanning& controls,
                PhysicalSpan span, ObjectGains smoothing) {
        physical_values.resize(targets.size());
        auto& values = physical_values;
        // A gain-only fade reuses the same directional powers for this
        // control interval. Keep gain interpolation and smoothing sample-exact.
        const bool fixed_psr = psr_motion && part == Part::direct &&
                               same_position(ramp.first.position, ramp.last.position);
        const auto first = sample;
        for (; sample < std::min(stop, ramp.end_sample); ++sample) {
            const auto state = sample_physical(ramp, sample);
            if (fixed_psr && sample != first) {
                const auto& radius = controls.radius;
                power_gains(state.gain / std::max(1.0, std::min(radius.radius, radius.radius_aux)), values);
            } else {
                gains(state, values, controls, ramp, span, sample);
            }
            out.physical(input, sample - origin, 1, values, smoothing);
        }
        if (sample < stop) {
            gains(ramp.last, values, controls, ramp, span, sample);
            out.physical(input, sample - origin, stop - sample, values, smoothing);
        }
        // A subsequent frame may enable smoothing after an instantaneous step.
        if (smoothing.lambda == 0.0 && !smoothing.previous.empty())
            std::ranges::copy(values, smoothing.previous.begin());
    }

    // IAMF positions take the panning of their polar or Cartesian position at
    // the sample, as ADM point sources without other processing.
    void gains(const IamfPositionRamp& ramp, std::int64_t sample, Gains& out) {
        const auto p = iamf_position_at(ramp, sample);
        if (ramp.coordinates == IamfCoordinates::polar)
            gains(AdmPolarState{p[0], p[1], p[2]}, out);
        else
            via_polar(AdmCartesianState{p[0], p[1], p[2]}, out);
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

    struct Cursor {
        PointPanning panning;
        std::span<const PointSpread> spreads;
        std::span<const PointRadius> radii;
        const ObjectMotion* active{};
        std::span<const ObjectMotion> updates;
        ObjectGains smoothing{};
    };

    std::optional<detail::AdmScreenEdges> point_reference(const PointGeometry& geometry) const {
        if (!geometry.screen || !screen) return {};
        const auto& ref = *geometry.screen;
        const double w = ref.width_azimuth / 2;
        const double a = w * std::numbers::pi / 180;
        const double h = w == 90 ? 90 : std::atan2(std::sin(a), ref.aspect_ratio * std::cos(a))
                                           * 180 / std::numbers::pi;
        return detail::AdmScreenEdges{w, -w, -h, h};
    }

    void prepare(Cursor& cursor, const SceneElement& element, const MonoObject& object,
                 const SceneFrame& frame, const RenderedAudio& out, const History& prior, PendingGains& next) {
        auto& [panning, spreads, radii, active, updates, smoothing] = cursor;
        const auto& last = object.updates.empty() ? object.initial : object.updates.back();
        if (std::holds_alternative<PhysicalRamp>(last)) {
            const auto id = element.id;
            auto& row = next.add(id);
            const auto lambda = frame.gain_smoothing(id);
            const auto it = lambda != 0.0 ? prior.find(id) : prior.end();
            if (it != prior.end() && !frame.gain_history_resets().contains(id))
                row = it->second;
            else
                row.assign(targets.size(), 0.0);
            smoothing = {lambda, row};
        }
        active = &object.initial;
        updates = object.updates;
        const auto& controls = element.point_controls;
        const auto& geometry = element.point_geometry;
        if (geometry) {
            radii = geometry->radii;
            panning.reference = point_reference(*geometry);
        }
        if (controls) {
            // The cap's angular radius is half its aperture. Compare unit
            // vectors by chord length, independent of loudspeaker distance.
            panning.snap_chord = 2 * std::sin(controls->snap_angle * std::numbers::pi / 720);
            panning.arc_cap = controls->arc_cap;
            spreads = controls->spreads;
            for (const auto& speaker : controls->excluded) {
                const auto pos = detail::mix_output(controls->excluded, out.layout, speaker);
                if (pos == out.layout.end()) continue;
                const auto channel = static_cast<std::size_t>(pos - out.layout.begin());
                const auto feed = static_cast<std::size_t>(std::ranges::find(targets, channel) - targets.begin());
                if (panning.excluded.empty()) panning.excluded.resize(targets.size());
                panning.excluded[feed] = true;
                if (smoothing.lambda) smoothing.previous[feed] = 0;
            }
        }
    }

    void render(const SceneElement& element, const MonoObject& object, const SceneFrame& frame, ObjectBuffer& buffer,
                RenderedAudio& out, Planes* diffuse_bus, const History& prior, PendingGains& next) {
        part = Part::direct;
        const auto* input = input_of(object, frame, out.info);
        Cursor cursor;
        prepare(cursor, element, object, frame, out, prior, next);
        render_part(cursor, object, input, buffer, out, 0, out.info.sample_count,
                    detail::select_mixes(element, out.layout));
        for (std::size_t c = 0; c < targets.size(); ++c) mix(buffer.planes[c], out.planes[targets[c]]);
        if (!diffuse_motion(object.initial) &&
            std::none_of(object.updates.begin(), object.updates.end(), diffuse_motion))
            return;
        if (!diffuse_bus) throw RenderError::diffuse_without_decorrelation;
        part = Part::diffuse;
        cursor = Cursor{{}, {}, {}, &object.initial, object.updates};
        render_part(cursor, object, input, buffer, out, 0, out.info.sample_count);
        part = Part::direct;
        for (std::size_t c = 0; c < targets.size(); ++c) mix(buffer.planes[c], (*diffuse_bus)[targets[c]]);
    }

    void render_part(Cursor& cursor, const MonoObject& object, const float* input, ObjectBuffer& buffer,
                     const RenderedAudio& out, unsigned first, unsigned limit,
                     std::span<const LayoutMix* const> mixes = {}) {
        auto& [panning, spreads, radii, active, updates, smoothing] = cursor;
        const auto origin = out.info.start_sample;
        auto begin = origin + first;
        const auto render_until = [&](std::int64_t stop) {
            // Updates covered by a matrix still determine the position
            // and ramp phase when ordinary panning resumes.
            while (begin < stop) {
                auto motion_end = stop;
                if (!updates.empty()) {
                    const auto at = std::visit([](const auto& ramp) { return ramp.begin_sample; }, updates.front());
                    if (at <= begin) {
                        active = &updates.front();
                        updates = updates.subspan(1);
                        continue;
                    }
                    motion_end = std::min(stop, at);
                }
                // Geometry and angular controls may change independently,
                // including while a replacement matrix was active.
                // Shared tracks mix in tiles. Their power lookahead
                // can continue up to the next control boundary.
                auto end = mixes.empty() ? origin + out.info.sample_count : stop;
                const auto at_sample = [&](auto& spans, auto& value) {
                    const auto offset = static_cast<std::uint32_t>(begin - origin);
                    while (!spans.empty() && spans.front().end <= offset) spans = spans.subspan(1);
                    value = {};
                    if (spans.empty()) return;
                    const auto& current = spans.front();
                    if (current.begin <= offset) {
                        value = current;
                        end = std::min(end, origin + current.end);
                    } else {
                        end = std::min(end, origin + current.begin);
                    }
                };
                at_sample(spreads, panning.spread);
                at_sample(radii, panning.radius);
                const PhysicalSpan span{object, end};
                end = std::min(end, motion_end);
                std::visit([&](const auto& ramp) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(ramp)>, PhysicalRamp>)
                        render(ramp, input, buffer, origin, begin, end, panning, span, smoothing);
                    else
                        render(ramp, input, buffer, origin, begin, end);
                }, *active);
                begin = end;
            }
        };
        for (const auto* mix : mixes) {
            render_until(origin + mix->begin);
            std::vector<double> row(targets.size());
            for (const auto& term : mix->terms) {
                const auto pos = detail::mix_output(mix->layout, out.layout, mix->layout[term.output]);
                const auto channel = static_cast<std::size_t>(pos - out.layout.begin());
                // The panner can order its channels differently from the host.
                const auto feed = std::ranges::find(targets, channel);
                const auto index = static_cast<std::size_t>(feed - targets.begin());
                if (!panning.excluded.empty() && panning.excluded[index]) continue;
                auto& value = row[index];
                value += term.gain;
                if (!std::isfinite(value)) throw RenderError::numeric_overflow;
            }
            buffer.filter(input, mix->begin, mix->end - mix->begin, row, smoothing);
            begin = origin + mix->end;
        }
        render_until(origin + limit);
    }

    static bool same_grid(const SceneElement& a, const SceneElement& b) {
        const auto& x = *a.point_controls;
        const auto& y = *b.point_controls;
        if (x.arc_cap != y.arc_cap || !std::ranges::equal(x.spreads, y.spreads,
            [](const PointSpread& l, const PointSpread& r) {
                return l.begin == r.begin && l.end == r.end && l.first == r.first && l.second == r.second;
            })) return false;
        const auto& g = a.point_geometry;
        const auto& h = b.point_geometry;
        if (!g || !h) return !g && !h;
        if (g->screen.has_value() != h->screen.has_value()) return false;
        if (g->screen && (g->screen->width_azimuth != h->screen->width_azimuth ||
                          g->screen->aspect_ratio != h->screen->aspect_ratio)) return false;
        return std::ranges::equal(g->radii, h->radii, [](const PointRadius& l, const PointRadius& r) {
            return l.begin == r.begin && l.end == r.end && l.radius == r.radius && l.radius_aux == r.radius_aux;
        });
    }

    struct MotionTracks {
        std::span<const SceneElement> elements;
        unsigned distinct{};
        std::array<const MonoObject*, tracks> paths{};
        std::array<unsigned, tracks> indices{};
#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
        const detail::psr::Motion::Window* prefetched{};
#endif
    };

#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
    // Co-schedule paths only for a single common control interval.
    // Exclusions and smoothing are applied separately in render_tracks.
    const detail::psr::Motion::Window* prefetch_tracks(const MotionTracks& group, const FrameInfo& info, unsigned offset) {
        const auto& first = group.elements.front();
        PointPanning controls;
        controls.arc_cap = first.point_controls->arc_cap;
        controls.spread = first.point_controls->spreads.front();
        if (controls.spread.begin || controls.spread.end != info.sample_count) return nullptr;
        if (const auto& geometry = first.point_geometry) {
            controls.reference = point_reference(*geometry);
            if (!geometry->radii.empty()) {
                controls.radius = geometry->radii.front();
                if (controls.radius.begin || controls.radius.end != info.sample_count) return nullptr;
            }
        }
        return psr_motion->prefetch(group.distinct, info.start_sample + offset, info.sample_count - offset,
            controls.arc_cap, controls.spread, controls.radius, [&](unsigned t, std::int64_t at) {
                return point_angles(*group.paths[t], controls, at);
            });
    }
#endif

    MotionTracks motion_tracks(std::span<const SceneElement> elements, const FrameInfo& info) {
        if (!psr_motion || elements.size() < 2) return {};
        const auto same_path = [](const ObjectMotion& a, const ObjectMotion& b) {
            const auto& x = std::get<PhysicalRamp>(a);
            const auto& y = std::get<PhysicalRamp>(b);
            // At the rear seam atan2 distinguishes the signs of zero.
            const auto bits = [](CartesianPosition p) {
                return std::array{std::bit_cast<std::uint64_t>(p.x), std::bit_cast<std::uint64_t>(p.y),
                                  std::bit_cast<std::uint64_t>(p.z)};
            };
            return x.begin_sample == y.begin_sample && x.end_sample == y.end_sample &&
                   bits(x.first.position) == bits(y.first.position) && bits(x.last.position) == bits(y.last.position);
        };
        MotionTracks group;
        unsigned shared = 0;
        for (unsigned i = 0; i < elements.size() && i < tracks; ++i) {
            const auto& element = elements[i];
            // Held positions and snapped sources already reuse the short
            // direction ring without breaking up their constant-gain spans.
            if (!element.point_controls || element.point_controls->spreads.empty() ||
                element.point_controls->snap_angle || !element.layout_mixes.empty()) break;
            const auto& object = std::get<MonoObject>(element.content);
            const auto& ramp = std::get<PhysicalRamp>(object.initial);
            const auto fixed = [&](const ObjectMotion& update) {
                const auto& next = std::get<PhysicalRamp>(update);
                return same_position(next.first.position, ramp.last.position) &&
                       same_position(next.last.position, ramp.last.position);
            };
            if ((ramp.end_sample <= info.start_sample || same_position(ramp.first.position, ramp.last.position)) &&
                std::ranges::all_of(object.updates, fixed)) break;
            if (i && !same_grid(elements.front(), element)) break;
            const auto paths = std::span(group.paths).first(group.distinct);
            const auto match = std::ranges::find_if(paths, [&](const MonoObject* other) {
                return same_path(object.initial, other->initial) &&
                       std::ranges::equal(object.updates, other->updates, same_path);
            });
            group.indices[i] = static_cast<unsigned>(match - paths.begin());
            if (match != paths.end()) {
                if (group.distinct <= 2) shared = i + 1;
            } else group.paths[group.distinct++] = &object;
            group.elements = elements.first(i + 1);
        }
#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
        if (group.distinct > 1) {
            group.prefetched = prefetch_tracks(group, info, 0);
            if (group.prefetched) return group;
        }
#endif
        // Interleaving unrelated paths can evict ray hints. The direction
        // ring accommodates two recurring paths at a time.
        return {elements.first(shared)};
    }

    // Visit neighbouring spread objects in short time slices. Their powers
    // can share the direction ring, while input, exclusions, gain smoothing
    // and the order of floating-point additions stay local to each object.
    RenderResult render_tracks(const MotionTracks& group, const SceneFrame& frame, ObjectBuffer& buffer,
                               RenderedAudio& out, const History& prior, PendingGains& next) {
        auto elements = group.elements;
        part = Part::direct;
        struct Track {
            Cursor cursor;
            const float* input{};
        };
        std::array<Track, tracks> batch;
        for (unsigned i = 0; i < elements.size(); ++i) {
            const auto& element = elements[i];
            const auto& object = std::get<MonoObject>(element.content);
            auto& track = batch[i];
            // Point controls require physical ramps without IAMF gain tracks.
            track.input = frame.plane(object.signal)->samples.data();
            prepare(track.cursor, element, object, frame, out, prior, next);
        }
        RenderResult failure{};
        for (unsigned offset = 0; offset < out.info.sample_count && !elements.empty();) {
            auto end = offset + std::min(tile, out.info.sample_count - offset);
#if defined(OOA_PSR_DISPATCH) && !defined(OOA_PSR_MOTION_GRID)
            if (group.prefetched) {
                // An undefined direction can stop prefetch. Complete
                // the remaining paths in order without interleaving misses.
                const auto* window = offset ? prefetch_tracks(group, out.info, offset) : group.prefetched;
                end = window ? offset + window->frames : out.info.sample_count;
                for (unsigned i = 0; i < elements.size(); ++i) {
                    auto& panning = batch[i].cursor.panning;
                    panning.window = window;
                    panning.track = group.indices[i];
                }
            }
#endif
            for (unsigned i = 0; i < elements.size(); ++i) {
                auto& track = batch[i];
                try {
                    render_part(track.cursor, std::get<MonoObject>(elements[i].content), track.input, buffer,
                                out, offset, end);
                } catch (RenderError error) {
                    // Earlier elements still take precedence at later samples.
                    failure = {error, {}, elements[i].id};
                    elements = elements.first(i);
                    break;
                }
                for (std::size_t c = 0; c < targets.size(); ++c)
                    for (unsigned j = offset; j < end; ++j)
                        out.planes[targets[c]][j] += buffer.planes[c][j];
            }
            offset = end;
        }
        return failure;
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
// the element's normalisation. Each node uses the target's point panner
// (libear on the named layouts, Shepard on custom arrays). EAR's
// quadrature is a 5200-point spherical 100-design whose source does not state
// terms of use; this one is computed: 51 Gauss-Legendre nodes in
// sin(elevation) by 102 equally spaced azimuths, exact for spherical
// harmonics up to degree 101. LFE outputs take nothing.
struct HoaCalculator {
    struct Node {
        double azimuth, elevation, weight; // Degrees; the weights sum to one.
    };

    explicit HoaCalculator(const PannerLayout& profile)
        : calculator(profile), targets(profile.target_indices), channels(targets.size()) {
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

    PointCalculator calculator;
    std::vector<std::size_t> targets; // Target index of each panner channel.
    std::size_t channels;
    std::vector<Node> quadrature;
    std::vector<double> virtual_gains; // [node][channel], computed on first use.
    // At most one unscaled N3D column per ACN, independent of the subset,
    // signal order and input normalisation of the current element.
    using Harmonic = std::pair<std::uint32_t, std::int32_t>;
    std::map<Harmonic, std::vector<double>> columns;
    std::vector<float> gain;
    using FilterId = std::tuple<ElementId, SignalId, std::uint32_t, std::int32_t, HoaNormalization, double>;
    using History = std::map<FilterId, detail::HoaNfcFilter>;
    std::vector<float> processed;

    static double norm(HoaNormalization normalization, std::uint32_t n, std::uint32_t m) {
        const double sn3d = detail::sn3d_factor(n, m);
        if (normalization == HoaNormalization::n3d) return std::sqrt(2.0 * n + 1) * sn3d;
        if (normalization == HoaNormalization::sn3d) return sn3d;
        // FuMa (BS.2076-2 section 9.2), relative to SN3D, orders up to 3.
        static constexpr double fuma[4][4]{{0.70710678118654752, 0, 0, 0},
                                           {1, 1, 0, 0},
                                           {1, 1.15470053837925153, 1.15470053837925153, 0},
                                           {1, 1.18585412256843390, 1.34164078649987382, 1.26491106406735174}};
        return fuma[n][m] * sn3d;
    }

    void prepare(const HoaScene& hoa) {
        std::vector<HoaComponent> missing;
        std::uint32_t top = 0;
        for (const auto& c : hoa.components) {
            if (columns.contains({c.order, c.degree})) continue;
            missing.push_back(c);
            top = std::max(top, c.order);
        }
        if (missing.empty()) return;
        if (virtual_gains.empty()) {
            std::vector<double> gains;
            gains.reserve(quadrature.size() * channels);
            std::vector<double> direct(channels), diffuse(channels);
            for (const auto& node : quadrature) {
                try {
                    calculator.calculate(node.azimuth, node.elevation, 1, {}, 1, direct, diffuse);
                } catch (const ear::invalid_argument&) {
                    throw RenderError::unsupported_hoa;
                }
                gains.insert(gains.end(), direct.begin(), direct.end());
            }
            virtual_gains.swap(gains);
        }
        const std::size_t count = missing.size();
        std::vector<double> d(channels * count), y(count), legendre((top + 1) * (top + 1));
        for (std::size_t p = 0; p < quadrature.size(); ++p) {
            const auto& node = quadrature[p];
            const detail::N3dBasis basis(top, node.azimuth, node.elevation, legendre);
            for (std::size_t k = 0; k < count; ++k) y[k] = basis(missing[k].order, missing[k].degree);
            const double* g = &virtual_gains[p * channels];
            for (std::size_t ch = 0; ch < channels; ++ch)
                for (std::size_t k = 0; k < count; ++k) d[ch * count + k] += quadrature[p].weight * g[ch] * y[k];
        }
        // Bound quadrature roundoff before normalisation. For example,
        // a vertical dipole has zero projection on a horizontal ring.
        const double tolerance = quadrature.size() * std::numeric_limits<double>::epsilon();
        for (std::size_t k = 0; k < count; ++k) {
            std::vector<double> column(channels);
            for (std::size_t ch = 0; ch < channels; ++ch) {
                const double v = d[ch * count + k];
                column[ch] = std::abs(v) <= tolerance ? 0 : v;
            }
            columns.emplace(Harmonic{missing[k].order, missing[k].degree}, std::move(column));
        }
    }

    void render(ElementId id, const HoaScene& hoa, const SceneFrame& frame, RenderedAudio& out,
                double playback_m, const History& prior, History& next) {
        // Resolve the filters even for components with zero projection on
        // this layout. A new signal or encoding starts with silent history.
        std::vector<detail::HoaNfcFilter*> filters;
        if (hoa.nfc_ref_dist != 0 && hoa.nfc_ref_dist != playback_m) {
            filters.reserve(hoa.components.size());
            for (const auto& c : hoa.components) {
                const FilterId key{id, c.signal, c.order, c.degree, hoa.normalization, hoa.nfc_ref_dist};
                const auto previous = prior.find(key);
                auto filter = previous == prior.end()
                    ? detail::HoaNfcFilter::create(c.order, out.info.sample_rate, hoa.nfc_ref_dist, playback_m)
                    : std::optional{previous->second};
                if (!filter) throw RenderError::unsupported_hoa;
                filters.push_back(c.order ? &next.emplace(key, *filter).first->second : nullptr);
            }
        }
        prepare(hoa);
        // N3D components are orthonormal under the sphere average. The
        // quadrature integrates their products exactly (degree <= 62).
        double power = 0;
        for (const auto& c : hoa.components)
            for (const auto v : columns.at({c.order, c.degree})) power += v * v;
        if (power == 0) return;
        const double scale = 1 / std::sqrt(power);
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
        for (std::size_t k = 0; k < hoa.components.size(); ++k) {
            const auto& c = hoa.components[k];
            const auto& signal = frame.plane(c.signal)->samples;
            auto* filter = filters.empty() ? nullptr : filters[k];
            const auto* input = &signal;
            if (filter || c.gain != 1. || !gain.empty()) {
                // Keep the shared PCM and normalised matrix intact. Feed
                // the IIR each component's gained input, advancing with
                // silence during mute and codec padding.
                const auto begin = filter ? info.codec_valid.begin.value_or(0) : 0;
                const auto end = filter ? info.codec_valid.end.value_or(info.sample_count) : info.sample_count;
                processed.resize(signal.size());
                for (std::size_t n = 0; n < signal.size(); ++n) {
                    double x = 0;
                    if (n >= begin && n < end) {
                        x = signal[n] * c.gain;
                        if (!gain.empty()) x *= gain[n];
                    }
                    const double y = filter ? filter->process(x) : x;
                    if (!(std::abs(y) <= std::numeric_limits<float>::max())) throw RenderError::numeric_overflow;
                    processed[n] = static_cast<float>(y);
                }
                input = &processed;
            }
            const auto& column = columns.at({c.order, c.degree});
            const auto m = static_cast<std::uint32_t>(std::abs(c.degree));
            const double conversion = norm(HoaNormalization::n3d, c.order, m) / norm(hoa.normalization, c.order, m);
            for (std::size_t ch = 0; ch < channels; ++ch) {
                const auto coefficient = static_cast<float>(column[ch] * scale * conversion);
                if (coefficient == 0) continue;
                mix(*input, out.planes[targets[ch]], coefficient);
            }
        }
    }
};

} // namespace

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

namespace {

// A custom target has no common-pack downmix matrix. Keep exact labels,
// then prefer a unique full-band speaker within the authored polar bounds.
void PolarScene::direct(const AdmDirectSpeaker& source, const ear::PolarSpeakerPosition& p,
                        std::span<double> out) const {
    std::ranges::fill(out, 0.);
    const auto& labels = source.speaker_labels;
    if (source.common_pack_id && labels.empty()) throw RenderError::unsupported_adm_direct_speaker;
    if (const auto low = detail::adm_lfe_role(source)) {
        auto it = std::ranges::find(speakers, *low, &Speaker::role);
        if (it == speakers.end() && *low == SpeakerRole::lfe2)
            it = std::ranges::find(speakers, SpeakerRole::lfe, &Speaker::role);
        if (it != speakers.end()) out[it - speakers.begin()] = 1;
        return;
    }
    for (const auto& raw : labels) {
        const auto label = detail::normalise_speaker_label(raw);
        if (label.empty()) continue;
        for (const auto& feed : feeds) {
            const auto role = speakers[feed.channel].role;
            // OOA nominal top pairs are U±030 in front and U±135 behind.
            const bool rear = role == SpeakerRole::top_rear_left || role == SpeakerRole::top_rear_right;
            if (detail::speaker_label(role, rear) == label) {
                out[feed.channel] = 1;
                return;
            }
        }
    }
    if (p.distance == 0) throw RenderError::undefined_physical_direction;
    constexpr double tol = 1e-5;
    const auto direction = unit_vector(p.azimuth, p.elevation);
    if (source.distance_min.value_or(p.distance) <= 1 + tol && source.distance_max.value_or(p.distance) >= 1 - tol) {
        double best = std::numeric_limits<double>::infinity(), next = best;
        std::size_t channel{};
        for (const auto& feed : feeds) {
            const auto& q = *speakers[feed.channel].position;
            if (q.elevation < source.elevation_min.value_or(p.elevation) - tol ||
                q.elevation > source.elevation_max.value_or(p.elevation) + tol ||
                (std::abs(q.elevation) < 90 - tol &&
                 !inside_angle_range(q.azimuth, source.azimuth_min.value_or(p.azimuth),
                                     source.azimuth_max.value_or(p.azimuth), tol))) continue;
            const auto d = separation(feed.direction, direction);
            if (d < best) {
                next = best;
                best = d;
                channel = feed.channel;
            } else next = std::min(next, d);
        }
        if (best + tol < next) {
            out[channel] = 1;
            return;
        }
    }
    pan(p.azimuth, p.elevation, 1, out);
}

struct AdmDirectCalculator {
    explicit AdmDirectCalculator(const PannerLayout& profile)
        : polar(std::get_if<PolarScene>(&profile.layout)), targets(profile.target_indices),
          gains(targets.size()), screen(profile.screen) {
        if (const auto* layout = std::get_if<ear::Layout>(&profile.layout)) {
            calculator.emplace(*layout);
            if (profile.adm_allocentric_direct) allocentric.emplace(*layout, screen);
        }
    }

    const PolarScene* polar;
    std::optional<ear::GainCalculatorDirectSpeakers> calculator;
    std::optional<detail::AllocentricDirectPanner> allocentric;
    std::vector<std::size_t> targets;
    std::vector<double> gains;
    std::optional<detail::AdmScreenEdges> screen; // Of the reproduction screen.

    void via_polar(const AdmDirectSpeaker& speaker) {
        if (speaker.requires_cartesian_routing()) throw RenderError::unsupported_adm_direct_speaker;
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
        if (polar) return polar->direct(speaker, position, gains);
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
            calculator->calculate(metadata, gains, [](const ear::Warning&) {});
        } catch (const ear::adm_error&) {
            // The pinned calculator rejects an absent common-pack label before
            // resolving routes, and reports an origin only if fallback is needed.
            if (speaker.common_pack_id && speaker.speaker_labels.empty())
                throw RenderError::unsupported_adm_direct_speaker;
            throw RenderError::undefined_physical_direction;
        } catch (const ear::invalid_argument&) {
            throw RenderError::unsupported_adm_direct_speaker;
        }
    }

    void render(const AdmDirectSpeaker& speaker, const SceneFrame& frame, RenderedAudio& out) {
        if (speaker.cartesian && allocentric) allocentric->gains(speaker, gains);
        else via_polar(speaker);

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

// Identity routes bypass the panner. Missing roles use the same direct
// calculator as ADM, with a direction but no authored pack or labels.
void render_bed(const DirectSpeakers& bed, const SceneFrame& frame, RenderedAudio& out,
                AdmDirectCalculator* fallback) {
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
        const auto& source = bed.layout[i];
        const auto& signal = frame.plane(bed.signals[i])->samples;
        const auto add = [&](std::size_t channel, float weight) {
            auto& plane = out.planes[channel];
            if (gain.empty()) {
                mix(signal, plane, weight);
            } else {
                for (std::size_t n = 0; n < signal.size(); ++n)
                    plane[n] += signal[n] * gain[n] * weight;
            }
        };
        const auto target = std::find_if(out.layout.begin(), out.layout.end(), [&](const Speaker& speaker) {
            return speaker.role == role && speaker.custom_id == source.custom_id;
        });
        if (target != out.layout.end()) {
            add(target - out.layout.begin(), 1.0f);
            continue;
        }
        if (!fallback) throw RenderError::missing_speaker;
        if (role == SpeakerRole::lfe || role == SpeakerRole::lfe2) {
            // LFE has no directional fallback, even for a positioned subwoofer.
            const auto sub = std::ranges::find(out.layout, SpeakerRole::lfe, &Speaker::role);
            if (sub != out.layout.end()) add(sub - out.layout.begin(), 1.0f);
            continue;
        }
        const auto direction = detail::bed_direction(source, role);
        if (!direction) throw RenderError::missing_speaker;
        if (fallback->polar) {
            fallback->polar->pan(direction->azimuth, direction->elevation, 1, fallback->gains);
        } else {
            ear::DirectSpeakersTypeMetadata metadata;
            metadata.position = ear::PolarSpeakerPosition{direction->azimuth, direction->elevation, 1.};
            fallback->calculator->calculate(metadata, fallback->gains, [](const ear::Warning&) {});
        }
        for (std::size_t c = 0; c < fallback->targets.size(); ++c)
            if (fallback->gains[c] != 0.0)
                add(fallback->targets[c], static_cast<float>(fallback->gains[c]));
    }
}

// A seek point shares the qualified geometry. Its mutable libear calculators
// and HOA tables are private and built only when rendering resumes.
template <class Calculator>
struct Panner {
    std::shared_ptr<const PannerLayout> layout;
    std::unique_ptr<Calculator> calculator;

    explicit Panner(std::shared_ptr<const PannerLayout> profile)
        : layout(std::move(profile)), calculator(std::make_unique<Calculator>(*layout)) {}
    Panner(const Panner& source) : layout(source.layout) {}

    Calculator& get() {
        if (!calculator) calculator = std::make_unique<Calculator>(*layout);
        return *calculator;
    }
};

} // namespace

struct EarRenderer::ObjectPanner : Panner<ObjectCalculator> {
    using Panner::Panner;
    ObjectPanner(const ObjectPanner& source) : Panner(source), history(source.history) {}
    ObjectCalculator::History history, spare;

    // Keep only the current block size. Clones carry the committed gains.
    struct Buffers {
        std::uint32_t samples{};
        std::optional<ObjectBuffer> object;
        RenderedAudio output{};
    } buffers;
};
struct EarRenderer::AdmDirectPanner : Panner<AdmDirectCalculator> {
    using Panner::Panner;
};
struct EarRenderer::HoaDecoder : Panner<HoaCalculator> {
    HoaDecoder(std::shared_ptr<const PannerLayout> profile, double radius)
        : Panner(std::move(profile)), playback_m(radius) {}
    double playback_m;
    HoaCalculator::History history;
};

EarRenderer::EarRenderer(SpeakerLayout target, std::uint32_t sample_rate, std::uint64_t epoch,
                         const EarRendererOptions& options)
    : target_(std::move(target)), sample_rate_(sample_rate), epoch_(epoch), adapt_bed_(options.adapt_bed) {
    if (auto layout = panner_layout(target_, options)) {
        layout->adm_allocentric = options.adm_allocentric;
        layout->adm_allocentric_direct = options.adm_allocentric_direct;
        layout->psr_5_1 = options.psr_5_1;
        if (options.psr_auto) {
            layout->psr_auto = auto_layout(target_);
            if (!layout->psr_auto) return;
        }
        if (options.screen) layout->screen = detail::adm_screen_edges(*options.screen);
        auto profile = std::make_shared<const PannerLayout>(std::move(*layout));
        const auto* named = std::get_if<ear::Layout>(&profile->layout);
        try {
            auto panner = std::make_unique<ObjectPanner>(profile);
            if (!named || panner->get().reproduces_speaker_directions(*named)) {
                objects_ = std::move(panner);
                hoa_ = std::make_unique<HoaDecoder>(profile, options.hoa_playback_distance_m);
            }
        } catch (const ear::invalid_argument&) {
            // The backend found an uncovered direction during setup. Native
            // bed routing remains available on this validated target.
        }
        if (options.decorrelate)
            decorrelator_ = std::make_unique<Decorrelator>(*named, profile->target_indices, target_.size());
        adm_direct_ = std::make_unique<AdmDirectPanner>(std::move(profile));
    }
}

EarRenderer::EarRenderer(const EarRenderer& source, std::uint64_t new_epoch)
    : target_(source.target_), sample_rate_(source.sample_rate_), epoch_(new_epoch), next_sample_(source.next_sample_),
      adapt_bed_(source.adapt_bed_), mix_history_(source.mix_history_) {
    if (source.objects_) objects_ = std::make_unique<ObjectPanner>(*source.objects_);
    if (source.adm_direct_) adm_direct_ = std::make_unique<AdmDirectPanner>(*source.adm_direct_);
    if (source.hoa_) hoa_ = std::make_unique<HoaDecoder>(*source.hoa_);
    if (source.decorrelator_) decorrelator_ = std::make_unique<Decorrelator>(*source.decorrelator_);
}

EarRenderer::~EarRenderer() = default;

std::unique_ptr<EarRenderer> EarRenderer::clone(std::uint64_t new_epoch) const {
    if (drained_) return {};
    return std::unique_ptr<EarRenderer>(new EarRenderer(*this, new_epoch));
}

RendererSetup EarRenderer::create(SpeakerLayout target, std::uint32_t sample_rate, std::uint64_t epoch,
                                  EarRendererOptions options) {
    if (!validate_layout(target)) return {RenderError::invalid_layout, {}};
    if (sample_rate == 0) return {RenderError::invalid_sample_rate, {}};
    if (options.screen && !is_valid(*options.screen)) return {RenderError::invalid_screen, {}};
    if (options.hoa_playback_distance_m != 0 && !detail::HoaNfcFilter::valid_radius(options.hoa_playback_distance_m))
        return {RenderError::unsupported_hoa, {}};
    try {
        if (options.psr_5_1) {
            const auto standard = make_layout(LayoutPreset::surround_5_1);
            const auto same_direction = [](const Speaker& a, const Speaker& b) {
                return a.role == b.role && (a.role == SpeakerRole::lfe ||
                    (a.position->azimuth == b.position->azimuth && a.position->elevation == b.position->elevation));
            };
            if (!std::ranges::equal(target, standard, same_direction))
                return {RenderError::unsupported_object_layout, {}};
        }
        auto renderer =
            std::unique_ptr<EarRenderer>(new EarRenderer(std::move(target), sample_rate, epoch, options));
        if ((options.adm_allocentric || options.psr_auto || options.psr_5_1) && !renderer->supports_objects())
            return {RenderError::unsupported_object_layout, {}};
        if ((options.decorrelate || options.adapt_bed || options.adm_allocentric_direct) &&
            !renderer->supports_adm_direct_speakers())
            return {RenderError::unsupported_object_layout, {}};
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

// The C host owns a copy of every sample before returning these planes.
void recycle_output(EarRenderer& renderer, RenderedAudio&& audio) noexcept {
    if (renderer.objects_) renderer.objects_->buffers.output = std::move(audio);
}

RenderResult EarRenderer::process(const SceneFrame& frame) {
    return process_with_levels(frame, nullptr);
}

RenderResult EarRenderer::process_with_levels(const SceneFrame& frame, detail::MixLevels* levels) {
    double gain = 1;
    if (!frame.output_gains().empty()) {
        const auto channels = std::ranges::count_if(target_, [](const Speaker& s) {
            return s.role != SpeakerRole::lfe && s.role != SpeakerRole::lfe2;
        });
        gain = frame.output_gain(static_cast<std::size_t>(channels));
    }
    auto mixed = detail::apply_layout_mixes(frame, target_, mix_history_.get());
    if (mixed.error != RenderError::none) return {mixed.error, {}};
    auto result = process_continuing(mixed.frame ? *mixed.frame : frame, *this, gain, levels);
    if (result.audio) mix_history_ = std::move(mixed.history);
    return result;
}

RenderResult EarRenderer::process_continuing(const SceneFrame& frame, const EarRenderer& previous, double output_gain,
                                             detail::MixLevels* levels) {
    const auto& data = frame.data();
    const auto& info = data.info;
    if (drained_) return {RenderError::drained, {}};
    if (epoch_ != info.epoch) return {RenderError::epoch_mismatch, {}};
    if (sample_rate_ != info.sample_rate) return {RenderError::sample_rate_mismatch, {}};
    if (next_sample_ && *next_sample_ != info.start_sample) return {RenderError::discontinuity, {}};
    RenderedAudio out{};
    if (objects_) {
        auto& buffers = objects_->buffers;
        if (buffers.samples != info.sample_count) buffers = {info.sample_count};
        out = std::move(buffers.output);
    }
    out.info = info;
    out.layout = target_;
    out.planes.resize(target_.size());
    for (auto& plane : out.planes) plane.assign(info.sample_count, 0.0f);
    std::optional<Planes> diffuse;
    if (decorrelator_) diffuse.emplace(target_.size(), std::vector<float>(info.sample_count));
    // Commit only after all elements and the decorrelator have succeeded.
    // Objects absent from this frame release their history at the same point.
    ObjectCalculator::PendingGains next_gains;
    if (objects_) next_gains.spare.swap(objects_->spare);
    HoaCalculator::History next_filters;
    auto pending = std::span(data.elements);
    while (!pending.empty()) {
        const auto& element = pending.front();
        try {
            if (const auto* object = std::get_if<MonoObject>(&element.content)) {
                if (!objects_) return {RenderError::unsupported_object_layout, {}, element.id};
                auto& calculator = objects_->get();
                auto& buffer = objects_->buffers.object;
                if (!buffer) buffer.emplace(target_.size(), info.sample_count);
                if (const auto group = calculator.motion_tracks(pending, info); !group.elements.empty()) {
                    auto result = calculator.render_tracks(group, frame, *buffer, out,
                                                           previous.objects_->history, next_gains);
                    if (result.error != RenderError::none) return result;
                    pending = pending.subspan(group.elements.size());
                    continue;
                }
                calculator.render(element, *object, frame, *buffer, out, diffuse ? &*diffuse : nullptr,
                                  previous.objects_->history, next_gains);
            } else if (const auto* bed = std::get_if<DirectSpeakers>(&element.content)) {
                render_bed(*bed, frame, out, adapt_bed_ ? &adm_direct_->get() : nullptr);
            } else if (const auto* hoa = std::get_if<HoaScene>(&element.content)) {
                if (!hoa_) return {RenderError::unsupported_hoa, {}, element.id};
                hoa_->get().render(element.id, *hoa, frame, out, hoa_->playback_m,
                                   previous.hoa_->history, next_filters);
            } else {
                if (!adm_direct_) return {RenderError::unsupported_adm_direct_speaker, {}, element.id};
                adm_direct_->get().render(std::get<AdmDirectSpeaker>(element.content), frame, out);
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
        pending = pending.subspan(1);
    }
    // Commit the current presentation level before delay and FIR history.
    // A later gain change must leave samples already in the filters intact.
    if (!apply_output_gain(out.planes, output_gain) ||
        (diffuse && output_gain != 1.0 && !apply_output_gain(*diffuse, output_gain)))
        return {RenderError::numeric_overflow, {}};
    // DTS-UHD scenes use direct feeds. Processing before the optional
    // delay also keeps each gain attached to its original input sample.
    if (levels && !levels->apply(out)) return {RenderError::numeric_overflow, {}};
    if (decorrelator_) {
        auto history = decorrelator_->apply(out.planes, *diffuse);
        if (!history) return {RenderError::numeric_overflow, {}};
        decorrelator_->history = std::move(*history);
    }
    if (objects_) {
        objects_->spare.swap(objects_->history);
        objects_->history.swap(next_gains.rows);
        // Retain at most one spare row per currently active physical object.
        while (objects_->spare.size() > objects_->history.size())
            objects_->spare.erase(objects_->spare.begin());
    }
    if (hoa_) hoa_->history.swap(next_filters);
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
        drain();
        return {RenderError::none, {}};
    }
    const auto tail = tail_samples();
    FrameInfo info{epoch_, sample_rate_, *next_sample_, tail, {}};
    RenderedAudio out{info, target_, Planes(target_.size(), std::vector<float>(tail))};
    if (!decorrelator_->apply(out.planes, Planes(target_.size(), std::vector<float>(tail))))
        return {RenderError::numeric_overflow, {}};
    drain();
    return {RenderError::none, std::move(out)};
}

void EarRenderer::reset(std::uint64_t epoch) noexcept {
    epoch_ = epoch;
    next_sample_.reset();
    drained_ = false;
    mix_history_.reset();
    if (objects_) {
        objects_->history.clear();
        objects_->spare.clear();
        objects_->buffers = {};
    }
    if (hoa_) hoa_->history.clear();
    if (decorrelator_) decorrelator_->clear();
}

} // namespace ooa
