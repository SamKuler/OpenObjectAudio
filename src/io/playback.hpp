// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "directory.hpp"
#include "../cli/eac3_file.hpp"
#include "../cli/native_options.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <vector>
#include <memory>
#include <optional>
#include <string>

namespace ooa::io {

template<class T> T sized() {
    T value{};
    value.struct_size = sizeof(T);
    return value;
}

inline void check_cancel(ooa_io_cancel callback, void* user) {
    if (callback && callback(user)) fail(OOA_IO_CANCELLED, "seek", "seek cancelled");
}

// One sequential decode. The selected spans borrow the current render buffer;
// advance only after the last span has been delivered or skipped.
class Playback {
    struct Slice { uint64_t start; uint32_t offset, count; };

    const ooa_api_v1& api_;
    cli::InputFile input_;
    ooa_array speakers_; // Backed by the cursor across rewinds and configuration changes.
    std::optional<uint32_t> native_profile_;
    cli::Packet packet_;
    cli::Eac3Packet data_;
    cli::ContainerCuts cuts_;
    cli::PcmSelection selected_;
    cli::RenderBuffer pcm_;
    std::vector<Slice> ready_;
    size_t next_{};
    std::exception_ptr failure_;
    std::unique_ptr<ooa_decoder, decltype(ooa_api_v1::decoder_destroy)> decoder_;
    std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)> renderer_;
    uint64_t epoch_{1}, elementary_{}, position_{}, movie_position_{};
    bool finishing_{}, ended_{};
    ooa_io_info info_ = sized<ooa_io_info>();

    void check(ooa_status status, const char* op, bool render = false) const {
        if (status == OOA_OK) return;
        auto d = sized<ooa_diagnostic>();
        const auto result = render ? api_.renderer_diagnostic(renderer_.get(), &d)
                                   : api_.decoder_diagnostic(decoder_.get(), &d);
        if (result != OOA_OK || d.status != status) fail(status, op, std::string(op) + " failed");
        throw Failure{status, op, d.message ? d.message : std::string(op) + " failed",
                      d.byte_known ? std::optional<uint64_t>{d.source_byte_offset} : std::nullopt,
                      d.stage, d.detail, d.bit_known ? std::optional<uint64_t>{d.source_bit_offset} : std::nullopt};
    }

    void collect(const ooa_render_result& result) {
        selected_.deliver(result.start_sample - result.delay_samples, result.output_frames,
                          [&](int64_t, uint32_t at, uint32_t n) {
                              const auto start = ready_.empty() ? position_ : ready_.back().start + ready_.back().count;
                              ready_.push_back({start, at, n});
                          });
    }

    void flush() {
        if (!renderer_) return;
        pcm_.drain(api_, renderer_.get(), info_.channels,
                   [&](ooa_status s, const char* op) { check(s, op, true); },
                   [&](const ooa_render_result& result) { collect(result); });
        selected_.finish();
        renderer_.reset();
    }

    void configure() {
        auto format = sized<ooa_stream_config>();
        check(api_.decoder_pending_config(decoder_.get(), &format), "decoder_pending_config");
        if (input_.mov() && format.sample_rate != input_.stream().sample_rate)
            fail(OOA_CORRUPT, "configure", "audio sample rate differs from MP4 sample entry", format.source_byte_offset);
        if (renderer_ && input_.placements())
            fail(OOA_UNSUPPORTED, "configure", "audio configuration changed during MP4 edit playback",
                 format.source_byte_offset);
        if (info_.sample_rate && info_.sample_rate != format.sample_rate)
            fail(OOA_UNSUPPORTED, "configure", "sample rate changed", format.source_byte_offset);
        if (renderer_) {
            flush();
            ++epoch_;
        }
        auto rc = sized<ooa_render_config>();
        rc.epoch = epoch_;
        rc.profile = format.profile;
        rc.layout = info_.layout;
        rc.sample_rate = format.sample_rate;
        rc.speakers = speakers_;
        if (native_profile_) {
            rc.native_profile_known = 1;
            rc.native_profile = *native_profile_;
        }
        ooa_renderer* renderer{};
        check(api_.renderer_create(&rc, &renderer), "renderer_create", true);
        renderer_.reset(renderer);
        info_.sample_rate = format.sample_rate;
        for (uint32_t i = 0; i < info_.channels; ++i) {
            if (rc.layout == OOA_BINAURAL) {
                auto& ear = info_.speakers[i];
                ear.struct_size = sizeof(ear);
                ear.role = i ? OOA_FRONT_RIGHT : OOA_FRONT_LEFT;
            } else {
                auto view = sized<ooa_speaker_view>();
                check(api_.renderer_speaker(renderer, i, &view), "renderer_speaker", true);
                info_.speakers[i] = view.speaker;
            }
        }
        check(api_.decoder_accept_config(decoder_.get(), format.config_id, epoch_), "decoder_accept_config");
    }

