// SPDX-License-Identifier: Apache-2.0
#include "hd_layout.hpp"
#include "speaker_masks.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;

bool possible_exss(Bytes bytes) noexcept {
    constexpr std::array<std::uint8_t, 4> sync{0x64, 0x58, 0x20, 0x25};
    const auto prefix = bytes.first(std::min(sync.size(), bytes.size()));
    return std::equal(prefix.begin(), prefix.end(), sync.begin());
}

DtsAccessUnitResult invalid(std::size_t offset, std::string_view reason) noexcept {
    return {DtsProbeStatus::error, 0, 0, offset, reason};
}

// TS 102 114 §7.5.2. Higher directories name the assets of earlier
// substreams too. Keep the wire order and address all components relative
// to ExSS 0, so the mixer can follow the same logical voice across AUs.
std::string_view append_directory(DtsAccessUnitResult& unit, const DtsHdFrame& next, std::size_t gap) noexcept {
    auto& all = unit.hd;
    if (!all.static_fields || !next.static_fields) return "unsupported_dts_exss_chain_inheritance";
    all.inherited_static |= next.inherited_static;
    if (all.reference_clock != next.reference_clock || all.duration_samples != next.duration_samples)
        return "unsupported_dts_exss_chain_clock";
    if (next.timecode) {
        if (all.timecode && all.timecode != next.timecode) return "unsupported_dts_exss_chain_timecode";
        all.timecode = next.timecode;
    }
    if (all.asset_count + next.asset_count > all.assets.size()) return "unsupported_dts_exss_chain_size";
    if (next.mix_count) {
        if (all.mix_count && (all.mix_count != next.mix_count || all.mix_groups != next.mix_groups))
            return "unsupported_dts_exss_chain_layout";
        all.mix_count = next.mix_count;
        all.mix_groups = next.mix_groups;
    }

    const auto base = all.byte_count + gap;
    const auto first = next.index * 8;
    for (const auto& source : std::span(next.assets).first(next.asset_count)) {
        auto& asset = all.assets[all.asset_count++];
        asset = source;
        asset.index += first;
        asset.byte_offset += base;
        for (auto& component : std::span(asset.components).first(asset.component_count))
            component.byte_offset += base;
        for (unsigned i = 0; i < next.mix_count; ++i) {
            asset.mix.scale_bits[i] += static_cast<unsigned>(base * 8);
            asset.mix.map_bits[i] += static_cast<unsigned>(base * 8);
        }
    }
    // ExSS 0 can supply its primary via the separate Core substream.
    unsigned available = unit.has_core() ? 1u : 0u;
    for (const auto& asset : std::span(all.assets).first(all.asset_count)) available |= 1u << asset.index;
    all.presentation_count = next.presentation_count;
    for (unsigned p = 0; p < next.presentation_count; ++p) {
        const auto& entry = next.presentations[p];
        unsigned active{};
        for (unsigned i = 0; i <= next.index; ++i)
            active |= entry.asset_masks[i] << (8 * i);
        if (active & ~available) return "exss_missing_asset";
        auto& view = all.presentations[p];
        view = entry;
        view.asset_masks = {active};
        if (entry.core_present) {
            view.core_asset += 8 * entry.core_substream;
            if (entry.core_substream > next.index || !(available & (1u << view.core_asset)))
                return "exss_missing_core_asset";
        }
    }
    all.header_bytes = base + next.header_bytes;
    all.byte_count = base + next.byte_count;
    return {};
}

enum class Scope { all_components, programme, chain };

