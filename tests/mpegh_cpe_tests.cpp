// SPDX-License-Identifier: Apache-2.0
#include "../src/mpegh/cpe.hpp"
#include "../src/mpegh/hoa.hpp"
#include "../src/mpegh/oam.hpp"
#include "../src/mpegh/prefix.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <numbers>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using ooa::BitReader;
using ooa::mpegh::FdChannels;
using Extension = ooa::mpegh::FdExtension::Type;
using Kind = ooa::MpeghChannelElement::Type;

FdChannels stereo() { return FdChannels({{Kind::pair, 0, 1}}); }

using Pcm = std::array<float, 2048>;
using Wave = std::array<double, 2048>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

BitReader payload(std::span<const std::uint8_t> au) {
    BitReader bits(au);
    CHECK(bits.skip(1)); // independency flag
    return bits;
}

struct Bin {
    unsigned k;
    int value;
    int scale;
};

enum class Shape { full, start, shorts, stop };

// Direct cosine sum over L/R spectra. A short bin index includes the
// transform's position within the frame: index = 128 * window + k.
Wave wave(std::initializer_list<Bin> bins, Shape shape = Shape::full) {
    Wave result{};
    const unsigned length = shape == Shape::shorts ? 128 : 1024;
    for (const auto& [index, value, scale] : bins) {
        const auto k = index % length;
        const auto start = shape == Shape::shorts ? 448 + index - k : 0;
        const auto amplitude = std::copysign(std::pow(std::abs(value), 4. / 3), value)
                             * std::exp2((scale - 100) / 4.) / (32768 * length);
        for (unsigned t = 0; t < 2 * length; ++t) {
            const double basis = std::cos(std::numbers::pi / length * (t + .5 + length / 2) * (k + .5));
            double window = std::sin(std::numbers::pi / (2 * length) * (t + .5));
            if (shape == Shape::start && t >= 1024)
                window = std::cos(std::numbers::pi / 256 * std::clamp(t + .5 - 1472, 0., 128.));
            if (shape == Shape::stop && t < 1024)
                window = std::sin(std::numbers::pi / 256 * std::clamp(t + .5 - 448, 0., 128.));
            result[start + t] += amplitude * basis * window;
        }
    }
    return result;
}

void compare(const Pcm& pcm, unsigned ch, const Wave& block, const Wave& previous = {}) {
    for (unsigned t = 0; t < 1024; ++t)
        CHECK(std::abs(pcm[2 * t + ch] - (block[t] + previous[1024 + t])) <= 1e-7);
}

void stereo_and_overlap() {
    // Synthetic VARIABLE spectra from verify_mpegh_main.py. The 3/18-band
    // pair has ms_used = 101100101000001011. The 49/2 pair uses all M/S.
    constexpr std::uint8_t mixed[]{
        0x88, 0x0c, 0x93, 0x65, 0x05, 0xa7, 0x05, 0xf6, 0x17, 0xcb, 0x45, 0xa2,
        0x37, 0x24, 0x22, 0xca, 0x30, 0x00, 0x00, 0xfc, 0x69, 0x1e, 0x3d, 0x6f,
        0xcd, 0xcf, 0xb0,
    };
    constexpr std::uint8_t all[]{
        0x88, 0xc4, 0x14, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1b, 0x4e,
        0xb7, 0x00, 0x84, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x2f, 0xa2, 0x02, 0x9a,
        0x55, 0x8b, 0xb8, 0xfd, 0x80,
    };
    const auto left = wave({{0, 4, 156}, {1, -3, 156}, {6, 2, 154}, {7, 5, 154}, {11, -10, 159}, {26, 4, 163}});
    const auto right = wave({{0, 4, 156}, {1, -3, 156}, {11, -10, 159}, {22, -7, 163}, {23, 1, 163}, {26, -4, 163}});
    auto initial = stereo();
    Pcm pcm;
    CHECK(initial.decode(payload(mixed), pcm).empty());
    compare(pcm, 0, left);
    compare(pcm, 1, right);
    FdChannels decoder(std::move(initial));
    const auto saved = pcm;
    auto damaged = std::to_array(all);
    damaged.back() |= 1; // Nonzero alignment after the final FAC flag.
    CHECK(!decoder.decode(payload(damaged), pcm).empty());
    CHECK(pcm == saved);
    CHECK(decoder.decode(payload(all), pcm).empty());
    // Both spectra contribute to bin 7 at different scales.
    compare(pcm, 0, wave({{6, -9, 144}, {7, 24, 144}, {801, -5, 144}, {5, 3, 169}, {7, -1, 169}}), left);
    compare(pcm, 1, wave({{6, -9, 144}, {7, 24, 144}, {801, -5, 144}, {5, -3, 169}, {7, 1, 169}}), right);

    // Global gain starts at bit 42. Its next two deltas are -2 and +5.
    for (unsigned gain : {0u, 255u}) {
        auto overflow = std::to_array(mixed);
        overflow[5] = static_cast<std::uint8_t>((mixed[5] & 0xc0) | (gain >> 2));
        overflow[6] = static_cast<std::uint8_t>((mixed[6] & 0x3f) | (gain << 6));
        CHECK(!decoder.decode(payload(overflow), pcm).empty());
    }
    decoder.reset();
    constexpr std::uint8_t no_bands[]{0x88, 0x02, 0, 0, 0, 0};
    CHECK(decoder.decode(payload(no_bands), pcm).empty());
    CHECK(pcm == Pcm{});
}

