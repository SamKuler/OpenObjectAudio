// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ooa {

// Host-side adapter over the ABI 1.7 worker; head poses need ABI 1.106.
// ABI 1.107 copies a custom target during construction. Use append/finish to build
// an index during playback, or read_next to decode an immutable FBA stream
// on demand. The caller owns byte storage and applies container edits.
// Seek positions and checkpoint intervals are PCM frames at sample_rate().
// Pass OOA_TRUEHD_RENDER_96K for 96 kHz speaker output (ABI 1.111) or
// OOA_TRUEHD_FOURTH_96K for fourth-presentation signals (ABI 1.110).
// OOA_TRUEHD_BINAURAL_96K (ABI 1.114) accepts 48 or 96 kHz input. Its
// poses, seeks and delays use 48 kHz output frames. Each non-tail block
// also reports source_sample_rate, source_sample and source_frames.
// OOA_TRUEHD_EXTERNAL_FILTERS (ABI 1.134) copies both banks at creation.
// For a 96 kHz bank, use this flag without OOA_TRUEHD_BINAURAL_96K:
// poses, seeks and delays then count native 96 kHz samples.
// Include the selected Evolution clock in both the render capability
// query and config.required_flags when the encoder's convention is known.
class TruehdSeekIndex {
    using Reader = std::unique_ptr<ooa_truehd_reader, decltype(ooa_api_v1::truehd_destroy)>;
    struct Checkpoint {
        std::uint64_t frame, byte;
        Reader reader;
    };

public:
    struct Cost {
        std::uint64_t preroll_frames, bytes_read;
    };

    struct Error : std::runtime_error {
        ooa_status status;
        ooa_diagnostic diagnostic;

        explicit Error(ooa_status code, ooa_diagnostic d = {})
            : std::runtime_error(d.message ? std::string(d.message) +
                  (d.byte_known ? " at elementary byte " + std::to_string(d.source_byte_offset) : "")
                  : "TrueHD worker status " + std::to_string(code)), status(code), diagnostic(d) {
            // The reader owns d.message. The exception owns the text in what().
            diagnostic.message = nullptr;
        }
    };

    // The worker owns the current block. Moving the cursor preserves its
    // borrowed planes, metadata and the unread suffix of the byte window.
    class Cursor {
        friend class TruehdSeekIndex;
        using Buffer = std::array<std::uint8_t, 16384>;
        Reader reader_{nullptr, nullptr};
        const ooa_truehd_reader* origin_{};
        std::unique_ptr<Buffer> buffer_;
        std::span<const std::uint8_t> pending_;
        ooa_truehd_block block_{};
        std::uint64_t epoch_{}, byte_{}, decoded_{}, position_{}, preroll_{};
        std::uint32_t first_{}, limit_{};
        bool ended_{};

    public:
        std::uint64_t last_preroll() const noexcept { return preroll_; }
        // Borrow immediately after read_next(..., count = 0) at a position
        // before EOF. Valid until the next read or destruction of this cursor.
        const ooa_truehd_block& block() const noexcept { return block_; }
    };

    explicit TruehdSeekIndex(ooa_truehd_config config, std::uint64_t interval = 24000,
                             std::size_t max_checkpoints = 128)
        : TruehdSeekIndex(linked_api(), config, interval, max_checkpoints) {}

