// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "media.hpp"
#include "render_buffer.hpp"
#include "mp4_edits.hpp"
#include "../container/sample_time.hpp"
#include <ooa/ooa.h>
#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace cli {

inline ooa_decoder_config eac3_decoder_config(const InputFile &input, uint64_t epoch, uint32_t programme,
                                             uint32_t intent = OOA_COMPLETE_SCENE) {
    ooa_decoder_config config{};
    config.struct_size = sizeof(config);
    config.epoch = epoch;
    config.intent = intent;
    config.input_mode = input.mov() ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM;
    config.presentation_source_id = programme;
    config.clip_policy = OOA_CLIP_ENCODED_DOWNMIX;
    return config;
}

// Cuts stay on the source clock through decoder delay and output frame splitting.
class ContainerCuts {
  public:
    void set(const std::vector<Window> &spans) { spans_.assign(spans.begin(), spans.end()); }
    // A forward reader can retire cuts once PcmSelection owns their delayed output.
    void discard_before(int64_t sample) {
        while (!spans_.empty() && spans_.front().end <= sample) spans_.pop_front();
    }
    int64_t add(const InputFile &input, const PacketSamples &samples, uint64_t &leading, uint64_t &trailing) {
        const auto count = samples.count;
        if (next_ > INT64_MAX - count) throw std::runtime_error("container sample clock overflow");
        int64_t begin = 0, end = count;
        if (input.matroska() && count) {
            // CodecDelay starts at the first primary frame, and advances
            // independently even where Block padding overlaps it.
            const auto delay = next_ == 0 ? input.stream().codec_delay_ns : 0;
            if (delay || remaining_skip_) {
                if (samples.rate < 0 || (delay_rate_ && delay_rate_ != samples.rate))
                    throw std::runtime_error("Matroska CodecDelay across a sample rate change");
                if (delay) {
                    delay_rate_ = samples.rate;
                    remaining_skip_ = ooa::time::samples_from_ns(static_cast<int64_t>(delay), delay_rate_);
                }
            }
            const auto skip = std::min(count, remaining_skip_);
            remaining_skip_ -= skip;
            begin = std::max(skip, samples.block_leading);
            end -= samples.block_trailing;
        } else if (input.mov() && !input.placements()) {
            const auto window = input.movie_window();
            begin = std::clamp(window.begin - next_, int64_t{0}, count);
            end = std::clamp(window.end - next_, int64_t{0}, count);
        }
        leading = static_cast<uint64_t>(begin);
        trailing = static_cast<uint64_t>(count - end);
        if (begin < end) {
            if (!spans_.empty() && spans_.back().end == next_ + begin)
                spans_.back().end = next_ + end;
            else
                spans_.push_back({next_ + begin, next_ + end});
        }
        const auto first = next_;
        next_ += count;
        return first;
    }
    template <class F> void intersect(int64_t begin, int64_t end, F visit) const {
        auto it =
            std::lower_bound(spans_.begin(), spans_.end(), begin, [](auto s, auto n) { return s.end <= n; });
        for (; it != spans_.end() && it->begin < end; ++it)
            visit(std::max(begin, it->begin), std::min(end, it->end));
    }

  private:
    std::deque<Window> spans_;
    int64_t next_{};
    int64_t remaining_skip_{};
    int delay_rate_{};
};

// Prepare the packet once. Its payload stays borrowed until the last push,
// including across reads that stop for a decoded frame or configuration change.
class Eac3Packet {
  public:
    ooa_time pts{}, dts{};
    uint64_t leading{}, trailing{};
    std::optional<int64_t> sample_begin;
    bool file_offset{}, discard{};

    void prepare(const InputFile &input, const Packet &packet, const PacketSamples &samples,
                 ContainerCuts &cuts, uint64_t elementary_offset) {
        const auto base = input.time_base();
        pts = {packet.info.pts.value_or(0), {base.num, base.den}, packet.info.pts.has_value(), 0};
        dts = input.mov() ? pts : ooa_time{};
        first_primary_ = samples.first_primary;
        if (!input.raw()) {
            sample_begin = cuts.add(input, samples, leading, trailing);
            discard = input.mov() && leading + trailing == static_cast<uint64_t>(samples.count);
        }
        file_offset = input.raw() || input.mov();
        source_ = file_offset ? packet.info.offset : elementary_offset;
        bytes_ = packet.bytes;
        offset_ = 0;
    }

    bool done() const { return offset_ == bytes_.size(); }

    ooa_input chunk(uint64_t epoch, int64_t origin) const {
        ooa_input in{};
        in.struct_size = sizeof(in);
        in.epoch = epoch;
        in.bytes = bytes_.data() + offset_;
        in.byte_count = bytes_.size() - offset_;
        in.offset_known = 1;
        in.source_byte_offset = source_ + offset_;
        // The packet may start with the suffix of a preceding syncframe.
        if (first_primary_ && offset_ < *first_primary_)
            in.byte_count = *first_primary_ - offset_;
        if (first_primary_ == offset_) {
            in.pts = pts;
            in.dts = dts;
            // Adding decoder delay can require a finer time base. Keep the
            // long-running media origin out of that exact conversion.
            in.pts.ticks -= origin;
            in.dts.ticks -= origin;
        }
        return in;
    }

    void advance(const ooa_input &in, uint64_t consumed, ooa_status status) {
        if (consumed > in.byte_count || (!consumed && status != OOA_NEED_OUTPUT))
            throw std::runtime_error("decoder consumed invalid byte count");
        offset_ += consumed;
    }

  private:
    std::span<const uint8_t> bytes_;
    std::optional<uint64_t> first_primary_;
    uint64_t source_{}, offset_{};
};

// Cuts select source samples. A delayed renderer can deliver them in a
// later block or the drain, whose extra decay lies outside the selection.
class PcmSelection {
  public:
    void select(const ContainerCuts &cuts, bool raw, int64_t start, uint32_t count, ooa_range valid) {
        const auto keep = [&](int64_t begin, int64_t end) {
            if (begin < end) pending_.push_back({begin, end});
        };
        if (raw)
            keep(start, start + count);
        else
            cuts.intersect(start + (valid.begin_known ? valid.begin : 0),
                           start + (valid.end_known ? valid.end : count), keep);
    }

    template <class Write> void deliver(int64_t start, uint32_t count, Write write) {
        while (!pending_.empty() && pending_.front().begin < start + count) {
            auto &span = pending_.front();
            if (span.begin < start) throw std::runtime_error("renderer skipped requested source samples");
            const auto end = std::min(span.end, start + count);
            write(span.begin, static_cast<uint32_t>(span.begin - start), static_cast<uint32_t>(end - span.begin));
            span.begin = end;
            if (span.begin == span.end) pending_.pop_front();
        }
    }

    void finish() const {
        if (!pending_.empty()) throw std::runtime_error("renderer ended before the requested source samples");
    }

  private:
    std::deque<Window> pending_;
};

} // namespace cli
