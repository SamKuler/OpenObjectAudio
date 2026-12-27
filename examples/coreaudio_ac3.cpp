// SPDX-License-Identifier: Apache-2.0
// Worker-thread example. The caller selects and negotiates the exclusive
// device and stream before this call. If cleanup_pending is set, keep the
// adapter alive and retry stop() before releasing the route or unloading.
#include <ooa/coreaudio.hpp>

#include <atomic>
#include <chrono>
#include <limits>
#include <optional>
#include <span>
#include <thread>

using ooa::hdmi::CoreAudioAc3;
using ooa::hdmi::CoreAudioOutput;
using Units = std::span<const std::span<const std::uint8_t>>;

struct NegotiatedRoute {
    std::uint32_t device, stream, format_id;
};

// The host supplies routes approved for this programme, in preference
// order. An empty result means no start was attempted. Once a start is
// attempted, handle its clock and cleanup before trying another route.
std::optional<CoreAudioOutput::Result> try_eac3_programme(CoreAudioOutput& output, ooa_transport* queue,
                                                         ooa::hdmi::Eac3Programme programme,
                                                         std::span<const NegotiatedRoute> routes) {
    using enum CoreAudioOutput::Probe::Result;
    for (const auto& [device, stream, id] : routes) {
        const auto check = output.probe(device, stream, queue, id, programme);
        if (check.result == busy) break;
        if (check.result == match_start) return output.start_programme(device, stream, queue, id, programme);
        if (check.result == match_resume) return output.resume_programme(device, stream, queue, id, programme);
    }
    return std::nullopt;
}

// Worker policy, in milliseconds. Allow extra time for the first callback
// and for the last scheduled frames to leave the device buffer.
struct SendTimeouts {
    std::uint32_t startup_ms{5000}, progress_ms{2000}, drain_ms{2000};
};

struct PollClock {
    static auto now() { return std::chrono::steady_clock::now(); }
    static void wait() { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
};

static CoreAudioOutput::Result send_units(auto& output, std::uint32_t transport, Units units,
                                             const std::atomic_bool& cancel, SendTimeouts limits,
                                             auto start, auto&& clock) {
    using State = CoreAudioOutput::State;
    ooa_transport_api_v1 api{};
    ooa_transport* handle{};
    if (ooa_transport_get_api(1, 5, sizeof(api), &api) != OOA_TRANSPORT_OK ||
        api.create(transport, &handle) != OOA_TRANSPORT_OK)
        return {{State::invalid_source}, std::nullopt};
    const std::unique_ptr<ooa_transport, decltype(api.destroy)> queue(handle, api.destroy);
    if (api.prepare_output(handle, 8) != OOA_TRANSPORT_OK) return {{State::invalid_source}, std::nullopt};

    bool finished = false;
    std::uint64_t published{};
    const auto fill = [&] {
        ooa_transport_result result{};
        while (!finished) {
            ooa_transport_status status;
            if (units.empty()) {
                status = api.finish(handle, &result);
                finished = status == OOA_TRANSPORT_OK;
            } else {
                const auto au = units.front();
                if (au.size() > std::numeric_limits<std::uint32_t>::max()) return false;
                status = api.push(handle, au.data(), static_cast<std::uint32_t>(au.size()), &result);
                if (status == OOA_TRANSPORT_OK) units = units.subspan(1);
            }
            if (status == OOA_TRANSPORT_OUTPUT_FULL) return true; // Retry the same AU or MAT tail.
            if (status != OOA_TRANSPORT_OK) return false;
            // HAL counts pairs of 16-bit words, even for eight-lane MAT.
            for (unsigned i = 0; i < result.burst_count; ++i)
                published += result.bursts[i].byte_count / 4;
        }
        return true;
    };

    if (!fill()) return {{State::invalid_source}, std::nullopt};
    if (cancel.load()) return {};
    const auto initial = start(handle);
    auto status = initial.status;
    if (status.state != State::running) return initial;
    auto last_progress = clock.now();
    while (status.state == State::running && !cancel.load()) {
        if (!fill()) {
            auto stopped = output.stop_with_clock();
            stopped.status.state = State::invalid_source;
            return stopped;
        }
        const auto submitted = status.submitted_frames;
        clock.wait();
        status = output.status();
        if (status.state != State::running || cancel.load()) break;
        const auto now = clock.now();
        if (status.submitted_frames != submitted) {
            last_progress = now;
            continue;
        }
        const bool draining = finished && submitted == published;
        const auto limit = !submitted ? limits.startup_ms
                                      : draining ? limits.drain_ms : limits.progress_ms;
        if (now - last_progress >= std::chrono::milliseconds(limit)) {
            // Stop quiesces the callback. Keep its final count and any
            // terminal state published between the last poll and stop.
            auto stopped = output.stop_with_clock();
            if (stopped.status.state == State::stopped) stopped.status.state = State::interrupted;
            return stopped;
        }
    }
    return output.stop_with_clock();
}

// Choose OOA_TRANSPORT_AC3 for AC-3 and E-AC-3, OOA_TRANSPORT_TRUEHD_MAT
// for TrueHD. Pass the negotiated stream's exact mFormatID.
CoreAudioOutput::Result send_iec_with_clock(CoreAudioOutput& output, std::uint32_t device,
                                               std::uint32_t stream, std::uint32_t transport,
                                               std::uint32_t format_id, Units units,
                                               const std::atomic_bool& cancel, SendTimeouts limits = {}) {
    return send_units(output, transport, units, cancel, limits, [&](ooa_transport* handle) {
        return output.start_with_clock(device, stream, handle, format_id);
    }, PollClock{});
}

CoreAudioOutput::Status send_iec(CoreAudioOutput& output, std::uint32_t device, std::uint32_t stream,
                                 std::uint32_t transport, std::uint32_t format_id, Units units,
                                 const std::atomic_bool& cancel, SendTimeouts limits) {
    return send_iec_with_clock(output, device, stream, transport, format_id, units, cancel, limits).status;
}

CoreAudioOutput::Status send_iec(CoreAudioOutput& output, std::uint32_t device, std::uint32_t stream,
                                 std::uint32_t transport, std::uint32_t format_id, Units units,
                                 const std::atomic_bool& cancel) {
    return send_iec(output, device, stream, transport, format_id, units, cancel, {});
}

CoreAudioAc3::Status send_ac3(CoreAudioAc3& output, std::uint32_t device, std::uint32_t stream,
                             Units units, const std::atomic_bool& cancel, SendTimeouts limits) {
    return send_units(output, OOA_TRANSPORT_AC3, units, cancel, limits, [&](ooa_transport* handle) {
        return output.start_with_clock(device, stream, handle);
    }, PollClock{}).status;
}

CoreAudioAc3::Status send_ac3(CoreAudioAc3& output, std::uint32_t device, std::uint32_t stream,
                             Units units, const std::atomic_bool& cancel) {
    return send_ac3(output, device, stream, units, cancel, {});
}