    TruehdSeekIndex(const ooa_api_v1& api, ooa_truehd_config config, std::uint64_t interval = 24000,
                    std::size_t max_checkpoints = 128)
        : api_(api), interval_(interval), limit_(max_checkpoints) {
        if (!interval || !max_checkpoints)
            throw std::invalid_argument("expected a positive checkpoint interval and budget");
        if (api_.abi_major != 1 || api_.abi_minor < 7 ||
            api_.written_size < offsetof(ooa_api_v1, truehd_diagnostic) + sizeof(api_.truehd_diagnostic) ||
            !api_.truehd_create || !api_.truehd_destroy || !api_.truehd_push || !api_.truehd_finish ||
            !api_.truehd_clone || !api_.truehd_diagnostic)
            throw Error(OOA_ABI_MISMATCH);
        track_head_ = (config.required_flags & OOA_TRUEHD_CLONE_HEAD_POSES) != 0;
        if (track_head_ && (api_.abi_minor < 106 ||
                            api_.written_size < offsetof(ooa_api_v1, truehd_add_head_pose) +
                                                    sizeof(api_.truehd_add_head_pose) ||
                            !api_.truehd_add_head_pose))
            throw Error(OOA_ABI_MISMATCH);
        if (config.layout == OOA_BINAURAL) config.required_flags |= OOA_TRUEHD_CLONEABLE;
        ooa_truehd_reader* worker{};
        check(api_.truehd_create(&config, &worker));
        building_ = Reader(worker, api_.truehd_destroy);
        points_.push_back({0, 0, clone(worker, config.epoch)});
    }

    // ABI 1.106. Set OOA_TRUEHD_CLONE_HEAD_POSES on a binaural index and
    // queue the whole trajectory before the first append or read_next.
    // Unlike the C reader, sample counts index frames: pose.sample == f
    // applies to the sound that read(f, ...) returns. The restart clock
    // origin is known only once the first AU has decoded. Append holds
    // only an incomplete first AU until its restart clock is available.
    // Every checkpoint then sees the same trajectory. Invalid poses throw
    // std::invalid_argument.
    void add_head_pose(const ooa_head_pose& pose) {
        if (!track_head_) throw std::logic_error("TrueHD head poses require OOA_TRUEHD_CLONE_HEAD_POSES");
        if (!building_ || size_ || !held_.empty()) throw std::logic_error("TrueHD head poses must precede input");
        // Validate with the initial worker. Its clock probe never delivers audio.
        const auto status = api_.truehd_add_head_pose(building_.get(), &pose);
        if (status == OOA_INVALID_ARGUMENT) throw std::invalid_argument("invalid TrueHD head pose");
        check(status, building_.get());
        poses_.push_back(pose);
    }

    // Byte zero is the first AU, after any file header. Chunks may
    // split AUs. Each checkpoint pairs the worker with the
    // first byte it has not consumed, even when a chunk contains many AUs.
    void append(std::span<const std::uint8_t> bytes) {
        append(bytes, [](const ooa_truehd_block&) {});
    }

    // A player can deliver sequential PCM on the same pass. Borrowed
    // blocks expire when the visitor returns. Calls are serial.
    template<class Visit>
    void append(std::span<const std::uint8_t> bytes, Visit&& visit) {
        if (!building_) throw std::logic_error("TrueHD index closed");
        if (!poses_.empty() && !bytes.empty()) {
            auto rest = bytes;
            ooa_truehd_block block{};
            while (push(building_.get(), rest, block) == OOA_NEED_INPUT) {
                if (rest.empty()) {
                    held_.insert(held_.end(), bytes.begin(), bytes.end());
                    return;
                }
            }
            resolve(block);
            // Replay the earlier partial AU, then borrow the current span.
            if (!held_.empty()) feed(std::exchange(held_, {}), visit);
        }
        feed(bytes, visit);
    }

    void finish() {
        finish([](const ooa_truehd_block&) {});
    }

    // For sequential delivery the visitor receives the entire headphone
    // tail, including the delayed final samples. Indexed reads below
    // compensate for this latency and exclude the subsequent filter decay.
    template<class Visit>
    void finish(Visit&& visit) {
        if (!building_) throw std::logic_error("TrueHD index closed");
        drain(building_.get(), visit);
        building_.reset();
        total_bytes_ = size_;
        complete_ = true;
    }

    // Output frames for complete source AUs, including samples still in the filter.
    std::uint64_t decoded_frames() const noexcept { return frames_; }
    // Length available for delay-compensated read().
    std::uint64_t frames() const noexcept {
        return complete_ ? frames_ : frames_ - std::min<std::uint64_t>(frames_, delay_);
    }
    std::uint32_t sample_rate() const noexcept { return rate_; }
    std::uint32_t channels() const noexcept { return channels_; }
    std::size_t checkpoints() const noexcept { return points_.size(); }

