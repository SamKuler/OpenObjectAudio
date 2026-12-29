// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace playout {

// One worker publishes whole rendered AUs. The callback reads one period
// at a time. All lengths here count interleaved floats, including channels.
class PcmPeriods {
public:
    using Time = std::chrono::steady_clock::time_point;

    struct Delivery {
        std::size_t samples; // Valid prefix, excluding silence.
        bool last;
        bool buffering; // Audio held to rebuild the prefetch after an underrun.
        operator bool() const noexcept { return samples != 0; }
    };

    PcmPeriods(std::size_t period, std::size_t prefetch, std::size_t largest_au)
        : width(period), limit(prefetch),
          times(prefetch + (largest_au + width - 1) / width), pcm(times.size() * width) {}

    // Producer only. Count any partial period still being assembled against
    // the prefetch limit before decoding the next AU.
    std::size_t periods_until_refill() const noexcept {
        const auto queued = periods(written - consumed.load(std::memory_order_acquire));
        return queued > limit ? queued - limit : 0;
    }

    // Publish an empty final block when the length becomes known only at EOF.
    void publish(std::span<const float> input, bool final = false) {
        if (input.size() > pcm.size() - limit * width) throw std::runtime_error("AU exceeds host buffer");
        if (!input.empty()) {
            const auto pos = static_cast<std::size_t>(written % pcm.size());
            const auto first = std::min(input.size(), pcm.size() - pos);
            std::copy_n(input.data(), first, pcm.data() + pos);
            std::ranges::copy(input.subspan(first), pcm.data());
        }

        const auto initial = written / width;
        written += input.size();
        const auto complete = written / width + (final && written % width != 0);
        const auto now = std::chrono::steady_clock::now();
        for (auto i = initial; i < complete; ++i) times[i % times.size()] = now;
        signal(final ? finished : complete * width);
    }

    // Wake a waiting host and discard pending periods on a worker error.
    void abort() noexcept { signal(failed); }

    std::size_t available() const noexcept {
        return periods(pending(ready.load(std::memory_order_acquire)));
    }

    // Host only, before starting the clock or during offline comparison.
    // Short streams can close before reaching the requested threshold.
    std::size_t wait_for(std::size_t minimum) const noexcept {
        for (;;) {
            const auto state = ready.load(std::memory_order_acquire);
            const auto count = periods(pending(state));
            if (state >= finished || count >= minimum) return count;
            ready.wait(state, std::memory_order_relaxed);
        }
    }

    // Callback only. The output holds one period, including any final padding.
    // Silence consumes no source audio. EOF releases even a short refill.
    Delivery pull(std::span<float> output, Time& supplied) noexcept {
        const auto state = ready.load(std::memory_order_acquire);
        const auto left = pending(state);
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(width, left));
        if (!n || (refilling && state < finished && left < limit * width) || output.size() < n) {
            std::fill(output.begin(), output.end(), 0.f);
            refilling = true;
            return {0, state >= finished && !left, left != 0};
        }
        refilling = false;
        const auto i = consumed.load(std::memory_order_relaxed);
        const auto slot = i / width % times.size();
        supplied = times[slot];
        std::copy_n(pcm.data() + slot * width, n, output.data());
        std::ranges::fill(output.subspan(n), 0.f);
        consumed.store(i + n, std::memory_order_release);
        return {n, state == finished && left == n, false};
    }

private:
    using Count = std::uint64_t;
    static_assert(std::atomic<Count>::is_always_lock_free);
    static constexpr Count failed = UINT64_MAX, finished = failed - 1;

    std::size_t periods(Count n) const noexcept { return static_cast<std::size_t>((n + width - 1) / width); }

    void signal(Count state) noexcept {
        ready.store(state, std::memory_order_release);
        ready.notify_one();
    }

    Count pending(Count state) const noexcept {
        if (state == failed) return 0;
        // Only the terminal release makes the producer's exact length immutable.
        return (state == finished ? written : state) - consumed.load(std::memory_order_relaxed);
    }

    const std::size_t width, limit;
    std::vector<Time> times;
    std::vector<float> pcm;
    Count written{};
    std::atomic<Count> ready{}, consumed{};
    bool refilling{};
};

} // namespace playout