void dependent_history() {
    // Three bands per channel. The two dependent encodings carry the
    // same spectra, with arith_reset_flag = 0/0 and 1/1 respectively.
    constexpr std::uint8_t first[]{
        0x88, 0x0e, 0x28, 0x00, 0x18, 0x2d, 0x19, 0x51, 0x2d, 0x29, 0x00, 0xb9, 0x35, 0x19, 0x50,
    };
    constexpr std::uint8_t dependent[]{
        0x08, 0x0e, 0x29, 0x00, 0xe7, 0x90, 0x71, 0x6e, 0x9e, 0x02, 0x0a, 0xbb, 0x3f, 0xf6, 0x24, 0x9a,
    };
    constexpr std::uint8_t restart[]{
        0x08, 0x0e, 0x29, 0x01, 0x6a, 0x8c, 0x69, 0x4f, 0x74, 0xf0, 0x2c, 0xb7, 0x39, 0xa7, 0x29, 0xb3, 0xa0,
    };
    const auto left = wave({{0, 5, 160}, {1, -2, 160}, {6, 1, 160}, {10, -4, 160}});
    const auto right = wave({{1, -1, 164}, {2, 3, 164}, {5, -2, 164}, {11, 1, 164}});
    const auto next_left = wave({{0, -2, 164}, {2, 1, 164}, {8, 4, 164}, {11, 2, 164}});
    const auto next_right = wave({{0, 3, 158}, {4, 6, 158}, {7, -2, 158}, {9, 1, 158}});
    auto decoder = stereo();
    Pcm pcm;
    CHECK(decoder.decode(payload(first), pcm).empty());
    const auto initial = pcm;

    auto prediction = std::to_array(dependent);
    // fdp_data_present on the left channel adds an 8-bit spacing index
    // before the alias flag, which leaves the remaining fields misaligned.
    prediction[3] |= 0x10;
    CHECK(!decoder.decode(payload(prediction), pcm, false).empty());
    auto truncated = payload(dependent);
    CHECK(truncated.limit(76)); // Ends before the right channel's arith_reset_flag.
    CHECK(!decoder.decode(truncated, pcm, false).empty());
    auto damaged = std::to_array(dependent);
    damaged.back() |= 1; // FAC after both arithmetic payloads.
    CHECK(!decoder.decode(payload(damaged), pcm, false).empty());
    CHECK(pcm == initial);

    CHECK(decoder.decode(payload(dependent), pcm, false).empty());
    compare(pcm, 0, next_left, left);
    compare(pcm, 1, next_right, right);
    const auto continued = pcm;

    // Arithmetic independence preserves the synthesis overlap. A seek
    // clears both histories before replaying the same pair of AUs.
    CHECK(decoder.decode(payload(first), pcm).empty());
    compare(pcm, 0, left, next_left);
    compare(pcm, 1, right, next_right);
    CHECK(decoder.decode(payload(restart), pcm, false).empty());
    CHECK(pcm == continued);
    decoder.reset();
    CHECK(decoder.decode(payload(first), pcm).empty());
    CHECK(pcm == initial);
    CHECK(decoder.decode(payload(dependent), pcm, false).empty());
    CHECK(pcm == continued);
}

void window_switching() {
    // One band on each side, groups 2+6, neither channel resets between
    // frames. The last short transform contributes only to the next AU.
    constexpr std::uint8_t start[]{0x8a, 0x06, 0x2e, 0x03, 0xaa, 0xc0, 0x3d, 0xc0};
    constexpr std::uint8_t shorts[]{
        0x0c, 0x1b, 0xf1, 0x48, 0x70, 0x4f, 0x55, 0x45, 0xd6, 0x9c, 0x36, 0x93, 0x84, 0x3d, 0x54, 0xd8,
    };
    constexpr std::uint8_t stop[]{0x0e, 0x06, 0x2d, 0x01, 0x0d, 0x68, 0x08, 0x00};
    constexpr std::uint8_t full[]{0x88, 0x02, 0, 0, 0, 0};
    const auto start_l = wave({{0, 1, 184}}, Shape::start);
    const auto start_r = wave({{3, -2, 176}}, Shape::start);
    const auto short_l = wave({{1, 1, 164}, {896, 2, 160}}, Shape::shorts);
    const auto short_r = wave({{131, -3, 156}, {898, 1, 159}}, Shape::shorts);
    const auto stop_l = wave({{1, 2, 180}}, Shape::stop);
    const auto stop_r = wave({{0, -1, 180}}, Shape::stop);
    auto decoder = stereo();
    Pcm pcm;
    CHECK(decoder.decode(payload(start), pcm).empty());
    compare(pcm, 0, start_l);
    compare(pcm, 1, start_r);
    const auto initial = pcm;

    auto invalid = std::to_array(shorts);
    invalid[1] |= 0xf0; // 15 bands exceeds the 48 kHz short-window table.
    CHECK(!decoder.decode(payload(invalid), pcm, false).empty());
    CHECK(!decoder.decode(payload(full), pcm).empty()); // Incompatible left slope.
    auto truncated = payload(shorts);
    CHECK(truncated.limit(115)); // Within the second channel's short spectra.
    CHECK(!decoder.decode(truncated, pcm, false).empty());
    auto damaged = std::to_array(shorts);
    damaged.back() |= 1;
    CHECK(!decoder.decode(payload(damaged), pcm, false).empty());
    CHECK(pcm == initial);

    CHECK(decoder.decode(payload(shorts), pcm, false).empty());
    compare(pcm, 0, short_l, start_l);
    compare(pcm, 1, short_r, start_r);
    CHECK(decoder.decode(payload(stop), pcm, false).empty());
    compare(pcm, 0, stop_l, short_l);
    compare(pcm, 1, stop_r, short_r);
    CHECK(decoder.decode(payload(full), pcm).empty());
    compare(pcm, 0, {}, stop_l);
    compare(pcm, 1, {}, stop_r);

    CHECK(decoder.decode(payload(start), pcm).empty());
    CHECK(decoder.decode(payload(shorts), pcm, false).empty());
    // An independent frame signalled as 1 after eight short windows is
    // STOP_START. Its leading edge is short and its trailing edge matches
    // the original LONG_START, so the next dependent AU can be replayed.
    CHECK(decoder.decode(payload(start), pcm).empty());
    compare(pcm, 0, wave({{0, 1, 184}}, Shape::stop), short_l);
    compare(pcm, 1, wave({{3, -2, 176}}, Shape::stop), short_r);
    CHECK(decoder.decode(payload(shorts), pcm, false).empty());
    compare(pcm, 0, short_l, start_l);
    compare(pcm, 1, short_r, start_r);
    decoder.reset();
    CHECK(decoder.decode(payload(start), pcm).empty());
    CHECK(pcm == initial);
}

