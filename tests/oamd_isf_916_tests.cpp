// SPDX-License-Identifier: Apache-2.0
// Extended ISF targets: signed base coefficients, per-pair power and
// first moments, and reference controls against a closed-form S448 projection.
#include "../src/renderers/oamd_gains.hpp"
#include OOA_TEST_ISF_HEADER

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <map>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using namespace ooa::etsi_ts103190;
using Error = OamdRenderError;
using Layout = OamdLayout;
using Role = SpeakerRole;
using Label = IsfOutputSpeaker;
constexpr auto approx = OamdRenderProfile::ooa_isf_916_approx_v1;
constexpr auto overlap = OamdRenderProfile::ooa_isf_overlap_v1;
constexpr auto reference_v1 = OamdRenderProfile::ooa_isf_reference_v1;

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x); } while (false)

// TS 103 190-2 Annex A.2.1 modes of the qualified layouts that have a matrix.
constexpr std::array presets{Layout::stereo, Layout::surround_5_1, Layout::surround_7_1,
                             Layout::surround_5_1_2_top_side, Layout::surround_5_1_4,
                             Layout::surround_7_1_2_top_side, Layout::surround_7_1_4};
constexpr unsigned mode_7 = 2, mode_504 = 5, mode_702 = 6, mode_704 = 7;

const OamdIsfMatrixView& table(unsigned format, unsigned mode) { return isf_matrices[10 * format + mode]; }

// The 9.1.6 speakers that share an S448 coordinate and a BS.2051 position with
// a 7.1.4 speaker, and that speaker's column label. The other full-band 9.1.6
// speakers (Lw, Rw, Tsl, Tsr) have no 7.1.4 counterpart.
const std::map<Role, Label> shared{
    {Role::front_left, Label::left}, {Role::front_right, Label::right}, {Role::centre, Label::centre},
    {Role::side_left, Label::left_surround}, {Role::side_right, Label::right_surround},
    {Role::rear_left, Label::left_back}, {Role::rear_right, Label::right_back},
    {Role::top_front_left, Label::top_front_left}, {Role::top_front_right, Label::top_front_right},
    {Role::top_rear_left, Label::top_back_left}, {Role::top_rear_right, Label::top_back_right}};

double coefficient(const OamdIsfMatrixView& t, std::size_t input, Label label) {
    const auto col = std::ranges::find(t.outputs, label) - t.outputs.begin();
    CHECK(col < std::ssize(t.outputs));
    return t.coefficients[input * t.outputs.size() + col];
}

std::vector<SpeakerLayout> orders(Layout room) {
    auto canonical = make_oamd_layout(room);
    auto reversed = canonical, rotated = canonical;
    std::ranges::reverse(reversed);
    std::ranges::rotate(rotated, rotated.begin() + 5);
    return {canonical, reversed, rotated};
}

oamd_render::Target prepared(const SpeakerLayout& layout, OamdRenderProfile profile,
                             std::span<const OamdIsfMatrixView> tables = isf_matrices) {
    auto target = oamd_render::qualify(layout);
    CHECK(target);
    target->profile = profile;
    CHECK(oamd_render::prepare_isf(*target, tables) == Error::none);
    return std::move(*target);
}

OamdTrimConfig custom_trim(double centre, double surround, double height, double listener = 0, double top = 0) {
    const auto field = [](double value) -> std::optional<double> {
        return value == 0 ? std::nullopt : std::optional(value);
    };
    return {OamdTrimMode::custom, field(centre), field(surround), field(height), field(top), field(listener)};
}

OamdTrimConfig disabled_trim() {
    OamdTrimConfig trim;
    trim.mode = OamdTrimMode::disabled;
    return trim;
}

