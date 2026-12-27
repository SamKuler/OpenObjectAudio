// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/lbr_synthesis.hpp"

#include <ooa_dts_lbr.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa::dts::lbr;
using std::numbers::pi;

// Independent time-domain reference. Expand each line over the full IMDCT
// window, adding both halves directly into a continuous two-AU buffer.
void add_line(std::vector<double>& pcm, unsigned n, unsigned step, unsigned line, double value) {
    for (unsigned t = 0; t < 2 * n; ++t) {
        const unsigned j = std::min(t, 2 * n - 1 - t);
        double window;
        if (n == 128) {
            window = tables::longWindow[j];
        } else {
            const double u = (1 - std::cos(pi * (j + 0.5) / n)) / 2;
            window = std::sqrt(10 * std::pow(u, 3) * std::pow(1 - u, 2) +
                               5 * std::pow(u, 4) * (1 - u) + std::pow(u, 5));
        }
        const double phase = pi * (t + 0.5 + n / 2) * (line + 0.5) / n;
        pcm[step * n + t] += value * window * std::cos(phase) / 33554432;
    }
}

void check_filterbank(unsigned n, unsigned coded) {
    const unsigned frames = 32 * n;
    std::vector<float> tones(32 * coded), residual(32 * coded), actual(2 * frames);
    std::vector<double> expected(2 * frames);
    const unsigned line = coded >= 64 ? 52 : coded - 1;
    tones[31 * coded + line] = 800000;
    add_line(expected, n, 31, line, 800000);

    // Table 9-34. The final four residual samples contribute to the last
    // spectrum of this AU and the first spectrum of the next one.
    constexpr double window[]{0.02281089288256, 0.41799773023326,
                              0.90844807089885, 0.99973979773034};
    constexpr double alias[]{0.30865828381746, 0.03806023374436};
    for (unsigned b = 0; b < coded / 4; ++b) {
        const unsigned pos = b % 4;
        const float sample = b % 2 ? -230000.0f : 340000.0f;
        residual[b * 128 + 124 + pos] = sample;
        for (unsigned t : {pos, pos + 4}) {
            const unsigned step = t < 4 ? 32 : 31;
            for (unsigned k = 0; k < 4; ++k) {
                const double phase = pi * (2 * t + 5) * (2 * k + 1) / 16;
                const double value = sample * window[std::min(t, 7 - t)] * std::cos(phase) *
                                     std::sqrt(16.0 / coded);
                const unsigned bin = 4 * b + k;
                // Project each impulse onto its own bin and any neighbour
                // affected by the residual anti-alias filter.
                if (k < 2 && b >= 13) {
                    add_line(expected, n, step, bin, value * (1 - alias[k]));
                    add_line(expected, n, step, 4 * b - 1 - k, value * alias[k]);
                } else if (k >= 2 && b >= 12 && b + 1 < coded / 4) {
                    add_line(expected, n, step, bin, value * (1 - alias[3 - k]));
                    add_line(expected, n, step, 4 * b + 7 - k, -value * alias[3 - k]);
                } else {
                    add_line(expected, n, step, bin, value);
                }
            }
        }
    }

    Synthesis synth;
    synth.process(tones, residual, std::span(actual).first(frames));
    std::ranges::fill(residual, 0.f);
    synth.process({}, residual, std::span(actual).last(frames));
    for (unsigned i = 0; i < actual.size(); ++i)
        if (!(std::abs(actual[i] - expected[i]) < 1e-8))
            throw std::runtime_error("LBR filterbank differs from direct MDCT/IMDCT");
}
} // namespace

int main() {
    for (unsigned coded : {32u, 64u, 128u}) {
        check_filterbank(coded, coded);
        check_filterbank(coded * 3 / 2, coded);
        if (coded <= 64) {
            check_filterbank(coded * 2, coded);
            check_filterbank(coded * 3, coded);
        }
    }
    check_filterbank(128, 32);
    for (unsigned output : {32u, 48u, 64u, 128u}) check_filterbank(output, 16);
}
