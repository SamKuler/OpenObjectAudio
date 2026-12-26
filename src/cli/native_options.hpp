// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <ooa/ooa.h>

#include <map>
#include <string>
#include <utility>

namespace cli {
inline const std::map<std::string, std::pair<uint32_t, unsigned>> targets{
    {"2.0", {OOA_STEREO, 2}},            {"5.1", {OOA_5_1, 6}},
    {"5.1.2", {OOA_5_1_2_TOP_SIDE, 8}},  {"5.1.2-top-front", {OOA_5_1_2_TOP_FRONT, 8}},
    {"5.1.4", {OOA_5_1_4, 10}},          {"5.1.6", {OOA_5_1_6, 12}},
    {"7.1", {OOA_7_1, 8}},               {"7.1.2", {OOA_7_1_2_TOP_SIDE, 10}},
    {"7.1.4", {OOA_7_1_4, 12}},          {"7.1.6", {OOA_7_1_6, 14}},
    {"9.1", {OOA_9_1, 10}},              {"9.1.2", {OOA_9_1_2_TOP_SIDE, 12}},
    {"9.1.4", {OOA_9_1_4, 14}},          {"9.1.6", {OOA_9_1_6, 16}},
    {"binaural", {OOA_BINAURAL, 2}}};
// Every selectable native render profile in ooa.h (ID 0 is historical and never
// supported). render accepts these names and capabilities queries each one.
inline const std::map<std::string, uint32_t> native_profiles{
    {"s420-s448-v2", OOA_NATIVE_RENDER_S420_S448_V2},
    {"ooa-room-v1", OOA_NATIVE_RENDER_OOA_ROOM_V1},
    {"ooa-isf-reference-v1", OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1},
    {"ooa-isf-916-approx-v1", OOA_NATIVE_RENDER_OOA_ISF_916_APPROX_V1},
    {"ooa-isf-overlap-v1", OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1},
    {"ooa-polar-v1", OOA_NATIVE_RENDER_OOA_POLAR_V1}};
} // namespace cli
