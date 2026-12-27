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
    constexpr CommonExtension unsupported{{Control::unsupported}};
    CommonExtension extension;
    if (read()) {
        // Tables 113–115. Keep every configuration until all TOC
        // fragments and any separate group OAMD have been reconciled.
        const auto warp = read(2);
        const auto reserved = read(2);
        const auto trim = read(2);
        if (warp > 1 || reserved || trim == 3) return unsupported;
        extension.control.mode = warp ? Control::warp_y : Control::unwarped;
        if (trim == 0) extension.control.configs.fill(Ac4Trim{.use_default = true});
        if (trim == 2) {
            for (auto& cfg : extension.control.configs) {
                cfg.use_default = read();
                if (cfg.use_default || read()) continue; // b_disable_trim
                // §3.4: [0] arrives first. §6.2.8.9 sends values in reverse index order.
                const auto flags = read(5);
                if (flags & 1) cfg.centre = static_cast<std::uint8_t>(read(4));
                if (flags & 2) {
                    cfg.surround = static_cast<std::uint8_t>(read(4));
                    if (cfg.surround < 4) return unsupported;
                }
                if (flags & 4) {
                    cfg.height = static_cast<std::uint8_t>(read(4));
                    if (cfg.height < 4) return unsupported;
                }
                const auto balance = [&]() {
                    const int sign = read() ? 1 : -1;
                    return static_cast<std::int8_t>(sign * (static_cast<int>(read(4)) + 1));
                };
                if (flags & 8) cfg.balance_top_bottom = balance();
                if (flags & 16) cfg.balance_listener = balance();
            }
        }
    }
    // Each following tool is present only while its byte budget remains.
    if (table.remaining_bits() && read() && (read() || read())) return unsupported;
    if (table.remaining_bits() && read()) {
        extension.headphone = true;
        const auto mode = read(3);
        if (mode > 3) return unsupported;
        if (mode == 1 || mode == 2) (void)read(); // Table 120b, head tracking.
    }
    if (table.remaining_bits() >= 8 || read(static_cast<unsigned>(table.remaining_bits())))
        return unsupported;
    return extension;
}

} // namespace ooa::ac4
