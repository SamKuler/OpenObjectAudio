// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/mpegh_earcon.hpp>
#include <ooa/mpegh_stream.hpp>

namespace ooa::mpegh {

// A fixed cue names the nominal output frame even when its own tail
// is short. Both forms must fit the retained programme interval.
inline std::string_view earcon_length_error(const MpeghEarconPcm* pcm, std::size_t frames,
                                            unsigned nominal) {
    if (!pcm) return {};
    if (pcm->fixed_frames && pcm->fixed_frames != nominal)
        return "MPEG-H earcon configuration disagrees with main frame size";
    if (pcm->frames > frames || (!pcm->last && pcm->frames != frames))
        return "MPEG-H earcon length disagrees with main frame";
    return {};
}

// One resolved main frame, before movie edits. An optional cue occupies
// the first pcm.frames retained samples. Hidden AudioPreRoll AUs have
// no independent interval on this clock.
struct EarconInterval {
    std::uint64_t access_unit{}, start_sample{}, main_offset{}, sequence{};
    unsigned frames{}, trim_start{}, trim_end{}, preroll_count{};
};

// Supply each outer frame in order, with the validated label-2049
// group preceding it, or no group. Empty intervals still count as AUs.
class EarconClock {
public:
    [[nodiscard]] std::string_view advance(const MpeghEvent& main, std::uint64_t offset,
                                           const MpeghEarconPcm* pcm, EarconInterval& interval) {
        if (!main.timing || main.timing->sample_rate != 48000)
            return "unsupported MPEG-H earcon programme clock";
        if (main.preroll && (!main.independent || main.preroll->apply_crossfade))
            return "unsupported MPEG-H earcon pre-roll";
        const auto& t = *main.timing;
        if (auto error = earcon_length_error(pcm, t.samples, t.frame_samples); !error.empty()) return error;
        if (t.samples > UINT64_MAX - samples_) return "MPEG-H programme clock overflow";
        interval = {units_++, samples_, offset, sequence_, t.samples, t.first_sample,
                    t.frame_samples - t.first_sample - t.samples,
                    main.preroll ? static_cast<unsigned>(main.preroll->frames.size()) : 0u};
        samples_ += t.samples;
        if (pcm && pcm->last) ++sequence_;
        return {};
    }

    [[nodiscard]] std::uint64_t samples() const noexcept { return samples_; }

private:
    std::uint64_t units_{}, samples_{}, sequence_{};
};

} // namespace ooa::mpegh