    // A host can skip an edited-out gap if a later checkpoint lies inside it.
    std::uint64_t checkpoint_frame(std::uint64_t frame) const {
        if (frame >= frames()) throw std::out_of_range("range_out_of_bounds");
        return locate(frame).frame;
    }

    // read_at(offset, span) fills the entire span or throws. The visitor
    // receives (borrowed AU, first, count). The original source byte, sample
    // clock, roles, slots and metadata still describe the original block.
    // Headphone slices may include the beginning of a filter_tail block.
    // Before finish(), only the decoded prefix is available. The full
    // stream's tail and any pending metadata still require validation.
    template<class ReadAt, class Visit>
    Cost read(std::uint64_t start, std::uint64_t count, std::uint64_t epoch,
              ReadAt&& read_at, Visit&& visit) const {
        if (!count || start >= frames() || count > frames() - start)
            throw std::out_of_range("range_out_of_bounds");
        Cursor cursor;
        Cost cost{start - locate(start).frame, 0};
        const auto load = [&](auto offset, auto bytes) {
            read_at(offset, bytes);
            cost.bytes_read += bytes.size();
        };
        const auto next = [&] { advance(cursor, size_, load, [] {}); };
        const auto delivered = pull(cursor, start, count, epoch, next, visit);
        if (delivered != count) throw std::runtime_error("short TrueHD replay");
        return cost;
    }

    // Use on a new index or after finish(). Keep the same immutable
    // source and index for the lifetime of the cursor. Calls are serial.
    // Decode through a range on the delay-compensated PCM clock. Returns
    // the number delivered (short at EOF). Zero count prepares the target
    // AU without delivery. Exactly EOF is valid, past EOF throws.
    // For a transactional seek pass a fresh Cursor, throw from poll() to
    // cancel and move the candidate into place only on success. Discard a
    // failed cursor. The index retains verified checkpoints across attempts.
    template<class ReadAt, class Visit, class Poll>
    std::uint64_t read_next(Cursor& cursor, std::uint64_t start, std::uint64_t count,
                            std::uint64_t epoch, std::uint64_t total_bytes,
                            ReadAt&& read_at, Visit&& visit, Poll&& poll) {
        cursor.preroll_ = 0;
        if (!total_bytes_) {
            if (size_ || !held_.empty()) throw std::logic_error("finish the appended TrueHD input before read_next");
            building_.reset();
            total_bytes_ = total_bytes;
        }
        if (*total_bytes_ != total_bytes) throw std::invalid_argument("TrueHD source size changed");
        poll();
        if (!poses_.empty()) {
            // A cancelled read or failed clock conversion leaves the origin
            // checkpoint and the entire trajectory intact for the next cursor.
            Cursor probe;
            probe.reader_ = clone(points_.front().reader.get(), epoch);
            probe.buffer_ = std::make_unique_for_overwrite<Cursor::Buffer>();
            advance(probe, total_bytes, read_at, poll);
            if (!probe.ended_) resolve(probe.block_);
        }
        const auto next = [&] {
            advance(cursor, total_bytes, read_at, poll);
            if (cursor.ended_ || cursor.block_.filter_tail) {
                complete_ = true;
            } else if (cursor.decoded_ > frames_) {
                // The last AU can be only partly audible or requested. Finish
                // validates pending OAMD, but invalidates the borrowed block.
                // Check a snapshot once, before exposing any of its samples.
                if (cursor.byte_ == total_bytes && cursor.block_.layout != OOA_TRUEHD_SIGNALS) {
                    auto terminal = clone(cursor.reader_.get(), epoch);
                    drain(terminal.get(), [](const ooa_truehd_block&) {});
                    complete_ = true;
                }
                size_ = cursor.byte_;
                record(cursor.decoded_, cursor.block_);
                if (size_ < total_bytes) save(cursor.reader_.get());
            }
        };
        const auto delivered = pull(cursor, start, count, epoch, next, visit);
        // Move the cursor to its own tail or EOF after an exact-size read.
        if (!cursor.ended_ && cursor.first_ == cursor.limit_ && cursor.byte_ == total_bytes) next();
        return delivered;
    }

private:
    ooa_api_v1 api_{};
    Reader building_{nullptr, nullptr};
    std::vector<Checkpoint> points_;
    std::uint64_t interval_, frames_{}, size_{};
    std::size_t limit_;
    std::uint32_t channels_{}, rate_{}, delay_{};
    std::optional<std::uint64_t> total_bytes_;
    bool complete_{};
    // Pending head poses on the index clock and any incomplete first AU.
    bool track_head_{};
    std::vector<std::uint8_t> held_;
    std::vector<ooa_head_pose> poses_;