// Neutral rows: each 9.1.6 speaker that a 7.1.4 speaker coincides with takes
// that speaker's coefficient exactly; Lw, Rw, Tsl, Tsr and LFE take zero.
void neutral_rows() {
    std::size_t rows{}, driven{};
    for (const auto& layout : orders(Layout::surround_9_1_6)) {
        const auto target = prepared(layout, approx);
        const auto seven = make_oamd_layout(Layout::surround_7_1_4);
        for (std::size_t out = 0; out < layout.size(); ++out) {
            const auto match = std::ranges::find(seven, layout[out].role, &Speaker::role);
            CHECK((match != seven.end()) == (shared.contains(layout[out].role) || layout[out].role == Role::lfe));
            if (match != seven.end() && layout[out].role != Role::lfe) {
                CHECK(match->position->azimuth == layout[out].position->azimuth);
                CHECK(match->position->elevation == layout[out].position->elevation);
            }
        }
        for (unsigned fmt = 0; fmt < 6; ++fmt) {
            const auto& t = table(fmt, mode_704);
            for (std::size_t i = 0; i < t.inputs.size(); ++i) {
                for (const auto& trim : {OamdTrimConfig{}, disabled_trim()}) {
                    std::vector<double> row;
                    CHECK(oamd_render::IsfProjections(target, trim, false).row(t.inputs[i], row) == Error::none);
                    CHECK(row.size() == layout.size());
                    for (std::size_t out = 0; out < layout.size(); ++out) {
                        const auto it = shared.find(layout[out].role);
                        const double want = it == shared.end() ? 0. : coefficient(t, i, it->second);
                        CHECK(row[out] == want);
                        driven += it != shared.end() && want != 0;
                    }
                    ++rows;
                }
            }
        }
    }
    std::cout << "9.1.6 approximation: " << rows << " neutral row checks (3 speaker orders, 2 trim modes), "
              << driven << " non-zero coefficient checks, Lw/Rw/Tsl/Tsr/LFE zero\n";
}

// Even neutral 9.1.6 rows require the 704 target and 504 reference tables.
void refusals() {
    const auto layout = make_oamd_layout(Layout::surround_9_1_6);
    const auto slot = table(3, mode_704).inputs[0];
    std::vector<double> row;
    for (auto profile : {OamdRenderProfile::native_room_s420_s448_v2, OamdRenderProfile::ooa_room_v1, reference_v1}) {
        const auto target = prepared(layout, profile);
        CHECK(oamd_render::IsfProjections(target, {}, false).row(slot, row) == Error::missing_isf_matrix);
    }
    for (const auto omitted : {mode_704, mode_504}) {
        std::vector<OamdIsfMatrixView> tables;
        for (std::size_t k = 0; k < std::size(isf_matrices); ++k)
            if (k % 10 != omitted) tables.push_back(isf_matrices[k]);
        const auto target = prepared(layout, approx, tables);
        CHECK(oamd_render::IsfProjections(target, {}, false).row(slot, row) == Error::missing_isf_matrix);
    }
    CHECK(!OamdRenderer::supports_profile(static_cast<OamdRenderProfile>(7)));
    CHECK(OamdRenderer::supports_profile(overlap));
    CHECK(OamdRenderer::supports_profile(approx));
    std::cout << "9.1.6 without the approximation or either required table: missing_isf_matrix\n";
}

// Every target that has a TS 103 190-2 matrix renders exactly as ISF reference v1.
void reference_elsewhere() {
    const std::array trims{OamdTrimConfig{}, custom_trim(6, -16, -6, .5, -.5), custom_trim(-3, -6, 0, -1, 1)};
    std::size_t rows{};
    for (const auto preset : presets) {
        auto layout = make_oamd_layout(preset);
        std::ranges::reverse(layout);
        const auto ours = prepared(layout, approx), theirs = prepared(layout, reference_v1);
        const auto extended = prepared(layout, overlap);
        CHECK(ours.isf == theirs.isf && extended.isf == theirs.isf);
        const bool supports_warp = preset == Layout::surround_5_1 || preset == Layout::surround_5_1_2_top_side ||
                                   preset == Layout::surround_5_1_4;
        for (unsigned fmt = 0; fmt < 6; ++fmt)
            for (const auto& slot : table(fmt, mode_704).inputs)
                for (const auto& trim : trims)
                    for (bool w : {false, true}) {
                        if (w && !supports_warp) continue;
                        std::vector<double> a, b;
                        CHECK(oamd_render::IsfProjections(ours, trim, w).row(slot, a) == Error::none);
                        CHECK(oamd_render::IsfProjections(theirs, trim, w).row(slot, b) == Error::none);
                        CHECK(a == b);
                        CHECK(oamd_render::IsfProjections(extended, trim, w).row(slot, a) == Error::none);
                        CHECK(a == b);
                        ++rows;
                    }
    }
    std::cout << "7 standard targets: " << rows << " controlled rows identical to ISF reference v1\n";
}