// Type IV supplies one directory slot. Programme selection keeps up
// to four layers. Stateless callers leave both spans empty.
DtsAccessUnitResult inspect_au(Bytes bytes, bool at_end, Scope scope,
                               std::span<const DtsHdDeclaration> statics = {},
                               std::span<DtsHdDeclaration> declared = {},
                               dts::HdWrapper* wrapper = nullptr) noexcept {
    DtsAccessUnitResult unit;
    unit.status = DtsProbeStatus::frame_ready;
    if (bytes.size() < 4 || !possible_exss(bytes)) {
        const auto first = dts::probe_frame(bytes, at_end, wrapper);
        if (first.status != DtsProbeStatus::frame_ready)
            return {first.status, 0, first.required_bytes, 0, first.error};
        unit.core = first.frame;
        unit.consumed_bytes = first.consumed_bytes;
        auto tail = bytes.subspan(first.consumed_bytes);
        if (tail.empty() && at_end) return unit;
        const auto padding = dts::core_padding(first.consumed_bytes);
        if (padding && !tail.empty() && tail.front() == 0) {
            if (tail.size() < padding)
                return at_end ? invalid(first.consumed_bytes, "truncated_dts_alignment")
                              : DtsAccessUnitResult{DtsProbeStatus::need_more, 0, first.consumed_bytes + padding};
            if (!std::ranges::all_of(tail.first(padding), [](auto b) { return b == 0; }))
                return invalid(first.consumed_bytes, "invalid_dts_alignment");
            tail = tail.subspan(padding);
        } else if (!wrapper && !possible_exss(tail)) {
            return unit;
        } else if (tail.empty()) {
            return {DtsProbeStatus::need_more, 0, first.consumed_bytes + 1};
        } else if (padding) {
            return invalid(first.consumed_bytes, "unaligned_dts_exss");
        }
        if (first.frame.packing != DtsPacking::be16)
            return invalid(first.consumed_bytes, "unsupported_dts_hd_packing");
        unit.exss_offset = first.consumed_bytes + padding;
    }

    // The outer sizes and the next sync identify the chain before any
    // descriptor is read. Omitted layouts affect even the bit position
    // of the first component, so a speculative standalone parse is unsafe.
    auto offset = unit.exss_offset;
    for (unsigned index = 0; ; ++index) {
        // In a Type IV wrapper ExSS 0 ends exactly at the AU boundary,
        // after any separate Core and its DWORD alignment.
        const auto layer = dts::probe_frame(bytes.subspan(offset), false, wrapper, offset);
        if (layer.status == DtsProbeStatus::need_more) {
            if (at_end) return invalid(offset, "truncated_dts_exss");
            return {DtsProbeStatus::need_more, 0, offset + layer.required_bytes};
        }
        if (layer.status != DtsProbeStatus::frame_ready) return invalid(offset, layer.error);
        if (layer.frame.exss_index != index)
            return invalid(offset, index ? "invalid_dts_exss_order" : "expected_dts_exss_zero");

        const auto end = offset + layer.consumed_bytes;
        auto tail = bytes.subspan(end);
        // §7.5.1 allows the transport to supply DWORD alignment bytes.
        // Packed files can also store the substreams back-to-back.
        const auto gap = scope == Scope::chain && !tail.empty() && tail.front() == 0
            ? (4 - end % 4) % 4 : 0;
        if (gap) {
            if (tail.size() < gap)
                return at_end ? invalid(end, "truncated_dts_alignment")
                              : DtsAccessUnitResult{DtsProbeStatus::need_more, 0, end + gap};
            if (!std::ranges::all_of(tail.first(gap), [](auto b) { return b == 0; }))
                return invalid(end, "invalid_dts_alignment");
            tail = tail.subspan(gap);
        }
        const bool prefix = possible_exss(tail);
        if (prefix && tail.size() < 6 && !at_end) return {DtsProbeStatus::need_more, 0, end + gap + 6};
        const bool more = prefix && tail.size() >= 6 && (tail[5] >> 6);
        const bool inherit = !statics.empty() && (index || more || statics[index].declared);
        const auto directory = dts::parse_exss_directory(layer.frame, inherit ? &statics[index] : nullptr,
                                                         declared.empty() ? nullptr : &declared[index]);
        if (directory.status == DtsHdStatus::error) return invalid(offset, directory.error);
        // When the top layer disappears, the newly authoritative
        // directory must declare its programme. Track this role on each
        // completed AU, including when the static fields did not change.
        if (!more && directory.frame.inherited_static && statics[index].has_upper_layer)
            return invalid(offset, "unsupported_dts_exss_inherited_layout");
        if (!declared.empty()) {
            if (directory.frame.inherited_static) declared[index] = statics[index];
            declared[index].has_upper_layer = more;
        }
        if (!index) unit.hd = directory.frame;
        else if (const auto error = append_directory(unit, directory.frame, offset - unit.consumed_bytes); !error.empty())
            return invalid(offset, error);
        unit.consumed_bytes = end;
        if (!more) break;
        offset = end + gap;
        if (scope != Scope::chain) return invalid(offset, "unsupported_multiple_dts_exss");
    }

    // A one-asset substream can be inactive in a higher directory.
    // Wait for the complete AU before inspecting selected payloads.
    if (scope == Scope::all_components || !unit.hd.multiple_assets()) {
        const auto exss = bytes.subspan(unit.exss_offset, unit.hd.byte_count);
        for (auto& item : std::span(unit.hd.assets).first(unit.hd.asset_count))
            if (const auto error = dts::inspect_components(item, exss); !error.empty())
                return invalid(unit.exss_offset, error);
    }
    const auto& asset = unit.hd.assets[0];
    const auto& component = asset.components[0];
    const auto& presentation = unit.hd.presentations[0];
    // Table E-2, constructions 19..21. A multi-asset directory requires
    // presentation selection. Never substitute its first Core by position.
    if (!unit.has_core() && unit.hd.asset_count == 1 && unit.hd.presentation_count == 1 &&
        asset.index == 0 && (!unit.hd.static_fields || presentation.asset_masks[0] == 1) &&
        component.kind == DtsHdComponentKind::core) {
        if (asset.component_mask & 0x00f) return invalid(component.byte_offset, "conflicting_dts_core_location");
        if (component.sync_distance == 1) {
            const auto data = bytes.subspan(component.byte_offset, component.byte_count);
            if (const auto error = dts::read_embedded_core(data, unit.core); !error.empty())
                return invalid(component.byte_offset, error);
        }
    }
    if (unit.has_core() && unit.hd.static_fields &&
        unit.core.samples * unit.hd.reference_clock != unit.hd.duration_samples * unit.core.sample_rate)
        return invalid(unit.exss_offset, "dts_substream_duration_mismatch");
    return unit;
}

} // namespace

