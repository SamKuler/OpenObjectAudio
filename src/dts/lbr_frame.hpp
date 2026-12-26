// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ooa::dts::lbr {

using Bytes = std::span<const std::uint8_t>;
using Chunks = std::array<Bytes, 128>;
enum class Mix { original, embedded_stereo, coded, ecs_v1 };

struct Initialization {
    unsigned rate{}, groups{}, version{}, flags{}, original_bitrate{}, scaled_bitrate{};
};

// ExSS navigation has checked the sync word, format and header size.
// The structural probe also works without decoder tables.
Initialization read_initialization(std::span<const std::uint8_t, 16> header);
Chunks frame_chunks(Bytes data, unsigned pair_count = 16);

// TS 102 114 V1.6.1 Table 9-38, multichannel ECS. These are coded
// magnitudes, not a signed matrix for a particular speaker layout.
struct DownmixCoefficients {
    unsigned contributor_a{}, contributor_b{}; // Encoded 4-bit indices.
    bool has_contributor_b{};
    std::array<unsigned, 4> contribution{}; // L to A, R to A, L to B, R to B (V1.3.1 §9.4.10).
    bool per_channel{};
    std::vector<unsigned> scaling; // Coded order, with a shared scale repeated across the list.
};
DownmixCoefficients read_downmix_coefficients(Bytes ecs, const Initialization& init);

// Tables 9-56 and 9-57 agree on indices 0..31. Index 0 is -200 dB.
double downmix_gain_db(unsigned index) noexcept;

} // namespace ooa::dts::lbr
