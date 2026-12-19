// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>
#ifdef OOA_TRUEHD_CONTAINERS
#include "packet_seek_source.hpp"
#include "truehd_container.hpp"
#include <map>
#endif

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>

struct TruehdRange {
    std::optional<unsigned> stream, segment;
    std::optional<std::uint64_t> start, frames;

    bool parse(std::string_view key, std::string_view value) {
        std::uint64_t n;
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, n);
        if (result.ec != std::errc{} || result.ptr != end) return false;
        if (key == "--start-sample" && !start) start = n;
        else if (key == "--frames" && n && !frames) frames = n;
#ifdef OOA_TRUEHD_CONTAINERS
        else if (key == "--stream" && !stream && n <= std::numeric_limits<unsigned>::max())
            stream = static_cast<unsigned>(n);
        else if (key == "--segment" && !segment && n <= std::numeric_limits<unsigned>::max())
            segment = static_cast<unsigned>(n);
#endif
        else return false;
        return true;
    }
};

// Feed the worker every coded AU, including preroll and samples hidden by
// edits. Only the audible runs advance the user's file-relative range.
class TruehdInput {
public:
    TruehdInput(std::ifstream& input, const char* path, const TruehdRange& range)
        : input_(input), skip_(range.start.value_or(0)), limit_(range.frames) {
#ifdef OOA_TRUEHD_CONTAINERS
        if (range.stream || range.segment || TruehdContainer::recognizes(input)) {
            container_.emplace(path, range.stream, range.segment);
            leading_ = silence_ = static_cast<std::uint64_t>(container_->leading_silence());
            starts_ = container_->replay_starts();
            if (!starts_.empty()) {
                targets_ = starts_;
                std::ranges::sort(targets_);
                const auto [end, last] = std::ranges::unique(targets_);
                targets_.erase(end, last);
                bytes_.emplace(input_, container_->matroska());
                points_.resize(1); // The parked frontier worker.
            }
        }
#else
        (void)path;
#endif
    }

#ifdef OOA_TRUEHD_CONTAINERS
    const TruehdContainer& container() const { return container_.value(); }
#endif

    // Silent output frames before the first decoded frame, ahead of the user range.
    std::uint64_t leading_silence() const { return leading_; }

    std::optional<unsigned> stream_index() const {
#ifdef OOA_TRUEHD_CONTAINERS
        if (container_) return container_->stream_index();
#endif
        return {};
    }

    // MP4 edits that repeat media or go back to it. The worker must then
    // support next(save, restore). save(id) keeps a copy of the worker as
    // it is now. restore(id) replaces the worker with a copy of a saved one.
    bool replays() const {
#ifdef OOA_TRUEHD_CONTAINERS
        return !starts_.empty();
#else
        return false;
#endif
    }

    // Decode the coded track once and ignore MP4 edits that replay media,
    // for reports that export no samples.
    void skip_replays() {
#ifdef OOA_TRUEHD_CONTAINERS
        starts_.clear();
#endif
    }

    // Output frames by which the worker trails its input, from its first block.
    void delay(unsigned frames) { delay_ = frames; }

    // After an empty next(): whether the worker reached the end of the track
    // and must finish. Otherwise the output is complete without it.
    bool at_end() const { return at_end_; }

    // After the worker finished: whether a replay needs another worker.
    bool more() const {
#ifdef OOA_TRUEHD_CONTAINERS
        return pass_ < starts_.size();
#else
        return false;
#endif
    }

    template<class Save, class Restore>
    std::span<const std::uint8_t> next(Save save, Restore restore) {
#ifdef OOA_TRUEHD_CONTAINERS
        if (!starts_.empty()) return replay(save, restore);
#else
        (void)save;
        (void)restore;
#endif
        return next();
    }

    std::span<const std::uint8_t> next() {
#ifdef OOA_TRUEHD_CONTAINERS
        if (!starts_.empty()) throw std::runtime_error("this tool cannot replay repeated MP4 edits");
        if (container_) {
            const auto bytes = container_->next();
            at_end_ = bytes.empty();
            return bytes;
        }
#endif
        input_.read(reinterpret_cast<char*>(chunk_.data()), chunk_.size());
        if (input_.bad()) throw std::runtime_error("FBA read error");
        at_end_ = !input_.gcount();
        return std::span(chunk_).first(static_cast<std::size_t>(input_.gcount()));
    }

    // write(first, count) exports decoded frames. fill(count) exports
    // silence: a leading MP4 empty edit plays before the first decoded
    // frame, on the same file-relative range.
    template<class Write, class Fill>
    bool select(unsigned frames, Write write, Fill fill) {
        while (silence_) {
            const auto count = static_cast<unsigned>(std::min<std::uint64_t>(silence_, 1u << 16));
            silence_ -= count;
            if (!emit(count, [&](unsigned, unsigned n) { return fill(n); })) return false;
        }
        for (unsigned offset = 0; offset < frames;) {
            unsigned count = frames - offset;
#ifdef OOA_TRUEHD_CONTAINERS
            if (container_) {
                const auto run = container_->take(count);
                count = run.frames;
                if (!run.keep) {
                    offset += count;
                    continue;
                }
            }
#endif
            if (!emit(count, [&](unsigned skip, unsigned n) { return write(offset + skip, n); })) return false;
            offset += count;
        }
        return true;
    }

