// SPDX-License-Identifier: Apache-2.0
#include "ace_stream.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;

constexpr double silence = -32.;
constexpr int refinement_limit = 8;

// The direct lag alphabet spans 3..1022. The measured stream uses
// a repeat flag where Table 9-41 signals a coefficient change.
void read_lts(Bits& bits, Stream& s, const Stream* previous) {
    if (!bits.flag()) return;
    if (s.predictive && previous->lag) {
        const auto delta = negative_rice(bits.limited(1020, 4, 127));
        s.lag = static_cast<unsigned>(modular(static_cast<int>(previous->lag) + delta, 3, 1022));
        s.lts_bit = bits.flag();
        if (static_cast<bool>(s.lts_bit) == (s.options.lts_flag == LtsFlag::reuse)) {
            s.coefficients = previous->coefficients;
            s.lts_filter = previous->lts_filter;
            return;
        }
    } else {
        s.lag = 3 + bits.uniform(1020);
    }
    s.lts_filter = static_cast<int>(bits.uniform(29));
    const auto& taps = tables::lts[static_cast<unsigned>(s.lts_filter)];
    for (unsigned i = 0; i < s.coefficients.size(); ++i) s.coefficients[i] = static_cast<float>(taps[i]);
}

// Table 9-46. The frequency predictor accumulates the weighted residuals
// of earlier bands of this channel. The time predictor uses the preceding
// frame's refined value, before restoring the band's reference offset.
void primary(Bits& bits, Stream& s, const Stream* previous) {
    const auto& config = tables::bands(s.rate);
    const unsigned group = s.predictive ? 0 : 1;
    const auto boost = bits.unary(6);
    std::array<double, 2> frequency{};
    std::array<int, 2> residual{};
    for (unsigned band = 0; band < s.effective_bands; ++band) {
        const auto& code = tables::golomb[group][s.short_frame][band];
        for (unsigned ch = s.first; ch < s.first + s.active; ++ch) {
            frequency[ch] += residual[ch] * tables::b_predictor[group][band];
            residual[ch] = positive_rice(bits.limited(code.alpha, code.k + boost, code.limit));
            const double history = s.predictive ? std::max(-16., previous->with_offset[ch][band]) : 0.;
            // LNFP multiplication discards the low ten bits, including for negatives.
            const double time = std::floor(history * tables::f_predictor[group][band] * 1024.) / 1024.;
            s.with_offset[ch][band] = time + frequency[ch] + residual[ch];
            s.lognorm[ch][band] = s.with_offset[ch][band] + config.offset[band];
        }
    }
}

// Tables 9-47..50. In differential mode the omitted suffix describes
// zero changes, so the last block count continues through the suffix.
void read_blocks(Bits& bits, Stream& s) {
    const bool changed = bits.flag();
    const auto mode = changed ? bits.unary(4) : 0;
    const unsigned length = changed ? 1 + bits.uniform(s.effective_bands) : 0;
    const unsigned narrow = s.rate == 48000 ? 8 : 6;
    const int base = s.short_frame ? 3 : 0;
    int shift = 0;
    for (unsigned band = 0; band < s.effective_bands; ++band) {
        const unsigned alpha = band < narrow ? 4 : 5;
        const auto code = band >= length ? 0 : (mode & 1) ? bits.uniform(alpha) : bits.unary(alpha);
        if (mode < 2) {
            shift = modular(shift + positive_rice(code), -base, static_cast<int>(alpha) - 1 - base);
        } else if (s.short_frame) {
            constexpr int wide[]{0, 1, -1, -2, -3};
            shift = band < narrow ? -static_cast<int>(code) : wide[code];
        } else {
            shift = static_cast<int>(code);
        }
        s.blocks[band] = 1u << (base + shift);
    }
}

void first_budget(Stream& s) {
    const auto& config = tables::bands(s.rate);
    const int active = static_cast<int>(s.active);
    const int channels = static_cast<int>(s.channels);
    // Each allocation model has already capped its per-band quota.
    for (unsigned band = 0; band < s.effective_bands; ++band) {
        if (band >= s.coded_bands) {
            s.refinement[band] = s.alloc[band] / active;
            s.alloc[band] = 0;
            continue;
        }
        const int quota = s.alloc[band];
        // Table 9-70 uses all stream channels for both density and
        // the per-channel cap. Tables 9-52 and 9-72 charge only the
        // indices actually read, including left-only and right-only AUs.
        const int bins = static_cast<int>(config.size[band]) * channels;
        double estimate = quota + bins * config.delta[band];
        if (estimate < 3 * bins) {
            const auto boost = std::round(tables::boost[band] * 1024.) / 1024.;
            // Table 9-71 applies the multiplier twice. The experimental
            // variants instead add the Table 10-11 value per spectral bin.
            const int multiplier = estimate < 2 * bins ? 2 : 1;
            estimate += boost * multiplier * (s.options.refinement == Refinement::per_band ? multiplier : bins);
        }
        const int rounded = static_cast<int>((estimate + bins / 2) / bins);
        s.refinement[band] = std::clamp(rounded, 0, std::min(refinement_limit, quota / channels));
        s.alloc[band] -= s.refinement[band] * active;
    }
}