DtsAccessUnitResult inspect_dts_access_unit(Bytes bytes, bool at_end) noexcept {
    return inspect_au(bytes, at_end, Scope::all_components);
}

namespace dts {
DtsAccessUnitResult inspect_hd_transport(Bytes bytes, bool at_end, DtsHdDeclaration& declaration,
                                          HdWrapper* wrapper) noexcept {
    DtsHdDeclaration next{};
    auto unit = inspect_au(bytes, at_end, Scope::all_components, {&declaration, 1}, {&next, 1}, wrapper);
    if (unit.status == DtsProbeStatus::frame_ready && next.declared) declaration = next;
    return unit;
}

DtsAccessUnitResult inspect_programmes(Bytes bytes, bool at_end) noexcept {
    return inspect_au(bytes, at_end, Scope::programme);
}

DtsAccessUnitResult inspect_exss_chain(Bytes bytes, bool at_end) noexcept {
    return inspect_au(bytes, at_end, Scope::chain);
}

static DtsAccessUnitResult inspect_continuous(Bytes bytes, bool at_end, Scope scope, ExssStatics& statics) noexcept {
    std::array<DtsHdDeclaration, 4> declared{};
    auto unit = inspect_au(bytes, at_end, scope, statics.layers, declared);
    if (unit.status == DtsProbeStatus::frame_ready)
        for (unsigned i = 0; i < declared.size(); ++i)
            if (declared[i].declared) statics.layers[i] = declared[i];
    return unit;
}

DtsAccessUnitResult inspect_exss_chain(Bytes bytes, bool at_end, ExssStatics& statics) noexcept {
    return inspect_continuous(bytes, at_end, Scope::chain, statics);
}

// Static fields determine the dynamic descriptor layout even when a
// single programme needs no explicit selection. Only read commits them.
DtsAccessUnitResult ExssSelection::probe(Bytes bytes, bool at_end) const noexcept {
    return inspect_au(bytes, at_end, presentation ? Scope::chain : Scope::programme, statics.layers);
}

DtsAccessUnitResult ExssSelection::read(Bytes packet) noexcept {
    return inspect_continuous(packet, true, presentation ? Scope::chain : Scope::programme, statics);
}

std::string_view ExssSelection::apply(DtsAccessUnitResult& unit, Bytes au) noexcept {
    auto& hd = unit.hd;
    if (!presentation) {
        if (hd.requires_presentation())
            return "unsupported_dts_exss_selection_required";
        // Even a sole asset determines its own Core reference. Resolve it
        // exactly as programme zero so independent XLL and LBR assets do
        // not inherit a physically adjacent Core during buffering.
        if (!unit.has_hd()) return {};
    }
    const auto index = presentation.value_or(0);
    if (index >= hd.presentation_count) return "unsupported_dts_exss_presentation";
    // TS 102 114 Table 7-2. Each set bit names an asset ID. Two or
    // more active assets require mixing or replacement instructions.
    const auto mask = hd.static_fields ? hd.presentations[index].asset_masks[0] : 1u;
    if (!std::has_single_bit(mask)) return "unsupported_dts_exss_active_assets";
    const auto id = static_cast<unsigned>(std::countr_zero(mask));
    const bool changed = asset_id && *asset_id != id;
    // A segment boundary needs a fresh directory. A returning layer can
    // otherwise name a programme from before it left the chain. Core
    // and LBR also require synthesis history beyond the sync header.
    if (changed && (!standalone_xll || hd.inherited_static)) return "unsupported_dts_exss_asset_change";
    if (const auto error = select_asset(unit, au, id); !error.empty()) return error;
    if (presentation) {
        const auto& asset = unit.asset();
        if (changed && !independent_xll_start(asset)) return "unsupported_dts_exss_asset_change";
        standalone_xll = asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::xll);
        asset_id = id;
    }
    return {};
}

