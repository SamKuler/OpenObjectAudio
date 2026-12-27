// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_probe.hpp>
#include <ooa/iec61937.hpp>

#include <bit>

namespace ooa::detail {

// IEC 61937-1 §6.3 reserves four zero subframes after the payload.
inline constexpr std::size_t iec61937_overhead = 8 + 8; // Preamble and gap in bytes.

inline std::string_view dts_hd_core_clock(const DtsFrame& core) {
    if (core.termination || (core.sample_rate != 32000 && core.sample_rate != 44100 && core.sample_rate != 48000))
        return "expected a normal 32, 44.1 or 48 kHz DTS-HD Core";
    return {};
}

// IEC 61937-5:2006/AMD1:2019 Table 6, profile 0. A carrier frame
// contains one or four IEC 60958 frames. Pc codes 6 and 7 are reserved.
inline unsigned dts_hd_period(unsigned ticks, unsigned channels) {
    const auto period = ticks * 4 * (channels / 2);
    return ticks >= 512 && std::has_single_bit(period) && period <= 16384 ? period : 0;
}

struct DtsInterval { unsigned ticks, clock; };
std::string_view dts_lbr_interval(std::span<const std::uint8_t> header, DtsInterval expected,
                                  DtsInterval inherited);

// Type IV profile 0 aligns the preamble, wrapper and AU together.
// Pd counts the wrapper, AU and alignment padding on both carriers.
inline constexpr std::size_t dts_hd_pd(std::size_t wrapped_bytes) {
    constexpr std::size_t alignment = 16;
    return ((8 + wrapped_bytes + alignment - 1) / alignment) * alignment - 8;
}

// IEC 61937-9. MAT marker words and offsets measured on synthetic FBA
// streams with FFmpeg 9.1 spdif. Payload offsets exclude the IEC preamble.
namespace mat {
inline constexpr std::uint8_t prefix[]{
    0x07, 0x9e, 0x00, 0x03, 0x84, 0x01, 0x01, 0x01, 0x80, 0x00,
    0x56, 0xa5, 0x3b, 0xf4, 0x81, 0x83, 0x49, 0x80, 0x77, 0xe0};
inline constexpr std::uint8_t divider[]{
    0xc3, 0xc1, 0x42, 0x49, 0x3b, 0xfa, 0x82, 0x83, 0x49, 0x80, 0x77, 0xe0};
inline constexpr std::uint8_t suffix[]{
    0xc3, 0xc2, 0xc0, 0xc4, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x97, 0x11};
inline constexpr int period = 15360 * 4;
inline constexpr int middle = period / 2;
inline constexpr int first_end = middle - sizeof(divider);
inline constexpr int second_end = period - iec61937_overhead - sizeof(suffix);

// One nominal FBA access unit occupies 1/24 of a MAT period. Each tick
// of the modulo-65536 input clock advances by 16, 32 or 64 carrier bytes.
inline constexpr unsigned carrier_channels = 8;
inline constexpr unsigned carrier_frames = period / (2 * carrier_channels);

inline unsigned carrier_rate(unsigned sample_rate, unsigned samples_per_unit) {
    return sample_rate * (carrier_frames / 24) / samples_per_unit;
}

inline int elapsed_bytes(std::uint16_t now, std::uint16_t previous, unsigned samples_per_unit) {
    const auto ticks = static_cast<std::uint16_t>(now - previous);
    return ticks * (period / 24 / static_cast<int>(samples_per_unit));
}
} // namespace mat

// Callers bound the payload to the repetition period less iec61937_overhead.
inline Iec61937Burst pack_iec61937_be(std::span<const std::uint8_t> payload,
                                     std::uint32_t rate_hz, std::uint16_t channels,
                                     std::uint16_t frames, std::uint16_t pc, std::uint16_t pd) {
    Iec61937Burst burst{{}, rate_hz, channels, frames, pc, pd};
    auto& bytes = burst.bytes;
    bytes.resize(std::size_t{frames} * channels * 2);
    const auto write_word = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::uint8_t>(value);
        bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    write_word(0, 0xf872);
    write_word(2, 0x4e1f);
    write_word(4, pc);
    write_word(6, pd);
    // The final byte of an odd-length payload occupies the MSB of its word.
    for (std::size_t i = 0; i < payload.size(); ++i)
        bytes[8 + (i ^ 1U)] = payload[i];
    return burst;
}

} // namespace ooa::detail
