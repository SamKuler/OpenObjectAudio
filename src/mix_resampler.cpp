// SPDX-License-Identifier: Apache-2.0
#include "mix_resampler.hpp"
#include "audio_math.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>
#include <string_view>

namespace ooa {
namespace {
using namespace std::string_view_literals;

// A common reference clock gives an exact power-of-two ratio.
// The decoder rates span one quarter to four times that clock.
unsigned reference_clock(unsigned rate) noexcept {
    for (unsigned ref : {32000u, 44100u, 48000u})
        for (unsigned hz = ref / 4; hz <= 4 * ref; hz *= 2)
            if (rate == hz) return ref;
    return 0;
}

} // namespace

// Keep the transition band and support fixed on the lower clock. The
// 44.1 kHz family uses a narrower transition to retain the 20 kHz passband.
// The 32 and 48 kHz families share a passband of 5/6 of the lower Nyquist.
struct MixResampler::Taps {
    int ratio, radius, half;
    std::vector<double> full;
    std::vector<std::vector<double>> phases;

    Taps(int factor, bool narrow)
        : ratio(factor), radius(narrow ? 72 : 40), half(radius * ratio),
          full(2 * half + 1), phases(ratio) {
        const double cutoff = (narrow ? 21025.0 / 44100.0 : 22000.0 / 48000.0) / ratio;
        const double beta = narrow ? 10.5 : 10.06;
        double sum = 0;
        for (int k = -half; k <= half; ++k) {
            const double x = 2 * cutoff * k;
            const double sinc = k ? std::sin(std::numbers::pi * x) / (std::numbers::pi * x) : 1.0;
            const double r = static_cast<double>(k) / half;
            const double window = bessel_i0(beta * std::sqrt(1 - r * r)) / bessel_i0(beta);
            sum += full[k + half] = 2 * cutoff * sinc * window;
        }
        for (auto& tap : full) tap /= sum;
        // Output Rm + p reads input m + o with weight h[p - Ro].
        // Normalise each interpolation phase to unit DC gain.
        for (int p = 0; p < ratio; ++p) {
            phases[p].resize(2 * radius + 1);
            double total = 0;
            for (int o = -radius; o <= radius; ++o) {
                const int j = p - ratio * o;
                if (j < -half || j > half) continue;
                total += phases[p][o + radius] = full[j + half];
            }
            for (auto& tap : phases[p]) tap /= total;
        }
    }
};

bool MixResampler::supported(unsigned input_rate, unsigned output_rate) noexcept {
    const auto clock = reference_clock(input_rate);
    return clock && input_rate != output_rate && clock == reference_clock(output_rate);
}

MixResampler::MixResampler(unsigned input_rate, unsigned output_rate, unsigned channels)
    : channels_(channels), up_(input_rate < output_rate) {
    if (!supported(input_rate, output_rate) || !channels) throw "unsupported_dts_mix_clock"sv;
    const auto [low, high] = std::minmax(input_rate, output_rate);
    const auto index = std::countr_zero(high / low) - 1; // 2x, 4x, 8x, 16x
    if (reference_clock(low) == 44100) {
        static const Taps narrow[]{{2, true}, {4, true}, {8, true}, {16, true}};
        taps_ = &narrow[index];
    } else {
        static const Taps wide[]{{2, false}, {4, false}, {8, false}, {16, false}};
        taps_ = &wide[index];
    }
}

const std::vector<double>& MixResampler::prototype() const noexcept { return taps_->full; }

unsigned MixResampler::lookahead() const noexcept { return up_ ? taps_->radius : taps_->half; }
unsigned MixResampler::output_lookahead() const noexcept { return up_ ? taps_->half : taps_->radius; }

void MixResampler::push(std::span<const float> interleaved) {
    if (ended_ || interleaved.size() % channels_) throw "unsupported_dts_mix_resampler_input"sv;
    input_.insert(input_.end(), interleaved.begin(), interleaved.end());
    pushed_ += interleaved.size() / channels_;
}

std::uint64_t MixResampler::available() const noexcept {
    const auto lead = lookahead();
    const auto ratio = taps_->ratio;
    std::uint64_t limit = up_ ? ratio * pushed_ : pushed_ / ratio;
    if (!ended_) {
        // Highest input read by output n: n / R + lead upward, Rn + lead downward.
        const std::uint64_t ready = pushed_ <= lead ? 0
                                    : up_ ? ratio * (pushed_ - lead)
                                          : (pushed_ - lead + ratio - 1) / ratio;
        limit = std::min(limit, ready);
    }
    return limit > produced_ ? limit - produced_ : 0;
}

std::vector<float> MixResampler::read(unsigned frames) {
    if (frames > available()) throw "unsupported_dts_mix_resampler_lookahead"sv;
    const auto& t = *taps_;
    const int half = t.half, ratio = t.ratio, radius = t.radius;
    std::vector<float> output(std::size_t{frames} * channels_);
    for (unsigned i = 0; i < frames; ++i) {
        const auto n = static_cast<std::int64_t>(produced_ + i);
        const auto& kernel = up_ ? t.phases[n % ratio] : t.full;
        // Intersect the FIR window with the input once per output frame.
        // Outside the programme the signal is zero on every channel.
        const auto first = up_ ? n / ratio - radius : ratio * n - half;
        const auto begin = std::max<std::int64_t>(0, -first);
        const auto end = std::min<std::int64_t>(kernel.size(), static_cast<std::int64_t>(pushed_) - first);
        const auto offset = (static_cast<std::uint64_t>(first + begin) - base_) * channels_;
        for (unsigned c = 0; c < channels_; ++c) {
            double acc = 0;
            auto index = offset + c;
            for (auto k = begin; k < end; ++k, index += channels_)
                acc += input_[index] * kernel[k];
            output[std::size_t{i} * channels_ + c] = static_cast<float>(acc);
        }
    }
    produced_ += frames;
    // Keep the history needed by the next output, dropping it in blocks.
    const auto next = static_cast<std::int64_t>(produced_);
    const auto oldest = up_ ? next / ratio - radius : ratio * next - half;
    if (oldest > static_cast<std::int64_t>(base_) + 4096) {
        const auto drop = static_cast<std::uint64_t>(oldest) - base_;
        input_.erase(input_.begin(), input_.begin() + static_cast<std::ptrdiff_t>(drop * channels_));
        base_ += drop;
    }
    return output;
}

} // namespace ooa
