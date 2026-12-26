// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/speaker_layout.hpp"

#include <cmath>
#include <numbers>
#include <utility>

namespace ooa::detail {

// Angles of a finite, nonzero position. The panner supplies a scaled
// direction and takes its distance from the object's radius controls.
inline std::pair<double, double> polar_angles(CartesianPosition p) noexcept {
    constexpr double radians = std::numbers::pi / 180.0;
    const double horizontal = std::hypot(p.x, p.y);
    return {horizontal == 0.0 ? 0.0 : std::atan2(-p.x, p.y) / radians,
            std::atan2(p.z, horizontal) / radians};
}

} // namespace ooa::detail
