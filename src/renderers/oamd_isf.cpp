// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <stdexcept>

namespace ooa::oamd_render {
namespace {
using Label = IsfOutputSpeaker;
using Role = SpeakerRole;

// The qualified native layouts use TS 103 448 Annex A. Its Tl/Tr
// pair occupies the top-side positions. A top-front pair has separate labels.
// No Annex A.2.1 matrix has a wide output.
std::optional<Label> output_label(Role role) {
    switch (role) {
    case Role::front_left: return Label::left;
    case Role::front_right: return Label::right;
    case Role::centre: return Label::centre;
    case Role::side_left:
    case Role::surround_left: return Label::left_surround;
    case Role::side_right:
    case Role::surround_right: return Label::right_surround;
    case Role::rear_left: return Label::left_back;
    case Role::rear_right: return Label::right_back;
    case Role::top_side_left: return Label::top_left;
    case Role::top_side_right: return Label::top_right;
    case Role::top_front_left: return Label::top_front_left;
    case Role::top_front_right: return Label::top_front_right;
    case Role::top_rear_left: return Label::top_back_left;
    case Role::top_rear_right: return Label::top_back_right;
    case Role::wide_left:
    case Role::wide_right: return {};
    default: throw std::logic_error("unqualified ISF target");
    }
}

std::optional<unsigned> row_index(OamdIsfSlot slot) {
    if (slot.format >= detail::isf_rings.size()) return {};
    const auto& counts = detail::isf_rings[slot.format];
    const auto ring = static_cast<unsigned>(slot.ring);
    if (ring >= counts.size() || slot.number == 0 || slot.number > counts[ring]) return {};
    return std::accumulate(counts.begin(), counts.begin() + ring, slot.number - 1);
}
using IndexedLabels = std::vector<std::pair<std::size_t, Label>>;

OamdRenderError read_matrices(std::span<const OamdIsfMatrixView> tables, const IndexedLabels& speakers,
                              std::size_t planes, IsfMatrices& matrices) {
    using Error = OamdRenderError;
    for (const auto& table : tables) {
        if (table.outputs.size() != speakers.size()) continue;
        for (auto label : table.outputs)
            if (unsigned(label) > unsigned(Label::right_screen) || std::ranges::count(table.outputs, label) != 1)
                return Error::invalid_isf_matrix;
        std::vector<std::pair<std::size_t, std::size_t>> columns;
        for (auto [out, label] : speakers) {
            const auto column = std::ranges::find(table.outputs, label);
            if (column != table.outputs.end()) columns.emplace_back(out, column - table.outputs.begin());
        }
        if (columns.size() != speakers.size()) continue;

        if (table.inputs.empty()) return Error::invalid_isf_matrix;
        const auto format = table.inputs.front().format;
        if (format >= detail::isf_rings.size()) return Error::invalid_isf_matrix;
        const auto& counts = detail::isf_rings[format];
        const auto rows = std::accumulate(counts.begin(), counts.end(), 0u);
        if (table.inputs.size() != rows || table.coefficients.size() != rows * columns.size())
            return Error::invalid_isf_matrix;
        std::vector<std::size_t> source_rows(rows, rows);
        for (std::size_t src = 0; src < rows; ++src) {
            const auto& slot = table.inputs[src];
            const auto i = row_index(slot);
            if (slot.format != format || !i || source_rows[*i] != rows) return Error::invalid_isf_matrix;
            source_rows[*i] = src;
        }
        if (!std::ranges::all_of(table.coefficients, [](float x) { return std::isfinite(x); }))
            return Error::invalid_isf_matrix;

        auto& matrix = matrices[format];
        if (!matrix.empty()) return Error::invalid_isf_matrix;
        matrix.assign(rows, std::vector<float>(planes));
        for (std::size_t i = 0; i < rows; ++i)
            for (auto [out, col] : columns)
                matrix[i][out] = table.coefficients[source_rows[i] * table.outputs.size() + col];
    }
    return Error::none;
}

// ooa_isf_916_approx_v1: TS 103 190-2 defines no matrix with wide outputs. The
// 7.1.4 matrix drives eleven virtual speakers at their S448 Annex A coordinates,
// and the S448 point panner places each on the full-band speakers of the target.
OamdRenderError prepare_virtual_7_1_4(Target& target, std::span<const OamdIsfMatrixView> tables) {
    IndexedLabels labels;
    std::vector<Gains> pans;
    const auto speakers = panner_speakers(target, {OamdHorizontalZone::all, true});
    for (const auto& source : make_oamd_layout(OamdLayout::surround_7_1_4)) {
        if (source.role == Role::lfe) continue;
        labels.emplace_back(labels.size(), *output_label(source.role));
        pans.push_back(point_gains(speakers.positions, coordinate(source.role)));
    }
    IsfMatrices sends;
    if (const auto error = read_matrices(tables, labels, labels.size(), sends); error != OamdRenderError::none)
        return error;
    for (std::size_t format = 0; format < sends.size(); ++format) {
        auto& matrix = target.isf[format];
        for (const auto& row : sends[format]) {
            auto& gains = matrix.emplace_back(target.layout.size());
            for (std::size_t j = 0; j < speakers.channels.size(); ++j) {
                double sum{};
                for (std::size_t k = 0; k < row.size(); ++k) sum += double(row[k]) * pans[k][j];
                gains[speakers.channels[j]] = static_cast<float>(sum);
            }
        }
    }
    return OamdRenderError::none;
}

// Each inserted speaker lies between two base roles on the same room line.
// Split each signed source row independently, before mixing or applying controls.
void distribute_overlap(Target& target, Role front, Role middle, Role back) {
    const auto index = [&](Role role) {
        return std::size_t(std::ranges::find(target.layout, role, &Speaker::role) - target.layout.begin());
    };
    const auto mid = index(middle);
    const auto first = index(front), last = index(back);
    const double y = coordinate(front)[1];
    const double t = (coordinate(middle)[1] - y) / (coordinate(back)[1] - y);
    const double front_weight = std::sqrt(t), back_weight = std::sqrt(1 - t);
    for (auto& matrix : target.isf) {
        for (auto& row : matrix) {
            const double a = row[first], b = row[last];
            if (a * b <= 0) continue;
            // Middle power is the weighted harmonic mean of the two powers.
            // Factor the remaining amplitudes to avoid subtractive cancellation.
            const double norm = std::sqrt(t * a * a + (1 - t) * b * b);
            row[first] = static_cast<float>(a * (std::abs(a) * front_weight / norm));
            row[mid] = static_cast<float>(std::copysign(a * b / norm, a));
            row[last] = static_cast<float>(b * (std::abs(b) * back_weight / norm));
        }
    }
}

} // namespace

OamdRenderError prepare_isf(Target& target, std::span<const OamdIsfMatrixView> tables) {
    using Error = OamdRenderError;
    if (tables.empty()) return Error::none;
    if (target.profile == OamdRenderProfile::ooa_isf_916_approx_v1 && target.mid == 6 && target.top == 6) {
        if (auto error = prepare_virtual_7_1_4(target, tables); error != Error::none) return error;
    } else {
        const bool overlap = target.profile == OamdRenderProfile::ooa_isf_overlap_v1;
        const bool add_wides = overlap && target.mid == 6;
        const bool add_top_sides = overlap && target.top == 6;
        IndexedLabels actual;
        for (std::size_t i = 0; i < target.layout.size(); ++i) {
            const auto role = target.layout[i].role;
            if (role == Role::lfe) continue;
            const auto label = output_label(role);
            // Keep the exact base labels. In a 9.1.2 room Tl/Tr already
            // belong to 702; only six-height rooms insert top sides.
            if (add_wides && !label) continue;
            if (add_top_sides && (role == Role::top_side_left || role == Role::top_side_right)) continue;
            if (!label) return Error::none; // Active ISF reports missing_isf_matrix.
            actual.emplace_back(i, *label);
        }
        if (auto error = read_matrices(tables, actual, target.layout.size(), target.isf); error != Error::none)
            return error;
        if (add_wides) {
            distribute_overlap(target, Role::front_left, Role::wide_left, Role::side_left);
            distribute_overlap(target, Role::front_right, Role::wide_right, Role::side_right);
        }
        if (add_top_sides) {
            distribute_overlap(target, Role::top_front_left, Role::top_side_left, Role::top_rear_left);
            distribute_overlap(target, Role::top_front_right, Role::top_side_right, Role::top_rear_right);
        }
    }
    if (!uses_isf_reference(target.profile)) return Error::none;

    auto& reference = target.reference.emplace();
    IndexedLabels labels;
    reference.speakers = panner_speakers(target, {OamdHorizontalZone::all, true});
    for (std::size_t k = 0; k < isf_reference_roles.size(); ++k) {
        const auto role = isf_reference_roles[k];
        labels.emplace_back(k, *output_label(role));
        reference.neutral_sends[k] = point_gains(reference.speakers.positions, coordinate(role));
    }
    return read_matrices(tables, labels, labels.size(), reference.matrices);
}

const std::vector<float>* isf_row(const IsfMatrices& matrices, OamdIsfSlot slot) {
    const auto row = row_index(slot);
    if (!row || matrices[slot.format].empty()) return nullptr;
    return &matrices[slot.format][*row];
}
} // namespace ooa::oamd_render
