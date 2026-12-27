// SPDX-License-Identifier: Apache-2.0
#include "ooa/iamf_reader.hpp"

#include "channel_layout.hpp"
#include "oar_backend.hpp"
#include "obu.hpp"
#include "../iamf_curve.hpp"

extern "C" {
#include <IAMF_decoder.h>
#include <IAMF_observer.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace ooa {
namespace {

using namespace iamf_detail;

IamfAnimation animation(std::uint32_t value) {
    return value == IAMF_OBSERVED_LINEAR ? IamfAnimation::linear
           : value == IAMF_OBSERVED_BEZIER ? IamfAnimation::bezier
                                            : IamfAnimation::step;
}

IamfParameterType parameter_type(std::uint32_t type) {
    if (type == 0) return IamfParameterType::mix_gain;
    if (type == 3 || type == 6) return IamfParameterType::polar;
    return IamfParameterType::cartesian;
}

// a * b / c rounded down, with remainder, for b and c below 2^32.
std::pair<std::uint64_t, std::uint64_t> scale(std::uint64_t a, std::uint32_t b, std::uint32_t c) {
    const std::uint64_t whole = a / c, rest = a % c;
    return {whole * b + rest * b / c, rest * b % c};
}

} // namespace

struct IamfReader::State {
    IamfReaderConfig config;
    IamfPlayback playback;
    IAMF_DecoderHandle decoder{};
    bool configured{}, finished{}, failed{};
    std::vector<std::uint8_t> buffer;
    std::uint64_t consumed{};        // Stream bytes handed to libiamf.
    std::size_t stream_count{};
    std::optional<bool> delimited; // The first temporal unit sets the convention for this sequence.
    std::uint64_t unit_offset{};     // First byte of the unit being decoded.
    bool unit_delivered{};           // libiamf delivered a unit during the current call.
    std::uint64_t units{};
    std::int64_t next_sample{};
    std::vector<IamfElementInfo> elements;
    std::optional<std::uint32_t> presentation;
    std::optional<IamfDiagnostic> observer_failure;
    IamfDiagnostic diagnostic;
    IamfFrame pending;
    std::deque<IamfFrame> ready;
    // Subblocks of each parameter, keyed by parameter ID, and the sample where
    // the last delivered parameter block ends.
    struct Timeline {
        std::optional<std::uint64_t> last_block_unit;
        std::int64_t end_sample{std::numeric_limits<std::int64_t>::min()};
        std::vector<IamfSubblock> subblocks;
    };
    std::map<std::uint32_t, Timeline> timelines;
    std::vector<float> scratch;
    IamfDescriptors descriptors; // Recorded before libiamf sees them.
    iamf_detail::DescriptorContext descriptor_context;
    bool descriptors_done{};
    std::uint32_t selected_id{}, rate{}; // The selected presentation and its sample rate.
    std::uint32_t output_channels{2};    // Of libiamf's own output, which the reader discards.
    std::map<std::uint64_t, std::vector<std::uint64_t>> substreams; // Audio element -> substream IDs.
    // A physical unit may still have unselected audio after libiamf
    // delivers the selected frame. Keep the IDs until the next unit.
    std::set<std::uint64_t> unit_substreams;
    std::optional<AudioTrim> unit_trim; // Set by the first selected substream in this unit.
    enum class TrimPhase { priming, audio, ended } trim_phase{TrimPhase::priming};

    State(IamfReaderConfig c, IamfPlayback p) : config(c), playback(p), next_sample(c.start_sample) { open(); }
    ~State() { close(); }

    void open() {
        decoder = IAMF_decoder_open();
        if (!decoder) return;
        IAMF_decoder_set_profile(decoder, IA_PROFILE_ADVANCED_2);
        IAMF_decoder_output_layout_set_sound_system(decoder, SOUND_SYSTEM_A);
        IAMF_decoder_peak_limiter_enable(decoder, 0);
        IAMF_Observer observer{};
        observer.user = this;
        observer.presentation = [](void* user, std::uint32_t id, const IAMF_ObservedElement* e, std::uint32_t n) {
            static_cast<State*>(user)->on_presentation(id, std::span(e, n));
        };
        observer.element_frame = [](void* user, const IAMF_ObservedElementFrame* frame) {
            static_cast<State*>(user)->on_element(*frame);
        };
        observer.presentation_frame = [](void* user, const IAMF_ObservedParameter* g, std::uint32_t n,
                                         std::uint32_t frames) {
            static_cast<State*>(user)->on_presentation_frame(std::span(g, n), frames);
        };
        IAMF_decoder_set_observer(decoder, &observer);
    }
    void close() {
        if (decoder) IAMF_decoder_close(decoder);
        decoder = nullptr;
    }

    IamfStatus fail(IamfStage stage, IamfStatus status, std::uint64_t offset, std::string message,
                    int error = 0, std::optional<std::uint32_t> element = {}) {
        failed = true;
        diagnostic = {stage, status, offset, element, error, std::move(message)};
        return status;
    }

    void observer_fail(IamfStage stage, IamfStatus status, std::string message,
                       std::optional<std::uint32_t> element = {}) {
        if (!observer_failure)
            observer_failure = IamfDiagnostic{.stage = stage, .status = status, .element_id = element,
                                              .message = std::move(message)};
    }

    void on_presentation(std::uint32_t id, std::span<const IAMF_ObservedElement> observed) {
        presentation = id;
        elements.clear();
        std::uint64_t channels = 0;
        for (const auto& e : observed) {
            IamfElementInfo info;
            info.id = e.element_id;
            info.type = e.type == IAMF_OBSERVED_OBJECT_BASED ? IamfElementType::object_based
                        : e.type == IAMF_OBSERVED_SCENE_BASED ? IamfElementType::scene_based
                                                              : IamfElementType::channel_based;
            info.channels = e.channels;
            info.sample_rate = e.sampling_rate;
            info.samples_per_frame = e.samples_per_frame;
            // libiamf numbers an expanded layout 16 plus its expanded code.
            if (e.loudspeaker_layout >= 16) {
                info.loudspeaker_layout = 15;
                info.expanded_loudspeaker_layout = static_cast<std::uint32_t>(e.loudspeaker_layout - 16);
            } else if (e.loudspeaker_layout >= 0) {
                info.loudspeaker_layout = static_cast<std::uint32_t>(e.loudspeaker_layout);
            }
            info.sub_mix = e.sub_mix_index;
            info.headphones_rendering_mode = e.headphones_rendering_mode;
            info.binaural_filter_profile = e.binaural_filter_profile;
            info.mix_gain_parameter_id = e.mix_gain_parameter_id;
            // The descriptor's flag says whether a position exists; parameter ID 0 is a valid ID.
            if (e.has_position) info.position_parameter_id = e.position_parameter_id;
            if (e.gain_offset_enabled) info.gain_offset_db = e.gain_offset_db;
            channels += e.channels;
            elements.push_back(info);
        }
        std::ranges::sort(elements, {}, &IamfElementInfo::id);
        if (elements.size() > config.max_elements)
            observer_fail(IamfStage::element, IamfStatus::resource_limit, "too many audio elements");
        else if (channels > config.max_channels)
            observer_fail(IamfStage::element, IamfStatus::resource_limit, "too many element channels");
        for (const auto& e : elements) {
            // Spatial headphone elements and untargeted reads use the highest layer.
            const auto d = std::ranges::find(descriptors.elements, e.id, &IamfElementDescriptor::id);
            if (d != descriptors.elements.end() && d->layers > 1 && e.loudspeaker_layout) {
                const auto& layouts = d->layer_layouts;
                const bool highest = playback == IamfPlayback::headphones ? e.headphones_rendering_mode != 0
                                                                         : !config.playback_sound_system;
                if (highest && *e.loudspeaker_layout != layouts.back())
                    observer_fail(IamfStage::element, IamfStatus::unsupported,
                                  "libiamf reconstructs layout " + std::to_string(*e.loudspeaker_layout) +
                                      ", not the highest layer's layout " + std::to_string(layouts.back()),
                                  e.id);
                else if (std::ranges::find(layouts, *e.loudspeaker_layout) == layouts.end())
                    observer_fail(IamfStage::element, IamfStatus::invalid_data,
                                  "libiamf reconstructs a layout the element has no layer of", e.id);
            }
            if (e.sample_rate != rate)
                observer_fail(IamfStage::codec, IamfStatus::unsupported,
                              "elements of the presentation differ in sample rate", e.id);
            if (e.channels == 0)
                observer_fail(IamfStage::element, IamfStatus::invalid_data, "element without channels", e.id);
            if (e.channels > 255)
                observer_fail(IamfStage::element, IamfStatus::resource_limit, "more than 255 channels in an element", e.id);
        }
    }

    const IamfElementInfo* element(std::uint32_t id) const {
        auto it = std::ranges::find(elements, id, &IamfElementInfo::id);
        return it == elements.end() ? nullptr : &*it;
    }

    // Appends newly delivered subblocks to the parameter's timeline and returns
    // every subblock overlapping [first, first + count) on the element's clock.
    // libiamf hands over a whole parameter block when it starts; the block
    // starts at the first sample of that frame, or where the previous block of
    // the same parameter ends. Ticks become samples relative to the block
    // start, rounded down (IAMF section 7.5).
    IamfParameter parameter(const IAMF_ObservedParameter& observed, std::int64_t first, std::uint32_t count,
                            std::uint32_t sample_rate) {
        IamfParameter result;
        result.id = observed.parameter_id;
        result.rate = observed.parameter_rate;
        result.type = parameter_type(observed.parameter_type);
        result.defaulted = observed.defaulted != 0;
        if (!result.rate || !sample_rate) return result;
        const auto end = first + count;
        auto convert = [&](const IAMF_ObservedSubblock& s) {
            IamfSubblock out;
            out.animation = animation(s.animation);
            out.count = std::min<std::uint32_t>(s.count, 2);
            for (std::uint32_t k = 0; k < out.count; ++k)
                for (std::uint32_t c = 0; c < 3; ++c) {
                    const auto& v = s.values[k][c];
                    out.values[k][c] = {v.start, v.end, v.control, v.control_relative_time};
                }
            return out;
        };
        // Bezier control points on the sample clock; every other value's at the subblock's start.
        auto place_controls = [&](IamfSubblock& s) {
            for (std::uint32_t k = 0; k < s.count; ++k)
                for (auto& v : s.values[k])
                    v.control_sample = s.animation != IamfAnimation::bezier
                                           ? s.begin_sample
                                           : detail::iamf_control_sample(
                                                 s.block_start_sample, s.begin_tick, s.duration_ticks,
                                                 static_cast<std::uint32_t>(std::lround(v.control_relative_time * 256)),
                                                 result.rate, sample_rate);
        };
        if (result.defaulted) {
            if (observed.subblock_count) {
                auto held = convert(observed.subblocks[0]);
                held.begin_sample = held.block_start_sample = first;
                held.end_sample = end;
                held.duration_ticks = scale(count, result.rate, sample_rate).first;
                place_controls(held);
                result.subblocks.push_back(held);
            }
            timelines.erase(result.id);
            return result;
        }
        auto& timeline = timelines[result.id];
        // libiamf reports the same parameter block for each referencing
        // element and sub-mix. Advance its timeline once, then give every
        // consumer its own window onto the shared subblocks.
        if (observed.subblock_count && timeline.last_block_unit != units) {
            timeline.last_block_unit = units;
            const auto block = std::max(first, timeline.end_sample);
            std::erase_if(timeline.subblocks, [&](const IamfSubblock& s) { return s.end_sample <= first; });
            std::uint64_t ticks = 0;
            for (std::uint32_t i = 0; i < observed.subblock_count; ++i) {
                auto s = convert(observed.subblocks[i]);
                s.block_start_sample = block;
                s.begin_tick = ticks;
                s.duration_ticks = observed.subblocks[i].duration;
                s.begin_sample = i ? timeline.end_sample : block;
                ticks += s.duration_ticks;
                const auto whole = ticks / result.rate;
                const auto part = (ticks % result.rate) * sample_rate / result.rate;
                constexpr auto max_sample = std::numeric_limits<std::int64_t>::max();
                if (whole > (std::uint64_t(max_sample) - part) / sample_rate) {
                    observer_fail(IamfStage::element, IamfStatus::resource_limit, "parameter duration exceeds sample clock");
                    return result;
                }
                const auto offset = static_cast<std::int64_t>(whole * sample_rate + part);
                if (block > max_sample - offset) {
                    observer_fail(IamfStage::element, IamfStatus::resource_limit, "parameter end exceeds sample clock");
                    return result;
                }
                timeline.end_sample = s.end_sample = block + offset;
                place_controls(s);
                timeline.subblocks.push_back(s);
            }
        }
        // A subblock shorter than a sample applies to no sample.
        for (const auto& s : timeline.subblocks)
            if (s.begin_sample < s.end_sample && s.begin_sample < end && s.end_sample > first)
                result.subblocks.push_back(s);
        return result;
    }

    void on_element(const IAMF_ObservedElementFrame& f) {
        const auto* info = element(f.element->element_id);
        if (!info) return observer_fail(IamfStage::element, IamfStatus::invalid_data, "unknown element");
        if (f.skip > f.frames || f.padding > f.frames - f.skip)
            return observer_fail(IamfStage::element, IamfStatus::invalid_data, "codec trim exceeds frame", info->id);
        if (pending.elements.empty()) {
            pending.info.sample_rate = info->sample_rate;
            pending.info.sample_count = f.frames;
            if (f.skip || f.padding) {
                pending.info.codec_valid.begin = f.skip;
                pending.info.codec_valid.end = f.frames - f.padding;
            }
        } else if (f.frames != pending.info.sample_count || info->sample_rate != pending.info.sample_rate) {
            return observer_fail(IamfStage::element, IamfStatus::unsupported,
                                 "elements of one unit differ in frame length or rate", info->id);
        }
        if (pending.info.codec_valid.begin.value_or(0) != f.skip ||
            pending.info.codec_valid.end.value_or(f.frames) != f.frames - f.padding)
            return observer_fail(IamfStage::element, IamfStatus::invalid_data, "elements disagree on codec trim", info->id);
        if (f.channels != info->channels)
            return observer_fail(IamfStage::element, IamfStatus::invalid_data, "channel count changed", info->id);
        IamfElementFrame out;
        out.element_id = info->id;
        for (std::uint32_t c = 0; c < f.channels; ++c) {
            SignalPlane plane{iamf_signal_id(info->id, c), {}};
            const float* first = f.samples + std::size_t(c) * f.stride;
            plane.samples.assign(first, first + f.frames);
            out.planes.push_back(std::move(plane));
        }
        if (f.second_skip > f.frames || f.second_padding > f.frames - f.second_skip)
            return observer_fail(IamfStage::element, IamfStatus::invalid_data, "parameter window exceeds frame", info->id);
        if (next_sample > std::numeric_limits<std::int64_t>::max() - f.frames)
            return observer_fail(IamfStage::element, IamfStatus::resource_limit, "frame end exceeds sample clock", info->id);
        const auto start = next_sample + f.second_skip;
        const auto span = f.frames - f.second_skip - f.second_padding;
        out.mix_gain = parameter(f.mix_gain, start, span, info->sample_rate);
        if (info->position_parameter_id) out.position = parameter(f.position, start, span, info->sample_rate);
        pending.elements.push_back(std::move(out));
    }

    void on_presentation_frame(std::span<const IAMF_ObservedParameter> gains, std::uint32_t frames) {
        if (observer_failure) return;
        if (next_sample > std::numeric_limits<std::int64_t>::max() - frames)
            return observer_fail(IamfStage::element, IamfStatus::resource_limit, "unit end exceeds sample clock");
        IamfFrame frame = std::move(pending);
        pending = {};
        frame.info.epoch = config.epoch;
        frame.info.start_sample = next_sample;
        if (frame.elements.empty()) frame.info.sample_count = frames;
        for (const auto& g : gains)
            frame.output_mix_gains.push_back(parameter(g, next_sample, frames, frame.info.sample_rate));
        if (observer_failure) return;
        frame.unit = units++;
        frame.source_byte_offset = unit_offset;
        unit_delivered = true;
        std::ranges::sort(frame.elements, {}, &IamfElementFrame::element_id);
        bind(frame);
        next_sample += frame.info.sample_count;
        ready.push_back(std::move(frame));
    }

    // Binding to the scene model. Every element must be representable exactly,
    // or the frame carries the reason and no scene. Object positions become
    // IamfPositionRamps, one per subblock, and gains IamfGainTracks in dB:
    // the element mix gain, the element gain offset and the output mix gain
    // of the element's sub-mix (IAMF sections 3.7 and 7.4), each applied once.
    // A gain that is 0 dB throughout is left out.
    void bind(IamfFrame& frame) {
        auto refuse = [&](std::string message, std::optional<std::uint32_t> id = {}) {
            frame.binding_error = IamfDiagnostic{IamfStage::binding, IamfStatus::unsupported,
                                                 frame.source_byte_offset, id, 0, std::move(message)};
        };
        const auto first = frame.info.start_sample;
        const auto last = first + frame.info.sample_count;
        // A Bezier control point at relative time 0 is linear (section 3.9.1).
        auto curve = [](const IamfSubblock& s, const IamfAnimatedValue& v) {
            if (s.animation == IamfAnimation::step) return IamfCurve{IamfCurveShape::step, v.start, v.start, 0, 0};
            if (s.animation == IamfAnimation::bezier && v.control_relative_time != 0)
                return IamfCurve{IamfCurveShape::bezier, v.start, v.end, v.control, v.control_sample};
            return IamfCurve{IamfCurveShape::linear, v.start, v.end, 0, 0};
        };
        auto held = [](double value) { return IamfCurve{IamfCurveShape::step, value, value, 0, 0}; };
        // The subblocks covering the frame, in time order; outside a trimmed
        // frame's parameter window the nearest value holds.
        auto track = [&](const IamfParameter& p) -> std::optional<IamfGainTrack> {
            IamfGainTrack out;
            for (const auto& s : p.subblocks) {
                if (!out.empty() && s.begin_sample != out.back().end_sample) return std::nullopt;
                out.push_back({s.begin_sample, s.end_sample, curve(s, s.values[0][0])});
            }
            if (out.empty()) return std::nullopt;
            if (out.front().begin_sample > first)
                out.insert(out.begin(), {first, out.front().begin_sample, held(out.front().gain_db.start)});
            if (out.back().end_sample < last) {
                const auto& b = out.back();
                out.push_back({b.end_sample, last,
                               held(iamf_curve_value(b.gain_db, b.begin_sample, b.end_sample, b.end_sample))});
            }
            return out;
        };
        auto silent = [](const IamfGainTrack& t) {
            return std::ranges::all_of(t, [](const IamfGainSubblock& s) {
                return s.gain_db.shape == IamfCurveShape::step && s.gain_db.start == 0;
            });
        };
        SceneFrameData data;
        data.info = frame.info;
        for (const auto& e : frame.elements) {
            const auto& info = *element(e.element_id);
            std::vector<IamfGainTrack> gains;
            const IamfParameter* output = info.sub_mix < frame.output_mix_gains.size()
                                              ? &frame.output_mix_gains[info.sub_mix] : nullptr;
            for (const auto* p : {&e.mix_gain, output}) {
                if (!p) continue;
                auto t = track(*p);
                if (!t) return refuse("gain parameter does not cover the frame", info.id);
                if (!silent(*t)) gains.push_back(std::move(*t));
            }
            if (info.gain_offset_db && *info.gain_offset_db != 0)
                gains.push_back({{first, last, held(*info.gain_offset_db)}});
            for (const auto& plane : e.planes) data.planes.push_back(plane);
            if (info.type == IamfElementType::scene_based) {
                // Ambisonics in ACN order with SN3D normalisation (IAMF
                // section 3.6.3): plane k is ACN k after mono mapping or projection.
                HoaScene hoa;
                for (std::uint32_t k = 0; k < e.planes.size(); ++k)
                    hoa.components.push_back(hoa_acn_component(e.planes[k].id, k));
                hoa.iamf_gains = std::move(gains);
                data.elements.push_back({iamf_element_id(info.id, 0), std::move(hoa)});
                continue;
            }
            if (info.type == IamfElementType::channel_based) {
                const auto* layout = channel_layout(info.loudspeaker_layout, info.expanded_loudspeaker_layout);
                if (!layout) {
                    const auto code = info.loudspeaker_layout ? std::to_string(*info.loudspeaker_layout) : "unknown";
                    return refuse("channel layout " + code + " has no named loudspeakers in the scene model", info.id);
                }
                if (layout->speakers.size() != e.planes.size()) return refuse("channel count differs from the layout", info.id);
                DirectSpeakers bed;
                bed.layout.assign(layout->speakers.begin(), layout->speakers.end());
                for (const auto& plane : e.planes) bed.signals.push_back(plane.id);
                bed.iamf_gains = std::move(gains);
                data.elements.push_back({iamf_element_id(info.id, 0), std::move(bed)});
                continue;
            }
            if (!e.position) return refuse("object element without a position", info.id);
            const auto coordinates = e.position->type == IamfParameterType::polar ? IamfCoordinates::polar
                                                                                    : IamfCoordinates::cartesian;
            for (std::uint32_t k = 0; k < e.planes.size(); ++k) {
                MonoObject object{e.planes[k].id, {}, {}, gains};
                bool initial = false;
                for (const auto& s : e.position->subblocks) {
                    if (k >= s.count) return refuse("missing object position", info.id);
                    IamfPositionRamp ramp{s.begin_sample, s.end_sample, coordinates, {}};
                    for (int c = 0; c < 3; ++c) ramp.values[c] = curve(s, s.values[k][c]);
                    if (!initial && ramp.begin_sample > first) {
                        // Before a trimmed frame's parameter window the first position holds.
                        IamfPositionRamp hold{first, ramp.begin_sample, coordinates, {}};
                        for (int c = 0; c < 3; ++c) hold.values[c] = held(ramp.values[c].start);
                        object.initial = hold;
                        initial = true;
                    }
                    if (!initial) {
                        object.initial = ramp;
                        initial = true;
                    } else {
                        object.updates.push_back(ramp);
                    }
                }
                if (!initial) return refuse("object position does not cover the frame", info.id);
                data.elements.push_back({iamf_element_id(info.id, k), std::move(object)});
            }
        }
        auto scene = SceneFrame::create(data);
        if (!scene) return refuse("scene frame rejected the binding (error " + std::to_string(int(scene.error)) + ")");
        frame.scene = std::move(scene.frame);
    }

    // libiamf does not configure the selected presentation although the
    // descriptors carry it: it configures another one, fails, or never
    // completes. Its checks of the IA profile (IAMF section 6.2) or of the
    // descriptors dropped the presentation.
    IamfStatus dropped(int error) {
        return fail(IamfStage::obu, IamfStatus::unsupported, consumed,
                    "libiamf does not configure mix presentation " + std::to_string(selected_id) +
                        ": its checks of the IA profile or the descriptors drop it",
                    error);
    }

    // The presentation to decode (the configured ID, or the first in the
    // stream) and whether this library can (presentation_precheck()), so a
    // presentation is not refused for another one's codecs, rates or layers.
    // libiamf is given the ID either way: by itself it would prefer a stereo
    // presentation to the first one.
    IamfStatus select() {
        if (!descriptor_context.header_seen) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "no IA sequence header");
        if (descriptors.presentations.empty())
            return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "no mix presentation");
        const auto id = config.mix_presentation_id.value_or(descriptors.presentations.front().id);
        selected_id = id;
        if (const auto refusal = presentation_precheck(descriptors, id))
            return fail(refusal->stage, refusal->status, consumed, refusal->message, 0, refusal->element_id);
        IAMF_decoder_set_mix_presentation_id(decoder, id);
        // The elements' rate (one per presentation under the profile rules,
        // and one per unit for the reader): libiamf's own output, which the
        // reader discards, then needs no resampling.
        const auto& p = *std::ranges::find(descriptors.presentations, id, &IamfPresentationDescriptor::id);
        const auto& m = p.sub_mixes.front().elements.front();
        const auto& e = *std::ranges::find(descriptors.elements, m.element_id, &IamfElementDescriptor::id);
        rate = *std::ranges::find(descriptors.codecs, e.codec_config_id, &IamfCodecDescriptor::id)->sample_rate;
        if (IAMF_decoder_set_sampling_rate(decoder, rate) != IAMF_OK)
            return fail(IamfStage::codec, IamfStatus::unsupported, consumed,
                        "libiamf does not output " + std::to_string(rate) + " Hz", 0, e.id);
        if (const auto status = select_layers(p); status != IamfStatus::ok) return status;
        for (const auto& e : descriptors.elements) {
            substreams[e.id] = std::vector<std::uint64_t>(e.substreams.begin(), e.substreams.end());
            stream_count += e.substreams.size();
        }
        return IamfStatus::ok;
    }

    IamfStatus select_layers(const IamfPresentationDescriptor& p) {
        // IAMF §§3.7.1, 7.2. A single playback layout suffices unless two
        // scalable elements need different headphone policies. In that case
        // libiamf's headphone layout selects the layers independently.
        const auto descriptor = [&](const IamfMixElement& mix) -> const IamfElementDescriptor& {
            return *std::ranges::find(descriptors.elements, mix.element_id, &IamfElementDescriptor::id);
        };
        bool stereo = false, spatial = false;
        for (const auto& sub : p.sub_mixes) {
            for (const auto& mix : sub.elements) {
                if (descriptor(mix).layers <= 1) continue;
                if (mix.headphones_rendering_mode == 0) stereo = true;
                else spatial = true;
            }
        }
        if (playback == IamfPlayback::headphones && stereo && spatial) {
            // libiamf uses one selected element's codec to initialise OBR.
            for (const auto& sub : p.sub_mixes) {
                for (const auto& mix : sub.elements) {
                    const auto& d = descriptor(mix);
                    const auto c = std::ranges::find(descriptors.codecs, d.codec_config_id, &IamfCodecDescriptor::id);
                    if (auto error = binaural_limits(*c->sample_rate, c->samples_per_frame))
                        return fail(IamfStage::element, IamfStatus::unsupported, consumed, error->message, 0, d.id);
                }
            }
            quiet_backend_logs();
            if (IAMF_decoder_output_layout_set_binaural(decoder) != IAMF_OK)
                return fail(IamfStage::element, IamfStatus::unsupported, consumed, "libiamf cannot select headphone layers");
        } else if (stereo || spatial) {
            // 9.1.6 exceeds every scalable layout, selecting the highest layer.
            const auto system = playback == IamfPlayback::headphones
                                    ? (stereo ? SOUND_SYSTEM_A : SOUND_SYSTEM_EXT_916)
                                    : config.playback_sound_system.value_or(SOUND_SYSTEM_EXT_916);
            if (system >= SOUND_SYSTEM_END)
                return fail(IamfStage::obu, IamfStatus::unsupported, consumed,
                            "playback sound_system " + std::to_string(system) + " is not an IAMF sound system");
            const auto ss = static_cast<IAMF_SoundSystem>(system);
            if (IAMF_decoder_output_layout_set_sound_system(decoder, ss) != IAMF_OK)
                return fail(IamfStage::obu, IamfStatus::unsupported, consumed,
                            "libiamf does not output sound_system " + std::to_string(system));
            output_channels = static_cast<std::uint32_t>(std::max(IAMF_layout_sound_system_channels_count(ss), 2));
        }
        return IamfStatus::ok;
    }

    IamfStatus read_header(std::span<const std::uint8_t> bytes, std::uint64_t offset, Obu& obu) {
        switch (frame_obu(bytes, obu)) {
        case Framing::need_more:
            return IamfStatus::need_input;
        case Framing::invalid_size:
            return fail(IamfStage::obu, IamfStatus::invalid_data, offset, "obu_size longer than 8 bytes");
        case Framing::invalid_header:
            return fail(IamfStage::obu, IamfStatus::invalid_data, offset,
                        "OBU trimming or extension fields run past obu_size");
        case Framing::too_large:
            return fail(IamfStage::obu, IamfStatus::resource_limit, offset, "OBU larger than 2 MB");
        case Framing::complete:
            return IamfStatus::ok;
        }
        return IamfStatus::invalid_data;
    }

    // Keep the complete descriptors until the same boundary as describe_iamf().
    IamfStatus configuration_prefix() {
        auto& length = descriptors.descriptor_bytes;
        while (length < buffer.size()) {
            Obu obu;
            const auto span = std::span(buffer).subspan(length);
            const auto framing = read_header(span, length, obu);
            if (framing == IamfStatus::need_input) break;
            if (framing != IamfStatus::ok) return framing;
            const auto step = record_descriptor(descriptors, descriptor_context, obu,
                                                span.subspan(obu.body, obu.size() - obu.body));
            if (step.error)
                return fail(obu.type == obu_codec_config ? IamfStage::codec : IamfStage::obu, IamfStatus::invalid_data,
                            length, *step.error, 0, step.element);
            if (step.ends) {
                descriptors_done = true;
                descriptor_context.parameters.clear();
                break;
            }
            length += obu.size();
        }
        return IamfStatus::ok;
    }

    const IamfElementInfo* selected_element(std::uint64_t substream) const {
        for (const auto& e : elements) {
            const auto& ids = substreams.at(e.id);
            if (std::ranges::find(ids, substream) != ids.end()) return &e;
        }
        return nullptr;
    }

    // libiamf took every substream of the selected elements in the open unit.
    bool unit_complete() {
        return std::ranges::all_of(elements, [&](const IamfElementInfo& e) {
            return std::ranges::all_of(substreams[e.id], [&](std::uint64_t s) { return unit_substreams.contains(s); });
        });
    }

    // A physical unit includes unselected substreams. Only selected ones
    // contribute to the single codec-valid interval delivered with the PCM.
    IamfStatus check_data_obu(const Obu& obu, std::span<const std::uint8_t> bytes) {
        // Reserved OBUs can trail the preceding TU. Only a delimiter or
        // recognized IA data establishes the beginning of the next one.
        const bool delimiter = obu.type == obu_temporal_delimiter;
        const bool audio = audio_frame(obu.type);
        const bool metadata = obu.type == obu_metadata && descriptors.additional_profile >= profile_base_advanced;
        if (!delimiter && !audio && (obu.flags & 4 || (obu.type != obu_parameter_block && !metadata)))
            return IamfStatus::ok;
        std::uint64_t id{};
        if (obu.type == obu_audio_frame) {
            auto at = obu.body;
            const auto explicit_id = read_leb128(bytes, at);
            if (!explicit_id || *explicit_id > UINT32_MAX)
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "invalid audio substream ID");
            id = *explicit_id;
        } else if (audio) {
            id = obu.type - obu_audio_frame_id0;
        }
        // IAMF §§4, 5.1.2. Metadata and parameters precede the audio,
        // and each substream contributes one frame per temporal unit.
        // Check the marker at each boundary, including when an unselected
        // substream was omitted from the preceding unit.
        const bool next = !unit_substreams.empty() && (!audio || unit_substreams.contains(id) ||
                                                       unit_substreams.size() == stream_count);
        if (!delimited || delimiter || next) {
            if (delimited && !unit_complete()) return missing_substreams(false);
            if (delimited && *delimited != delimiter)
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed,
                            delimiter ? "unexpected temporal delimiter" : "missing temporal delimiter");
            delimited = delimiter;
            unit_offset = consumed;
            unit_substreams.clear();
        }
        if (!audio) return IamfStatus::ok;
        unit_substreams.insert(id);
        const auto* e = selected_element(id);
        if (!e) return IamfStatus::ok;

        // libiamf narrows the counts and reports only the first substream's
        // trim. Check the original two LEB128 values (at most 56 bits each).
        if (obu.trim.start + obu.trim.end > e->samples_per_frame)
            return fail(IamfStage::obu, IamfStatus::invalid_data, consumed,
                        "codec trim exceeds frame for substream " + std::to_string(id), 0, e->id);
        if (unit_trim && *unit_trim != obu.trim)
            return fail(IamfStage::obu, IamfStatus::invalid_data, consumed,
                        "inconsistent codec trim for substream " + std::to_string(id), 0, e->id);
        if (!unit_trim) {
            // IAMF §3.2. The selected substreams share one trim window.
            // Only whole leading skips may precede another start trim.
            if (trim_phase == TrimPhase::ended)
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed,
                            "audio follows end trim for substream " + std::to_string(id), 0, e->id);
            if (trim_phase == TrimPhase::audio && obu.trim.start)
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed,
                            "start trim follows audio for substream " + std::to_string(id), 0, e->id);
            if (obu.trim.end) trim_phase = TrimPhase::ended;
            else if (obu.trim.start < e->samples_per_frame) trim_phase = TrimPhase::audio;
            unit_trim = obu.trim;
        }
        return IamfStatus::ok;
    }

    IamfStatus missing_substreams(bool at_end) {
        std::string missing;
        for (const auto& e : elements)
            for (auto s : substreams[e.id])
                if (!unit_substreams.contains(s)) missing += (missing.empty() ? "" : ", ") + std::to_string(s);
        return fail(IamfStage::obu, IamfStatus::invalid_data, unit_offset,
                    std::string(at_end ? "stream ends inside temporal unit " : "incomplete temporal unit ") +
                        std::to_string(units) + "; missing substreams " + missing);
    }

    IamfStatus after_call(int result, std::uint64_t offset) {
        if (observer_failure) {
            auto& d = *observer_failure;
            return fail(d.stage, d.status, unit_offset, std::move(d.message), 0, d.element_id);
        }
        if (result < 0 && result != IAMF_ERR_BUFFER_TOO_SMALL)
            return fail(configured ? IamfStage::element : IamfStage::obu, IamfStatus::invalid_data, offset,
                        "libiamf rejected the stream", result);
        return IamfStatus::ok;
    }

    IamfStatus run(bool at_end, bool stop_at_frame = false) {
        if (!configured) {
            if (const auto status = configuration_prefix(); status != IamfStatus::ok) return status;
        }
        std::size_t used = 0;
        if (!configured && (descriptors_done || at_end)) {
            if (const auto status = select(); status != IamfStatus::ok) return status;
            const auto length = descriptors.descriptor_bytes;
            if (!descriptors_done) return fail(IamfStage::obu, IamfStatus::invalid_data, length, "descriptors incomplete");
            if (length > UINT32_MAX)
                return fail(IamfStage::obu, IamfStatus::resource_limit, length, "descriptor set exceeds libiamf's byte limit");
            // Null rsize tells libiamf this is the complete descriptor set.
            // Its streaming mode also consumes metadata from the first unit.
            const int result = IAMF_decoder_configure(decoder, buffer.data(), static_cast<std::uint32_t>(length), nullptr);
            if (result != IAMF_OK && !observer_failure) return dropped(result);
            if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
            used = static_cast<std::size_t>(length);
            consumed = length;
            if (!presentation) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "no mix presentation");
            // libiamf can configure another presentation when its profile checks drop the selection.
            if (*presentation != selected_id) return dropped(0);
            configured = true;
            unit_offset = consumed;
            IAMF_StreamInfo* stream = IAMF_decoder_get_stream_info(decoder);
            const std::size_t samples = stream ? std::max<std::uint32_t>(stream->max_frame_size, 1) : 48000;
            if (stream) IAMF_decoder_free_stream_info(stream);
            scratch.assign(samples * output_channels * 2, 0.0f);
        }
        while (configured && used < buffer.size()) {
            // Give the backend exactly one validated OBU. This also prevents
            // it from skipping a failed unit and delivering a later one in
            // the same call. Earlier units remain available on failure.
            Obu obu;
            const auto span = std::span(buffer).subspan(used);
            const auto framing = read_header(span, consumed, obu);
            if (framing == IamfStatus::need_input) break;
            if (framing != IamfStatus::ok) return framing;
            if (const auto status = check_data_obu(obu, span.first(obu.size())); status != IamfStatus::ok)
                return status;
            std::uint32_t taken = 0;
            const int result = IAMF_decoder_decode(decoder, span.data(), static_cast<std::int32_t>(obu.size()),
                                                   &taken, scratch.data());
            if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
            if (taken != obu.size())
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "libiamf did not consume a complete OBU");
            used += taken;
            consumed += taken;
            // A unit is complete when libiamf delivers it, also one trimmed whole that yields no samples.
            if (result > 0 || unit_delivered) {
                unit_delivered = false;
                unit_trim.reset();
                if (stop_at_frame) break;
            } else if (unit_trim && unit_complete()) {
                return fail(IamfStage::element, IamfStatus::invalid_data, unit_offset,
                            "libiamf decoded no frame from temporal unit " + std::to_string(units));
            }
        }
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(used));
        if ((!stop_at_frame || !used) && buffer.size() > config.max_buffered_bytes)
            return fail(IamfStage::obu, IamfStatus::resource_limit, consumed, "incomplete OBU beyond the buffer limit");
        if (at_end) {
            if (!buffer.empty())
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "truncated OBU at end of stream");
            for (;;) {
                std::uint32_t taken = 0;
                const int result = IAMF_decoder_decode(decoder, nullptr, 0, &taken, scratch.data());
                if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
                if (result <= 0) break;
                unit_trim.reset();
            }
            // Configuration-only probes end at their first delimiter.
            // After playback begins, even a last unit containing only
            // metadata or unselected frames needs its selected audio.
            if ((units || !unit_substreams.empty()) && !unit_complete()) return missing_substreams(true);
            finished = true;
        }
        return IamfStatus::ok;
    }
};

