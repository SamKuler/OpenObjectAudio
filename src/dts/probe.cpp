// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_probe.hpp>
#include "core_span.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;
constexpr std::size_t core_prefix_size = 14;
constexpr std::size_t min_exss_header = 17;

DtsProbeResult invalid(std::string_view reason) noexcept {
    return {DtsProbeStatus::error, 0, 0, reason};
}

DtsProbeResult incomplete(bool at_end, std::size_t required, std::string_view reason) noexcept {
    if (at_end) return invalid(reason);
    return {DtsProbeStatus::need_more, 0, required};
}

// TS 102 114 V1.2.1 §5.3. Each packed word carries 14 low bits. Round up to
// whole transport words even when the final one contains a partial payload.
std::size_t wire_size(DtsPacking packing, std::size_t count) noexcept {
    switch (packing) {
    case DtsPacking::be16: return count;
    case DtsPacking::le16: return 2 * ((count + 1) / 2);
    case DtsPacking::be14:
    case DtsPacking::le14: return 2 * ((8 * count + 13) / 14);
    }
    return 0;
}

void unpack(DtsPacking packing, Bytes bytes, std::span<std::uint8_t> output) noexcept {
    if (packing == DtsPacking::be16) {
        std::copy_n(bytes.begin(), output.size(), output.begin());
        return;
    }
    const unsigned low = packing == DtsPacking::be14 ? 1 : 0;
    const unsigned width = packing == DtsPacking::le16 ? 16 : 14;
    unsigned pending{}, bits{};
    std::size_t offset{};
    for (auto& byte : output) {
        if (bits < 8) {
            const auto word = (unsigned{bytes[offset + (1 - low)]} << 8) | bytes[offset + low];
            pending = (pending << width) | (word & ((1U << width) - 1));
            bits += width;
            offset += 2;
        }
        bits -= 8;
        byte = static_cast<std::uint8_t>(pending >> bits);
    }
}

// TS 102 114 V1.6.1 §5.4.2, Tables 5-1 through 5-16. Fourteen logical
// bytes cover VERNUM even with the optional 16-bit HCRC before FILTS.
std::string_view core_header(DtsFrame& frame, Bytes bytes) noexcept {
    constexpr std::array<unsigned, 16> rates{
        0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0, 12000, 24000, 48000, 0, 0};
    std::array<std::uint8_t, core_prefix_size> h{};
    unpack(frame.packing, bytes, h);
    // The first two 14-bit words account for only 28 of the 32 sync bits.
    if ((frame.packing == DtsPacking::be14 || frame.packing == DtsPacking::le14) && h[3] != 1)
        return "invalid_dts_sync";

    frame.termination = (h[4] & 0x80) == 0;
    frame.short_code = (h[4] >> 2) & 31;
    const bool crc = (h[4] & 2) != 0;
    frame.blocks = (((h[4] & 1U) << 6) | (h[5] >> 2)) + 1;
    frame.samples = frame.blocks * 32;
    frame.core_bytes = (((h[5] & 3U) << 12) | (unsigned{h[6]} << 4) | (h[7] >> 4)) + 1;
    frame.audio_mode = ((h[7] & 15U) << 2) | (h[8] >> 6);
    frame.sample_rate = rates[(h[8] >> 2) & 15];
    frame.rate_code = ((h[8] & 3U) << 3) | (h[9] >> 5);
    frame.extension_id = h[10] >> 5;
    frame.extension_present = (h[10] & 16) != 0;
    frame.lfe = (h[10] >> 1) & 3;
    frame.encoder_version = (h[crc ? 13 : 11] >> 3) & 15;

    // libdcaenc marks its final full window FTYPE=0 with the normal SHORT
    // code. Keep the termination flag and require a normal window for 31.
    const bool normal_window = frame.short_code == 31;
    if (!frame.termination && !normal_window) return "invalid_dts_short";
    if (frame.blocks < 6 || (normal_window && !std::has_single_bit(frame.blocks)))
        return "invalid_dts_blocks";
    if (frame.core_bytes < 96) return "invalid_dts_size";
    if (!frame.sample_rate) return "invalid_dts_sample_rate";
    if (frame.rate_code > 24 && frame.rate_code != 29) return "invalid_dts_rate";
    if (h[9] & 16) return "invalid_dts_fixed_bit";
    if (frame.lfe == 3) return "invalid_dts_lfe";

    frame.frame_bytes = wire_size(frame.packing, frame.core_bytes);
    return {};
}

