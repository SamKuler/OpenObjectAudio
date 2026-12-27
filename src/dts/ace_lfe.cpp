// SPDX-License-Identifier: Apache-2.0
#include "ace_lfe.hpp"

#include <ooa_dts_ace.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;
using Samples = std::array<double, 16>;

// TS 103 491 Table 9-31 names a quantizer without supplying its values.
// OOA's experimental LAR model uses the midpoint of each nonzero bin
// and a Q16 reflection coefficient. Index zero encodes no reflection.
double reflection(unsigned code) {
    const int bin = negative_rice(code);
    if (!bin) return 0.;
    const auto midpoint = (std::abs(bin) + .5) / 32.;
    const auto magnitude = std::round(std::tanh(midpoint) * 65536.) / 65536.;
    return bin < 0 ? -magnitude : magnitude;
}

// Tables 9-131 and 9-136 specify 16 input samples for each of 64 phases.
// Mirror Table 10-20's half kernel. Its full sum is one, so compensate for
// the 63 inserted zeros to preserve the level of the low-rate signal.
void interpolate(const Samples& previous, const Samples& next, std::span<float, 1024> output) {
    std::array<double, 32> joined;
    std::copy(previous.begin(), previous.end(), joined.begin());
    std::copy(next.begin(), next.end(), joined.begin() + previous.size());
    for (unsigned block = 0; block < 16; ++block) {
        for (unsigned phase = 0; phase < 64; ++phase) {
            double sum = 0.;
            for (unsigned k = 0; k < 8; ++k) {
                sum += tables::lfe[64 * k + phase] * joined[block + 15 - k];
                sum += tables::lfe[64 * k + 63 - phase] * joined[block + k];
            }
            if (!(std::abs(sum * 64) <= std::numeric_limits<float>::max()))
                throw "invalid_ace_lfe_level"sv;
            output[64 * block + phase] = static_cast<float>(sum * 64);
        }
    }
}
} // namespace

void decode_lfe(Bits& bits, LfeState& state, std::span<float, 1024> output, bool predictive) {
    auto width = 8 + 2 * bits.uniform(3);
    const auto savings = bits.read(2);
    const auto norm = bits.read(6);
    // Table 9-137 uses the cube root of two per level.
    const auto scale = std::exp2(-static_cast<double>(norm) / 3.);
    Samples next;
    // A non-predictive payload starts a fresh noise sequence.
    auto noise = predictive ? state.noise : std::minstd_rand{};
    if (!savings && norm > 60) {
        // Informative §9.11.4.3. Retain the generator across frame boundaries.
        for (auto& x : next) x = ((noise() >> 7) * 0x1p-23 - 1.) * 1.73 * scale;
    } else {
        double a = 0., b = 0.;
        if (savings) {
            if (!predictive) throw "invalid_ace_lfe_prediction"sv;
            width -= savings + 1;
            const auto r0 = reflection(bits.uniform(255));
            const auto r1 = reflection(bits.uniform(255));
            // Order-two step-up recursion from reflection to AR coefficients.
            a = -r0 * (1 + r1);
            b = -r1;
        } else if (norm > 45) {
            width -= 4;
        }
        const auto k = bits.uniform(width);
        const auto step = (4.48 * scale) / (1u << (width - 1));
        auto older = state.pending[14], recent = state.pending[15];
        for (auto& x : next) {
            const auto index = negative_rice(bits.golomb(1u << width, k));
            x = index * step + a * recent + b * older;
            older = recent;
            recent = x;
        }
    }
    if (bits.left() >= 8) throw "invalid_ace_lfe_size"sv;
    if (state.primed) interpolate(state.pending, next, output);
    state.pending = next;
    state.noise = noise;
    state.primed = true;
}

void flush_lfe(const LfeState& state, std::span<float, 1024> output) {
    interpolate(state.pending, {}, output);
}

} // namespace ooa::dts::ace