    std::uint64_t written() const {
        if (!written_ || (limit_ && *limit_ != written_)) throw std::runtime_error("range_out_of_bounds");
        return written_;
    }

private:
#ifdef OOA_TRUEHD_CONTAINERS
    // Each later pass restores the worker saved before the packet holding
    // its first sample, then rereads the elementary stream from there. The
    // replay preroll is therefore under one packet plus the worker delay.
    // The worker that reached the furthest packet is parked while others
    // replay, and resumes after the last pass so the whole track is still
    // decoded and checked once.
    template<class Save, class Restore>
    std::span<const std::uint8_t> replay(Save& save, Restore& restore) {
        auto& demux = *container_;
        if (!final_ && (finished_ || demux.pass_done())) {
            const auto frontier = demux.media_position();
            if (pass_ < starts_.size()) {
                const auto found = saved_.find(starts_[pass_++]);
                if (found == saved_.end()) throw std::runtime_error("MP4 edit extends past the audio track");
                if (!replaying_ && !ended_) {
                    save(0u);
                    points_[0] = {frontier, logical_};
                }
                const auto point = points_[found->second];
                restore(found->second);
                demux.replay(point.media, frontier, delay_);
                cursor_ = point.byte;
                replaying_ = true;
                finished_ = false;
                farthest_ = std::max<std::uint64_t>(farthest_, static_cast<std::uint64_t>(frontier - point.media));
                preroll_ = std::max<std::uint64_t>(preroll_, static_cast<std::uint64_t>(found->first - point.media));
            } else {
                final_ = true;
                if (ended_) {
                    at_end_ = false;
                    return {};
                }
                if (replaying_) restore(0u);
                replaying_ = false;
                demux.replay(frontier, frontier, delay_);
            }
        }
        if (replaying_) {
            if (cursor_ < logical_) {
                // Whole AUs only, so a worker that stops here holds no partial AU.
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(chunk_.size(), logical_ - cursor_));
                auto bytes = std::span(chunk_).first(n);
                bytes_->read_at(cursor_, bytes);
                std::size_t whole = 0;
                while (n - whole >= 2) {
                    const auto size = 2u * (((bytes[whole] << 8) | bytes[whole + 1]) & 0xfffu);
                    if (size < 4 || size > n - whole) break;
                    whole += size;
                }
                if (!whole) throw std::runtime_error("invalid TrueHD AU in MP4 replay");
                cursor_ += whole;
                return bytes.first(whole);
            }
            // This worker has caught up with the parked one.
            replaying_ = false;
        }
        if (!ended_) {
            const auto packet = demux.next();
            if (!packet.empty()) {
                const auto end = demux.media_position();
                const auto first = end - demux.packet_samples();
                std::optional<unsigned> id;
                while (next_target_ < targets_.size() && targets_[next_target_] < end) {
                    const auto target = targets_[next_target_++];
                    if (target < first) continue;
                    if (!id) {
                        id = static_cast<unsigned>(points_.size());
                        save(*id);
                        points_.push_back({first, logical_});
                    }
                    saved_.emplace(target, *id);
                }
                bytes_->add(demux.packet_position(), packet);
                logical_ += packet.size();
                return packet;
            }
            ended_ = true;
        }
        at_end_ = finished_ = true;
        return {};
    }

    struct Point {
        std::int64_t media;
        std::uint64_t byte;
    };
    std::vector<std::int64_t> starts_, targets_;
    std::vector<Point> points_;
    std::map<std::int64_t, unsigned> saved_;
    std::optional<cli::PacketSeekSource> bytes_;
    std::size_t pass_{}, next_target_{};
    std::uint64_t logical_{}, cursor_{}, farthest_{}, preroll_{};
    bool replaying_{}, ended_{}, finished_{}, final_{};
#endif

public:
    // Replay statistics: saved worker states, and the furthest distance in
    // media frames from the decoded frontier back to a replay start.
    std::size_t replay_points() const {
#ifdef OOA_TRUEHD_CONTAINERS
        return points_.empty() ? 0 : points_.size() - 1;
#else
        return 0;
#endif
    }
    std::uint64_t replay_distance() const {
#ifdef OOA_TRUEHD_CONTAINERS
        return farthest_;
#else
        return 0;
#endif
    }
    // The most media frames decoded and hidden before a replay start.
    std::uint64_t replay_preroll() const {
#ifdef OOA_TRUEHD_CONTAINERS
        return preroll_;
#else
        return 0;
#endif
    }

private:
    // Apply the user range to count consecutive output frames.
    template<class Out>
    bool emit(unsigned count, Out out) {
        const auto skip = static_cast<unsigned>(std::min<std::uint64_t>(skip_, count));
        skip_ -= skip;
        auto n = count - skip;
        if (limit_) n = static_cast<unsigned>(std::min<std::uint64_t>(*limit_ - written_, n));
        if (n && !out(skip, n)) return false;
        written_ += n;
        return true;
    }

    std::ifstream& input_;
    std::uint64_t skip_{}, written_{}, silence_{}, leading_{};
    unsigned delay_{};
    bool at_end_{};
    std::optional<std::uint64_t> limit_;
    std::array<std::uint8_t, 16384> chunk_;
#ifdef OOA_TRUEHD_CONTAINERS
    std::optional<TruehdContainer> container_;
#endif
};
