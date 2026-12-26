// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace ooa::detail {

// Weights name the endpoints they multiply. Both differences are computed
// before conversion to floating point, including on full-width media spans.
inline ObjectState interpolate_physical(const ObjectState& first, const ObjectState& last,
                                        std::uint64_t first_weight, std::uint64_t last_weight) noexcept {
    if (first_weight == 0) return last;
    if (last_weight == 0) return first;
    const auto duration = static_cast<double>(first_weight + last_weight);
    auto interpolate = [&](double a, double b) {
        if (a == b) return a;
        // Scaling by a power of two leaves the rounded result unchanged
        // while all intermediates are normal. The normal float exponent
        // range fits in double even with 64-bit weights and their residuals.
        const auto in_range = [](double value) {
            return value == 0. || (std::abs(value) >= std::numeric_limits<float>::min() &&
                                   std::abs(value) <= std::numeric_limits<float>::max());
        };
        const bool scale = !in_range(a) || !in_range(b);
        const int exponent = scale ? std::ilogb(std::max(std::abs(a), std::abs(b))) : 0;
        const auto x = scale ? std::scalbn(a, -exponent) : a;
        const auto y = scale ? std::scalbn(b, -exponent) : b;
        double sum;
        constexpr auto exact_limit = std::uint64_t{1} << std::numeric_limits<double>::digits;
        if (first_weight <= exact_limit && last_weight <= exact_limit) {
            // Compensated dot product. FMA recovers the rounding error of the
            // second product, including when the two terms cancel exactly.
            auto u = static_cast<double>(first_weight), v = static_cast<double>(last_weight);
            const auto yv = y * v;
            sum = std::fma(x, u, yv) + std::fma(y, v, -yv);
        } else {
            // Each uint64 weight splits into two exact double values. Keep
            // the rounding residuals of the four products and their sums:
            // cancellation may leave a single sample in a 64-bit interval.
            std::array<double, 8> partials{};
            std::size_t used = 0;
            auto add = [&](double value) {
                if (value == 0) return;
                std::size_t kept = 0;
                for (std::size_t i = 0; i < used; ++i) {
                    auto term = partials[i];
                    if (std::abs(value) < std::abs(term)) std::swap(value, term);
                    auto total = value + term;
                    auto residual = term - (total - value);
                    if (residual != 0) partials[kept++] = residual;
                    value = total;
                }
                partials[kept++] = value;
                used = kept;
            };
            auto add_weighted = [&](double value, std::uint64_t weight) {
                for (const auto w : {static_cast<double>(weight >> 32) * 0x1p32,
                                     static_cast<double>(static_cast<std::uint32_t>(weight))}) {
                    const auto product = value * w;
                    add(std::fma(value, w, -product));
                    add(product);
                }
            };
            add_weighted(x, first_weight);
            add_weighted(y, last_weight);
            sum = 0;
            for (std::size_t i = 0; i < used; ++i) sum += partials[i];
        }
        const auto value = scale ? std::scalbn(sum / duration, exponent) : sum / duration;
        return std::clamp(value, std::min(a, b), std::max(a, b));
    };
    return {{interpolate(first.position.x, last.position.x), interpolate(first.position.y, last.position.y),
             interpolate(first.position.z, last.position.z)}, interpolate(first.gain, last.gain)};
}

inline std::uint64_t sample_distance(std::int64_t first, std::int64_t last) noexcept {
    return static_cast<std::uint64_t>(last) - static_cast<std::uint64_t>(first);
}

template <class State>
bool has_fractional_endpoints(const AdmRamp<State>& ramp) noexcept {
    return ramp.begin_fraction.numerator != 0 || ramp.end_fraction.numerator != 0;
}

struct AdmRampDistances {
    double from_begin;
    double to_end;
};

// The sample is inside [begin_sample, end_sample).
template <class State>
AdmRampDistances adm_ramp_distances(const AdmRamp<State>& ramp, std::int64_t sample) noexcept {
    const auto [begin_num, begin_den] = ramp.begin_fraction;
    const auto [end_num, end_den] = ramp.end_fraction;
    // Take the complement before converting so a fraction near one cannot
    // erase the remaining distance at the final active sample.
    return {static_cast<double>(sample_distance(ramp.begin_sample, sample)) +
                static_cast<double>(begin_num) / static_cast<double>(begin_den),
            static_cast<double>(sample_distance(sample, ramp.end_sample) - 1) +
                static_cast<double>(end_den - end_num) / static_cast<double>(end_den)};
}

} // namespace ooa::detail
