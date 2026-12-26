// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>
#include "oamd_mix.hpp"
#include "../truehd_oamd.hpp"

#include <algorithm>
#include <cmath>
#include <deque>

namespace ooa {
using Error = OamdRenderError;

std::string_view truehd_render_error(OamdRenderError code) noexcept {
    using enum OamdRenderError;
    switch (code) {
    case none: return {};
    case missing_metadata: return "missing_metadata";
    case reserved_metadata: return "reserved_metadata";
    case unsupported_element: return "unsupported_element";
    case ambiguous_frame_controls: return "ambiguous_frame_controls";
    case missing_isf_matrix: return "missing_isf_matrix";
    case unsupported_balance: return "unsupported_balance";
    case unsupported_warp: return "unsupported_warp";
    case missing_screen: return "missing_screen";
    case undefined_position: return "undefined_position";
    case empty_zone: return "empty_zone";
    case numeric_overflow: return "numeric_overflow";
    case invalid_isf_matrix: return "invalid_isf_matrix";
    case unsupported_isf_trim: return "unsupported_isf_trim";
    default: return "invalid_render_configuration";
    }
}

struct TruehdRenderer::State {
    static constexpr unsigned frames_per_au = 40; // Fourth presentation at 48 kHz.
    std::shared_ptr<const oamd_render::Target> target;
    std::optional<OamdTargetScreen> screen;
    OamdColdStart cold_start;
    bool assume_au_offset;
    std::uint64_t epoch;
    TruehdDecoder decoder{TruehdPresentation::fourth};
    struct Event {
        std::uint64_t start, byte_offset;
        unsigned duration;
        oamd_render::Matrix gains;
    };
    // Both coded offsets are bounded by 2047 samples. Keep only the
    // endpoints ahead of the playhead, never the originating payloads.
    std::deque<Event> pending;
    oamd_render::Ramp ramp;
    // A finite Evolution payload covers [anchor, end) on the unwrapped
    // source clock. Its successor must take over at exactly end.
    struct Coverage {
        std::uint64_t end, byte_offset;
        bool ends_in_au{};
    };
    std::optional<Coverage> coverage;
    std::string_view failure;
    std::uint64_t error_offset{};
    Error render_error{};

    TruehdRenderResult fail(std::size_t consumed, std::uint64_t offset, std::string_view reason) noexcept {
        failure = reason;
        error_offset = offset;
        return {TruehdStatus::error, consumed, offset, reason, render_error};
    }

    std::string_view schedule(const TruehdPcmResult& au) {
        if (au.uninterpreted_extra) return "uninterpreted_extra";
        if (!au.oamd) return {};
        const auto& frame = au.oamd->frame;
        const auto& config = au.oamd->config;
        if (!config.sample_offset && (!assume_au_offset || config.frame_aligned == false))
            return "missing_oamd_offset";
        if ((config.duration || coverage) && !config.sample_offset) return "unsupported_oamd_duration";
        OamdRenderDiagnostic diagnostic;
        render_error = oamd_render::check_source(frame, diagnostic);
        if (render_error != Error::none) return truehd_render_error(render_error);
        const auto [objects, error] = detail::truehd_objects(frame);
        if (!objects) return error;
        const auto anchor = au.output_sample + config.sample_offset.value_or(0);
        if (coverage && anchor + objects->updates.front().start_sample != coverage->end)
            return "unsupported_oamd_duration";

        // The OAMD decoder resolved block and divergence references in coded
        // order. Require the same predecessor in presentation time. All past
        // activations precede this AU since both offsets are nonnegative.
        for (const auto& update : objects->updates) {
            // A ramp of D samples reaches its target on the sample at start + D.
            if (config.duration && update.start_sample + update.ramp_samples >= *config.duration)
                return "unsupported_oamd_duration";
            const auto start = anchor + update.start_sample;
            if (!pending.empty() && start <= pending.back().start) return "conflicting_oamd_time";
            oamd_render::Matrix gains;
            render_error = oamd_render::calculate(*target, screen, frame, update, frame, gains, diagnostic);
            if (render_error != Error::none) return truehd_render_error(render_error);
            pending.push_back({start, au.byte_offset, update.ramp_samples, std::move(gains)});
        }
        if (config.duration) coverage = Coverage{anchor + *config.duration, au.byte_offset};
        else coverage.reset();
        return {};
    }

