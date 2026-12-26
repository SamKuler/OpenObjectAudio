// SPDX-License-Identifier: Apache-2.0
#include "iec61937_internal.hpp"
#include "dts_compatible.hpp"
#include "../backends/eac3_header.hpp"
#include "../dts/hd_layout.hpp"

#include <ooa/dts_probe.hpp>
#include <ooa/eac3_access_unit.hpp>
#include <ooa/emdf.hpp>
#include <ooa/oamd.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace ooa {
namespace {

// TS 102 366 E.2.8.2. Dependent locations replace matching primary channels
// and add the others. Only report a single, stable programme for the AU.
std::uint16_t programme_map(std::uint16_t primary, const std::array<std::uint16_t, 8>& dependents) {
    std::uint16_t dependent_map{};
    for (const auto map : dependents) {
        if (dependent_map & map) return 0;
        dependent_map |= map;
    }
    const auto map = static_cast<std::uint16_t>(primary | dependent_map);
    return eac3::mapped_channel_count(map) <= 16 ? map : 0;
}

// TS 103 420 §8. Use only the owner's length-delimited auxiliary field.
// Locating skip fields requires the audio block parser. Never scan the
// compressed audio for EMDF signatures or infer JOC from addbsi alone.
bool joc_auxiliary(std::span<const std::uint8_t> owner, const eac3::Header& header, unsigned map) {
    const auto aux = eac3::auxiliary_data(owner, header);
    if (!aux || !aux->bit_count) return false;
    const auto emdf = parse_emdf(owner, aux->start_bit, aux->bit_count);
    if (emdf.error != EmdfError::none || emdf.consumed_bits != aux->bit_count) return false;
    const EmdfPayload *oamd{}, *joc{};
    for (const auto& payload : emdf.container.payloads) {
        if (payload.id != 11 && payload.id != 14) continue;
        auto& selected = payload.id == 11 ? oamd : joc;
        if (selected) return false;
        selected = &payload;
    }
    if (!oamd || !joc || !joc->config.group_id || joc->config.group_id != oamd->config.group_id)
        return false;

    // Tables 47–48. The JOC header names five full-band inputs, or
    // seven with the rear pair or the front height pair. LFE bypasses it.
    constexpr unsigned expected[]{0xf800, 0xfa00, 0xf810, 0xf800, 0xf810};
    auto bits = BitReader::from_range(joc->data);
    std::uint64_t config{}, rows_minus_one{}, extension{};
    if (!bits->read(3, config) || config >= std::size(expected) || expected[config] != (map & ~1u) ||
        !bits->read(6, rows_minus_one) || rows_minus_one >= 16 || !bits->read(3, extension) || extension ||
        bits->remaining_bits() < 18 + rows_minus_one + 1) return false;
    const auto metadata = OamdDecoder{}.decode(oamd->data);
    const auto& slots = metadata.frame.program.slots;
    if (metadata.error != OamdError::none || slots.size() != header.type_a_complexity ||
        slots.size() != rows_minus_one + 1 + (map & 1)) return false;
    unsigned lfe{};
    for (const auto& slot : slots) {
        if (const auto* bed = std::get_if<OamdBedSlot>(&slot)) {
            if (bed->speaker == OamdSpeaker::lfe2) return false;
            if (bed->speaker == OamdSpeaker::lfe) ++lfe;
        }
    }
    return lfe == (map & 1);
}

std::string_view access_unit_error(Eac3Error error) {
    switch (error) {
    case Eac3Error::truncated_header:
    case Eac3Error::truncated_frame: return "truncated AC-3 or E-AC-3 syncframe";
    case Eac3Error::invalid_block_count: return "expected six audio blocks per substream";
    case Eac3Error::invalid_substream_order: return "invalid E-AC-3 substream order";
    case Eac3Error::inconsistent_substream_configuration: return "inconsistent E-AC-3 substreams";
    default: return "invalid AC-3 or E-AC-3 syncframe header";
    }
}

} // namespace