void kbd_and_tns_history() {
    // A single bin at index 0 with scale 188 has normalized amplitude 1/8.
    constexpr std::uint8_t kbd[]{0x89, 0x06, 0x2f, 0x03, 0xa9, 0xa0, 0x60};
    constexpr std::uint8_t empty_kbd[]{0x89, 0x02, 0, 0, 0, 0};
    constexpr std::uint8_t empty_sine[]{0x88, 0x02, 0, 0, 0, 0};
    // Same bin as mid, silent side, all M/S. Only the second channel
    // carries a filter, with compressed 3-bit coefficients (+1, -1).
    constexpr std::uint8_t before[]{0x98, 0x07, 0x06, 0xf0, 0x3a, 0x9a, 0x02, 0xc4, 0x97, 0xc0};
    constexpr std::uint8_t after[]{0x98, 0x07, 0x16, 0xf0, 0x3a, 0x9a, 0x02, 0xc4, 0x97, 0xc0};
    auto decoder = stereo();
    Pcm pcm;
    CHECK(decoder.decode(payload(kbd), pcm).empty());
    const auto cold = pcm;
    CHECK(decoder.decode(payload(empty_sine), pcm).empty());
    // Independent KBD samples from the I0 power series (50 terms).
    for (const auto& [t, rise] : {std::pair{0u, .0002925615348376497},
                                  std::pair{255u, .1772555941759858},
                                  std::pair{767u, .9838813723345111}}) {
        const auto basis = [](unsigned i) { return std::cos(std::numbers::pi / 2048 * (i + 512.5)) / 8; };
        CHECK(std::abs(cold[2 * t] - basis(t) * rise) < 1e-8);
        CHECK(std::abs(pcm[2 * (1023 - t)] - basis(2047 - t) * rise) < 1e-8);
    }

    // Preserve the KBD shape across a failed sine AU, even though its
    // preceding transform is silent and the following AU is independent.
    decoder.reset();
    CHECK(decoder.decode(payload(empty_kbd), pcm).empty());
    auto missing_coefficient = payload(after);
    CHECK(missing_coefficient.limit(70)); // Final signed coefficient lacks its low bit.
    CHECK(!decoder.decode(missing_coefficient, pcm).empty());
    CHECK(pcm == Pcm{});
    CHECK(decoder.decode(payload(before), pcm).empty());
    for (unsigned i = 0; i < 2048; i += 2) {
        CHECK(pcm[i] == cold[i]);
        CHECK(pcm[i + 1] == cold[i]);
    }

    // After M/S the right channel has an impulse. Expand the two
    // reflection coefficients to the denominator 1 + a*z^-1 + b*z^-2.
    const auto plain = wave({{0, 1, 188}});
    const double b = -std::sin(std::numbers::pi / 9);
    const double a = std::sin(std::numbers::pi / 7) * (1 + b);
    const double impulse[]{1, -a, a * a - b, 2 * a * b - a * a * a};
    Wave filtered{};
    for (unsigned k = 0; k < 4; ++k) {
        const auto basis = wave({{k, 1, 188}});
        for (unsigned t = 0; t < filtered.size(); ++t) filtered[t] += basis[t] * impulse[k];
    }
    CHECK(decoder.decode(payload(after), pcm).empty());
    compare(pcm, 0, plain, plain);
    compare(pcm, 1, filtered, plain);
    CHECK(decoder.decode(payload(empty_sine), pcm).empty());
    compare(pcm, 0, {}, plain);
    compare(pcm, 1, {}, filtered);
    decoder.reset();
    CHECK(decoder.decode(payload(kbd), pcm).empty());
    CHECK(pcm == cold);
}

// fixtures/mpegh_separate.py: one long and one short window in AU 8,
// then the opposite transforms in AU 9 before a common transition.
void separate_history() {
    constexpr std::uint8_t au8[]{
        0x92, 0xd2, 0x21, 0x40, 0x35, 0xf8, 0x53, 0x79, 0x9a, 0x3e, 0x8e, 0xf1, 0x57, 0x10, 0x80,
        0x10, 0x0a, 0x28, 0x26, 0xad, 0xcd, 0xfa, 0xe0, 0x14, 0xfa, 0x48, 0xc5, 0xa0, 0x3f, 0xcc
    };
    constexpr std::uint8_t au9[]{
        0x13, 0x94, 0xbd, 0xfc, 0x00, 0x05, 0xc6, 0x20, 0x1a, 0x8b, 0x7d, 0xe0, 0xe3, 0xdf, 0xff,
        0xcd, 0xa8, 0xbf, 0xf8, 0xc3, 0x09, 0x73, 0x41, 0x2f, 0x9b, 0x94, 0x1e, 0x08, 0xff, 0xf7,
        0x4b, 0x00, 0x29, 0xcb, 0xf6, 0xca, 0xa2, 0xc2, 0x80, 0x58, 0x89, 0xdf, 0x62, 0x69, 0xff,
        0xfb, 0xd6, 0xde, 0x00
    };
    constexpr std::uint8_t au10[]{
        0x0a, 0x14, 0x18, 0xa7, 0x00, 0xcb, 0xe3, 0xff, 0x29, 0x48, 0x00, 0x14, 0x5a, 0x2c, 0xb9,
        0xc0
    };
    auto baseline = stereo(), retry = stereo();
    Pcm expected, pcm;
    CHECK(baseline.decode(payload(au8), expected).empty());
    CHECK(retry.decode(payload(au8), pcm).empty());
    // Damage the second channel after consuming the entire first one.
    // Neither the destination nor either lane's history may advance.
    for (unsigned length : {298u, 320u, 383u}) {
        auto partial = payload(au9);
        CHECK(partial.limit(length));
        CHECK(!retry.decode(partial, pcm, false).empty());
        CHECK(pcm == expected);
    }
    for (auto au : {payload(au9), payload(au10)}) {
        CHECK(baseline.decode(au, expected, false).empty());
        CHECK(retry.decode(au, pcm, false).empty());
        CHECK(pcm == expected);
    }
}

