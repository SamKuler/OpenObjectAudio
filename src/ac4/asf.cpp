// SPDX-License-Identifier: Apache-2.0
#include "asf.hpp"
#include "asf_bits.hpp"
#include "frame_clock.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <utility>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

constexpr unsigned max_bands = 63;
constexpr unsigned max_windows = 16;
using BandBooks = std::array<std::array<std::uint8_t, max_bands>, max_windows>;

// TS 103 190-1 tables 99, 100, 103 and B.1. The transform precedes resampling.
struct Block {
    unsigned length, bands, transf_length;
    unsigned offset(unsigned band) const;
};

Block block_for_length(unsigned length) {
    switch (length) {
    case 2048: return {length, max_bands, 4};
    case 1920: return {length, 61, 4};
    case 1536: return {length, 55, 4};
    case 1024: case 960: return {length, 49, 3};
    case 768: return {length, 43, 3};
    case 512: case 480: return {length, 36, 2};
    case 384: return {length, 33, 2};
    case 256: case 240: return {length, 20, 1};
    case 192: return {length, 18, 1};
    case 128: case 120: return {length, 14, 0};
    case 96: return {length, 12, 0};
    default: throw "unsupported AC-4 ASF frame length"sv;
    }
}

// Tables B.4–B.7. Within each family the interior boundaries coincide.
// The final band reaches Nyquist and can have a different width.
unsigned Block::offset(unsigned band) const {
    if (band == bands) return length;
    if (transf_length == 0) {
        if (band <= 5) return 4 * band;
        if (band <= 8) return 20 + 8 * (band - 5);
        if (band <= 11) return 44 + 12 * (band - 8);
        return 80 + 16 * (band - 11);
    }
    if (transf_length == 1) {
        if (band <= 7) return 4 * band;
        if (band <= 10) return 28 + 8 * (band - 7);
        constexpr unsigned upper[]{64, 76, 92, 108, 128, 148, 172, 196, 224};
        return upper[band - 11];
    }
    if (transf_length == 2) {
        if (band <= 15) return 4 * band;
        if (band <= 20) return 60 + 8 * (band - 15);
        if (band <= 24) return 100 + 12 * (band - 20);
        if (band >= 28) return 236 + 32 * (band - 28);
        constexpr unsigned middle[]{164, 184, 208};
        return middle[band - 25];
    }
    if (transf_length == 3) {
        if (band <= 10) return 4 * band;
        if (band <= 17) return 40 + 8 * (band - 10);
        if (band <= 21) return 96 + 12 * (band - 17);
        if (band >= 29) return 320 + 32 * (band - 29);
        constexpr unsigned middle[]{160, 176, 196, 216, 240, 264, 292};
        return middle[band - 22];
    }
    if (band <= 11) return 4 * band;
    if (band <= 21) return 44 + 8 * (band - 11);
    if (band >= 42) return 704 + 64 * (band - 42);
    constexpr unsigned middle[]{136, 148, 160, 172, 188, 204, 220, 240, 260, 284,
                                308, 336, 364, 396, 432, 468, 508, 552, 600, 652};
    return middle[band - 22];
}

struct StereoBand {
    bool enabled{};
    int alpha{}; // Mid-to-side prediction in tenths, zero for ordinary M/S.
};

struct WindowGroup {
    Block block;
    unsigned start, windows, bands;
    // Up to five chparam_info elements share the transform and grouping.
    std::array<std::vector<StereoBand>, 5> stereo{};

    std::span<double> lines(std::span<double> track, unsigned band, unsigned window) const {
        const auto first = block.offset(band);
        return track.subspan(start + window * block.length + first, block.offset(band + 1) - first);
    }

    // §5.1.4.2. Measure a nonzero band's mean square over all windows
    // in its group, including windows where that band is silent.
    double log_power(std::span<double> track, unsigned band) const {
        double energy = 0;
        unsigned count = 0;
        for (unsigned w = 0; w < windows; ++w) {
            const auto bins = lines(track, band, w);
            for (const auto x : bins) energy += x * x;
            count += static_cast<unsigned>(bins.size());
        }
        return 1.44269504 * std::log(energy / count);
    }
};