Iec61937Result pack_iec61937_ac3(std::span<const std::uint8_t> access_unit) {
    const auto au = inspect_eac3_access_unit(access_unit);
    if (au.error != Eac3Error::none)
        return {access_unit_error(au.error), au.byte_offset};
    if (au.info.sample_rate_hz < 32000)
        return {"reduced-rate AC-3 and E-AC-3 are unsupported"};
    constexpr std::uint16_t enhanced_frames = 6144;
    if (access_unit.size() > enhanced_frames * 4 - detail::iec61937_overhead)
        return {"E-AC-3 access unit exceeds burst capacity"};

    // Inspecting an AU establishes all frame boundaries, but allows varying
    // block counts and a legacy AC-3 primary with dependent E-AC-3 frames.
    Eac3SyncframeReader reader(access_unit);
    std::vector<std::uint8_t> normalized;
    std::optional<unsigned> bsmod;
    std::uint8_t blocks{};
    std::uint16_t primary{};
    std::array<std::uint16_t, 8> dependents{};
    bool known_layout = au.info.independent_substreams == 1;
    bool dual_mono{};
    bool type_a = known_layout && au.info.time_groups == 1 &&
                  au.info.programmes[0].stream_type == Eac3StreamType::independent;
    std::span<const std::uint8_t> owner;
    eac3::Header bsi;
    while (reader.position() < access_unit.size()) {
        const auto parsed = reader.next();
        const auto& header = parsed.frame.header;
        const auto offset = parsed.byte_offset;
        auto frame = parsed.frame.bytes;
        if (header.byte_order == Eac3ByteOrder::word_swapped) {
            if (normalized.empty()) normalized.assign(access_unit.begin(), access_unit.end());
            auto words = std::span(normalized).subspan(offset, frame.size());
            for (std::size_t i = 0; i < words.size(); i += 2)
                std::swap(words[i], words[i + 1]);
            frame = words;
        }
        if (header.stream_type == Eac3StreamType::ac3_core) {
            if (au.info.syncframe_count != 1)
                return {"AC-3 requires one standalone syncframe", header.frame_bytes};
            const auto pc = static_cast<std::uint16_t>(1 | ((frame[5] & 7) << 8));
            return {{}, 0, detail::pack_iec61937_be(frame, header.sample_rate_hz, 2, 1536,
                                                   pc, static_cast<std::uint16_t>(frame.size() * 8)),
                    header.sample_rate_hz, header.channel_count(), header.audio_blocks};
        }
        if (!eac3::parse_header(frame, bsi))
            return {"invalid E-AC-3 bitstream information", offset};
        if (reader.position() == access_unit.size()) {
            owner = frame;
            type_a = type_a && bsi.type_a_complexity && bsi.type_a_complexity <= 16 && eac3::valid_crc(frame);
        } else {
            type_a = type_a && !bsi.eac3_extension_type_a && eac3::valid_crc(frame);
        }
        if (header.stream_type == Eac3StreamType::dependent) {
            auto& map = dependents[header.substream_id];
            if ((map && map != bsi.channel_map) ||
                (bsi.acmod == 0 && (!bsi.channel_map_present || au.info.dependent_substreams > 1)))
                known_layout = false;
            map = bsi.channel_map;
            continue;
        }
        if (header.substream_id != 0) continue;
        primary = bsi.channel_map;
        dual_mono = bsi.acmod == 0;
        if (dual_mono && au.info.dependent_substreams) known_layout = false;
        if (blocks && blocks != header.audio_blocks)
            return {"varying E-AC-3 syncframe block count", offset};
        blocks = header.audio_blocks;
        // IEC 61937-3 §5.3.3 requires a conversion boundary on the first short frame.
        if (!offset && !bsi.conversion_sync)
            return {"E-AC-3 burst starts without convsync or blkid", offset};
        if (bsi.bsmod) {
            if (bsmod && *bsmod != *bsi.bsmod) return {"conflicting E-AC-3 bsmod in one burst", offset};
            bsmod = bsi.bsmod;
        }
    }
    if (!normalized.empty()) access_unit = normalized;
    const auto pc = static_cast<std::uint16_t>(21 | (bsmod.value_or(0) << 8));
    const auto map = known_layout ? programme_map(primary, dependents) : std::uint16_t{};
    return {{}, 0, detail::pack_iec61937_be(access_unit, au.info.sample_rate_hz * 4, 2,
                                           enhanced_frames, pc, static_cast<std::uint16_t>(access_unit.size())),
            au.info.sample_rate_hz, static_cast<unsigned>(eac3::mapped_channel_count(map)), blocks,
            type_a, type_a && map && joc_auxiliary(owner, bsi, map), dual_mono ? std::uint16_t{} : map};
}

