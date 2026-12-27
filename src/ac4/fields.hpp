// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <limits>
#include <string_view>

namespace ooa::ac4 {

// §4.2.2. On continuation the next digit starts after all shorter encodings.
inline bool variable_bits(BitReader& bits, unsigned width, unsigned bias, unsigned& result) noexcept {
    std::uint64_t value{}, group{};
    while (bits.read(width + 1, group)) {
        value += group >> 1;
        if (value > std::numeric_limits<unsigned>::max() - bias) return false;
        if ((group & 1) == 0) {
            result = static_cast<unsigned>(value) + bias;
            return true;
        }
        value = (value + 1) << width;
    }
    return false;
}

// Part 2 §§6.2.8.1, 6.2.8.8–9a. Consume the same byte-counted
// table in the TOC and the OAMD substream. With trim absent the second
// bit is b_bed_render_info. It may introduce two clear mix flags.
// In either case the headphone flag and all padding must be zero.
inline bool read_empty_common_extension(BitReader& bits) {
    using namespace std::string_view_literals;
    std::uint64_t more, first;
    unsigned bytes = 1;
    if (!bits.read(1, more) || (more && !variable_bits(bits, 2, 2, bytes)))
        throw "invalid AC-4 OAMD common extension size"sv;
    if (bytes > bits.remaining_bits() / 8) throw "truncated AC-4 OAMD common extension"sv;
    (void)bits.read(8, first);
    (void)bits.skip(static_cast<std::size_t>(bytes - 1) * 8);
    constexpr std::uint64_t bed_header = 1u << 6;
    return bytes == 1 && !(first & ~bed_header);
}

} // namespace ooa::ac4
