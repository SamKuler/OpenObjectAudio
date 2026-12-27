// SPDX-License-Identifier: Apache-2.0
#include "oamd_gains.hpp"

#include <algorithm>
#include <cmath>

namespace ooa::oamd_render {
OamdRenderError IsfProjections::project(const Target& target, OamdIsfSlot slot, Gains& row, bool exempt) {
    using Error = OamdRenderError;
    const bool reference_profile = uses_isf_reference(target.profile);
    if (warp_ && !reference_profile) return Error::unsupported_warp;

    const bool middle = slot.ring == OamdRing::middle;
    const bool custom = !exempt && trim_.mode == OamdTrimMode::custom;
    double scale = 1, balance = 0;
    bool angular_trim = false;
    if ((target.profile == OamdRenderProfile::ooa_room_v1 || reference_profile) && custom) {
        balance = (middle ? trim_.balance_listener : trim_.balance_top_bottom).value_or(0);
        if (balance != 0 && !reference_profile) return Error::unsupported_balance;
        const double surround = trim_.surround_db.value_or(0), height = trim_.height_db.value_or(0);
        // Capped surround/height trim ranges from 0 to s on M and h to min(s,h) on U/L/Z.
        const bool constant = middle ? surround == 0 : height <= surround;
        angular_trim = !constant || (middle && target.mid == 0 && trim_.centre_db.value_or(0) != 0);
        if (angular_trim && !reference_profile) return Error::unsupported_isf_trim;
        if (!middle) scale = std::pow(10., height / 20);
    }
    const auto* coefficients = isf_row(target.isf, slot);
    if (!coefficients) return Error::missing_isf_matrix;
    row.resize(coefficients->size());
    std::ranges::transform(*coefficients, row.begin(), [scale](float coefficient) { return coefficient * scale; });
    if (!reference_profile) return Error::none;

    // A matching target matrix implies prepare_isf() also initialized the reference geometry.
    const auto& reference = *target.reference;
    const auto* sends = isf_row(reference.matrices, slot);
    if (!sends) return Error::missing_isf_matrix;
    if (!warp_ && balance == 0 && !angular_trim) return Error::none;

    const auto& [positions, channels] = reference.speakers;
    auto& layer = !custom ? untrimmed_ : middle ? listener_ : vertical_;
    if (!layer) layer.emplace();
    for (std::size_t k = 0; k < isf_reference_roles.size(); ++k) {
        const double send = (*sends)[k];
        if (send == 0) continue;
        auto& projection = (*layer)[k];
        if (!projection) {
            const auto q = coordinate(isf_reference_roles[k]);
            const double y = controlled_y(q[1], warp_, balance);
            const double db = custom ? trim_db(trim_, target, {q[0], y, middle ? 0. : 1.}) : 0.;
            projection = Send{std::pow(10., db / 20),
                              q[1] == y ? Gains{} : point_gains(positions, {q[0], y, q[2]})};
        }
        const auto& [gain, moved] = *projection;
        const auto& neutral = reference.neutral_sends[k];
        if (moved.empty()) {
            const double delta = send * (gain - scale);
            for (std::size_t j = 0; j < channels.size(); ++j) row[channels[j]] += delta * neutral[j];
        } else {
            for (std::size_t j = 0; j < channels.size(); ++j) {
                // Equal scale cancels exactly wherever the target projects both positions identically.
                const double delta = gain == scale ? scale * (moved[j] - neutral[j])
                                                   : gain * moved[j] - scale * neutral[j];
                row[channels[j]] += send * delta;
            }
        }
    }
    return Error::none;
}
} // namespace ooa::oamd_render
