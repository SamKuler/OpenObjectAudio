// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_renderer.hpp>

#include <cstdint>
#include <optional>
#include <string_view>

namespace ooa::detail {
// Convert only coded relative times. The unwrapped AU clock and offsets
// supplied by a caller already count source PCM samples.
struct TruehdOamdClock {
    unsigned sample_rate;

    unsigned pcm_samples(unsigned oamd_ticks) const noexcept {
        return oamd_ticks * (sample_rate / 48000);
    }

    struct Evolution {
        unsigned offset;
        std::uint64_t duration;
    };

    std::optional<Evolution> evolution(const EmdfPayloadConfig& config, TruehdEvolutionClock mode) const noexcept {
        if (sample_rate == 96000 && mode == TruehdEvolutionClock::unambiguous &&
            (config.sample_offset.value_or(0) || config.duration))
            return std::nullopt;
        // Evolution offset uses one 11-bit group and duration at most two.
        const unsigned scale = mode == TruehdEvolutionClock::metadata_48k ? pcm_samples(1) : 1;
        return Evolution{scale * config.sample_offset.value_or(0), scale * config.duration.value_or(0)};
    }
};

struct TruehdObjects {
    const OamdObjects* objects;
    std::string_view error;
};

// A single default owner makes the timeline and its extension references unambiguous.
inline TruehdObjects truehd_objects(const OamdFrame& frame) noexcept {
    const OamdObjects* objects = nullptr;
    for (const auto& element : frame.elements) {
        if (element.id != 1) continue;
        if (objects || element.alternate_id) return {nullptr, "ambiguous_oamd_objects"};
        objects = std::get_if<OamdObjects>(&element.data);
    }
    if (!objects) return {nullptr, "missing_oamd_objects"};
    return {objects, {}};
}
} // namespace ooa::detail
