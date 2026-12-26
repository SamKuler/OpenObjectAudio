// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd_renderer.hpp>
#include "nominal_speaker.hpp"

#include <algorithm>
#include <stdexcept>

namespace ooa {
SpeakerLayout make_oamd_layout(OamdLayout preset) {
    using Role = SpeakerRole;
    // Extended rooms insert U±090 between the two height pairs (S448 Table A.9).
    const auto upper = [](OamdLayout base, bool top_side) {
        auto layout = make_oamd_layout(base);
        layout.push_back(detail::nominal_speaker(Role::top_front_left));
        layout.push_back(detail::nominal_speaker(Role::top_front_right));
        if (top_side) {
            layout.push_back(detail::nominal_speaker(Role::top_side_left));
            layout.push_back(detail::nominal_speaker(Role::top_side_right));
        }
        layout.push_back(detail::nominal_speaker(Role::top_rear_left));
        layout.push_back(detail::nominal_speaker(Role::top_rear_right));
        return layout;
    };
    switch (preset) {
    case OamdLayout::stereo: return make_layout(LayoutPreset::stereo);
    case OamdLayout::surround_5_1: return make_layout(LayoutPreset::surround_5_1);
    case OamdLayout::surround_5_1_2_top_front: return make_layout(LayoutPreset::itu_2_5_0);
    case OamdLayout::surround_5_1_2_top_side: return make_layout(LayoutPreset::surround_5_1_2_top_side);
    case OamdLayout::surround_7_1_2_top_side: return make_layout(LayoutPreset::surround_7_1_2_top_side);
    case OamdLayout::surround_7_1: {
        auto layout = make_layout(LayoutPreset::surround_7_1_2_top_side);
        std::erase_if(layout, [](const Speaker& s) {
            return s.role == Role::top_side_left || s.role == Role::top_side_right;
        });
        return layout;
    }
    case OamdLayout::surround_9_1: {
        auto layout = make_oamd_layout(OamdLayout::surround_7_1);
        layout.push_back(detail::nominal_speaker(Role::wide_left));
        layout.push_back(detail::nominal_speaker(Role::wide_right));
        return layout;
    }
    case OamdLayout::surround_9_1_2_top_side: {
        auto layout = make_oamd_layout(OamdLayout::surround_9_1);
        layout.push_back(detail::nominal_speaker(Role::top_side_left));
        layout.push_back(detail::nominal_speaker(Role::top_side_right));
        return layout;
    }
    case OamdLayout::surround_5_1_4: return upper(OamdLayout::surround_5_1, false);
    case OamdLayout::surround_5_1_6: return upper(OamdLayout::surround_5_1, true);
    case OamdLayout::surround_7_1_4: return upper(OamdLayout::surround_7_1, false);
    case OamdLayout::surround_7_1_6: return upper(OamdLayout::surround_7_1, true);
    case OamdLayout::surround_9_1_4: return upper(OamdLayout::surround_9_1, false);
    case OamdLayout::surround_9_1_6: return upper(OamdLayout::surround_9_1, true);
    }
    throw std::invalid_argument("unknown OAMD speaker layout");
}

} // namespace ooa
