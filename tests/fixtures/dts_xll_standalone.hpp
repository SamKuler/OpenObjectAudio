// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_xll_buffer.hpp"
#include "dts_uhd_bands.hpp"

namespace dts_fixture::standalone {

// Table 8-4. Each band carries two segments and its own CRCs. The
// direct beds use a primary L/R pair and supplementary folds.
inline Bytes band_frame(unsigned rate_code, std::span<const Set> sets,
                        std::span<const dts_uhd_fixture::bands::Channel> channels, bool upper_mix) {
    const auto width = [](const Set& set) { return set.storage ? set.storage : 24u; };
    const unsigned allocation = sets.size() == 1 && width(*sets.begin()) == 16 ? 4 : 5;
    Bytes body, payload;
    Bits navi;
    for (const auto& set : sets) {
        const auto count = set.channels, bits = width(set);
        Bits h;
        // The original 26-byte speaker header fits eight coefficients.
        const auto codes = static_cast<unsigned>(set.matrix.size());
        const unsigned extra = codes > 8 ? ((codes - 8) * 9 + 7) / 8 : 0;
        const unsigned size = set.mask ? 26 + extra : set.replacement ? 12 : 10;
        h.put(10, size - 1); h.put(4, count - 1); h.put(count, (1u << count) - 1);
        h.put(5, bits - 1); h.put(5, bits - 1); h.put(4, rate_code);
        h.put(2, 0); h.put(2, set.replacement);
        if (set.replacement) h.put(1, set.active);
        if (set.mask) {
            h.put(1, !set.first_channel || set.primary);
            h.put(1, !set.matrix.empty());
            if (!set.matrix.empty()) h.put(1, 1); // Embedded.
            h.put(1, !set.parallel);
            for (auto code : set.matrix) h.put(9, code);
            h.put(1, 1); h.put(11, set.mask);
        } else h.put(1, 0); // External matrix input.
        h.put(1, 0); // Two bands.
        for (unsigned band = 0; band < 2; ++band) h.put(1 + 6 * count, 0);
        if (!set.matrix.empty()) h.put(1, upper_mix);
        h.put(2, 0);
        h.data.resize(size - 2);
        h.crc();
        body.insert(body.end(), h.data.begin(), h.data.end());
    }
    for (unsigned band : {0u, 1u}) {
        for (unsigned start : {0u, 512u}) {
            auto remaining = channels;
            for (const auto& set : sets) {
                const auto bits = width(set);
                const auto group = remaining.first(set.channels);
                remaining = remaining.subspan(set.channels);
                Bits part;
                if (start) part.put(1, 1); // Reuse linear coding.
                else {
                    part.put(2, 2); part.put(allocation, 0); part.put(allocation, bits - 1);
                }
                for (const auto& ch : group)
                    for (auto v : std::span(ch.codes[band]).subspan(start, 512)) part.put(bits, v);
                if (band && !start) {
                    part.put(5, 31);
                    for (const auto& ch : group)
                        for (auto x : ch.history) part.put(32, static_cast<unsigned>(x));
                }
                part.crc();
                navi.put(16, static_cast<unsigned>(part.data.size() - 1));
                payload.insert(payload.end(), part.data.begin(), part.data.end());
            }
        }
    }
    navi.crc();
    body.insert(body.end(), navi.data.begin(), navi.data.end());
    body.insert(body.end(), payload.begin(), payload.end());
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, static_cast<unsigned>(sets.size()), false, 9, 3);
}

// Leave channels unassigned for an external matrix. A single 16-bit
// set uses four-bit ABIT. Additional sets widen the field to five.
inline Bytes matrix_bands(unsigned rate_code, std::initializer_list<Set> sets) {
    using namespace dts_uhd_fixture::bands;
    std::vector<Channel> channels;
    for (const auto& set : sets)
        for (unsigned ch = 0; ch < set.channels; ++ch)
            channels.push_back(analyse(2048, [&](unsigned i) { return sample(set.first_channel + ch, i); }));
    return band_frame(rate_code, sets, channels, false);
}

