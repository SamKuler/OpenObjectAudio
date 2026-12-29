// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "playback.hpp"
#include "truehd_cache.hpp"
#include <ooa/truehd_seek.hpp>
#include <array>
#include <utility>

namespace ooa::io {

// Only the active programme owns checkpoints and rendered PCM. A seek
// into a different one prepares a fresh worker before replacing it.
class TruehdProgramme {
    using Cursor = TruehdSeekIndex::Cursor;
    TruehdSeekIndex index_;
    const TruehdMap& map_;
    TruehdSource& source_;
    const ooa_io_info& info_;
    ooa_io_stats& stats_;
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

    template<class Visit>
    void decode(Cursor& cursor, uint64_t start, uint64_t count, Visit visit,
                ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        uint64_t n;
        try {
            n = index_.read_next(cursor, start, count, 1, map_.bytes,
                [&](uint64_t offset, std::span<uint8_t> bytes) {
                    source_.read_at(map_, offset, bytes);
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
        if (map_.missing_oamd)
            fail(OOA_BINDING_UNRESOLVED, "truehd_read", "missing_embedded_oamd", map_.bytes);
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
    TruehdProgramme(TruehdSeekIndex index, const TruehdMap& map, TruehdSource& source,
                    const ooa_io_info& info, ooa_io_stats& stats)
        : index_(std::move(index)), map_(map), source_(source), info_(info), stats_(stats) {}

    const TruehdMap& map() const { return map_; }
    size_t checkpoints() const { return index_.checkpoints(); }

    const ooa_truehd_block& first_block() {
        prepare(active_.cursor, 0);
        return active_.cursor.block();
    }

    void finish() { prepare(active_.cursor, map_.coded_frames); }

    template<class Verify>
    void seek(uint64_t target, ooa_io_cancel cancel, void* user, Verify verify) {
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
    }

    template<class Accept>
    uint32_t take(uint64_t position, uint64_t limit, Accept accept) {
        const auto [start, length] = interval(position);
        auto n = static_cast<uint32_t>(std::min<uint64_t>({limit, length, capacity}));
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
        return n;
    }
};

class TruehdPlayback {
    const ooa_api_v1& api_;
    ooa_truehd_config config_;
    std::vector<float> left_filters_, right_filters_;
    ooa_io_info info_ = sized<ooa_io_info>();
    ooa_io_stats stats_ = sized<ooa_io_stats>();
    std::vector<TruehdMap> maps_;
    TruehdSource source_;
    std::unique_ptr<TruehdProgramme> current_;
    uint64_t position_{};
    std::exception_ptr failure_;

    static ooa_truehd_config settings(const ooa_io_config& options) {
        if (options.programme && options.programme != OOA_TRUEHD_FOURTH)
            fail(OOA_UNSUPPORTED, "select_programme", "file rendering requires the fourth TrueHD presentation");
        auto config = sized<ooa_truehd_config>();
        config.presentation = OOA_TRUEHD_FOURTH;
        config.required_flags = options.truehd_render_flags;
        config.assume_au_offset = options.truehd_assume_au_offset;
        config.binaural_left_acn = options.binaural_left_acn;
        config.binaural_right_acn = options.binaural_right_acn;
        config.binaural_values_per_ear = options.binaural_values_per_ear;
        config.binaural_sample_rate = options.binaural_sample_rate;
        config.layout = options.layout;
        config.native_profile_known = options.native_profile_known;
        config.native_profile = options.native_profile;
        if (options.layout == OOA_LAYOUT_CUSTOM) {
            config.layout = OOA_TRUEHD_CUSTOM;
            config.speakers = options.speakers;
        }
        config.epoch = 1;
        return config;
    }

    const TruehdMap& locate(uint64_t target) const {
        if (!info_.frame_count) return current_->map(); // EOF on the format source
        return *std::prev(std::ranges::upper_bound(maps_, target, {}, &TruehdMap::first_frame));
    }

    auto worker(const TruehdMap& map, TruehdSeekIndex index) {
        return std::make_unique<TruehdProgramme>(std::move(index), map, source_, info_, stats_);
    }

public:
    TruehdPlayback(const ooa_api_v1& api, const std::filesystem::path& path, const FileIdentity& id,
                   const ooa_io_config& options, const std::filesystem::path& cache_path,
                   std::optional<uint32_t> movie, std::span<const TruehdMap::Gap> gaps, cli::Outputs* batch,
                   uint64_t start)
        : api_(api), config_(settings(options)), source_(path) {
        TruehdSeekIndex index(api, config_);
        // truehd_create has validated both banks. Later programmes and
        // recovery after a failed read need a fresh index after open returns.
        if (const auto count = config_.binaural_values_per_ear) {
            left_filters_.assign(config_.binaural_left_acn, config_.binaural_left_acn + count);
            right_filters_.assign(config_.binaural_right_acn, config_.binaural_right_acn + count);
            config_.binaural_left_acn = left_filters_.data();
            config_.binaural_right_acn = right_filters_.data();
        }
        maps_ = cache::get(path, id, options, cache_path, movie, api, stats_, batch);
        for (auto& map : maps_) {
            // Each programme restarts its own decimator, even after an odd
            // number of valid source samples. Disk maps retain source rates.
            if ((options.truehd_render_flags & OOA_TRUEHD_BINAURAL_96K) && map.rate == 96000)
                map.to_headphone_clock(gaps);
            map.first_frame = info_.frame_count;
            if (map.frames > uint64_t{INT64_MAX} - map.first_frame)
                fail(OOA_CORRUPT, "index", "TrueHD playback clock overflow");
            info_.frame_count += map.frames;
        }
        // A fully trimmed programme contributes no filter state. When
        // every programme vanishes, keep the candidates for format discovery.
        if (info_.frame_count) std::erase_if(maps_, [](const auto& m) { return !m.frames; });
        // A host may seek directly to a later programme. Derive the output
        // order from a bound one, even when the first has signals only.
        const auto format = std::ranges::find(maps_, false, &TruehdMap::missing_oamd);
        if (format == maps_.end())
            fail(OOA_BINDING_UNRESOLVED, "truehd_open", "missing_embedded_oamd", maps_.front().bytes);
        // A range export can discover its layout in the requested
        // programme without applying controls from an earlier one.
        const auto& initial = start && start < info_.frame_count ? locate(start) : *format;
        current_ = worker(initial, std::move(index));
        const auto& first = current_->first_block();
        if (!first.channels || first.channels > std::size(info_.speakers) || first.sample_rate != maps_.front().rate)
            fail(OOA_CORRUPT, "truehd_open", "inconsistent TrueHD render format");
        info_.stream = maps_.front().stream;
        info_.programme = OOA_TRUEHD_FOURTH;
        info_.layout = options.layout;
        info_.sample_rate = first.sample_rate;
        info_.frame_count_known = 1;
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
        out.checkpoints = current_->checkpoints();
        return out;
    }

    // Ending an export at a splice and reading through the same splice
    // both drain the previous programme, including a hidden terminal AU.
    void finish_if_complete() {
        const auto& map = current_->map();
        if (position_ == map.first_frame + map.frames) current_->finish();
    }

    template<class Verify>
    void seek(uint64_t target, ooa_io_cancel cancel, void* user, Verify verify) {
        if (target > info_.frame_count) fail(OOA_INVALID_ARGUMENT, "seek", "sample beyond end of file");
        const auto& map = locate(target);
        const auto local = target - map.first_frame;
        if (&current_->map() == &map && !failure_) {
            current_->seek(local, cancel, user, verify);
        } else {
            auto candidate = worker(map, TruehdSeekIndex(api_, config_));
            candidate->seek(local, cancel, user, verify);
            current_ = std::move(candidate);
        }
        position_ = target;
        failure_ = {};
    }

    template<class Accept>
    uint32_t take(uint64_t limit, Accept accept) {
        if (failure_) std::rethrow_exception(failure_);
        try {
            finish_if_complete();
            if (position_ == info_.frame_count) return 0;
            const auto& map = locate(position_);
            if (&map != &current_->map()) current_ = worker(map, TruehdSeekIndex(api_, config_));
            const auto n = current_->take(position_ - map.first_frame, limit, accept);
            position_ += n;
            return n;
        } catch (...) {
            failure_ = std::current_exception();
            throw;
        }
    }
};

} // namespace ooa::io
