// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>
#include "oamd_mix.hpp"
#include "../truehd_oamd.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <type_traits>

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
    std::shared_ptr<const oamd_render::Target> target;
    std::optional<OamdTargetScreen> screen;
    OamdColdStart cold_start;
    bool assume_au_offset;
    TruehdEvolutionClock clock;
    std::uint64_t epoch;
    TruehdDecoder decoder{TruehdPresentation::fourth};
    struct Event {
        std::uint64_t start, byte_offset;
        unsigned duration;
        oamd_render::Matrix gains;
    };
    // Both coded offsets are bounded by 2047 samples.
    std::deque<Event> pending;
    // Divergence is the only object attribute inherited across payloads.
    using Divergence = std::array<OamdValue<double>, TruehdPcmResult::max_channels>;
    struct Announcement {
        std::uint64_t anchor, key;
        std::uint8_t primary_code, secondary_code;
        EmdfPayloadConfig config;
        std::vector<std::uint8_t> payload;
        Divergence divergence{};
        bool operator==(const Announcement&) const = default;
    };
    std::optional<Announcement> announced;
    Divergence last_divergence{};
    std::vector<Announcement> earlier_announcements;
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

    template <class Result>
    Result fail(std::size_t consumed, std::uint64_t offset, std::string_view reason) noexcept {
        failure = reason;
        error_offset = offset;
        return {TruehdStatus::error, consumed, offset, reason, render_error};
    }

    std::string_view schedule(const TruehdPcmResult& au) {
        if (au.uninterpreted_extra) return "uninterpreted_extra";
        // Outer offsets are nonnegative. Only anchors still reachable from
        // this AU can recur, even if inner delays put the anchors out of order.
        std::erase_if(earlier_announcements, [&](const auto& a) { return a.anchor < au.output_sample; });
        if (!au.oamd) return {};
        const auto& metadata = *au.oamd;
        const auto& frame = metadata.frame;
        const auto& config = metadata.config;
        const detail::TruehdOamdClock timing{au.sample_rate};
        const auto outer = timing.evolution(config, clock);
        if (!outer) return "unsupported_oamd_clock";
        if (!config.sample_offset && (!assume_au_offset || config.frame_aligned == false))
            return "missing_oamd_offset";
        OamdRenderDiagnostic diagnostic;
        render_error = oamd_render::check_source(frame, diagnostic);
        if (render_error != Error::none) return truehd_render_error(render_error);
        const auto [objects, error] = detail::truehd_objects(frame);
        if (!objects) return error;
        // Coverage and updates share the resolved anchor, including an
        // omitted zero. The first update may still have an inner delay.
        const auto anchor = au.output_sample + outer->offset;
        const auto& first = objects->updates.front();
        Announcement current{anchor, metadata.key_id, metadata.primary_code, metadata.secondary_code,
                             config, frame.payload};
        current.config.sample_offset.reset(); // Compared on the absolute clock.
        std::ranges::transform(first.objects, current.divergence.begin(), &OamdObjectState::divergence);
        if (announced == current) return {};
        // The decoder reads A, B, A in coded order. The replay of A must
        // leave B's final divergence intact for the next payload to inherit.
        const auto& last = objects->updates.back().objects;
        if (std::ranges::find(earlier_announcements, current) != earlier_announcements.end() &&
            std::ranges::equal(last, std::span{last_divergence}.first(au.channels),
                               {}, &OamdObjectState::divergence))
            return {};
        // A restatement at a new time still starts a ramp. For a single
        // update the last scheduled matrix is its target, even if the
        // previous activation is pending or its ramp is incomplete.
        const bool same_target = objects->updates.size() == 1 && announced &&
                                 announced->payload == current.payload && announced->divergence == current.divergence;
        if (announced && announced->anchor >= au.output_sample + au.frames)
            earlier_announcements.push_back(std::move(*announced));
        announced = std::move(current);
        std::ranges::transform(last, last_divergence.begin(), &OamdObjectState::divergence);
        if (coverage && anchor + timing.pcm_samples(first.start_sample) != coverage->end)
            return "unsupported_oamd_duration";

        // The OAMD decoder resolved block and divergence references in coded
        // order. Require the same predecessor in presentation time. All past
        // activations precede this AU since both offsets are nonnegative.
        for (const auto& update : objects->updates) {
            // A ramp of D samples reaches its target on the sample at start + D.
            const auto offset = timing.pcm_samples(update.start_sample);
            const auto duration = timing.pcm_samples(update.ramp_samples);
            if (config.duration && offset + duration >= outer->duration)
                return "unsupported_oamd_duration";
            const auto start = anchor + offset;
            if (!pending.empty() && start <= pending.back().start) return "conflicting_oamd_time";
            oamd_render::Matrix gains;
            if (same_target) {
                gains = pending.empty() ? ramp.target : pending.back().gains;
            } else {
                render_error = oamd_render::calculate(*target, screen, frame, update, frame, gains, diagnostic);
                if (render_error != Error::none) return truehd_render_error(render_error);
            }
            pending.push_back({start, au.byte_offset, duration, std::move(gains)});
        }
        if (config.duration) coverage = Coverage{anchor + outer->duration, au.byte_offset};
        else coverage.reset();
        return {};
    }

    void render(const TruehdPcmResult& au, auto& result) {
        result.epoch = epoch;
        result.output_sample = au.output_sample;
        result.frames = au.frames;
        result.substream_mask = au.substream_mask;
        result.channels = static_cast<unsigned>(target->layout.size());
        if (ramp.target.empty()) ramp.target.assign(au.channels, std::vector<float>(result.channels));

        using Plane = typename decltype(result.planes)::value_type;
        std::array<Plane, TruehdPcmResult::max_channels> samples;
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

    template <class Result>
    Result push(std::span<const std::uint8_t> bytes) {
        if (!failure.empty()) return {TruehdStatus::error, 0, error_offset, failure, render_error};
        const auto au = decoder.push(bytes);
        Result result{au.status, au.consumed_bytes, au.byte_offset, au.error};
        if (au.status != TruehdStatus::unit_ready) return result;
        if constexpr (std::is_same_v<Result, TruehdNativeRenderResult>) {
            result.sample_rate = au.sample_rate;
        } else if (au.sample_rate != 48000) {
            return fail<Result>(au.consumed_bytes, au.byte_offset, "requires_48khz");
        }
        if (const auto reason = schedule(au); !reason.empty())
            return fail<Result>(au.consumed_bytes, au.byte_offset, reason);
        if (coverage) {
            // Future AUs can only schedule at or after their own first sample.
            // At EOF the interval may include unused encoder padding.
            if (coverage->end < au.output_sample + au.frames)
                return fail<Result>(au.consumed_bytes, coverage->byte_offset, "unsupported_oamd_duration");
            coverage->ends_in_au = coverage->end <= au.output_sample + au.sample_rate / 1200;
        }
        render(au, result);
        for (unsigned ch = 0; ch < result.channels; ++ch) {
            const auto* first = result.planes[ch].data();
            if (!std::all_of(first, first + result.frames, [](float v) { return std::isfinite(v); })) {
                render_error = Error::numeric_overflow;
                return fail<Result>(au.consumed_bytes, au.byte_offset, "numeric_overflow");
            }
        }
        return result;
    }

    template <class Result>
    Result finish() noexcept {
        if (!failure.empty()) return {TruehdStatus::error, 0, error_offset, failure, render_error};
        const auto end = decoder.finish();
        if (end.status == TruehdStatus::error) return {end.status, 0, end.byte_offset, end.error};
        if (!pending.empty()) return fail<Result>(0, pending.front().byte_offset, "oamd_update_out_of_range");
        if (coverage && !coverage->ends_in_au)
            return fail<Result>(0, coverage->byte_offset, "unsupported_oamd_duration");
        if (!ramp.has_event) return fail<Result>(0, end.byte_offset, "missing_embedded_oamd");
        return {end.status, 0, end.byte_offset};
    }
};