namespace {
Iec61937Result core_burst(const DtsFrame& frame) {
    if (frame.termination) return {"DTS termination frames are unsupported"};

    // IEC 61937-5 Table 1. The normal core coding window sets the period.
    std::uint16_t pc{};
    switch (frame.samples) {
    case 512: pc = 11; break;
    case 1024: pc = 12; break;
    case 2048: pc = 13; break;
    default: return {"DTS core period is outside IEC 61937 types I, II and III"};
    }
    if (frame.core_bytes > frame.samples * 4 - detail::iec61937_overhead)
        return {"DTS core frame exceeds burst capacity"};
    auto input = frame.bytes;
    std::vector<std::uint8_t> normalized;
    if (frame.in_exss || frame.packing != DtsPacking::be16) {
        normalized.resize(frame.core_bytes);
        if (!unpack_dts_core(frame, normalized)) return {"invalid DTS core packing"};
        input = normalized;
    }
    Iec61937Result result;
    result.burst = detail::pack_iec61937_be(input, frame.sample_rate, 2,
                                            static_cast<std::uint16_t>(frame.samples), pc,
                                            static_cast<std::uint16_t>(frame.core_bytes * 8));
    // ETSI TS 102 114 Tables 5-4 and 5-11. XCH and XXCH extend the
    // layout at the Core rate. AMODE 16..63 are user-defined.
    if (!frame.extension_present || frame.extension_id == 0 || frame.extension_id == 6)
        result.source_rate_hz = frame.sample_rate;
    if (!frame.extension_present) {
        constexpr unsigned channels[]{1, 2, 2, 2, 2, 3, 3, 4, 4, 5, 6, 6, 6, 7, 8, 8};
        if (frame.audio_mode < std::size(channels))
            result.source_channels = channels[frame.audio_mode] + (frame.lfe != 0);
    }
    return result;
}
} // namespace

Iec61937Result pack_iec61937_dts_core(std::span<const std::uint8_t> input) {
    const auto parsed = probe_dts_frame(input, true);
    if (parsed.status == DtsProbeStatus::error) return {parsed.error};
    if (parsed.status != DtsProbeStatus::frame_ready || parsed.frame.kind != DtsFrameKind::core)
        return {"expected a DTS core frame"};
    if (parsed.consumed_bytes != input.size())
        return {"trailing bytes after DTS core frame", parsed.consumed_bytes};
    return core_burst(parsed.frame);
}

Iec61937Result iec::CompatibleCore::push(std::span<const std::uint8_t> input) {
    // The decoders' presentation path reads the same chain, so a programme
    // number names the same compatible Core in every entry point.
    auto unit = dts::inspect_exss_chain(input, true, statics);
    if (!unit.error.empty()) return {unit.error, unit.byte_offset};
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != input.size())
        return {"expected one DTS access unit", unit.consumed_bytes};
    if (unit.has_hd()) {
        // TS 102 114 §7.5.2. Even a mixed programme designates one
        // backward-compatible asset. Its physical slot may change per AU.
        // The highest directory defines the programmes. Its Core link and
        // active mask already use logical IDs, 8 * substream + asset.
        const auto& hd = unit.hd;
        if (presentation >= hd.presentation_count) return {"DTS presentation unavailable", unit.exss_offset};
        const auto& p = hd.presentations[presentation];
        // A lone ExSS 0 still has local IDs. A link to a missing
        // substream must never select the same local ID in ExSS 0.
        if (!p.core_present || p.core_asset / 8 != p.core_substream ||
            (hd.static_fields && !(p.asset_masks[0] & (1u << p.core_asset))))
            return {"DTS presentation has no available compatible Core", unit.exss_offset};
        if (auto error = dts::ExssSelection::select_asset(unit, input, p.core_asset); !error.empty()) {
            const auto assets = std::span(hd.assets).first(hd.asset_count);
            const auto asset = std::ranges::find(assets, p.core_asset, &DtsHdAsset::index);
            return {error, unit.exss_offset + (asset == assets.end() ? 0 : asset->byte_offset)};
        }
        if (!unit.has_core() && !(unit.asset().component_mask & static_cast<unsigned>(DtsHdComponentKind::core)))
            return {"missing compatible DTS Core component", unit.exss_offset};
    } else if (presentation) {
        return {"standalone Core has one presentation"};
    }
    if (const auto error = span.push(unit, input); !error.empty())
        return {error, unit.exss_offset + unit.asset().components[0].byte_offset};
    if (span.pending()) return {};
    return core_burst(unit.core);
}

Iec61937Result pack_iec61937_dts_compatible(std::span<const std::uint8_t> input, unsigned index) {
    iec::CompatibleCore packer{index};
    auto result = packer.push(input);
    if (result.error.empty() && packer.span.pending()) return {"incomplete DTS Core frame", input.size()};
    return result;
}

} // namespace ooa