// TS 102 114 V1.6.1 §7.5.2, Table 7-2. The lengths occupy 24 or 32 bits
// between the 3-bit index/size selector and the static-fields flag.
std::string_view exss_header(DtsFrame& frame, Bytes bytes) noexcept {
    std::uint64_t lengths = bytes[5] & 31;
    for (std::size_t i = 6; i < bytes.size(); ++i)
        lengths = (lengths << 8) | bytes[i];
    lengths >>= 5;
    const unsigned width = frame.large_header ? 20 : 16;
    frame.header_bytes = static_cast<std::size_t>(lengths >> width) + 1;
    frame.frame_bytes = static_cast<std::size_t>(lengths & ((1U << width) - 1)) + 1;
    // One asset at minimum: static flag, size, descriptor (at least four
    // bytes), backward-compatible Core flag, byte alignment and CRC16.
    if (frame.header_bytes < (frame.large_header ? 19U : min_exss_header) ||
        frame.header_bytes >= frame.frame_bytes)
        return "invalid_dts_exss_size";
    return {};
}

} // namespace

dts::CorePairFlags dts::core_pair_flags(const DtsFrame& frame) noexcept {
    // Table 5-1. The normal probe stops at VERNUM. With HCRC the
    // two matrix flags occupy the following byte.
    std::array<std::uint8_t, 15> header;
    unpack(frame.packing, frame.bytes, header);
    const auto flags = header[header[4] & 2 ? 14 : 12];
    return {(flags & 0x20) != 0, (flags & 0x10) != 0};
}

std::string_view dts::read_embedded_core(Bytes component, DtsFrame& frame) noexcept {
    if (component.size() < core_prefix_size) return "truncated_dts_core_header";
    if (const auto error = core_header(frame, component); !error.empty()) return error;
    // A complete component or the concatenated fragments of one Core.
    if (frame.frame_bytes != component.size()) return "dts_exss_core_size_mismatch";
    frame.bytes = component;
    frame.in_exss = true;
    return {};
}

std::string_view dts::CoreSpan::push(DtsAccessUnitResult& part, Bytes au) {
    const auto& asset = part.asset();
    const auto& component = asset.components[0];
    if (component.kind != DtsHdComponentKind::core) {
        if (pending()) return "interrupted_dts_exss_core";
        layout_ = {};
        return {};
    }
    if (pending()) {
        if (component.sync_present) return "early_dts_exss_core_sync";
        if (id_ != asset.index || components_ != asset.component_mask)
            return "changed_dts_exss_core_asset";
    } else {
        if (!component.sync_present) return "unsupported_dts_exss_core_fragment";
        distance_ = component.sync_distance;
        id_ = asset.index;
        components_ = asset.component_mask;
        data_.clear();
    }
    if (part.hd.static_fields) {
        const HdLayout here{part.hd.reference_clock, part.hd.duration_samples, asset.channels,
                            asset.channel_mask, asset.sample_rate, asset.pcm_bits};
        if (pending() && (here != layout_ || mapped_ != asset.one_to_one))
            return "changed_dts_exss_core_layout";
        layout_ = here;
        mapped_ = asset.one_to_one;
    }
    // A single synchronized component has already been checked in place.
    if (distance_ == 1) return {};
    if (!layout_.clock) return "missing_dts_exss_core_clock";

    // FSIZE is 14 bits, excluding the implicit last byte. Append exactly
    // the declared component, even if the Core header itself was split.
    const auto piece = au.subspan(part.exss_offset + component.byte_offset, component.byte_count);
    if (piece.size() > 16384 - data_.size()) return "dts_exss_core_size_mismatch";
    data_.insert(data_.end(), piece.begin(), piece.end());
    const bool last = count_ + 1 == distance_;
    if (data_.size() >= core_prefix_size) {
        DtsFrame frame;
        if (const auto error = core_header(frame, data_); !error.empty()) return error;
        if (std::uint64_t{frame.samples} * layout_.clock !=
            std::uint64_t{layout_.duration} * distance_ * frame.sample_rate)
            return "invalid_dts_exss_core_duration";
        if (data_.size() > frame.frame_bytes || (!last && data_.size() == frame.frame_bytes))
            return "dts_exss_core_size_mismatch";
        if (last) {
            if (data_.size() != frame.frame_bytes) return "truncated_dts_exss_core";
            frame.bytes = data_;
            frame.in_exss = true;
            part.core = frame;
            count_ = 0;
            return {};
        }
    } else if (last) return "truncated_dts_core_header";
    ++count_;
    return {};
}

