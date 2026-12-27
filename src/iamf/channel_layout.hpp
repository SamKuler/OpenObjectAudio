// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/speaker_layout.hpp"

extern "C" {
#include <oar.h>
}

#include <internal/obr/renderer/audio_element_type.h>

#include <cstdint>
#include <iterator>
#include <optional>
#include <span>

namespace ooa::iamf_detail {

// IAMF v2 sections 3.6.1 and 3.6.2.3, OAR v1 section 3.1.1.2. Each named
// role follows libiamf's plane order for the indicated liboar layout. For
// example 3.0 carries the L/R pair before C, and 9.1.6 puts FL/FR (+-60)
// before FLc/FRc (+-30). Stereo-S belongs to 5.1.4, Stereo-SS to 7.1.4.
// The Bottom-4 input subset and the 7.1.5.4 output use the same two
// custom identities (big-endian ASCII BtBL and BtBR).
inline constexpr Speaker bottom_rear_left{SpeakerRole::custom, PolarPosition{135, -30, 1}, 0x4274424Cu};
inline constexpr Speaker bottom_rear_right{SpeakerRole::custom, PolarPosition{-135, -30, 1}, 0x42744252u};

struct ChannelLayout {
    oar_layout_t oar;
    obr::AudioElementType binaural; // OBR owns the virtual directions, including the LFEs.
    std::span<const Speaker> speakers;
};

inline const ChannelLayout* channel_layout(std::optional<std::uint32_t> code, std::optional<std::uint32_t> expanded) {
    using enum SpeakerRole;
    using enum obr::AudioElementType;
    static constexpr Speaker five[]{
        {front_left}, {front_right}, {centre}, {lfe}, {surround_left}, {surround_right},
        {top_front_left}, {top_front_right}, {top_rear_left}, {top_rear_right}};
    static constexpr Speaker seven[]{
        {front_left}, {front_right}, {centre}, {lfe}, {side_left}, {side_right}, {rear_left}, {rear_right},
        {top_front_left}, {top_front_right}, {top_rear_left}, {top_rear_right}};
    static constexpr Speaker three[]{
        {front_left}, {front_right}, {centre}, {lfe}, {top_front_left}, {top_front_right}};
    static constexpr Speaker nine[]{
        {wide_left}, {wide_right}, {centre}, {lfe}, {rear_left}, {rear_right}, {front_left}, {front_right},
        {side_left}, {side_right}, {top_front_left}, {top_front_right}, {top_rear_left}, {top_rear_right},
        {top_side_left}, {top_side_right}};
    static constexpr Speaker system_h[]{
        {wide_left}, {wide_right}, {centre}, {lfe}, {rear_left}, {rear_right}, {front_left}, {front_right},
        {back_centre}, {lfe2}, {side_left}, {side_right}, {top_front_left}, {top_front_right}, {top_front_centre},
        {top_centre}, {top_rear_left}, {top_rear_right}, {top_side_left}, {top_side_right}, {top_rear_centre},
        {bottom_front_centre}, {bottom_front_left}, {bottom_front_right}};
    static constexpr Speaker low_pair[]{{lfe}, {lfe2}};
    static constexpr Speaker seven_with_bottom[]{
        {front_left}, {front_right}, {centre}, {lfe}, {side_left}, {side_right}, {rear_left}, {rear_right},
        {top_front_left}, {top_front_right}, {top_centre}, {top_rear_left}, {top_rear_right},
        {bottom_front_left}, {bottom_front_right},
        bottom_rear_left, bottom_rear_right};
    static constexpr ChannelLayout layouts[]{
        {ck_oar_layout_mono, kLayoutMono, std::span(five).subspan(2, 1)},
        {ck_oar_layout_stereo, kLayoutStereo, std::span(five).first(2)},
        {ck_oar_layout_51, kLayout5_1_0_ch, std::span(five).first(6)},
        {ck_oar_layout_512, kLayout5_1_2_ch, std::span(five).first(8)},
        {ck_oar_layout_514, kLayout5_1_4_ch, five},
        {ck_oar_layout_71, kLayout7_1_0_ch, std::span(seven).first(8)},
        {ck_oar_layout_712, kLayout7_1_2_ch, std::span(seven).first(10)},
        {ck_oar_layout_714, kLayout7_1_4_ch, seven},
        {ck_oar_layout_312, kLayout3_1_2_ch, three},
    };
    static constexpr ChannelLayout expanded_layouts[]{
        {ck_oar_layout_lfe, kSubsetLFE, std::span(seven).subspan(3, 1)},
        {ck_oar_layout_stereo_s, kSubsetStereo_S, std::span(five).subspan(4, 2)},
        {ck_oar_layout_stereo_ss, kSubsetStereo_SS, std::span(seven).subspan(4, 2)},
        {ck_oar_layout_stereo_rs, kSubsetStereo_RS, std::span(seven).subspan(6, 2)},
        {ck_oar_layout_stereo_tf, kSubsetStereo_TF, std::span(seven).subspan(8, 2)},
        {ck_oar_layout_stereo_tb, kSubsetStereo_TB, std::span(seven).subspan(10, 2)},
        {ck_oar_layout_top_4ch, kSubsetTop_4ch, std::span(seven).last(4)},
        {ck_oar_layout_3ch, kSubset3_0ch, std::span(seven).first(3)},
        {ck_oar_layout_916, kLayout9_1_6_ch, nine},
        {ck_oar_layout_stereo_f, kSubsetStereo_F, std::span(nine).first(2)},
        {ck_oar_layout_stereo_si, kSubsetStereo_Si, std::span(nine).subspan(8, 2)},
        {ck_oar_layout_stereo_tpsi, kSubsetStereo_TpSi, std::span(nine).last(2)},
        {ck_oar_layout_top_6ch, kSubsetTop_6ch, std::span(nine).last(6)},
        {ck_oar_layout_a293, kLayout10_2_9_3_ch, system_h},
        {ck_oar_layout_lfe_pair, kSubsetLFE_Pair, low_pair},
        {ck_oar_layout_bottom_3ch, kSubsetBottom_3ch, std::span(system_h).last(3)},
        {ck_oar_layout_7154, kLayout7_1_5_4_ch, seven_with_bottom},
        {ck_oar_layout_bottom_4ch, kSubsetBottom_4ch, std::span(seven_with_bottom).last(4)},
        {ck_oar_layout_top_1ch, kSubsetTop_1ch, std::span(seven_with_bottom).subspan(10, 1)},
        {ck_oar_layout_top_5ch, kSubsetTop_5ch, std::span(seven_with_bottom).subspan(8, 5)},
    };
    if (code && *code < std::size(layouts)) return &layouts[*code];
    if (code == 15u && expanded && *expanded < std::size(expanded_layouts)) return &expanded_layouts[*expanded];
    return nullptr;
}

} // namespace ooa::iamf_detail
