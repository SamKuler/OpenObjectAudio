// SPDX-License-Identifier: Apache-2.0
#include "iec61937_internal.hpp"
#include "dts_compatible.hpp"
#include "../dts/hd_layout.hpp"

#include <ooa/bit_reader.hpp>
#include <ooa/dts_probe.hpp>
#include <ooa/eac3_access_unit.hpp>

#include <algorithm>
#include <optional>
#include <utility>

namespace ooa {
namespace {

bool skip_optional(BitReader& bits, unsigned width) {
    std::uint64_t present{};
    return bits.read(1, present) && (!present || bits.skip(width));
}

// ETSI TS 102 366 E.1.2.2. The mixing fields precede bsmod and convsync.
bool skip_mix_metadata(BitReader& bits, const Eac3SyncframeHeader& header) {
    const auto mode = header.audio_coding_mode;
    if (mode > 2 && !bits.skip(2)) return false;
    if (mode > 2 && (mode & 1) && !bits.skip(6)) return false;
    if ((mode & 4) && !bits.skip(6)) return false;
    if (header.lfe_on && !skip_optional(bits, 5)) return false;
    if (header.stream_type != Eac3StreamType::independent) return true;

    if (!skip_optional(bits, 6) || (mode == 0 && !skip_optional(bits, 6))
        || !skip_optional(bits, 6)) return false;
    std::uint64_t mixdef{};
    if (!bits.read(2, mixdef)) return false;
    if (mixdef == 1 && !bits.skip(5)) return false;
    if (mixdef == 2 && !bits.skip(12)) return false;
    if (mixdef == 3) {
        std::uint64_t length{};
        if (!bits.read(5, length) || !bits.skip(8 * (length + 2))) return false;
    }
    if (mode < 2 && !skip_optional(bits, 14)) return false;
    if (mode == 0 && !skip_optional(bits, 14)) return false;
    std::uint64_t frame_mix{};
    if (!bits.read(1, frame_mix)) return false;
    if (!frame_mix) return true;
    if (header.audio_blocks == 1) return bits.skip(5);
    for (unsigned block = 0; block < header.audio_blocks; ++block)
        if (!skip_optional(bits, 5)) return false;
    return true;
}

// Read the transport fields of independent substream zero. The trailing CRC
// and any following syncframes are outside the BSI reader's bounds.
std::string_view read_primary_bsi(std::span<const std::uint8_t> frame,
                                  const Eac3SyncframeHeader& header, bool first,
                                  std::optional<unsigned>& bsmod) {
    constexpr std::string_view truncated = "truncated E-AC-3 transport metadata";
    BitReader bits(frame.first(frame.size() - 2));
    const auto mode = header.audio_coding_mode;
    if (!bits.skip(50) || !skip_optional(bits, 8)) return truncated; // Through dialnorm and compr.
    if (mode == 0 && (!bits.skip(5) || !skip_optional(bits, 8))) return truncated;
    std::uint64_t present{};
    if (!bits.read(1, present) || (present && !skip_mix_metadata(bits, header))) return truncated;
    if (!bits.read(1, present)) return truncated;
    if (present) {
        std::uint64_t value{};
        if (!bits.read(3, value)) return truncated;
        if (bsmod && *bsmod != value) return "conflicting E-AC-3 bsmod in one burst";
        bsmod = static_cast<unsigned>(value);
    }
    if (!first || header.audio_blocks == 6) return {};
    if (present) {
        if (!bits.skip(2) || (mode == 2 && !bits.skip(4)) || (mode >= 6 && !bits.skip(2)))
            return truncated;
        if (!skip_optional(bits, 8) || (mode == 0 && !skip_optional(bits, 8)) || !bits.skip(1))
            return truncated;
    }
    // IEC 61937-3 §5.3.3 requires convsync (type 0) or blkid (type 2)
    // at the start of a burst assembled from short syncframes.
    std::uint64_t sync{};
    if (!bits.read(1, sync)) return truncated;
    if (!sync) return "E-AC-3 burst starts without convsync or blkid";
    return {};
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
    std::uint32_t source_channels{};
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
        // ETSI TS 102 366, acmod. Each time group repeats the same
        // configuration. Dependent streams may add or replace channels.
        if (!offset && au.info.independent_substreams == 1 && !au.info.dependent_substreams) {
            constexpr unsigned channels[]{2, 1, 2, 3, 3, 4, 4, 5};
            source_channels = channels[header.audio_coding_mode] + header.lfe_on;
        }
        if (header.stream_type == Eac3StreamType::ac3_core) {
            if (au.info.syncframe_count != 1)
                return {"AC-3 requires one standalone syncframe", header.frame_bytes};
            const auto pc = static_cast<std::uint16_t>(1 | ((frame[5] & 7) << 8));
            return {{}, 0, detail::pack_iec61937_be(frame, header.sample_rate_hz, 2, 1536,
                                                   pc, static_cast<std::uint16_t>(frame.size() * 8)),
                    header.sample_rate_hz, source_channels, header.audio_blocks};
        }
        if (header.stream_type == Eac3StreamType::dependent || header.substream_id != 0) continue;
        if (blocks && blocks != header.audio_blocks)
            return {"varying E-AC-3 syncframe block count", offset};
        blocks = header.audio_blocks;
        const auto error = read_primary_bsi(frame, header, offset == 0, bsmod);
        if (!error.empty()) return {error, offset};
    }
    if (!normalized.empty()) access_unit = normalized;
    const auto pc = static_cast<std::uint16_t>(21 | (bsmod.value_or(0) << 8));
    return {{}, 0, detail::pack_iec61937_be(access_unit, au.info.sample_rate_hz * 4, 2,
                                           enhanced_frames, pc, static_cast<std::uint16_t>(access_unit.size())),
            au.info.sample_rate_hz, source_channels, blocks};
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
        if (!p.core_present || (hd.static_fields && !(p.asset_masks[0] & (1u << p.core_asset))))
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
