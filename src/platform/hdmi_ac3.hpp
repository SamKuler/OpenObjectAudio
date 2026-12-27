// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hdmi_formats.hpp"
#include "transport_period.hpp"

#include <ooa/coreaudio.hpp>

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace ooa::hdmi {

// A stopped run retains a position, never a queue to read during cleanup.
struct ProgrammeBoundary {
    std::uintptr_t source;
    std::uint64_t frame;

    bool belongs_to(const ooa_transport* queue) const noexcept {
        return source == reinterpret_cast<std::uintptr_t>(queue);
    }
};

// One run, one consumer. The queue supplies complete carrier frames. The
// callback can stop after any two-word frame, even inside a MAT carrier frame.
class CoreAudioDelivery {
    using State = CoreAudioAc3::State;
    static constexpr unsigned stride = 4;
    std::array<std::uint8_t, 1536 * stride> buffer_{}; // One AC-3 period, 1/4 E-AC-3 or 1/10 MAT.
    ooa_transport* queue_{};
    // Preserve the transport ABI's nonblocking consumer contract across
    // indirect calls for Clang's callback analysis.
#if __has_cpp_attribute(clang::nonblocking)
    using Read = decltype(ooa_transport_api_v1::read_output) [[clang::nonblocking]];
    using Peek = decltype(ooa_transport_api_v1::peek_output) [[clang::nonblocking]];
    using PeekInfo = decltype(ooa_transport_api_v1::peek_output_info) [[clang::nonblocking]];
#else
    using Read = decltype(ooa_transport_api_v1::read_output);
    using Peek = decltype(ooa_transport_api_v1::peek_output);
    using PeekInfo = decltype(ooa_transport_api_v1::peek_output_info);
#endif
    Read read_{};
    Peek peek_{};
    PeekInfo peek_info_{};
    Eac3Programme programme_{};
    std::uint64_t queue_origin_{};
    PacketView packet_{};
    std::uint32_t format_id_{}, hal_frames_per_queue_frame_{}, cursor_{}, filled_{};
    std::atomic<bool> at_end_{};
    double first_sample_{};
    std::uint64_t scheduled_{}; // All HAL frames, including any silent tail.
    using Origin = std::pair<double, double>;
    Origin latest_origin_{}, last_origin_{};
    // Two independently indexed rings share one allocation. Each stores
    // the original HAL output time, including any sub-frame phase.
    struct Times { double change, boundary; };
    std::vector<Times> history_;
    std::uint64_t runs_{}, boundary_writes_{};
    std::uint64_t elapsed_frames_{};
    std::atomic<double> wakeup_sample_{};
    std::atomic<std::uint64_t> submitted_{};
    std::atomic<State> state_{State::running};
    std::atomic<unsigned> active_{};
    std::atomic_flag closing_{}, clock_lost_{};

    // FastTwoSum keeps the low part when the clock crosses zero or
    // a sample time rounds onto a half-frame boundary.
    static Origin exact_sum(double time, double offset) noexcept {
        if (std::abs(time) < std::abs(offset)) std::swap(time, offset);
        const double value = time + offset;
        return {value, offset - (value - time)};
    }

    static Origin origin(double time, std::uint64_t frame) noexcept {
        return exact_sum(time, -static_cast<double>(frame));
    }

    static std::uint64_t elapsed(Origin start, double now) noexcept {
        if (now <= start.first) return 0;
        const auto n = static_cast<std::uint64_t>(now - start.first);
        // Compare on the absolute clock when subtraction rounds to a boundary.
        if (origin(now, n) < start) return n - 1;
        return n + (origin(now, n + 1) >= start);
    }

    static bool matches(Eac3Programme programme, const ooa_transport_period_info& head) noexcept {
        return head.eac3_channel_map == programme.channel_map &&
               bool(head.flags & OOA_TRANSPORT_EAC3_JOC_AUX) == programme.joc_aux;
    }

    ooa_transport_status next_period() const noexcept {
        ooa_transport_period_info head{};
        const auto status = peek_info_(queue_, &head);
        if (status != OOA_TRANSPORT_OK) return status;
        return matches(programme_, head) ? OOA_TRANSPORT_OK : OOA_TRANSPORT_END;
    }

    bool programme_ended() const noexcept {
        if (cursor_ != filled_) return false;
        if (peek_info_) return next_period() == OOA_TRANSPORT_END;
        ooa_transport_period next{};
        return peek_(queue_, &next) == OOA_TRANSPORT_END;
    }

    ooa_transport_status refill(std::uint64_t frame, ooa_transport_delivery& block) noexcept {
        // E-AC-3 has four complete prefetches per atomically published
        // period. Never read on NEED_INPUT: the producer could publish a
        // different programme between the peek and the read.
        if (peek_info_ && frame % packet_.frames == 0) {
            const auto status = next_period();
            if (status != OOA_TRANSPORT_OK) return status;
        }
        return read_(queue_, buffer_.data(), buffer_.size(), &block);
    }

    std::optional<Origin> phase_at(double Times::*field, std::uint64_t entries,
                                   std::uint64_t frame) const noexcept {
        const auto time = [&](std::uint64_t i) { return history_[i % history_.size()].*field; };
        // Each accepted output t has one integer start s with
        // |t - first_sample_ - s| < 0.5. Thus s <= frame exactly when
        // t - frame < first_sample_ + 0.5, even across time zero.
        const auto limit = exact_sum(first_sample_, 0.5);
        const auto oldest = entries > history_.size() ? entries - history_.size() : 0;
        auto first = oldest, end = entries;
        while (first < end) {
            const auto mid = first + (end - first) / 2;
            if (origin(time(mid), frame) < limit) first = mid + 1;
            else end = mid;
        }
        if (first == oldest) return std::nullopt;
        const auto output = time(first - 1);
        // Recover s without rounding the difference to a half-frame.
        return origin(output, elapsed(exact_sum(first_sample_, -0.5), output));
    }

    void advance_clock(double now, std::uint64_t count) noexcept {
        // All phases lie strictly within half a frame of the first.
        // Only the next frame after this lower bound can also have ended.
        auto& done = elapsed_frames_;
        done = std::max(done, std::min(count, elapsed(latest_origin_, now)));
        if (done == count || runs_ == 1) return;

        // The sparse history covers only the last frame of each period.
        auto phase = phase_at(&Times::change, runs_, done);
        if (!phase && (done + 1) % packet_.frames == 0)
            phase = phase_at(&Times::boundary, boundary_writes_, done);
        if (phase && origin(now, done + 1) >= *phase) ++done;
    }

protected:
    // Include HAL validation and any failure it publishes in the same
    // admission as the payload. Only the first callback may touch the queue.
    void with_callback(auto&& process) noexcept {
        const auto overlap = active_.fetch_add(1);
        if (!closing()) {
            if (overlap) interrupt();
            else process();
        }
        active_.fetch_sub(1);
    }

    void transfer(std::uint8_t* dst, unsigned bytes, double now, double output) noexcept {
        if (!can_sample_clock()) return;
        if (!dst || !bytes || bytes % stride) return interrupt();
        const auto start = submitted_.load();
        // inNow includes wakeup jitter. Require forward progress even during
        // drain, but apply the frame cadence only to inOutputTime.
        if (!std::isfinite(now) || !std::isfinite(output) || now > output)
            return interrupt(State::discontinuity);
        const auto output_origin = origin(output, scheduled_);
        if (!start) {
            first_sample_ = output;
        } else {
            if (now <= wakeup_sample() || output_origin <= exact_sum(first_sample_, -0.5) ||
                output_origin >= exact_sum(first_sample_, 0.5))
                return interrupt(State::discontinuity);
            advance_clock(now, start);
        }
        wakeup_sample_.store(now);
        scheduled_ += bytes / stride;
        // HAL can keep cycling after an underrun. Track the scheduled
        // prefix, but leave any newly published periods in the queue.
        if (state_.load() != State::running) return;

        unsigned copied = 0;
        State result = State::running;
        bool at_end = at_end_.load(std::memory_order_relaxed);
        while (!at_end && copied < bytes) {
            if (cursor_ == filled_) {
                ooa_transport_delivery block{};
                const auto frame = start + copied / stride;
                const auto status = refill(frame, block);
                if (status == OOA_TRANSPORT_END) {
                    at_end = true;
                    break;
                }
                if (status != OOA_TRANSPORT_OK) {
                    result = status == OOA_TRANSPORT_NEED_INPUT ? State::underrun : State::invalid_source;
                    break;
                }
                // Queue and HAL count the same words in groups of 8 and 2
                // for MAT. The two clocks advance together for AC-3/E-AC-3.
                if (block.first_carrier_frame * hal_frames_per_queue_frame_ != queue_origin_ + frame) {
                    result = State::discontinuity;
                    break;
                }
                cursor_ = 0;
                filled_ = block.byte_count;
            }
            if (state_.load() != State::running) break;
            const auto take = std::min(bytes - copied, filled_ - cursor_);
            std::memcpy(dst + copied, buffer_.data() + cursor_, take);
            copied += take;
            cursor_ += take;
        }

        // Keep the last valid prefix on its actual inOutputTime clock.
        // A sub-frame deviation passes the cadence check above, and EOF
        // may arrive in a later callback containing only HAL silence.
        if (copied) {
            if (!start || output_origin != last_origin_)
                history_[runs_++ % history_.size()].change = output;
            last_origin_ = output_origin;
            latest_origin_ = start ? std::max(latest_origin_, last_origin_) : last_origin_;
            const auto count = start + copied / stride;
            // One write can cover several period ends on the same clock.
            if (start / packet_.frames != count / packet_.frames)
                history_[boundary_writes_++ % history_.size()].boundary = output;
            submitted_.store(count);
        }
        // An exact fill can finish the last period without another read.
        if (copied == bytes) at_end = programme_ended();
        if (at_end) {
            // No more writes to last_origin_ or submitted_ after publication.
            at_end_.store(true, std::memory_order_release);
            if (!copied && elapsed_frames_ == start) result = State::drained;
        }
        if (result != State::running) interrupt(result);
    }

private:
    friend class CoreAudioOutput;

    // Check the requested packet against the same descriptor table as the
    // offline probe. The IOProc is the first caller to consume any bytes.
    bool inspect(ooa_transport* queue, std::uint32_t format_id, const Eac3Programme* programme,
                 const ProgrammeBoundary* boundary, bool allow_start) {
        ooa_transport_api_v1 api{};
        ooa_transport_period_info head{};
        auto& first = head.period;
        if (ooa_transport_get_api(1, programme ? 9 : 5, sizeof(api), &api) != OOA_TRANSPORT_OK) return false;
        if (programme) {
            if (!programme->channel_map || api.peek_output_info(queue, &head) != OOA_TRANSPORT_OK ||
                !matches(*programme, head)) return false;
            programme_ = *programme;
            peek_info_ = static_cast<PeekInfo>(api.peek_output_info);
        } else if (api.peek_output(queue, &first) != OOA_TRANSPORT_OK) return false;
        if (first.first_carrier_frame) {
            if (!boundary || first.first_carrier_frame != boundary->frame) return false;
        } else if (!allow_start) return false;
        queue_origin_ = first.first_carrier_frame;
        const auto stream = iec::identify(first);
        const auto packet = packet_view(stream);
        if (!stream.periods || !packet) return false;
        const double rate = packet->rate_hz;
        const StreamFormat requested{format_id, 0x4c, rate, rate, rate, 2, 16, stride,
                                     packet->frames, packet->frames * stride};
        const auto evidence = match(stream, requested);
        if (evidence != Evidence::documented && evidence != Evidence::experimental) return false;
        packet_ = *packet;
        format_id_ = format_id;
        hal_frames_per_queue_frame_ = first.carrier_channels / 2;
        queue_ = queue;
        read_ = static_cast<Read>(api.read_output);
        peek_ = static_cast<Peek>(api.peek_output);
        return true;
    }

public:
    bool prime(ooa_transport* queue, std::uint32_t format_id = fourcc("cac3"),
               const Eac3Programme* programme = nullptr, const ProgrammeBoundary* resume = nullptr) {
        if (resume && !resume->belongs_to(queue)) return false;
        if (!inspect(queue, format_id, programme, resume, !resume)) return false;
        // Keep a full IEC period before the latest phase change and
        // the same number of timestamps for writes ending periods.
        history_.resize(packet_.frames + 1);
        return true;
    }

    bool accepts(double nominal_rate, const StreamFormat& physical, const StreamFormat& io) const {
        const auto exact = [&](const StreamFormat& f) {
            return f.id == format_id_ && f.rate == nominal_rate &&
                   matches_packet(f, nominal_rate, packet_.frames);
        };
        return nominal_rate == packet_.rate_hz && exact(physical) && exact(io);
    }

    CoreAudioAc3::Status status() const noexcept {
        const auto state = state_.load();
        const auto count = submitted_.load();
        return {state, 0, packet_.rate_hz, count, count ? first_sample_ : 0.0};
    }

    void interrupt(State reason = State::interrupted) noexcept {
        // A route or clock change can follow an underrun. Keep the first
        // terminal state while retiring the clock of the old route.
        if (reason == State::interrupted || reason == State::discontinuity) clock_lost_.test_and_set();
        auto expected = State::running;
        state_.compare_exchange_strong(expected, reason);
    }

    bool can_sample_clock() const noexcept {
        const auto state = state_.load();
        return (state == State::running || state == State::underrun) && !clock_lost_.test();
    }

    bool closing() const noexcept { return closing_.test(); }

    bool close_callbacks() noexcept {
        if (closing_.test_and_set()) return false;
        // Wait on the control thread for all admitted callbacks, including
        // an overlapping callback reporting an interruption.
        while (active_.load()) std::this_thread::yield();
        return true;
    }

    void render(void* dst, unsigned bytes, double now, double output) noexcept {
        with_callback([&]() noexcept { transfer(static_cast<std::uint8_t*>(dst), bytes, now, output); });
    }

    bool waiting_for_drain() const noexcept { return at_end_.load(std::memory_order_acquire); }

    double wakeup_sample() const noexcept { return wakeup_sample_.load(); }

    void confirm_drain(double now) noexcept {
        if (waiting_for_drain() && origin(now, submitted_.load()) >= last_origin_) interrupt(State::drained);
    }

    std::optional<CoreAudioAc3::Clock> stop(std::optional<double> device_sample = {}) noexcept {
        close_callbacks();
        auto expected = State::running;
        const bool cancelled = state_.compare_exchange_strong(expected, State::stopped);
        const auto count = submitted_.load();
        if (!count) return std::nullopt;
        const auto wakeup = wakeup_sample();
        if (device_sample && *device_sample > wakeup) {
            if (origin(*device_sample, count) >= last_origin_) elapsed_frames_ = count;
            else advance_clock(*device_sample, count);
        }
        // The producer can finish after an exact fill. This first stop now
        // owns the consumer. Cleanup retries may outlive the borrowed queue.
        if (cancelled && elapsed_frames_ == count && programme_ended()) state_.store(State::drained);
        return CoreAudioAc3::Clock{wakeup, elapsed_frames_};
    }

    // Only after the consumer is quiescent. A prefetched or scheduled
    // suffix cannot authorize skipping forward to the current queue head.
    std::optional<ProgrammeBoundary> boundary() const noexcept {
        const auto count = submitted_.load();
        if (!peek_info_ || clock_lost_.test() || elapsed_frames_ != count || count % packet_.frames)
            return {};
        return ProgrammeBoundary{reinterpret_cast<std::uintptr_t>(queue_), queue_origin_ + count};
    }
};

} // namespace ooa::hdmi
