// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>
#include <algorithm>
#include <cmath>

namespace ooa::detail {

// OOA room v1. Each format supplies an already warped depth. Positive
// balance moves the source towards the rear wall, negative to the front.
inline double balanced_y(double y, double balance) noexcept {
    return (1 - std::abs(balance)) * y + std::max(balance, 0.);
}

inline double balanced_y(double y, double z, double listener, double top_bottom) noexcept {
    return balanced_y(y, std::lerp(listener, top_bottom, std::abs(z)));
}

// ETSI TS 103 448 tables A.1 and 7. Count middle-layer surrounds
// (including wides) and upper speakers in the playback layout.
struct TrimLayout {
    unsigned mid{}, top{};

    constexpr unsigned config() const noexcept {
        const unsigned row = mid == 0 ? 0 : mid < 4 ? 1 : 2;
        const unsigned column = top == 0 ? 0 : top <= 2 ? 1 : 2;
        return row + 3 * column;
    }

    constexpr double default_limit_db() const noexcept {
        return std::min(0., -4.5 + 3 * std::min(1., mid / 4.) + 1.5 * std::min(1., top / 4.));
    }
};

inline TrimLayout named_trim_layout(std::span<const Speaker> speakers) noexcept {
    using enum SpeakerRole;
    TrimLayout layout;
    for (const auto& speaker : speakers) {
        const auto role = speaker.role;
        if (role == front_left || role == front_right || role == centre || role == lfe) continue;
        if (speaker.position->elevation > 0) ++layout.top;
        else ++layout.mid;
    }
    return layout;
}

// TS 103 448 §5.3.3, pseudocodes 16–17. Coordinates are the result
// of metadata preprocessing, levels are in decibels.
inline double default_trim_db(double limit, double y, double z) noexcept {
    const auto unit = [](double v) { return std::clamp(v, 0., 1.); };
    return limit * unit(unit(y / .6) + unit((std::abs(z) - .2) / .8));
}

struct TrimWeights {
    double centre{}, surround{}, height{};
};

inline TrimWeights custom_trim_weights(double x, double y, double z) noexcept {
    const double distance = std::max({std::abs(x - .5), y, std::abs(z)});
    return {1 - std::clamp((distance - .05) / .1, 0., 1.), std::min(2 * y, 1.), std::abs(z)};
}
} // namespace ooa::detail
