// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4_edits.hpp"
#include "timed_audio.hpp"
#include "../byte_order.hpp"
#include "../container/reader.hpp"
#include <ooa/truehd_probe.hpp>

#include <algorithm>
#include <array>
#include <deque>
#include <numeric>
#include <stdexcept>
#include <string>

namespace cli::timing {
using ooa::time::Base;
using ooa::time::Round;
using ooa::time::compare_samples;
using ooa::time::rescale;
using ooa::time::saturating_add;
using ooa::time::saturating_sub;

struct TrackClock {
    Base pcm;
    unsigned frames_per_au;
    std::string codec;
    bool half_rate{};

    // A 96 kHz headphone source retains frames 0, 2, 4, ... relative to
    // the first AU. Project each endpoint after rounding on the source grid.
    auto output_frame(auto sample) const {
        return half_rate ? sample / 2 + sample % 2 : sample;
    }
};

struct TruehdRate {
    unsigned frames_per_au;
    int rate_code;
};

inline TruehdRate truehd_rate(int rate) {
    for (int shift = 0; shift <= 2; ++shift) {
        if (rate == (48000 << shift)) return {40u << shift, shift};
        if (rate == (44100 << shift)) return {40u << shift, 8 + shift};
    }
    throw ooa::container::ReadError(ooa::container::Status::unsupported, "unsupported TrueHD track sample rate");
}

// Dolby TrueHD high-level bitstream description §5.2. A remuxed Block or MP4
// sample can end inside an AU. Like an MPEG PES timestamp, the packet clock
// then refers to the first AU that starts in the packet. Count each AU's
// nominal frames once, in the packet holding its first byte, before Block
// padding applies. The decoder emits only the valid prefix of a terminating AU.
class TruehdFramer {
    // The 12-bit length, and for a major sync the rate nibble at byte 8.
    std::array<std::uint8_t, 9> head_{};
    std::size_t seen_{}, length_{};
    std::uint64_t open_offset_{};

public:
    std::int64_t count(std::span<const std::uint8_t> bytes, int rate, std::uint64_t offset) {
        const auto clock = truehd_rate(rate);
        std::int64_t count = 0;
        for (std::size_t at = 0; at < bytes.size();) {
            if (!seen_) {
                count += clock.frames_per_au;
                length_ = 0;
                open_offset_ = offset + at;
            }
            if (!length_ || seen_ < std::min(length_, head_.size())) {
                head_[seen_++] = bytes[at++];
                if (seen_ == 2) {
                    length_ = 2u * (ooa::read_be<std::uint16_t>(head_.data()) & 0xfffu);
                    if (length_ < 8)
                        throw ooa::container::ReadError(ooa::container::Status::invalid_data,
                                                        "invalid TrueHD AU length", open_offset_);
                }
                if (length_ && seen_ == std::min(length_, head_.size()) &&
                    ooa::read_be<std::uint32_t>(head_.data() + 4) == 0xf8726fba &&
                    (length_ == 8 || (head_[8] >> 4) != clock.rate_code))
                    throw ooa::container::ReadError(ooa::container::Status::invalid_data,
                                                    "TrueHD major sync disagrees with track sample rate", open_offset_);
            } else {
                const auto n = std::min(length_ - seen_, bytes.size() - at);
                at += n;
                seen_ += n;
            }
            if (seen_ == length_) seen_ = 0;
        }
        return count;
    }

    // Bytes of an AU waiting for the next packet.
    std::size_t pending_bytes() const { return seen_; }

    // The end of the track or of a Matroska programme.
    void finish() const {
        if (seen_)
            throw ooa::container::ReadError(ooa::container::Status::invalid_data,
                                            "incomplete TrueHD AU at the end of the container track", open_offset_);
    }
};

struct MediaEdit {
    Window media;
    // Cumulative across replay passes. A clipped media edit can yield
    // fewer samples than its container duration, including none at all.
    std::uint64_t silence_before{};
};

struct Timeline {
    // Media windows of the current pass, in output order and increasing.
    std::deque<MediaEdit> windows{{{0, INT64_MAX}}};
    // Later passes. Each starts before the previous window ends, so its
    // first sample must be decoded again from an earlier worker state.
    std::deque<std::vector<MediaEdit>> replays{};
    std::int64_t minimum_frames{};
    std::uint64_t silence{};
};

// Keep the fractional movie phase across media runs when there is an empty edit.
struct MovieEdits {
    Timeline& timeline;
    Base media;
    std::uint64_t clock;
    const TrackClock& audio;
    bool split_passes;
    std::optional<std::uint64_t> elapsed{};
    bool source_selected{};