IamfReader::IamfReader(IamfReaderConfig config) : IamfReader(config, IamfPlayback::speakers) {}
IamfReader::IamfReader(IamfReaderConfig config, IamfPlayback playback) : state_(std::make_unique<State>(config, playback)) {}
IamfReader::~IamfReader() = default;

IamfStatus IamfReader::push(std::span<const std::uint8_t> bytes) {
    auto& s = *state_;
    if (!s.decoder) return s.fail(IamfStage::obu, IamfStatus::resource_limit, s.consumed, "libiamf decoder unavailable");
    if (s.failed || s.finished) return IamfStatus::invalid_state;
    s.buffer.insert(s.buffer.end(), bytes.begin(), bytes.end());
    const auto status = s.run(false);
    if (status != IamfStatus::ok) return status;
    return s.ready.empty() ? IamfStatus::need_input : IamfStatus::ok;
}

IamfStatus IamfReader::push_until_frame(std::span<const std::uint8_t> bytes, std::size_t& accepted) {
    auto& s = *state_;
    accepted = 0;
    if (!s.decoder) return s.fail(IamfStage::obu, IamfStatus::resource_limit, s.consumed, "libiamf decoder unavailable");
    if (s.failed || s.finished) return IamfStatus::invalid_state;
    if (!s.ready.empty()) return IamfStatus::ok;
    while (!bytes.empty()) {
        // Stage a short contiguous read for libiamf. Only bytes through the
        // first delivered unit become accepted; the caller owns the suffix.
        const auto piece = bytes.first(std::min<std::size_t>(bytes.size(), 64u << 10));
        s.buffer.insert(s.buffer.end(), piece.begin(), piece.end());
        accepted += piece.size();
        for (;;) {
            const auto previous = s.consumed;
            const auto result = s.run(false, true);
            if (result != IamfStatus::ok) return result;
            if (!s.ready.empty()) {
                const auto suffix = std::min(piece.size(), s.buffer.size());
                s.buffer.resize(s.buffer.size() - suffix);
                accepted -= suffix;
                return IamfStatus::ok;
            }
            if (s.buffer.empty() || s.consumed == previous) break;
        }
        bytes = bytes.subspan(piece.size());
    }
    return IamfStatus::need_input;
}

