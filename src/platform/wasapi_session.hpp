// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "transport_period.hpp"
#include "wasapi_format.hpp"

#include <ooa/wasapi.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <compare>
#include <cstring>
#include <new>
#include <optional>
#include <tuple>
#include <utility>

namespace ooa::wasapi {

// Compare device ticks and submitted carrier frames without rounding either
// clock to seconds. Only fractional seconds need rescaling. Splitting the
// frequency at the 32-bit carrier rate keeps both products within 64 bits.
inline std::strong_ordering clock_order(const Output::Status& s) noexcept {
    const auto rate = s.carrier_rate_hz;
    const auto frequency = s.clock_frequency;
    if (auto seconds = s.clock_position / frequency <=> s.submitted_frames / rate; seconds != 0)
        return seconds;
    const auto frames = s.submitted_frames % rate;
    const auto fraction = frames * (frequency % rate);
    const auto ticks = frames * (frequency / rate) + fraction / rate;
    if (auto order = s.clock_position % frequency <=> ticks; order != 0) return order;
    return fraction % rate ? std::strong_ordering::less : std::strong_ordering::equal;
}

// The same negotiation and packet lifecycle runs against the Windows
// client and the in-memory endpoint used by the platform-neutral tests.
template<class Endpoint, class Clock = std::chrono::steady_clock>
class Session {
    using State = Output::State;
    using Status = Output::Status;
    using Probe = Output::Probe;
    using Subformat = Output::Subformat;
    using Snapshot = ooa_transport_period_info;
    Endpoint& device_;
    Status status_{};
    ooa_transport* queue_{};
    ooa_transport_api_v1 api_{};
    Subformat format_{};
    std::unique_ptr<std::uint8_t[]> packet_;
    std::uint32_t stride_{}, bytes_{}, period_bytes_left_{};
    std::uint32_t content_rate_{}, content_channels_{};
    std::uint16_t eac3_map_{}; // Only explicit DD+ modes bind programme locations.
    std::uint64_t origin_{}, total_{};
    bool retry_packet_{};
    typename Clock::time_point last_progress_{};

    static ooa_transport_status peek(const ooa_transport_api_v1& api, ooa_transport* queue, Snapshot& out) noexcept {
        if (api.abi_minor >= 9) return api.peek_output_info(queue, &out);
        return api.peek_output(queue, &out.period);
    }

    static bool matches_declaration(Subformat format, const Snapshot& head) noexcept {
        const bool joc = head.flags & OOA_TRANSPORT_EAC3_JOC_AUX;
        if (format == Subformat::ddplus_atmos) return joc;
        if (format == Subformat::ddplus) return !joc;
        return true;
    }

    // A drained queue can be temporarily empty. Bind the first period
    // published at this exact frame before opening a replacement endpoint.
    struct Boundary {
        std::uintptr_t source{};
        std::uint64_t frame{};
        std::optional<Snapshot> head;
    } boundary_;

    // Before Start succeeds the endpoint has played nothing. The first
    // packet can span several IEC periods already consumed from the queue.
    struct Prefill {
        std::uintptr_t source{};
        Snapshot head{};
        Output::Settings settings;
        Subformat format{};
        std::unique_ptr<std::uint8_t[]> data;
        std::uint32_t size{}, period_left{}, offset{};

        bool belongs_to(ooa_transport* queue) const noexcept {
            return data && source == reinterpret_cast<std::uintptr_t>(queue);
        }
    } prefill_;

    enum class FinalClock { sample, use_last, skip };

    struct ClockResult {
        State state;
        std::int32_t error{};
        FinalClock at_stop{FinalClock::use_last};
    };

