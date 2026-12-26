// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "speaker_names.hpp"
#include <boost/json.hpp>

namespace cli {
inline boost::json::value speaker(const ooa_speaker &s) {
    using namespace boost::json;
    return object{
        {"role", s.role},
        {"name", speaker_name(s.role)},
        {"custom_id", s.custom_id},
        {"polar", s.position_known ? value(array{s.azimuth, s.elevation, s.distance}) : value(nullptr)}};
}
} // namespace cli
