// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_directory.hpp>
#include <ooa/dts_uhd_probe.hpp>
#include "uhd_fields.hpp"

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
    unsigned bytes{}, header_bytes{}, channel_sets{}, samples_per_band{};
};

struct UhdExtent {
    std::string_view error{};
    std::size_t required{}, frame_bytes{};
    unsigned ticks{};

    // Use AU offsets so checks survive fragment boundaries and buffer growth.
    struct MetadataCrc { std::size_t offset, size; };
    std::vector<MetadataCrc> metadata{};
    std::size_t checked{};
    // Physical PBR bytes can complete a previous XLL header before the
    // first new SYNCXLL signalled by this directory.
    std::size_t pbr_start{}, pbr_sync{}, xll_required{};
    UhdPbrDue pbr_due{};
    unsigned pbr_capacity{}, pbr_delay{};
    bool valid_metadata(std::span<const std::uint8_t> bytes) noexcept;
    std::size_t verified_prefix() const noexcept {
        if (!checked) return 0;
        const auto [offset, size] = metadata[checked - 1];
        return offset + size;
    }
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

    UhdUnit probe(std::span<const std::uint8_t> bytes, bool end, const UhdExtent* prefix = nullptr) {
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
        const auto r = general_.inspect(bytes, end, nullptr, prefix ? prefix->verified_prefix() : 0);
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
