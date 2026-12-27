// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/transport.h>

#include <cstdint>
#include <memory>

namespace ooa::wasapi {

// Windows exclusive IEC 61937 output. Use one COM-initialized host worker
// for all calls including destruction. There is no internal playback thread.
class Output {
public:
    struct Settings {
        // The host identifies the decoded presentation and keeps it fixed.
        std::uint32_t content_rate_hz{}, speaker_mask{}, average_bytes_per_sec{};
        std::uint32_t requested_frames{}; // Carrier frames. Zero requests the first IEC period.
        std::uint64_t total_frames{};     // Exact carrier length if known, or zero for streaming.
    };

    enum class State {
        stopped, running, drained, busy, invalid_source, unsupported_format,
        unavailable, interrupted, timeout, underrun, discontinuity, incomplete_packet
    };

    struct Status {
        State state{State::stopped};
        std::int32_t hresult{}; // First failed system operation, including Stop.
        std::uint32_t carrier_rate_hz{}, buffer_frames{}, trailing_frames{};
        std::uint64_t submitted_frames{}; // Successful full releases, including prefill.
        // An early stop samples the frozen device clock if still valid.
        // Cap position / frequency at the submitted duration.
        std::uint64_t clock_frequency{}, clock_position{}, qpc_100ns{};
    };

    // standard selects the default descriptor for the queued IEC stream.
    // MAT versions are independent WASAPI requests for the same TrueHD
    // payload. The two explicit DD+ modes use transport 1.9 for playback.
    // Both require a stable E-AC-3 map matching the speaker mask.
    // ddplus_atmos requires JOC_AUX evidence on each period. ddplus
    // stops at the first such period. standard sends both as ordinary DD+.
    enum class Subformat { standard, ddplus_atmos, mat_1_0, mat_2_0, mat_2_1, ddplus };

    struct Probe {
        enum class Result { unavailable, busy, invalid_source, invalid_request, unsupported, supported };
        Result result{};
        std::int32_t hresult{}; // With supported, a failure refers to GetDevicePeriod.
        std::int64_t minimum_period_100ns{}; // Available on supported with hresult == 0.
    };

    Output();
    ~Output();
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    // Query a selected endpoint from a fresh, preloaded queue or a boundary
    // retained for resume_programme(). Skip stream initialization and keep
    // the queue and boundary intact. Buffer sizing and total_frames apply
    // to playback only. A running Output returns busy.
    [[nodiscard]] Probe probe(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings,
                              Subformat format = Subformat::standard);

    // Preload a fresh transport 1.5 queue with enough data for one buffer.
    // Negotiation only peeks. Prefill consumes data even if Start fails.
    // Only this adapter may read until stop or a terminal return. busy
    // leaves an active run intact.
    [[nodiscard]] Status start(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings);

    // Request one descriptor without conversion or fallback. The host
    // checks sink support independently, including JOC and TrueHD.
    // start() uses standard (ordinary DD+ or MAT 1.0 for TrueHD).
    [[nodiscard]] Status start_with_subformat(const wchar_t* endpoint_id, ooa_transport* queue,
                                              Settings settings, Subformat format);

    // Renegotiate at a drained IEC boundary after a successful Stop.
    // A failed clock reread can leave this boundary intact. Use probe()
    // to check. Keep the same live queue under exclusive consumption,
    // without a reset or another reader. Release that claim with stop().
    // The new run's submitted frames, device clock and optional total
    // start at zero. Returns invalid_source without a matching boundary.
    [[nodiscard]] Status resume_programme(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings);
    [[nodiscard]] Status resume_programme_with_subformat(const wchar_t* endpoint_id, ooa_transport* queue,
                                                        Settings settings, Subformat format);

    // A short prefill or failure of the first ReleaseBuffer or Start can
    // leave an unplayed prefix. Retry with the original settings and subtype
    // on a selected endpoint, whose actual buffer size may differ.
    // Keep the same queue under exclusive consumption without resetting it.
    // Returns invalid_source if no prefill is retained. stop() discards it.
    [[nodiscard]] bool can_retry_start() const noexcept;
    [[nodiscard]] Status retry_start(const wchar_t* endpoint_id, ooa_transport* queue);

    // Query the descriptor of the unplayed packet, even if the queue
    // now starts another programme or has ended. Preserve the packet.
    [[nodiscard]] Probe probe_retry_start(const wchar_t* endpoint_id, ooa_transport* queue);

    // Override only the requested carrier frames for this attempt. Zero
    // requests the retained programme's first IEC period. The original
    // settings still apply to retry_start() if this attempt also fails.
    [[nodiscard]] Status retry_start_with_frames(const wchar_t* endpoint_id, ooa_transport* queue,
                                                std::uint32_t requested_frames);

    // Service one event, or drain the last packet. A temporary GetBuffer
    // failure can defer submission to the next event. Supply a positive,
    // finite timeout shared by event wait and drain. To continue the
    // same programme after failure, reopen from a fresh AU boundary.
    [[nodiscard]] Status pump(std::uint32_t timeout_ms = 2000) noexcept;
    [[nodiscard]] Status stop() noexcept;

private:
    struct Run;
    std::unique_ptr<Run> run_;
};

} // namespace ooa::wasapi