    template<class Visit>
    void feed(std::span<const std::uint8_t> bytes, Visit&& visit) {
        while (!bytes.empty()) {
            save(building_.get());
            ooa_truehd_block block{};
            const auto before = bytes.size();
            const auto status = push(building_.get(), bytes, block);
            size_ += before - bytes.size();
            if (status == OOA_NEED_INPUT) continue;
            record(frames_ + block.frames, block);
            visit(static_cast<const ooa_truehd_block&>(block));
        }
    }

    // Publish a checkpoint only once all poses fit the restart clock.
    // Its clone shares the frozen trajectory with the sequential reader.
    void resolve(const ooa_truehd_block& first) {
        auto worker = clone(points_.front().reader.get(), first.epoch);
        const auto origin = first.output_sample;
        for (auto pose : poses_) {
            if (pose.sample > 0 ? origin > INT64_MAX - pose.sample : origin < INT64_MIN - pose.sample)
                throw std::out_of_range("TrueHD head pose beyond the sample clock");
            pose.sample += origin;
            check(api_.truehd_add_head_pose(worker.get(), &pose), worker.get());
        }
        if (building_) building_ = clone(worker.get(), first.epoch);
        points_.front().reader = std::move(worker);
        poses_ = std::vector<ooa_head_pose>{};
    }

    static ooa_api_v1 linked_api() {
        ooa_api_v1 api{};
        const auto status = ooa_get_api(1, 7, sizeof(api), &api);
        if (status != OOA_OK) throw Error(status);
        return api;
    }

    const Checkpoint& locate(std::uint64_t frame) const {
        return *std::prev(std::upper_bound(points_.begin(), points_.end(), frame,
            [](std::uint64_t sample, const Checkpoint& p) { return sample < p.frame; }));
    }

    void check(ooa_status status, const ooa_truehd_reader* reader = nullptr) const {
        if (status == OOA_OK) return;
        ooa_diagnostic d{};
        d.struct_size = sizeof(d);
        if (reader && api_.truehd_diagnostic(reader, &d) == OOA_OK && d.status == status)
            throw Error(status, d);
        throw Error(status);
    }

    Reader clone(const ooa_truehd_reader* from, std::uint64_t epoch) const {
        ooa_truehd_reader* copy{};
        check(api_.truehd_clone(from, epoch, &copy));
        return Reader(copy, api_.truehd_destroy);
    }

    template<class Visit>
    void drain(ooa_truehd_reader* reader, Visit&& visit) const {
        for (;;) {
            ooa_truehd_block block{};
            block.struct_size = sizeof(block);
            const auto status = api_.truehd_finish(reader, &block);
            if (status == OOA_END) return;
            check(status, reader);
            visit(static_cast<const ooa_truehd_block&>(block));
        }
    }

    void record(std::uint64_t frames, const ooa_truehd_block& block) {
        frames_ = frames;
        rate_ = block.sample_rate;
        delay_ = block.delay_samples;
        channels_ = block.channels;
    }

    void save(const ooa_truehd_reader* worker) {
        if (limit_ == 1 || frames_ - points_.back().frame < interval_) return;
        // Keep the origin and every other snapshot as the stream grows.
        // An odd budget can make this AU fall short of the new interval.
        if (points_.size() == limit_) {
            // Use the actual spacing after rounding up to AU boundaries.
            interval_ = points_[1].frame * 2;
            std::size_t keep = 1;
            for (std::size_t i = 2; i < limit_; i += 2)
                points_[keep++] = std::move(points_[i]);
            points_.erase(points_.begin() + keep, points_.end());
            if (frames_ - points_.back().frame < interval_) return;
        }
        points_.push_back({frames_, size_, clone(worker, 0)});
    }

