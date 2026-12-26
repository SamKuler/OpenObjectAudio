// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace ooa {

enum class DtsFrameKind { core, exss };
enum class DtsPacking { be16, le16, be14, le14 };

struct DtsFrame {
    DtsFrameKind kind{};
    DtsPacking packing{};
    std::span<const std::uint8_t> bytes{}; // Borrowed input in wire order.
    std::size_t frame_bytes{}; // Physical size including packing, excluding inter-frame alignment.

    // Core substream, ETSI TS 102 114 §5.4.2.
    std::size_t core_bytes{}; // FSIZE + 1 before 14-bit packing.
    unsigned sample_rate{}, blocks{}, samples{}; // Core clock and coding window (32 samples/block).
    bool termination{};
    unsigned short_code{}; // Raw SHORT. Code 31 carries no deficit, including aligned flush frames.
    [[nodiscard]] unsigned padding_samples() const noexcept {
        return termination && short_code < 31 ? short_code + 1 : 0;
    }
    unsigned audio_mode{}, lfe{}, rate_code{}; // AMODE, LFF, RATE.
    unsigned encoder_version{}; // VERNUM. Values above 7 indicate an incompatible revision.
    bool extension_present{};
    unsigned extension_id{}; // EXT_AUDIO_ID, meaningful only when EXT_AUDIO is set.

    // Extension substream, ETSI TS 102 114 §7. No asset interpretation.
    unsigned exss_index{};
    bool large_header{};
    std::size_t header_bytes{}; // Includes sync and header CRC.

    // Set by AU inspection for a Core component inside ExSS. bytes still
    // points at the transmitted 0x02b09261 sync, unpack restores 0x7ffe8001.
    bool in_exss{};
};

enum class DtsProbeStatus { need_more, frame_ready, end, error };

struct DtsProbeResult {
    DtsProbeStatus status{};
    std::size_t consumed_bytes{}; // One physical frame on frame_ready, zero otherwise.
    std::size_t required_bytes{}; // Total prefix size to supply next on need_more.
    std::string_view error{};
    DtsFrame frame{}; // Valid only on frame_ready.
};

// Start at a syncword. Retain the prefix on need_more and resubmit with more bytes.
// At EOF an empty input returns end and an incomplete frame returns error.
// Checks framing fields only. Payload data, header CRCs and AU grouping are separate.
[[nodiscard]] DtsProbeResult probe_dts_frame(std::span<const std::uint8_t> bytes,
                                             bool at_end = false) noexcept;

// Convert a probed Core frame to core_bytes in MSB-first order. The destination
// must be separate from the input. Failure leaves the destination unchanged.
[[nodiscard]] bool unpack_dts_core(const DtsFrame& frame, std::span<std::uint8_t> output) noexcept;

} // namespace ooa