void late_element_failure() {
    // fixtures/mpegh_bed.py frames(6), with nonzero centre and LFE.
    constexpr std::uint8_t first[]{
        0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x16, 0x80, 0x40, 0x3a, 0xeb,
        0x40, 0x08, 0x46, 0x04, 0x09, 0x16, 0x80, 0x78, 0x35, 0xa0, 0x1d, 0x8f, 0x60};
    constexpr std::uint8_t next[]{
        0x08, 0x12, 0x2e, 0x00, 0x56, 0x5c, 0x00, 0xd2, 0x2e, 0x00, 0x80, 0x2f,
        0x2e, 0x00, 0x21, 0xb0, 0x81, 0x22, 0xe0, 0x06, 0x22, 0xe0, 0x06, 0xe8};
    const std::vector<ooa::mpegh::FdElement> plan{
        {Kind::pair, 0, 1}, {Kind::single, 2}, {Kind::lfe, 3}, {Kind::pair, 4, 5}};
    FdChannels baseline(plan), retry(plan);
    std::array<float, 6 * 1024> expected, actual;
    CHECK(baseline.decode(payload(first), expected).empty());
    CHECK(retry.decode(payload(first), actual).empty());
    // Last pair missing part of its arithmetic word. Neither earlier
    // channels' tails nor the caller's PCM may advance before the retry.
    CHECK(!retry.decode(payload(std::span(next).first<23>()), actual, false).empty());
    CHECK(actual == expected);
    CHECK(baseline.decode(payload(next), expected, false).empty());
    CHECK(retry.decode(payload(next), actual, false).empty());
    CHECK(actual == expected);
}

void repeated_object_targets() {
    // fixtures/mpegh_spread.py FIRST, gap, SWAP, gap. Each present
    // slot carries two nonuniform spreads. The SCEs reset arithmetic
    // on the dependent AUs, repeating bins 6 and 7 at the same gains.
    constexpr std::uint8_t config[]{0x83, 0};
    constexpr std::uint8_t first[]{
        0xc2, 0x5e, 0x8a, 0x20, 0x2c, 0xa0, 0x00, 0x00, 0x3c, 0x7b, 0xda, 0x28, 0x80, 0xb2, 0x80,
        0xf1, 0xef, 0x00, 0x00, 0x01, 0x68, 0x04, 0x03, 0xae, 0x2d, 0x00, 0x80, 0x6d, 0xfe, 0x00};
    constexpr std::uint8_t bad[]{
        0x40, 0x5c, 0x00, 0x01, 0x68, 0x04, 0x03, 0xd7, 0x16, 0x80, 0x40, 0x3b, 0x7f, 0x80};
    constexpr std::uint8_t absent[]{0x0b, 0x40, 0x20, 0x1e, 0xb8, 0xb4, 0x02, 0x01, 0xdb, 0xfc};
    constexpr std::uint8_t empty[]{0x40, 0x05, 0xa0, 0x10, 0x0f, 0x5c, 0x5a, 0x01, 0x00, 0xed, 0xfe, 0x00};
    ooa::mpegh::ObjectMetadata objects(0, true);
    CHECK(objects.add_group(config, {0, 2}, 2).empty());
    FdChannels decoder({{Kind::single, 0}, {Kind::single, 1}}, false, {{0, 0, Extension::oam, true}});
    Pcm pcm;
    CHECK(decoder.decode(payload(first), pcm, true, &objects).empty());
    const auto initial = pcm;
    std::array<ooa::mpegh::PositionOffset, 2> offsets{{{5, 0, 2}, {}}};
    objects.position(offsets);
    // One valid delta slot but an extra byte of OAM padding. A retry
    // must retain both the full authored schedule and the synthesis tail.
    CHECK(!decoder.decode(payload(bad), pcm, false, &objects).empty());
    CHECK(pcm == initial);
    const auto left = wave({{6, 1, 180}}), right = wave({{7, -2, 180}});
    for (const auto frame : {payload(absent), payload(empty)}) {
        CHECK(decoder.decode(frame, pcm, false, &objects).empty());
        compare(pcm, 0, left, left);
        compare(pcm, 1, right, right);
        offsets[0].azimuth += 5;
        objects.position(offsets);
        const auto r = objects.ramps();
        CHECK(r.size() == 6 && r[0].begin == 0 && r[0].end == 256);
        CHECK(r[2].begin == 256 && r[2].end == 768 && r[4].begin == 768 && r[4].end == 1024);
        CHECK(r[0].first.azimuth == 25 + offsets[0].azimuth && r[0].last.azimuth == 30 + offsets[0].azimuth);
        CHECK(r[0].first.radius == 4 && r[0].last.radius == 4);
        CHECK(r[0].first.spread.width == 180 && r[0].last.spread.width == 0);
        CHECK(r[1].first.spread.height == 0 && r[1].last.spread.height == 90);
        CHECK(r[2].last.spread.depth == 15.5 && r[3].last.spread.depth == 0);
    }
    objects.reset();
    CHECK(!decoder.decode(payload(absent), pcm, false, &objects).empty());
}

