// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include "crc.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace ooa::dts {

// ETSI TS 103 491 V1.2.1 §5.2.3.1. Prefixes 0, 10, 110, 111 select
// widths. With the default flag each preceding range adds its capacity.
// The REM mask uses the width alone (Table 7-36).
inline std::optional<unsigned> variable(BitReader& bits, std::array<unsigned, 4> widths,
                                        bool add_offset = true) noexcept {
    std::uint64_t offset = 0;
    unsigned tier = 0;
    std::uint64_t value;
    while (tier < 3) {
        if (!bits.read(1, value)) return {};
        if (!value) break;
        if (add_offset) offset += std::uint64_t{1} << widths[tier];
        ++tier;
    }
    // An explicit object mask can use a full 32-bit final tier.
    if (!bits.read(widths[tier], value) || offset + value > UINT32_MAX) return {};
    return static_cast<unsigned>(offset + value);
}

// TS 103 491 §6.4.6.7. Zero is a transmitted timestamp, distinct from
// an absent field. Keep the decoder clock separate from PCM frame indices.
inline bool read_time_code(BitReader& bits, std::optional<std::uint64_t>& code) noexcept {
    std::uint64_t updated;
    if (!bits.read(1, updated)) return false;
    return !updated || bits.read(36, code.emplace());
}

// §6.3. The presentation index, not chunk position, identifies the
// prediction history. Leave the cursor on the object count.
inline std::string_view object_header(BitReader& bits, unsigned& index) noexcept {
    std::uint64_t id;
    if (!bits.read(8, id)) return "short_dts_uhd_object_metadata";
    if (id != 1) return "unsupported_dts_uhd_metadata_chunk";
    const auto ap = variable(bits, {0, 2, 4, 4});
    if (!ap) return "short_dts_uhd_object_metadata";
    index = *ap;
    return {};
}

// The basic renderer can own a different range of XLL inputs for
// the same object. A zero count means its binding is unavailable.
struct BasicWaveforms {
    unsigned id{}, chunk{}, first{}, count{};
};

// Tables 6-6/7. The ID list can be inspected without interpreting the
// renderer-dependent payload. Empty IDs denote an omitted predictive chunk.
struct ObjectChunk {
    BitReader body{{}};
    std::array<std::uint8_t, 256> ids{};
    unsigned count{};
    bool directory_only{};

    std::span<const std::uint8_t> packed() const { return std::span(ids).first(count); }

    std::string_view unpack(BitReader bits) noexcept {
        const auto size = variable(bits, {3, 4, 6, 8});
        if (!size) return "short_dts_uhd_object_metadata";
        if (*size >= ids.size()) return "invalid_dts_uhd_object_count";
        count = *size + 1;
        for (unsigned i = 0; i < count; ++i) {
            std::uint64_t wide, id;
            if (!bits.read(1, wide) || !bits.read(wide ? 8 : 4, id))
                return "short_dts_uhd_object_metadata";
            ids[i] = static_cast<std::uint8_t>(id);
        }
        body = bits;
        return {};
    }
};

enum class UhdMix { full_channel, general };

struct UhdFtoc {
    bool sync{};
    std::size_t size{}, required{};
    std::string_view error{};
    UhdMix mix{};
};

// §6.4.3–6.4.6. Bound all subsequent reads to the declared FTOC, excluding
// its CRC. Only full-channel predictive frames omit the checksum.
inline UhdFtoc read_ftoc(std::span<const std::uint8_t> bytes, BitReader& bits,
                         std::optional<UhdMix> mix, bool initialized) noexcept {
    std::uint64_t word;
    if (!bits.read(32, word)) return {.required = 4};
    const bool sync = word == 0x40411bf2;
    if (!sync && word != 0x71c442e8) return {.error = "invalid_dts_uhd_sync"};
    if (!sync && (!initialized || !mix)) return {.error = "dts_uhd_sync_required"};

    const auto length = variable(bits, {5, 8, 10, 12});
    if (!length) return {.required = 6}; // The length code fits in 15 bits.
    const auto size = *length + 1;
    if (bytes.size() < size) return {.required = size};
    const bool crc = sync || mix == UhdMix::general;
    const auto overhead = bits.position() + (crc ? 16 : 0);
    if (size * 8 < overhead || !bits.limit(size * 8 - overhead))
        return {.error = "short_dts_uhd_ftoc"};
    if (crc && !valid_crc(bytes.first(size))) return {.error = "dts_uhd_ftoc_crc"};
    if (sync) {
        std::uint64_t full;
        if (!bits.read(1, full)) return {.error = "short_dts_uhd_ftoc"};
        const auto declared = full ? UhdMix::full_channel : UhdMix::general;
        if (mix && declared != *mix) return {.error = "unsupported_dts_uhd_mix"};
        mix = declared;
    }
    return {.sync = sync, .size = size, .mix = *mix};
}

} // namespace ooa::dts