    void render(const TruehdPcmResult& au, TruehdRenderResult& result) {
        result.epoch = epoch;
        result.output_sample = au.output_sample;
        result.frames = au.frames;
        result.substream_mask = au.substream_mask;
        result.channels = static_cast<unsigned>(target->layout.size());
        if (ramp.target.empty()) ramp.target.assign(au.channels, std::vector<float>(result.channels));

        std::array<std::array<float, frames_per_au>, TruehdPcmResult::max_channels> samples;
        std::array<const float*, TruehdPcmResult::max_channels> inputs;
        std::array<float*, OamdRenderer::max_outputs> outputs;
        // ch_assign is already applied. The decoder verified each OAMD slot
        // against this presentation's column, including bed and ISF identities.
        for (unsigned ch = 0; ch < au.channels; ++ch) {
            for (unsigned i = 0; i < au.frames; ++i)
                samples[ch][i] = static_cast<float>(au.pcm[i * au.channels + ch]) * 0x1p-23f;
            inputs[ch] = samples[ch].data();
        }
        for (unsigned ch = 0; ch < result.channels; ++ch) outputs[ch] = result.planes[ch].data();

        long begin = 0;
        const auto mix_until = [&](long end) {
            if (begin == end) return;
            oamd_render::mix(inputs.data(), outputs.data(), begin, end, ramp.length, ramp.phase,
                             ramp.start, ramp.target);
            ramp.advance(begin, end);
            begin = end;
        };
        while (!pending.empty() && pending.front().start < au.output_sample + au.frames) {
            auto& event = pending.front();
            mix_until(static_cast<long>(event.start - au.output_sample));
            ramp.apply(std::move(event.gains), event.duration, cold_start);
            pending.pop_front();
        }
        mix_until(au.frames);
    }
};

TruehdRenderer::TruehdRenderer(std::unique_ptr<State> state) : state_(std::move(state)) {}
TruehdRenderer::~TruehdRenderer() = default;

TruehdRendererSetup TruehdRenderer::create(OamdRenderConfig config, bool assume_au_offset) {
    if (config.sample_rate != 48000) return {Error::invalid_sample_rate, {}};
    auto [error, target] = oamd_render::setup(config);
    if (error != Error::none) return {error, {}};
    auto state = std::make_unique<State>();
    state->target = std::make_shared<const oamd_render::Target>(std::move(*target));
    state->screen = config.screen;
    state->cold_start = config.cold_start;
    state->epoch = config.epoch;
    state->assume_au_offset = assume_au_offset;
    return {Error::none, std::unique_ptr<TruehdRenderer>(new TruehdRenderer(std::move(state)))};
}

TruehdRenderResult TruehdRenderer::push(std::span<const std::uint8_t> bytes) {
    auto& st = *state_;
    if (!st.failure.empty()) return {TruehdStatus::error, 0, st.error_offset, st.failure, st.render_error};
    const auto au = st.decoder.push(bytes);
    TruehdRenderResult result{au.status, au.consumed_bytes, au.byte_offset, au.error};
    if (au.status != TruehdStatus::unit_ready) return result;
    if (au.sample_rate != 48000) return st.fail(au.consumed_bytes, au.byte_offset, "requires_48khz");
    if (const auto reason = st.schedule(au); !reason.empty())
        return st.fail(au.consumed_bytes, au.byte_offset, reason);
    if (auto& coverage = st.coverage) {
        // Future AUs can only schedule at or after their own first sample.
        // At EOF the interval may include unused encoder padding.
        if (coverage->end < au.output_sample + au.frames)
            return st.fail(au.consumed_bytes, coverage->byte_offset, "unsupported_oamd_duration");
        coverage->ends_in_au = coverage->end <= au.output_sample + State::frames_per_au;
    }
    st.render(au, result);
    for (unsigned ch = 0; ch < result.channels; ++ch) {
        const auto* first = result.planes[ch].data();
        if (!std::all_of(first, first + result.frames, [](float v) { return std::isfinite(v); })) {
            st.render_error = Error::numeric_overflow;
            return st.fail(au.consumed_bytes, au.byte_offset, "numeric_overflow");
        }
    }
    return result;
}

TruehdRenderResult TruehdRenderer::finish() noexcept {
    auto& st = *state_;
    if (!st.failure.empty()) return {TruehdStatus::error, 0, st.error_offset, st.failure, st.render_error};
    const auto end = st.decoder.finish();
    if (end.status == TruehdStatus::error) return {end.status, 0, end.byte_offset, end.error};
    if (!st.pending.empty()) return st.fail(0, st.pending.front().byte_offset, "oamd_update_out_of_range");
    if (st.coverage && !st.coverage->ends_in_au)
        return st.fail(0, st.coverage->byte_offset, "unsupported_oamd_duration");
    if (!st.ramp.has_event) return st.fail(0, end.byte_offset, "missing_embedded_oamd");
    return {end.status, 0, end.byte_offset};
}

void TruehdRenderer::reset(std::uint64_t epoch) noexcept {
    auto& st = *state_;
    st.epoch = epoch;
    st.decoder.reset();
    st.pending.clear();
    st.ramp = {};
    st.coverage.reset();
    st.failure = {};
    st.render_error = Error::none;
}

std::unique_ptr<TruehdRenderer> TruehdRenderer::clone(std::uint64_t epoch) const {
    auto copy = std::make_unique<State>(*state_);
    copy->epoch = epoch;
    return std::unique_ptr<TruehdRenderer>(new TruehdRenderer(std::move(copy)));
}
} // namespace ooa
