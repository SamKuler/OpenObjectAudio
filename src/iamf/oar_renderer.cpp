// SPDX-License-Identifier: Apache-2.0
#include "ooa/oar_renderer.hpp"

#include "binaural_mix.hpp"
#include "channel_layout.hpp"
#include "oar_backend.hpp"
#include "obu.hpp"
#include "../iamf_curve.hpp"
#include "../renderers/external_hrtf.hpp"
#include "../renderers/head_trajectory.hpp"

#include <internal/obr/common/constants.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <string>

namespace ooa {
namespace {

struct Layout {
    oar_layout_t oar;
    std::vector<OarChannel> channels;
};

OarChannel speaker(const char* name, SpeakerRole role, double azimuth, double elevation = 0) {
    return {name, Speaker{role, PolarPosition{azimuth, elevation, 1.0}, 0}};
}
// The OAR output order differs from WAVE and, for system F, starts with C.
// Keep the labels and nominal angles from the pinned renderer layout.c.
Layout layout(OarTarget target) {
    using R = SpeakerRole;
    const auto l = speaker("M+030", R::front_left, 30), r = speaker("M-030", R::front_right, -30);
    const auto c = speaker("M+000", R::centre, 0);
    const OarChannel sub{"LFE1", Speaker{R::lfe, std::nullopt, 0}}, sub2{"LFE2", Speaker{R::lfe2, std::nullopt, 0}};
    const auto ls = speaker("M+110", R::surround_left, 110), rs = speaker("M-110", R::surround_right, -110);
    const auto sl = speaker("M+090", R::side_left, 90), sr = speaker("M-090", R::side_right, -90);
    const auto rl = speaker("M+135", R::rear_left, 135), rr = speaker("M-135", R::rear_right, -135);
    const auto wl = speaker("M+060", R::wide_left, 60), wr = speaker("M-060", R::wide_right, -60);
    const auto ul = speaker("U+030", R::top_front_left, 30, 30), ur = speaker("U-030", R::top_front_right, -30, 30);
    const auto bl = speaker("U+110", R::top_rear_left, 110, 30), br = speaker("U-110", R::top_rear_right, -110, 30);
    const auto fl = speaker("U+045", R::top_front_left, 45, 30), fr = speaker("U-045", R::top_front_right, -45, 30);
    const auto tl = speaker("U+135", R::top_rear_left, 135, 30), tr = speaker("U-135", R::top_rear_right, -135, 30);
    const auto ml = speaker("U+090", R::top_side_left, 90, 30), mr = speaker("U-090", R::top_side_right, -90, 30);
    const auto top = speaker("T+000", R::top_centre, 0, 90);
    const auto bottom = speaker("B+000", R::bottom_front_centre, 0, -30);
    const auto dl = speaker("B+045", R::bottom_front_left, 45, -30), dr = speaker("B-045", R::bottom_front_right, -45, -30);
    switch (target) {
    case OarTarget::mono: return {ck_oar_layout_mono, {c}};
    case OarTarget::stereo: return {ck_oar_layout_stereo, {l, r}};
    case OarTarget::surround_3_1_2: return {ck_oar_layout_312, {l, r, c, sub, fl, fr}};
    case OarTarget::surround_5_1: return {ck_oar_layout_51, {l, r, c, sub, ls, rs}};
    case OarTarget::surround_5_1_2: return {ck_oar_layout_512, {l, r, c, sub, ls, rs, ul, ur}};
    case OarTarget::surround_5_1_4: return {ck_oar_layout_514, {l, r, c, sub, ls, rs, ul, ur, bl, br}};
    case OarTarget::surround_7_1: return {ck_oar_layout_71, {l, r, c, sub, sl, sr, rl, rr}};
    case OarTarget::surround_7_1_2: return {ck_oar_layout_712, {l, r, c, sub, sl, sr, rl, rr, fl, fr}};
    case OarTarget::surround_7_1_4: return {ck_oar_layout_714, {l, r, c, sub, sl, sr, rl, rr, fl, fr, tl, tr}};
    case OarTarget::surround_9_1_6:
        return {ck_oar_layout_916, {wl, wr, c, sub, rl, rr, l, r, sl, sr, fl, fr, tl, tr, ml, mr}};
    case OarTarget::surround_7_1_5_4: {
        return {ck_oar_layout_7154, {l, r, c, sub, sl, sr, rl, rr, fl, fr, top, tl, tr, dl, dr,
                                     {"B+135", iamf_detail::bottom_rear_left}, {"B-135", iamf_detail::bottom_rear_right}}};
    }
    case OarTarget::surround_10_2_9_3:
        return {ck_oar_layout_a293,
                {wl, wr, c, sub, rl, rr, l, r, speaker("M+180", R::back_centre, 180), sub2, sl, sr, fl, fr,
                 speaker("U+000", R::top_front_centre, 0, 30), top, tl, tr, ml, mr,
                 speaker("U+180", R::top_rear_centre, 180, 30), bottom, dl, dr}};
    case OarTarget::system_e:
        return {ck_oar_layout_sound_system_e_451, {l, r, c, sub, ls, rs, ul, ur, bl, br, bottom}};
    case OarTarget::system_f:
        return {ck_oar_layout_sound_system_f_370, {c, l, r, fl, fr, sl, sr, rl, rr,
                                                  speaker("U+180", R::top_rear_centre, 180, 45), sub, sub2}};
    case OarTarget::system_g:
        return {ck_oar_layout_sound_system_g_490,
                {l, r, c, sub, sl, sr, rl, rr, fl, fr, tl, tr, speaker("M+025", R::front_left_of_centre, 25),
                 speaker("M-025", R::front_right_of_centre, -25)}};
    case OarTarget::binaural:
        return {ck_oar_layout_binaural, {{"left_ear", std::nullopt}, {"right_ear", std::nullopt}}};
    }
    return {ck_oar_layout_none, {}};
}

animation_type_t animation(IamfAnimation value) {
    return value == IamfAnimation::linear ? ck_animation_type_linear : ck_animation_type_step;
}

bool uses_filter(const IamfElementInfo& e) {
    if (e.type == IamfElementType::scene_based) return e.channels != 1; // OAR §4.2.2 passes order zero to both ears.
    if (e.type == IamfElementType::channel_based)
        return e.loudspeaker_layout != iamf_detail::binaural_layout && e.headphones_rendering_mode != 0;
    return true;
}

// A polar position at interpolation factor a: azimuth and elevation along the
// shortest great circle, distance linearly (IAMF section 7.5.2).
std::array<double, 3> polar_at(const std::array<IamfAnimatedValue, 3>& v, double a) {
    if (a <= 0) return {v[0].start, v[1].start, v[2].start};
    if (a >= 1) return {v[0].end, v[1].end, v[2].end};
    const auto [azimuth, elevation] = detail::iamf_great_circle(v[0].start, v[1].start, v[0].end, v[1].end, a);
    return {azimuth, elevation, (1 - a) * v[2].start + a * v[2].end};
}

// A value of a subblock at sample n (IAMF section 7.5), each value with its
// own control point. A Bezier control point at relative time 0 makes the curve
// linear and its value is ignored (section 3.9.1). Polar directions move on
// the great circle instead (polar_at()).
double value_at(const IamfSubblock& s, const IamfAnimatedValue& v, std::int64_t n) {
    if (s.animation == IamfAnimation::step) return v.start;
    if (s.animation == IamfAnimation::bezier && v.control_relative_time != 0)
        return detail::iamf_bezier_value(v.start, v.control, v.end,
                                         detail::iamf_bezier_fraction(s.begin_sample, v.control_sample, s.end_sample, n));
    const double a = detail::iamf_linear_fraction(s.begin_sample, s.end_sample, n);
    return v.start + (v.end - v.start) * a;
}

} // namespace

std::optional<std::string> iamf_detail::oar_channel_refusal(const IamfElementDescriptor& e,
                                                           const IamfCodecDescriptor& codec) {
    if (e.loudspeaker_layout == binaural_layout) {
        if (auto error = binaural_limits(*codec.sample_rate, codec.samples_per_frame)) return error->message;
        return {};
    }
    if (channel_layout(e.loudspeaker_layout, e.expanded_loudspeaker_layout)) return {};
    const auto layout = e.expanded_loudspeaker_layout
                            ? "expanded loudspeaker layout " + std::to_string(*e.expanded_loudspeaker_layout)
                            : "loudspeaker layout " + std::to_string(*e.loudspeaker_layout);
    return "no OAR input for " + layout;
}

struct OarRenderer::State {
    OarRendererConfig config;
    std::vector<IamfElementInfo> elements;
    std::vector<OarChannel> channels;
    detail::ShFilterBank external;
    oar_layout_t target{};
    oar_t* oar{};
    struct Group {
        std::optional<std::uint32_t> oar_id;
        std::uint32_t filter_length{};
        std::size_t obr_channels{};
        std::map<std::uint32_t, iamf_detail::BinauralGain> gains;
        iamf_detail::BinauralGain output;
        std::unique_ptr<iamf_detail::BinauralMix> mix;

