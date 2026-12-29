// SPDX-License-Identifier: Apache-2.0
#include "ooa/iamf_playback.hpp"

#include "playback_target.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <set>
#include <utility>

namespace ooa {
namespace {

using Status = IamfPlaybackStatus;
using Result = IamfPlaybackResult;
using Planes = IamfPlaybackCursor::Planes;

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

bool matches(const IamfPlaybackInfo& info, IamfPlaybackSelection selection) {
    return info.target == selection.target && info.mix_presentation_id == selection.mix_presentation_id;
}

// Each target has its own codec and renderer history, including when
// the same presentation is decoded at two different scalable layers.
struct Target {
    explicit Target(IamfPlaybackSelection selection)
        : reader({.mix_presentation_id = selection.mix_presentation_id,
                  .playback_sound_system = iamf_detail::sound_system(selection.target)},
                 selection.target == OarTarget::binaural ? IamfPlayback::headphones : IamfPlayback::speakers) {}

    IamfReader reader;
    std::unique_ptr<OarRenderer> renderer;
    IamfFrame previous, current;
    Planes pcm;

    // The reader with a byte count stops at its next frame. All others
    // receive that exact prefix. An empty input marks EOF.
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

    Result configure(IamfPlaybackInfo& info) {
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

    void copy_slice(std::uint32_t at, std::uint32_t count, Planes& output) const {
        output.resize(pcm.size());
        for (std::size_t c = 0; c < pcm.size(); ++c) {
            const auto from = pcm[c].begin() + at;
            output[c].assign(from, from + count);
        }
    }

    Result drain(std::uint32_t end, Planes& output) {
        const auto length = renderer->tail_samples();
        if (!length) {
            output.clear();
            return {};
        }
        if (renderer->drain(output) != OarStatus::ok) return render_error(renderer->diagnostic(), current);
        // The final block's codec padding already contains part of the response.
        const auto in_block = std::min(length, current.info.sample_count - end);
        for (std::size_t c = 0; c < output.size(); ++c) {
            auto& plane = output[c];
            std::shift_right(plane.begin(), plane.end(), in_block);
            std::copy_n(pcm[c].begin() + end, in_block, plane.begin());
        }
        return {};
    }
};

} // namespace

struct IamfPlaybackCursor::State {
    struct Pipeline;
    std::unique_ptr<Pipeline> active, checkpoint;
};

struct IamfPlaybackCursor::State::Pipeline {
    explicit Pipeline(IamfPlaybackSelection selection) { add(selection); }

    // Slot order stays fixed, even when the host changes the single-output tap.
    std::deque<Target> targets;
    std::vector<IamfPlaybackInfo> outputs;
    std::size_t selected{};

    void add(IamfPlaybackSelection selection) {
        targets.emplace_back(selection);
        outputs.push_back({.target = selection.target});
    }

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