void priority_spread_retry() {
    // fixtures/mpegh_spread.py priority_pair(). The damaged AU repeats
    // its first 93-bit slot twice but carries only 184 bits, cutting
    // through the last priority. Both audio elements are intact.
    constexpr std::uint8_t config[]{0x87, 0x40};
    constexpr std::uint8_t first[]{
        0xc2, 0x7a, 0x28, 0x80, 0xb2, 0x80, 0x00, 0x00, 0xf1, 0xef, 0x0e, 0xd1, 0x44, 0x05,
        0x94, 0x07, 0x8f, 0x78, 0x00, 0x03, 0x45, 0xa0, 0x10, 0x0e, 0xb8, 0xb4, 0x02, 0x01,
        0xb7, 0xf8};
    constexpr std::uint8_t short_oam[]{
        0x42, 0xf6, 0x28, 0x03, 0x20, 0x22, 0x31, 0x51, 0x40, 0x19, 0x02, 0x8a, 0x37, 0xb1,
        0x40, 0x19, 0x01, 0x11, 0x8a, 0x8a, 0x00, 0xc8, 0x14, 0x51, 0xa5, 0xc0, 0x10, 0x05,
        0xe1, 0x70, 0x04, 0x01, 0xb6};
    constexpr std::uint8_t second[]{
        0x42, 0x56, 0x28, 0x03, 0x20, 0x22, 0x31, 0x51, 0x40, 0x19, 0x02, 0x8a, 0x37, 0xb1,
        0x40, 0x19, 0x00, 0x00, 0x01, 0x05, 0xc0, 0x10, 0x05, 0xe1, 0x70, 0x04, 0x01, 0xb6};
    ooa::mpegh::ObjectMetadata objects(0, true);
    CHECK(objects.add_group(config, {0, 2}, 2).empty());
    FdChannels decoder({{Kind::single, 0}, {Kind::single, 1}}, false, {{0, 0, Extension::oam, false}});
    Pcm pcm;
    CHECK(decoder.decode(payload(first), pcm, true, &objects).empty());
    const auto saved = pcm;
    CHECK(decoder.decode(payload(short_oam), pcm, false, &objects) == "truncated MPEG-H object priority");
    CHECK(pcm == saved);
    CHECK(decoder.decode(payload(second), pcm, false, &objects).empty());
    const auto ramps = objects.ramps();
    CHECK(ramps.size() == 4 && ramps[0].end == 512 && ramps[2].begin == 512);
    CHECK(ramps[0].first.spread.depth == 15.5 && ramps[1].first.spread.depth == 0);
    CHECK(ramps[0].last.spread.width == 25.5 && ramps[1].last.spread.height == 60);
    CHECK(ramps[2].last.spread.width == 0 && ramps[3].last.spread.depth == 1.5);
    compare(pcm, 0, wave({{7, -1, 184}}), wave({{6, 1, 180}}));
    compare(pcm, 1, wave({{6, 1, 184}}), wave({{7, -2, 180}}));
}

void object_group_retry() {
    // Two one-signal groups with their own 1024-sample OAM. A +1
    // azimuth delta on signal 0 precedes a truncated signal-1 payload.
    constexpr std::uint8_t config[]{0xc8};
    constexpr std::uint8_t first[]{
        0xc0, 0xb1, 0x40, 0x0d, 0x00, 0x00, 0x05, 0xa0, 0x10, 0x0e, 0xba, 0x05,
        0xf6, 0x00, 0x68, 0x00, 0x00, 0x2d, 0x00, 0x80, 0x6d, 0xfe, 0x00};
    constexpr std::uint8_t bad[]{
        0x40, 0x44, 0x50, 0x05, 0xc0, 0x10, 0x05, 0xe4, 0x03, 0x00, 0x5c, 0x01, 0x00, 0x6d, 0x80};
    constexpr std::uint8_t good[]{
        0x40, 0x44, 0x50, 0x05, 0xc0, 0x10, 0x05, 0xe0, 0xb8, 0x02, 0x00, 0xdb, 0x00};
    ooa::mpegh::ObjectMetadata objects(0, false);
    CHECK(objects.add_group(config, {0, 1}, 1).empty());
    CHECK(objects.add_group(config, {0, 1}, 1).empty());
    FdChannels decoder({{Kind::single, 0}, {Kind::single, 1}}, false,
                       {{0, 0, Extension::oam, false}, {1, 0, Extension::oam, false}});
    Pcm pcm;
    CHECK(decoder.decode(payload(first), pcm, true, &objects).empty());
    const auto saved = pcm;
    CHECK(!decoder.decode(payload(bad), pcm, false, &objects).empty());
    CHECK(pcm == saved);
    CHECK(decoder.decode(payload(good), pcm, false, &objects).empty());
    const auto updates = objects.ramps();
    CHECK(updates.size() == 2);
    CHECK(updates[0].first.azimuth == 30 && updates[0].last.azimuth == 31.5);
    CHECK(updates[1].first.azimuth == -30 && updates[1].last.azimuth == -30);
    compare(pcm, 0, wave({{7, -1, 184}}), wave({{6, 1, 180}}));
    compare(pcm, 1, wave({{6, 1, 184}}), wave({{7, -2, 180}}));
}

