// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "audio_math.hpp"

namespace ooa::eac3 {

// Check the original syncframe in standard byte order.
[[nodiscard]] inline bool valid_crc(std::span<const std::uint8_t> normalized) noexcept {
    if (normalized.size() < 8) return false;
    if ((normalized[5] >> 3) > 10) return crc16_ansi(normalized.subspan(2)) == 0;

    // TS 102 366 6.10.1 truncates both terms in units of 16-bit words.
    const auto words = normalized.size() / 2;
    const auto split = 2 * (words / 2 + words / 8);
    return crc16_ansi(normalized.subspan(2, split - 2)) == 0 && crc16_ansi(normalized.subspan(split)) == 0;
}

} // namespace ooa::eac3
