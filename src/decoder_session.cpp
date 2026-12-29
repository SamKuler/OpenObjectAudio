// SPDX-License-Identifier: Apache-2.0
#include <ooa/decoder_session.hpp>
#include "decoder_session_input.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <numeric>
#include <utility>

namespace ooa {
namespace {
using Status = DecoderStatus;
using Stage = DecoderStage;
using session_detail::AccessUnit;
constexpr auto max_u64 = std::numeric_limits<std::uint64_t>::max();
constexpr auto max_i64 = std::numeric_limits<std::int64_t>::max();
constexpr auto min_i64 = std::numeric_limits<std::int64_t>::min();

bool add(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    if ((b > 0 && a > max_i64 - b) || (b < 0 && a < min_i64 - b)) return false;
    out = a + b;
    return true;
}
bool multiply(std::int64_t a, std::int64_t positive, std::int64_t& out) noexcept {
    if (a > max_i64 / positive || a < min_i64 / positive) return false;
    out = a * positive;
    return true;
}
void cancel(std::int64_t& numerator, std::int64_t& denominator) noexcept {
    // Remainder fits int64 even for INT64_MIN.
    const auto divisor = std::gcd(numerator % denominator, denominator);
    numerator /= divisor;
    denominator /= divisor;
}
void normalize(DecoderTime& t) noexcept {
    cancel(t.num, t.den);
}
// Prefer the supplied tick scale when it represents the offset exactly.
// Otherwise use a shared rational tick. Every successful path is exact.
std::optional<DecoderTime> shifted(DecoderTime t, std::int64_t samples, std::int64_t rate) {
    if (!samples) return t;
    cancel(samples, rate);
    auto delta = samples, d = rate, n = t.num, scale = t.den;
    cancel(scale, d);
    cancel(delta, n);
    std::int64_t ticks;
    if (d == 1 && n == 1 && multiply(delta, scale, ticks) && add(t.ticks, ticks, ticks))
        return DecoderTime{ticks, t.num, t.den};

    cancel(t.ticks, t.den);
    const auto common = std::gcd(t.den, rate);
    const auto clock_factor = rate / common;
    const auto sample_factor = t.den / common;
    std::int64_t den, base, adjustment;
    if (!multiply(t.den, clock_factor, den) || !multiply(t.ticks, t.num, base) ||
        !multiply(base, clock_factor, base) || !multiply(samples, sample_factor, adjustment) ||
        !add(base, adjustment, ticks)) return {};
    cancel(ticks, den);
    return DecoderTime{ticks, 1, den};
}

Status backend_status(const Eac3DecodeDiagnostic& d) noexcept {
    using S = Eac3DecodeStatus;
    switch (d.status) {
    case S::invalid_access_unit:
        if (d.detail == static_cast<int>(Eac3Error::unsupported_bitstream_id)) return Status::unsupported;
        return Status::corrupt;
    case S::corrupt_audio: case S::corrupt_emdf: return Status::corrupt;
    case S::unsupported_audio_tool: case S::unsupported_substream:
    case S::unsupported_channel: case S::unsupported_emdf_version: return Status::unsupported;
    case S::out_of_memory: return Status::out_of_memory;
    case S::invalid_origin: return Status::limit_exceeded;
    default: return Status::dependency_error;
    }
}

struct Group {
    std::shared_ptr<DecodedBaseFrame> base;
    std::optional<DecoderTime> pts, dts, media_time;
    bool format_change{};
};
struct Prepared {
    Group source;
    JocPayloadSelection carrier{JocCarrierStatus::missing_both, {}};
    std::optional<JocDecodedFrame> parameters;
    std::optional<OamdFrame> native;
    DecoderStreamConfig format;
    bool boundary{};
};

// The byte cursor can be a full AU ahead, and a configuration change can
// start draining the preceding AU. Track the operation that can fail.
struct ReceiveLocation {
    Stage stage{};
    std::uint64_t offset{}, au{};
    std::int64_t sample{};