void fragmented_group_retry() {
    // Two independent OAM groups begin +1 and -2 azimuth updates in
    // parallel. A bad stop for the second group adds a whole padding byte.
    // Each SCE resets arithmetic and sends the same spectrum in every AU.
    constexpr std::uint8_t config[]{0xc8};
    constexpr std::uint8_t seed[]{
        0xc0, 0xbc, 0x50, 0x03, 0x40, 0x00, 0x01, 0x68, 0x04, 0x03, 0xae, 0x81, 0x7f, 0x60,
        0x06, 0x80, 0x00, 0x02, 0xd0, 0x08, 0x06, 0xdf, 0xe0};
    constexpr std::uint8_t start[]{
        0x40, 0x31, 0x11, 0x68, 0x04, 0x03, 0xd7, 0x40, 0x31, 0x19, 0x68, 0x04, 0x03, 0xb7, 0xf8};
    constexpr std::uint8_t stop[]{
        0x40, 0x2c, 0x01, 0x68, 0x04, 0x03, 0xd7, 0x40, 0x28, 0x01, 0x68, 0x04, 0x03, 0xb7, 0xf8};
    constexpr std::uint8_t bad[]{
        0x40, 0x2c, 0x01, 0x68, 0x04, 0x03, 0xd7, 0x40, 0x48, 0x00, 0x01, 0x68, 0x04, 0x03, 0xb7, 0xf8};
    ooa::mpegh::ObjectMetadata objects(0, false);
    CHECK(objects.add_group(config, {0, 1}, 1).empty());
    CHECK(objects.add_group(config, {0, 1}, 1).empty());
    FdChannels decoder({{Kind::single, 0}, {Kind::single, 1}}, false,
                       {{0, 0, Extension::oam, true}, {1, 0, Extension::oam, true}}, true);
    Pcm pcm;
    CHECK(decoder.decode(payload(seed), pcm, true, &objects).empty());
    CHECK(!decoder.decode(payload(std::span(start).first<13>()), pcm, false, &objects).empty());
    CHECK(!decoder.assembling_metadata());
    CHECK(decoder.decode(payload(start), pcm, false, &objects).empty());
    CHECK(objects.ramps()[0].last.azimuth == 30 && objects.ramps()[1].last.azimuth == -30);
    const auto steady = pcm;
    CHECK(!decoder.decode(payload(bad), pcm, false, &objects).empty());
    CHECK(decoder.assembling_metadata());
    CHECK(decoder.decode(payload(stop), pcm, false, &objects).empty());
    CHECK(!decoder.assembling_metadata());
    CHECK(pcm == steady);
    const auto ramps = objects.ramps();
    CHECK(ramps.size() == 2);
    CHECK(ramps[0].first.azimuth == 30 && ramps[0].last.azimuth == 31.5);
    CHECK(ramps[1].first.azimuth == -30 && ramps[1].last.azimuth == -33);
}

void mixed_metadata_retry() {
    // tests/mpegh_host.c object_hoa(). The dependent AU shifts the
    // object's azimuth by +1 code and changes three transport gains.
    constexpr std::uint8_t object_config[]{0xc8}, field_config[]{0x22, 0xb3, 0x08, 0x98, 0x00};
    constexpr std::uint8_t first[]{
        0xc0, 0xb1, 0x40, 0x0d, 0x00, 0x00, 0x05, 0xa0, 0x10, 0x0f, 0x66, 0x81,
        0x2c, 0xa2, 0x56, 0x18, 0x04, 0x09, 0x16, 0x80, 0x6c, 0xeb, 0x40, 0x2e,
        0xce, 0x0b, 0x40, 0x20, 0x1d, 0x71, 0x68, 0x04, 0x03, 0x6f, 0xf0};
    constexpr std::uint8_t next[]{
        0x40, 0x44, 0x50, 0x05, 0xc0, 0x10, 0x06, 0x64, 0x04, 0x8d, 0x10, 0x20, 0x48, 0xb8,
        0x01, 0x59, 0x70, 0x03, 0x48, 0xb8, 0x02, 0x00, 0xbc, 0x2e, 0x00, 0x80, 0x36, 0xc0};
    ooa::mpegh::ObjectMetadata objects(0, false);
    CHECK(objects.add_group(object_config, {0, 1}, 1).empty());
    ooa::mpegh::HoaAmbience field;
    CHECK(field.configure(BitReader(field_config), 11, 4, {}).empty());
    FdChannels decoder({{Kind::single, 0}, {Kind::pair, 1, 2}, {Kind::single, 3}, {Kind::single, 4}}, false,
                       {{0, 0, Extension::oam, false}, {1, 0, Extension::hoa, false}});
    std::array<float, 5 * 1024> pcm;
    CHECK(decoder.decode(payload(first), pcm, true, &objects, &field).empty());
    const auto saved = pcm;
    // Set one padding bit at the end of each payload in turn. A retry
    // must use both predictors as of the last fully accepted AU.
    for (const auto bit : {26, 86}) {
        auto bad = std::to_array(next);
        bad[bit / 8] |= 0x80 >> (bit % 8);
        CHECK(!decoder.decode(payload(bad), pcm, false, &objects, &field).empty());
        CHECK(pcm == saved);
    }
    CHECK(decoder.decode(payload(next), pcm, false, &objects, &field).empty());
    CHECK(objects.ramps()[0].first.azimuth == 30 && objects.ramps()[0].last.azimuth == 31.5);
    CHECK(std::abs(pcm[5 * 321 + 1] + .017479522018) < 5e-8);
}

