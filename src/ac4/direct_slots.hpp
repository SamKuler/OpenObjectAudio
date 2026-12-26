// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../oamd_slots.hpp"
#include <ooa/ac4_probe.hpp>

#include <utility>

namespace ooa::ac4 {

// TS 103 190-2 §§6.3.2.10.6–8, 6.3.9.5. Bind a selected direct group
// in OAMD order, before moving a dedicated LFE to the first PCM plane.
// A start declares the entire static layout. Each consecutive substream
// consumes its own width from the layout, including the starting one.
[[nodiscard]] inline std::string_view direct_slots(const Ac4Group& group, std::vector<OamdSlot>& slots) {
    using Kind = Ac4DirectAssignment::Kind;
    std::vector<OamdSlot> result;
    std::size_t consumed{};
    unsigned bed{}, dynamic{};
    bool isf{};
    for (const auto& audio : group.audio) {
        const auto& a = audio.direct_assignment;
        if (a.kind == Kind::bed_continuation || a.kind == Kind::isf_continuation) {
            if (consumed == result.size() || isf != a.is_isf())
                return "unsupported AC-4 direct assignment continuation";
        } else {
            if (consumed != result.size()) return "unsupported AC-4 incomplete direct assignment";
            // A continuation may carry the remaining full-band objects.
            // The LFE itself must fit in the first part of its bed.
            if (auto i = a.lfe_index(); i && *i >= audio.object_count)
                return "unsupported AC-4 direct bed LFE in continuation";
            isf = a.is_isf();
            if (audio.dynamic_objects) {
                if (audio.lfe) result.emplace_back(OamdBedSlot{0, OamdSpeaker::lfe});
                for (unsigned i = audio.lfe; i < audio.object_count; ++i)
                    result.emplace_back(OamdDynamicSlot{dynamic++});
            } else if (isf) {
                detail::append_isf(result, a.value);
            } else if (a.kind == Kind::standard_bed) {
                if (a.value & 0x200u) return "unsupported AC-4 direct bed LFE2 assignment";
                detail::append_standard_bed(result, bed++, a.value);
            } else if (a.kind == Kind::individual_bed) {
                if (a.value & 0x10000u) return "unsupported AC-4 direct bed LFE2 assignment";
                for (unsigned i = 0; i < 16; ++i)
                    if (a.value & (1u << i)) result.emplace_back(OamdBedSlot{bed, static_cast<OamdSpeaker>(i)});
                ++bed;
            } else {
                return "unsupported AC-4 direct object assignment";
            }
        }
        consumed += audio.object_count;
        if (consumed > result.size()) return "unsupported AC-4 direct assignment count";
    }
    if (consumed != result.size()) return "unsupported AC-4 incomplete direct assignment";
    slots = std::move(result);
    return {};
}

} // namespace ooa::ac4