    void select(const DecodedBaseFrame& b, Stage at = Stage::base) noexcept {
        *this = {at, b.source_byte_offset, b.access_unit, b.scene->data().info.start_sample};
    }
};

JocBindingOrigin oamd_origin(const DecodedBaseFrame& b, const JocCarrierPayload& source) {
    const auto& blob = source.blob();
    return {b.scene->data().info, b.access_unit, blob.source_byte_offset,
            blob.source_bit_offset + source.payload.data.start_bit, source.payload.config, blob.word_swapped};
}

bool complete_update(const JocBoundUpdate& event) noexcept {
    const auto& objects = event.effective().objects;
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto& s = objects[i];
        if (!s.active) continue;
        if (s.additional_table_data.bit_count || !s.gain_db.value || !s.priority.value) return false;
        if (std::holds_alternative<OamdDynamicSlot>(event.source->slots[i].slot) &&
            (!s.position.value || !s.screen.value || !s.zones.value || !s.size.value ||
             !s.snap.value || !s.divergence.value)) return false;
    }
    return true;
}
} // namespace

struct DecoderSession::State {
    const DecoderSessionConfig options;
    const Eac3DecoderOptions base_options;
    Eac3Decoder backend;
    std::optional<JocDecoder> parameters;
    OamdDecoder metadata;
    bool inspected_pair{};
    std::unique_ptr<JocSignalDecoder> signal;
    JocSceneBinding binding;
    session_detail::StreamAssembly stream;
    std::optional<AccessUnit> input;
    std::deque<Group> groups;
    std::optional<Prepared> next;
    std::optional<DecoderStreamConfig> pending, active;
    std::shared_ptr<const DecoderSessionFrame> last_signal;
    DecoderDiagnostic diag;
    std::uint64_t epoch{}, next_au{}, sequence{}, last_config{}, next_offset{};
    std::int64_t next_sample{}, anchor_sample{};
    std::optional<DecoderTime> anchor;
    std::uint32_t anchor_rate{};
    bool have_offset{}, closed{}, ended{}, failed{}, draining{};

    explicit State(DecoderSessionConfig config)
        : options(config), base_options{.independent_substream_id = config.source_id},
          backend(base_options, config.initial_epoch), epoch(config.initial_epoch) {}

    Status fail(Status status, Stage stage, int detail, std::uint64_t offset,
                std::uint64_t au, std::int64_t sample, std::optional<std::uint64_t> bit = {}) {
        failed = true;
        pending.reset();
        diag = {status, stage, detail, epoch, offset, bit, au, sample, {}};
        return status;
    }
    Status fail_group(Status status, Stage stage, int detail) {
        const auto& b = *next->source.base;
        return fail(status, stage, detail, b.source_byte_offset, b.access_unit, b.scene->data().info.start_sample);
    }
    Status parse_au(ReceiveLocation& at) {
        auto packet = std::move(*input);
        input.reset();
        at = {Stage::base, packet.offset, next_au, next_sample};
        auto decoded = backend.decode(packet.bytes, next_au, packet.offset);
        const bool changed = decoded.diagnostic.status == Eac3DecodeStatus::configuration_changed;
        if (changed) {
            backend.reset(epoch, next_sample);
            decoded = backend.decode(packet.bytes, next_au, packet.offset);
        }
        if (!decoded) {
            const auto& d = decoded.diagnostic;
            const auto status = fail(backend_status(d), Stage::base, static_cast<int>(d.status),
                                     d.source_byte_offset, next_au, next_sample, d.source_bit_offset);
            diag.backend = d;
            return status;
        }
        const auto rate = decoded.frames.front().scene->data().info.sample_rate;
        auto time = packet.times.begin();
        std::optional<DecoderTime> source_pts, source_dts;
        bool first = true;
        for (auto& b : decoded.frames) {
            at.select(b);
            const auto& info = b.scene->data().info;
            const bool timed = time != packet.times.end() && time->offset == b.time_group_byte_offset;
            if (timed) {
                source_pts = time->pts;
                source_dts = time->dts;
                ++time;
            }
            if (timed && source_pts) {
                anchor = source_pts;
                anchor_sample = info.start_sample;
                anchor_rate = rate;
            } else if (anchor && anchor_rate != rate) {
                anchor = shifted(*anchor, info.start_sample - anchor_sample, anchor_rate);
                if (!anchor) return fail(Status::limit_exceeded, Stage::timeline, 0,
                                         b.source_byte_offset, next_au, info.start_sample);
                anchor_sample = info.start_sample;
                anchor_rate = rate;
            }
            std::optional<DecoderTime> media;
            if (anchor) {
                media = shifted(*anchor, info.start_sample - anchor_sample, rate);
                if (!media) return fail(Status::limit_exceeded, Stage::timeline, 0,
                                        b.source_byte_offset, next_au, info.start_sample);
            }
            next_sample = info.start_sample + info.sample_count;
            groups.push_back({std::make_shared<DecodedBaseFrame>(std::move(b)), source_pts, source_dts,
                              media, first && changed});
            first = false;
        }
        ++next_au;
        return Status::ok;
    }

