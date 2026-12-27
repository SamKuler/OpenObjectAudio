// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ooa::ac4 {

inline constexpr unsigned max_ajoc_inputs = 16; // Full-band tracks in the adaptive downmix.
inline constexpr unsigned max_ajoc_decorr = 7;
using AjocGains = std::array<double, 64>;

// Dry and decorrelator input rows share the width of the actual downmix.
// Keep their 64-band gains contiguous, including the zero targets.
struct AjocRows {
    unsigned rows{}, columns{};
    std::vector<AjocGains> gains;

    void resize(unsigned count, unsigned inputs) {
        rows = count;
        columns = inputs;
        gains.resize(rows * inputs);
    }
    auto operator[](std::size_t row) { return std::span(gains).subspan(row * columns, columns); }
    auto operator[](std::size_t row) const { return std::span(gains).subspan(row * columns, columns); }
};

struct AjocMatrix {
    AjocRows dry; // One row per object, including inactive slots.
    std::vector<AjocGains> wet; // Object-major, one entry per decorrelator.
    AjocRows pre; // One input row per decorrelator.
};

struct AjocPoint {
    unsigned start{}, length{}; // First participating slot and ramp duration.
    AjocMatrix matrix;
};
struct AjocFrame {
    unsigned decorrelators{};
    std::vector<AjocPoint> points; // Zero points continues the previous ramp.
};

// Differential prediction uses the last coded target, independently of
// how far interpolation towards that target has progressed.
struct AjocState {
    struct Predictor {
        unsigned bands{}; // Valid prefix per column at the last point. Zero for inactive rows.
        bool coarse{};
        // The largest grid has 101 levels. DT adds at most ±100 before range validation.
        std::array<std::array<std::int16_t, 23>, max_ajoc_inputs + max_ajoc_decorr> values{};
    };
    std::optional<unsigned> decorrelators; // Fixed until the next splice.
    std::vector<Predictor> previous;

    void reset_prediction() { previous.clear(); }
};

// Reads exactly ajoc() at the current bit position. Clear prediction
// history for an independent substream.
[[nodiscard]] AjocFrame read_ajoc_matrix(BitReader& bits, unsigned upmix, AjocState& state,
                                         bool allow_wet = false, unsigned slots = 32, unsigned inputs = 5);

} // namespace ooa::ac4