        bool separate(const IamfElementInfo& e) const { return mix && uses_filter(e); }
    };
    std::map<std::uint32_t, Group> groups; // IAMF sub-mix -> OAR group.
    std::map<std::uint32_t, std::uint32_t> offset_ids; // Element -> gain ID of its gain offset.
    std::uint32_t tail{}, position_unit{};
    bool drained{}, broken{};
    std::optional<std::uint64_t> rendered_epoch;
    OarDiagnostic diagnostic;
    std::vector<float> input, output;
    detail::HeadTrajectory head;
    std::int64_t next_sample{}; // After the last block, on the frames' clock.

    static std::unique_ptr<OarRenderer> create(const OarRendererConfig& config,
                                               std::span<const IamfElementInfo> elements,
                                               OarDiagnostic& diagnostic, std::string_view binaural_filters,
                                               detail::ShFilterBank external);

    std::uint32_t filter_length(std::uint32_t profile) const {
        if (external.length) return external.length;
        for (const auto& set : binaural_filter_sets())
            if (set.iamf_profile == profile) return set.length;
        return 8192;
    }

    ~State() { destroy(); }
    void destroy() {
        if (oar) oar_destroy(oar);
        oar = nullptr;
    }

    OarStatus fail(OarStatus status, std::string message, int error = 0, std::optional<std::uint32_t> id = {}) {
        diagnostic = {status, id, error, std::move(message)};
        return status;
    }
    // A liboar call failed after it took part of a frame.
    OarStatus fail_backend(std::string message, int error, std::optional<std::uint32_t> id = {}) {
        broken = true;
        return fail(OarStatus::renderer_failure, std::move(message), error, id);
    }

