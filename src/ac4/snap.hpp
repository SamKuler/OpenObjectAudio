// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <limits>
#include <span>

namespace ooa::ac4 {

// One entry per output in bus order. Coordinates use the ADM unit
// cube, with the listener plane at Z=0. Each bit admits one zone code.
struct SnapSpeaker {
    double x{}, y{}, z{};
    unsigned zones{};
};

// All supported layouts retain at least one full-band speaker in each
// legal zone, including when upper speakers are excluded.
inline std::size_t snap_channel(std::span<const SnapSpeaker> grid, unsigned zone, bool elevation,
                                double x, double y, double z) noexcept {
    double nearest = std::numeric_limits<double>::infinity();
    std::size_t selected = 0;
    for (std::size_t i = 0; i < grid.size(); ++i) {
        const auto& speaker = grid[i];
        if (!(speaker.zones & (1u << zone)) || (!elevation && speaker.z > 0)) continue;
        const double dx = speaker.x - x, dy = speaker.y - y, dz = speaker.z - z;
        const double distance = dx * dx + dy * dy + dz * dz;
        // Allow for rounding three squared distances in [-1,1]. Equal
        // distances select the first eligible speaker in bus order.
        constexpr double tie = 32 * std::numeric_limits<double>::epsilon();
        if (distance + tie < nearest) {
            nearest = distance;
            selected = i;
        }
    }
    return selected;
}

} // namespace ooa::ac4
