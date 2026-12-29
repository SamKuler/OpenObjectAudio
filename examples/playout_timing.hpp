// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Micros = std::chrono::duration<double, std::micro>;

unsigned number(std::string_view s, unsigned limit) {
    unsigned n;
    const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (err != std::errc{} || end != s.data() + s.size() || !n || n > limit)
        throw std::runtime_error("Invalid count: " + std::string(s));
    return n;
}

Clock::duration offset(std::uint64_t tick, unsigned period, unsigned rate) {
    // Derive each boundary from the sample clock to avoid cumulative rounding.
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(double(tick) * period / rate));
}

double percentile(std::vector<double>& values, double p) {
    if (values.empty()) return 0;
    const auto index = static_cast<std::size_t>(p * static_cast<double>(values.size() - 1) + .5);
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(index), values.end());
    return values[index];
}

std::string summary(std::vector<double> values, double peak = 0) {
    char text[160];
    if (!values.empty()) peak = std::max(peak, *std::ranges::max_element(values));
    std::snprintf(text, sizeof text, "{\"p50\":%.2f,\"p90\":%.2f,\"p99\":%.2f,\"p999\":%.2f,\"max\":%.2f}",
                  percentile(values, .5), percentile(values, .9), percentile(values, .99),
                  percentile(values, .999), peak);
    return text;
}

// Streaming percentiles describe the most recent window. Preserve the true
// maximum and observation count even when a long stream wraps the window.
class Timings {
public:
    static constexpr std::size_t capacity = 65536;

    void add(double us) noexcept {
        samples[count++ % capacity] = us;
        peak = std::max(peak, us);
    }

    std::uint64_t size() const noexcept { return count; }

    std::string report() && {
        if (count < capacity) samples.resize(static_cast<std::size_t>(count));
        return summary(std::move(samples), peak);
    }

private:
    std::vector<double> samples = std::vector<double>(capacity);
    std::uint64_t count{};
    double peak{};
};
} // namespace
