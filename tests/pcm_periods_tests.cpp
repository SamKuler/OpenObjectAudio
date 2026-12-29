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

    // Simulate an interrupted stream. The first AU after an underrun holds
    // one period, so the callback must leave it in place until primed again.
    playout::PcmPeriods live(6, 2, 12);
    live.publish(source.first(12));
    if (live.wait_for(2) != 2 || !live.pull(output, time) || !live.pull(output, time)) return 6;
    const auto empty = live.pull(output, time);
    if (empty || empty.last || empty.buffering || output != std::array<float, 6>{}) return 7;
    live.publish(source.subspan(12, 8));
    output.fill(-1);
    const auto waiting = live.pull(output, time);
    if (waiting || waiting.last || !waiting.buffering || output != std::array<float, 6>{}) return 8;
    live.publish(source.subspan(20, 8));
    for (unsigned start : {12u, 18u}) {
        const auto block = live.pull(output, time);
        if (block.samples != 6 || block.last || !std::equal(output.begin(), output.end(), input.begin() + start))
            return 9;
    }

    // EOF arrived separately, after the last AU wrapped around the ring.
    // No old samples should survive in the padded suffix.
    if (live.pull(output, time)) return 10;
    live.publish(source.last(6));
    if (!live.pull(output, time).buffering) return 11;
    live.publish({}, true);
    if (live.wait_for(2) != 2) return 12;
    if (!live.pull(output, time) || !std::equal(output.begin(), output.end(), input.begin() + 24)) return 13;
    const auto tail = live.pull(output, time);
    if (tail.samples != 4 || !tail.last || output != std::array<float, 6>{31, 32, 33, 34, 0, 0}) return 14;
    const auto drained = live.pull(output, time);
    if (drained || !drained.last || live.available() || output != std::array<float, 6>{}) return 15;

    playout::PcmPeriods short_stream(6, 3, 6);
    // A stream ending in recovery must drain even below the threshold.
    if (short_stream.pull(output, time)) return 16;
    short_stream.publish(source.first(6));
    short_stream.publish({}, true);
    if (short_stream.wait_for(3) != 1 || !short_stream.pull(output, time).last) return 16;

    playout::PcmPeriods failed(6, 3, 6);
    failed.publish(source.first(6));
    failed.abort();
    if (failed.wait_for(3) || !failed.pull(output, time).last || output != std::array<float, 6>{}) return 17;
}
