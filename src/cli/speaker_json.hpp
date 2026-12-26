// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>
#include <boost/json.hpp>
#include <iterator>

namespace cli {
inline const char *speaker_name(uint32_t role) {
    static constexpr const char *names[] = {"front_left",
                                            "front_right",
                                            "centre",
                                            "lfe",
                                            "surround_left",
                                            "surround_right",
                                            "side_left",
                                            "side_right",
                                            "rear_left",
                                            "rear_right",
                                            "top_front_left",
                                            "top_front_right",
                                            "top_side_left",
                                            "top_side_right",
                                            "top_middle_left",
                                            "top_middle_right",
                                            "top_rear_left",
                                            "top_rear_right",
                                            "top_centre",
                                            "custom",
                                            "back_centre",
                                            "front_left_of_centre",
                                            "front_right_of_centre",
                                            "surround_direct_left",
                                            "surround_direct_right",
                                            "wide_left",
                                            "wide_right",
                                            "top_front_centre",
                                            "top_surround_left",
                                            "top_surround_right",
                                            "lfe2",
                                            "top_rear_centre",
                                            "bottom_front_centre",
                                            "bottom_front_left",
                                            "bottom_front_right"};
    return role < std::size(names) ? names[role] : "unknown";
}

inline boost::json::value speaker(const ooa_speaker &s) {
    using namespace boost::json;
    return object{
        {"role", s.role},
        {"name", speaker_name(s.role)},
        {"custom_id", s.custom_id},
        {"polar", s.position_known ? value(array{s.azimuth, s.elevation, s.distance}) : value(nullptr)}};
}
} // namespace cli