// Saved bits get first claim. Distribute the remaining complete groups in
// order of increasing frequency, skipping saved bands on the first pass.
Bands<int> late_budget(const Stream& s, unsigned left) {
    Bands<int> late{};
    int groups = static_cast<int>(left / s.active);
    for (unsigned band = 0; band < s.effective_bands; ++band) {
        if (s.refinement[band] < refinement_limit) {
            late[band] = s.saved[band];
            groups -= late[band];
        }
    }
    for (int pass = 0; groups && pass < refinement_limit; ++pass) {
        const int before = groups;
        for (unsigned band = 0; band < s.effective_bands && groups; ++band) {
            if ((!pass && s.saved[band]) || s.refinement[band] + late[band] >= refinement_limit) continue;
            ++late[band];
            --groups;
        }
        if (pass && groups == before) break;
    }
    return late;
}

// Both passes read one index per active channel, band first. The second
// pass subdivides the interval selected by the first (Tables 9-73..75).
void refine(Bits& bits, Stream& s, const Bands<int>& budget, bool late) {
    const auto& config = tables::bands(s.rate);
    for (unsigned band = 0; band < s.effective_bands; ++band) {
        const int width = budget[band];
        if (!width) continue;
        const int level = late ? s.refinement[band] : 0;
        const int extent = 1 << width;
        for (unsigned ch = s.first; ch < s.first + s.active; ++ch) {
            const int code = static_cast<int>(bits.read(static_cast<unsigned>(width)));
            s.with_offset[ch][band] += std::ldexp(2 * code + 1 - extent, -1 - width - level);
            s.lognorm[ch][band] = s.with_offset[ch][band] + config.offset[band];
        }
    }
}

void scale(Stream& s) {
    const auto& config = tables::bands(s.rate);
    for (unsigned ch = s.first; ch < s.first + s.active; ++ch) {
        for (unsigned band = 0; band < s.effective_bands; ++band) {
            const auto power = s.lognorm[ch][band];
            const float norm = power == silence ? 0.f : std::exp2(static_cast<float>(power));
            if (!std::isfinite(norm)) throw "invalid_ace_lognorm"sv;
            for (unsigned i = config.boundary[band]; i < config.boundary[band + 1]; ++i)
                s.spectra[ch][i] *= norm;
        }
    }
}
} // namespace

void decode_stream(Bits& bits, Stream& s, const Stream* previous, StreamTrace* trace) {
    const unsigned payload = bits.left();
    s.coding_mode = bits.unary(4);
    s.first = s.channels == 2 && s.coding_mode == 3 ? 1 : 0;
    s.active = s.coding_mode == 0 ? s.channels : 1;
    s.coded_bands = s.effective_bands;
    for (auto& row : s.with_offset) row.fill(silence);
    for (auto& row : s.lognorm) row.fill(silence);
    if (trace) {
        trace->payload = payload;
        trace->lts_marks[0] = bits.used();
    }
    read_lts(bits, s, previous);
    if (trace) trace->lts_marks[1] = bits.used();
    if (s.coding_mode == 1) return;

    s.highres = payload >= 1360 * s.active && bits.flag();
    s.short_frame = bits.flag();
    s.shf = bits.flag();
    s.thf = s.short_frame && bits.flag();
    primary(bits, s, previous);
    read_blocks(bits, s);
    s.conditioning = bits.read(2);

    const auto& config = tables::bands(s.rate);
    for (unsigned band = 0; band < s.effective_bands; ++band) {
        s.alloc_min[band] = static_cast<int>(std::max(s.channels, config.alloc_min[band]));
        s.alloc_max[band] = static_cast<int>(s.active * config.alloc_max[band] +
                                            (s.channels == 2 ? config.size[band] : 0));
    }
    if (trace) {
        trace->initial_lognorm = s.lognorm;
        trace->marks[0] = bits.used();
    }
    read_allocation(bits, s, previous, trace);
    if (trace) trace->marks[1] = bits.used();
    first_budget(s);
    refine(bits, s, s.refinement, false);
    if (trace) trace->marks[2] = bits.used();
    s.unallocated = static_cast<int>(bits.left()) - std::accumulate(s.alloc.begin(), s.alloc.end(), 0);
    read_bands(bits, s);
    if (trace) trace->marks[3] = bits.used();
    refine(bits, s, late_budget(s, bits.left()), true);
    if (trace) {
        trace->marks[4] = bits.used();
        trace->spare_nonzero = bits.remaining_nonzero();
    }
    scale(s);
}

} // namespace ooa::dts::ace
