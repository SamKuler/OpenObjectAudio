// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "speaker_masks.hpp"

#include <ooa/bit_reader.hpp>
#include <ooa/speaker_layout.hpp>
#include <array>
#include <iterator>
#include <vector>

namespace ooa::dts {

struct CorePlane;

struct XxchMix {
    unsigned count{};
    // Each set uses ascending mask order. The set's positions can be
    // interleaved with other sets in the combined speaker mask.
    std::array<unsigned, 8> source{};
    unsigned targets{}; // Core and preceding sets when downmix is embedded.
    std::int32_t inverse{}; // Q16
    std::int32_t weight[std::size(hd_speakers)][8]{}; // Q15 in ascending target bit order, then set-local source.
};

struct XxchSet {
    XxchMix mix;
    BitReader channels; // Bounded to the channel set header before its optional CRC.
    std::span<const std::uint8_t> audio;
};

struct XxchFrame {
    unsigned mask{}; // All QMF positions, including LFE2. LFE1 has its own filter.
    std::array<SpeakerRole, std::size(hd_speakers)> order{};
    std::vector<XxchSet> sets;
};

XxchFrame read_xxch(std::span<const std::uint8_t> data, std::span<const SpeakerRole> core,
                     bool has_lfe, bool embedded);

// Synthesis keeps the primary channels first and the Core LFE1 last.
void restore_xxch(std::span<CorePlane> planes, const XxchMix& mix);

} // namespace ooa::dts