    Status parse_scene(Prepared& p, ReceiveLocation& at) {
        auto& pair = *p.carrier.pair;
        const auto& blob = pair.scene->data().blobs[pair.region_index];
        const auto& b = *p.source.base;
        const auto& info = b.scene->data().info;
        at.stage = Stage::joc;
        at.offset = blob.source_byte_offset;
        auto j = parameters->decode(pair.joc().data);
        if (j.error != JocDecodeError::none)
            return fail(j.error == JocDecodeError::unsupported_extension || j.error == JocDecodeError::reserved_downmix
                          ? Status::unsupported : Status::corrupt, Stage::joc, static_cast<int>(j.error),
                        blob.source_byte_offset, b.access_unit, info.start_sample,
                        blob.source_bit_offset + j.error_bit);
        p.boundary |= j.frame.reset_history;
        if (p.boundary) metadata.reset();
        at.stage = Stage::oamd;
        auto m = metadata.decode(pair.oamd().data);
        if (m.error != OamdError::none)
            return fail(m.error == OamdError::unsupported_version ? Status::unsupported : Status::corrupt,
                        Stage::oamd, static_cast<int>(m.error), blob.source_byte_offset, b.access_unit,
                        info.start_sample, blob.source_bit_offset + pair.oamd().data.start_bit + m.error_bit);
        if (active && !p.boundary && active->slots != m.frame.program.slots) {
            p.boundary = true;
            metadata.reset();
            m = metadata.decode(pair.oamd().data);
        }
        if (p.boundary) {
            const auto checked = JocSignalDecoder::check_input(j.frame, *b.scene);
            if (checked != JocSignalStatus::ok)
                return fail_group(Status::unsupported, Stage::reconstruction, static_cast<int>(checked));
            const bool has_lfe = std::ranges::find(p.format.base_layout, SpeakerRole::lfe, &Speaker::role)
                              != p.format.base_layout.end();
            const auto topology = JocSceneBinding::check_topology(m.frame, j.frame.objects.size(), has_lfe);
            if (topology != JocBindingStatus::ok)
                return fail(Status::binding_unresolved, Stage::binding, static_cast<int>(topology),
                            blob.source_byte_offset, b.access_unit, info.start_sample,
                            blob.source_bit_offset + pair.oamd().data.start_bit);
        }
        p.format.slots = m.frame.program.slots;
        p.format.downmix_config = j.frame.downmix_config;
        const auto profile = *joc_signal_format(j.frame.downmix_config, info.sample_rate);
        p.format.signal_profile = profile.name;
        p.format.signal_timing = profile.timing;
        p.format.signal_count = p.format.element_count = static_cast<std::uint32_t>(p.format.slots.size());
        for (const auto& e : m.frame.elements) {
            if (e.alternate_id) continue;
            const auto* objects = std::get_if<OamdObjects>(&e.data);
            const auto* trim = std::get_if<OamdTrim>(&e.data);
            if ((objects && objects->reserved.value_or(0)) || (trim && trim->reserved))
                return fail(Status::binding_unresolved, Stage::binding, static_cast<int>(JocBindingStatus::unresolved_program),
                            blob.source_byte_offset, b.access_unit, info.start_sample,
                            blob.source_bit_offset + pair.oamd().data.start_bit + e.body.offset);
            if (std::holds_alternative<std::monostate>(e.data))
                return fail(Status::unsupported, Stage::oamd, static_cast<int>(OamdIssue::unknown_element),
                            blob.source_byte_offset, b.access_unit, info.start_sample,
                            blob.source_bit_offset + pair.oamd().data.start_bit + e.body.offset);
        }
        for (const auto& issue : m.frame.issues) {
            // Warp affects target positioning only. Keep its diagnostic on the bound source.
            if (issue.issue == OamdIssue::reserved_warp) continue;
            // Inherited properties acquire their effective values when bound in media order.
            if (issue.issue == OamdIssue::missing_predecessor || issue.issue == OamdIssue::unknown_element ||
                issue.issue == OamdIssue::reserved_alternate) continue;
            return fail(Status::binding_unresolved, Stage::oamd, static_cast<int>(issue.issue),
                        blob.source_byte_offset, b.access_unit, info.start_sample,
                        blob.source_bit_offset + pair.oamd().data.start_bit + issue.bit);
        }
        p.parameters = std::move(j.frame);
        p.native = std::move(m.frame);
        return Status::ok;
    }
    Status prepare(ReceiveLocation& at) {
        at.select(*groups.front().base);
        next.emplace();
        auto& p = *next;
        p.source = std::move(groups.front());
        groups.pop_front();
        const auto& b = *p.source.base;
        const auto& data = b.scene->data();
        const auto& info = data.info;
        auto& f = p.format;
        f.source_id = options.source_id;
        f.presentation_id = f.source_id + 1;
        f.access_unit = b.access_unit;
        f.byte_offset = b.source_byte_offset;
        f.start_sample = info.start_sample;
        f.media_time = p.source.media_time;
        f.sample_rate = info.sample_rate;
        f.base_layout = std::get<DirectSpeakers>(data.elements.front().content).layout;
        f.max_frame_samples = JocSignalDecoder::frame_samples;
        f.signal_count = static_cast<std::uint32_t>(data.planes.size());
        f.element_count = static_cast<std::uint32_t>(data.elements.size());
        p.boundary = !active || p.source.format_change;
        if (options.intent == DecoderIntent::complete_scene) {
            at.stage = Stage::carrier;
            p.carrier = select_joc_payloads(b);
            if (!p.carrier.pair)
                return fail_group(Status::binding_unresolved, Stage::carrier, static_cast<int>(p.carrier.status));
            const auto timing = p.carrier.pair->signal_timing();
            if (timing != JocCarrierTiming::frame)
                return fail_group(Status::unsupported, Stage::carrier, static_cast<int>(timing));
            if (auto status = parse_scene(p, at); status != Status::ok) return status;
        }
        if (p.boundary && last_signal) begin_drain();
        return Status::ok;
    }
    void begin_drain() {
        signal->finish();
        binding.finish();
        draining = true;
    }
    void relabel(Group& g) {
        if (g.base->scene->data().info.epoch == epoch) return;
        auto data = g.base->scene->data();
        data.info.epoch = epoch;
        g.base->scene = SceneFrame::create(data).frame;
    }