// Tables 178 and 179 factor into ordered two-track operations (§5.3.3.2).
// Each selector gives the two pairs acting on the first three tracks.
// The first output of a pair replaces its first input, likewise the second.
struct Pair { unsigned first, second; };
constexpr Pair front_pairs[][2]{
    {{0, 1}, {0, 2}}, {{1, 0}, {1, 2}}, {{0, 2}, {0, 1}},
    {{1, 2}, {0, 2}}, {{0, 2}, {1, 2}}, {{2, 1}, {0, 1}},
    {{1, 0}, {2, 0}}, {{0, 1}, {2, 1}}, {{2, 0}, {1, 0}},
    {{2, 1}, {2, 0}}, {{2, 0}, {2, 1}}, {{1, 2}, {1, 0}},
};

// Pseudocodes 24 and 57. A track starts at draw 255 * (sequence % 256),
// always at step zero. The two index increments in 57 give the same
// state after 255 draws as the next reset within the 256-frame cycle.
struct SnfNoise {
    std::uint8_t step{}, offset, state, current;

    explicit SnfNoise(unsigned sequence)
        : offset(static_cast<std::uint8_t>(sequence)),
          state(static_cast<std::uint8_t>(1 + offset + 255 * offset * (255 + offset) / 2)),
          current(static_cast<std::uint8_t>(32386 * offset)) {}

    float next() {
        const float value = asf::random_noise[current] + asf::random_noise[state];
        if (++step == 255) {
            ++current;
            ++offset;
            step = 0;
        }
        current += step;
        state += 1 + offset + step;
        return value;
    }
};

class Payload : AsfBits {
    const Block frame;
    const unsigned sequence;
    AsfSpectrum result;

    // §5.1.2.2. A 12-bit suffix gives the largest permitted magnitude, 8191.
    int extension() {
        unsigned width = 4;
        while (read(1))
            if (++width > 12) throw "invalid AC-4 ASF spectral magnitude"sv;
        return static_cast<int>((1U << width) + read(width));
    }

    // Tables A.2–A.12, A.14 and A.15. The symbol is a base-radix
    // integer. Unsigned tuples carry all sign bits before any escapes.
    void spectrum(unsigned book, std::span<double> lines) {
        constexpr int radix[]{0, 3, 3, 3, 3, 9, 9, 8, 8, 13, 13, 17};
        constexpr int bias[]{0, 1, 1, 0, 0, 4, 4, 0, 0, 0, 0, 0};
        const unsigned dim = book <= 4 ? 4 : 2;
        for (; !lines.empty(); lines = lines.subspan(dim)) {
            auto index = symbol(book);
            auto tuple = lines.first(dim);
            for (unsigned i = dim; i > 0; --i) {
                tuple[i - 1] = index % radix[book] - bias[book];
                index /= radix[book];
            }
            if (!bias[book]) {
                for (auto& q : tuple)
                    if (q != 0 && read(1)) q = -q;
            }
            if (book == 11) {
                for (auto& q : tuple)
                    if (std::abs(q) == 16) q = std::copysign(extension(), q);
            }
        }
    }

    // Tables 37, 38, 100, 103 and 106. A long frame has a single block.
    // Otherwise each half can signal its own transform for lengths >= 1536.
    std::vector<WindowGroup> sf_info(bool frontend_flag) {
        if (frontend_flag && read(1)) throw "unsupported AC-4 speech frontend"sv;
        auto first = frame, second = frame;
        if (frame.length >= 1536) {
            if (!read(1)) {
                first = block_for_length(frame.length >> (4 - read(2)));
                second = block_for_length(frame.length >> (4 - read(2)));
            }
        } else {
            const auto transform = read(2);
            if (transform > frame.transf_length) throw "reserved AC-4 ASF transform length"sv;
            first = second = block_for_length(frame.length >> (frame.transf_length - transform));
        }
        const auto max_sfb = [&](Block block) {
            const auto count = read(std::min(6u, 4u + block.transf_length));
            if (count > block.bands) throw "invalid AC-4 ASF band count"sv;
            return count;
        };
        const bool different = first.length != second.length;
        const auto bands0 = max_sfb(first);
        const auto bands1 = different ? max_sfb(second) : bands0;

        // §4.3.6.2.6. A set bit joins adjacent windows. An unequal-length
        // boundary starts a new group without consuming a grouping bit.
        std::vector<WindowGroup> groups;
        for (unsigned start = 0; start < frame.length;) {
            const bool latter = start >= frame.length / 2;
            const auto block = latter ? second : first;
            if (!start || (different && start == frame.length / 2) || !read(1))
                groups.push_back({block, start, 1, latter ? bands1 : bands0});
            else
                ++groups.back().windows;
            start += block.length;
        }
        return groups;
    }

