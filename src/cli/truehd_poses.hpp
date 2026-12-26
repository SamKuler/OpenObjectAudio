// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace cli {
// Frame zero is the first decoded instant, before edits and headphone delay.
// Each renderer validates its own quaternion and time ordering.
template<class Add>
std::uint64_t read_truehd_poses(const char* path, Add add) {
    std::ifstream lines(path);
    if (!lines) throw std::runtime_error("cannot open head poses");
    std::uint64_t count = 0;
    for (std::string line; std::getline(lines, line);) {
        std::istringstream row(line);
        std::string frame, extra;
        if (!(row >> frame)) continue;
        ooa_head_pose pose{sizeof(pose)};
        const auto end = frame.data() + frame.size();
        const auto parsed = std::from_chars(frame.data(), end, pose.sample);
        // Formatted extraction alone accepts adjacent signed values such
        // as "1-0-0-0" as four numbers. Each axis needs its own field.
        const auto component = [&](double& value) { return std::isspace(row.peek()) && (row >> value); };
        if (parsed.ec != std::errc{} || parsed.ptr != end || !component(pose.w) || !component(pose.x) ||
            !component(pose.y) || !component(pose.z) || row >> extra)
            throw std::invalid_argument("expected frame w x y z");
        add(pose);
        ++count;
    }
    if (lines.bad()) throw std::runtime_error("head pose read failed");
    return count;
}
} // namespace cli