    DecoderReceiveResult bind_output(ReceiveLocation& at, std::shared_ptr<DecoderSessionFrame> out,
                                     const JocSignalBlock& block, std::optional<DecoderTime> source_time) {
        at.stage = Stage::binding;
        at.sample = block.info().start_sample;
        const auto result = binding.bind(block);
        const auto& b = *out->base;
        const auto& owner = b.scene->data().info;
        if (!result.frame) return {fail(Status::binding_unresolved, Stage::binding, static_cast<int>(result.status),
                                        b.source_byte_offset, b.access_unit, owner.start_sample), {}};
        for (const auto& u : result.frame->updates) {
            if (!complete_update(u))
                return {fail(Status::binding_unresolved, Stage::binding, static_cast<int>(JocBindingStatus::unresolved_program),
                             u.source->origin.source_byte_offset, u.source->origin.access_unit, u.start_sample,
                             u.source->origin.source_bit_offset), {}};
        }
        const auto& i = block.info();
        out->info = {epoch, i.sample_rate, i.start_sample, i.sample_count, {}};
        const auto local = [&](std::int64_t sample) {
            return static_cast<std::uint32_t>(std::clamp<std::int64_t>(sample - i.start_sample, 0, i.sample_count));
        };
        const auto begin = local(active->start_sample);
        const auto end = local(owner.start_sample + owner.sample_count);
        out->info.codec_valid = {begin, end};
        if (begin < end && !result.frame->current &&
            (result.frame->updates.empty() || result.frame->updates.front().start_sample > i.start_sample + begin)) {
            const auto& origin = result.frame->audio_owner->origin;
            return {fail(Status::binding_unresolved, Stage::binding, static_cast<int>(JocBindingStatus::need_metadata),
                         origin.source_byte_offset, origin.access_unit, i.start_sample + begin, origin.source_bit_offset), {}};
        }
        if (source_time) {
            out->media_time = shifted(*source_time, i.start_sample - owner.start_sample, i.sample_rate);
            if (!out->media_time)
                return {fail(Status::limit_exceeded, Stage::timeline, 0, b.source_byte_offset,
                             b.access_unit, i.start_sample), {}};
        }
        out->bound = result.frame;
        out->applied_clip_gain = i.clip_gain ? std::optional{i.clip_gain->target} : std::nullopt;
        out->sequence = sequence++;
        return {Status::ok, std::move(out)};
    }

