// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_uhd_enhanced.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>

namespace dts_uhd_fixture {

// Both point sources visit all 240 horizontal directions. Object 7 follows
// the grid in order. Object 11 jumps across sectors with gain smoothing.
inline Bytes psr() {
    Bytes stream;
    for (unsigned step = 0; step < 240; ++step) {
        // A new sync interval restarts the 16-bit ramps every 256 ms.
        const unsigned au = step % 24;
        const unsigned jump = (step * 73 + 120) % 240;
        auto md = group_data::header(!au, {7, 11});
        if (!au) {
            group_data::source(md, 1, {step}, 60, false);
            group_data::source(md, 0, {jump}, 60, false, true, 22);
        } else {
            for (const unsigned code : {step, jump}) {
                md.put(5, 0b11101); // Active, update only azimuth.
                md.put(8, code);
                md.put(2, 0); // Keep lambda, no extension.
            }
        }
        const auto packet = group_data::access_unit(std::move(md.data), au);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

// TS 103 584 Tables 34 and 60. Isolate object 7 for the eight virtual
// loudspeaker directions. The other waveform remains on the centre.
inline Bytes psr_virtual() {
    Bytes stream;
    for (unsigned elevation : {90u, 30u}) {
        for (unsigned azimuth : {90u, 150u, 30u, 210u}) {
            auto md = group_data::header(true, {7, 11});
            group_data::source(md, 1, {azimuth}, 60, false, true, 0, elevation);
            group_data::source(md, 0, {120});
            const auto packet = group_data::access_unit(std::move(md.data), 0);
            stream.insert(stream.end(), packet.begin(), packet.end());
        }
    }
    return stream;
}

// Object 7 visits all physical and generated speakers and points between
// layers. Object 11 crosses both poles and all azimuths with smoothing.
inline Bytes psr_auto() {
    Bytes stream;
    unsigned step = 0;
    for (unsigned el : {5u, 19u, 30u, 43u, 59u, 60u, 61u, 70u, 80u, 90u, 101u, 115u}) {
        for (unsigned az : {0u, 20u, 30u, 40u, 47u, 60u, 80u, 90u, 100u, 110u,
                            120u, 130u, 140u, 150u, 160u, 180u, 193u, 200u, 210u, 220u}) {
            auto md = group_data::header(true, {7, 11});
            group_data::source(md, 1, {az}, 60, false, true, 0, el);
            group_data::source(md, 0, {(120 + 73 * step) % 240}, 60, false, true, 22,
                               (37 * step) % 121);
            const auto packet = group_data::access_unit(std::move(md.data), 0);
            stream.insert(stream.end(), packet.begin(), packet.end());
            ++step;
        }
    }
    return stream;
}

// TS 103 491 Table 7-34. Both points have the same geometry. Object 7
// uses width and height, object 11 a horizontal arc and spherical cap.
inline Bytes psr_extent() {
    struct Point {
        unsigned azimuth, elevation, radius, auxiliary, first, second;
    };
    constexpr Point path[]{
        // Fixed front left, moving through the reference sphere.
        {100, 60, 0, 0, 0, 0}, {100, 60, 1, 1, 0, 0}, {100, 60, 16, 16, 0, 0},
        {100, 60, 31, 31, 0, 0}, {100, 60, 32, 32, 0, 0}, {100, 60, 33, 33, 0, 0},
        {100, 60, 40, 40, 0, 0}, {100, 60, 63, 63, 0, 0}, {100, 60, 16, 40, 0, 0},
        // Separate axes, wrap at the rear and cross both poles.
        {120, 60, 32, 32, 1, 0}, {193, 70, 32, 32, 6, 0}, {47, 50, 32, 32, 0, 7},
        {0, 80, 32, 32, 14, 8}, {90, 115, 24, 36, 7, 18}, {150, 5, 63, 40, 0, 41},
        {120, 120, 32, 32, 7, 15}, {120, 0, 32, 32, 7, 15},
        // Full horizontal and vertical extents, then collapse to centre.
        {231, 60, 32, 32, 63, 0}, {190, 51, 32, 32, 6, 63}, {120, 60, 32, 32, 0, 0},
    };
    Bytes stream;
    for (const auto& p : path) {
        auto md = group_data::header(true, {7, 11});
        for (unsigned waveform : {1u, 0u}) {
            const auto mode = waveform ? Enhanced::width : Enhanced::arc;
            enhanced_data::object(md, mode, 0, 0, false, waveform);
            md.put(2, 3); md.put(6, p.radius);
            md.put(1, 1); md.put(8, p.azimuth);
            md.put(2, 3); md.put(7, p.elevation);
            if (p.radius == p.auxiliary) md.put(1, 0);
            else { md.put(2, 3); md.put(6, p.auxiliary); }
            md.put(2, 3); md.put(6, p.first);
            md.put(2, 3); md.put(6, p.second);
            md.put(2, 3); md.put(5, waveform ? 0 : 22); md.put(1, 0);
        }
        const auto packet = group_data::access_unit(std::move(md.data), 0);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

namespace psr_long_data {

// Five independent 24-bit phase accumulators. Shape a triangle with two
// parabolas using integer arithmetic, including at AU and sync boundaries.
inline int signal(unsigned channel, unsigned sample) {
    constexpr std::uint64_t steps[]{85001, 104729, 144611, 179779, 17789};
    const int phase = static_cast<int>(((sample * steps[channel] >> 11) + 1237 * channel) & 8191);
    const int x = 2048 - std::abs(phase - 4096);
    return x * (4096 - std::abs(x)) / 2048;
}

// TS 102 114 §§8.5.2–3. First differences span two 256-sample segments.
// Each XLL frame starts from zero, so the first residual is the PCM value.
inline std::pair<Bytes, Bytes> audio(unsigned au) {
    Bits navi;
    Bytes data;
    std::array<int, 5> previous{};
    for (unsigned base : {0u, 256u}) {
        Bits segment;
        if (!base) {
            segment.put(2, 3); // Common Rice coding.
            segment.put(4, 0); segment.put(4, 8); // No adaptive warm-up, k = 8.
        } else segment.put(1, 1); // Reuse the coding parameters.
        for (unsigned ch = 0; ch < previous.size(); ++ch) {
            for (unsigned i = 0; i < 256; ++i) {
                const int value = signal(ch, au * 512 + base + i);
                const int delta = value - previous[ch];
                previous[ch] = value;
                const auto word = static_cast<unsigned>(delta < 0 ? -2 * delta - 1 : 2 * delta);
                segment.put((word >> 8) + 1, 1);
                segment.put(8, word);
            }
        }
        navi.put(12, static_cast<unsigned>(segment.data.size() - 1));
        data.insert(data.end(), segment.data.begin(), segment.data.end());
    }
    navi.crc();
    data.insert(data.end(), navi.data.begin(), navi.data.end());

    // Five original 16-bit waveforms at 48 kHz. Align the complete 0x41
    // chunk by padding its header before the CRC, keeping NAVI at the end.
    Bits set;
    constexpr unsigned minimum = 11; // 69 header bits plus a 16-bit CRC.
    const unsigned header = minimum + (4 - (minimum + data.size()) % 4) % 4;
    set.put(10, header - 1); set.put(4, 4); set.put(5, 31);
    set.put(5, 15); set.put(5, 15); set.put(4, 12); set.put(6, 0);
    set.put(20, 0); // No adaptive prediction.
    for (unsigned ch = 0; ch < 5; ++ch) set.put(2, 1); // First-order fixed predictor.
    set.data.resize(header - 2);
    set.crc();
    set.data.insert(set.data.end(), data.begin(), data.end());

    Bits common;
    common.put(32, 0x41a29547); common.put(4, 0); common.put(8, 15);
    common.put(5, 15); common.put(16, 15 + static_cast<unsigned>(set.data.size()));
    common.put(4, 0); common.put(4, 1); common.put(4, 8);
    common.put(5, 11); common.put(8, 0);
    common.data.resize(14);
    common.crc(4);
    return {std::move(common.data), std::move(set.data)};
}

// TS 103 491 Tables 7-27, 7-28 and 7-34. Each 512-tick update moves all
// four points. Lambda smooths speaker gains after the position step.
inline Bytes metadata(unsigned au, bool sync) {
    auto md = sync ? group_data::header(true, {7, 8, 9, 10, 11})
                   : group_data::header(false, {7, 8, 9, 10});
    for (unsigned ch = 0; ch < 4; ++ch) {
        constexpr unsigned strides[]{1, 239, 2, 238}; // ±1, ±2 on the 240-direction ring.
        const unsigned azimuth = (60 * ch + au * strides[ch]) % 240;
        const unsigned height = 55 - 2 * ch;
        const unsigned phase = (au + 53 * ch) % (4 * height);
        const unsigned elevation = 60 - height + std::min(phase, 4 * height - phase);
        if (sync) {
            enhanced_data::object(md, Enhanced::arc, 0, 0, false, ch);
            md.put(1, 0); // Unit radius.
        } else md.put(3, 0b111); // Active, update position.
        md.put(1, 1); md.put(8, azimuth);
        if (sync) md.put(1, 1); // Elevation present.
        md.put(1, 1); md.put(7, elevation);
        if (sync) {
            md.put(1, 0); // Auxiliary radius follows the source.
            md.put(2, 3); md.put(6, 62); // 354° horizontal arc.
            md.put(2, 3); md.put(6, 62); // 354° spherical cap.
            md.put(2, 3); md.put(5, 22); // Lambda 0.9978.
        } else md.put(3, 0); // Inherit both spreads and lambda.
        md.put(1, 0); // No extension.
    }
    if (sync) {
        // Static object 11 supplies LFE1 independently of the point panner.
        md.put(3, 0b111); md.put(3, 0); md.put(3, 7); md.put(1, 0);
        uhd_fixture::variable(md, 3, {1, 4, 4, 8});
        md.put(4, 4); md.put(2, 0); // Waveform 4, no loudness or interaction.
        md.put(4, 14); md.put(16, 8); // Explicit single-speaker mask.
        md.put(3, 0); // No matrix, gain or extension.
    }
    return md.data;
}

} // namespace psr_long_data

inline Bytes psr_long() {
    Bytes stream;
    for (unsigned au = 0; au < 60 * 48000 / 512; ++au) {
        const bool sync = au % 15 == 0;
        auto [common, set] = psr_long_data::audio(au);
        const auto packet = uhd_fixture::frame(sync, {psr_long_data::metadata(au, sync)},
            {{2, 0x40, std::move(common), sync}, {3, 0x41, std::move(set), sync}},
            true, 512, 2, 0, {uhd_fixture::Presentation{}}, true);
        stream.insert(stream.end(), packet.begin(), packet.end());
    }
    return stream;
}

} // namespace dts_uhd_fixture
