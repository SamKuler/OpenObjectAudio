// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace ooa::dts {

struct LbrClock {
    unsigned frames{}, coded_frames{};
    bool operator==(const LbrClock&) const = default;
};

// TS 102 114 Tables 9-7, 9-11 and E.2.2.3.2. The residual grid contains
// 128 samples per coded band. High resolution grids carry bands 0..1
// and the shortest supported TS1 grid carries bands 2..3.
constexpr LbrClock lbr_clock(unsigned rate, unsigned flags = 0x14) noexcept {
    const unsigned nominal = rate < 16000 ? 1024 : rate < 32000 ? 2048 : 4096;
    const auto extended = nominal * 3 / 2;
    const auto limited = [](unsigned frames, unsigned divisor) {
        const auto coded = frames / divisor;
        return coded >= 4 * 128 ? LbrClock{frames, coded} : LbrClock{};
    };
    switch (flags & 0x1c) {
    case 0x04: return {extended, nominal};
    case 0x08: return limited(nominal, 2);
    case 0x0c: return limited(extended, 3);
    case 0x10: return limited(nominal, 4);
    case 0x14: return {nominal, nominal};
    case 0x18: return limited(nominal, 8);
    default: return {};
    }
}

} // namespace ooa::dts