    std::optional<DecoderTime> last_source_time;
    DecoderReceiveResult drain(ReceiveLocation& at) {
        at.select(*last_signal->base, Stage::reconstruction);
        at.sample = last_signal->info.start_sample + last_signal->info.sample_count;
        auto r = signal->receive(JocSignalDecoder::frame_samples);
        if (r.status == JocSignalStatus::end_of_stream) {
            draining = false;
            last_signal.reset();
            last_source_time.reset();
            signal->reset();
            binding.reset();
            return {Status::end, {}};
        }
        if (r.status != JocSignalStatus::ok) {
            const auto& b = *last_signal->base;
            return {fail(Status::dependency_error, Stage::reconstruction, static_cast<int>(r.status),
                         b.source_byte_offset, b.access_unit, b.scene->data().info.start_sample), {}};
        }
        at.sample = r.block.info().start_sample;
        return bind_output(at, std::make_shared<DecoderSessionFrame>(*last_signal), r.block, last_source_time);
    }
    DecoderReceiveResult emit(ReceiveLocation& at) {
        auto& p = *next;
        auto& b = *p.source.base;
        at.select(b);
        relabel(p.source);
        if (options.intent != DecoderIntent::complete_scene) {
            at.stage = Stage::carrier;
            p.carrier = select_joc_payloads(b);
        }
        at.stage = Stage::base;
        auto out = std::make_shared<DecoderSessionFrame>();
        out->base = p.source.base;
        out->base_options = base_options;
        out->config_id = active->config_id;
        out->source_id = active->source_id;
        out->presentation_id = active->presentation_id;
        out->info = b.scene->data().info;
        out->source_pts = p.source.pts;
        out->source_dts = p.source.dts;
        out->media_time = p.source.media_time;
        out->carrier = p.carrier.status;
        out->clip_gain_interpretation = options.clip_gain;
        if (p.carrier.pair) {
            out->strict_wrapper = p.carrier.pair->strict_wrapper();
            out->carrier_timing = p.carrier.pair->signal_timing();
        }
        if (options.intent == DecoderIntent::inspect) {
            if (p.source.format_change) {
                metadata.reset();
                if (parameters) parameters->reset();
            }
            out->inspect_oamd_source = p.carrier.oamd;
            out->inspect_joc_source = p.carrier.joc;
            if (parameters && p.carrier.joc) {
                const auto& source = *p.carrier.joc;
                at.stage = Stage::joc;
                at.offset = source.blob().source_byte_offset;
                auto parsed = parameters->decode(source.payload.data);
                if (parsed.error == JocDecodeError::none) {
                    // A standalone JOC counter cannot establish continuity
                    // for the next associated OAMD, even if it is consecutive.
                    if (p.carrier.pair && (!inspected_pair || parsed.frame.reset_history))
                        metadata.reset();
                    out->downmix_config = parsed.frame.downmix_config;
                    out->clip_gain_x = parsed.frame.clip_gain_x;
                    out->clip_gain_y = parsed.frame.clip_gain_y;
                    out->inspect_parameters = std::make_shared<JocDecodedFrame>(std::move(parsed.frame));
                } else {
                    out->inspect_joc_error = parsed.error;
                    out->inspect_joc_error_bit = source.blob().source_bit_offset + parsed.error_bit;
                    parameters->reset();
                }
            } else if (parameters) {
                parameters->reset();
            }
            inspected_pair = p.carrier.pair.has_value();
            if (p.carrier.oamd) {
                const auto& source = *p.carrier.oamd;
                at.stage = Stage::oamd;
                at.offset = source.blob().source_byte_offset;
                out->inspect_origin = oamd_origin(b, source);
                auto parsed = metadata.decode(source.payload.data);
                if (parsed.error == OamdError::none)
                    out->inspect_native = std::make_shared<OamdFrame>(std::move(parsed.frame));
                else {
                    out->inspect_oamd_error = parsed.error;
                    out->inspect_oamd_error_bit = out->inspect_origin->source_bit_offset + parsed.error_bit;
                    metadata.reset();
                }
            } else {
                metadata.reset();
            }
        }
        if (!p.parameters) {
            out->sequence = sequence++;
            next.reset();
            return {Status::ok, std::move(out)};
        }

        const auto& j = *p.parameters;
        at.stage = Stage::binding;
        const auto bs = binding.submit(oamd_origin(b, *p.carrier.oamd), *p.native);
        if (bs != JocBindingStatus::ok)
            return {fail_group(Status::binding_unresolved, Stage::binding, static_cast<int>(bs)), {}};
        at.stage = Stage::reconstruction;
        const auto ss = signal->submit(j, *b.scene);
        if (ss != JocSignalStatus::ok)
            return {fail_group(ss == JocSignalStatus::numerical_failure ? Status::dependency_error : Status::unsupported,
                               Stage::reconstruction, static_cast<int>(ss)), {}};
        out->downmix_config = j.downmix_config;
        out->clip_gain_x = j.clip_gain_x;
        out->clip_gain_y = j.clip_gain_y;
        auto r = signal->receive(JocSignalDecoder::frame_samples);
        if (r.status != JocSignalStatus::ok)
            return {fail_group(Status::dependency_error, Stage::reconstruction, static_cast<int>(r.status)), {}};
        auto result = bind_output(at, std::move(out), r.block, p.source.media_time);
        last_source_time = p.source.media_time;
        last_signal = result.frame;
        next.reset();
        return result;
    }

