// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ace_bits.hpp"

#include <array>
#include <random>

namespace ooa::dts::ace {

struct LfeState {
    std::array<double, 16> pending{};
    std::minstd_rand noise{};
    bool primed{};
};

// The first payload of a set only primes the interpolator. Its output
// buffer may still hold the preceding set's last frame.
void decode_lfe(Bits& bits, LfeState& state, std::span<float, 1024> output, bool predictive);
void flush_lfe(const LfeState& state, std::span<float, 1024> output);

} // namespace ooa::dts::ace
