// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_renderer.hpp>

namespace ooa::detail {
// Preserve the 7.1.4 roles when handing a decoded AU to the headphone filters.
inline RenderedAudio truehd_bed(const auto& block, const SpeakerLayout& layout) {
    RenderedAudio bed{{block.epoch, 48000, static_cast<std::int64_t>(block.output_sample), block.frames, {}},
                      layout, {}};
    bed.planes.reserve(block.channels);
    for (unsigned i = 0; i < block.channels; ++i) {
        const auto first = block.planes[i].begin();
        bed.planes.emplace_back(first, first + block.frames);
    }
    return bed;
}
} // namespace ooa::detail
