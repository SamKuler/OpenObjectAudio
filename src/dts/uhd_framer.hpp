// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_directory.hpp>
#include <ooa/dts_uhd_probe.hpp>
#include "uhd_fields.hpp"
#include <utility>

namespace ooa::dts {

// A physical access unit, including the original PBR payload. Its duration
// is measured in base-clock ticks independently of the waveform sample rate.
struct UhdUnit {
    std::string_view error{};
    std::size_t consumed_bytes{};
    unsigned clock{}, ticks{}, sample_rate{};
    bool sync{}, full_channel{};
};

// The FTOC describes one XLL frame due now. The physical payload may
// also contain earlier or later audio with different boundaries.
struct UhdPbrDue {
    unsigned bytes{}, header_bytes{}, channel_sets{}, samples_per_band{}, max_segment_samples{};
};

// Positions are relative to the logical XLL frame, which can start in
// the previous PBR queue. A 0x42 chunk has two consecutive subheaders.
struct UhdSetClocks {
    struct Chunk { unsigned offset, end, sets; };
    std::vector<Chunk> chunks;
    std::size_t next{};
    unsigned rate{};
    std::string_view check(std::span<const std::uint8_t> queued,
                           std::span<const std::uint8_t> incoming) noexcept;
};

struct UhdExtent {
    std::string_view error{};
    std::size_t required{}, frame_bytes{};
    unsigned ticks{};

    // Use AU offsets so checks survive fragment boundaries and buffer growth.
    struct MetadataCrc { std::size_t offset, size; };
    std::vector<MetadataCrc> metadata{};
    std::size_t checked{}, verified_prefix{};
    // Physical PBR bytes can complete a previous XLL header before the
    // first new SYNCXLL signalled by this directory.
    std::size_t pbr_start{}, pbr_sync{}, xll_required{};
    std::size_t direct_xll{}; // Without smoothing, the common header follows the metadata.
    UhdPbrDue xll_due{};
    unsigned pbr_capacity{}, pbr_delay{};
    UhdSetClocks clocks{};
    std::size_t clock_start{};
    bool use_queue{};
    std::string_view check_headers(std::span<const std::uint8_t> bytes) noexcept;
};

class UhdFramer {
    std::optional<UhdMix> mix_;
    DtsUhdProbe ace_;
    DtsUhdDirectoryProbe general_;

public:
    // Probe only the directory. Its need_more result gives the physical
    // extent, including the transmitted PBR contribution. A header-only
    // frame can complete here, so keep prediction and buffer state private.
    UhdExtent inspect_extent(std::span<const std::uint8_t> bytes) const;
    std::string_view check_pbr_header(UhdExtent& extent, std::span<const std::uint8_t> bytes) const noexcept;
    std::string_view check_set_clocks(UhdExtent& extent, std::span<const std::uint8_t> bytes) const noexcept;

    UhdUnit probe(std::span<const std::uint8_t> bytes, bool end, UhdExtent* prefix = nullptr) {
        if (!mix_) {
            BitReader bits(bytes);
            const auto first = read_ftoc(bytes, bits, {}, false);
            if (!first.error.empty()) return {first.error};
            if (first.required) return end ? UhdUnit{"truncated_dts_uhd_frame"} : UhdUnit{};
            mix_ = first.mix;
        }
        if (*mix_ == UhdMix::full_channel) {
            const auto r = ace_.probe_frame(bytes, end);
            const auto& f = r.frame;
            return {r.error, r.consumed_bytes, f.sample_rate, f.samples, f.sample_rate, f.sync_frame, true};
        }
        UhdExtent transport;
        // Finish the same AU from the first unverified channel set.
        if (prefix) transport.clocks = std::move(prefix->clocks);
        const auto r = general_.inspect(bytes, end, &transport, prefix ? prefix->verified_prefix : 0);
        const auto& f = r.frame;
        return {r.error, r.consumed_bytes, f.clock_rate, f.frame_duration, f.sample_rate, f.sync_frame, false};
    }

    std::string_view finish() const {
        if (!mix_) return "empty DTS-UHD stream";
        if (general_.waiting_for_xll()) return "truncated_dts_uhd_initial_delay";
        return {};
    }
};

} // namespace ooa::dts
