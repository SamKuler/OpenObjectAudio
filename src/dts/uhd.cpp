// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_probe.hpp>
#include <ooa/dts_uhd_directory.hpp>

#include <algorithm>
#include <array>

#include "uhd_fields.hpp"

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Status = DtsProbeStatus;
using dts::variable;

// Tables 6-12 and 6-20. A full channel-based mix has one presentation,
// no dependencies, one metadata chunk on sync, and one audio chunk per frame.
std::string_view sync_fields(BitReader& bits, DtsUhdFrame& frame) noexcept {
    std::uint64_t base, periods, clock, rate_shift;
    if (!bits.read(2, base) || !bits.read(3, periods) || !bits.read(2, clock) ||
        !dts::read_time_code(bits, frame.time_code) || !bits.read(2, rate_shift))
        return "short_dts_uhd_ftoc";

    // Type 0x01 carries a single ACE frame (§9.4.1, Annex F.2.2). Only
    // 512 cycles x 2 with an unscaled 44.1 or 48 kHz clock gives that timing.
    if (base != 0 || periods != 1 || (clock != 1 && clock != 2) || rate_shift != 0)
        return "invalid_dts_uhd_ace_timing";
    frame.sample_rate = clock == 1 ? 44100 : 48000;

    const auto metadata = variable(bits, {6, 9, 12, 15});
    if (!metadata) return "short_dts_uhd_ftoc";
    if (*metadata == 0 || *metadata > 32767) return "invalid_dts_uhd_metadata_size";
    const auto id = variable(bits, {2, 4, 6, 8});
    if (!id) return "short_dts_uhd_ftoc";
    if (*id != 1) return "unsupported_dts_uhd_audio_chunk";
    frame.metadata_bytes = *metadata;
    return {};
}

DtsUhdProbeResult inspect(Bytes bytes, bool at_end, unsigned sample_rate) noexcept {
    const auto invalid = [](std::string_view error) {
        return DtsUhdProbeResult{Status::error, 0, 0, error};
    };
    const auto incomplete = [&](std::size_t required) {
        if (at_end) return invalid("truncated_dts_uhd_frame");
        return DtsUhdProbeResult{Status::need_more, 0, required};
    };
    if (at_end && bytes.empty()) return {Status::end};

    BitReader bits(bytes);
    const auto ftoc = dts::read_ftoc(bytes, bits, dts::UhdMix::full_channel, sample_rate != 0);
    if (ftoc.required) return incomplete(ftoc.required);
    if (!ftoc.error.empty()) return invalid(ftoc.error);
    DtsUhdFrame frame;
    frame.sync_frame = ftoc.sync;
    frame.ftoc_bytes = ftoc.size;
    if (frame.sync_frame) {
        if (auto error = sync_fields(bits, frame); !error.empty()) return invalid(error);
        if (sample_rate && sample_rate != frame.sample_rate)
            return invalid("dts_uhd_sample_rate_change");
    } else {
        frame.sample_rate = sample_rate;
    }

    const auto audio = variable(bits, {9, 11, 13, 16});
    if (!audio) return invalid("short_dts_uhd_ftoc");
    if (*audio == 0 || *audio > 65535) return invalid("invalid_dts_uhd_audio_size");
    // The ACE navigation may end exactly at the CRC. Check the XLL
    // smoothing flag only if there is space for it inside the FTOC.
    if (frame.sync_frame) {
        std::uint64_t smoothing;
        if (bits.read(1, smoothing) && smoothing) return invalid("unsupported_dts_uhd_pbr");
    }
    // §6.4.17 allows reserved and alignment bits before the end of the FTOC.
    frame.samples = 1024;
    frame.audio_chunk_id = 1;
    frame.audio_bytes = *audio;
    frame.frame_bytes = frame.ftoc_bytes + frame.metadata_bytes + frame.audio_bytes;
    if (bytes.size() < frame.frame_bytes) return incomplete(frame.frame_bytes);
    return {Status::frame_ready, frame.frame_bytes, 0, {}, frame};
}

} // namespace

