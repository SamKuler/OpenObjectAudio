// SPDX-License-Identifier: Apache-2.0
#include "core_group.hpp"

#include <algorithm>
#include <bit>

namespace ooa::dts {
using namespace std::string_view_literals;

bool CoreGroup::collect(const DtsAccessUnitResult& unit, Bytes bytes, unsigned mask, bool preroll) {
    delivered_ = 0;
    bool waiting = false;
    const auto add = [&](const DtsAccessUnitResult& selected) {
        const auto& asset = selected.asset();
        const auto id = asset.index;
        const auto& core = asset.components[0];
        // A single selection always owns the same assembler. A changed
        // ID or a missing continuation must reach its in-flight frame.
        const auto slot = mask ? id : 0u;
        if (core.kind != DtsHdComponentKind::core && slot >= spans_.size()) return;
        if (slot >= spans_.size()) spans_.resize(slot + 1);
        auto& span = spans_[slot];
        const auto previous = span.count();
        auto part = selected;
        if (const auto error = span.push(part, bytes); !error.empty()) throw error;
        if (span.pending()) waiting = true;
        else if (previous) {
            auto frame = part.core;
            frame.bytes = {};
            windows_.push_back({id, pending() - previous, previous + 1, frame, span.take_bytes(), {}});
        } else if (!mask && part.core.in_exss) delivered_ = 1;
    };
    if (mask) {
        const auto assets = std::span(unit.hd.assets).first(unit.hd.asset_count);
        if (!pending() && std::ranges::none_of(assets, [&](const auto& asset) {
                const auto& core = asset.components[0];
                return (mask & (1u << asset.index)) && core.kind == DtsHdComponentKind::core &&
                       core.sync_distance != 1;
            })) return true;
        for (auto active = mask; active; active &= active - 1) {
            const auto id = static_cast<unsigned>(std::countr_zero(active));
            auto part = unit;
            if (const auto error = ExssSelection::select_asset(part, bytes, id); !error.empty()) throw error;
            add(part);
        }
    } else add(unit);

    if (!waiting && !pending()) return true;
    // Bound the wait even when assets change periods out of phase.
    // Constant distances 1, 2, 4 and 8 close together within eight AUs.
    if (waiting && pending() == 7) throw "unsupported_dts_core_group_alignment"sv;
    if (preroll) ++primed_;
    auto& packet = packets_.emplace_back(unit, std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    packet.unit.core.bytes = {}; // Checkpoints own the packet, never a caller's view.
    return !waiting;
}

bool CoreGroup::independent_start(const DtsAccessUnitResult& unit) const noexcept {
    // Table 5-1. HFLAG may be in a later packet of a split Core.
    if (unit.has_core()) return !(unit.core.bytes[10] & 1);
    return std::ranges::any_of(windows_, [&](const Window& w) {
        return w.id == unit.asset().index && w.first == index_ && !(w.data[10] & 1);
    });
}

CoreBands CoreGroup::slice(DtsAccessUnitResult& unit, CoreSubbands& decoder) {
    const auto id = unit.asset().index;
    auto& window = *std::ranges::find_if(windows_, [&](const Window& w) {
        return w.id == id && w.first <= index_ && index_ < w.first + w.count;
    });
    const auto offset = index_ - window.first;
    if (!offset) {
        auto frame = window.frame;
        frame.bytes = window.data;
        if (frame.termination || frame.extension_present || frame.encoder_version > 7)
            throw "unsupported_dts_exss_core_window"sv;
        std::array<Bytes, 8> rear;
        unsigned count{};
        if (unit.asset().component_mask == (static_cast<unsigned>(DtsHdComponentKind::core) |
                                            static_cast<unsigned>(DtsHdComponentKind::xxch))) {
            for (const auto& packet : std::span(packets_).subspan(window.first, window.count)) {
                const auto& hd = packet.unit.hd;
                const auto assets = std::span(hd.assets).first(hd.asset_count);
                const auto& asset = *std::ranges::find(assets, id, &DtsHdAsset::index);
                const auto& xxch = asset.components[1];
                rear[count++] = Bytes(packet.bytes).subspan(packet.unit.exss_offset + xxch.byte_offset,
                                                            xxch.byte_count);
            }
        }
        window.bands = decoder.decode_windows(frame, window.count, std::span(rear).first(count));
    }
    // The physical header describes the whole Core. The downstream
    // synthesis and XLL clock checks operate on one decoded interval.
    unit.core = window.frame;
    unit.core.samples /= window.count;
    unit.core.blocks /= window.count;
    return std::move(window.bands[offset]);
}

void CoreGroup::append(DtsPcmResult& output, const DtsPcmResult& part) {
    if (output.objects.empty() != part.objects.empty())
        throw "unsupported_dts_object_group_requires_preroll"sv;
    if (output.sample_rate != part.sample_rate || output.speakers != part.speakers)
        throw "unsupported_dts_core_group_format_change"sv;
    if (output.objects.size() != part.objects.size() || output.hd_declarations != part.hd_declarations)
        throw "unsupported_dts_object_group_change"sv;
    for (std::size_t i = 0; i < part.objects.size(); ++i) {
        auto& point = output.objects[i];
        const auto& next = part.objects[i];
        if (point.index != next.index) throw "unsupported_dts_object_group_change"sv;
        point.updates.push_back({output.frames, next.azimuth_degrees, next.elevation_degrees});
        point.pcm.insert(point.pcm.end(), next.pcm.begin(), next.pcm.end());
    }
    // Static fields describe the restart point, hence only the first AU.
    // Fold and residual use describe all audible intervals in the group.
    output.hd_core_residual |= part.hd_core_residual;
    output.hd_position_mask |= part.hd_position_mask;
    if (output.hd_fold != part.hd_fold) output.hd_fold = DtsHdFold::mixed;
    output.pcm.insert(output.pcm.end(), part.pcm.begin(), part.pcm.end());
    output.frames += part.frames;
    output.compatibility_fallback |= part.compatibility_fallback;
}

} // namespace ooa::dts