    // S_FALSE supplies a valid position and QPC pair. Keep it before the
    // optional precision retry, including when Stop has frozen the clock.
    ClockResult read_clock(typename Clock::time_point pump_start = {},
                           std::chrono::milliseconds timeout = {}) noexcept {
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            std::uint64_t position{}, qpc{};
            const auto hr = device_.position(position, qpc);
            if (hr < 0) return {Endpoint::failure(hr), hr};
            const auto previous = status_.clock_position;
            const bool monotonic = position >= previous && qpc >= status_.qpc_100ns;
            if (monotonic) {
                status_.clock_position = position;
                status_.qpc_100ns = qpc;
            }
            if (timeout.count()) {
                // Each observation can renew the stall limit, never the
                // pump deadline. A late sample is still useful for recovery.
                const auto now = Clock::now();
                // A regression at the deadline still retires the clock.
                if (now - pump_start >= timeout || now - last_progress_ >= timeout)
                    return {State::timeout, 0, monotonic ? FinalClock::sample : FinalClock::skip};
                if (monotonic && position > previous) last_progress_ = now;
            }
            if (!monotonic) return {State::discontinuity, 0, FinalClock::skip};
            if (hr != 1) break;
        }
        return {State::running, 0};
    }

    bool programme_changed(const Snapshot& head) const noexcept {
        const auto& period = head.period;
        return !matches_declaration(format_, head) ||
               (eac3_map_ && head.eac3_channel_map != eac3_map_) ||
               (period.source_rate_hz && period.source_rate_hz != content_rate_) ||
               (period.source_channels && period.source_channels != content_channels_);
    }

    // A pending packet, partial tail or unplayed prefill advances the queue
    // beyond the submitted frames. None can establish a playback boundary.
    Boundary next_programme(std::optional<Snapshot> head = {}) const noexcept {
        const auto frame = origin_ + status_.submitted_frames;
        if (head && head->period.first_carrier_frame != frame) return {};
        return {reinterpret_cast<std::uintptr_t>(queue_), frame, head};
    }

    bool matches_boundary(ooa_transport* queue, const Snapshot& first) noexcept {
        if (boundary_.source != reinterpret_cast<std::uintptr_t>(queue) ||
            boundary_.frame != first.period.first_carrier_frame) return false;
        if (!boundary_.head) {
            if (!programme_changed(first)) return false;
            boundary_.head = first;
            return true;
        }
        const auto key = [](const ooa_transport_period& p) {
            return std::tie(p.carrier_rate_hz, p.source_rate_hz, p.source_channels,
                            p.carrier_channels, p.carrier_frames, p.pc, p.pd);
        };
        const auto& head = *boundary_.head;
        return head.flags == first.flags && head.eac3_channel_map == first.eac3_channel_map &&
               key(head.period) == key(first.period);
    }

    // Recheck the queue at the confirmed end without reading another frame.
    State capture_end(Boundary& change) const noexcept {
        Snapshot head{};
        const auto rc = peek(api_, queue_, head);
        if (rc == OOA_TRANSPORT_END) return State::drained;
        if (rc == OOA_TRANSPORT_NEED_INPUT) {
            change = next_programme();
            return State::underrun;
        }
        if (rc != OOA_TRANSPORT_OK || !programme_changed(head)) return State::invalid_source;
        change = next_programme(head);
        return State::discontinuity;
    }

    Status close(State result, std::int32_t error = 0, FinalClock clock = FinalClock::sample) noexcept {
        if (status_.state == State::running) {
            prefill_ = {};
            const auto stop_error = device_.stop();
            auto cleanup = stop_error;
            // A failed packet can leave previously released frames playing.
            // Stop freezes their position while the original clock is valid.
            if (!stop_error && result != State::interrupted && clock == FinalClock::sample) {
                const auto frozen = read_clock();
                cleanup = frozen.error;
                if (result == State::stopped) {
                    // Explicit stop releases the queue even at a programme boundary.
                    if (!cleanup && (frozen.state == State::discontinuity || clock_order(status_) > 0))
                        result = State::discontinuity;
                } else clock = frozen.at_stop;
            }
            // The last valid position may already cover the programme
            // when GetPosition fails on a precision retry or after Stop.
            if (!stop_error && clock == FinalClock::use_last && clock_order(status_) >= 0 &&
                (!total_ || status_.submitted_frames == total_))
                capture_end(boundary_);
            if (cleanup && !error) {
                error = cleanup;
                if (result == State::drained || result == State::stopped) result = Endpoint::failure(error);
            }
        }
        device_.close();
        status_.state = result;
        status_.hresult = error;
        queue_ = nullptr;
        packet_.reset();
        return status_;
    }

