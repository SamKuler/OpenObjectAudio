// SPDX-License-Identifier: Apache-2.0
#include "eac3_allocation.hpp"

#include <algorithm>
#include <cstdlib>
#include <initializer_list>

namespace ooa::eac3 {
namespace {

// ETSI TS 102 366 V1.4.1 §6.2.3, Tables 6.12–6.13. The last edge is exclusive.
constexpr auto edges = [] {
    std::array<unsigned, 51> result{};
    for (unsigned i = 0; i < 50; ++i) {
        const unsigned width = i < 28 ? 1 : i < 35 ? 3 : i < 41 ? 6 : i < 45 ? 12 : 24;
        result[i + 1] = result[i] + width;
    }
    return result;
}();
using BandLevels = std::array<int, edges.size() - 1>;

// Table 6.14. A PSD unit represents 6/128 dB. For an address d, add the
// integer number of units in the power ratio 1 + 10^(-2d * 6/1280).
constexpr auto log_add = [] {
    constexpr double unit = 1.010851826147876; // 10^(6/1280)
    std::array<std::uint8_t, 256> correction{};
    double weaker = 1.0;
    for (auto& value : correction) {
        for (double power = unit; power <= 1.0 + weaker; power *= unit)
            ++value;
        weaker /= unit * unit;
    }
    return correction;
}();

// Absolute hearing thresholds in 16-PSD-unit steps at 48, 44.1 and 32 kHz
// (Table 6.15). These levels are indexed by critical band.
constexpr std::uint8_t threshold[3][50] = {
    {77, 77, 68, 64, 62, 60, 59, 59, 58, 58, 58, 58, 58, 57, 57, 57, 56, 56, 55, 55,
     54, 54, 53, 53, 52, 52, 51, 50, 49, 48, 47, 47, 47, 47, 48, 49, 52, 57, 62, 66,
     70, 73, 74, 70, 68, 68, 82, 128, 132, 132},
    {79, 79, 70, 65, 62, 61, 60, 59, 59, 58, 58, 58, 58, 58, 57, 57, 57, 56, 56, 56,
     55, 55, 54, 54, 53, 53, 52, 52, 50, 49, 48, 47, 47, 47, 47, 48, 50, 53, 57, 62,
     66, 69, 74, 73, 70, 68, 72, 99, 132, 132},
    {88, 88, 75, 69, 66, 63, 62, 61, 60, 59, 59, 59, 58, 58, 58, 58, 58, 58, 58, 58,
     57, 57, 57, 57, 56, 56, 56, 55, 54, 53, 52, 51, 50, 49, 48, 47, 47, 47, 48, 49,
     51, 53, 60, 65, 71, 74, 70, 68, 69, 78}
};

// Quantizer transitions for conventional mantissas and AHT (Tables 6.16 and E.2.1).
constexpr auto pointers(std::initializer_list<unsigned> transitions) {
    std::array<std::uint8_t, 64> result{};
    for (unsigned i = 0; i < result.size(); ++i) {
        const auto next = std::upper_bound(transitions.begin(), transitions.end(), i);
        result[i] = static_cast<std::uint8_t>(next - transitions.begin());
    }
    return result;
}
constexpr auto conventional = pointers({1, 6, 8, 11, 13, 15, 19, 23, 27, 31, 35, 39, 43, 47, 55});
constexpr auto high_efficiency = pointers({1, 2, 3, 4, 5, 6, 7, 8, 12, 15, 19, 23, 27, 31, 35, 39, 43, 47, 55});

constexpr int density(std::uint8_t exponent) noexcept {
    return (24 - exponent) * 128;
}

// §6.2.2.4. Before the first flat or rising band from band 2 onwards,
// the excitation follows the fast curve directly. Coupling starts with
// transmitted leak levels and tracks both decays from its first band,
// including ECPL at bin 13. Only channels starting at band 0 use lowcomp.
struct Excitation {
    int fast_decay, slow_decay, fast_gain, slow_gain;
    int fast, slow;
    bool tracking;
    int compensation{};