    // Tables 47, 48 and 114. Read masks for all groups before SAP deltas.
    void chparam_info(std::span<WindowGroup> groups, unsigned stage) {
        const auto mode = read(2);
        if (mode == 0) return;
        const bool all = mode == 3 && read(1);
        for (auto& group : groups) {
            auto& bands = group.stereo[stage];
            bands.resize(group.bands);
            if (mode == 3) {
                for (unsigned b = 0; b < group.bands; b += 2)
                    bands[b].enabled = all || read(1);
            } else {
                for (auto& band : bands) band.enabled = mode == 2 || read(1);
            }
        }
        if (mode != 3) return;

        // §5.3.2. Time prediction references the preceding group only
        // when its band count matches. V1.2.1 p.167 explicitly sets alpha
        // to zero for an unused pair, omitted in V1.4.1.
        const bool time = groups.size() > 1 && read(1);
        for (std::size_t g = 0; g < groups.size(); ++g) {
            auto& bands = groups[g].stereo[stage];
            const bool across = time && g && groups[g - 1].bands == bands.size();
            for (std::size_t b = 0; b < bands.size(); b += 2) {
                if (!bands[b].enabled) continue;
                const int base = across ? groups[g - 1].stereo[stage][b].alpha : (b ? bands[b - 2].alpha : 0);
                bands[b].alpha = base + symbol(0) - 60;
                if (b + 1 < bands.size()) bands[b + 1] = bands[b];
            }
        }
    }

    // Table 39. Each section covers at least one band in one group.
    void sections(Block block, std::span<std::uint8_t> books) {
        const unsigned section_bits = block.transf_length <= 2 ? 3 : 5;
        const unsigned escape = (1u << section_bits) - 1;
        while (!books.empty()) {
            const auto book = read(4);
            if (book > 11) throw "reserved AC-4 ASF codebook"sv;
            unsigned count = 1, increment;
            do {
                increment = read(section_bits);
                count += increment;
                if (count > books.size()) throw "invalid AC-4 ASF section length"sv;
            } while (increment == escape);
            std::fill_n(books.begin(), count, static_cast<std::uint8_t>(book));
            books = books.subspan(count);
        }
    }

    // Table 42 and §5.1.4.2. The first nonzero band also anchors any
    // preceding gaps. Later nonzero bands replace the running reference.
    void noise_fill(std::span<const WindowGroup> groups, std::span<double> coefficients,
                    const BandBooks& books) {
        const auto initial_level = [&] {
            for (std::size_t g = 0; g < groups.size(); ++g)
                for (unsigned b = 0; b < groups[g].bands; ++b)
                    if (books[g][b]) return groups[g].log_power(coefficients, b);
            return -1000.; // Pseudocode 22, no nonzero band in the track.
        };
        double level = initial_level();
        SnfNoise noise(sequence);
        for (std::size_t g = 0; g < groups.size(); ++g) {
            const auto& group = groups[g];
            for (unsigned b = 0; b < group.bands; ++b) {
                if (books[g][b]) {
                    level = group.log_power(coefficients, b);
                    continue;
                }
                const int delta = symbol(17) - 17; // Table A.13
                if (delta == -17) continue; // Escape consumes neither level nor noise.
                level += delta;
                // At most 224 bands, delta <= 4 and coded log power < 114.
                // Keep the predictor in log space even when the gain underflows.
                const auto gain = std::exp2(0.5 * level);
                for (unsigned w = 0; w < group.windows; ++w)
                    for (auto& x : group.lines(coefficients, b, w))
                        x = noise.next() * gain;
            }
        }
    }

