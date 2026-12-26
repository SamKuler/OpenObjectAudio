// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cstdint>

namespace ooa {

// An mlpa sample owns each AU beginning in its payload. A remuxer may
// divide the last AU's duration between its prefix and pure continuations.
// The next sample with an AU start must still begin at that AU's timestamp.
struct TruehdSampleClock {
    std::int64_t phase{}; // (declared - nominal) ticks times sample rate
    std::int64_t minimum{}, maximum{}; // Ticks still due for the open group.

    const char* continue_au(std::int64_t duration, bool partial, std::int64_t rate) {
        if (!maximum) return "MP4 sample without a TrueHD AU start after a complete interval";
        if (duration > maximum || (!partial && duration < minimum))
            return "TrueHD continuation duration disagrees with the AU clock";
        phase += duration * rate;
        minimum = std::max<std::int64_t>(0, minimum - duration);
        maximum = minimum ? maximum - duration : 0;
        return nullptr;
    }

    // The exact duration of one AU in media ticks is scale / rate.
    const char* advance(std::int64_t count, std::int64_t duration, bool partial, std::int64_t rate,
                        std::int64_t scale, bool fragmented, bool last = false) {
        if (!count) return continue_au(duration, partial, rate);
        if (minimum) return "TrueHD AU starts before the previous interval ends";
        maximum = 0;

        // Keep products bounded even for a large sample full of short AUs.
        const auto ticks = scale / rate;
        const auto fraction = scale % rate;
        const auto floor = count * ticks + count * fraction / rate;
        const auto residual = count * fraction % rate;
        const auto delta = duration - floor;
        // An ordinary movie without a pure continuation checks cumulative
        // time and may shorten its final sample. After rounding up, the
        // next prefix can meet this rule while still a tick short locally.
        bool regular_endpoint = false;
        if (!fragmented) {
            if (last && delta < 0) return nullptr;
            if (delta >= -1) {
                const auto end = phase + delta * rate - residual;
                if (end >= rate) return "discontinuous MP4 TrueHD timeline";
                regular_endpoint = last || end > -rate;
            }
        }
        if (!ticks && !regular_endpoint) return "media clock is too coarse for one TrueHD AU";

        // Intersect the floor/ceiling of this group's duration with
        // those of its absolute endpoint. Only a strictly short prefix
        // can open a continuation, never a floor-to-ceiling rounding gap.
        const auto lo = floor + (phase - residual <= -rate);
        const auto hi = floor + (residual && phase < residual);
        if (partial && duration < floor && ticks) {
            // Earlier AUs are delivered now. Reserve enough time for
            // them to reach either endpoint using floor/ceil AU durations.
            const auto extra = std::max<std::int64_t>(0, (count - 1) * fraction - phase) / rate;
            const auto earliest = (count - 1) * ticks + extra;
            if (duration > std::max(earliest, hi - ticks - (fraction != 0))) {
                // The next payload disambiguates a regular endpoint:
                // a new AU consumes no more ticks, a pure suffix must
                // bring the group itself within one tick as well.
                minimum = regular_endpoint ? 0 : lo - duration;
                maximum = hi - duration;
            } else if (!regular_endpoint) {
                return "TrueHD prefix duration does not reach the final AU";
            }
        } else if (!regular_endpoint && (duration < lo || duration > hi)) {
            return duration < count * ticks || duration > count * (ticks + 1)
                ? "TrueHD sample duration disagrees with the AU count"
                : "TrueHD sample durations disagree with the AU clock";
        }
        phase += delta * rate - residual;
        return nullptr;
    }
};

} // namespace ooa