// §8.6.2.3. Both parallel matrices address L/R. The first folds in
// 24-bit C, the second folds in the 16-bit surrounds. With two -3 dB
// scales their effective Q15 gains are 32767 and ±65536 respectively.
inline Bytes parallel(unsigned au) {
    constexpr unsigned centre[]{473, 473, 473, 473};
    constexpr unsigned surround[]{473, 497, 0, 0, 473, 0, 241, 0};
    Bytes body;
    append_sets(body, {{2, 0, 6},
                       {.channels = 1, .first_channel = 2, .mask = 1, .matrix = centre, .parallel = true},
                       {.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround,
                        .storage = 16, .parallel = true}},
                24, false, {}, [au](unsigned channel, unsigned i) {
                    const unsigned t = i + 1000 * au;
                    if (channel >= 3) return sample(channel, t);
                    const int c = 16 * sample(0, t);
                    if (channel == 2) return c;
                    const int fold = (32767 * c + 16384) >> 15;
                    return sample(channel + 1, t) + fold + (channel ? -512 : 512) * sample(channel + 3, t);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    return wrap_xll(xll_frame(body, 3), 6, 24);
}

// Two stereo versions share the same speaker positions. Each XLL
// frame independently selects its version, including on a cold seek.
inline Bytes alternates() {
    Bytes stream;
    for (bool second : {false, true, true, false}) {
        Bytes body;
        append_sets(body, {{.channels=2, .first_channel=0, .mask=6, .replacement=1, .active=!second},
                           {.channels=2, .first_channel=2, .mask=6, .primary=true, .replacement=1, .active=second}},
                    24);
        const auto au = wrap_xll(xll_frame(body, 2), 2, 24);
        stream.insert(stream.end(), au.begin(), au.end());
    }
    return stream;
}

// OOA compatibility case with parallel matrices. Two versions of C
// replace each other ahead of a 16-bit surround set. The versions differ
// in signal, scale and coefficients. Following the documented magnitude
// chain from C.9, version A folds C into L and R at 32767 and the
// surround pair at +/-65536. Version B folds C into L only, at -32768.
// Its unity scale leaves the surround pair at +/-46341.
namespace alternate {
struct Gains {
    int centre_left, centre_right, surround;
};
inline constexpr Gains first{32767, 32767, 65536}, second{-32768, 0, 46341};

inline int centre(bool version, unsigned t) { return 16 * sample(version ? 6 : 2, t); }

// One rounding per contribution, half steps toward +infinity.
inline int fold(int gain, int source, unsigned shift) {
    return static_cast<int>((std::int64_t{gain} * source + (std::int64_t{1} << (shift - 1))) >> shift);
}

// Coded channels 0..5 are L R C Ls Rs LFE. Version B codes C as channel 6.
inline int original(unsigned channel, bool version, unsigned t) {
    return channel == 2 ? centre(version, t) : sample(channel, t);
}

inline constexpr unsigned centre_a[]{473, 473, 473, 473};
inline constexpr unsigned centre_b[]{497, 241, 497, 0};
inline constexpr unsigned surround[]{473, 497, 0, 0, 473, 0, 241, 0};

inline Bytes frame(bool version, unsigned au, bool residual = false) {
    const auto& g = version ? second : first;
    Bytes body;
    append_sets(body, {{.channels = 2, .first_channel = 0, .mask = 6, .residual = residual},
                       {.channels = 1, .first_channel = 2, .mask = 1, .matrix = centre_a,
                        .parallel = true, .replacement = 1, .active = !version},
                       {.channels = 1, .first_channel = 6, .mask = 1, .matrix = centre_b,
                        .parallel = true, .replacement = 1, .active = version},
                       {.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround,
                        .storage = 16, .parallel = true}},
                24, false, {}, [&](unsigned channel, unsigned i) {
                    const unsigned t = i + 1000 * au;
                    if (channel == 2 || channel == 6) return centre(channel == 6, t);
                    if (channel >= 3) return sample(channel, t);
                    const int c = centre(version, t);
                    return sample(channel, t) + fold(channel ? g.centre_right : g.centre_left, c, 15) +
                           fold(channel ? -g.surround : g.surround, sample(channel + 3, t), 7);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, 4);
}

// §8.3.2. Both C versions lie outside the hierarchy. Put them
// between L and R when they are primary and after R otherwise.
// The fixed surround matrix always carries exactly two target columns.
inline Bytes hierarchy(unsigned au) {
    const bool primary = au >= 2;
    const auto centre_set = [=](unsigned ch, bool active) {
        return Set{.channels = 1, .first_channel = ch, .mask = 1, .precision = 20,
                   .primary = primary, .parallel = true, .replacement = 1, .active = active};
    };
    const bool second = au == 1 || au == 2;
    const auto a = centre_set(2, !second), b = centre_set(6, second);
    const Set l{1, 0, 2};
    const Set r{.channels = 1, .first_channel = 1, .mask = 4, .primary = true};
    const Set rear{.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround, .storage = 16};
    Bytes body;
    const std::initializer_list<Set> split{l, a, b, r, rear}, separate{{2, 0, 6}, a, b, rear};
    const auto sets = primary ? split : separate;
    append_sets(body, sets, 24, true, {0, 4}, [au](unsigned ch, unsigned i) {
        const auto t = 1000 * au + i;
        const auto direct = sample(ch, t);
        if (ch >= 2) return direct;
        return direct + fold(ch ? -46341 : 46341, sample(ch + 3, t), 7);
    });
    while ((14 + body.size()) % 4) body.push_back(0);
    return wrap_xll(xll_frame(body, static_cast<unsigned>(sets.size()), true), 6, 24);
}

// §8.3.2. The compact forms mark only the selected C as primary.
// The physical forms carry both versions in wire order. Alternate
// between a matrix for the active version and one for both versions.
enum class MatrixCase {
    parallel, loro, physical_parallel, physical_loro, physical_hierarchy, selected_loro, occupied_mask
};

inline Bytes primary(unsigned au, MatrixCase mode) {
    const bool selected = mode == MatrixCase::selected_loro;
    const bool loro = selected || mode == MatrixCase::loro || mode == MatrixCase::physical_loro;
    const bool physical = mode != MatrixCase::parallel && mode != MatrixCase::loro;
    const bool occupied = mode == MatrixCase::occupied_mask;
    const bool hierarchy = mode == MatrixCase::physical_hierarchy || occupied;
    const unsigned mask_bits = occupied ? 6 : 11;
    const bool second = au == 1 || au == 2;
    const bool a = !second || au % 2, b = second || au % 2;
    constexpr unsigned stereo[]{497, 0, 473, 217, 0, 449, 0, 497, 217, 0, 473, 241};
    // Version B reverses the centre polarity when it carries the matrix.
    const unsigned left_b = selected ? 217 : 473, right_b = selected ? 473 : 217;
    const unsigned stereo_ab[]{497, 0, a ? 473u : 0, b ? left_b : 0, 217, 0, 449,
                               0, 497, a ? 217u : 0, b ? right_b : 0, 0, 473, 241};
    constexpr unsigned parallel[]{497, 497, 0, 0, 497, 0, 241, 0, 497, 0, 0, 473};
    // With B selected, code 465 starts like an enabled six-bit
    // mask 0x34. It has three positions but R is already in L/R.
    const unsigned scale = occupied ? 465 : 497;
    const unsigned weight = occupied ? 465 : 473;
    // B uses the negative of its scale as the LFE coefficient in
    // the shared matrix. D.11 gives a net gain of -32768 in Q15.
    const unsigned fold_ab[]{497, 497, 0, 0, 497, 0, 241, 0,
                             a ? scale : 497, 0, 0, a ? weight : 0,
                             b ? 465u : 497, 0, 0, b ? 209u : 0};
    const auto version = [=](unsigned ch, bool active) {
        return Set{.channels = 1, .first_channel = ch, .mask = 1, .precision = 20,
                   .primary = !hierarchy && (active || physical), .parallel = !hierarchy,
                   .replacement = 1, .active = active};
    };
    Set sets[]{{2, 0, 6}, version(2, !second), version(6, second),
               {.channels = 3, .first_channel = 3, .mask = 0x38, .storage = 16, .primary = loro, .parallel = !hierarchy}};
    if (loro) {
        // A full matrix may be on a fixed primary or on the selected
        // C itself, before or after the other physical C header.
        constexpr unsigned order[]{1, 0, 2, 3};
        const unsigned full_owner = selected ? 1 + second : (au % 2) * 3;
        auto& owner = sets[physical ? full_owner : order[au]];
        owner.matrix = physical ? std::span<const unsigned>(stereo_ab) : std::span<const unsigned>(stereo);
        owner.embedded = false;
    } else sets[3].matrix = physical ? std::span<const unsigned>(fold_ab) : std::span<const unsigned>(parallel);

    Bytes body;
    append_sets(body, {sets[0], sets[1], sets[2], sets[3]}, 24, true, {0, 4}, [=](unsigned ch, unsigned i) {
        const auto t = 1000 * au + i;
        const auto direct = sample(ch, t);
        if (!loro) {
            if (ch < 2) return direct + (ch ? -256 : 256) * sample(ch + 3, t);
            // D.11 index 208 for both scale and coefficient gives
            // (103868 * 20675 + 32768) >> 16 = 32768 in Q15.
            if (!physical && ch == (second ? 6u : 2u)) return direct + fold(23170, sample(5, t), 11);
            if (physical && ch == 2 && a) return direct + fold(occupied ? 32768 : 23170, sample(5, t), 11);
            if (physical && ch == 6 && b) return direct - sample(5, t) * 16;
        }
        return direct;
    }, 12, 256, mask_bits);
    while ((14 + body.size()) % 4) body.push_back(0);
    return wrap_xll(xll_frame(body, 4, true, 8, 0, mask_bits), 6, 24);
}

// The first frame waits one AU. Then B, B, A, one per AU.
inline std::vector<Bytes> stream() {
    const auto first = frame(false, 1);
    const pbr::View data(first);
    return {
        pbr::packet({}, data.first(8), {.channels = 6, .delay = 1}),
        pbr::packet({}, data.subspan(8), {.static_fields = false, .sync = false}),
        pbr::packet({}, frame(true, 2), {.static_fields = false}),
        pbr::packet({}, frame(true, 3), {.static_fields = false}),
        pbr::packet({}, frame(false, 4), {.static_fields = false})
    };
}

// §§8.6.2.3–4 require nReplacementSet=0 for the fold. A and B carry
// independent centre signals. Only the fixed surrounds fold into L/R.
// The separate version_rows case exercises OOA's compatibility convention
// for embedded matrices on replacement sets.
enum class Fold { low, both, hierarchical, detached_primary, version_rows, physical_parallel, physical_hierarchy };

inline Bytes dual(unsigned rate, unsigned au, bool version, Fold mode, bool rear_first = false) {
    using namespace dts_uhd_fixture::bands;
    std::array<Set, 4> sets{{
        {2, 0, 6},
        {.channels = 1, .first_channel = 2, .mask = 1, .replacement = 1, .active = !version},
        {.channels = 1, .first_channel = 6, .mask = 1, .replacement = 1, .active = version},
        {.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround, .storage = 16, .parallel = true}
    }};
    constexpr unsigned physical_rows[]{473, 497, 0, 0, 473, 0, 241, 0,
                                       497, 0, 0, 473, 465, 0, 0, 209};
    const bool physical = mode == Fold::physical_hierarchy || mode == Fold::physical_parallel;
    if (physical) {
        sets[1].primary = sets[2].primary = sets[3].parallel = mode == Fold::physical_parallel;
        sets[3].matrix = physical_rows;
    }
    if (mode == Fold::version_rows) {
        sets[1].matrix = centre_a;
        sets[2].matrix = centre_b;
        sets[1].parallel = sets[2].parallel = true;
    }
    if (mode == Fold::detached_primary) {
        sets[1].primary = sets[2].primary = true;
        sets[1].parallel = sets[2].parallel = true;
        sets[1].storage = sets[2].storage = 16;
        sets[3].parallel = false;
    }
    // A fixed hierarchical fold precedes every replacement. Its 2
    // targets and all 8 coefficients are fixed before either C version.
    if (mode == Fold::hierarchical) {
        sets[3].parallel = false;
        rear_first = true;
    }
    if (rear_first) std::rotate(sets.begin() + 1, sets.end() - 1, sets.end());
    std::vector<Channel> channels;
    for (const auto& set : sets) {
        for (unsigned c = 0; c < set.channels; ++c) {
            // Two positive, two negative. Both bands and the seven
            // history entries are nonzero after the inverse lifts.
            const auto ch = set.first_channel + c;
            channels.push_back(analyse(2048, [=](unsigned i) {
                const int x = static_cast<int>((ch + 1) * 1301 + 1000 * au + i);
                return (i & 2 ? -x : x) * ((ch == 2 || ch == 6) && mode != Fold::detached_primary ? 16 : 1);
            }));
        }
    }
    const bool upper = mode != Fold::low;
    const auto& gains = version ? second : first;
    // Fold on the native grid of each band, including the initial
    // decimator state. D.11 gives +/-round(32768 * sqrt(2)) = +/-46341.
    // A 16-bit surround into 24-bit L/R shifts by 15 + 16 - 24 = 7.
    const auto mix = [&](Channel& dest, const Channel& src, int gain, unsigned shift) {
        const auto decode = [](unsigned code) { return static_cast<int>(code >> 1) ^ -int(code & 1); };
        for (unsigned b = 0; b < (upper ? 2u : 1u); ++b) {
            auto& row = dest.codes[b];
            for (unsigned i = 0; i < row.size(); ++i) {
                const int value = decode(row[i]) + fold(gain, decode(src.codes[b][i]), shift);
                row[i] = static_cast<unsigned>(value < 0 ? -2 * value - 1 : 2 * value);
            }
        }
        if (upper)
            for (unsigned i = 0; i < dest.history.size(); ++i)
                dest.history[i] += fold(gain, static_cast<int>(src.history[i]), shift);
    };
    if (physical) {
        mix(channels[2], channels[6], 23170, 7);
        mix(channels[3], channels[6], -32768, 7);
    }
    for (unsigned side = 0; side < 2; ++side) {
        if (mode == Fold::version_rows)
            mix(channels[side], channels[version ? 3 : 2], side ? gains.centre_right : gains.centre_left, 15);
        const int gain = mode == Fold::version_rows ? gains.surround : 46341;
        mix(channels[side], channels[(rear_first ? 2 : 4) + side], side ? -gain : gain, 7);
    }
    if (mode == Fold::detached_primary) {
        // Move the two independent versions in front of the L/R pair.
        // Both bands and the seven history values still fold into L/R.
        std::rotate(sets.begin(), sets.begin() + 1, sets.begin() + 3);
        std::rotate(channels.begin(), channels.begin() + 2, channels.begin() + 4);
    }
    return band_frame(rate, sets, channels, upper);
}

inline std::vector<Bytes> dual_stream() {
    const auto first = dual(14, 1, false, Fold::both);
    const pbr::View data(first);
    const auto cut = first.size() * 3 / 4 & ~std::size_t{3}; // Inside the upper band.
    return {
        pbr::packet({}, data.first(cut), {.channels = 6, .delay = 1, .rate_code = 14}),
        pbr::packet({}, data.subspan(cut), {.static_fields = false, .sync = false}),
        pbr::packet({}, dual(14, 2, true, Fold::low), {.static_fields = false}),
        pbr::packet({}, dual(14, 3, true, Fold::hierarchical), {.static_fields = false}),
        pbr::packet({}, dual(14, 4, false, Fold::hierarchical), {.static_fields = false})
    };
}
} // namespace alternate

// Assign a different signed ramp to each channel and presentation time.
// Index each waveform by the AU where it is due, even if sent earlier.
inline Bytes waveform(unsigned channels, unsigned au, bool residual = false, bool high = false) {
    Bytes body;
    append_sets(body, {{channels, 0, bed_masks(channels).speakers, residual}}, 24, false, {},
        [au](unsigned channel, unsigned i) {
            const auto value = static_cast<int>((channel + 1) * 1301 + au * 10000 + i);
            return i % 2 ? -value : value;
        }, high ? 13 : 12, high ? 512 : 256);
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, 1, false, high ? 9 : 8);
}

inline std::vector<Bytes> delayed() {
    const auto first = waveform(6, 1);
    const pbr::View data(first);
    return {
        pbr::packet({}, data.first(8), {.channels=6, .delay=1}),
        pbr::packet({}, data.subspan(8), {.static_fields=false, .sync=false}),
        pbr::packet({}, waveform(6, 2), {.static_fields=false})
    };
}

inline std::vector<Bytes> switched() {
    // The first switch has a complete XLL frame. The second splits a
    // common header and takes two more AUs before XLL can resume.
    const auto first = waveform(8, 6);
    const pbr::View data(first);
    return {
        pbr::packet({}, waveform(8, 0)),
        pbr::packet({}, waveform(8, 1), {.id=1}),
        pbr::packet({}, waveform(8, 2), {.static_fields=false, .id=1}),
        pbr::packet({}, waveform(8, 3), {.static_fields=false, .id=1}),
        pbr::packet({}, data.first(4), {.delay=2, .id=2}),
        pbr::packet({}, data.subspan(4, 8), {.static_fields=false, .sync=false, .id=2}),
        pbr::packet({}, data.subspan(12), {.static_fields=false, .sync=false, .id=2}),
        pbr::packet({}, waveform(8, 7), {.static_fields=false, .id=2})
    };
}

} // namespace dts_fixture::standalone
