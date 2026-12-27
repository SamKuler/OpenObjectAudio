// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>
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

struct CommonExtension {
    Ac4OamdControl control{};
    bool headphone{};
};

// Part 2 §§6.2.8.1, 6.2.8.8–9a. Both sources use a byte budget
// starting at the next bit. Retain unsupported TOC entries so another
// presentation can be selected without interpreting their controls.
inline CommonExtension read_common_extension(BitReader& bits) {
    using namespace std::string_view_literals;
    using Control = Ac4OamdControl;
    std::uint64_t more;
    unsigned bytes = 1;
    if (!bits.read(1, more) || (more && !variable_bits(bits, 2, 2, bytes)))
        throw "invalid AC-4 OAMD common extension size"sv;
    if (bytes > bits.remaining_bits() / 8) throw "truncated AC-4 OAMD common extension"sv;
    const auto length = static_cast<std::size_t>(bytes) * 8;
    auto table = bits;
    (void)table.limit(length);
    (void)bits.skip(length);
    const auto read = [&](unsigned width = 1) {
        std::uint64_t value;
        if (!table.read(width, value)) throw "truncated AC-4 OAMD common control"sv;
        return value;
    };
    CommonExtension extension;
    if (read()) {
        // Tables 113–114. A disabled trim leaves only the room Y adjustment.
        const auto warp = read(2);
        const auto reserved = read(2);
        const auto trim = read(2);
        if (warp > 1 || reserved || trim != 1) return {Control::unsupported};
        extension.control = warp ? Control::warp_y : Control::trim_disabled;
    }
    // The supported trim headers consume one or seven bits. An empty
    // bed header carries neither stereo nor immersive mix coefficients.
    if (read() && (read() || read())) return {Control::unsupported};
    if (table.remaining_bits() && read()) {
        extension.headphone = true;
        const auto mode = read(3);
        if (mode > 3) return {Control::unsupported};
        if (mode == 1 || mode == 2) (void)read(); // Table 120b, head tracking.
    }
    if (table.remaining_bits() >= 8 || read(static_cast<unsigned>(table.remaining_bits())))
        return {Control::unsupported};
    return extension;
}

} // namespace ooa::ac4