// Test the signed power law independently of the renderer's amplitude formula.
// Per-pair power and Y moment uniquely determine both residual powers once
// the inserted speaker's power is known.
void overlap_rows() {
    double worst{};
    std::size_t rows{};
    const struct { Layout preset; unsigned mode; bool wides, top_sides; } cases[]{
        {Layout::surround_7_1_6, mode_704, false, true},
        {Layout::surround_9_1_4, mode_704, true, false},
        {Layout::surround_9_1_6, mode_704, true, true},
        {Layout::surround_9_1, mode_7, true, false},
        {Layout::surround_9_1_2_top_side, mode_702, true, false},
        {Layout::surround_5_1_6, mode_504, false, true},
    };
    for (const auto& [preset, mode, wides, top_sides] : cases) {
        // Alternate modes of the same width cannot replace either the
        // neutral matrix or the 504 control reference.
        for (unsigned omitted : std::set<unsigned>{mode, mode_504}) {
            std::vector<OamdIsfMatrixView> partial;
            for (std::size_t i = 0; i < std::size(isf_matrices); ++i)
                if (i % 10 != omitted) partial.push_back(isf_matrices[i]);
            const auto target = prepared(make_oamd_layout(preset), overlap, partial);
            std::vector<double> gains;
            const auto slot = table(0, mode).inputs.front();
            CHECK(oamd_render::IsfProjections(target, {}, false).row(slot, gains) == Error::missing_isf_matrix);
        }
        for (const auto& layout : orders(preset)) {
            const auto target = prepared(layout, overlap);
            for (unsigned fmt = 0; fmt < 6; ++fmt) {
                const auto& t = table(fmt, mode);
                std::set<Role> driven;
                for (std::size_t i = 0; i < t.inputs.size(); ++i) {
                    std::vector<double> gains;
                    CHECK(oamd_render::IsfProjections(target, {}, false).row(t.inputs[i], gains) == Error::none);
                    std::map<Role, double> row;
                    for (std::size_t j = 0; j < layout.size(); ++j) row[layout[j].role] = gains[j];
                    CHECK(row.at(Role::lfe) == 0);
                    const auto original = [&](Role role) {
                        if (role == Role::surround_left) return coefficient(t, i, Label::left_surround);
                        if (role == Role::surround_right) return coefficient(t, i, Label::right_surround);
                        if (role == Role::top_side_left) return coefficient(t, i, Label::top_left);
                        if (role == Role::top_side_right) return coefficient(t, i, Label::top_right);
                        return coefficient(t, i, shared.at(role));
                    };
                    const auto pair = [&](Role first, Role mid, Role last, double y) {
                        const double a = original(first), b = original(last);
                        const double l = row.at(first), r = row.at(last), m = row.at(mid);
                        row.erase(first);
                        row.erase(last);
                        row.erase(mid);
                        if (a * b <= 0) {
                            CHECK(l == a && r == b && m == 0);
                            return;
                        }
                        CHECK(a * l > 0 && a * m > 0 && b * r > 0);
                        const double energy = 1 / ((1 - y) / (a * a) + y / (b * b));
                        worst = std::max({worst, std::abs(m * m - energy),
                                          std::abs(l * l + m * m + r * r - a * a - b * b),
                                          std::abs(y * m * m + r * r - b * b)});
                        CHECK(worst < 2e-7);
                        driven.insert(mid);
                    };
                    if (wides) {
                        pair(Role::front_left, Role::wide_left, Role::side_left, .2929 / .5);
                        pair(Role::front_right, Role::wide_right, Role::side_right, .2929 / .5);
                    }
                    if (top_sides) {
                        pair(Role::top_front_left, Role::top_side_left, Role::top_rear_left, .5);
                        pair(Role::top_front_right, Role::top_side_right, Role::top_rear_right, .5);
                    }
                    // Every original column outside the redistributed pairs,
                    // including Tl/Tr in a 9.1.2 room, must remain bit exact.
                    for (auto [role, gain] : row)
                        if (role != Role::lfe) CHECK(gain == original(role));
                    ++rows;
                }
                CHECK(driven.size() == layout.size() - t.outputs.size() - 1);
            }
        }
    }
    std::cout << "ISF overlap: " << rows << " signed rows, max power or moment error " << worst << '\n';
}

