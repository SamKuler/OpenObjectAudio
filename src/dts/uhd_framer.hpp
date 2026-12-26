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

class UhdFramer {
    std::optional<UhdMix> mix_;
    DtsUhdProbe ace_;
    DtsUhdDirectoryProbe general_;

public:
    UhdFtoc inspect_ftoc(std::span<const std::uint8_t> bytes) const noexcept {
        BitReader bits(bytes);
        return read_ftoc(bytes, bits, mix_, mix_.has_value());
    }

    UhdUnit probe(std::span<const std::uint8_t> bytes, bool end) {
        if (!mix_) {
            const auto first = inspect_ftoc(bytes);
            if (!first.error.empty()) return {first.error};
            if (first.required) return end ? UhdUnit{"truncated_dts_uhd_frame"} : UhdUnit{};
            mix_ = first.mix;
        }
        if (*mix_ == UhdMix::full_channel) {
            const auto r = ace_.probe_frame(bytes, end);
            const auto& f = r.frame;
            return {r.error, r.consumed_bytes, f.sample_rate, f.samples, f.sample_rate, f.sync_frame, true};
        }
        const auto r = general_.probe_frame(bytes, end);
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