    DecoderReceiveResult receive(ReceiveLocation& at) {
        if (failed) return {Status::invalid_state, {}};
        if (pending) return {Status::config_changed, {}};
        for (;;) {
            if (draining) {
                auto r = drain(at);
                if (r.status != Status::end) return r;
            }
            if (next) {
                if (next->boundary) {
                    pending = std::move(next->format);
                    pending->config_id = ++last_config;
                    return {Status::config_changed, {}};
                }
                return emit(at);
            }
            if (!groups.empty()) {
                if (auto s = prepare(at); s != Status::ok) return {s, {}};
                continue;
            }
            if (input) {
                if (auto s = parse_au(at); s != Status::ok) return {s, {}};
                continue;
            }
            if (!closed) return {Status::need_input, {}};
            if (options.input_mode == DecoderInputMode::byte_stream && !ended) {
                const auto s = stream.finish(input, diag);
                if (s == Status::ok) continue;
                if (s != Status::end) {
                    failed = true;
                    diag.epoch = epoch;
                    diag.access_unit = next_au;
                    return {s, {}};
                }
            }
            if (last_signal) {
                begin_drain();
                continue;
            }
            ended = true;
            return {Status::end, {}};
        }
    }
};

DecoderSession::DecoderSession(std::unique_ptr<State> s) : state_(std::move(s)) {}
DecoderSession::~DecoderSession() = default;

std::pair<DecoderStatus, std::unique_ptr<DecoderSession>>
DecoderSession::create(DecoderSessionConfig config, std::optional<DecoderTables> tables) {
    if (config.input_mode != DecoderInputMode::access_unit && config.input_mode != DecoderInputMode::byte_stream)
        return {Status::invalid_argument, nullptr};
    if (config.intent != DecoderIntent::inspect && config.intent != DecoderIntent::base_audio &&
        config.intent != DecoderIntent::complete_scene) return {Status::invalid_argument, nullptr};
    if (config.source_id >= 8) return {Status::unsupported, nullptr};
    if (config.clip_gain != JocClipGainInterpretation::encoded_downmix &&
        config.clip_gain != JocClipGainInterpretation::etsi_103420) return {Status::unsupported, nullptr};
    try {
        auto state = std::make_unique<State>(config);
        if (config.intent == DecoderIntent::complete_scene && !tables) return {Status::unsupported, nullptr};
        if (tables && config.intent != DecoderIntent::base_audio) {
            state->parameters = JocDecoder::create(tables->codebooks);
            if (!state->parameters) return {Status::invalid_argument, nullptr};
        }
        if (config.intent == DecoderIntent::complete_scene) {
            if (!std::ranges::all_of(tables->window, [](float x) { return std::isfinite(x); }))
                return {Status::invalid_argument, nullptr};
            state->signal = std::make_unique<JocSignalDecoder>(tables->window, JocSignalOptions{config.clip_gain});
        }
        return {Status::ok, std::unique_ptr<DecoderSession>(new DecoderSession(std::move(state)))};
    } catch (const std::bad_alloc&) { return {Status::out_of_memory, nullptr}; }
}