    void feed() {
        if (finishing_) fail(OOA_TRUNCATED, "decoder_receive", "input requested after end of file");
        if (data_.done()) {
            cli::PacketSamples samples;
            if (!input_.read(packet_, samples)) {
                check(api_.decoder_finish(decoder_.get()), "decoder_finish");
                finishing_ = true;
                return;
            }
            data_.prepare(input_, packet_, samples, cuts_, elementary_);
            elementary_ += packet_.bytes.size();
        }
        const auto in = data_.chunk(epoch_, input_.frame_origin_ticks());
        uint64_t consumed{};
        const auto status = api_.decoder_push(decoder_.get(), &in, &consumed);
        if (status != OOA_NEED_INPUT && status != OOA_NEED_OUTPUT) check(status, "decoder_push");
        data_.advance(in, consumed, status);
    }

    void step() {
        ooa_frame* raw{};
        const auto status = api_.decoder_receive(decoder_.get(), &raw);
        if (status == OOA_NEED_INPUT) return feed();
        if (status == OOA_CONFIG_CHANGED) return configure();
        if (status == OOA_END) {
            flush();
            ended_ = true;
            return;
        }
        check(status, "decoder_receive");
        std::unique_ptr<ooa_frame, decltype(api_.frame_release)> frame(raw, api_.frame_release);
        auto source = sized<ooa_frame_info>();
        check(api_.frame_info(raw, &source), "frame_info");
        auto result = pcm_.render(api_, renderer_.get(), raw, info_.channels, source.sample_count,
                                  [&](ooa_status s, const char* op) { check(s, op, true); });
        const auto valid = result.codec_valid;
        selected_.select(cuts_, input_.raw(), result.start_sample, result.output_frames, valid);
        // A JOC tail can overlap the next segment's buffered cuts. Only
        // nonempty codec intervals advance the source clock at a splice.
        const auto end = valid.end_known ? valid.end : result.output_frames;
        if (end > (valid.begin_known ? valid.begin : 0))
            cuts_.discard_before(result.start_sample + end);
        collect(result);
    }

public:
    Playback(const ooa_api_v1& api, cli::InputFile input, const ooa_io_config& config,
             ooa_io_cancel cancel = nullptr, void* user = nullptr)
        : api_(api), input_(std::move(input)), speakers_(config.speakers),
          decoder_(nullptr, api.decoder_destroy), renderer_(nullptr, api.renderer_destroy) {
        info_.stream = input_.stream().index;
        info_.programme = config.programme;
        if (config.native_profile_known) native_profile_ = config.native_profile;
        if (input_.mov()) {
            info_.frame_count_known = 1;
            info_.frame_count = input_.movie_frames();
        }
        info_.layout = config.layout;
        info_.channels = speakers_.count;
        for (const auto& [name, target] : cli::targets)
            if (target.first == config.layout) info_.channels = target.second;
        if (!info_.channels) fail(OOA_INVALID_ARGUMENT, "layout", "unknown output layout");
        const auto cfg = cli::eac3_decoder_config(input_, epoch_, config.programme);
        ooa_decoder* decoder{};
        check(api_.decoder_create(&cfg, &decoder), "decoder_create");
        decoder_.reset(decoder);
        while (!info_.sample_rate && !ended_) {
            check_cancel(cancel, user);
            step();
        }
        if (!info_.sample_rate) fail(OOA_TRUNCATED, "open", "input produced no complete scene");
    }

    const ooa_io_info& info() const { return info_; }
    uint64_t position() const { return input_.placements() ? movie_position_ : position_; }

private:
    // The current PCM block already contains these audible intervals. Their
    // index excludes trimmed gaps, so revisiting them needs no codec reset.
    bool seek_media_buffered(uint64_t target) {
        if (failure_) return false;
        if (target == position_) return true;
        if (ready_.empty() || target < ready_.front().start ||
            target > ready_.back().start + ready_.back().count) return false;
        next_ = 0;
        while (next_ < ready_.size() && ready_[next_].start + ready_[next_].count <= target) ++next_;
        position_ = target;
        return true;
    }

