// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_probe.hpp>

#include <optional>

namespace ooa {

// DTS-UHD elementary frames using the full channel-based mix and one ACE chunk.
// The FTOC describes the payload. Metadata contents and ACE audio remain opaque.
struct DtsUhdFrame {
    bool sync_frame{}; // Only sync frames carry and verify an FTOC CRC.
    std::size_t frame_bytes{}, ftoc_bytes{}, metadata_bytes{}, audio_bytes{};
    unsigned sample_rate{}, samples{}, audio_chunk_id{};
    std::optional<std::uint64_t> time_code{}; // Raw FTOC field, present only on explicit updates.
};

struct DtsUhdProbeResult {
    DtsProbeStatus status{};
    std::size_t consumed_bytes{}; // One complete frame on frame_ready, zero otherwise.
    std::size_t required_bytes{}; // Total prefix size to resubmit on need_more.
    std::string_view error{};
    DtsUhdFrame frame{}; // Valid only on frame_ready.
};

// Supply successive frames of one elementary stream at known frame boundaries.
// Retain the prefix on need_more. After reset, error or end, start with a sync frame.
class DtsUhdProbe {
public:
    [[nodiscard]] DtsUhdProbeResult probe_frame(std::span<const std::uint8_t> bytes,
                                                bool at_end = false) noexcept;
    void reset() noexcept { sample_rate_ = 0; }

private:
    unsigned sample_rate_{};
};

// Inspect a standalone sync frame. Use DtsUhdProbe for predictive frames.
[[nodiscard]] DtsUhdProbeResult probe_dts_uhd_frame(std::span<const std::uint8_t> bytes,
                                                    bool at_end = false) noexcept;

// Search an unaligned raw window after losing frame boundaries. On need_more,
// discard offset bytes and grow the retained suffix to required_bytes. A ready
// frame is a framing result only. Recreate decoder history separately.
struct DtsUhdSyncResult {
    DtsProbeStatus status{};
    std::size_t offset{}, required_bytes{}, frame_bytes{}, ftoc_bytes{};
    bool full_channel{};
    unsigned sample_rate{}, samples{};
    unsigned clock_rate{}, frame_duration{};
    std::optional<std::uint64_t> time_code{};
};

[[nodiscard]] DtsUhdSyncResult find_dts_uhd_sync(std::span<const std::uint8_t> bytes,
                                                 bool at_end = false);

// After a loss, include the preceding payload. Prefer a sync at expected_offset,
// then a frame spanning it, then the next sync. On need_more keep the suffix
// at offset and reduce expected_offset by offset, clamping to zero.
[[nodiscard]] DtsUhdSyncResult recover_dts_uhd_sync(std::span<const std::uint8_t> bytes,
                                                    std::size_t expected_offset, bool at_end = false);

} // namespace ooa
