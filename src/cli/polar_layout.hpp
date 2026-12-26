// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>
#include <boost/json.hpp>
#include <boost/program_options/errors.hpp>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace cli {

inline ooa_array polar_speakers(std::span<const ooa_speaker> layout) {
    return {layout.data(), static_cast<uint32_t>(layout.size()), sizeof(ooa_speaker)};
}

inline std::vector<ooa_speaker> read_polar_layout(const std::filesystem::path &path) {
    using boost::program_options::error;
    if (!std::filesystem::is_regular_file(path))
        throw error("--layout-file expects a local JSON file");
    if (std::filesystem::file_size(path) > 65536)
        throw error("--layout-file exceeds 64 KiB");
    std::ifstream file(path, std::ios::binary);
    if (!file) throw error("cannot open --layout-file");
    boost::system::error_code ec;
    const auto doc = boost::json::parse(file, ec);
    if (ec) throw error("--layout-file: " + ec.message());
    const auto *list = doc.is_object() ? doc.as_object().if_contains("speakers") : nullptr;
    if (!list || !list->is_array() || list->as_array().empty() || list->as_array().size() > 64)
        throw error("--layout-file expects a speakers array with 1 to 64 entries");

    std::vector<ooa_speaker> speakers;
    for (const auto &entry : list->as_array()) {
        const auto where = "--layout-file speakers[" + std::to_string(speakers.size()) + "]: ";
        if (!entry.is_object()) throw error(where + "expected an object");
        const auto &fields = entry.as_object();
        const auto *role = fields.if_contains("role");
        const auto *id = fields.if_contains("id");
        ooa_speaker s{};
        s.struct_size = sizeof(s);
        if (role) {
            if (id || (*role != "LFE" && *role != "LFE2"))
                throw error(where + "use either a custom id or role LFE or LFE2");
            s.role = *role == "LFE" ? OOA_LFE : OOA_LFE2;
        } else {
            if (!id || !id->is_int64() || id->as_int64() <= 0 || id->as_int64() > UINT32_MAX)
                throw error(where + "expected an integer id from 1 to 4294967295");
            s.role = OOA_CUSTOM;
            s.custom_id = static_cast<uint32_t>(id->as_int64());
        }
        const auto *az = fields.if_contains("azimuth");
        const auto *el = fields.if_contains("elevation");
        const auto *distance = fields.if_contains("distance");
        if (!role || az || el || distance) {
            if (!az || !el || !az->is_number() || !el->is_number() || (distance && !distance->is_number()))
                throw error(where + "expected numeric azimuth, elevation and optional distance");
            s.position_known = 1;
            s.azimuth = az->to_number<double>();
            s.elevation = el->to_number<double>();
            s.distance = distance ? distance->to_number<double>() : 1;
            if (std::abs(s.azimuth) > 180 || std::abs(s.elevation) > 90 || !std::isfinite(s.distance) || s.distance <= 0)
                throw error(where + "expected azimuth in [-180,180], elevation in [-90,90] and positive distance");
        }
        if (std::ranges::any_of(speakers, [&](const auto &other) {
                return s.role == other.role && s.custom_id == other.custom_id;
            }))
            throw error(where + "duplicate speaker id or low-frequency role");
        speakers.push_back(s);
    }
    if (std::ranges::none_of(speakers, [](const auto &s) { return s.role == OOA_CUSTOM; }))
        throw error("--layout-file requires at least one full-band speaker");
    return speakers;
}

} // namespace cli
