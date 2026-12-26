// SPDX-License-Identifier: Apache-2.0
#include "resampler.hpp"
#include "pcm.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace ooa::ac4 {

// TS 103 190-1 §6.2.15 leaves the anti-alias filter to the decoder.
// Window the sinc with a four-term Nuttall window, centring the transition
// between 20 kHz and the lower Nyquist. Each phase has unit DC gain.
struct Resampler::Bank {
    unsigned up, down;
    std::vector<std::array<double, 2 * radius>> phases;

    Bank(unsigned u, unsigned d) : up(u), down(d), phases(u) {
        using std::numbers::pi;
        const double input_rate = 48000. * down / up;
        const double cutoff = (20000. + std::min(input_rate, 48000.) / 2) / 2;
        for (unsigned p = 0; p < up; ++p) {
            auto& row = phases[p];
            double sum = 0;
            for (unsigned i = 0; i < row.size(); ++i) {
                const double t = i + 1. - radius - static_cast<double>(p) / up;
                const double x = 2 * pi * cutoff * t / input_rate;
                const double a = pi * t / radius;
                const double w = .355768 + .487396 * std::cos(a) + .144232 * std::cos(2 * a)
                                 + .012604 * std::cos(3 * a);
                sum += row[i] = w * (x == 0 ? 1. : std::sin(x) / x);
            }
            for (auto& tap : row) tap /= sum;
        }
    }
};

Resampler::Resampler(unsigned index, unsigned channels)
    : block_(internal_samples(index)), channels_(channels) {
    if (!channels || channels > max_object_signals)
        throw std::invalid_argument("unsupported AC-4 channel count");
    // Table 83. The worker constructs one shared bank per reduced ratio.
    switch (index) {
    case 0: case 3: case 5: case 8: case 11: {
        static const Bank fractional{1001, 960};
        bank_ = &fractional;
        break;
    }
    case 1: case 4: case 6: case 9: case 12: {
        static const Bank film{25, 24};
        bank_ = &film;
        break;
    }
    case 2: case 7: case 10: {
        static const Bank downsample{15, 16};
        bank_ = &downsample;
        break;
    }
    default: throw std::invalid_argument("unsupported AC-4 resampling index");
    }
    buffer_.resize((block_ + 2 * radius) * channels_);
}

std::vector<float> Resampler::push(std::span<const float> input, FrameClock::Interval interval, bool splice) {
    auto output = splice ? finish() : emit(input);
    stage(input, interval);
    return output;
}

std::vector<float> Resampler::convert(std::span<const float> input, FrameClock::Interval interval,
                                      std::span<const float> next) {
    stage(input, interval);
    return emit(next);
}

void Resampler::stage(std::span<const float> input, FrameClock::Interval interval) {
    // TS 103 190-2 §5.11, Table 47. Each transmission interval starts
    // remainder/up input samples before its boundary in the codec block.
    const auto ticks = block_ / interval.fraction * bank_->up;
    unsigned end = 0;
    for (unsigned i = 0; i < interval.fraction; ++i) {
        const auto remainder = interval.phase_at(i) * ticks % bank_->down;
        end += (ticks + remainder) / bank_->down;
        slices_[i] = {i * ticks + bank_->up - remainder, end};
    }
    if (input.size() != block_ * channels_ || interval.samples != end)
        throw std::invalid_argument("inconsistent AC-4 resampling interval");

    std::copy(input.begin(), input.end(), buffer_.begin() + radius * channels_);
    pending_ = interval.fraction;
}

std::vector<float> Resampler::finish() { return emit({}); }

std::vector<float> Resampler::emit(std::span<const float> next) {
    if (!pending_) return {};
    const unsigned side = radius * channels_;
    if (!next.empty() && next.size() < side)
        throw std::invalid_argument("incomplete AC-4 resampling lookahead");
    if (next.empty()) std::fill_n(buffer_.end() - side, side, 0.f);
    else std::copy_n(next.begin(), side, buffer_.end() - side);

    std::vector<float> out(slices_[pending_ - 1].end * channels_);
    const auto& [up, down, phases] = *bank_;
    // The first tap reads floor(t + 1) in the padded buffer. Keep both
    // wings of the FIR across slices even when the phase changes.
    unsigned m = 0;
    for (unsigned i = 0; i < pending_; ++i) {
        auto [pos, end] = slices_[i];
        for (; m < end; ++m, pos += down) {
            const unsigned first = pos / up;
            const auto& row = phases[pos % up];
            for (unsigned c = 0; c < channels_; ++c) {
                double sum = 0;
                for (unsigned k = 0; k < row.size(); ++k)
                    sum += row[k] * buffer_[(first + k) * channels_ + c];
                out[m * channels_ + c] = pcm_sample(sum, PcmOverflow::filter);
            }
        }
    }
    if (next.empty()) std::fill_n(buffer_.begin(), side, 0.f);
    else std::copy_n(buffer_.begin() + block_ * channels_, side, buffer_.begin());
    pending_ = 0;
    return out;
}

} // namespace ooa::ac4
