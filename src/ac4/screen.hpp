// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cmath>

namespace ooa::ac4 {

// TS 103 448 §5.1.2. The playback screen fits entirely in the front
// wall. Both trim and panning start with the room position after warp.
struct PlaybackScreen {
    double origin_x, origin_z, width_ratio, height_ratio;

    bool valid() const noexcept {
        return width_ratio > 0 && height_ratio > 0 &&
               width_ratio / 2 <= origin_x && origin_x <= 1 - width_ratio / 2 &&
               std::abs(origin_z) + height_ratio <= 1;
    }

    void scale(double& x, double y, double& z, double factor, double exponent, bool has_top) const noexcept {
        const double blend = factor * (1 - std::pow(y, exponent));
        x = std::lerp(x, (x - .5) * width_ratio + origin_x, blend);
        if (has_top) z = std::lerp(z, z * height_ratio + origin_z, blend);
    }
};

} // namespace ooa::ac4
