// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../oamd_slots.hpp"
#include <ooa/ac4_probe.hpp>

#include <algorithm>
#include <span>

namespace ooa::ac4 {

// TS 103 190-2 §§6.3.2.10.6–8, 6.3.9.5. Bind consecutive direct substreams
// in OAMD order, before moving a dedicated LFE to the first PCM plane.
// A start declares the entire static layout. Each consecutive substream
// consumes its own width from the layout, including the starting one.
[[nodiscard]] inline std::string_view append_direct_slots(std::span<const Ac4Audio> lanes,
                                                           std::vector<OamdSlot>& result,
                                                           unsigned& bed, unsigned& dynamic) {
    using Kind = Ac4DirectAssignment::Kind;
    auto consumed = result.size();
    bool isf{};
    for (const auto& audio : lanes) {
        const auto& a = audio.direct_assignment;
        if (a.kind == Kind::bed_continuation || a.kind == Kind::isf_continuation) {
            if (consumed == result.size() || isf != a.is_isf())
                return "unsupported AC-4 direct assignment continuation";
        } else {
            if (consumed != result.size()) return "unsupported AC-4 incomplete direct assignment";
            isf = a.is_isf();
            if (audio.dynamic_objects) {
                if (audio.lfe) result.emplace_back(OamdBedSlot{0, OamdSpeaker::lfe});
                for (unsigned i = audio.lfe; i < audio.object_count; ++i)
                    result.emplace_back(OamdDynamicSlot{dynamic++});
            } else if (isf) {
                detail::append_isf(result, a.value);
            } else if (a.kind == Kind::standard_bed) {
                detail::append_standard_bed(result, bed++, a.value);
            } else if (a.kind == Kind::individual_bed) {
                for (unsigned i = 0; i < 17; ++i)
                    if (a.value & (1u << i)) result.emplace_back(OamdBedSlot{bed, static_cast<OamdSpeaker>(i)});
                ++bed;
            } else {
                return "unsupported AC-4 direct object assignment";
            }
        }
        const auto end = consumed + audio.object_count;
        if (end > result.size()) return "unsupported AC-4 direct assignment count";
        // A bed lane must cover exactly its declared mono_data(1) in
        // table order. LFE2 is last, in the second lane of the same bed.
        if (a.is_bed()) {
            const auto low = std::count_if(result.begin() + consumed, result.begin() + end, [](const OamdSlot& slot) {
                const auto role = std::get<OamdBedSlot>(slot).speaker;
                return role == OamdSpeaker::lfe || role == OamdSpeaker::lfe2;
            });
            if (low != audio.lfe) return "unsupported AC-4 direct bed LFE assignment";
        }
        consumed = end;
    }
    if (consumed != result.size()) return "unsupported AC-4 incomplete direct assignment";
    return {};
}

} // namespace ooa::ac4
