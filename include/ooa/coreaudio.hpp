// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/coreaudio_ac3.hpp>

#include <optional>

namespace ooa::hdmi {

// Evidence from transport ABI 1.9. The format ID is negotiated separately.
struct Eac3Programme {
    std::uint16_t channel_map{}; // Nonzero effective E-AC-3 map, TS 102 366 Table E.1.4.
    bool joc_aux{};              // Require presence (true) or absence (false) of JOC_AUX.
};

// macOS HDMI/DisplayPort. The host owns exclusive access and negotiates
// both sides of the stream. Keep all public calls on one control thread.
class CoreAudioOutput {
public:
    using State = CoreAudioAc3::State;
    using Status = CoreAudioAc3::Status;
    using Clock = CoreAudioAc3::Clock;
    using Result = CoreAudioAc3::Result;

    struct Probe {
        enum class Result { unavailable, busy, invalid_source, match_start, match_resume };
        Result result{};
        std::int32_t os_status{}; // First HAL property error, if any.
    };

    // Check the queue head and the current exclusive route without
    // registering listeners or starting I/O. Supply a programme to check
    // E-AC-3 metadata and allow a verified resume boundary on this output.
    // The selected start/resume call checks the route again.
    [[nodiscard]] Probe probe(std::uint32_t device_id, std::uint32_t stream_id,
                              ooa_transport* queue, std::uint32_t format_id,
                              std::optional<Eac3Programme> programme = std::nullopt) const;

    // Pass the exact negotiated AudioFormatID. AC-3 (cac3) is documented.
    // E-AC-3 (cec3, cc+3, cd+3) and TrueHD MAT 1.0 (mtct, mtc+) are
    // experimental. The adapter never selects or substitutes a format ID.
    // Preload a fresh transport ABI 1.5 queue and lend it until stop().
    // Status clocks use two-word HAL frames, including for MAT (768 kHz).
    [[nodiscard]] Status start(std::uint32_t device_id, std::uint32_t stream_id,
                               ooa_transport* queue, std::uint32_t format_id) {
        return output_.start_route(device_id, stream_id, queue, format_id);
    }
    // Also capture the clock if callbacks finish the run during start.
    [[nodiscard]] Result start_with_clock(std::uint32_t device_id, std::uint32_t stream_id,
                                          ooa_transport* queue, std::uint32_t format_id) {
        return output_.begin(device_id, stream_id, queue, format_id);
    }
    // E-AC-3 only. Drain the current programme when either field changes,
    // leaving the first period of the next programme in the queue.
    [[nodiscard]] Result start_programme(std::uint32_t device_id, std::uint32_t stream_id,
                                         ooa_transport* queue, std::uint32_t format_id,
                                         Eac3Programme programme) {
        return output_.open(device_id, stream_id, queue, format_id, &programme, false);
    }
    // After stop_with_clock confirms all submitted periods, revalidate the
    // same queue head and the newly negotiated route. Keep the queue alive
    // and its cursor unchanged between stop and resume.
    [[nodiscard]] Result resume_programme(std::uint32_t device_id, std::uint32_t stream_id,
                                          ooa_transport* queue, std::uint32_t format_id,
                                          Eac3Programme programme) {
        return output_.open(device_id, stream_id, queue, format_id, &programme, true);
    }
    // Poll on the control thread. A running-state notification triggers a HAL query.
    [[nodiscard]] Status status() const noexcept { return output_.status(); }

    // Retain the adapter and its code and retry while cleanup_pending.
    [[nodiscard]] Status stop() noexcept { return output_.stop(); }
    [[nodiscard]] Result stop_with_clock() noexcept { return output_.stop_with_clock(); }

private:
    CoreAudioAc3 output_;
};

} // namespace ooa::hdmi
