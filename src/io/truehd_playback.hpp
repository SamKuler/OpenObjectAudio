// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "playback.hpp"
#include "truehd_cache.hpp"
#include <ooa/truehd_seek.hpp>
#include <array>
#include <utility>

namespace ooa::io {

class TruehdPlayback {
    using Cursor = TruehdSeekIndex::Cursor;
    ooa_io_info info_ = sized<ooa_io_info>();
    ooa_io_stats stats_ = sized<ooa_io_stats>();
    TruehdSeekIndex index_;
    TruehdMap map_;
    TruehdSource source_;
    uint64_t position_{};
    std::exception_ptr failure_;
    static constexpr uint32_t capacity = 2048;

    // Keep one previous worker for transactional seeks. Each holds a small
    // contiguous window on the coded clock, shared across repeated edits.
    struct Window {
        Cursor cursor;
        uint64_t first{}, end{};
        std::vector<float> samples;
        bool contains(uint64_t frame) const { return first <= frame && frame < end; }
    };
    Window active_, spare_;

    static ooa_truehd_config settings(const ooa_io_config& options) {
        if (options.programme && options.programme != OOA_TRUEHD_FOURTH)
            fail(OOA_UNSUPPORTED, "select_programme", "file rendering requires the fourth TrueHD presentation");
        auto config = sized<ooa_truehd_config>();
        config.presentation = OOA_TRUEHD_FOURTH;
        config.required_flags = options.truehd_render_flags;
        config.assume_au_offset = options.truehd_assume_au_offset;
        config.layout = options.layout;
        if (options.layout == OOA_LAYOUT_CUSTOM) {
            config.layout = OOA_TRUEHD_CUSTOM;
            config.speakers = options.speakers;
            config.native_profile_known = 1;
            config.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
        }
        config.epoch = 1;
        return config;
    }

    template<class Visit>
    void decode(Cursor& cursor, uint64_t start, uint64_t count, Visit visit,
                ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        uint64_t n;
        try {
            n = index_.read_next(cursor, start, count, 1, map_.bytes,
                [&](uint64_t offset, std::span<uint8_t> bytes) {
                    source_.read_at(offset, bytes);
                    stats_.read_bytes += bytes.size();
                }, visit, [&] { check_cancel(cancel, user); });
        } catch (...) {
            stats_.preroll_frames += cursor.last_preroll();
            throw;
        }
        stats_.preroll_frames += cursor.last_preroll();
        if (n != count) fail(OOA_TRUNCATED, "truehd_read", "short TrueHD media interval");
    }

    // Upper bound on audible positions distinguishes repeated edits that
    // reference the same coded frames. Silence consumes no decoder samples.
    std::pair<uint64_t, uint64_t> interval(uint64_t position) const {
        if (position == map_.frames) return {map_.coded_frames, 0};
        const auto end = std::ranges::upper_bound(map_.runs, position, {}, &TruehdMap::Run::first);
        const auto& run = *std::prev(end);
        const auto last = end == map_.runs.end() ? map_.frames : end->first;
        return {run.coded == TruehdMap::silence ? run.coded : run.coded + (position - run.first), last - position};
    }

    void prepare(Cursor& cursor, uint64_t start, ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        decode(cursor, start, 0, [](const ooa_truehd_block&, unsigned, unsigned) {}, cancel, user);
        if (start == map_.coded_frames && index_.decoded_frames() != start)
            fail(OOA_CORRUPT, "truehd_read", "indexed TrueHD length differs from decoder output");
    }

    void collect(Window& window, uint64_t start, uint32_t count, bool preroll = false,
                 ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        window.samples.resize(info_.channels * capacity);
        if (start != window.end || start - window.first + count > capacity)
            window.first = window.end = start;
        decode(window.cursor, start, count, [&](const ooa_truehd_block& block, uint32_t first, uint32_t frames) {
            const auto offset = window.end - window.first;
            for (uint32_t i = 0; i < info_.channels; ++i)
                std::copy_n(block.planes[i] + first, frames, window.samples.data() + i * capacity + offset);
            window.end += frames;
            if (preroll) stats_.preroll_frames += frames;
        }, cancel, user);
    }