void hold_hoa_endpoints() {
    // First order, one foreground slot and a fixed W. Use two synthetic
    // grid nodes (front and left) to isolate the remapping and prediction.
    constexpr std::array<std::array<double, 3>, 2> grid{{{1., 0., 0.}, {0., 1., 0.}}};
    constexpr std::uint8_t cfg[]{0x21, 0xf9, 0x04, 0x00, 0x00};
    constexpr std::uint8_t front[]{0x80, 0x0a, 0x6d, 0xe4}; // +1/2 prediction at zenith.
    constexpr std::uint8_t left[]{0x00, 0x15, 0x66};        // -1/2 on the same node.
    constexpr std::uint8_t vector[]{0x2b, 0x50, 0x18, 0x10, 0x10, 0x00}; // Unit Y.
    constexpr std::uint8_t direct[]{0x00, 0x0d, 0x00};
    constexpr std::uint8_t inactive[]{0x00, 0x05, 0x00};
    ooa::mpegh::HoaAmbience field;
    CHECK(field.configure(BitReader(cfg), 13, 2, grid, true).empty());
    const auto check_hold = [&](std::array<double, 4> endpoint) {
        field.hold();
        std::array<float, 4 * 1024> pcm{};
        for (unsigned t = 0; t < 1024; ++t) pcm[4*t] = 1.f;
        field.synthesize(pcm);
        for (unsigned t = 0; t < 1024; ++t)
            for (unsigned k = 0; k < 4; ++k)
                CHECK(std::abs(pcm[4*t+k] - endpoint[k]) < 1e-6);
    };
    field.decode(BitReader(front), true);
    field.decode(BitReader(left), false);
    constexpr double a = std::numbers::sqrt3;
    check_hold({1. - .5, a, -.5 * a, 0.}); // Direct and predicted columns both feed W.
    field.decode(BitReader(vector), false);
    check_hold({0., 1., 0., 0.}); // Both the direction and its prediction have faded out.
    field.decode(BitReader(direct), false);
    check_hold({1., 0., 0., a});
    field.decode(BitReader(inactive), false);
    check_hold({}); // Direction zero extends the last column for just one AU.
}

void metadata_prefix_retry() {
    // A CPE, one fragmented OAM payload and an SCE. The CPEs use
    // fixtures/mpegh_windows.py UNITS[6,0,1] and mpegh_history.py HISTORY[1].
    static constexpr std::uint8_t cfg[]{
        0x0c, 0x19, 0x00, 0x82, 0x02, 0x20, 0x36, 0x60, 0x20, 0x1a, 0x8b, 0x90, 0x00};
    constexpr std::uint8_t cold[]{
        0xc3, 0xe0, 0x20, 0x03, 0x90, 0xa1, 0x62, 0x90, 0x03, 0x5f, 0x85, 0x37, 0x99, 0xa8, 0x80,
        0x17, 0xd7, 0x6e, 0xfc, 0x8f, 0x46, 0x40, 0xbc, 0x50, 0xa3, 0x40, 0x00, 0x01, 0x68, 0x04,
        0x03, 0xae, 0x02, 0x03, 0x8a, 0x00, 0x06, 0x0b, 0x46, 0x54, 0x4b, 0x4a, 0x40, 0x2e, 0x4d,
        0x46, 0x55, 0x01, 0x51, 0x42, 0x85, 0xa0, 0x10, 0x0e, 0xb8};
    constexpr std::uint8_t first[]{
        0x84, 0x07, 0x14, 0x00, 0x0c, 0x16, 0x8c, 0xa8, 0x96, 0x94, 0x80, 0x5c, 0x9a, 0x8c, 0xaa,
        0x02, 0xa2, 0x85, 0x0b, 0x40, 0x20, 0x1d, 0x70};
    constexpr std::uint8_t interrupted[]{
        0x05, 0x0b, 0x14, 0x80, 0x1d, 0x3c, 0xfd, 0x71, 0xfa, 0xc6, 0xa2, 0x00, 0x07, 0x68, 0x68,
        0x22, 0x5c, 0xc8, 0x17, 0x8a, 0x14, 0x68, 0x00, 0x00, 0x2e, 0x00, 0x80, 0x2f, 0x00};
    constexpr std::uint8_t tail[]{
        0x04, 0x07, 0x14, 0x80, 0x73, 0xc8, 0x38, 0xb7, 0x4f, 0x01, 0x05, 0x5d, 0x9f, 0xfb, 0x12,
        0x4d, 0x40, 0x6b, 0x40, 0x00, 0x01, 0x70, 0x04, 0x01, 0x78};

    const auto config = ooa::inspect_mpegh_config(cfg);
    CHECK(config.config.has_value());
    ooa::MpeghMetadataAssembler assembler;
    const auto configure = [&] {
        return assembler.configure(0, *config.config, cfg, ooa::mpegh::make_fd_prefix);
    };
    const auto frame = [&](std::span<const std::uint8_t> bytes) {
        return assembler.frame(0, bytes, ooa::inspect_mpegh_frame(bytes, *config.config));
    };
    CHECK(!assembler.configure(0, *config.config, cfg).empty());
    CHECK(configure().empty());
    // The hidden LONG_START conflicts with the outer ONLY_LONG. Its
    // short tail must disappear on a cold retry without AudioPreRoll.
    CHECK(!frame(cold).error.empty());
    const auto head = frame(first);
    CHECK(head.error.empty() && head.au == 0 && head.fragments.size() == 1);
    CHECK(head.fragments[0].bit_offset == 130 && head.payloads.empty());
    CHECK(configure().empty());
    // A dependent LONG_START is valid here, but its extra start flag
    // interrupts the open block. Retry with the original long history.
    CHECK(!frame(interrupted).error.empty());
    const auto done = frame(tail);
    CHECK(done.error.empty() && done.au == 1 && done.fragments.size() == 1);
    CHECK(done.fragments[0].bit_offset == 141 && done.payloads.size() == 1);
    CHECK(done.payloads[0].bytes == std::vector<std::uint8_t>({0x8a, 0x14, 0x68, 0x00, 0x00}));
    CHECK(assembler.finish().empty());
}

