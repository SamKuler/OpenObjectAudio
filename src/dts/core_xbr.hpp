// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core_subbands.hpp"

namespace ooa::dts {

// TS 102 114 Table 6-14. Each XBR channel inherits its scale table
// and the transient position of each subband from the matching layer.
struct XbrLink {
    bool seven{};
    std::array<std::array<std::uint8_t, 32>, 16> transient{}; // Subframe, band
};

// The complete XBR component and its covered full-band planes in
// transmission order. Apply after saving prediction history, before QMF.
template<class Block>
void apply_xbr(std::span<const std::uint8_t> bytes, std::span<std::vector<Block>> pcm,
               std::span<const XbrLink> links, std::span<const unsigned> groups, bool sync_each);

} // namespace ooa::dts
