// SPDX-License-Identifier: Apache-2.0
#include "ooa/iamf_playback.hpp"

#include "playback_target.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace ooa {
namespace {

using Status = IamfPlaybackStatus;
using Result = IamfPlaybackResult;
using Planes = std::vector<std::vector<float>>;

Result render_error(const OarDiagnostic& error, const IamfFrame& frame) {
    return {error.status == OarStatus::unsupported ? Status::unsupported : Status::render_error,
            frame.source_byte_offset, error.message};
}

bool same_layers(const IamfPlaybackInfo& a, const IamfPlaybackInfo& b) {
    // The sequence and mix fix every element's parameters and codec. Compare
    // the layers libiamf actually selected, including equal-width layouts.
    return a.mix_presentation_id == b.mix_presentation_id &&
           std::ranges::equal(a.elements, b.elements, [](const IamfElementInfo& x, const IamfElementInfo& y) {
               return x.id == y.id && x.loudspeaker_layout == y.loudspeaker_layout &&
                      x.expanded_loudspeaker_layout == y.expanded_loudspeaker_layout;
           });
}

} // namespace

struct IamfPlaybackCursor::State {
    explicit State(IamfPlaybackSelection selection)
        : reader({.mix_presentation_id = selection.mix_presentation_id,
                  .playback_sound_system = iamf_detail::sound_system(selection.target)},
                 selection.target == OarTarget::binaural ? IamfPlayback::headphones : IamfPlayback::speakers) {
        info.target = selection.target;
    }

    IamfReader reader;
    std::unique_ptr<OarRenderer> renderer;
    IamfPlaybackInfo info;
    std::array<std::uint8_t, 64u << 10> buffer;
    std::uint64_t bytes_read{};
    std::span<const std::uint8_t> unread;
    bool finished{}, drained{};
    Result terminal;

    IamfFrame previous, current;
    Planes pcm;
    std::uint64_t first{}; // Valid samples preceding the current unit.
    std::uint32_t begin{}, end{}, at{};

    Result decode(const IamfPlaybackCursor& source) {
        for (;;) {
            if (auto frame = reader.pop()) {
                previous = std::move(current);
                current = std::move(*frame);
                first += end - begin;
                at = begin = current.info.codec_valid.begin.value_or(0);
                end = current.info.codec_valid.end.value_or(current.info.sample_count);
                return {};
            }
            if (finished) return {Status::end_of_stream};
            if (unread.empty() && bytes_read < source.size_) {
                auto chunk = std::span(buffer).first(std::min<std::uint64_t>(buffer.size(), source.size_ - bytes_read));
                if (!source.read_at_(bytes_read, chunk))
                    return {Status::read_error, bytes_read, "IAMF source read failed"};
                bytes_read += chunk.size();
                unread = chunk;
            }
            IamfStatus status;
            if (unread.empty()) {
                finished = true;
                status = reader.finish();
            } else {
                std::size_t used{};
                status = reader.push_until_frame(unread, used);
                unread = unread.subspan(used);
            }
            if (status != IamfStatus::ok && status != IamfStatus::need_input && status != IamfStatus::end_of_stream) {
                const auto& error = reader.diagnostic();
                const auto code = status == IamfStatus::not_found ? Status::not_found
                                  : status == IamfStatus::unsupported ? Status::unsupported : Status::decode_error;
                return {code, error.byte_offset, error.message};
            }
        }
    }

    Result configure() {
        const auto& frame = current.info;
        OarDiagnostic error;
        renderer = OarRenderer::create({info.target, frame.sample_rate, frame.sample_count}, reader.elements(), error);
        if (!renderer) return render_error(error, current);
        info = {info.target, *reader.mix_presentation_id(), frame.sample_rate, renderer->delay_samples(),
                renderer->tail_samples(), reader.elements(), renderer->channels()};
        return {};
    }

    Result render(const IamfFrame& frame) {
        if (renderer->render(frame, pcm) != OarStatus::ok) return render_error(renderer->diagnostic(), frame);
        return {};
    }

    std::uint64_t next() const { return first + end - begin; }

    void move_to(std::uint64_t sample) {
        at = begin + static_cast<std::uint32_t>(sample - first);
    }
};

IamfPlaybackCursor::IamfPlaybackCursor(std::uint64_t size, ReadAt read_at)
    : size_(size), read_at_(std::move(read_at)) {}

IamfPlaybackCursor::~IamfPlaybackCursor() = default;

std::unique_ptr<IamfPlaybackCursor> IamfPlaybackCursor::open(
    std::uint64_t size, ReadAt read_at, IamfPlaybackSelection selection, IamfPlaybackResult& result) {
    if (!read_at) {
        result = {Status::invalid_argument, 0, "a seekable IAMF source is required"};
        return {};
    }
    std::unique_ptr<IamfPlaybackCursor> cursor(new IamfPlaybackCursor(size, std::move(read_at)));
    result = cursor->seek(0, selection);
    if (result.status != Status::ok) return {};
    return cursor;
}

