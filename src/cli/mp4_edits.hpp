// SPDX-License-Identifier: Apache-2.0
#pragma once

extern "C" {
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace cli {
struct Window {
    std::int64_t begin, end;
};

// Keep the sample instants in [start, start + duration) for each edit.
inline Window edit_window(std::uint64_t start, std::uint64_t duration, AVRational media,
                          std::uint64_t clock, AVRational pcm, std::int64_t* minimum_frames = nullptr) {
    const auto first = av_rescale_q_rnd(static_cast<std::int64_t>(start), media, pcm, AV_ROUND_UP);
    const auto length = av_rescale_rnd(static_cast<std::int64_t>(duration), pcm.den,
                                       static_cast<std::int64_t>(clock), AV_ROUND_UP);
    // ceil(x + y) falls one below ceil(x) + ceil(y) when both have
    // fractions and the fractions sum to at most one. Compare exactly
    // with 32-bit clock denominators, without multiplying large timestamps.
    const auto scale = static_cast<std::uint64_t>(media.den);
    const auto num = static_cast<std::uint64_t>(media.num);
    const auto rate = static_cast<unsigned>(pcm.den);
    const auto a = ((start % scale) * num % scale) * rate % scale;
    const auto b = (duration % clock) * rate % clock;
    const bool adjust = a && b && a * clock <= (clock - b) * scale;
    if (first < 0 || length < 0 || length - adjust > INT64_MAX - first)
        throw std::runtime_error("MP4 edit exceeds PCM sample clock");
    const auto end = first + (length - adjust);
    if (minimum_frames) {
        // A muxer can round the duration up to a whole movie tick. The
        // track must extend strictly past (start + duration - one tick).
        // Express the fractional endpoint and one tick over scale * clock.
        const auto denominator = scale * clock;
        const auto fraction = (a * clock + b * scale) % denominator;
        const auto rounding = fraction ? denominator - fraction : 0;
        const auto slack = static_cast<std::int64_t>((rounding + rate * scale - 1) / denominator);
        *minimum_frames = std::max(first + (first < end), end - slack);
    }
    return {first, end};
}

// After a leading empty edit the movie clock places every later edit.
// The edit [movie_start, movie_start + duration) covers output frames
// [ceil(movie_start * rate / clock), ceil((movie_start + duration) * rate / clock)).
// Rounding the accumulated boundaries, not each duration, keeps the
// output within one frame of the movie. The frames come from consecutive
// media samples, starting at the first sample instant at or after start.
struct MovieWindow {
    Window media;
    std::int64_t output_begin, output_end, minimum_frames;
};

inline MovieWindow movie_window(std::uint64_t start, std::uint64_t movie_start, std::uint64_t duration,
                                AVRational media, std::uint64_t clock, AVRational pcm) {
    if (!duration || movie_start > INT64_MAX || duration > INT64_MAX - movie_start || clock > INT64_MAX ||
        start > INT64_MAX)
        throw std::runtime_error("MP4 edit exceeds movie clock");
    const auto rate = static_cast<std::int64_t>(pcm.den);
    const auto ticks = static_cast<std::int64_t>(clock);
    const auto end_ticks = static_cast<std::int64_t>(movie_start + duration);
    const auto begin = av_rescale_rnd(static_cast<std::int64_t>(movie_start), rate, ticks, AV_ROUND_UP);
    const auto end = av_rescale_rnd(end_ticks, rate, ticks, AV_ROUND_UP);
    const auto first = av_rescale_q_rnd(static_cast<std::int64_t>(start), media, pcm, AV_ROUND_UP);
    if (begin < 0 || end < begin || first < 0 || end - begin > INT64_MAX - first)
        throw std::runtime_error("MP4 edit exceeds PCM sample clock");
    // A muxer can round the duration up to a whole movie tick. The media
    // must still reach past the instant one tick before the movie end.
    const auto late = std::min(end, av_rescale_rnd(end_ticks - 1, rate, ticks, AV_ROUND_DOWN) + 1);
    return {{first, first + (end - begin)}, begin, end, first + std::max<std::int64_t>(begin < end, late - begin)};
}

} // namespace cli
