// SPDX-License-Identifier: Apache-2.0
#include "ooa/iamf_reader.hpp"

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

// The loudspeakers of IAMF loudspeaker_layout codes 0 to 8 (IAMF section
// 3.6.1) in the order libiamf delivers them, which is liboar's input channel
// order (L, R, C, LFE, surrounds, then the top layer). 5.1's Ls/Rs are the
// surround pair of BS.2051 system B; 7.1's Lss/Rss and Lrs/Rrs the side and
// rear pairs of system I; Ltr/Rtr (5.1.4) and Ltb/Rtb (7.1.4) the top rear
// pairs of systems D and J. Binaural (9) and the expanded layouts (15) are
// not named beds here.
std::optional<std::vector<SpeakerRole>> bed_roles(std::uint32_t code) {
    using enum SpeakerRole;
    const std::vector<SpeakerRole> five{front_left, front_right, centre, lfe, surround_left, surround_right};
    const std::vector<SpeakerRole> seven{front_left, front_right, centre, lfe, side_left, side_right, rear_left, rear_right};
    const auto with = [](std::vector<SpeakerRole> base, std::initializer_list<SpeakerRole> more) {
        base.insert(base.end(), more);
        return base;
    };
    switch (code) {
    case 0: return std::vector{centre};
    case 1: return std::vector{front_left, front_right};
    case 2: return five;
    case 3: return with(five, {top_front_left, top_front_right});
    case 4: return with(five, {top_front_left, top_front_right, top_rear_left, top_rear_right});
    case 5: return seven;
    case 6: return with(seven, {top_front_left, top_front_right});
    case 7: return with(seven, {top_front_left, top_front_right, top_rear_left, top_rear_right});
    case 8: return std::vector{front_left, front_right, centre, lfe, top_front_left, top_front_right};
    default: return std::nullopt;
    }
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
    IAMF_DecoderHandle decoder{};
    bool configured{}, finished{}, failed{};
    std::vector<std::uint8_t> buffer;
    std::uint64_t consumed{};        // Stream bytes handed to libiamf.
    std::size_t stream_count{}, remaining_streams{}; // Physical TU includes unselected audio substreams.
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
        std::int64_t end_sample{std::numeric_limits<std::int64_t>::min()};
        std::vector<IamfSubblock> subblocks;
    };
    std::map<std::uint32_t, Timeline> timelines;
    std::vector<float> scratch;
    IamfDescriptors descriptors; // Recorded before libiamf sees them.
    bool header_seen{}, descriptors_done{}, selected{};
    std::uint32_t selected_id{}, rate{}; // The selected presentation and its sample rate.
    std::uint32_t output_channels{2};    // Of libiamf's own output, which the reader discards.
    std::uint64_t recorded_until{}; // Stream offset after the last recorded OBU.
    std::map<std::uint64_t, std::vector<std::uint64_t>> substreams; // Audio element -> substream IDs.
    // Data OBUs libiamf took since it last completed a temporal unit.
    std::set<std::uint64_t> unit_substreams;
    bool unit_open{};
    std::optional<std::uint64_t> undecoded; // Start of a complete unit libiamf gave no frame for.
    std::uint64_t call_units{};             // Units delivered before the current decode call.

    explicit State(IamfReaderConfig c) : config(c), next_sample(c.start_sample) { open(); }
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
            if (e.loudspeaker_layout >= 0) info.loudspeaker_layout = static_cast<std::uint32_t>(e.loudspeaker_layout);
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
            // The layer a scalable element gives (select()): its highest without a playback layout.
            const auto d = std::ranges::find(descriptors.elements, e.id, &IamfElementDescriptor::id);
            if (d != descriptors.elements.end() && d->layers > 1 && e.loudspeaker_layout) {
                const auto& layouts = d->layer_layouts;
                if (!config.playback_sound_system && *e.loudspeaker_layout != layouts.back())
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
        if (observed.subblock_count) {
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
        if (pending.elements.empty()) {
            pending.info.sample_rate = info->sample_rate;
            pending.info.sample_count = f.frames;
            if (f.skip || f.padding) {
                pending.info.codec_valid.begin = f.skip;
                pending.info.codec_valid.end = f.frames - std::min(f.padding, f.frames);
            }
        } else if (f.frames != pending.info.sample_count || info->sample_rate != pending.info.sample_rate) {
            return observer_fail(IamfStage::element, IamfStatus::unsupported,
                                 "elements of one unit differ in frame length or rate", info->id);
        }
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
                // section 3.6.3): plane k is ACN k, full order up to 14.
                HoaScene hoa;
                for (std::uint32_t k = 0; k < e.planes.size(); ++k)
                    hoa.components.push_back(hoa_acn_component(e.planes[k].id, k));
                hoa.iamf_gains = std::move(gains);
                data.elements.push_back({iamf_element_id(info.id, 0), std::move(hoa)});
                continue;
            }
            if (info.type == IamfElementType::channel_based) {
                const auto roles = info.loudspeaker_layout ? bed_roles(*info.loudspeaker_layout) : std::nullopt;
                if (!roles)
                    return refuse("channel layout " +
                                      (info.loudspeaker_layout ? std::to_string(*info.loudspeaker_layout) : "unknown") +
                                      " has no named loudspeakers in the scene model",
                                  info.id);
                if (roles->size() != e.planes.size()) return refuse("channel count differs from the layout", info.id);
                DirectSpeakers bed;
                for (const auto role : *roles) bed.layout.push_back(Speaker{role});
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

    // Records the descriptor OBUs before libiamf sees them, as describe_iamf()
    // reads them. What this library decodes is decided once they are complete,
    // for the selected presentation only (select()).
    IamfStatus check_descriptor(const Obu& obu, std::span<const std::uint8_t> payload, std::uint64_t offset) {
        if (descriptors_done) return IamfStatus::ok;
        const auto step = record_descriptor(descriptors, header_seen, obu, payload);
        if (step.error)
            return fail(obu.type == obu_codec_config ? IamfStage::codec : IamfStage::obu, IamfStatus::invalid_data, offset,
                        *step.error, 0, step.element);
        descriptors_done = step.ends;
        return IamfStatus::ok;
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
        if (!header_seen) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "no IA sequence header");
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
        // libiamf chooses the scalable layer against the playback layout.
        // The default 9.1.6 exceeds the channel coverage of every scalable
        // layer, so selection falls back to the highest layer.
        const bool scalable = std::ranges::any_of(p.sub_mixes, [&](const IamfSubMixDescriptor& sub) {
            return std::ranges::any_of(sub.elements, [&](const IamfMixElement& m) {
                const auto d = std::ranges::find(descriptors.elements, m.element_id, &IamfElementDescriptor::id);
                return d->layers > 1;
            });
        });
        if (scalable) {
            const auto system = config.playback_sound_system.value_or(SOUND_SYSTEM_EXT_916);
            if (system >= SOUND_SYSTEM_END)
                return fail(IamfStage::obu, IamfStatus::unsupported, consumed,
                            "playback sound_system " + std::to_string(system) + " is not an IAMF sound system");
            const auto ss = static_cast<IAMF_SoundSystem>(system);
            if (IAMF_decoder_output_layout_set_sound_system(decoder, ss) != IAMF_OK)
                return fail(IamfStage::obu, IamfStatus::unsupported, consumed,
                            "libiamf does not output sound_system " + std::to_string(system));
            output_channels = static_cast<std::uint32_t>(std::max(IAMF_layout_sound_system_channels_count(ss), 2));
        }
        for (const auto& e : descriptors.elements) {
            substreams[e.id] = std::vector<std::uint64_t>(e.substreams.begin(), e.substreams.end());
            stream_count += e.substreams.size();
        }
        return IamfStatus::ok;
    }

    // Length of the leading complete OBUs, after checking their framing.
    IamfStatus complete_prefix(std::size_t& length, bool one_audio) {
        length = 0;
        while (length < buffer.size()) {
            Obu obu;
            const auto span = std::span(buffer).subspan(length);
            switch (frame_obu(span, obu)) {
            case Framing::need_more:
                return IamfStatus::ok;
            case Framing::invalid_size:
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed + length, "obu_size longer than 8 bytes");
            case Framing::invalid_header:
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed + length,
                            "OBU trimming or extension fields run past obu_size");
            case Framing::too_large:
                return fail(IamfStage::obu, IamfStatus::resource_limit, consumed + length, "OBU larger than 2 MB");
            case Framing::complete:
                break;
            }
            // Each OBU is recorded once, also when it waits in the buffer for the next call.
            if (!configured && consumed + length >= recorded_until) {
                const auto status =
                    check_descriptor(obu, span.subspan(obu.body, obu.size() - obu.body), consumed + length);
                if (status != IamfStatus::ok) return status;
                recorded_until = consumed + length + obu.size();
            }
            length += obu.size();
            if (one_audio && audio_frame(obu.type)) break;
        }
        return IamfStatus::ok;
    }

    bool required(std::uint64_t substream) {
        return std::ranges::any_of(elements, [&](const IamfElementInfo& e) {
            return std::ranges::find(substreams[e.id], substream) != substreams[e.id].end();
        });
    }

    // libiamf took every substream of the selected elements in the open unit.
    bool unit_complete() {
        return std::ranges::all_of(elements, [&](const IamfElementInfo& e) {
            return std::ranges::all_of(substreams[e.id], [&](std::uint64_t s) { return unit_substreams.contains(s); });
        });
    }

    // libiamf decodes a unit as soon as its last required substream arrives;
    // when decoding fails it drops the unit with a log line alone and parses
    // on, which would shift every later unit. A complete unit without a frame
    // is that failure, reported at the unit's start.
    IamfStatus undecoded_unit() {
        return fail(IamfStage::element, IamfStatus::invalid_data, undecoded.value_or(unit_offset),
                    "libiamf decoded no frame from temporal unit " + std::to_string(undecoded ? call_units : units));
    }

    // Records the audio frames libiamf took in [begin, end) of the buffer that
    // belong to the selected presentation: a temporal unit not yet completed.
    void note_taken(std::size_t begin, std::size_t end) {
        const auto first = begin;
        while (begin < end) {
            Obu obu;
            const auto span = std::span(buffer).subspan(begin, end - begin);
            if (frame_obu(span, obu) != Framing::complete) return;
            // Under IAMF profile rules (section 4), all substreams share a
            // clock and frame count. A physical TU ends after its last audio
            // frame, including audio for presentations the decoder skipped.
            // Redundant descriptors can appear between units (section 5.1).
            // libiamf returns as soon as it delivers a unit, so a complete
            // unit followed by another within one call's bytes was dropped,
            // also when libiamf went on to deliver the next one in that call.
            if (obu.type == obu_temporal_delimiter || (!remaining_streams && !(obu.flags & 4) && !descriptor(obu.type))) {
                if (unit_open && unit_complete()) {
                    undecoded = unit_offset;
                    return;
                }
                unit_offset = consumed + (begin - first);
                remaining_streams = stream_count;
            }
            if (audio_frame(obu.type)) {
                if (remaining_streams && !(obu.flags & 4)) --remaining_streams;
                std::optional<std::uint64_t> id;
                if (obu.type == obu_audio_frame) {
                    std::size_t i = obu.body;
                    id = read_leb128(span.first(obu.size()), i);
                } else {
                    id = obu.type - obu_audio_frame_id0;
                }
                if (id && required(*id)) {
                    unit_open = true;
                    unit_substreams.insert(*id);
                }
            }
            begin += obu.size();
        }
    }

    // At the end of the stream, a temporal unit whose audio frames libiamf
    // started to receive but never completed is truncation; libiamf itself
    // drops it without an error.
    IamfStatus check_last_unit() {
        if (!unit_open) return IamfStatus::ok;
        if (unit_complete()) return undecoded_unit();
        std::string missing;
        for (const auto& e : elements)
            for (auto s : substreams[e.id])
                if (!unit_substreams.contains(s)) missing += (missing.empty() ? "" : ", ") + std::to_string(s);
        return fail(IamfStage::obu, IamfStatus::invalid_data, unit_offset,
                    "stream ends inside temporal unit " + std::to_string(units) + "; missing substreams " + missing);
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

    IamfStatus run(bool at_end, bool one_audio = false) {
        std::size_t length = 0;
        if (const auto status = complete_prefix(length, one_audio); status != IamfStatus::ok) return status;
        std::size_t used = 0;
        // libiamf configures once every descriptor is known and the selected presentation is decodable.
        if (!selected && (descriptors_done || at_end)) {
            if (const auto status = select(); status != IamfStatus::ok) return status;
            selected = true;
        }
        if (selected && !configured && length) {
            std::uint32_t taken = 0;
            const int result = IAMF_decoder_configure(decoder, buffer.data(), static_cast<std::uint32_t>(length), &taken);
            // The descriptors carry the selected presentation (select()): libiamf refusing to configure drops it.
            if (result < 0 && result != IAMF_ERR_BUFFER_TOO_SMALL && !observer_failure) return dropped(result);
            if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
            // libiamf keeps the descriptors it consumed, also when it needs more input.
            used = taken;
            consumed += taken;
            if (result == IAMF_OK) {
                if (!presentation) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "no mix presentation");
                // The stream carries the selected presentation (select()); libiamf
                // configures another one when its IA profile checks drop it.
                if (*presentation != selected_id) return dropped(0);
                configured = true;
                unit_offset = consumed;
                IAMF_StreamInfo* stream = IAMF_decoder_get_stream_info(decoder);
                const std::size_t samples = stream ? std::max<std::uint32_t>(stream->max_frame_size, 1) : 48000;
                if (stream) IAMF_decoder_free_stream_info(stream);
                scratch.assign(samples * output_channels * 2, 0.0f);
            }
        }
        while (configured && used < length) {
            std::uint32_t taken = 0;
            call_units = units;
            const int result = IAMF_decoder_decode(decoder, buffer.data() + used,
                                                   static_cast<std::uint32_t>(length - used), &taken, scratch.data());
            // The synchronous observers run before decode returns the byte range
            // ending at their unit's audio OBU. Resolve its start for errors and frames alike.
            note_taken(used, used + taken);
            if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
            if (undecoded) {
                // The frame libiamf delivered in this call is of a later unit.
                if (unit_delivered) ready.pop_back();
                return undecoded_unit();
            }
            if (!taken) break;
            if (unit_delivered) {
                auto& frame = ready.back();
                frame.source_byte_offset = unit_offset;
                if (frame.binding_error) frame.binding_error->byte_offset = unit_offset;
            }
            used += taken;
            consumed += taken;
            // A unit is complete when libiamf delivers it, also one trimmed whole that yields no samples.
            if (result > 0 || unit_delivered) {
                unit_delivered = false;
                unit_open = false;
                unit_substreams.clear();
            } else if (unit_open && unit_complete()) {
                return undecoded_unit();
            }
        }
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(used));
        if ((!one_audio || !used) && buffer.size() > config.max_buffered_bytes)
            return fail(IamfStage::obu, IamfStatus::resource_limit, consumed, "incomplete OBU beyond the buffer limit");
        if (at_end) {
            // Complete descriptors that libiamf still does not configure: its IA
            // profile checks dropped the selected presentation.
            if (!configured && selected && descriptors_done) return dropped(0);
            if (!configured) return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "descriptors incomplete");
            if (!buffer.empty())
                return fail(IamfStage::obu, IamfStatus::invalid_data, consumed, "truncated OBU at end of stream");
            for (;;) {
                std::uint32_t taken = 0;
                const int result = IAMF_decoder_decode(decoder, nullptr, 0, &taken, scratch.data());
                if (const auto status = after_call(result, consumed); status != IamfStatus::ok) return status;
                if (result <= 0) break;
                unit_open = false;
                unit_substreams.clear();
            }
            if (const auto status = check_last_unit(); status != IamfStatus::ok) return status;
            finished = true;
        }
        return IamfStatus::ok;
    }
};

IamfReader::IamfReader(IamfReaderConfig config) : state_(std::make_unique<State>(config)) {}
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
    auto config = state_->config;
    state_.reset();
    state_ = std::make_unique<State>(config);
}

std::optional<IamfDiagnostic> iamf_presentation_support(std::span<const std::uint8_t> bytes, const IamfReaderConfig& config) {
    IamfReader reader(config);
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