std::array<double, 2> copan(double fraction) {
    if (fraction <= 0) return {1, 0};
    if (fraction >= 1) return {0, 1};
    const double angle = fraction * std::numbers::pi / 2;
    return {std::cos(angle), std::sin(angle)};
}

// Pair between two bracketing values of a sorted grid: the lower and upper
// speaker values and their gains.
struct Bracket {
    double lower, upper, low_gain, high_gain;
};
Bracket bracket(std::span<const double> grid, double value) {
    if (value <= grid.front()) return {grid.front(), grid.front(), 1, 0};
    if (value >= grid.back()) return {grid.back(), grid.back(), 1, 0};
    const auto hi = std::ranges::lower_bound(grid, value);
    if (*hi == value) return {value, value, 1, 0};
    const auto [a, b] = copan((value - hi[-1]) / (*hi - hi[-1]));
    return {hi[-1], *hi, a, b};
}

double weight(const Bracket& b, double value) {
    return value == b.lower ? b.low_gain : value == b.upper ? b.high_gain : 0.;
}

// S448 §5.2.2 on the 9.1.6 room, written out for its two planes. Floor: L/C/R
// at Y=0, Lw/Rw at Y=0.2929, Ls/Rs at 0.5, Lb/Rb at 1. Upper: left/right
// pairs at Y 0.25, 0.5, 0.75. Each reference position lies on one plane.
std::map<Role, double> projected_9_1_6(std::array<double, 3> q) {
    const auto [x, y, z] = q;
    std::map<Role, double> gains;
    if (z == 1) {
        constexpr double rows[]{.25, .5, .75};
        const auto [left, right] = copan(2 * (x - .25));
        const auto by = bracket(rows, y);
        const std::pair<Role, Role> pairs[]{{Role::top_front_left, Role::top_front_right},
                                            {Role::top_side_left, Role::top_side_right},
                                            {Role::top_rear_left, Role::top_rear_right}};
        for (std::size_t r = 0; r < 3; ++r) {
            gains[pairs[r].first] = weight(by, rows[r]) * left;
            gains[pairs[r].second] = weight(by, rows[r]) * right;
        }
        return gains;
    }
    constexpr double rows[]{0, .2929, .5, 1};
    const auto by = bracket(rows, y);
    const auto [front_left, centre_left] = copan(2 * x);
    const auto [centre_right, front_right] = copan(2 * x - 1);
    gains[Role::front_left] = weight(by, 0) * (x <= .5 ? front_left : 0);
    gains[Role::front_right] = weight(by, 0) * (x >= .5 ? front_right : 0);
    gains[Role::centre] = weight(by, 0) * (x <= .5 ? centre_left : centre_right);
    const auto [left, right] = copan(x);
    const std::pair<Role, Role> pairs[]{{Role::wide_left, Role::wide_right},
                                        {Role::side_left, Role::side_right},
                                        {Role::rear_left, Role::rear_right}};
    for (std::size_t r = 0; r < 3; ++r) {
        gains[pairs[r].first] = weight(by, rows[r + 1]) * left;
        gains[pairs[r].second] = weight(by, rows[r + 1]) * right;
    }
    return gains;
}

constexpr std::array<std::array<double, 3>, 9> reference_positions{{
    {0, 0, 0}, {1, 0, 0}, {.5, 0, 0}, {0, .5, 0}, {1, .5, 0},
    {.25, .25, 1}, {.75, .25, 1}, {.25, .75, 1}, {.75, .75, 1},
}};
constexpr std::array reference_labels{Label::left, Label::right, Label::centre, Label::left_surround,
                                      Label::right_surround, Label::top_front_left, Label::top_front_right,
                                      Label::top_back_left, Label::top_back_right};