    OarStatus build() {
        diagnostic = {};
        destroy();
        groups.clear();
        tail = 0;
        drained = false;
        broken = true;
        rendered_epoch.reset();
        oar_config_t c{target, config.block_samples, config.sample_rate};
        oar = oar_create(&c);
        if (!oar) return fail(OarStatus::renderer_failure, "oar_create failed");
        oar_enable_limiter(oar, 0);
        oar_enable_loudness_processor(oar, 0);
        if (config.target != OarTarget::binaural) {
            const int r = oar_set_metadata_unit_to_process(oar, ck_metadata_object_positions, position_unit);
            if (r != ck_oar_ok) return fail(OarStatus::invalid_argument, "position unit", r);
        }
        std::set<std::uint32_t> ids;
        for (const auto& e : elements) {
            if (!ids.insert(e.id).second)
                return fail(OarStatus::unsupported, "duplicate audio element", ck_oar_error_busy, e.id);
            auto& group = groups[e.sub_mix];
            if (groups.size() > 2)
                return fail(OarStatus::unsupported, "OAR accepts at most two sub-mixes", ck_oar_error_busy, e.id);
            if (config.target != OarTarget::binaural) continue;
            group.gains.try_emplace(e.mix_gain_parameter_id);
            if (e.type != IamfElementType::channel_based || e.headphones_rendering_mode != 0) {
                group.obr_channels += e.channels;
                if (group.obr_channels > obr::kMaxSupportedNumInputChannels)
                    return fail(OarStatus::unsupported, "too many OBR input channels", 0, e.id);
            }
            if (uses_filter(e)) {
                group.filter_length = std::max(group.filter_length, filter_length(e.binaural_filter_profile));
                tail = std::max(tail, group.filter_length - 1);
            }
        }
        for (const auto& e : elements) {
            auto& group = groups.at(e.sub_mix);
            oar_audio_element_config_t ec{};
            const iamf_detail::ChannelLayout* bed = nullptr;
            if (e.type == IamfElementType::object_based) {
                if (e.channels != 1 && e.channels != 2)
                    return fail(OarStatus::unsupported, "object element channel count", 0, e.id);
                ec.type = ck_object_based;
                ec.obc.num_objects = static_cast<int>(e.channels);
            } else if (e.type == IamfElementType::scene_based) {
                ec.type = ck_scene_based;
                const auto order = static_cast<int>(std::lround(std::sqrt(double(e.channels)))) - 1;
                if (order < 0 || order > 4 || (order + 1) * (order + 1) != int(e.channels))
                    return fail(OarStatus::unsupported, "scene element channel count", 0, e.id);
                ec.sbc.order = static_cast<oar_hoa_t>(order);
            } else {
                ec.type = ck_channel_based;
                if (e.loudspeaker_layout == iamf_detail::binaural_layout) {
                    if (config.target != OarTarget::binaural)
                        return fail(OarStatus::unsupported, "binaural input requires a binaural target", 0, e.id);
                    if (e.channels != 2)
                        return fail(OarStatus::invalid_argument, "binaural input requires two channels", 0, e.id);
                    ec.cbc.layout = ck_oar_layout_binaural;
                } else {
                    bed = iamf_detail::channel_layout(e.loudspeaker_layout, e.expanded_loudspeaker_layout);
                    if (!bed) return fail(OarStatus::unsupported, "channel element layout", 0, e.id);
                    if (bed->speakers.size() != e.channels)
                        return fail(OarStatus::invalid_argument, "channel count differs from the layout", 0, e.id);
                    ec.cbc.layout = bed->oar;
                }
            }
            // liboar uses embedded filters and combines elements before
            // exposing the ears. Use the partitioned mixer for an external
            // bank or when the elements have different gain clocks.
            if (group.filter_length && (external.length || group.gains.size() > 1) && uses_filter(e)) {
                const int order = ec.type == ck_scene_based ? static_cast<int>(ec.sbc.order)
                                                            : obr::kDefaultBinauralFiltersAmbisonicOrder;
                if (external.length && order > static_cast<int>(detail::sh_order))
                    return fail(OarStatus::unsupported, "external filters cover up to third order", 0, e.id);
                if (!group.mix)
                    group.mix = std::make_unique<iamf_detail::BinauralMix>(config.block_samples, group.filter_length);
                group.mix->add(e, bed, order, filter_length(e.binaural_filter_profile), external);
                continue;
            }
            if (!group.oar_id) {
                const int gid = oar_add_audio_group(oar);
                if (gid < 0) return fail(OarStatus::renderer_failure, "oar_add_audio_group", gid, e.id);
                group.oar_id = static_cast<std::uint32_t>(gid);
            }
            ec.parameters.flags = def_parameter_set_flag_iamf_element_rendering_config;
            ec.parameters.element_rendering_config.headphones_rendering_mode =
                static_cast<oar_headphones_rendering_mode_t>(e.headphones_rendering_mode);
            ec.parameters.element_rendering_config.binaural_filter_profile =
                static_cast<oar_binaural_filter_profile_t>(e.binaural_filter_profile);
            const int r = oar_add_audio_element(oar, *group.oar_id, e.id, &ec);
            if (r != ck_oar_ok) return fail(OarStatus::unsupported, "oar_add_audio_element", r, e.id);
        }
        if (oar_get_number_of_output_channels(oar) != channels.size())
            return fail(OarStatus::renderer_failure, "unexpected OAR output channel count");
        broken = false;
        return OarStatus::ok;
    }

