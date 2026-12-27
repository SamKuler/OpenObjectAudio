// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "earcon_clock.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>

namespace ooa::mpegh {

// OOA's offline mix for a 48 kHz FD bed. Call once per outer AU after
// programme trims and speaker downmix, before any export cuts. The cue,
// if present, owns decoded s16 samples in the ATSC centre or L/R order.
class EarconMix {
public:
    [[nodiscard]] std::string_view apply(std::span<float> programme,
                                         std::span<const std::uint32_t> speakers,
                                         const MpeghEarconPcm* cue) {
        const auto frames = programme.size() / speakers.size();
        // The FD bed decoder emits a 1024-sample AU before programme trims.
        if (auto error = earcon_length_error(cue, frames, 1024); !error.empty()) return error;
        // A fully discarded AU cannot consume a transition. A gap on the
        // retained clock returns to unity over its first nonempty AU.
        if (!frames || (!cue && gain_ == 1)) return {};

        const auto slot = [&](unsigned id) {
            return static_cast<std::size_t>(std::ranges::find(speakers, id) - speakers.begin());
        };
        const auto left = slot(0), right = slot(1), centre = slot(2);
        const bool pair = left < speakers.size() && right < speakers.size();
        if (cue && !pair && centre == speakers.size())
            return "MPEG-H earcon needs a front pair or centre speaker";

        // bsPcmAttenuationGain: quarter-dB steps, with the last code
        // reserved for silence. Interpolate amplitude on [0, frames).
        const unsigned code = cue ? cue->attenuation_code.value_or(0) : 0;
        const double target = code == 255 ? 0 : std::pow(10.0, -static_cast<double>(code) / 80.0);
        for (std::size_t n = 0; n < frames; ++n) {
            const auto gain = std::lerp(gain_, target, static_cast<double>(n) / static_cast<double>(frames));
            auto row = programme.subspan(n * speakers.size(), speakers.size());
            for (auto& sample : row) sample = static_cast<float>(sample * gain);
            if (!cue || n >= cue->frames) continue; // Short final cue, full programme ramp.
            const auto* pcm = cue->samples.data() + n * cue->channels;
            if (cue->channels == 1) {
                const auto mono = pcm[0] / 32768.0f;
                if (centre < speakers.size()) row[centre] += mono;
                else {
                    const auto phantom = mono * std::numbers::sqrt2_v<float> * 0.5f;
                    row[left] += phantom;
                    row[right] += phantom;
                }
            } else if (pair) {
                row[left] += pcm[0] / 32768.0f;
                row[right] += pcm[1] / 32768.0f;
            } else {
                row[centre] += (pcm[0] + pcm[1]) / 65536.0f;
            }
        }
        gain_ = target;
        return {};
    }

private:
    double gain_{1};
};

} // namespace ooa::mpegh