IamfStatus IamfReader::finish() {
    auto& s = *state_;
    if (s.failed || s.finished) return IamfStatus::invalid_state;
    const auto status = s.run(true);
    if (status != IamfStatus::ok) return status;
    return s.ready.empty() ? IamfStatus::end_of_stream : IamfStatus::ok;
}

std::optional<IamfFrame> IamfReader::pop() {
    auto& ready = state_->ready;
    if (ready.empty()) return std::nullopt;
    auto frame = std::move(ready.front());
    ready.pop_front();
    return frame;
}

void IamfReader::reset() {
    state_ = std::make_unique<State>(state_->config, state_->playback);
}

std::optional<IamfDiagnostic> iamf_presentation_support(std::span<const std::uint8_t> bytes, const IamfReaderConfig& config) {
    return iamf_presentation_support(bytes, config, IamfPlayback::speakers);
}

std::optional<IamfDiagnostic> iamf_presentation_support(std::span<const std::uint8_t> bytes, const IamfReaderConfig& config,
                                                        IamfPlayback playback) {
    IamfReader reader(config, playback);
    const auto going = [](IamfStatus s) { return s == IamfStatus::ok || s == IamfStatus::need_input; };
    // In pieces, so that the reader refuses a malformed stream before buffering the rest.
    const auto feed = [&](std::span<const std::uint8_t> part) {
        constexpr std::size_t piece = 64u << 10;
        auto status = IamfStatus::need_input;
        for (std::size_t at = 0; at < part.size() && going(status); at += piece)
            status = reader.push(part.subspan(at, std::min(piece, part.size() - at)));
        return status;
    };
    IamfDescriptors descriptors;
    IamfDiagnostic described;
    auto status = IamfStatus::need_input;
    if (describe_iamf(bytes, true, descriptors, described) == IamfStatus::ok) {
        // Configure with the complete descriptor set and its boundary in one
        // push, as a full read does. Splitting them leaves complete descriptors
        // waiting in the reader's incomplete-input buffer. Copy only this prefix.
        const auto prefix = bytes.first(static_cast<std::size_t>(descriptors.descriptor_bytes));
        std::vector<std::uint8_t> head(prefix.begin(), prefix.end());
        head.push_back(std::uint8_t(obu_temporal_delimiter << 3));
        head.push_back(0);
        status = reader.push(head);
    } else {
        status = feed(bytes); // The reader reports the malformed descriptors itself.
    }
    if (going(status)) status = reader.finish();
    if (status == IamfStatus::ok || status == IamfStatus::end_of_stream) return std::nullopt;
    return reader.diagnostic();
}

const std::vector<IamfElementInfo>& IamfReader::elements() const noexcept { return state_->elements; }
std::optional<std::uint32_t> IamfReader::mix_presentation_id() const noexcept { return state_->presentation; }
const IamfDiagnostic& IamfReader::diagnostic() const noexcept { return state_->diagnostic; }

} // namespace ooa