    Status failed(std::int32_t hr) noexcept { return close(Endpoint::failure(hr), hr); }

    State prepare(bool late = false, Boundary* change = nullptr) noexcept {
        if (retry_packet_) return late ? State::discontinuity : State::running;
        const auto sent = status_.submitted_frames;
        std::uint32_t filled{};
        // A replacement endpoint can split the unplayed packet or request
        // additional data. Only the suffix advances the transport cursor.
        if (prefill_.data) {
            if (late) return State::discontinuity;
            filled = std::min(bytes_, prefill_.size - prefill_.offset);
            std::memcpy(packet_.get(), prefill_.data.get() + prefill_.offset, filled);
            prefill_.offset += filled;
            if (prefill_.offset == prefill_.size) prefill_ = {};
        }
        while (filled < bytes_) {
            // Device packets can straddle IEC periods. Inspect each new
            // period before consuming any of it under the active descriptor.
            if (!period_bytes_left_) {
                Snapshot head{};
                const auto rc = peek(api_, queue_, head);
                const auto& period = head.period;
                if (rc == OOA_TRANSPORT_NEED_INPUT) {
                    status_.trailing_frames = filled / stride_;
                    return State::underrun;
                }
                if (rc != OOA_TRANSPORT_OK && rc != OOA_TRANSPORT_END) return State::invalid_source;
                // The declared length belongs to this programme, including
                // any prefix read into a packet that cannot be submitted.
                if (rc == OOA_TRANSPORT_END || programme_changed(head)) {
                    status_.trailing_frames = filled / stride_;
                    if (total_ && sent + status_.trailing_frames != total_) return State::invalid_source;
                    if (rc == OOA_TRANSPORT_END) return filled ? State::incomplete_packet : State::drained;
                    // Once all frames of this programme have been submitted,
                    // a late event can confirm drain just like a later poll.
                    // The next programme starts on a newly negotiated clock.
                    if (change) *change = next_programme(head);
                    return State::discontinuity;
                }
                period_bytes_left_ = stride_ * period.carrier_frames;
            }
            if (total_ && sent >= total_) return State::invalid_source;
            // A late wakeup must never consume another packet on this clock.
            if (late) return State::discontinuity;
            ooa_transport_delivery next{};
            const auto count = std::min(bytes_ - filled, period_bytes_left_);
            const auto rc = api_.read_output(queue_, packet_.get() + filled, count, &next);
            if (rc != OOA_TRANSPORT_OK) return State::invalid_source;
            if (next.first_carrier_frame != origin_ + sent + filled / stride_) return State::discontinuity;
            filled += next.byte_count;
            period_bytes_left_ -= next.byte_count;
        }
        return State::running;
    }

    std::int32_t release_packet(std::uint8_t* buffer) noexcept {
        std::memcpy(buffer, packet_.get(), bytes_);
        const auto hr = device_.release_buffer(status_.buffer_frames);
        if (!hr) status_.submitted_frames += status_.buffer_frames;
        return hr;
    }

    std::int32_t submit() noexcept {
        std::uint8_t* buffer{};
        if (auto hr = device_.get_buffer(status_.buffer_frames, buffer)) {
            // An exclusive client can receive a notification with no
            // writable packet. Retain this packet for the next event.
            if (hr != Endpoint::buffer_error || retry_packet_) return hr;
            retry_packet_ = true;
            return 0;
        }
        retry_packet_ = false;
        return release_packet(buffer);
    }

    bool sample_clock(typename Clock::time_point pump_start, std::chrono::milliseconds timeout) noexcept {
        const auto reading = read_clock(pump_start, timeout);
        if (reading.state == State::running) return true;
        close(reading.state, reading.error, reading.at_stop);
        return false;
    }

