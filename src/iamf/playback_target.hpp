// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/oar_renderer.hpp"

#include <array>

namespace ooa::iamf_detail {

// IAMF sound_system order, shared by file rendering and playback. Headphones
// select a layer per element using the mix's headphones_rendering_mode.
constexpr std::optional<std::uint32_t> sound_system(OarTarget target) {
    using enum OarTarget;
    constexpr std::array systems{stereo, surround_5_1, surround_5_1_2, surround_5_1_4, system_e, system_f, system_g,
                                 surround_10_2_9_3, surround_7_1, surround_7_1_4, surround_7_1_2, surround_3_1_2,
                                 mono, surround_9_1_6, surround_7_1_5_4};
    for (std::uint32_t i = 0; i < systems.size(); ++i)
        if (systems[i] == target) return i;
    return std::nullopt;
}

} // namespace ooa::iamf_detail