TruehdRenderer::TruehdRenderer(std::unique_ptr<State> state) : state_(std::move(state)) {}
TruehdRenderer::~TruehdRenderer() = default;

TruehdRendererSetup TruehdRenderer::create(OamdRenderConfig config, bool assume_au_offset) {
    return create_native(std::move(config), assume_au_offset, TruehdEvolutionClock::unambiguous);
}

TruehdRendererSetup TruehdRenderer::create_native(OamdRenderConfig config, bool assume_au_offset,
                                                  TruehdEvolutionClock clock) {
    if (config.sample_rate != 48000) return {Error::invalid_sample_rate, {}};
    auto [error, target] = oamd_render::setup(config);
    if (error != Error::none) return {error, {}};
    auto state = std::make_unique<State>();
    state->target = std::make_shared<const oamd_render::Target>(std::move(*target));
    state->screen = config.screen;
    state->cold_start = config.cold_start;
    state->epoch = config.epoch;
    state->assume_au_offset = assume_au_offset;
    state->clock = clock;
    return {Error::none, std::unique_ptr<TruehdRenderer>(new TruehdRenderer(std::move(state)))};
}

TruehdRenderResult TruehdRenderer::push(std::span<const std::uint8_t> bytes) {
    return state_->push<TruehdRenderResult>(bytes);
}

TruehdNativeRenderResult TruehdRenderer::push_native(std::span<const std::uint8_t> bytes) {
    return state_->push<TruehdNativeRenderResult>(bytes);
}

TruehdRenderResult TruehdRenderer::finish() noexcept {
    return state_->finish<TruehdRenderResult>();
}

TruehdNativeRenderResult TruehdRenderer::finish_native() noexcept {
    return state_->finish<TruehdNativeRenderResult>();
}

void TruehdRenderer::reset(std::uint64_t epoch) noexcept {
    auto& st = *state_;
    st.epoch = epoch;
    st.decoder.reset();
    st.pending.clear();
    st.announced.reset();
    st.earlier_announcements.clear();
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