const IamfPlaybackInfo& IamfPlaybackCursor::info() const noexcept { return state_->info; }
std::uint64_t IamfPlaybackCursor::position() const noexcept { return state_->first + state_->at - state_->begin; }

IamfPlaybackResult IamfPlaybackCursor::select(IamfPlaybackSelection selection) {
    return seek(position(), selection);
}

IamfPlaybackResult IamfPlaybackCursor::seek(std::uint64_t sample, std::optional<IamfPlaybackSelection> selection) {
    auto destination = selection.value_or(IamfPlaybackSelection{});
    const bool local = state_ && state_->terminal.status == Status::ok &&
                       (sample == position() || (sample >= state_->first && sample < state_->next()));
    if (state_) {
        if (!selection) destination.target = info().target;
        if (!destination.mix_presentation_id) destination.mix_presentation_id = info().mix_presentation_id;
        if (local && destination.target == info().target && destination.mix_presentation_id == info().mix_presentation_id) {
            state_->move_to(sample);
            return {};
        }
    }
    auto candidate = std::make_unique<State>(destination);
    if (auto r = candidate->decode(*this); r.status != Status::ok) {
        if (r.status == Status::end_of_stream) return {Status::not_found, 0, "no IAMF temporal units"};
        return r;
    }
    if (state_ && candidate->current.info.sample_rate != info().sample_rate)
        return {Status::unsupported, candidate->current.source_byte_offset, "the new mix has a different sample rate"};
    if (auto r = candidate->configure(); r.status != Status::ok) return r;

    if (local && destination.target != OarTarget::binaural && same_layers(info(), candidate->info)) {
        // Preserve the active decoder and its byte cursor. A speaker layout
        // needs the last panning gains, plus the whole current block to allow
        // another change part-way through that block.
        if (state_->current.unit) {
            if (auto r = candidate->render(state_->previous); r.status != Status::ok) return r;
        }
        if (auto r = candidate->render(state_->current); r.status != Status::ok) return r;
        state_->renderer = std::move(candidate->renderer);
        state_->info = std::move(candidate->info);
        state_->pcm = std::move(candidate->pcm);
        state_->move_to(sample);
        return {};
    }

    // Codec roll distance alone cannot restore demixing weights, recon gain,
    // parameter clocks or binaural convolution. Prime the destination in
    // isolation so a failed switch never advances the playing sequence.
    for (;;) {
        if (auto r = candidate->render(candidate->current); r.status != Status::ok) return r;
        // At a boundary the requested sample belongs to the next unit.
        if (sample < candidate->next()) break;
        if (auto r = candidate->decode(*this); r.status != Status::ok) {
            if (r.status != Status::end_of_stream) return r;
            if (sample > candidate->next())
                return {Status::not_found, size_, "sample beyond the end of the IAMF mix"};
            candidate->terminal = std::move(r);
            break;
        }
    }
    candidate->move_to(sample);
    state_ = std::move(candidate);
    return {};
}

IamfPlaybackResult IamfPlaybackCursor::read(std::uint32_t max_samples, Planes& output) {
    if (!max_samples) {
        output.clear();
        return {Status::invalid_argument, 0, "read size must be positive"};
    }
    auto& s = *state_;
    while (s.at == s.end && s.terminal.status == Status::ok) {
        s.terminal = s.decode(*this);
        if (s.terminal.status == Status::ok) s.terminal = s.render(s.current);
    }
    if (s.terminal.status != Status::ok) {
        output.clear();
        return s.terminal;
    }
    const auto count = std::min(max_samples, s.end - s.at);
    output.resize(s.pcm.size());
    for (std::size_t c = 0; c < s.pcm.size(); ++c) {
        const auto from = s.pcm[c].begin() + s.at;
        output[c].assign(from, from + count);
    }
    s.at += count;
    return {};
}

IamfPlaybackResult IamfPlaybackCursor::drain(Planes& output) {
    output.clear();
    auto& s = *state_;
    if (s.terminal.status != Status::end_of_stream)
        return {Status::invalid_state, 0, "read to the end of the IAMF mix before draining"};
    // At EOF the position is the total valid length, including after a seek.
    if (s.drained || !s.info.tail_samples || !position()) return {Status::end_of_stream};
    Planes tail;
    if (s.renderer->drain(tail) != OarStatus::ok)
        return s.terminal = render_error(s.renderer->diagnostic(), s.current);
    // The final block's codec padding already contains part of the response.
    const auto in_block = std::min(s.info.tail_samples, s.current.info.sample_count - s.end);
    for (std::size_t c = 0; c < tail.size(); ++c) {
        const auto from = s.pcm[c].begin() + s.end;
        auto& plane = output.emplace_back(from, from + in_block);
        plane.insert(plane.end(), tail[c].begin(), tail[c].end() - in_block);
    }
    s.drained = true;
    return {};
}

} // namespace ooa