    int advance(unsigned band, int level, int next, bool coupled) noexcept {
        if (!coupled) {
            if (band >= 22) compensation = 0;
            else if (band >= 20) compensation = std::max(0, compensation - 128);
            else if (next - level == 256) compensation = band < 7 ? 384 : 320;
            else if (next < level) compensation = std::max(0, compensation - 64);
        }
        if (!tracking) {
            fast = level - fast_gain;
            slow = level - slow_gain;
            tracking = band == 6 || (band >= 2 && level <= next);
            return fast - compensation;
        }
        fast = std::max(fast - fast_decay, level - fast_gain);
        slow = std::max(slow - slow_decay, level - slow_gain);
        return std::max(fast - compensation, slow);
    }
};

} // namespace

bool allocate_bits(const AllocationParameters& params, const Bins& exponents,
                   unsigned begin, unsigned end, int snr_offset, unsigned fgaincod,
                   bool aht, std::span<const DeltaSegment> delta, Bins& bap) noexcept {
    if (begin >= end || end > edges.back()) return false;

    const auto first = static_cast<unsigned>(std::upper_bound(edges.begin(), edges.end(), begin)
                                              - edges.begin() - 1);
    // §4.4.3.51: coupling offsets count from the first coupling band.
    BandLevels adjustment{};
    unsigned position = first;
    for (const auto& segment : delta) {
        position += segment.offset;
        if (position + segment.length > adjustment.size()) return false;
        const int steps = static_cast<int>(segment.code) - (segment.code < 4 ? 4 : 3);
        std::fill_n(adjustment.begin() + position, segment.length, steps * 128);
        position += segment.length;
    }
    if (params.zero_snr) {
        std::fill(bap.begin() + begin, bap.begin() + end, 0);
        return true;
    }

    BandLevels levels{};
    unsigned last = first;
    for (unsigned bin = begin; bin < end; ++last) {
        int sum = density(exponents[bin++]);
        const auto stop = std::min(end, edges[last + 1]);
        while (bin < stop) {
            const int value = density(exponents[bin++]);
            const auto address = std::min(255, std::abs(sum - value) / 2);
            sum = std::max(sum, value) + log_add[static_cast<unsigned>(address)];
        }
        levels[last] = sum;
    }

    // Tables 6.6–6.11, using signed PSD units.
    constexpr int slow_gain[] = {1344, 1240, 1144, 1040};
    constexpr int knee[] = {0, 1792, 2304, 2816};
    constexpr int floors[] = {752, 688, 624, 560, 496, 368, 240, -2048};
    const int floor = floors[params.floorcod];
    const bool coupled = begin != 0;
    Excitation curve{
        (63 + 20 * static_cast<int>(params.fdcycod)) >> params.sr_shift,
        (15 + 2 * static_cast<int>(params.sdcycod)) >> params.sr_shift,
        (1 + static_cast<int>(fgaincod)) * 128, slow_gain[params.sgaincod],
        768 + static_cast<int>(params.cplfleak) * 256,
        768 + static_cast<int>(params.cplsleak) * 256, coupled
    };

    const auto& quantizer = aht ? high_efficiency : conventional;
    for (unsigned i = first; i < last; ++i) {
        // Repeating the last level leaves low-frequency compensation unchanged at LFE bin 6.
        const int next = i + 1 < last ? levels[i + 1] : levels[i];
        const int excitation = curve.advance(i, levels[i], next, coupled);
        const int boost = std::max(0, knee[params.dbpbcod] - levels[i]) / 4;
        const int hearing = threshold[params.fscod][i >> params.sr_shift] * 16;
        const int mask = std::max(excitation + boost, hearing) + adjustment[i];
        const int limit = floor + (std::max(0, mask - snr_offset - floor) & 0x1fe0);
        const auto stop = std::min(end, edges[i + 1]);
        for (auto bin = std::max(begin, edges[i]); bin < stop; ++bin) {
            const int address = std::clamp((density(exponents[bin]) - limit) / 32, 0, 63);
            bap[bin] = quantizer[static_cast<unsigned>(address)];
        }
    }
    return true;
}

} // namespace ooa::eac3
