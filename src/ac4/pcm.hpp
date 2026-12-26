// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cmath>
#include <limits>

namespace ooa::ac4 {

// A direct bed may carry both LFE and LFE2 in addition to the full-band signals.
inline constexpr unsigned max_fullband_objects = 17;
inline constexpr unsigned max_object_signals = max_fullband_objects + 2;

struct PcmOverflow {
    enum Origin { synthesis, filter } origin;
    unsigned preceding{}; // Already completed blocks in a splice drain.
    static constexpr auto message = "AC-4 PCM exceeds float32 range";
};

// Noise-fill deltas can accumulate over all groups. Check the actual
// sample after overlap or filtering, keeping headroom above unity.
inline float pcm_sample(double sample, PcmOverflow::Origin origin) {
    if (!(std::abs(sample) <= std::numeric_limits<float>::max()))
        throw PcmOverflow{origin};
    return static_cast<float>(sample);
}

} // namespace ooa::ac4
