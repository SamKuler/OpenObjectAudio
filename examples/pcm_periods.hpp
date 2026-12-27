// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <vector>

namespace playout {

// One worker publishes a whole rendered AU. The callback borrows one
// complete period at a time, including periods assembled across AUs.
// Period and AU sizes count interleaved float values, including channels.
class PcmPeriods {
public:
    using Time = std::chrono::steady_clock::time_point;

    PcmPeriods(std::size_t period, std::size_t prefetch, std::size_t largest_au)
        : width(period), limit(prefetch),
          times(prefetch + (largest_au + width - 1) / width), pcm(times.size() * width) {}

    // Producer only. Wait for room before decoding the next AU, counting
    // any partial period still being assembled against the prefetch limit.
    std::size_t periods_until_refill() const noexcept {
        const auto queued = (written + width - 1) / width - consumed.load(std::memory_order_acquire);
        return queued > limit ? queued - limit : 0;
    }

    void publish(std::span<const float> input, bool final) {
        if (input.size() > pcm.size() - limit * width) throw std::runtime_error("AU exceeds host buffer");
        const auto pos = written % pcm.size();
        const auto first = std::min(input.size(), pcm.size() - pos);
        std::copy_n(input.data(), first, pcm.data() + pos);
        std::copy(input.begin() + first, input.end(), pcm.data());

        const auto initial = written / width;
        written += input.size();
        const auto complete = written / width + (final && written % width != 0);
        const auto now = std::chrono::steady_clock::now();
        for (auto i = initial; i < complete; ++i) times[i % times.size()] = now;
        ready.store(complete, std::memory_order_release);
    }

    // Consumer only. The caller requests one period, or its exact remaining
    // length at end of stream. A missed period consumes no source audio.
    std::size_t available() const noexcept {
        return ready.load(std::memory_order_acquire) - consumed.load(std::memory_order_relaxed);
    }

    bool pull(std::span<float> output, Time& supplied) noexcept {
        const auto i = consumed.load(std::memory_order_relaxed);
        if (i == ready.load(std::memory_order_acquire)) {
            std::fill(output.begin(), output.end(), 0.f);
            return false;
        }
        const auto slot = i % times.size();
        supplied = times[slot];
        std::copy_n(pcm.data() + slot * width, output.size(), output.data());
        consumed.store(i + 1, std::memory_order_release);
        return true;
    }

private:
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    const std::size_t width, limit;
    std::vector<Time> times;
    std::vector<float> pcm;
    std::size_t written{};
    std::atomic<std::size_t> ready{}, consumed{};
};

} // namespace playout