double linear_db(double db) { return std::pow(10., db / 20); }

// The ISF reference v1 residual formula with the 7.1.4 coefficients as the
// neutral 9.1.6 row and the 5.1.4 matrix as the reference sends. 9.1.6 has
// neither warp nor a centre trim.
std::map<Role, double> oracle_row(unsigned format, std::size_t input, const OamdTrimConfig& trim) {
    const auto& neutral = table(format, mode_704);
    const auto& ref = table(format, mode_504);
    const bool middle = neutral.inputs[input].ring == OamdRing::middle;
    const bool custom = trim.mode == OamdTrimMode::custom;
    const double b = custom ? (middle ? trim.balance_listener : trim.balance_top_bottom).value_or(0) : 0;
    const double height = custom ? trim.height_db.value_or(0) : 0;
    const double surround = custom ? trim.surround_db.value_or(0) : 0;
    const double ring_db = middle ? 0 : height;
    std::map<Role, double> residual, controlled;
    for (const auto& [role, label] : shared) residual[role] = coefficient(neutral, input, label);
    for (std::size_t k = 0; k < reference_positions.size(); ++k) {
        auto pos = reference_positions[k];
        const auto before = projected_9_1_6(pos);
        pos[1] = std::lerp(pos[1], b > 0 ? 1. : 0., std::abs(b));
        const auto after = projected_9_1_6(pos);
        const double send_db = std::max(std::min(surround, height), ring_db + surround * std::min(1., 2 * pos[1]));
        const double send = coefficient(ref, input, reference_labels[k]);
        for (const auto& [role, g] : before) residual[role] -= send * g;
        for (const auto& [role, g] : after) controlled[role] += linear_db(send_db) * send * g;
    }
    for (const auto& [role, r] : residual) controlled[role] += linear_db(ring_db) * r;
    return controlled;
}

// Controls follow ISF reference v1: balance moves the 5.1.4 reference sends
// across the 9.1.6 room, so the wides and top sides receive them.
void controlled_rows() {
    const std::array trims{custom_trim(0, -16, -6, .5, -.5), custom_trim(0, 0, 0, 1, 1),
                           custom_trim(0, 0, 0, -1, -1), custom_trim(0, -6, -12, -.25, .75),
                           custom_trim(0, -36, 0), custom_trim(0, 0, -12)};
    double worst{}, wide{}, top_side{};
    std::size_t rows{};
    for (const auto& layout : orders(Layout::surround_9_1_6)) {
        const auto target = prepared(layout, approx);
        for (unsigned fmt = 0; fmt < 6; ++fmt) {
            const auto& t = table(fmt, mode_704);
            for (const auto& trim : trims) {
                oamd_render::IsfProjections projections(target, trim, false);
                for (std::size_t i = 0; i < t.inputs.size(); ++i) {
                    const auto expected = oracle_row(fmt, i, trim);
                    std::vector<double> row;
                    CHECK(projections.row(t.inputs[i], row) == Error::none);
                    for (std::size_t out = 0; out < layout.size(); ++out) {
                        const auto role = layout[out].role;
                        const double want = role == Role::lfe ? 0. : expected.at(role);
                        worst = std::max(worst, std::abs(row[out] - want));
                        CHECK(std::abs(row[out] - want) < 2e-12);
                        if (role == Role::wide_left || role == Role::wide_right)
                            wide = std::max(wide, std::abs(row[out]));
                        if (role == Role::top_side_left || role == Role::top_side_right)
                            top_side = std::max(top_side, std::abs(row[out]));
                    }
                    ++rows;
                }
            }
        }
    }
    CHECK(wide > .1 && top_side > .1);
    std::cout << "9.1.6 controlled rows: " << rows << ", max absolute error " << worst
              << ", largest wide coefficient " << wide << ", largest top-side coefficient " << top_side << '\n';
}
} // namespace

int main() {
    try {
        neutral_rows();
        overlap_rows();
        refusals();
        reference_elsewhere();
        controlled_rows();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