DtsUhdProbeResult DtsUhdProbe::probe_frame(Bytes bytes, bool at_end) noexcept {
    const auto result = inspect(bytes, at_end, sample_rate_);
    if (result.status == Status::frame_ready) sample_rate_ = result.frame.sample_rate;
    else if (result.status != Status::need_more) reset();
    return result;
}

DtsUhdProbeResult probe_dts_uhd_frame(Bytes bytes, bool at_end) noexcept {
    return inspect(bytes, at_end, 0);
}

namespace {
constexpr std::array<std::uint8_t, 4> marker{0x40, 0x41, 0x1b, 0xf2};

// The prefix is a complete sync word or its partial match at a chunk edge.
DtsUhdSyncResult sync_candidate(Bytes bytes, bool at_end) {
    BitReader bits(bytes);
    const auto ftoc = dts::read_ftoc(bytes, bits, std::nullopt, false);
    if (ftoc.required && !at_end) return {Status::need_more, 0, ftoc.required};
    if (!ftoc.sync) return {Status::error};
    const bool full = ftoc.mix == dts::UhdMix::full_channel;
    const auto locate = [&](const auto& probe) -> DtsUhdSyncResult {
        if (probe.status != Status::frame_ready) return {probe.status, 0, probe.required_bytes};
        const auto& f = probe.frame;
        // ACE uses the unscaled base clock. The general mix can carry
        // multiple PCM samples per tick, even during PBR startup.
        DtsUhdSyncResult result{Status::frame_ready, 0, 0, f.frame_bytes, f.ftoc_bytes, full,
                                f.sample_rate, f.samples, f.sample_rate, f.samples, f.time_code};
        if constexpr (requires { f.clock_rate; }) {
            result.clock_rate = f.clock_rate;
            result.frame_duration = f.frame_duration;
        }
        return result;
    };
    return full ? locate(probe_dts_uhd_frame(bytes, at_end))
                : locate(DtsUhdDirectoryProbe{}.probe_frame(bytes, at_end));
}
} // namespace

DtsUhdSyncResult find_dts_uhd_sync(Bytes bytes, bool at_end) {
    return recover_dts_uhd_sync(bytes, 0, at_end);
}

DtsUhdSyncResult recover_dts_uhd_sync(Bytes bytes, std::size_t expected, bool at_end) {
    const auto size = bytes.size();
    if (expected > size) return {Status::error};
    if (expected) {
        const auto tail = bytes.subspan(expected);
        const auto word = tail.first(std::min(tail.size(), marker.size()));
        if (std::equal(word.begin(), word.end(), marker.begin())) {
            auto exact = sync_candidate(tail, at_end);
            if (exact.status == Status::frame_ready) {
                exact.offset = expected;
                return exact;
            }
            if (exact.status == Status::need_more) {
                // Keep the old payload until the preferred candidate is resolved.
                if (exact.required_bytes > SIZE_MAX - expected) return {Status::error};
                exact.required_bytes += expected;
                return exact;
            }
        }
    }
    while (bytes.size() >= marker.size()) {
        const auto match = std::search(bytes.begin(), bytes.end(), marker.begin(), marker.end());
        if (match == bytes.end()) {
            bytes = bytes.last(marker.size() - 1);
            break;
        }
        bytes = bytes.subspan(match - bytes.begin());
        auto candidate = sync_candidate(bytes, at_end);
        candidate.offset = size - bytes.size();
        if (candidate.status == Status::need_more ||
            (candidate.status == Status::frame_ready && candidate.offset + candidate.frame_bytes > expected))
            return candidate;
        // TS 103 491 §6.4.18. Skip only the non-overlapping marker. Even a
        // complete nested AU can hide the beginning of a crossing frame.
        bytes = bytes.subspan(marker.size());
    }
    if (at_end) return {Status::end, size};
    while (!std::equal(bytes.begin(), bytes.end(), marker.begin())) bytes = bytes.subspan(1);
    return {Status::need_more, size - bytes.size(), marker.size()};
}

} // namespace ooa