    void sf_data(std::span<const WindowGroup> groups, std::span<double> coefficients) {
        // Tables 36, 39–41. Sections for the whole track precede its spectra.
        BandBooks books{};
        for (std::size_t g = 0; g < groups.size(); ++g)
            sections(groups[g].block, std::span(books[g]).first(groups[g].bands));

        // §5.1.5.2. A band holds whole quads in each window, so tuples can
        // be decoded directly into window order. A silent band needs no scale.
        for (std::size_t g = 0; g < groups.size(); ++g) {
            const auto& group = groups[g];
            for (unsigned b = 0; b < group.bands; ++b) {
                if (!books[g][b]) continue;
                bool active = false;
                for (unsigned w = 0; w < group.windows; ++w) {
                    auto lines = group.lines(coefficients, b, w);
                    spectrum(books[g][b], lines);
                    active = active || std::any_of(lines.begin(), lines.end(), [](double q) { return q != 0; });
                }
                if (!active) books[g][b] = 0;
            }
        }

        // §5.1.3. All windows of a group share a scale per active band.
        // The differential predictor continues across group boundaries.
        int scale = static_cast<int>(read(8));
        bool first = true;
        for (std::size_t g = 0; g < groups.size(); ++g) {
            const auto& group = groups[g];
            for (unsigned b = 0; b < group.bands; ++b) {
                if (!books[g][b]) continue;
                if (!first) {
                    scale += symbol(0) - 60;
                    if (scale < 0 || scale > 255) throw "invalid AC-4 ASF scale factor"sv;
                }
                first = false;
                const auto gain = std::exp2(0.25 * (scale - 100));
                for (unsigned w = 0; w < group.windows; ++w)
                    for (auto& q : group.lines(coefficients, b, w))
                        q *= std::cbrt(std::abs(q)) * gain;
            }
        }
        if (read(1)) noise_fill(groups, coefficients, books);
    }

    // §5.3.3.2. Apply each matrix to all windows in the group.
    static void stereo_matrix(const WindowGroup& group, unsigned stage,
                              std::span<double> left, std::span<double> right) {
        const auto& bands = group.stereo[stage];
        for (unsigned b = 0; b < bands.size(); ++b) {
            if (!bands[b].enabled) continue;
            const auto gain = bands[b].alpha * 0.1;
            for (unsigned w = 0; w < group.windows; ++w) {
                auto l = group.lines(left, b, w);
                auto r = group.lines(right, b, w);
                for (std::size_t i = 0; i < l.size(); ++i) {
                    const auto mid = l[i], residual = r[i];
                    l[i] = (1 + gain) * mid + residual;
                    r[i] = (1 - gain) * mid - residual;
                }
            }
        }
    }

    enum Plane : unsigned { L, R, C, Ls, Rs, F, G };

    // Table 33 puts the extra SAP parameters before F/G's sf_info.
    // Keep the two source layouts (not their earlier matrix stages).
    struct AdditionalSap {
        Plane base;
        std::array<std::vector<WindowGroup>, 2> sides{};
    };
    std::optional<AdditionalSap> extra;

    void track(unsigned ch, std::span<const WindowGroup> groups) {
        if (extra && (ch == extra->base || ch == extra->base + 1)) {
            auto& side = extra->sides[ch - extra->base];
            for (const auto& g : groups) side.push_back({g.block, g.start, g.windows, g.bands});
        } else if (extra && (ch == F || ch == G)) {
            // §5.3.1 requires matching time/frequency layouts per tuple.
            const auto& side = extra->sides[ch - F];
            if (!std::ranges::equal(side, groups, [](const WindowGroup& a, const WindowGroup& b) {
                    return a.block.length == b.block.length && a.windows == b.windows && a.bands == b.bands;
                }))
                throw "unsupported AC-4 additional SAP layout mismatch"sv;
        }
        result.max_sfb[ch] = groups.front().bands;
        auto& lengths = result.block_lengths[ch];
        for (const auto& group : groups)
            lengths.insert(lengths.end(), group.windows, group.block.length);
        result.lines[ch].resize(frame.length);
        sf_data(groups, result.lines[ch]);
    }