    Result read_frame(const IamfPlaybackCursor& source, Target& target) {
        for (;;) {
            if (auto frame = target.reader.pop()) {
                if (!read_next) target.previous = std::move(target.current);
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
            for (auto& peer : targets) {
                if (&peer == &target) continue;
                if (auto r = peer.feed(unread.first(used)); r.status != Status::ok) return r;
            }
            unread = unread.subspan(used);
        }
    }

    Result decode(const IamfPlaybackCursor& source) {
        // Each presentation becomes ready as soon as its own substreams
        // arrive. Some readers already hold this unit when their turn comes.
        auto& initial = targets.front();
        if (auto r = read_frame(source, initial); r.status != Status::ok) return r;
        const auto& info = initial.current.info;
        for (std::size_t i = 1; i < targets.size(); ++i) {
            if (auto r = read_frame(source, targets[i]); r.status != Status::ok) return r;
            const auto& other = targets[i].current.info;
            if (info.sample_rate != other.sample_rate || info.sample_count != other.sample_count)
                return {Status::unsupported, initial.current.source_byte_offset,
                        "IAMF stream presentations differ in sample rate or frame length"};
            if (info.codec_valid.begin != other.codec_valid.begin || info.codec_valid.end != other.codec_valid.end)
                return {Status::unsupported, initial.current.source_byte_offset,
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
        const auto& frame = targets.front().current;
        if (source.state_->active && frame.info.sample_rate != source.info().sample_rate)
            return {Status::unsupported, frame.source_byte_offset, "the new mix has a different sample rate"};
        for (std::size_t i = 0; i < targets.size(); ++i) {
            if (auto r = targets[i].configure(outputs[i]); r.status != Status::ok) return r;
        }
        return {};
    }

    Result render() {
        for (auto& target : targets) {
            if (auto r = target.render(target.current); r.status != Status::ok) return r;
        }
        return {};
    }

    Result advance(const IamfPlaybackCursor& source) {
        if (auto r = decode(source); r.status != Status::ok) return r;
        return render();
    }

    Result read(IamfPlaybackCursor& source, std::uint32_t limit, std::size_t offset, std::span<Planes> out) {
        if (!limit) return {Status::invalid_argument, 0, "read size must be positive"};
        while (at == end && terminal.status == Status::ok) terminal = advance(source);
        if (terminal.status != Status::ok) {
            source.state_->checkpoint.reset();
            return terminal;
        }
        const auto count = std::min(limit, end - at);
        for (std::size_t i = 0; i < out.size(); ++i)
            targets[offset + i].copy_slice(at, count, out[i]);
        at += count;
        return {};
    }

    Result drain(std::size_t offset, std::span<Planes> out) {
        if (terminal.status != Status::end_of_stream)
            return {Status::invalid_state, 0, "read to the end of the IAMF mix before draining"};
        // At EOF next() is the total valid length, including after a seek.
        if (drained || !next()) return {Status::end_of_stream};
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (auto r = targets[offset + i].drain(end, out[i]); r.status != Status::ok) return terminal = r;
        }
        drained = std::ranges::any_of(out, [](const Planes& pcm) { return !pcm.empty(); });
        return drained ? Result{} : Result{Status::end_of_stream};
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
    return open_stream(std::move(read_next), std::array{selection, alternate}, result);
}

std::unique_ptr<IamfPlaybackCursor> IamfPlaybackCursor::open_stream(
    ReadNext read_next, std::span<const IamfPlaybackSelection> selections, IamfPlaybackResult& result) {
    if (!read_next || selections.empty()) {
        result = {Status::invalid_argument, 0, "a sequential IAMF source and at least one selection are required"};
        return {};
    }
    const auto initial = selections.front();
    auto active = std::make_unique<State::Pipeline>(initial);
    std::set<std::pair<OarTarget, std::optional<std::uint32_t>>> seen{{initial.target, initial.mix_presentation_id}};
    for (auto s : selections.subspan(1)) {
        if (!s.mix_presentation_id) s.mix_presentation_id = initial.mix_presentation_id;
        if (!seen.emplace(s.target, s.mix_presentation_id).second) {
            result = {Status::invalid_argument, 0, "duplicate IAMF presentation and target"};
            return {};
        }
        active->add(s);
    }
    std::unique_ptr<IamfPlaybackCursor> cursor(new IamfPlaybackCursor(0, {}));
    active->read_next = std::move(read_next);
    result = active->start(*cursor);
    if (result.status == Status::ok && !initial.mix_presentation_id) {
        // The descriptors resolve the omitted mix. It may duplicate an
        // explicit ID even for a target other than the first.
        for (const auto& [target, id] : seen) {
            if (!id && seen.contains({target, active->outputs.front().mix_presentation_id})) {
                result = {Status::invalid_argument, 0, "duplicate IAMF presentation and target"};
                return {};
            }
        }
    }
    if (result.status == Status::ok) result = active->render();
    if (result.status == Status::ok) result = active->advance_to(*cursor, 0);
    if (result.status != Status::ok) return {};
    cursor->state_->active = std::move(active);
    return cursor;
}

const IamfPlaybackInfo& IamfPlaybackCursor::info() const noexcept { return outputs()[state_->active->selected]; }
std::span<const IamfPlaybackInfo> IamfPlaybackCursor::outputs() const noexcept { return state_->active->outputs; }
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
    for (std::size_t i = 0; i < s.outputs.size(); ++i) {
        if (matches(s.outputs[i], selection)) {
            s.selected = i;
            return {};
        }
    }
    return {Status::unsupported, 0, "select one of the configured IAMF presentation and target pairs"};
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
        if (local && matches(info(), destination)) {
            active->move_to(sample);
            return {};
        }
    }
    // The checkpoint owns its unread source bytes, renderer history and the
    // already rendered current unit. Retire a miss before allocating a replacement.
    auto candidate = std::move(state_->checkpoint);
    const bool resume = candidate && matches(candidate->outputs.front(), destination) && sample >= candidate->first;
    if (!resume) {
        candidate.reset();
        candidate = std::make_unique<State::Pipeline>(destination);
        if (auto r = candidate->start(*this); r.status != Status::ok) return r;
    }

    auto& target = candidate->targets.front();
    if (local && destination.target != OarTarget::binaural && same_layers(info(), candidate->outputs.front())) {
        // Preserve the active decoder and its byte cursor. A speaker layout
        // needs the last panning gains, plus the whole current block to allow
        // another change part-way through that block.
        auto& playing = active->targets.front();
        if (resume && target.renderer->reset() != OarStatus::ok)
            return render_error(target.renderer->diagnostic(), playing.current);
        if (playing.current.unit) {
            if (auto r = target.render(playing.previous); r.status != Status::ok) return r;
        }
        if (auto r = target.render(playing.current); r.status != Status::ok) return r;
        playing.renderer = std::move(target.renderer);
        active->outputs = std::move(candidate->outputs);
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
    if (active && active->targets.front().current.unit && active->terminal.status == Status::ok &&
        candidate->terminal.status == Status::ok)
        state_->checkpoint = std::move(active);
    active = std::move(candidate);
    return {};
}

IamfPlaybackResult IamfPlaybackCursor::read(std::uint32_t max_samples, Planes& output) {
    auto& s = *state_->active;
    auto result = s.read(*this, max_samples, s.selected, {&output, 1});
    if (result.status != Status::ok) output.clear();
    return result;
}

IamfPlaybackResult IamfPlaybackCursor::read_all(std::uint32_t max_samples, std::vector<Planes>& output) {
    auto& s = *state_->active;
    output.resize(s.targets.size());
    auto result = s.read(*this, max_samples, 0, output);
    if (result.status != Status::ok) output.clear();
    return result;
}

IamfPlaybackResult IamfPlaybackCursor::drain(Planes& output) {
    auto& s = *state_->active;
    auto result = s.drain(s.selected, {&output, 1});
    if (result.status != Status::ok) output.clear();
    return result;
}

IamfPlaybackResult IamfPlaybackCursor::drain_all(std::vector<Planes>& output) {
    auto& s = *state_->active;
    output.resize(s.targets.size());
    auto result = s.drain(0, output);
    if (result.status != Status::ok) output.clear();
    return result;
}

} // namespace ooa