    // The consumer commits only after a successful copy or WAVE write.
    template<class Accept>
    uint32_t take_media(uint64_t limit, Accept accept, ooa_io_cancel cancel, void* user) {
        if (failure_) std::rethrow_exception(failure_);
        while (next_ == ready_.size()) {
            if (ended_) return 0;
            check_cancel(cancel, user);
            ready_.clear();
            next_ = 0;
            try {
                step();
            } catch (...) {
                // A decoder may already have consumed the failing input.
                failure_ = std::current_exception();
                throw;
            }
        }
        const auto& part = ready_[next_];
        const auto used = static_cast<uint32_t>(position_ - part.start);
        const auto count = static_cast<uint32_t>(std::min<uint64_t>(limit, part.count - used));
        accept(pcm_.planes(), part.offset + used, count);
        if (used + count == part.count) ++next_;
        position_ += count;
        return count;
    }

    void skip_media(uint64_t target, ooa_io_cancel cancel, void* user) {
        if (seek_media_buffered(target)) return;
        if (target < position_) {
            // JOC predictors and binaural history depend on all prior AUs.
            // Replay the same indexed input without retaining the whole track.
            renderer_.reset();
            check(api_.decoder_reset(decoder_.get(), ++epoch_), "decoder_reset");
            input_.rewind_movie();
            data_ = {};
            cuts_ = {};
            selected_ = {};
            ready_.clear();
            next_ = 0;
            elementary_ = position_ = 0;
            finishing_ = ended_ = false;
        }
        while (position_ < target) {
            if (!take_media(target - position_, [](auto, auto, auto) {}, cancel, user))
                fail(OOA_INVALID_ARGUMENT, "seek", "sample beyond end of file");
        }
    }
    // Destination cuts are ordered even if their source intervals repeat.
    // A missing source offset represents an empty edit or rounding gap.
    struct Span {
        std::optional<uint64_t> media;
        uint64_t count;
    };

    static Span locate(const mp4::PcmTimeline& timeline, uint64_t sample) {
        const auto at = static_cast<int64_t>(sample);
        const auto it = std::ranges::upper_bound(timeline.cuts, at, {}, [](const auto& cut) {
            return cut.destination + (cut.media.end - cut.media.begin);
        });
        if (it == timeline.cuts.end() || at < it->destination) {
            const auto next = it == timeline.cuts.end() ? timeline.frames : it->destination;
            return {std::nullopt, static_cast<uint64_t>(next - at)};
        }
        const auto from = it->media.begin + (at - it->destination);
        return {from, static_cast<uint64_t>(it->media.end - from)};
    }

public:
    bool seek_buffered(uint64_t target) {
        const auto* timeline = input_.placements();
        if (!timeline) return seek_media_buffered(target);
        if (failure_) return false;
        const auto span = locate(*timeline, target);
        if (span.media && !seek_media_buffered(*span.media)) return false;
        movie_position_ = target;
        return true;
    }

    void skip_to(uint64_t target, ooa_io_cancel cancel = nullptr, void* user = nullptr) {
        const auto* timeline = input_.placements();
        if (!timeline) return skip_media(target, cancel, user);
        const auto span = locate(*timeline, target);
        if (span.media) skip_media(*span.media, cancel, user);
        movie_position_ = target;
    }

    template<class Accept>
    uint32_t take(uint64_t limit, Accept accept) {
        const auto* timeline = input_.placements();
        if (!timeline) return take_media(limit, accept, nullptr, nullptr);
        if (failure_) std::rethrow_exception(failure_);
        const auto span = locate(*timeline, movie_position_);
        if (!span.count) {
            finish();
            return 0;
        }
        limit = std::min(limit, span.count);
        uint32_t count;
        if (span.media) {
            skip_media(*span.media, nullptr, nullptr);
            count = take_media(limit, accept, nullptr, nullptr);
            if (!count) fail(OOA_CORRUPT, "edits", "MP4 edit exceeds decoded audio");
        } else {
            static constexpr std::array<float, 2048> silence{};
            std::array<cli::Plane, std::size(ooa_io_info{}.speakers)> planes;
            std::fill_n(planes.begin(), info_.channels, cli::Plane{silence.data(), 1});
            count = static_cast<uint32_t>(std::min<uint64_t>(limit, silence.size()));
            accept(std::span(planes).first(info_.channels), 0, count);
        }
        movie_position_ += count;
        return count;
    }

    // A movie can end with silence or a replay of earlier media. Validate
    // the rest of the coded track before reporting EOF or publishing a file.
    void finish() {
        while (take_media(UINT64_MAX, [](auto, auto, auto) {}, nullptr, nullptr)) {}
    }
};

} // namespace ooa::io