    void add(std::uint64_t start, std::uint64_t duration, bool silent, bool open) {
        const auto pcm = audio.pcm;
        Window window;
        // The track must reach the furthest edit, which need not be the last.
        std::int64_t minimum = 0;
        if (open) {
            const auto first = rescale(static_cast<std::int64_t>(start), media, pcm, Round::up);
            if (first < 0 || first == INT64_MAX) throw std::runtime_error("MP4 edit exceeds PCM sample clock");
            window = {first, INT64_MAX};
            minimum = first + 1;
        } else {
            std::int64_t frames{};
            if (elapsed) {
                // Silence has no media address. Its endpoints stay on
                // the cumulative movie clock at the delivery rate.
                const Base rate{1, silent ? audio.output_frame(pcm.den) : pcm.den};
                frames = cli::movie_frames(*elapsed, duration, clock, rate);
                *elapsed += duration;
                if (silent) {
                    timeline.silence += static_cast<std::uint64_t>(frames);
                    return;
                }
            }
            // The movie clock determines how many frames to request.
            // Validate the source interval independently of that rounding.
            window = edit_window(start, duration, media, clock, pcm, &minimum);
            if (elapsed) {
                if (frames > INT64_MAX - window.begin) throw std::runtime_error("MP4 edit exceeds PCM sample clock");
                window.end = window.begin + frames;
            }
        }
        timeline.minimum_frames = std::max(timeline.minimum_frames, minimum);
        source_selected |= window.begin < window.end;
        window = {audio.output_frame(window.begin), audio.output_frame(window.end)};
        if (window.begin < window.end) {
            // TrueHD resumes each backward edit from a decoder checkpoint.
            // DTS retains a flat list for placement on a seekable output.
            if (!split_passes || (timeline.replays.empty() &&
                (timeline.windows.empty() || window.begin >= timeline.windows.back().media.end))) {
                timeline.windows.push_back({window, timeline.silence});
            } else {
                if (timeline.replays.empty() || window.begin < timeline.replays.back().back().media.end)
                    timeline.replays.emplace_back();
                timeline.replays.back().push_back({window, timeline.silence});
            }
        }
    }
};

struct TruehdSegment {
    unsigned skip;
    std::optional<std::int64_t> pts{};
    std::uint16_t next_clock{};

    // A natural wrap can look like a new programme, even after losing whole
    // AUs. Compare the missing samples allowed by timestamp quantization
    // with the 16-bit clock. AU alignment repeats after one common period.
    bool possible_wrap(std::int64_t elapsed, std::int64_t samples, Base clock,
                       const TrackClock& audio) const {
        if (!next_clock) return true;
        const auto lo = rescale(elapsed - 1, clock, audio.pcm, Round::up);
        const auto hi = rescale(saturating_add(elapsed, 1), clock, audio.pcm, Round::down);
        if (lo < 0 || hi < 0) throw std::runtime_error("Matroska timestamp exceeds PCM clock");
        constexpr unsigned wrap = 1u << 16;
        const auto lower = static_cast<std::uint64_t>(lo - samples);
        const auto upper = static_cast<std::uint64_t>(hi - samples);
        const auto limit = std::min(upper, lower + std::lcm(wrap, audio.frames_per_au) - 1);
        const auto first = (lower + next_clock + wrap - 1) / wrap * wrap - next_clock;
        for (auto missing = first; missing <= limit; missing += wrap)
            if (missing % audio.frames_per_au == 0) return true;
        return false;
    }

    // A fresh probe checks the complete first AU, including the restart
    // clocks in each substream, before accepting a programme boundary.
    bool begin(const auto& read_restart, std::int64_t pos, std::int64_t stamp, bool first, unsigned rate) {
        ooa::TruehdProbe probe;
        const auto head = read_restart(probe);
        if (head.status != ooa::TruehdStatus::unit_ready || probe.presentations().sample_rate != rate ||
            (!first && (head.unit.output_sample ||
                std::ranges::any_of(head.unit.restart, [](const auto& r) { return r.previous_check != 0; }))))
            throw ooa::container::ReadError({ooa::container::Status::invalid_data, static_cast<std::uint64_t>(pos),
                                             "expected independent TrueHD restart"});
        if (!first) {
            if (!skip) return false;
            --skip;
        }
        next_clock = static_cast<std::uint16_t>(head.unit.output_sample);
        if (!skip) pts = stamp;
        return true;
    }
};

// Preserve coded history through hidden intervals and queue the audible
// runs until the decoder or a delayed render filter returns those frames.
struct Playback {
    TrackClock audio_clock{};
    Timeline timeline;
    std::optional<TruehdSegment> segment;
    bool ended{};
    std::int64_t position{}, packet_frames{};
    struct BlockAnchor {
        std::int64_t pts{INT64_MIN}, sample{};
        std::optional<std::int64_t> continuation{};
    };
    BlockAnchor anchor;
    struct Run {
        std::int64_t frames;
        bool keep;
        std::uint64_t silence_before;
    };
    std::deque<Run> pending;
    std::uint64_t silence_taken{};
    // A plain MP4 track duration can end inside the last packet, which
    // then plays only up to this sample.
    std::int64_t audible_end{INT64_MAX};