    // Tables 23 and 26–32. The tracks of a joint element share sf_info.
    // Decode all parameters first, then apply them in transmission order.
    template<std::size_t N>
    void joint_data(std::array<unsigned, N> channels) {
        auto groups = sf_info(false);
        constexpr auto stages = N == 2 ? 1 : N == 3 ? 2 : N;
        std::array<Pair, stages> pairs;
        if constexpr (N == 2) {
            pairs = {{{0, 1}}};
        } else if constexpr (N == 4) {
            // §5.3.3.4. Couple front and rear pairs, then left and right.
            pairs = {{{0, 1}, {2, 3}, {0, 2}, {1, 3}}};
        } else {
            const auto selector = read(4);
            if (selector >= std::size(front_pairs)) throw "invalid AC-4 ASF channel matrix"sv;
            const auto& [first, second] = front_pairs[selector];
            if constexpr (N == 3) pairs = {{first, second}};
            else pairs = {{first, second, {3, 4}, {0, 3}, {1, 4}}};
        }
        for (unsigned i = 0; i < stages; ++i) chparam_info(groups, i);
        for (auto ch : channels) track(ch, groups);
        for (unsigned i = 0; i < stages; ++i) {
            auto [a, b] = pairs[i];
            for (const auto& group : groups)
                stereo_matrix(group, i, result.lines[channels[a]], result.lines[channels[b]]);
        }
    }

    // Independent stereo_data signals a frontend for each track. In
    // two_channel_data both are implicitly ASF, even with separate headers.
    void pair_data(unsigned first, unsigned second, bool frontend_flags) {
        if (read(1)) return joint_data(std::array{first, second});
        const auto a = sf_info(frontend_flags);
        const auto b = sf_info(frontend_flags);
        track(first, a);
        track(second, b);
    }

    // Tables 182–183. Two_channel_data first reconstructs F/G internally,
    // then each side couples to D/E for backs or to A/B for wides/heights.
    void additional_pair() {
        if (!read()) {
            extra.reset();
            return pair_data(F, G, false);
        }
        for (auto& side : extra->sides) chparam_info(side, 0);
        pair_data(F, G, false);
        for (unsigned i = 0; i < 2; ++i)
            for (const auto& group : extra->sides[i])
                stereo_matrix(group, 0, result.lines[extra->base + i], result.lines[F + i]);
    }

    // Tables 35 and 106. The LFE has one full transform and bypasses
    // every joint coding stage, including those of a variable element.
    void lfe_track(unsigned ch) {
        const WindowGroup low{frame, 0, 1, read(frame.length >= 1536 ? 3 : 2)};
        track(ch, std::span{&low, 1});
    }

    // Tables 25, 33, 180 and 182. The output plane numbers follow speaker identity
    // even if a bitstream pairs tracks by side or sends the centre last.
    void surround_element(unsigned mode) {
        const bool seven = mode >= 5;
        const auto codec = read(seven ? 2 : 3);
        if (codec >= 5) throw "reserved AC-4 5.X codec mode"sv;
        if (codec) throw "unsupported AC-4 surround A-SPX"sv;
        if (mode % 2 == 0) lfe_track(seven ? 7 : 5);
        if (seven) extra.emplace(AdditionalSap{mode <= 6 ? Ls : L});
        const auto config = read(2);
        switch (config) {
        case 0: {
            const bool by_side = read(1);
            pair_data(L, by_side ? Ls : R, false);
            pair_data(by_side ? R : Ls, Rs, false);
            break;
        }
        case 1:
            joint_data(std::array<unsigned, 3>{L, R, C});
            pair_data(Ls, Rs, false);
            break;
        case 2:
            joint_data(std::array<unsigned, 4>{L, R, Ls, Rs});
            break;
        case 3:
            joint_data(std::array<unsigned, 5>{L, R, C, Ls, Rs});
            break;
        }
        if (seven) additional_pair();
        if (config == 0 || config == 2) track(C, sf_info(true));
    }

public:
    Payload(std::span<const std::uint8_t> bytes, Block block, unsigned counter)
        : AsfBits{BitReader(bytes)}, frame(block), sequence(counter) {}

