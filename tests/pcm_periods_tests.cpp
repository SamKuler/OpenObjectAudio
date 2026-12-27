// SPDX-License-Identifier: Apache-2.0
#include "../examples/pcm_periods.hpp"

#include <array>
#include <numeric>

int main() {
    // Three stereo frames per callback, eight per decoded block. Only one
    // period of prefetch. The producer stays asleep during a catch-up burst.
    std::array<float, 34> input;
    std::iota(input.begin(), input.end(), 1.f);
    std::span<const float> source(input);
    playout::PcmPeriods queue(6, 1, 16);
    std::array<float, 6> output{};
    playout::PcmPeriods::Time time;
    std::size_t pos{};
    auto read = [&](std::size_t n) {
        if (!queue.pull(std::span(output).first(n), time) ||
            !std::equal(output.begin(), output.begin() + n, input.begin() + pos)) return false;
        pos += n;
        return true;
    };

    queue.publish(source.first(16), false);
    if (queue.available() != 2 || queue.periods_until_refill() != 2) return 1;
    if (!read(6) || queue.periods_until_refill() != 1) return 1;
    const auto first = time;
    if (!read(6) || time != first || queue.periods_until_refill() != 0) return 2;
    // Two frames from the first block must survive a missed callback.
    if (queue.pull(output, time) || output != std::array<float, 6>{}) return 3;

    queue.publish(source.subspan(16, 16), false); // Wrap and finish the partial period.
    if (!read(6) || !read(6) || !read(6) || queue.periods_until_refill() != 0) return 4;
    queue.publish(source.last(2), true);
    if (!read(4) || pos != input.size() || queue.available()) return 5;
}