    ooa_status push(ooa_truehd_reader* worker, std::span<const std::uint8_t>& bytes,
                    ooa_truehd_block& block) const {
        block.struct_size = sizeof(block);
        std::uint32_t consumed{};
        const auto status = api_.truehd_push(worker, bytes.data(),
            static_cast<std::uint32_t>(std::min<std::size_t>(UINT32_MAX, bytes.size())), &consumed, &block);
        if (status != OOA_NEED_INPUT) check(status, worker);
        bytes = bytes.subspan(consumed);
        return status;
    }

    template<class ReadAt, class Poll>
    void advance(Cursor& c, std::uint64_t bytes, ReadAt& read_at, Poll&& poll) const {
        for (;;) {
            poll();
            auto& block = c.block_;
            block = {};
            if (c.byte_ == bytes) {
                block.struct_size = sizeof(block);
                const auto status = api_.truehd_finish(c.reader_.get(), &block);
                if (status != OOA_END) check(status, c.reader_.get());
                if (status == OOA_END) {
                    c.ended_ = true;
                    return;
                }
            } else {
                if (c.pending_.empty()) {
                    const auto n = std::min<std::uint64_t>(c.buffer_->size(), bytes - c.byte_);
                    auto window = std::span(*c.buffer_).first(static_cast<std::size_t>(n));
                    read_at(c.byte_, window);
                    c.pending_ = window;
                }
                const auto before = c.pending_.size();
                const auto status = push(c.reader_.get(), c.pending_, block);
                c.byte_ += before - c.pending_.size();
                if (status == OOA_NEED_INPUT) continue;
            }
            // At a checkpoint, the next output sample still lags the
            // requested PCM clock by the filter delay. A short track may
            // need part of the tail just to reach its first valid sample.
            c.limit_ = block.filter_tail ? block.delay_samples : block.frames;
            const auto lag = block.delay_samples - (c.decoded_ - c.position_);
            c.first_ = static_cast<std::uint32_t>(std::min<std::uint64_t>(lag, c.limit_));
            c.preroll_ += c.first_;
            if (!block.filter_tail) c.decoded_ += block.frames;
            return;
        }
    }

    template<class Next, class Visit>
    std::uint64_t pull(Cursor& c, std::uint64_t start, std::uint64_t count, std::uint64_t epoch,
                       Next& next, Visit& visit) const {
        if (!c.reader_ || c.origin_ != points_.front().reader.get() || c.epoch_ != epoch ||
            start < c.position_ || (start > c.position_ && locate(start).frame > c.decoded_)) {
            const auto& p = locate(start);
            c.reader_ = clone(p.reader.get(), epoch);
            c.origin_ = points_.front().reader.get();
            if (!c.buffer_) c.buffer_ = std::make_unique_for_overwrite<Cursor::Buffer>();
            c.pending_ = {};
            c.epoch_ = epoch;
            c.byte_ = p.byte;
            c.position_ = c.decoded_ = p.frame;
            c.first_ = c.limit_ = 0;
            c.ended_ = false;
        }
        std::uint64_t delivered{};
        for (;;) {
            if (c.first_ == c.limit_ && !c.ended_) next();
            if (c.ended_) {
                if (start > c.position_) throw std::out_of_range("range_out_of_bounds");
                return delivered;
            }
            if (c.position_ < start) {
                const auto skip = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(start - c.position_, c.limit_ - c.first_));
                c.first_ += skip;
                c.position_ += skip;
                c.preroll_ += skip;
            }
            if (c.first_ == c.limit_) continue;
            if (!count) return 0;
            const auto take = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(count - delivered, c.limit_ - c.first_));
            visit(static_cast<const ooa_truehd_block&>(c.block_), c.first_, take);
            c.first_ += take;
            c.position_ += take;
            delivered += take;
            if (delivered == count) return delivered;
        }
    }
};

} // namespace ooa
