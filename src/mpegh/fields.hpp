// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <array>
#include <optional>
#include <string_view>

namespace ooa::mpegh {

// ISO/IEC 23008-9:2023 §7.3.1.10. Baseline inherits the LC clock and
// scene limits at the same level. Retain the original ID for tool checks.
constexpr bool baseline_profile(unsigned id) noexcept { return id >= 0x10 && id <= 0x14; }

constexpr unsigned complexity_level(unsigned id) noexcept {
    if (baseline_profile(id)) return id - 0x0f;
    return id >= 0x0b && id <= 0x0f ? id - 0x0a : 0;
}

inline bool uses_baseline(const MpeghConfig& c) noexcept {
    return baseline_profile(c.profile_level) || c.compatible_baseline_level.has_value();
}

// ISO/IEC 23008-3 Table 226. Application payloads are skipped by type,
// regardless of their label. escapedValue(3, 8, 8) ends at 517.
constexpr bool application_packet(std::uint16_t type) noexcept {
    return (type >= 128 && type <= 261) || type >= 390;
}

// ISO/IEC 23003-3, escapedValue. Each all-ones digit contributes its
// full value and extends the field, up to and including the third digit.
inline bool escaped_value(BitReader& bits, std::array<unsigned, 3> widths, std::uint64_t& value) noexcept {
    value = 0;
    for (const auto width : widths) {
        std::uint64_t part{};
        if (!bits.read(width, part)) return false;
        value += part;
        if (part != (std::uint64_t{1} << width) - 1) break;
    }
    return true;
}

// UsacExtElement() may be absent or explicitly empty. A present
// payload is bounded in the original AU, including for unaligned fields.
struct Extension {
    std::optional<BitReader> payload;
    bool start{true}, end{true};

    std::size_t bytes() const noexcept { return payload ? payload->remaining_bits() / 8 : 0; }
};

[[nodiscard]] std::string_view read_extension(BitReader& bits, unsigned default_bytes, bool fragmented,
                                               Extension& extension);

// A cold entry decodes the prior AU. A running decoder keeps its overlap,
// but may need to verify an omitted OAM group against the same entry point.
struct FdPreRoll {
    BitReader audio;
    bool cold;
};

[[nodiscard]] std::string_view fd_entry(std::span<const std::uint8_t> payload, const MpeghEvent& event,
                                        std::span<const std::uint8_t> config, bool started,
                                        std::optional<FdPreRoll>& prior);

} // namespace ooa::mpegh
