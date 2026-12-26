// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../transport/inspect_bursts.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ooa::wasapi {

// Content parameters describe the requested presentation. A 2- or 8-word
// carrier alone cannot distinguish the decoded speaker layouts.
struct Content {
    std::uint32_t rate{}, mask{}, average_bytes_per_sec{};
    std::string_view mat_version{}; // Requested WASAPI subformat. The inspected payload remains TrueHD.
    bool eac3_atmos{}; // Request the DD+ Atmos GUID independently of JOC detection.
};

// TS 102 366 Table E.1.4 in transmission order to WAVE speaker bits.
// A single surround pair can use side or legacy back positions. When
// Lrs/Rrs are present they own the back positions, leaving Ls/Rs at side.
inline bool matches_eac3_mask(std::uint16_t locations, std::uint32_t requested) noexcept {
    constexpr std::uint16_t wave[]{
        0x0001, 0x0004, 0x0002, 0x0200, 0x0400, // L, C, R, Ls, Rs
        0x00c0, 0x0030, 0x0100, 0x0800,         // Lc/Rc, Lrs/Rrs, Cs, Ts
        0, 0, 0x5000, 0x2000, 0, 0, 0x0008     // Lsd/Rsd, Lw/Rw, Vhl/Vhr, Vhc, Lts/Rts, LFE2, LFE
    };
    unsigned mask{};
    for (unsigned i = 0; i < std::size(wave); ++i) {
        if (!(locations & (0x8000u >> i))) continue;
        if (!wave[i]) return false;
        mask |= wave[i];
    }
    if (mask == requested) return true;
    const auto legacy = (mask & ~0x600u) | ((mask & 0x600u) >> 5);
    return !(locations & 0x0200u) && legacy == requested;
}

// WAVEFORMATEXTENSIBLE_IEC61937, serialized independently of host packing.
// https://learn.microsoft.com/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions
inline std::array<std::uint8_t, 52> describe(const iec::Inspection& stream, Content content) {
    using enum iec::Format;
    if (!content.rate || !content.mask || (content.mask & ~0x3ffffu))
        throw std::invalid_argument("expected a content rate and a WAVE speaker mask");
    if (!stream.permits_source_rate(content.rate))
        throw std::invalid_argument("content rate disagrees with the coded stream");
    const auto channels = static_cast<unsigned>(std::popcount(content.mask));
    if (stream.source_channels && channels != stream.source_channels)
        throw std::invalid_argument("speaker count disagrees with the coded stream");
    if (!content.mat_version.empty() && stream.format != truehd_mat)
        throw std::invalid_argument("MAT versions apply only to TrueHD inputs");
    if (content.eac3_atmos && stream.format != eac3)
        throw std::invalid_argument("the DD+ Atmos subformat applies only to E-AC-3 inputs");
    std::uint32_t subtype{};
    switch (stream.format) {
    case ac3: subtype = 0x92; break;
    case dts_core: subtype = 0x08; break;
    case eac3:
        if (stream.rate_hz == 128000)
            throw std::invalid_argument("HDMI does not support a 128 kHz E-AC-3 carrier");
        subtype = content.eac3_atmos ? 0x10a : 0x0a;
        break;
    case dts_hd:
        if (stream.channels != 8 || (stream.rate_hz != 192000 && stream.rate_hz != 176400))
            throw std::invalid_argument("expected an eight-channel 176.4 or 192 kHz DTS-HD HBR carrier");
        subtype = 0x0b;
        break;
    case dts_uhd: throw std::invalid_argument("no verified WASAPI mapping for DTS-UHD multi-burst");
    case truehd_mat:
        if (channels > 8) throw std::invalid_argument("WASAPI TrueHD accepts up to eight programme channels");
        if (content.mat_version.empty() || content.mat_version == "1.0") subtype = 0x0c;
        else if (content.mat_version == "2.0") subtype = 0x10c;
        else if (content.mat_version == "2.1") subtype = 0x30c;
        else throw std::invalid_argument("expected a MAT version of 1.0, 2.0 or 2.1");
        break;
    }
    std::array<std::uint8_t, 52> data{};
    const auto put = [&](unsigned offset, std::uint32_t value, unsigned width = 4) {
        for (unsigned i = 0; i < width; ++i) data[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    const auto stride = 2u * stream.channels;
    put(0, 0xfffe, 2);
    put(2, stream.channels, 2);
    put(4, stream.rate_hz);
    put(8, stream.rate_hz * stride);
    put(12, stride, 2);
    put(14, 16, 2);
    put(16, 34, 2);
    put(18, 16, 2);
    put(20, content.mask);
    put(24, subtype);
    put(28, stream.format == ac3 || stream.format == dts_core ? 0 : 0x0cea, 2);
    put(30, 0x0010, 2);
    constexpr std::uint8_t tail[]{0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
    std::ranges::copy(tail, data.begin() + 32);
    put(40, content.rate);
    put(44, channels);
    put(48, content.average_bytes_per_sec);
    return data;
}
} // namespace ooa::wasapi
