// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_probe.hpp>

#include <array>
#include <memory>
#include <optional>
#include <vector>

namespace ooa {

namespace dts { class UhdFramer; struct UhdExtent; struct UhdPbrDue; }

struct DtsUhdMetadataChunk {
    std::span<const std::uint8_t> bytes{}; // Starts at the chunk ID, excludes any verified CRC.
    bool crc_present{};
};

struct DtsUhdAudioChunk {
    unsigned index{}; // Logical identifier used by the object metadata.
    unsigned id{};    // Payload type, including IDs inherited in predictive frames.
    std::span<const std::uint8_t> bytes{};
};

struct DtsUhdPresentation {
    bool selectable{};
    // Bit k addresses lower wire index k, excluding this presentation.
    std::uint32_t dependencies{}, explicit_lists{};
    // Indexed by dependent presentation. Bits refer to object packing
    // order in that presentation's metadata for the current frame.
    std::array<std::uint32_t, 32> object_masks{};
};

struct DtsUhdPbr {
    bool sync_present{};
    unsigned sync_offset_bytes{}, initial_delay_frames{}; // Only when sync_present.
    unsigned buffer_bytes{}; // Capacity, zero until the first XLL sync.
    unsigned payload_bytes{}, buffered_bytes{}; // Physical contribution and retained bytes after this AU.
    bool muted{};
};

struct DtsUhdDirectory {
    bool sync_frame{}, interactive_limits{};
    std::size_t frame_bytes{}, ftoc_bytes{};
    unsigned clock_rate{}, frame_duration{}; // Hz and cycles per metadata frame.
    unsigned sample_rate{}, samples{};       // Hz and samples over the same interval.
    std::optional<std::uint64_t> time_code{}; // Raw 36-bit value when transmitted in this frame.
    std::vector<DtsUhdPresentation> presentations; // Wire order, including nonselectable entries.
    // Metadata and ordinary audio borrow the input. A smoothed AU owns
    // its recovered audio across probe advances, copies and resets.
    // During initial delay only the audio indices and IDs are available.
    std::vector<DtsUhdMetadataChunk> metadata;
    std::vector<DtsUhdAudioChunk> audio;
    std::optional<DtsUhdPbr> pbr{};
    std::shared_ptr<const std::vector<std::uint8_t>> recovered_audio{};
};

struct DtsUhdDirectoryResult {
    DtsProbeStatus status{};
    std::size_t consumed_bytes{}; // One complete frame on frame_ready.
    std::size_t required_bytes{}; // Total prefix to resubmit on need_more.
    std::string_view error{};
    DtsUhdDirectory frame{}; // Valid only on frame_ready.
};

// DTS-UHD 2.x, general mix, 1–32 presentations. PBR supports XLL.
// Supply consecutive frames at known boundaries. The FTOC and any metadata
// CRCs are checked here. Payload interpretation belongs to the chunk decoders.
// After reset, end or error, resume with a sync frame.
class DtsUhdDirectoryProbe {
public:
    [[nodiscard]] DtsUhdDirectoryResult probe_frame(std::span<const std::uint8_t> bytes,
                                                    bool at_end = false);
    [[nodiscard]] bool waiting_for_xll() const noexcept { return pbr_ && !pbr_->playing; }
    void reset() noexcept { *this = {}; }

private:
    friend class dts::UhdFramer;
    DtsUhdDirectoryResult inspect(std::span<const std::uint8_t>, bool at_end,
                                  dts::UhdExtent* extent, std::size_t verified_prefix = 0);

    struct PbrBuffer {
        std::vector<std::uint8_t> bytes;
        std::size_t partial{}; // First incomplete XLL header or frame.
        unsigned capacity{}, delay{};
        bool playing{};
        std::string_view supply(DtsUhdDirectory&, std::span<const std::uint8_t> payload,
                                const dts::UhdPbrDue& logical);
    };
    std::optional<PbrBuffer> pbr_;
    bool interactive_limits_{};
    unsigned clock_rate_{}, frame_duration_{}, sample_rate_{};
    std::vector<DtsUhdPresentation> presentations_;
    std::array<std::optional<std::uint8_t>, 256> audio_ids_{};
};

} // namespace ooa