    AsfSpectrum adaptive(unsigned inputs, bool lfe) {
        // Part 2 §§6.2.3.4, 6.2.4.4. Masked signals still carry coded silence.
        if (read()) (void)read(inputs);
        if (read()) throw "unsupported AC-4 adaptive A-SPX"sv;
        if (lfe) lfe_track(inputs);

        // Pseudocode 14a puts the final pair or triple first in QMF order.
        // Write directly to those slots so overlap and filter history follow
        // each input across changes of var_coding_config.
        const auto tail = std::min(inputs, 2 + inputs % 2);
        for (unsigned ch = tail; ch < inputs; ch += 2) pair_data(ch, ch + 1, false);
        if (tail == 3 && read()) {
            joint_data(std::array{0u, 1u, 2u});
        } else {
            if (tail >= 2) pair_data(0, 1, false);
            if (tail % 2) track(tail - 1, sf_info(true));
        }
        result.consumed_bits = bits.position();
        return std::move(result);
    }

    // Part 2 §6.2.3.2. A direct object substream codes its LFE with
    // mono_data(1) before the element. Store it after the element's
    // planes, as the 5.1 layouts do, so plane numbers keep their meaning.
    AsfSpectrum objects(std::optional<unsigned> mode, bool lfe, unsigned fullband) {
        if (lfe) lfe_track(fullband);
        if (!mode) {
            result.consumed_bits = bits.position();
            return std::move(result);
        }
        return decode(*mode);
    }

    AsfSpectrum decode(unsigned mode) {
        // Tables 20–25 and 33, §5.3.4.
        switch (mode) {
        case 0:
            if (read(1)) throw "unsupported AC-4 mono A-SPX"sv;
            track(0, sf_info(true));
            break;
        case 1:
            if (read(2)) throw "unsupported AC-4 stereo A-SPX"sv;
            pair_data(L, R, true);
            break;
        case 2:
            if (read(1)) throw "unsupported AC-4 3.0 A-SPX"sv;
            if (read(1)) joint_data(std::array<unsigned, 3>{L, R, C});
            else {
                pair_data(L, R, true);
                track(C, sf_info(true));
            }
            break;
        case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10:
            surround_element(mode);
            break;
        default:
            throw "unsupported AC-4 channel mode"sv;
        }
        result.consumed_bits = bits.position();
        return std::move(result);
    }
};
} // namespace

AsfSpectrum decode_asf(const Ac4Frame& frame, const Ac4Audio& audio,
                       std::span<const std::uint8_t> audio_data) try {
    if (audio.sample_rate != frame.sample_rate || audio.hsf_substream)
        return {.error = "unsupported AC-4 ASF sampling frequency extension"};
    const auto block = block_for_length(internal_samples(frame.frame_rate_index));
    Payload payload(audio_data, block, frame.sequence_counter);
    auto element = audio.channel_mode;
    if (audio.ajoc && !audio.ajoc_static_downmix)
        return payload.adaptive(audio.ajoc_downmix_count - audio.lfe, audio.lfe);
    if (audio.ajoc_static_downmix) {
        // Part 2 §6.2.3.4. The matrix follows the 5.X element directly,
        // without a byte alignment boundary.
        element = audio.lfe ? 4 : 3;
    } else if (audio.dynamic_objects || audio.direct_assignment.is_bed() || audio.direct_assignment.is_isf()) {
        // Direct beds and ISF use the same element after the group has
        // resolved its assignment across substreams.
        // Part 2 §§6.2.3.2–3 and table 60. n_objects_code selects the
        // element's object count; an explicit LFE is coded in front of
        // it and counted on top. The mode selects a coding element only.
        std::optional<unsigned> mode;
        switch (audio.object_count - audio.lfe) {
        case 0: break;
        case 1: mode = 0; break;
        case 2: mode = 1; break;
        case 3: mode = 2; break;
        case 5: mode = 3; break;
        default: return {.error = "unsupported AC-4 direct object count"};
        }
        if (!mode && !audio.lfe) return {.error = "unsupported AC-4 direct object count"};
        return payload.objects(mode, audio.lfe, audio.object_count - audio.lfe);
    } else if (!element || (frame.bitstream_version != 1 &&
                            audio.substream_version != unsigned(frame.bitstream_version == 2))) {
        return {.error = "unsupported AC-4 ASF coding configuration"};
    }
    return payload.decode(*element);
} catch (std::string_view error) {
    return {.error = error};
}

} // namespace ooa::ac4