    // An element's gain offset enters liboar as a gain of its own, under an ID
    // that no parameter of the presentation uses: the highest free IDs.
    void choose_offset_ids() {
        std::set<std::uint32_t> used;
        for (const auto& e : elements) {
            used.insert(e.mix_gain_parameter_id);
            if (e.position_parameter_id) used.insert(*e.position_parameter_id);
        }
        std::uint32_t next = 0xffffffffu;
        for (const auto& e : elements) {
            if (!e.gain_offset_db || groups.at(e.sub_mix).separate(e)) continue;
            while (used.contains(next)) --next;
            offset_ids[e.id] = next;
            used.insert(next--);
        }
    }

    // The parts of a parameter's subblocks inside [first, first + count),
    // with linear values evaluated at the cut points: polar directions on the
    // great circle and every other value linearly (IAMF section 7.5). liboar
    // takes a Bezier only from the start of a subblock and with its own
    // rounding of the control point, so Bezier values are evaluated here: a
    // gain for every sample, a Cartesian position at the start of every
    // position update of liboar (unit samples from the frame start), where
    // liboar reads it. Polar positions are never Bezier (section 3.9.5).
    struct Segment {
        std::uint32_t samples{};
        IamfAnimation animation{};
        std::array<std::array<IamfAnimatedValue, 3>, 2> values{};
        std::uint32_t count{};
        std::vector<float> gains_db; // A Bezier gain, one value per sample.
    };
    static std::optional<std::vector<Segment>> segments(const IamfParameter& p, std::int64_t first, std::uint32_t count,
                                                        std::uint32_t unit = 1) {
        std::vector<Segment> out;
        std::int64_t cursor = first;
        for (const auto& s : p.subblocks) {
            const auto begin = std::max(s.begin_sample, first);
            const auto end = std::min(s.end_sample, first + count);
            if (end <= begin) continue;
            if (begin != cursor) return std::nullopt; // Gap: the parameter does not cover the frame.
            if (s.animation == IamfAnimation::bezier) {
                if (p.type == IamfParameterType::polar) return std::nullopt;
                if (p.type == IamfParameterType::mix_gain) {
                    Segment seg;
                    seg.samples = static_cast<std::uint32_t>(end - begin);
                    seg.animation = IamfAnimation::step;
                    seg.count = 1;
                    seg.gains_db.resize(seg.samples);
                    for (std::uint32_t n = 0; n < seg.samples; ++n)
                        seg.gains_db[n] = static_cast<float>(value_at(s, s.values[0][0], begin + n));
                    out.push_back(std::move(seg));
                } else {
                    for (auto at = begin; at < end;) {
                        const auto to_update = unit - (at - first) % unit;
                        const auto next = at + std::min(end - at, to_update);
                        Segment seg;
                        seg.samples = static_cast<std::uint32_t>(next - at);
                        seg.animation = IamfAnimation::step;
                        seg.count = s.count;
                        for (std::uint32_t k = 0; k < s.count; ++k)
                            for (int c = 0; c < 3; ++c) seg.values[k][c].start = value_at(s, s.values[k][c], at);
                        out.push_back(std::move(seg));
                        at = next;
                    }
                }
                cursor = end;
                continue;
            }
            Segment seg;
            seg.samples = static_cast<std::uint32_t>(end - begin);
            seg.animation = s.animation;
            seg.count = s.count;
            seg.values = s.values;
            if (s.animation == IamfAnimation::linear) {
                const auto start = detail::iamf_linear_fraction(s.begin_sample, s.end_sample, begin);
                const auto finish = detail::iamf_linear_fraction(s.begin_sample, s.end_sample, end);
                for (std::uint32_t k = 0; k < 2; ++k) {
                    auto& v = seg.values[k];
                    if (p.type == IamfParameterType::polar) {
                        const auto a = polar_at(s.values[k], start), b = polar_at(s.values[k], finish);
                        for (int c = 0; c < 3; ++c) v[c].start = a[c], v[c].end = b[c];
                    } else {
                        for (auto& x : v) {
                            const double from = x.start, to = x.end;
                            x.start = from + (to - from) * start;
                            x.end = from + (to - from) * finish;
                        }
                    }
                }
            }
            out.push_back(seg);
            cursor = end;
        }
        if (cursor != first + count) return std::nullopt;
        return out;
    }