    enum class Request { probe, start, resume, retry };

    // Query and playback share the queue snapshot, content checks and
    // endpoint selection. Only playback keeps the client for Initialize.
    Probe negotiate(const wchar_t* id, ooa_transport* queue, Output::Settings settings, Subformat format,
                    ooa_transport_api_v1& api, Snapshot& head, Request request) {
        using enum Probe::Result;
        if (!id || !*id) return {unavailable};
        if (ooa_transport_get_api(1, 5, sizeof(api), &api) != OOA_TRANSPORT_OK) return {invalid_source};
        const auto rc = peek(api, queue, head);
        const auto& first = head.period;
        if (request == Request::retry) {
            // The next period may already describe a different programme.
            // Empty queues are valid when the prefill held all available data.
            const auto& original = prefill_.head.period;
            if (rc == OOA_TRANSPORT_OK) {
                const auto consumed = prefill_.size / (2u * original.carrier_channels);
                if (first.first_carrier_frame != original.first_carrier_frame + consumed) return {invalid_source};
            } else if (rc != OOA_TRANSPORT_NEED_INPUT && rc != OOA_TRANSPORT_END) return {invalid_source};
            head = prefill_.head;
        } else {
            if (rc != OOA_TRANSPORT_OK) return {invalid_source};
            // A probe may inspect either valid playback origin without claiming it.
            if (first.first_carrier_frame) {
                if (request == Request::start || !matches_boundary(queue, head)) return {invalid_source};
            } else if (request == Request::resume) return {invalid_source};
        }
        const auto stream = iec::identify(first);
        if (!stream.periods) return {invalid_request};
        Content content{settings.content_rate_hz, settings.speaker_mask, settings.average_bytes_per_sec};
        switch (format) {
        case Subformat::standard: break;
        case Subformat::ddplus:
        case Subformat::ddplus_atmos:
            if (stream.format != iec::Format::eac3) return {invalid_request};
            if (head.eac3_channel_map && !matches_eac3_mask(head.eac3_channel_map, settings.speaker_mask))
                return {invalid_request};
            // A fresh probe can ask about either driver format. A retry
            // (including its probe) always uses the retained declaration.
            if (request != Request::probe && (!head.eac3_channel_map || !matches_declaration(format, head)))
                return {invalid_request};
            content.eac3_atmos = format == Subformat::ddplus_atmos;
            break;
        case Subformat::mat_1_0: content.mat_version = "1.0"; break;
        case Subformat::mat_2_0: content.mat_version = "2.0"; break;
        case Subformat::mat_2_1: content.mat_version = "2.1"; break;
        default: return {invalid_request};
        }
        std::array<std::uint8_t, 52> descriptor{};
        try {
            descriptor = describe(stream, content);
        } catch (const std::invalid_argument&) {
            return {invalid_request};
        }
        if (auto hr = device_.open(id, descriptor))
            return {Endpoint::failure(hr) == State::unsupported_format ? unsupported : unavailable, hr};
        std::int64_t minimum{};
        if (auto hr = device_.minimum_period(minimum)) return {supported, hr};
        return {supported, 0, minimum};
    }