void arithmetic_bounds() {
    // Eleven escapes, (8191, -8190), ARITH_STOP, empty right channel.
    constexpr std::uint8_t limit[]{
        0x88, 0x04, 0x00, 0x6c, 0, 0, 0, 0, 0x15, 0x10, 0, 0, 0xb5, 0xdd, 0x80, 0,
    };
    // Same framing with twelve escapes for (8192, -8192).
    constexpr std::uint8_t beyond[]{
        0x88, 0x04, 0x00, 0x6c, 0, 0, 0, 0, 0x07, 0xe6, 0xdf, 0xf7, 0xe7, 0x80, 0,
    };
    auto decoder = stereo();
    Pcm pcm;
    CHECK(!decoder.decode(payload(beyond), pcm).empty());
    CHECK(decoder.decode(payload(limit), pcm).empty());
    const auto high = wave({{0, 8191, 108}, {1, -8190, 108}});
    compare(pcm, 0, high);
    compare(pcm, 1, {});

    // A 56-bit long-window AU starts at bit 3, with only three bits for
    // the second arithmetic payload. The following five bits belong
    // to the enclosing element and must stay outside the preview.
    constexpr std::uint8_t nested[]{0xb1, 0x00, 0xc5, 0xe0, 0x75, 0x34, 0x0c, 0x1f};
    const auto frame = BitReader::from_range({nested, 4, 55}).value();
    // Cut inside the arithmetic payload, then just before the FAC flag.
    for (unsigned length : {50u, 51u}) {
        auto partial = frame;
        CHECK(partial.limit(length));
        CHECK(!decoder.decode(partial, pcm).empty());
    }
    CHECK(decoder.decode(frame, pcm).empty());
    compare(pcm, 0, wave({{0, 1, 188}}), high);
    compare(pcm, 1, {});
}

void frequency_domain_prediction() {
    // A dedicated LFE never carries FDP: gain 0, ONLY_LONG, sine, max_sfb 0,
    // no LTPF and then fdp_data_present = 1 in a dependent AU.
    constexpr std::uint8_t lfe[]{0x00, 0x00, 0x20};
    FdChannels sub({{Kind::lfe, 0}});
    std::array<float, 1024> mono{};
    CHECK(sub.decode(BitReader(lfe), mono, false) == "invalid MPEG-H LFE FDP");

    // LIMITS from tests/fixtures/mpegh_fdp_vectors.py. AU 1 predicts from
    // the saturated AU 0 history, AU 2 from both earlier AUs.
    constexpr std::uint8_t first[]{
        0x88, 0x56, 0x1b, 0x81, 0xff, 0xfc, 0xf3, 0xfd, 0x00, 0x00, 0x76, 0x2c, 0x67, 0x96, 0x0f, 0xfa, 0x0f, 0xc5,
        0x7b, 0xfd, 0x02, 0x25, 0x5a, 0x30, 0x3f, 0xfe, 0xd0, 0x00, 0x01, 0x70, 0x98, 0x01, 0xce, 0xb2, 0x3d, 0x49,
        0xa2, 0x10, 0xf4, 0x6e, 0xc8,
    };
    constexpr std::uint8_t second[]{
        0x08, 0x56, 0x2b, 0x1c, 0x80, 0x7f, 0xa0, 0x00, 0x0f, 0xc4, 0x76, 0x9d, 0x8f, 0x8d, 0x6c, 0xfe, 0xc8, 0x38,
        0xf4, 0x25, 0x18, 0xbc, 0x1f, 0xff, 0x68, 0x00, 0x00, 0xe6, 0x6e, 0x60, 0xe7, 0xbf, 0xa0,
    };
    auto decoder = stereo();
    Pcm pcm;
    CHECK(decoder.decode(payload(first), pcm).empty());
#ifdef OOA_HAVE_MPEGH_FDP
    constexpr std::uint8_t third[]{
        0x08, 0x56, 0x27, 0x1c, 0x80, 0x00, 0x00, 0x7e, 0xd1, 0x9f, 0xd1, 0x8b, 0xc1, 0xff, 0xf6, 0x80, 0x00, 0x0f,
        0x53, 0x7e, 0x00,
    };
    auto copy = stereo();
    Pcm expected;
    CHECK(copy.decode(payload(first), expected).empty());
    CHECK(copy.decode(payload(second), expected, false).empty());
    CHECK(copy.decode(payload(third), expected, false).empty());
    // A failure inside the spacing index (bits 28-35) or after the last
    // element commits neither history. The retry matches continuous decoding.
    CHECK(decoder.decode(payload(second), pcm, false).empty());
    const auto saved = pcm;
    auto truncated = payload(third);
    CHECK(truncated.limit(30));
    CHECK(decoder.decode(truncated, pcm, false) == "truncated MPEG-H channel element");
    auto padded = std::to_array(third);
    padded.back() |= 1;
    CHECK(decoder.decode(payload(padded), pcm, false) == "invalid MPEG-H frame padding");
    CHECK(pcm == saved);
    CHECK(decoder.decode(payload(third), pcm, false).empty());
    CHECK(pcm == expected);
    // Reset restores the cold-start history.
    decoder.reset();
    CHECK(decoder.decode(payload(first), pcm).empty());
    CHECK(decoder.decode(payload(second), pcm, false).empty());
    CHECK(decoder.decode(payload(third), pcm, false).empty());
    CHECK(pcm == expected);
#else
    CHECK(decoder.decode(payload(second), pcm, false) == "unsupported MPEG-H FDP");
#endif
}
} // namespace

int main() {
    frequency_domain_prediction();
    stereo_and_overlap();
    dependent_history();
    window_switching();
    kbd_and_tns_history();
    separate_history();
    late_element_failure();
    repeated_object_targets();
    priority_spread_retry();
    object_group_retry();
    fragmented_group_retry();
    mixed_metadata_retry();
    hold_hoa_endpoints();
    metadata_prefix_retry();
    arithmetic_bounds();
}