    // Per-sample gains point into parts, which outlive the liboar calls; liboar copies them.
    static std::vector<oar_metadata_t> gain_metadata(std::uint32_t id, const std::vector<Segment>& parts) {
        std::vector<oar_metadata_t> out;
        for (const auto& s : parts) {
            oar_metadata_t m{};
            m.type = ck_metadata_gain;
            m.gain.id = id;
            m.duration = static_cast<int>(s.samples);
            if (!s.gains_db.empty()) {
                m.gain.param_type = ck_param_multiple;
                m.gain.gain_array = const_cast<float*>(s.gains_db.data());
                out.push_back(m);
                continue;
            }
            m.gain.param_type = ck_param_animated;
            m.gain.animated_gains.animation_type = animation(s.animation);
            m.gain.animated_gains.data.start = static_cast<float>(s.values[0][0].start);
            m.gain.animated_gains.data.end =
                static_cast<float>(s.animation == IamfAnimation::linear ? s.values[0][0].end : s.values[0][0].start);
            out.push_back(m);
        }
        return out;
    }

    static std::vector<oar_metadata_t> position_metadata(const IamfElementInfo& e, IamfParameterType type,
                                                         const std::vector<Segment>& parts) {
        std::vector<oar_metadata_t> out;
        for (const auto& s : parts) {
            oar_metadata_t m{};
            m.type = ck_metadata_object_positions;
            m.object_positions.param_type = ck_param_animated;
            m.object_positions.num_objects = e.channels;
            m.duration = static_cast<int>(s.samples);
            const bool linear = s.animation == IamfAnimation::linear;
            for (std::uint32_t k = 0; k < e.channels; ++k) {
                const auto& v = s.values[k];
                auto data = [&](const IamfAnimatedValue& x) {
                    animated_data_float32_t d{};
                    d.start = static_cast<float>(x.start);
                    d.end = static_cast<float>(linear ? x.end : x.start);
                    return d;
                };
                if (type == IamfParameterType::polar) {
                    m.object_positions.position_type = ck_polar;
                    m.object_positions.animated_polar_positions[k] = {animation(s.animation), data(v[0]), data(v[1]), data(v[2])};
                } else {
                    m.object_positions.position_type = ck_cartesian;
                    m.object_positions.animated_cartesian_positions[k] = {animation(s.animation), data(v[0]), data(v[1]),
                                                                          data(v[2])};
                }
            }
            out.push_back(m);
        }
        return out;
    }

    static std::vector<float> gain_samples(const std::vector<Segment>& parts, std::uint32_t count) {
        std::vector<float> samples;
        samples.reserve(count);
        for (const auto& part : parts) {
            const auto& v = part.values[0][0];
            if (!part.gains_db.empty())
                samples.insert(samples.end(), part.gains_db.begin(), part.gains_db.end());
            else if (part.animation == IamfAnimation::step)
                samples.insert(samples.end(), part.samples, static_cast<float>(v.start));
            else
                for (std::uint32_t i = 0; i < part.samples; ++i)
                    samples.push_back(static_cast<float>(v.start + (v.end - v.start) * (double(i) / part.samples)));
        }
        return samples;
    }

    OarStatus render_block(std::vector<std::vector<float>>& planes, std::uint32_t begin = 0,
                           std::uint32_t end = 0) {
        const auto n = config.block_samples;
        // Group metadata expires after each block. Hold the last valid level
        // through codec padding, fully trimmed blocks and the filter tail.
        bool uses_oar = false, rotate_oar = false;
        for (auto& [sub_mix, group] : groups) {
            uses_oar |= group.oar_id.has_value();
            if (!group.filter_length) continue;
            group.output.hold(n, begin, end);
            for (auto& [id, gain] : group.gains) {
                gain.hold(n, begin, end);
                for (std::uint32_t i = 0; i < n; ++i) gain.db[i] += group.output.db[i];
            }
            if (!group.oar_id) continue;
            rotate_oar |= !group.mix;
            // When the mixer convolves the filtered inputs, liboar handles
            // only direct feeds and applies their element gains separately.
            auto& db = group.mix ? group.output.db : group.gains.begin()->second.db;
            oar_metadata_t m{};
            m.type = ck_metadata_gain;
            m.duration = static_cast<int>(n);
            m.gain.param_type = ck_param_multiple;
            m.gain.gain_array = db.data();
            const int r = oar_update_metadata(oar, *group.oar_id, &m);
            if (r != ck_oar_ok) return fail_backend("binaural output mix gain", r);
        }
        next_sample = detail::sample_after(next_sample, n);
        std::optional<quaternion_t> rotation;
        if (!head.empty()) {
            const auto pose = head.advance(next_sample);
            oar_metadata_t m{};
            m.type = ck_metadata_head_rotation;
            m.head_rotation = quaternion_t{static_cast<float>(pose.w), static_cast<float>(pose.x),
                                           static_cast<float>(pose.y), static_cast<float>(pose.z)};
            rotation = m.head_rotation;
            m.duration = static_cast<int>(n);
            int r = rotate_oar ? oar_enable_head_tracking(oar, 1) : ck_oar_ok;
            for (const auto& [sub_mix, group] : groups)
                if (group.filter_length && !group.mix && r == ck_oar_ok) r = oar_update_metadata(oar, *group.oar_id, &m);
            if (r != ck_oar_ok) return fail_backend("head rotation", r);
        }
        output.assign(std::size_t(n) * channels.size(), 0.0f);
        if (uses_oar) {
            oar_audio_block_t out{output.data(), static_cast<std::uint32_t>(channels.size()), n};
            const int r = oar_render(oar, &out);
            if (r != ck_oar_ok) return fail_backend("oar_render", r);
        }
        for (auto& [sub_mix, group] : groups)
            if (group.mix) group.mix->render(rotation, group.gains, output);
        planes.assign(channels.size(), {});
        for (std::size_t c = 0; c < channels.size(); ++c)
            planes[c].assign(output.begin() + std::ptrdiff_t(c * n), output.begin() + std::ptrdiff_t((c + 1) * n));
        return OarStatus::ok;
    }

