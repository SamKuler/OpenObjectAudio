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

// Each target has its own codec and renderer history, including when
// the same presentation is decoded at two different scalable layers.
struct Target {
    explicit Target(IamfPlaybackSelection selection)
        : reader({.mix_presentation_id = selection.mix_presentation_id,
                  .playback_sound_system = iamf_detail::sound_system(selection.target)},
                 selection.target == OarTarget::binaural ? IamfPlayback::headphones : IamfPlayback::speakers) {
        info.target = selection.target;
    }

    IamfReader reader;
    std::unique_ptr<OarRenderer> renderer;
    IamfPlaybackInfo info;
    IamfFrame previous, current;
    Planes pcm;

    // The reader with a byte count stops at its next frame. Its peer
    // receives that exact prefix. An empty input marks EOF for both.
    Result feed(std::span<const std::uint8_t> bytes, std::size_t* used = nullptr) {
        const auto status = bytes.empty() ? reader.finish()
                            : used        ? reader.push_until_frame(bytes, *used)
                                          : reader.push(bytes);
        if (status == IamfStatus::ok || status == IamfStatus::need_input || status == IamfStatus::end_of_stream)
            return {};
        const auto& error = reader.diagnostic();
        const auto code = status == IamfStatus::not_found ? Status::not_found
                          : status == IamfStatus::unsupported ? Status::unsupported : Status::decode_error;
        return {code, error.byte_offset, error.message};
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

    bool matches(IamfPlaybackSelection selection) const {
        return info.target == selection.target && info.mix_presentation_id == selection.mix_presentation_id;
    }
};

} // namespace

struct IamfPlaybackCursor::State {
    struct Pipeline;
    std::unique_ptr<Pipeline> active, checkpoint;
};

struct IamfPlaybackCursor::State::Pipeline {
    explicit Pipeline(IamfPlaybackSelection selection) : selected(std::make_unique<Target>(selection)) {}

    std::unique_ptr<Target> selected, alternate;
    ReadNext read_next;
    std::array<std::uint8_t, 64u << 10> buffer;
    std::uint64_t bytes_read{};
    std::span<const std::uint8_t> unread;
    bool finished{}, drained{};
    Result terminal;

    std::uint64_t first{}; // Valid samples preceding the current unit.
    std::uint32_t begin{}, end{}, at{};

    Result refill(const IamfPlaybackCursor& source) {
        if (read_next) {
            const auto count = read_next(buffer);
            if (!count || *count > buffer.size())
                return {Status::read_error, bytes_read, "invalid IAMF stream read"};
            unread = std::span(buffer).first(*count);
        } else if (bytes_read < source.size_) {
            auto chunk = std::span(buffer).first(std::min<std::uint64_t>(buffer.size(), source.size_ - bytes_read));
            if (!source.read_at_(bytes_read, chunk))
                return {Status::read_error, bytes_read, "IAMF source read failed"};
            unread = chunk;
        }
        bytes_read += unread.size();
        return {};
    }

    Result read_frame(const IamfPlaybackCursor& source, Target& target, Target* peer) {
        for (;;) {
            if (auto frame = target.reader.pop()) {
                if (!peer) target.previous = std::move(target.current);
                target.current = std::move(*frame);
                return {};
            }
            if (finished) return {Status::end_of_stream};
            if (unread.empty()) {
                if (auto r = refill(source); r.status != Status::ok) return r;
            }
            finished = unread.empty();
            std::size_t used{};
            if (auto r = target.feed(unread, &used); r.status != Status::ok) return r;
            if (peer) {
                if (auto r = peer->feed(unread.first(used)); r.status != Status::ok) return r;
            }
            unread = unread.subspan(used);
        }
    }

    Result decode(const IamfPlaybackCursor& source) {
        if (auto r = read_frame(source, *selected, alternate.get()); r.status != Status::ok) return r;
        const auto& info = selected->current.info;
        if (alternate) {
            // A presentation is ready as soon as its own substreams arrive.
            // Its peer either already has this unit or needs the rest of it.
            if (auto r = read_frame(source, *alternate, selected.get()); r.status != Status::ok) return r;
            const auto& other = alternate->current.info;
            if (info.sample_rate != other.sample_rate || info.sample_count != other.sample_count)
                return {Status::unsupported, selected->current.source_byte_offset,
                        "IAMF stream presentations differ in sample rate or frame length"};
            if (info.codec_valid.begin != other.codec_valid.begin || info.codec_valid.end != other.codec_valid.end)
                return {Status::unsupported, selected->current.source_byte_offset,
                        "IAMF stream presentations differ in codec trim"};
        }
        first += end - begin;
        at = begin = info.codec_valid.begin.value_or(0);
        end = info.codec_valid.end.value_or(info.sample_count);
        return {};
    }