    Probe query(const wchar_t* id, ooa_transport* queue, Output::Settings settings,
                Subformat format, Request request) {
        if (status_.state == State::running) return {Probe::Result::busy};
        if (request == Request::retry && !prefill_.belongs_to(queue)) return {Probe::Result::invalid_source};
        ooa_transport_api_v1 api{};
        Snapshot head{};
        const auto result = negotiate(id, queue, settings, format, api, head, request);
        device_.close();
        return result;
    }

public:
    explicit Session(Endpoint& device) : device_(device) {}
    ~Session() { stop(); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Probe probe(const wchar_t* id, ooa_transport* queue, Output::Settings settings,
                Subformat format = Subformat::standard) {
        return query(id, queue, settings, format, Request::probe);
    }

    Probe probe_retry_start(const wchar_t* id, ooa_transport* queue) {
        return query(id, queue, prefill_.settings, prefill_.format, Request::retry);
    }

    Status start(const wchar_t* id, ooa_transport* queue, Output::Settings settings,
                 Subformat format = Subformat::standard) {
        return begin(id, queue, settings, format, Request::start);
    }

    Status resume_programme(const wchar_t* id, ooa_transport* queue, Output::Settings settings,
                            Subformat format = Subformat::standard) {
        return begin(id, queue, settings, format, Request::resume);
    }

    bool can_retry_start() const noexcept { return status_.state != State::running && prefill_.data; }

    Status retry_start(const wchar_t* id, ooa_transport* queue) {
        return begin(id, queue, prefill_.settings, prefill_.format, Request::retry);
    }

    Status retry_start_with_frames(const wchar_t* id, ooa_transport* queue, std::uint32_t requested_frames) {
        return begin(id, queue, prefill_.settings, prefill_.format, Request::retry, requested_frames);
    }

private:
    Status begin(const wchar_t* id, ooa_transport* queue, Output::Settings settings,
                 Subformat format, Request request, std::optional<std::uint32_t> retry_frames = {}) {
        if (status_.state == State::running) return {State::busy};
        if (request == Request::retry && !prefill_.belongs_to(queue)) return {State::invalid_source};
        status_ = {};
        retry_packet_ = false;
        ooa_transport_api_v1 api{};
        Snapshot head{};
        const auto check = negotiate(id, queue, settings, format, api, head, request);
        const auto& first = head.period;
        if (check.result == Probe::Result::invalid_source) {
            if (request == Request::retry) prefill_ = {};
            return close(State::invalid_source);
        }
        if (check.result == Probe::Result::invalid_request) return close(State::unsupported_format);
        status_.carrier_rate_hz = first.carrier_rate_hz;
        if (check.hresult) return failed(check.hresult);
        if (check.result != Probe::Result::supported) return close(State::unavailable);
        // Packet size is a property of the current endpoint. Keep the
        // programme settings intact even when a failed retry grew the prefix.
        const auto requested = retry_frames.value_or(settings.requested_frames);
        const auto frames = requested ? requested : first.carrier_frames;
        // Initialize rounds fractional buffers up to a whole frame. Keep the
        // request at or just below the frame boundary before applying the minimum.
        constexpr std::int64_t ticks_per_second = 10'000'000;
        const auto rate = first.carrier_rate_hz;
        const auto duration = ticks_per_second * frames / rate;
        auto hr = device_.initialize(std::max(check.minimum_period_100ns, duration));
        if (hr == Endpoint::not_aligned) {
            std::uint32_t aligned{};
            if (auto error = device_.size(aligned)) return failed(error);
            if (!aligned) return close(State::unavailable);
            if (auto error = device_.reactivate()) return failed(error);
            // For AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED, WASAPI specifies
            // nearest-tick conversion of the driver's suggested frame count.
            hr = device_.initialize((ticks_per_second * aligned + rate / 2) / rate);
        }
        if (hr) return failed(hr);
        if (auto error = device_.size(status_.buffer_frames)) return failed(error);
        // WASAPI limits exclusive pull-mode buffers to five seconds.
        if (!status_.buffer_frames || status_.buffer_frames > 5 * first.carrier_rate_hz)
            return close(State::unavailable);
        total_ = settings.total_frames;
        status_.trailing_frames = static_cast<std::uint32_t>(total_ % status_.buffer_frames);
        if (status_.trailing_frames) return close(State::incomplete_packet);

        stride_ = 2u * first.carrier_channels;
        bytes_ = stride_ * status_.buffer_frames;
        const bool resume = request == Request::resume;
        if (resume && bytes_ < 8) return close(State::unavailable);
        packet_.reset(new (std::nothrow) std::uint8_t[bytes_]);
        if (!packet_) return close(State::unavailable);
        if (auto error = device_.connect(status_.clock_frequency)) return failed(error);
        if (!status_.clock_frequency) return close(State::unavailable);
        // A new endpoint can disappear after negotiation. Keep both the
        // queue and any programme boundary intact until it grants a buffer.
        std::uint8_t* first_buffer{};
        if (auto error = device_.get_buffer(status_.buffer_frames, first_buffer)) return failed(error);
        boundary_ = {};
        queue_ = queue;
        api_ = api;
        format_ = format;
        origin_ = first.first_carrier_frame;
        period_bytes_left_ = request == Request::retry ? prefill_.period_left : stride_ * first.carrier_frames;
        content_rate_ = settings.content_rate_hz;
        content_channels_ = static_cast<unsigned>(std::popcount(settings.speaker_mask));
        eac3_map_ = format == Subformat::ddplus || format == Subformat::ddplus_atmos ? head.eac3_channel_map : 0;
        if (request != Request::retry) prefill_ = {};
        auto state = prepare();
        if (resume && (state == State::running || status_.trailing_frames)) {
            // Confirm the retained head before submitting any bytes to the new endpoint.
            const std::span<const std::uint8_t> packet(packet_.get(), bytes_);
            if (iec::word(packet, 0) != 0xf872 || iec::word(packet, 2) != 0x4e1f ||
                iec::word(packet, 4) != first.pc || iec::word(packet, 6) != first.pd)
                state = State::invalid_source;
        }
        // A smaller retry may have copied only part of the saved packet.
        // A larger one may have consumed additional bytes before failing.
        const auto retain = [&](std::uint32_t size) {
            if (prefill_.data) prefill_.offset = 0;
            else prefill_ = {reinterpret_cast<std::uintptr_t>(queue), head, settings, format,
                             std::move(packet_), size, period_bytes_left_};
        };
        if (state != State::running) {
            if (state != State::invalid_source && status_.trailing_frames)
                retain(status_.trailing_frames * stride_);
            return close(state, device_.cancel_prefill(status_.buffer_frames));
        }
        auto error = release_packet(first_buffer);
        if (!error) error = device_.start();
        if (error) {
            retain(bytes_);
            return failed(error);
        }
        status_.state = State::running;
        last_progress_ = Clock::now();
        return status_;
    }

public:
    Status pump(std::uint32_t timeout_ms) noexcept {
        if (status_.state != State::running) return status_;
        if (!timeout_ms || timeout_ms == UINT32_MAX) return close(State::timeout);
        const auto timeout = std::chrono::milliseconds(timeout_ms);
        const auto pump_start = Clock::now();
        const auto stalled = pump_start - last_progress_;
        if (stalled >= timeout) return close(State::timeout);
        // Windows waits in whole milliseconds. sample_clock checks the
        // exact deadline after wakeup, including a fractional remainder.
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(timeout - stalled);
        if (auto hr = device_.wait(static_cast<std::uint32_t>(remaining.count()))) return failed(hr);
        if (!sample_clock(pump_start, timeout)) return status_;
        Boundary change;
        auto state = prepare(clock_order(status_) > 0, &change);
        const bool declared_end = state == State::underrun && status_.submitted_frames == total_;
        if (declared_end || state == State::drained || state == State::incomplete_packet ||
            state == State::discontinuity) {
            // The wakeup means a packet is writable, not that the previous
            // one has played. Stop only once the device clock catches up.
            while (clock_order(status_) < 0) {
                device_.wait_for_clock();
                if (!sample_clock(pump_start, timeout)) return status_;
            }
            // The producer may finish or publish the next programme while
            // the last declared packet is still playing.
            if (declared_end) state = capture_end(change);
            auto result = close(state, 0, FinalClock::skip);
            if (!result.hresult) boundary_ = change;
            return result;
        }
        if (state != State::running) return close(state);
        if (auto hr = submit()) return failed(hr);
        return status_;
    }

    Status stop() noexcept {
        boundary_ = {};
        if (status_.state == State::running) return close(State::stopped);
        prefill_ = {};
        return status_;
    }
};

} // namespace ooa::wasapi
