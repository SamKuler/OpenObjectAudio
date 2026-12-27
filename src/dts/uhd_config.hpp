// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ooa::dts {

// Table B-5 counts each loudspeaker separately. F.2.2 limits a
// complete mix to nine full-band channels and one low-frequency channel.
constexpr bool valid_ace_channel_mask(std::uint32_t mask) noexcept {
    constexpr std::uint32_t lfe = 0x00010020;
    return mask && std::popcount(mask & lfe) <= 1 && std::popcount(mask & ~lfe) <= 9;
}

// ETSI TS 103 491 Annex B signalling. Frame duration uses the base clock.
struct UhdConfig {
    unsigned profile{}, frame_ticks{}, max_payload{}, presentations{};
    unsigned channel_mask{}, clock_rate{}, sample_rate{}, representation{};
    unsigned stream_index{}, waveforms{}, data_reference_index{};
    using Tag = std::array<std::uint8_t, 16>;
    std::array<std::optional<Tag>, 32> presentation_tags{};
};

struct UhdConfigResult {
    UhdConfig config{};
    std::string_view error{};
    std::size_t offset{}; // Byte within the AudioSampleEntry body on failure.
    explicit operator bool() const noexcept { return error.empty(); }
};

// entry starts immediately after the sample entry box header.
[[nodiscard]] UhdConfigResult parse_uhd_config(std::string_view fourcc,
                                              std::span<const std::uint8_t> entry) noexcept;

// TS 103 491 Table B-8 describes the default presentation. Type 7 here
// combines spatial representations, unlike a multipoint object in Table 7-23.
// A mixed presentation may have only one kind active in a particular AU.
// A nonzero Table B-5 mask distinguishes an active bed (type 0) from
// unknown default activity (both values zero), including at indexing time.
[[nodiscard]] constexpr bool matches_uhd_representation(const UhdConfig& entry, unsigned active,
                                                        std::uint32_t mask = 0) noexcept {
    switch (entry.representation) {
    case 0:
        return active == 0 && (!mask || mask == entry.channel_mask);
    case 4: // Ambisonics
    case 6: // 3D objects
        return !mask && (active == 0 || active == entry.representation);
    case 7:
        return active == 0 || active == 7 || (!mask && (active == 4 || active == 6));
    default:
        return false;
    }
}

} // namespace ooa::dts