    Result start(const IamfPlaybackCursor& source) {
        if (auto r = decode(source); r.status != Status::ok) {
            if (r.status == Status::end_of_stream) return {Status::not_found, 0, "no IAMF temporal units"};
            return r;
        }
        if (source.state_->active && selected->current.info.sample_rate != source.info().sample_rate)
            return {Status::unsupported, selected->current.source_byte_offset, "the new mix has a different sample rate"};
        if (auto r = selected->configure(); r.status != Status::ok) return r;
        return alternate ? alternate->configure() : Result{};
    }

    Result render() {
        if (auto r = selected->render(selected->current); r.status != Status::ok) return r;
        return alternate ? alternate->render(alternate->current) : Result{};
    }

    Result advance(const IamfPlaybackCursor& source) {
        if (auto r = decode(source); r.status != Status::ok) return r;
        return render();
    }

    std::uint64_t next() const { return first + end - begin; }

    void move_to(std::uint64_t sample) {
        at = begin + static_cast<std::uint32_t>(sample - first);
    }

    // At a boundary the requested sample belongs to the next unit. This
    // also renders any completely trimmed leading units before sample zero.
    Result advance_to(const IamfPlaybackCursor& source, std::uint64_t sample) {
        while (sample >= next()) {
            if (auto r = advance(source); r.status != Status::ok) {
                if (r.status != Status::end_of_stream) return r;
                if (sample > next())
                    return {Status::not_found, source.size_, "sample beyond the end of the IAMF mix"};
                terminal = std::move(r);
                break;
            }
        }
        move_to(sample);
        return {};
    }
};

IamfPlaybackCursor::IamfPlaybackCursor(std::uint64_t size, ReadAt read_at)
    : size_(size), read_at_(std::move(read_at)), state_(std::make_unique<State>()) {}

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

std::unique_ptr<IamfPlaybackCursor> IamfPlaybackCursor::open_stream(
    ReadNext read_next, IamfPlaybackSelection selection, OarTarget alternate, IamfPlaybackResult& result) {
    return open_stream(std::move(read_next), selection, IamfPlaybackSelection{alternate}, result);
}

std::unique_ptr<IamfPlaybackCursor> IamfPlaybackCursor::open_stream(
    ReadNext read_next, IamfPlaybackSelection selection, IamfPlaybackSelection alternate, IamfPlaybackResult& result) {
    if (!alternate.mix_presentation_id) alternate.mix_presentation_id = selection.mix_presentation_id;
    if (!read_next || (selection.target == alternate.target &&
                       selection.mix_presentation_id == alternate.mix_presentation_id)) {
        result = {Status::invalid_argument, 0, "a sequential IAMF source and two distinct selections are required"};
        return {};
    }
    std::unique_ptr<IamfPlaybackCursor> cursor(new IamfPlaybackCursor(0, {}));
    auto active = std::make_unique<State::Pipeline>(selection);
    active->read_next = std::move(read_next);
    active->alternate = std::make_unique<Target>(alternate);
    result = active->start(*cursor);
    if (result.status == Status::ok && !selection.mix_presentation_id && active->selected->matches(alternate))
        result = {Status::invalid_argument, 0, "the alternate duplicates the first IAMF presentation and target"};
    if (result.status == Status::ok) result = active->render();
    if (result.status == Status::ok) result = active->advance_to(*cursor, 0);
    if (result.status != Status::ok) return {};
    cursor->state_->active = std::move(active);
    return cursor;
}

const IamfPlaybackInfo& IamfPlaybackCursor::info() const noexcept { return state_->active->selected->info; }
std::uint64_t IamfPlaybackCursor::position() const noexcept {
    const auto& s = *state_->active;
    return s.first + s.at - s.begin;
}

IamfPlaybackResult IamfPlaybackCursor::select(IamfPlaybackSelection selection) {
    auto& s = *state_->active;
    if (!s.read_next) return seek(position(), selection);
    if (s.terminal.status != Status::ok)
        return {Status::invalid_state, 0, "IAMF playback has ended"};
    if (!selection.mix_presentation_id) selection.mix_presentation_id = info().mix_presentation_id;
    if (s.selected->matches(selection)) return {};
    if (!s.alternate->matches(selection))
        return {Status::unsupported, 0, "select one of the configured IAMF presentation and target pairs"};
    s.selected.swap(s.alternate);
    return {};
}