    OarStatus feed(const IamfElementInfo& e, const float* samples) {
        oar_audio_block_t block{const_cast<float*>(samples), e.channels, config.block_samples};
        const int r = oar_update_audio_element_data(oar, e.id, &block);
        return r == ck_oar_ok ? OarStatus::ok : fail_backend("element data", r, e.id);
    }

    OarStatus usable() {
        if (!oar || broken) return fail(OarStatus::invalid_state, "renderer failed; reset() it");
        if (drained) return fail(OarStatus::invalid_state, "renderer drained; reset() it");
        diagnostic = {};
        return OarStatus::ok;
    }
};

OarRenderer::OarRenderer(std::unique_ptr<State> state) : state_(std::move(state)) {}
OarRenderer::~OarRenderer() = default;

std::unique_ptr<OarRenderer> OarRenderer::create(const OarRendererConfig& config,
                                                 std::span<const IamfElementInfo> elements, OarDiagnostic& diagnostic) {
    return create(config, elements, diagnostic, {});
}

std::unique_ptr<OarRenderer> OarRenderer::create(const OarRendererConfig& config,
                                                 std::span<const IamfElementInfo> elements, OarDiagnostic& diagnostic,
                                                 std::string_view binaural_filters) {
    return State::create(config, elements, diagnostic, binaural_filters, {});
}

std::unique_ptr<OarRenderer> OarRenderer::create(const OarRendererConfig& config,
                                                 std::span<const IamfElementInfo> elements, OarDiagnostic& diagnostic,
                                                 std::span<const float> left_acn, std::span<const float> right_acn) {
    const auto length = left_acn.size() / detail::sh_components;
    if (config.target != OarTarget::binaural) {
        diagnostic = {OarStatus::invalid_argument, {}, 0, "binaural filters for a loudspeaker target"};
        return {};
    }
    if (!ExternalBinauralFilters::valid_bank(length, left_acn, right_acn)) {
        diagnostic = {OarStatus::invalid_argument, {}, 0, "expected 16 finite FIRs of 16 to 2048 taps per ear"};
        return {};
    }
    return State::create(config, elements, diagnostic, {},
                         {static_cast<std::uint32_t>(length), {left_acn.begin(), left_acn.end()},
                          {right_acn.begin(), right_acn.end()}});
}

std::unique_ptr<OarRenderer> OarRenderer::State::create(const OarRendererConfig& config,
                                                        std::span<const IamfElementInfo> elements,
                                                        OarDiagnostic& diagnostic, std::string_view binaural_filters,
                                                        detail::ShFilterBank external) {
    iamf_detail::quiet_backend_logs();
    auto state = std::make_unique<State>();
    state->config = config;
    state->external = std::move(external);
    state->elements.assign(elements.begin(), elements.end());
    auto destination = layout(config.target);
    state->target = destination.oar;
    state->channels = std::move(destination.channels);
    diagnostic = {};
    auto refuse = [&](OarStatus status, std::string message, std::optional<std::uint32_t> id = {}) {
        diagnostic = {status, id, 0, std::move(message)};
        return nullptr;
    };
    if (!config.block_samples || !config.sample_rate || elements.empty() || state->channels.empty())
        return refuse(OarStatus::invalid_argument, "block length, sample rate and elements are required");
    const bool binaural = config.target == OarTarget::binaural;
    if (binaural) {
        if (auto error = iamf_detail::binaural_limits(config.sample_rate, config.block_samples)) {
            diagnostic = std::move(*error);
            return nullptr;
        }
    }
    if (binaural && config.position_unit_samples && config.position_unit_samples != config.block_samples)
        return refuse(OarStatus::unsupported, "binaural rendering updates positions once per block");
    if (config.position_unit_samples > config.block_samples)
        return refuse(OarStatus::invalid_argument, "position updates longer than a block");
    if (!binaural_filters.empty()) {
        const auto* filters = find_binaural_filter_set(binaural_filters);
        if (!binaural || !filters)
            return refuse(OarStatus::invalid_argument, binaural ? "unknown binaural filter set"
                                                                : "binaural filters for a loudspeaker target");
        for (auto& e : state->elements) e.binaural_filter_profile = filters->iamf_profile;
    }
    state->position_unit = config.position_unit_samples ? config.position_unit_samples
                           : binaural                   ? config.block_samples
                                                        : 1;
    for (const auto& e : state->elements) {
        if (e.sample_rate != config.sample_rate)
            return refuse(OarStatus::unsupported, "element sample rate differs from the renderer", e.id);
        if (e.type == IamfElementType::object_based && !e.position_parameter_id)
            return refuse(OarStatus::unsupported, "object element without a position parameter", e.id);
    }
    if (state->build() != OarStatus::ok) {
        diagnostic = state->diagnostic;
        return nullptr;
    }
    state->choose_offset_ids();
    return std::unique_ptr<OarRenderer>(new OarRenderer(std::move(state)));
}

const std::vector<OarChannel>& OarRenderer::channels() const noexcept { return state_->channels; }
std::uint32_t OarRenderer::delay_samples() const noexcept { return 0; }
std::uint32_t OarRenderer::tail_samples() const noexcept { return state_->tail; }
std::uint32_t OarRenderer::position_update_samples() const noexcept { return state_->position_unit; }
const OarDiagnostic& OarRenderer::diagnostic() const noexcept { return state_->diagnostic; }

OarStatus OarRenderer::render(const IamfFrame& frame, std::vector<std::vector<float>>& output) {
    auto& s = *state_;
    if (const auto r = s.usable(); r != OarStatus::ok) return r;
    const auto n = s.config.block_samples;
    if (frame.info.sample_count != n || frame.info.sample_rate != s.config.sample_rate ||
        frame.elements.size() != s.elements.size())
        return s.fail(OarStatus::invalid_argument, "frame does not match the renderer configuration");
    const auto first = frame.info.start_sample;
    const auto begin = frame.info.codec_valid.begin.value_or(0);
    const auto end = frame.info.codec_valid.end.value_or(n);
    if (end > n || begin > end || first > std::numeric_limits<std::int64_t>::max() - n)
        return s.fail(OarStatus::invalid_argument, "frame sample range");

    // Everything that can refuse the frame is checked before liboar sees any of it.
    struct Prepared {
        const IamfElementInfo* info;
        const IamfElementFrame* frame;
        std::vector<oar_metadata_t> metadata;
    };
    std::vector<Prepared> prepared;
    for (auto& [sub_mix, group] : s.groups) {
        group.output.db.clear();
        for (auto& [id, gain] : group.gains) gain.db.clear();
    }
    std::deque<std::vector<State::Segment>> parts_in_use; // Per-sample gains stay put until liboar copies them.
    for (const auto& info : s.elements) {
        const auto it = std::ranges::find(frame.elements, info.id, &IamfElementFrame::element_id);
        if (it == frame.elements.end() || it->planes.size() != info.channels)
            return s.fail(OarStatus::invalid_argument, "frame lacks an element", 0, info.id);
        for (const auto& plane : it->planes)
            if (plane.samples.size() != n) return s.fail(OarStatus::invalid_argument, "plane length", 0, info.id);
        Prepared p{&info, &*it, {}};
        auto gain = State::segments(it->mix_gain, first, n);
        if (!gain) return s.fail(OarStatus::unsupported, "gain parameter outside the rendered subset", 0, info.id);
        auto& group = s.groups.at(info.sub_mix);
        if (group.filter_length) {
            auto& level = group.gains.at(info.mix_gain_parameter_id).db;
            auto db = State::gain_samples(*gain, n);
            if (level.empty()) level = std::move(db);
            else if (level != db)
                return s.fail(OarStatus::invalid_argument, "conflicting shared element gain", 0, info.id);
        }
        if (!group.filter_length || (group.mix && !uses_filter(info))) {
            p.metadata = State::gain_metadata(info.mix_gain_parameter_id, parts_in_use.emplace_back(std::move(*gain)));
        }
        if (info.gain_offset_db && !group.separate(info)) {
            oar_metadata_t m{};
            m.type = ck_metadata_gain;
            m.gain.id = s.offset_ids.at(info.id);
            m.gain.param_type = ck_param_animated;
            m.gain.animated_gains.animation_type = ck_animation_type_step;
            m.gain.animated_gains.data.start = m.gain.animated_gains.data.end = static_cast<float>(*info.gain_offset_db);
            m.duration = static_cast<int>(n);
            p.metadata.push_back(m);
        }
        if (info.type == IamfElementType::object_based) {
            if (!it->position) return s.fail(OarStatus::invalid_argument, "object frame without positions", 0, info.id);
            const auto parts = State::segments(*it->position, first, n, s.position_unit);
            if (!parts) return s.fail(OarStatus::unsupported, "position parameter outside the rendered subset", 0, info.id);
            for (const auto& part : *parts)
                if (part.count < info.channels)
                    return s.fail(OarStatus::unsupported, "fewer positions than objects", 0, info.id);
            const auto positions = State::position_metadata(info, it->position->type, *parts);
            p.metadata.insert(p.metadata.end(), positions.begin(), positions.end());
        }
        prepared.push_back(std::move(p));
    }
    std::vector<std::pair<std::uint32_t, std::vector<oar_metadata_t>>> group_gains;
    for (std::uint32_t sub_mix = 0; sub_mix < frame.output_mix_gains.size(); ++sub_mix) {
        const auto& g = frame.output_mix_gains[sub_mix];
        const auto group = s.groups.find(sub_mix);
        if (group == s.groups.end())
            return s.fail(OarStatus::invalid_argument, "output mix gain for a sub-mix without elements");
        auto parts = State::segments(g, first, n);
        if (!parts) return s.fail(OarStatus::unsupported, "output mix gain outside the rendered subset");
        if (group->second.filter_length) {
            group->second.output.db = State::gain_samples(*parts, n);
        } else {
            auto& segments = parts_in_use.emplace_back(std::move(*parts));
            group_gains.emplace_back(*group->second.oar_id, State::gain_metadata(g.id, segments));
        }
    }

    for (const auto& p : prepared) {
        s.input.resize(std::size_t(n) * p.info->channels);
        for (std::size_t c = 0; c < p.info->channels; ++c) {
            // Exclude codec padding before any binaural filter can spread its
            // signal into a later valid sample. The source planes stay intact.
            auto* dst = s.input.data() + c * n;
            const auto& src = p.frame->planes[c].samples;
            std::fill_n(dst, begin, 0.0f);
            std::copy(src.begin() + begin, src.begin() + end, dst + begin);
            std::fill(dst + end, dst + n, 0.0f);
        }
        auto& group = s.groups.at(p.info->sub_mix);
        if (group.separate(*p.info)) {
            // OBR samples object position only at the block start. Element
            // levels and the fixed offset are already routed separately.
            group.mix->feed(p.info->id, s.input.data(), p.metadata.empty() ? nullptr : &p.metadata.front());
            continue;
        }
        for (auto m : p.metadata) {
            const int r = oar_update_audio_element_metadata(s.oar, p.info->id, &m);
            if (r != ck_oar_ok) return s.fail_backend("element metadata", r, p.info->id);
        }
        if (const auto r = s.feed(*p.info, s.input.data()); r != OarStatus::ok) return r;
    }
    for (auto& [group, metadata] : group_gains)
        for (auto m : metadata) {
            const int r = oar_update_metadata(s.oar, group, &m);
            if (r != ck_oar_ok) return s.fail_backend("output mix gain", r);
        }
    s.next_sample = first;
    const auto status = s.render_block(output, begin, end);
    if (status == OarStatus::ok) s.rendered_epoch = frame.info.epoch;
    return status;
}

OarStatus OarRenderer::set_speaker_target(OarTarget target, const IamfFrame& previous) {
    auto& s = *state_;
    if (const auto status = s.usable(); status != OarStatus::ok) return status;
    if (s.config.target == OarTarget::binaural || target == OarTarget::binaural)
        return s.fail(OarStatus::unsupported, "speaker switching cannot transfer binaural filter history");
    if (!s.rendered_epoch)
        return s.fail(OarStatus::invalid_state, "render a frame before changing the speaker target");
    if (*s.rendered_epoch != previous.info.epoch || previous.info.start_sample != s.next_sample - s.config.block_samples)
        return s.fail(OarStatus::invalid_argument, "the previous IAMF frame is required");

    // The first position unit starts with the previous unit's panning
    // gains. Prime in the destination layout before changing the handle.
    auto config = s.config;
    config.target = target;
    auto destination = create(config, s.elements, s.diagnostic);
    if (!destination) return s.diagnostic.status;
    std::vector<std::vector<float>> discarded;
    if (const auto status = destination->render(previous, discarded); status != OarStatus::ok) {
        s.diagnostic = destination->diagnostic();
        return status;
    }
    state_.swap(destination->state_);
    return OarStatus::ok;
}

OarStatus OarRenderer::drain(std::vector<std::vector<float>>& output) {
    auto& s = *state_;
    if (const auto r = s.usable(); r != OarStatus::ok) return r;
    output.assign(s.channels.size(), {});
    const auto n = s.config.block_samples;
    std::vector<float> silence;
    std::vector<std::vector<float>> block;
    while (output[0].size() < s.tail) {
        for (const auto& e : s.elements) {
            if (s.groups.at(e.sub_mix).separate(e)) continue;
            silence.assign(std::size_t(n) * e.channels, 0.0f);
            if (const auto r = s.feed(e, silence.data()); r != OarStatus::ok) return r;
        }
        if (const auto r = s.render_block(block); r != OarStatus::ok) return r;
        for (std::size_t c = 0; c < block.size(); ++c)
            output[c].insert(output[c].end(), block[c].begin(), block[c].end());
    }
    for (auto& plane : output) plane.resize(s.tail);
    s.drained = true;
    return OarStatus::ok;
}

OarStatus OarRenderer::add_head_pose(std::int64_t sample, const HeadPose& pose) {
    if (const auto status = state_->usable(); status != OarStatus::ok) return status;
    if (state_->config.target != OarTarget::binaural)
        return state_->fail(OarStatus::unsupported, "head poses need a binaural target");
    if (!state_->head.add(sample, pose))
        return state_->fail(OarStatus::invalid_argument, "head pose is not a unit quaternion or precedes the last one");
    return OarStatus::ok;
}

OarStatus OarRenderer::reset() {
    state_->head.clear();
    return state_->build();
}

} // namespace ooa