    // At 10 kHz a 40-frame AU at 48 kHz uses 8 or 9 ticks. A rounded
    // endpoint is a cut only below the floor of the absolute coded time.
    void set_media_duration(std::int64_t duration, Base media, std::int64_t frames) {
        const auto pcm = audio_clock.pcm;
        if (duration > 0 && duration < rescale(frames, pcm, media, Round::down))
            audible_end = audio_clock.output_frame(rescale(duration, media, pcm, Round::up));
    }

    // A continuation-only Block shares the nominal endpoint of the last
    // Block with AU starts. Check both that endpoint and the adjacent PTS:
    // one tick of quantization cannot accrue again on every continuation.
    bool block_gap(const BlockAnchor& from, std::int64_t pos, std::int64_t pts,
                   std::int64_t sample, Base clock, bool aligned) const {
        const auto ahead = [&](std::int64_t start, std::int64_t samples) {
            const auto elapsed = saturating_sub(pts, start);
            const auto pcm = audio_clock.pcm;
            const bool gap = compare_samples(saturating_sub(elapsed, 1), clock, samples, pcm) > 0;
            if ((gap && (!segment || segment->possible_wrap(elapsed, samples, clock, audio_clock))) ||
                compare_samples(saturating_add(elapsed, 1), clock, samples, pcm) < 0)
                throw ooa::container::ReadError({ooa::container::Status::invalid_data, static_cast<std::uint64_t>(pos),
                                                 "discontinuous Matroska " + audio_clock.codec + " timeline"});
            return gap;
        };
        const bool gap = ahead(from.pts, sample - from.sample);
        // Either timestamp may reveal a missing AU at a natural clock wrap.
        const bool adjacent_gap = from.continuation && ahead(*from.continuation, 0);
        if ((gap || adjacent_gap) && !aligned)
            throw ooa::container::ReadError({ooa::container::Status::invalid_data, static_cast<std::uint64_t>(pos),
                                             "TrueHD AU continues across a programme boundary"});
        return gap || adjacent_gap;
    }

    bool check_block_clock(std::int64_t pos, std::int64_t pts, Base clock, bool aligned, const auto& read_restart) {
        const bool first = anchor.pts == INT64_MIN;
        const bool gap = !first && block_gap(anchor, pos, pts, position, clock, aligned);
        if (segment && (first || gap))
            return segment->begin(read_restart, pos, pts, first, static_cast<unsigned>(audio_clock.pcm.den));
        return true;
    }

    void append(std::int64_t count, bool keep, std::uint64_t silence_before = 0) {
        if (!count) return;
        if (!pending.empty() && pending.back().keep == keep && pending.back().silence_before == silence_before)
            pending.back().frames += count;
        else pending.push_back({count, keep, silence_before});
    }

    // Queue [cursor, last) against the current pass. Samples outside
    // [first, last) stay hidden. Returns the end of the last kept run.
    std::int64_t cover(std::int64_t cursor, std::int64_t first, std::int64_t last) {
        auto& windows = timeline.windows;
        while (!windows.empty() && windows.front().media.begin < last) {
            const auto& [window, silence] = windows.front();
            const auto begin = std::max({cursor, first, window.begin});
            const auto end = std::min(last, window.end);
            if (begin < end) {
                append(begin - cursor, false);
                append(end - begin, true, silence);
                cursor = end;
            }
            if (window.end > last) break;
            windows.pop_front();
        }
        return cursor;
    }

    // The current pass has queued and handed out its last kept sample.
    bool pass_done() const {
        return timeline.windows.empty() && std::ranges::none_of(pending, &Run::keep);
    }

    // Start the next pass, or the final hidden run when none is left. A
    // worker restored at media frame from has already decoded the
    // container through frontier. It emits delay frames that precede from
    // on the compensated clock, then the samples of [from, frontier).
    void replay(std::int64_t from, std::int64_t frontier, unsigned delay) {
        pending.clear();
        timeline.windows.clear();
        if (!timeline.replays.empty()) {
            const auto& pass = timeline.replays.front();
            timeline.windows.assign(pass.begin(), pass.end());
            timeline.replays.pop_front();
        }
        append(delay, false);
        const auto last = std::min(frontier, audible_end);
        const auto cursor = from < last ? cover(from, from, last) : from;
        append(frontier - cursor, false);
    }

    std::vector<std::int64_t> replay_starts() const {
        std::vector<std::int64_t> starts;
        for (const auto& pass : timeline.replays) starts.push_back(pass.front().media.begin);
        return starts;
    }

    AudioSlice take(unsigned frames) {
        if (pending.empty()) throw std::runtime_error("PCM exceeds " + audio_clock.codec + " container timeline");
        auto& run = pending.front();
        const auto count = static_cast<unsigned>(std::min<std::int64_t>(frames, run.frames));
        const auto keep = run.keep;
        // Only a delivered sample consumes its preceding silence. Queued
        // encoder padding may disappear when a worker finishes or replays.
        const auto silence = keep ? run.silence_before - silence_taken : 0;
        silence_taken += silence;
        run.frames -= count;
        if (!run.frames) pending.pop_front();
        return {count, keep, silence};
    }
};
} // namespace cli::timing
