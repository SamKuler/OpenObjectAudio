// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../mix_resampler.hpp"
#include "scene_binaural.hpp"
#include <ooa/truehd_renderer.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace ooa::detail {
// Equal-rate beds preserve the 7.1.4 roles and unwrapped restart clock.
inline RenderedAudio truehd_bed(const auto& block, const SpeakerLayout& layout, std::uint32_t rate) {
    RenderedAudio bed{{block.epoch, rate, static_cast<std::int64_t>(block.output_sample), block.frames, {}},
                      layout, {}};
    bed.planes.reserve(block.channels);
    for (unsigned i = 0; i < block.channels; ++i) {
        const auto first = block.planes[i].begin();
        bed.planes.emplace_back(first, first + block.frames);
    }
    return bed;
}

// Copy this state together with the TrueHD and headphone renderers. OAR
// sees the first decoded instant at the beginning of its first block, so
// FIR lookahead changes delivery latency without shifting pose updates.
class TruehdBinauralBed {
public:
    RenderResult process(SceneBinauralRenderer& ears, const TruehdRenderResult& au, const SpeakerLayout& layout) {
        return ears.process_bed(truehd_bed(au, layout, 48000));
    }

    RenderResult process(SceneBinauralRenderer& ears, const TruehdNativeRenderResult& au, const SpeakerLayout& layout) {
        if (au.sample_rate == ears.filters().sample_rate)
            return ears.process_bed(truehd_bed(au, layout, au.sample_rate));

        // All AUs before the terminator contain 80 samples. A final odd
        // sample still owns a 48 kHz instant relative to the stream start.
        if (!down_) down_ = Downsample{static_cast<std::int64_t>(au.output_sample / 2)};
        auto& fir = down_->fir;
        constexpr auto capacity = std::tuple_size_v<decltype(au.planes)::value_type>;
        std::array<float, capacity * channels> input;
        for (unsigned i = 0; i < au.frames; ++i)
            for (unsigned ch = 0; ch < channels; ++ch) input[i * channels + ch] = au.planes[ch][i];
        fir.push(std::span(input).first(au.frames * channels));
        if (!fir.available()) {
            // The first AU supplies lookahead. Its delivery slot is preroll,
            // outside the signal passed to OAR, even for a one-AU stream.
            const auto count = (au.frames + 1) / 2;
            RenderedAudio preroll{{au.epoch, 48000, down_->origin, count, {}}, {}, {}};
            preroll.planes.resize(2, std::vector<float>(count));
            return {RenderError::none, std::move(preroll)};
        }
        auto audio = read(ears, au.epoch, layout);
        if (audio.audio) audio.audio->info.start_sample += fir.output_lookahead();
        return audio;
    }

    RenderResult flush(SceneBinauralRenderer& ears, std::uint64_t epoch, const SpeakerLayout& layout) {
        if (!down_) return ears.flush();
        auto& fir = down_->fir;
        // The decimator counts complete pairs. Continue with silence outside
        // the programme so an odd final length retains its last even index.
        if (fir.pushed() % 2) fir.push(std::array<float, channels>{});
        fir.end();
        auto last = read(ears, epoch, layout);
        if (!last.audio) return last;
        auto tail = ears.flush();
        if (!tail.audio) return tail;

        // One tail on the delivery clock. Short streams finish their initial
        // preroll here, then deliver the remaining filtered samples and decay.
        const auto delay = fir.output_lookahead();
        for (unsigned ch = 0; ch < 2; ++ch) {
            auto& plane = tail.audio->planes[ch];
            plane.insert(plane.begin(), delay, 0.0f);
            const auto& samples = last.audio->planes[ch];
            std::copy_backward(samples.begin(), samples.end(), plane.begin() + delay);
        }
        tail.audio->info.sample_count += delay;
        return tail;
    }

    std::uint32_t delay_samples(const SceneBinauralRenderer& ears) const noexcept {
        return ears.delay_samples() + (down_ ? down_->fir.output_lookahead() : 0);
    }

private:
    static constexpr unsigned channels = 12; // Native 7.1.4
    struct Downsample {
        std::int64_t origin;
        MixResampler fir{96000, 48000, channels};
    };
    std::optional<Downsample> down_;

    RenderResult read(SceneBinauralRenderer& ears, std::uint64_t epoch, const SpeakerLayout& layout) {
        auto& fir = down_->fir;
        const auto count = static_cast<unsigned>(fir.available());
        const auto first = down_->origin + static_cast<std::int64_t>(fir.produced());
        RenderedAudio bed{{epoch, 48000, first, count, {}}, layout, {}};
        const auto input = fir.read(count);
        bed.planes.reserve(channels);
        for (unsigned ch = 0; ch < channels; ++ch) {
            auto& plane = bed.planes.emplace_back(count);
            for (unsigned i = 0; i < count; ++i) plane[i] = input[i * channels + ch];
        }
        return ears.process_bed(std::move(bed));
    }
};
} // namespace ooa::detail
