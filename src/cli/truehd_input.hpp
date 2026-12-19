// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>
#ifdef OOA_TRUEHD_CONTAINERS
#include "truehd_container.hpp"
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

    std::span<const std::uint8_t> next() {
#ifdef OOA_TRUEHD_CONTAINERS
        if (container_) return container_->next();
#endif
        input_.read(reinterpret_cast<char*>(chunk_.data()), chunk_.size());
        if (input_.bad()) throw std::runtime_error("FBA read error");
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
    std::optional<std::uint64_t> limit_;
    std::array<std::uint8_t, 16384> chunk_;
#ifdef OOA_TRUEHD_CONTAINERS
    std::optional<TruehdContainer> container_;
#endif
};
