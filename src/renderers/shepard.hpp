// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>

namespace ooa::detail {

inline void normalize_power(std::span<double> gains) {
    double energy{};
    for (double v : gains) energy += v * v;
    const double factor = 1 / std::sqrt(energy);
    for (auto& v : gains) v *= factor;
}

// Shepard weights on a unit sphere. Squared chord lengths retain precision
// near a speaker. An omitted channel (e.g. LFE) receives no directional gain.
template<class Feeds, class Include>
bool shepard_gains(const Feeds& feeds, Include include, std::array<double, 3> source,
                   double blur, bool snap, std::span<double> weights) {
    const double radius = std::hypot(source[0], source[1], source[2]);
    if (radius > 1 || (snap && radius > 0))
        for (auto& component : source) component /= radius;
    constexpr double infinity = std::numeric_limits<double>::infinity();
    double nearest = infinity;
    std::ranges::fill(weights, infinity);
    for (const auto& feed : feeds) {
        if (!include(feed)) continue;
        double d = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const double delta = feed.direction[i] - source[i];
            d += delta * delta;
        }
        weights[feed.channel] = d;
        nearest = std::min(nearest, d);
    }
    if (nearest == infinity) return false;
    const bool direct = snap || nearest + blur <= 1e-24;
    for (double& d : weights)
        d = direct ? double(d <= nearest + 1e-14) : (nearest + blur) / (d + blur);
    normalize_power(weights);
    return true;
}

} // namespace ooa::detail