std::string_view ExssSelection::select_asset(DtsAccessUnitResult& unit, Bytes au, unsigned id) noexcept {
    auto& hd = unit.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const auto it = std::ranges::find(assets, id, &DtsHdAsset::index);
    // 7.5.3.2: a Core-only primary can precede an ExSS carrying only
    // supplemental assets. Its channel arrangement comes from the Core.
    if (!id && it == assets.end() && hd.mix_count && unit.has_core() && unit.exss_offset) {
        hd = {};
        return {};
    }
    if (it == assets.end()) return "unsupported_dts_exss_external_asset";

    if (hd.multiple_assets()) {
        const auto error = inspect_components(*it, au.subspan(unit.exss_offset));
        if (!error.empty()) return error;
    }
    const auto& component = it->components[0];
    if (component.kind == DtsHdComponentKind::core) {
        if (it->component_mask & 0xf) return "invalid_dts_exss_core_location";
        if (component.sync_distance != 1) {
            // The reader reassembles this asset. Its reference can never
            // come from the separate Core of another presentation.
            unit.core = {};
        } else if (!unit.core.in_exss) {
            const auto bytes = au.subspan(unit.exss_offset + component.byte_offset, component.byte_count);
            DtsFrame frame;
            if (const auto error = read_embedded_core(bytes, frame); !error.empty()) return error;
            if (hd.static_fields && frame.samples * hd.reference_clock != hd.duration_samples * frame.sample_rate)
                return "invalid_dts_exss_core_duration";
            unit.core = frame;
        }
    } else if (it->component_mask & 1) {
        if (!unit.has_core() || id != 0) return "unsupported_dts_exss_missing_core";
    } else {
        // An independent asset does not inherit another programme's Core.
        unit.core = {};
    }
    unit.asset_slot = static_cast<unsigned>(it - assets.begin());
    return {};
}

bool xll_requires_preroll(const DtsAccessUnitResult& part) noexcept {
    if (!part.has_core()) return false;
    const auto& asset = part.asset();
    if (part.core.sample_rate != asset.sample_rate) return true;
    const auto roles = asset.component_mask & 0x008 ? std::span<const SpeakerRole>(es_order)
                                                    : core_primary_order(part.core.audio_mode);
    return !roles.empty() && !matches_core(asset.channels, asset.channel_mask, roles, part.core.lfe != 0);
}

// DTS-HD static fields can be omitted on subsequent packets of the same stream.
std::string_view HdLayout::configure(const DtsHdFrame& frame, const DtsHdAsset& asset, bool mixing) noexcept {
    if (frame.static_fields) {
        if (!asset.one_to_one && !(mixing && xll_matrix_input(asset)))
            return "DTS-HD asset does not declare speaker feeds";
        *this = {frame.reference_clock, frame.duration_samples, asset.channels, asset.channel_mask,
                 asset.sample_rate, asset.pcm_bits};
    } else if (!clock) {
        return "missing initial DTS-HD static fields";
    }
    return {};
}

std::string_view configure_hd(const DtsAccessUnitResult& unit, HdLayout& hd, bool mixing) noexcept {
    if (unit.core.termination) return "unsupported DTS termination frame";
    if (unit.core.encoder_version > 7) return "unsupported DTS encoder revision";
    if (unit.core.audio_mode == 1) return "DTS dual mono needs programme selection";
    if (!unit.has_hd()) {
        hd = {};
        return {};
    }
    const auto& frame = unit.hd;
    const auto& asset = unit.asset();
    if (!unit.asset_slot) {
        if (frame.asset_count != 1 || frame.presentation_count != 1)
            return "expected one DTS-HD presentation and one asset in ExSS 0";
        if (asset.index != 0 || (frame.static_fields && frame.presentations[0].asset_masks[0] != 1))
            return "expected active DTS-HD asset 0";
    }
    if (const auto error = hd.configure(frame, asset, mixing); !error.empty()) return error;
    if (((asset.component_mask & 0x010) && !unit.core.in_exss) || asset.coding_mode == 3)
        return "unsupported DTS-HD embedded Core or auxiliary asset";
    if ((asset.component_mask & 0x001) && !unit.has_core())
        return "DTS-HD asset requires a Core substream";
    return {};
}

} // namespace dts
} // namespace ooa