    Window seek_window(uint64_t start, ooa_io_cancel cancel, void* user) {
        auto candidate = std::exchange(spare_, {});
        if (candidate.contains(start)) return candidate;

        // For backwards scrubbing, keep up to half a window of the required
        // preroll. Leave the rest for reads from the requested position.
        if (start < active_.first) {
            const auto earliest = start - std::min<uint64_t>(start, capacity / 2);
            auto from = std::max(earliest, index_.checkpoint_frame(start));
            if (candidate.end <= start) from = std::max(from, candidate.end);
            if (from < start)
                collect(candidate, from, static_cast<uint32_t>(start - from), true, cancel, user);
        }
        prepare(candidate.cursor, start, cancel, user);
        if (candidate.end != start) candidate.first = candidate.end = start;
        return candidate;
    }

public:
    TruehdPlayback(const ooa_api_v1& api, const std::filesystem::path& path, const FileIdentity& id,
                   const ooa_io_config& options, const std::filesystem::path& cache_path,
                   std::optional<uint32_t> movie, std::span<const TruehdMap::Gap> gaps, cli::Outputs* batch)
        : index_(api, settings(options)),
          map_(cache::get(path, id, options.stream, cache_path, movie, api,
                          options.truehd_render_flags != 0, stats_, batch)),
          source_(path, map_) {
        // The persistent index always uses source samples. TruehdSeekIndex
        // reads delay-compensated output frames, including the final AU.
        if (options.layout == OOA_BINAURAL && map_.rate == 96000) map_.to_headphone_clock(gaps);
        prepare(active_.cursor, 0);
        const auto& first = active_.cursor.block();
        if (!first.channels || first.channels > std::size(info_.speakers) || first.sample_rate != map_.rate)
            fail(OOA_CORRUPT, "truehd_open", "inconsistent TrueHD render format");
        info_.stream = map_.stream;
        info_.programme = OOA_TRUEHD_FOURTH;
        info_.layout = options.layout;
        info_.sample_rate = first.sample_rate;
        info_.frame_count_known = 1;
        info_.frame_count = map_.frames;
        info_.channels = first.channels;
        if (options.layout == OOA_LAYOUT_CUSTOM) {
            if (first.channels != options.speakers.count)
                fail(OOA_CORRUPT, "truehd_open", "TrueHD output differs from the requested layout");
            std::copy_n(static_cast<const ooa_speaker*>(options.speakers.data), first.channels, info_.speakers);
            return;
        }
        for (uint32_t i = 0; i < first.channels; ++i) {
            auto& speaker = info_.speakers[i];
            speaker.struct_size = sizeof(speaker);
            speaker.role = options.layout == OOA_BINAURAL ? static_cast<uint32_t>(i ? OOA_FRONT_RIGHT : OOA_FRONT_LEFT)
                                                         : first.speaker_roles[i];
        }
    }

    const ooa_io_info& info() const { return info_; }
    uint64_t position() const { return position_; }
    ooa_io_stats stats() const {
        auto out = stats_;
        out.written_size = out.required_size = sizeof(out);
        out.checkpoints = index_.checkpoints();
        return out;
    }

    void finish() { prepare(active_.cursor, map_.coded_frames); }

    template<class Verify>
    void seek(uint64_t target, ooa_io_cancel cancel, void* user, Verify verify) {
        if (target > map_.frames) fail(OOA_INVALID_ARGUMENT, "seek", "sample beyond end of file");
        const auto start = interval(target).first;
        const bool change = start != TruehdMap::silence && !active_.contains(start);
        Window candidate;
        if (change) candidate = seek_window(start, cancel, user);
        check_cancel(cancel, user);
        verify();
        if (change) {
            spare_ = std::move(active_);
            active_ = std::move(candidate);
        }
        position_ = target;
        failure_ = {};
    }

    template<class Accept>
    uint32_t take(uint64_t limit, Accept accept) {
        if (failure_) std::rethrow_exception(failure_);
        try {
            const auto [start, length] = interval(position_);
            auto n = static_cast<uint32_t>(std::min<uint64_t>({limit, length, capacity}));
            if (!n) {
                // Edits can hide the last coded AU or replay an earlier range.
                // A clean EOF includes validation of the original media tail.
                finish();
                return 0;
            }
            std::array<cli::Plane, std::size(ooa_io_info{}.speakers)> planes;
            if (start == TruehdMap::silence) {
                static constexpr float silence[capacity]{};
                std::fill_n(planes.begin(), info_.channels, cli::Plane{silence, 1});
            } else {
                if (start < active_.first || (!active_.contains(start) && spare_.contains(start)))
                    std::swap(active_, spare_);
                if (!active_.contains(start)) collect(active_, start, n);
                const auto offset = start - active_.first;
                n = static_cast<uint32_t>(std::min<uint64_t>(n, active_.end - start));
                for (uint32_t i = 0; i < info_.channels; ++i)
                    planes[i] = {active_.samples.data() + i * capacity + offset, 1};
            }
            accept(std::span<const cli::Plane>(planes).first(info_.channels), 0, n);
            position_ += n;
            return n;
        } catch (...) {
            active_ = {};
            failure_ = std::current_exception();
            throw;
        }
    }
};

} // namespace ooa::io