DecoderPushResult DecoderSession::push(DecoderInput input) {
    auto& s = *state_;
    if (s.failed || s.closed) return {Status::invalid_state, 0};
    const auto origin = input.byte_offset.value_or(s.next_offset);
    if (input.epoch != s.epoch || input.bytes.empty() || input.bytes.size() > max_u64 - origin)
        return {Status::invalid_argument, 0};
    for (auto* t : {&input.pts, &input.dts}) {
        if (!*t) continue;
        if ((*t)->num <= 0 || (*t)->den <= 0) return {Status::invalid_argument, 0};
        normalize(**t);
    }
    if (s.input || s.pending || s.next || !s.groups.empty() || s.draining) return {Status::need_output, 0};
    try {
        DecoderPushResult r;
        if (s.options.input_mode == DecoderInputMode::access_unit) {
            if (input.bytes.size() > session_detail::max_au_bytes)
                return {s.fail(Status::limit_exceeded, Stage::input, 0, origin, s.next_au, s.next_sample), 0};
            AccessUnit unit{{input.bytes.begin(), input.bytes.end()}, origin, {}};
            if (input.pts || input.dts) unit.times.push_back({origin, input.pts, input.dts});
            s.input.emplace(std::move(unit));
            r = {Status::ok, input.bytes.size()};
        } else {
            if ((s.have_offset && origin != s.next_offset) || !s.stream.valid_anchor(input))
                return {Status::invalid_argument, 0};
            r = s.stream.push(input, origin, s.input, s.diag);
            if (r.status != Status::ok) {
                s.failed = true;
                s.diag.epoch = s.epoch;
                // Completing the previous AU can consume the first frame of the next.
                s.diag.access_unit = s.next_au + s.input.has_value();
            }
        }
        s.next_offset = origin + r.consumed_bytes;
        s.have_offset = true;
        return r;
    } catch (const std::bad_alloc&) {
        return {s.fail(Status::out_of_memory, Stage::input, 0, origin, s.next_au, s.next_sample), 0};
    }
}
DecoderReceiveResult DecoderSession::receive() {
    auto& s = *state_;
    ReceiveLocation at;
    try { return s.receive(at); }
    catch (const std::bad_alloc&) {
        return {s.fail(Status::out_of_memory, at.stage, 0, at.offset, at.au, at.sample), {}};
    }
}
DecoderStatus DecoderSession::finish() noexcept {
    if (state_->failed) return Status::invalid_state;
    state_->closed = true;
    return Status::ok;
}
const DecoderStreamConfig* DecoderSession::pending_config() const noexcept {
    return state_->pending ? &*state_->pending : nullptr;
}
const DecoderDiagnostic& DecoderSession::diagnostic() const noexcept { return state_->diag; }

DecoderStatus DecoderSession::accept_config(std::uint64_t id, std::uint64_t epoch) {
    auto& s = *state_;
    if (!s.pending) return Status::invalid_state;
    if (id != s.pending->config_id || (s.active ? epoch == s.epoch : epoch != s.epoch))
        return Status::invalid_argument;
    s.active = std::move(s.pending);
    s.pending.reset();
    s.epoch = epoch;
    s.backend.set_epoch(epoch);
    s.next->boundary = false;
    return Status::ok;
}
DecoderStatus DecoderSession::reset(std::uint64_t epoch) {
    auto& s = *state_;
    if (epoch == s.epoch) return Status::invalid_argument;
    s.backend.reset(epoch, 0);
    if (s.signal) s.signal->reset();
    if (s.parameters) s.parameters->reset();
    s.metadata.reset();
    s.inspected_pair = false;
    s.binding.reset();
    s.stream = {};
    s.input.reset();
    s.groups.clear();
    s.next.reset();
    s.active.reset();
    s.pending.reset();
    s.last_signal.reset();
    s.last_source_time.reset();
    s.diag = {};
    s.epoch = epoch;
    s.next_offset = s.next_au = s.sequence = 0;
    s.next_sample = s.anchor_sample = 0;
    s.anchor.reset();
    s.anchor_rate = 0;
    s.have_offset = s.failed = s.closed = s.ended = s.draining = false;
    return Status::ok;
}
} // namespace ooa