IamfPlaybackResult IamfPlaybackCursor::seek(std::uint64_t sample, std::optional<IamfPlaybackSelection> selection) {
    auto& active = state_->active;
    if (active && active->read_next)
        return {Status::unsupported, 0, "a sequential IAMF source cannot seek"};
    auto destination = selection.value_or(IamfPlaybackSelection{});
    const bool local = active && active->terminal.status == Status::ok &&
                       (sample == position() || (sample >= active->first && sample < active->next()));
    if (active) {
        if (!selection) destination.target = info().target;
        if (!destination.mix_presentation_id) destination.mix_presentation_id = info().mix_presentation_id;
        if (local && active->selected->matches(destination)) {
            active->move_to(sample);
            return {};
        }
    }
    // The checkpoint owns its unread source bytes, renderer history and the
    // already rendered current unit. Retire a miss before allocating a replacement.
    auto candidate = std::move(state_->checkpoint);
    const bool resume = candidate && candidate->selected->matches(destination) && sample >= candidate->first;
    if (!resume) {
        candidate.reset();
        candidate = std::make_unique<State::Pipeline>(destination);
        if (auto r = candidate->start(*this); r.status != Status::ok) return r;
    }

    auto& target = *candidate->selected;
    if (local && destination.target != OarTarget::binaural && same_layers(info(), target.info)) {
        // Preserve the active decoder and its byte cursor. A speaker layout
        // needs the last panning gains, plus the whole current block to allow
        // another change part-way through that block.
        auto& playing = *active->selected;
        if (resume && target.renderer->reset() != OarStatus::ok)
            return render_error(target.renderer->diagnostic(), playing.current);
        if (playing.current.unit) {
            if (auto r = target.render(playing.previous); r.status != Status::ok) return r;
        }
        if (auto r = target.render(playing.current); r.status != Status::ok) return r;
        playing.renderer = std::move(target.renderer);
        playing.info = std::move(target.info);
        playing.pcm = std::move(target.pcm);
        active->move_to(sample);
        return {};
    }

    if (!resume) {
        if (auto r = candidate->render(); r.status != Status::ok) return r;
    }
    if (auto r = candidate->advance_to(*this, sample); r.status != Status::ok) return r;
    // Retain history only between playable states, and only once the
    // previous decoder has advanced beyond the first unit.
    if (active && active->selected->current.unit && active->terminal.status == Status::ok &&
        candidate->terminal.status == Status::ok)
        state_->checkpoint = std::move(active);
    active = std::move(candidate);
    return {};
}

IamfPlaybackResult IamfPlaybackCursor::read(std::uint32_t max_samples, Planes& output) {
    if (!max_samples) {
        output.clear();
        return {Status::invalid_argument, 0, "read size must be positive"};
    }
    auto& s = *state_->active;
    while (s.at == s.end && s.terminal.status == Status::ok)
        s.terminal = s.advance(*this);
    if (s.terminal.status != Status::ok) {
        state_->checkpoint.reset();
        s.alternate.reset();
        output.clear();
        return s.terminal;
    }
    const auto count = std::min(max_samples, s.end - s.at);
    const auto& pcm = s.selected->pcm;
    output.resize(pcm.size());
    for (std::size_t c = 0; c < pcm.size(); ++c) {
        const auto from = pcm[c].begin() + s.at;
        output[c].assign(from, from + count);
    }
    s.at += count;
    return {};
}

IamfPlaybackResult IamfPlaybackCursor::drain(Planes& output) {
    output.clear();
    auto& s = *state_->active;
    if (s.terminal.status != Status::end_of_stream)
        return {Status::invalid_state, 0, "read to the end of the IAMF mix before draining"};
    // At EOF the position is the total valid length, including after a seek.
    const auto& target = *s.selected;
    if (s.drained || !target.info.tail_samples || !position()) return {Status::end_of_stream};
    Planes tail;
    if (target.renderer->drain(tail) != OarStatus::ok)
        return s.terminal = render_error(target.renderer->diagnostic(), target.current);
    // The final block's codec padding already contains part of the response.
    const auto in_block = std::min(target.info.tail_samples, target.current.info.sample_count - s.end);
    for (std::size_t c = 0; c < tail.size(); ++c) {
        const auto from = target.pcm[c].begin() + s.end;
        auto& plane = output.emplace_back(from, from + in_block);
        plane.insert(plane.end(), tail[c].begin(), tail[c].end() - in_block);
    }
    s.drained = true;
    return {};
}

} // namespace ooa
