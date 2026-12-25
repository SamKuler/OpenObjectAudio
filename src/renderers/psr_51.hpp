// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_hull.hpp"

namespace ooa::detail {

namespace psr {
// ETSI TS 103 584, Table 3 and §6.3.2.1. Tables 34 and 60 have
// identical folds, so both hemispheres share the same 15 triangles.
inline constexpr std::array heights51{Vector{.5, .5, h}, Vector{.5, -.5, h},
                                      Vector{-.5, .5, h}, Vector{-.5, -.5, h}};
inline constexpr auto hull51 = make_hull<7 + 2 * 4>(hemisphere(equator5, heights51));

// Map each input to its local face slot. The extra slot holds zero
// for vertices outside the face.
inline constexpr auto slots51 = [] {
    std::array<std::array<std::uint8_t, 9>, hull51.triangles.size()> slots{};
    for (unsigned i = 0; i < slots.size(); ++i) {
        const auto& face = hull51.triangles[i];
        const auto n = face.sole_triangle ? 3u : 4u;
        slots[i].fill(static_cast<std::uint8_t>(n));
        for (unsigned j = 0; j < n; ++j) slots[i][face.speakers[j]] = static_cast<std::uint8_t>(j);
    }
    return slots;
}();

template<class T>
OOA_PSR_INLINE inline auto fold51(const std::array<T, 9>& gains) noexcept {
    enum Vertex { L, R, C, Ls, Rs, front_l, front_r, rear_l, rear_r };
    // §6.5.2 and Tables 34, 60. Convert -0.4576 dB and -10 dB to
    // amplitude before adding the virtual contributions to the direct ones.
    constexpr double same = 0.948680557214704, opposite = 0.31622776601683794;
    return std::array<T, 5>{
        gains[L] + gains[front_l], gains[R] + gains[front_r], gains[C],
        gains[Ls] + same * gains[rear_l] + opposite * gains[rear_r],
        gains[Rs] + same * gains[rear_r] + opposite * gains[rear_l],
    };
}

} // namespace psr

// Point amplitudes before normalization, output L R C Ls Rs.
OOA_PSR_INLINE [[nodiscard]] inline std::array<double, 5> psr_51_raw(psr::Vector p, psr::RayHint* hint = nullptr) noexcept {
    p.z = std::abs(p.z);
    return psr::fold51(psr::hull51.pan(p, hint));
}

[[nodiscard]] inline auto psr_51_gains(psr::Vector p) noexcept {
    return psr::normalized<6>(psr_51_raw(p));
}

[[nodiscard]] inline auto psr_51_gains(double azimuth_deg, double elevation_deg) noexcept {
    return psr_51_gains(psr::direction(azimuth_deg, elevation_deg));
}

} // namespace ooa::detail