DtsProbeResult dts::probe_frame(Bytes bytes, bool at_end, HdWrapper* wrapper, std::size_t offset) noexcept {
    if (at_end && bytes.empty()) return {DtsProbeStatus::end};
    if (bytes.size() < 4) return incomplete(at_end, 4, "truncated_dts_sync");

    DtsFrame frame;
    std::uint32_t sync{};
    for (auto byte : bytes.first(4)) sync = (sync << 8) | byte;
    switch (sync) {
    case 0x7ffe8001: frame.packing = DtsPacking::be16; break;
    case 0xfe7f0180: frame.packing = DtsPacking::le16; break;
    case 0x1fffe800: frame.packing = DtsPacking::be14; break;
    case 0xff1f00e8: frame.packing = DtsPacking::le14; break;
    case 0x64582025: frame.kind = DtsFrameKind::exss; break;
    default: return invalid("invalid_dts_sync");
    }
    if (frame.kind == DtsFrameKind::exss) {
        if (bytes.size() < 6) return incomplete(at_end, 6, "truncated_dts_exss_header");
        frame.exss_index = bytes[5] >> 6;
        frame.large_header = (bytes[5] & 32) != 0;
        if (wrapper && frame.exss_index) return invalid("expected_dts_exss_zero");
        const auto size = frame.large_header ? 10U : 9U;
        if (bytes.size() < size) return incomplete(at_end, size, "truncated_dts_exss_header");
        if (auto error = exss_header(frame, bytes.first(size)); !error.empty())
            return invalid(error);
        if (wrapper && offset + frame.frame_bytes != wrapper->au_bytes)
            return invalid("DTS-HD ExSS length disagrees with wrapper");
        if (wrapper && bytes.size() < frame.frame_bytes) {
            wrapper->exss = frame;
            wrapper->exss.bytes = bytes;
        }
    } else {
        if (wrapper && offset) return invalid("expected_exss");
        if (wrapper && frame.packing != DtsPacking::be16) return invalid("unsupported_dts_hd_packing");
        const auto size = wire_size(frame.packing, core_prefix_size);
        if (bytes.size() < size) return incomplete(at_end, size, "truncated_dts_core_header");
        if (auto error = core_header(frame, bytes); !error.empty())
            return invalid(error);
        if (wrapper) {
            // A complete ExSS needs its header and at least one payload byte.
            const auto aligned = frame.frame_bytes + core_padding(frame.frame_bytes);
            if (aligned + min_exss_header >= wrapper->au_bytes) return invalid("missing DTS-HD ExSS");
            wrapper->core = frame;
        }
    }
    if (bytes.size() < frame.frame_bytes)
        return incomplete(at_end, frame.frame_bytes, "truncated_dts_frame");
    frame.bytes = bytes.first(frame.frame_bytes);
    return {DtsProbeStatus::frame_ready, frame.frame_bytes, 0, {}, frame};
}

DtsProbeResult probe_dts_frame(Bytes bytes, bool at_end) noexcept {
    return dts::probe_frame(bytes, at_end, nullptr);
}

bool unpack_dts_core(const DtsFrame& frame, std::span<std::uint8_t> output) noexcept {
    if (frame.kind != DtsFrameKind::core || frame.core_bytes < 96 || frame.core_bytes > 16384 ||
        output.size() < frame.core_bytes)
        return false;
    const auto size = wire_size(frame.packing, frame.core_bytes);
    if (!size || frame.bytes.size() != size)
        return false;
    unpack(frame.packing, frame.bytes, output.first(frame.core_bytes));
    if (frame.in_exss) {
        // TS 102 114 §7.4.1. Restore only the destination copy.
        constexpr std::uint8_t sync[]{0x7f, 0xfe, 0x80, 0x01};
        std::ranges::copy(sync, output.begin());
    }
    return true;
}

} // namespace ooa
