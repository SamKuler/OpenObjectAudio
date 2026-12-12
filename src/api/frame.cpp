// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

namespace host {
using namespace ooa;

ooa_speaker speaker(const Speaker& s) {
    ooa_speaker out{sizeof(ooa_speaker), uint32_t(s.role), s.custom_id, s.position.has_value()};
    if (s.position) {
        out.azimuth = s.position->azimuth;
        out.elevation = s.position->elevation;
        out.distance = s.position->distance;
    }
    return out;
}

ooa_status speakers(ooa_array a, SpeakerLayout& result) {
    return each<ooa_speaker>(a, OOA_END_FIELD(ooa_speaker, role), [&](const auto& s) -> ooa_status {
        if (s.role > OOA_LFE2 || s.position_known > 1)
            return OOA_INVALID_ARGUMENT;
        if (s.position_known && s.struct_size < OOA_END_FIELD(ooa_speaker, distance))
            return OOA_ABI_MISMATCH;
        Speaker item{SpeakerRole(s.role), {}, s.custom_id};
        if (s.position_known)
            item.position = PolarPosition{s.azimuth, s.elevation, s.distance};
        result.push_back(item);
        return OOA_OK;
    });
}

// A host ADM screen as the scene model holds it; SceneFrame::create and the
// renderer check its ranges and edges.
ooa_status adm_screen(const ooa_adm_screen* input, AdmScreen& out) {
    ooa_adm_screen s{};
    auto status = host::input(input, s, OOA_END_FIELD(ooa_adm_screen, width_x));
    if (status != OOA_OK)
        return status;
    if (s.kind == OOA_ADM_POLAR_SCREEN)
        out = AdmPolarScreen{s.aspect_ratio, s.azimuth, s.elevation, s.distance, s.width_azimuth};
    else if (s.kind == OOA_ADM_CARTESIAN_SCREEN)
        out = AdmCartesianScreen{s.aspect_ratio, s.centre.x, s.centre.y, s.centre.z, s.width_x};
    else
        return OOA_INVALID_ARGUMENT;
    return OOA_OK;
}

namespace {
std::optional<double> bound(ooa_adm_optional_double v) {
    return v.present ? std::optional<double>(v.value) : std::nullopt;
}
SampleFraction sample_fraction(ooa_sample_fraction f) {
    return {f.numerator, f.denominator ? f.denominator : 1};
}
// OOA_ADM_EDGE values share the order of AdmScreenEdge; SceneFrame::create
// checks that each lock names an edge of its own direction.
ooa_status edge_lock(uint32_t horizontal, uint32_t vertical, AdmScreenEdgeLock& out) {
    if (horizontal > OOA_ADM_EDGE_BOTTOM || vertical > OOA_ADM_EDGE_BOTTOM)
        return OOA_INVALID_ARGUMENT;
    out = {AdmScreenEdge(horizontal), AdmScreenEdge(vertical)};
    return OOA_OK;
}
// ADM DirectSpeakers fields as a host describes them; SceneFrame::create checks their ranges.
ooa_status make_adm_direct_speaker(const ooa_element_desc& input, AdmDirectSpeaker& out) {
    if (input.signal_count != 1 || input.speakers.count || input.motions.count || input.surround_side_pair)
        return OOA_INVALID_ARGUMENT;
    if (input.struct_size < OOA_END_FIELD(ooa_element_desc, adm_direct_speaker))
        return OOA_ABI_MISMATCH;
    ooa_adm_direct_speaker_desc d{};
    auto status = host::input(input.adm_direct_speaker, d, OOA_END_FIELD(ooa_adm_direct_speaker_desc, gain));
    if (status != OOA_OK)
        return status;
    if (d.reserved || d.cartesian > 1 || d.cartesian_reserved ||
        (d.speaker_label_count && !d.speaker_labels) || d.speaker_label_count > 1024)
        return OOA_INVALID_ARGUMENT;
    out.signal = SignalId(*input.signal_ids);
    out.position = {d.azimuth, d.elevation, d.distance};
    if (d.cartesian)
        out.cartesian = CartesianPosition{d.cartesian_position.x, d.cartesian_position.y,
                                          d.cartesian_position.z};
    if (d.gain_ramp > 1 || d.gain_ramp_reserved)
        return OOA_INVALID_ARGUMENT;
    if (auto st = edge_lock(d.screen_edge_horizontal, d.screen_edge_vertical, out.screen_edge_lock); st != OOA_OK)
        return st;
    if (d.gain_ramp)
        out.gain_ramp = AdmGainRamp{d.ramp_begin_sample, d.ramp_end_sample, d.ramp_first_gain, d.gain,
                                    sample_fraction(d.ramp_begin_fraction), sample_fraction(d.ramp_end_fraction)};
    out.gain = d.gain;
    out.azimuth_min = bound(d.azimuth_min);
    out.azimuth_max = bound(d.azimuth_max);
    out.elevation_min = bound(d.elevation_min);
    out.elevation_max = bound(d.elevation_max);
    out.distance_min = bound(d.distance_min);
    out.distance_max = bound(d.distance_max);
    out.low_pass = bound(d.low_pass);
    out.high_pass = bound(d.high_pass);
    if (d.common_pack_id)
        out.common_pack_id = d.common_pack_id;
    for (uint64_t i = 0; i < d.speaker_label_count; ++i) {
        if (!d.speaker_labels[i])
            return OOA_INVALID_ARGUMENT;
        out.speaker_labels.emplace_back(d.speaker_labels[i]);
    }
    return OOA_OK;
}
// IAMF curves as a host describes them; SceneFrame::create checks shapes, ranges and times.
ooa_status iamf_curve(const ooa_iamf_curve& c, IamfCurve& out) {
    if (c.shape > OOA_IAMF_BEZIER || c.reserved)
        return OOA_INVALID_ARGUMENT;
    out = {IamfCurveShape(c.shape), c.start, c.end, c.control, c.control_sample};
    return OOA_OK;
}
ooa_status iamf_position(const ooa_iamf_position* input, int64_t begin, int64_t end, IamfPositionRamp& out) {
    ooa_iamf_position p{};
    if (auto status = host::input(input, p, OOA_END_FIELD(ooa_iamf_position, values)); status != OOA_OK)
        return status;
    if (p.coordinates != OOA_IAMF_POLAR && p.coordinates != OOA_IAMF_CARTESIAN)
        return OOA_INVALID_ARGUMENT;
    out = {begin, end, p.coordinates == OOA_IAMF_POLAR ? IamfCoordinates::polar : IamfCoordinates::cartesian, {}};
    for (int c = 0; c < 3; ++c)
        if (auto status = iamf_curve(p.values[c], out.values[c]); status != OOA_OK)
            return status;
    return OOA_OK;
}
ooa_status iamf_gains(ooa_array input, std::vector<IamfGainTrack>& out) {
    return each<ooa_iamf_gain_track>(input, OOA_END_FIELD(ooa_iamf_gain_track, subblocks), [&](const auto& t) -> ooa_status {
        if (t.reserved)
            return OOA_INVALID_ARGUMENT;
        auto& track = out.emplace_back();
        return each<ooa_iamf_gain_subblock>(
            t.subblocks, OOA_END_FIELD(ooa_iamf_gain_subblock, gain_db), [&](const auto& s) -> ooa_status {
                if (s.reserved)
                    return OOA_INVALID_ARGUMENT;
                auto& subblock = track.emplace_back();
                subblock.begin_sample = s.begin_sample;
                subblock.end_sample = s.end_sample;
                return iamf_curve(s.gain_db, subblock.gain_db);
            });
    });
}
AdmExtent extent(ooa_extent e) { return {e.width, e.height, e.depth}; }
bool sized(ooa_extent e) { return e.width != 0 || e.height != 0 || e.depth != 0; }
// Reads an endpoint's optional ADM processing parameters into the state.
ooa_status object_params(const ooa_adm_object_params* input, AdmPolarState& state) {
    if (!input)
        return OOA_OK;
    ooa_adm_object_params p{};
    auto status = host::input(input, p, OOA_END_FIELD(ooa_adm_object_params, max_distance));
    if (status != OOA_OK)
        return status;
    if (p.channel_lock > 1 || p.max_distance_known > 1 || p.reserved || (p.max_distance_known && !p.channel_lock))
        return OOA_INVALID_ARGUMENT;
    if (p.channel_lock)
        state.channel_lock = AdmChannelLock{p.max_distance_known ? std::optional(p.max_distance) : std::nullopt};
    state.divergence = {p.divergence, p.azimuth_range}; // SceneFrame::create checks the ranges.
    if (p.screen_ref > 1 || p.screen_reserved || (p.reference_screen && !p.screen_ref))
        return OOA_INVALID_ARGUMENT;
    if (p.screen_ref) {
        AdmScreen reference = AdmPolarScreen{};
        if (p.reference_screen)
            if (auto st = adm_screen(p.reference_screen, reference); st != OOA_OK)
                return st;
        state.screen_ref = reference;
    }
    if (auto st = edge_lock(p.screen_edge_horizontal, p.screen_edge_vertical, state.screen_edge_lock); st != OOA_OK)
        return st;
    return host::each<ooa_adm_zone>(p.zones, OOA_END_FIELD(ooa_adm_zone, max_z), [&](const ooa_adm_zone& z) {
        if (z.kind == OOA_ADM_POLAR_ZONE)
            state.zone_exclusion.push_back(AdmPolarZone{z.min_elevation, z.max_elevation, z.min_azimuth, z.max_azimuth});
        else if (z.kind == OOA_ADM_CARTESIAN_ZONE)
            state.zone_exclusion.push_back(AdmCartesianZone{z.min_x, z.max_x, z.min_y, z.max_y, z.min_z, z.max_z});
        else
            return OOA_INVALID_ARGUMENT;
        return OOA_OK;
    });
}
bool processed(const ooa_adm_object_params* input) {
    if (!input)
        return false;
    ooa_adm_object_params p{};
    return host::input(input, p, sizeof(uint32_t)) != OOA_OK || p.channel_lock || p.max_distance_known ||
           p.divergence != 0 || p.azimuth_range != 0 || p.zones.count || p.screen_ref ||
           p.screen_edge_horizontal || p.screen_edge_vertical;
}
std::shared_ptr<const ooa_adm_screen> screen_view(const AdmPolarState& state) {
    if (!state.screen_ref)
        return nullptr;
    auto view = std::make_shared<ooa_adm_screen>();
    view->struct_size = sizeof(ooa_adm_screen);
    if (const auto* polar = std::get_if<AdmPolarScreen>(&*state.screen_ref)) {
        view->kind = OOA_ADM_POLAR_SCREEN;
        view->aspect_ratio = polar->aspect_ratio;
        view->azimuth = polar->azimuth;
        view->elevation = polar->elevation;
        view->distance = polar->distance;
        view->width_azimuth = polar->width_azimuth;
    } else {
        const auto& box = std::get<AdmCartesianScreen>(*state.screen_ref);
        view->kind = OOA_ADM_CARTESIAN_SCREEN;
        view->aspect_ratio = box.aspect_ratio;
        view->centre = {box.x, box.y, box.z};
        view->width_x = box.width_x;
    }
    return view;
}
std::vector<ooa_adm_zone> zone_views(const AdmPolarState& state) {
    std::vector<ooa_adm_zone> zones;
    for (const auto& zone : state.zone_exclusion) {
        ooa_adm_zone z{sizeof(ooa_adm_zone)};
        if (const auto* polar = std::get_if<AdmPolarZone>(&zone)) {
            z.kind = OOA_ADM_POLAR_ZONE;
            z.min_elevation = polar->min_elevation;
            z.max_elevation = polar->max_elevation;
            z.min_azimuth = polar->min_azimuth;
            z.max_azimuth = polar->max_azimuth;
        } else {
            const auto& box = std::get<AdmCartesianZone>(zone);
            z.kind = OOA_ADM_CARTESIAN_ZONE;
            z.min_x = box.min_x;
            z.max_x = box.max_x;
            z.min_y = box.min_y;
            z.max_y = box.max_y;
            z.min_z = box.min_z;
            z.max_z = box.max_z;
        }
        zones.push_back(z);
    }
    return zones;
}
// The view's parameters, pointing at zones and a reference screen the caller
// keeps alive with the frame.
std::optional<ooa_adm_object_params> object_params(const AdmPolarState& state,
                                                   const std::vector<ooa_adm_zone>& zones,
                                                   const ooa_adm_screen* reference) {
    const auto& divergence = state.divergence;
    const auto& lock = state.screen_edge_lock;
    if (!state.channel_lock && divergence.value == 0 && divergence.azimuth_range == 0 && zones.empty() &&
        !state.screen_ref && lock.horizontal == AdmScreenEdge::none && lock.vertical == AdmScreenEdge::none)
        return std::nullopt;
    ooa_adm_object_params p{sizeof(ooa_adm_object_params)};
    if (state.channel_lock) {
        p.channel_lock = 1;
        p.max_distance_known = state.channel_lock->max_distance.has_value();
        p.max_distance = state.channel_lock->max_distance.value_or(0.0);
    }
    p.divergence = divergence.value;
    p.azimuth_range = divergence.azimuth_range;
    p.zones = host::array(zones);
    p.screen_ref = state.screen_ref.has_value();
    p.reference_screen = reference;
    p.screen_edge_horizontal = uint32_t(lock.horizontal);
    p.screen_edge_vertical = uint32_t(lock.vertical);
    return p;
}
ooa_status make_element(const ooa_element_desc& input, SceneFrameData& data) {
    if (!input.signal_count || !input.signal_ids)
        return OOA_INVALID_ARGUMENT;
    SceneElement el{ElementId(input.element_id)};
    if (input.kind != OOA_OBJECT && input.kind != OOA_DIRECT_SPEAKERS && input.kind != OOA_HOA && input.iamf_gains.count)
        return OOA_INVALID_ARGUMENT;
    if (input.kind != OOA_HOA && input.struct_size >= OOA_END_FIELD(ooa_element_desc, hoa_normalization) &&
        (input.hoa_components.count || input.hoa_normalization))
        return OOA_INVALID_ARGUMENT;
    if (input.kind == OOA_DIRECT_SPEAKERS) {
        if (input.signal_count != input.speakers.count || input.motions.count || input.surround_side_pair > 1)
            return OOA_INVALID_ARGUMENT;
        DirectSpeakers bed;
        auto status = speakers(input.speakers, bed.layout);
        if (status != OOA_OK)
            return status;
        for (uint32_t i = 0; i < input.signal_count; ++i)
            bed.signals.push_back(SignalId(input.signal_ids[i]));
        bed.surround_reference = SurroundReference(input.surround_side_pair);
        if (auto st = iamf_gains(input.iamf_gains, bed.iamf_gains); st != OOA_OK)
            return st;
        el.content = std::move(bed);
    } else if (input.kind == OOA_OBJECT) {
        if (input.signal_count != 1 || !input.motions.count || input.speakers.count || input.surround_side_pair)
            return OOA_INVALID_ARGUMENT;
        MonoObject object{SignalId(*input.signal_ids)};
        bool initial = true;
        // Hosts built before ABI 1.5 pass motions without the trailing fractions.
        auto status = each<ooa_motion>(input.motions, OOA_END_FIELD(ooa_motion, last), [&](const auto& m) -> ooa_status {
            const bool fractional = m.begin_fraction.numerator || m.begin_fraction.denominator ||
                                    m.end_fraction.numerator || m.end_fraction.denominator;
            const bool extended = sized(m.first_extent) || sized(m.last_extent);
            const bool parameterised = processed(m.first_params) || processed(m.last_params);
            const bool diffuse = m.first_diffuse != 0 || m.last_diffuse != 0; // SceneFrame::create checks the range.
            const auto& a = m.first;
            const auto& b = m.last;
            ObjectMotion motion;
            if (m.kind == OOA_PHYSICAL_LINEAR) {
                if (fractional || extended || parameterised || diffuse)
                    return OOA_INVALID_ARGUMENT;
                motion = PhysicalRamp{m.begin_sample,
                                      m.end_sample,
                                      {{a.position.x, a.position.y, a.position.z}, a.gain},
                                      {{b.position.x, b.position.y, b.position.z}, b.gain}};
            } else if (m.kind == OOA_ADM_POLAR) {
                AdmPolarRamp ramp{m.begin_sample,
                                  m.end_sample,
                                  {a.position.x, a.position.y, a.position.z, a.gain, extent(m.first_extent)},
                                  {b.position.x, b.position.y, b.position.z, b.gain, extent(m.last_extent)},
                                  sample_fraction(m.begin_fraction),
                                  sample_fraction(m.end_fraction)};
                for (auto [params, state] : {std::pair{m.first_params, &ramp.first}, {m.last_params, &ramp.last}})
                    if (auto st = object_params(params, *state); st != OOA_OK)
                        return st;
                ramp.first.diffuse = m.first_diffuse;
                ramp.last.diffuse = m.last_diffuse;
                motion = std::move(ramp);
            } else if (m.kind == OOA_IAMF_MOTION) {
                if (fractional || extended || parameterised || diffuse)
                    return OOA_INVALID_ARGUMENT;
                if (m.struct_size < OOA_END_FIELD(ooa_motion, iamf_position))
                    return OOA_ABI_MISMATCH;
                IamfPositionRamp ramp;
                if (auto st = iamf_position(m.iamf_position, m.begin_sample, m.end_sample, ramp); st != OOA_OK)
                    return st;
                motion = ramp;
            } else if (m.kind == OOA_ADM_CARTESIAN) {
                // BS.2127 processes these parameters for Cartesian blocks in the
                // allocentric panner, which this renderer does not have.
                if (parameterised)
                    return OOA_UNSUPPORTED;
                motion = AdmCartesianRamp{m.begin_sample,
                                          m.end_sample,
                                          {a.position.x, a.position.y, a.position.z, a.gain, extent(m.first_extent),
                                           m.first_diffuse},
                                          {b.position.x, b.position.y, b.position.z, b.gain, extent(m.last_extent),
                                           m.last_diffuse},
                                          sample_fraction(m.begin_fraction),
                                          sample_fraction(m.end_fraction)};
            } else
                return OOA_UNSUPPORTED;
            if (initial)
                object.initial = motion;
            else
                object.updates.push_back(motion);
            initial = false;
            return OOA_OK;
        });
        if (status != OOA_OK)
            return status;
        if (auto st = iamf_gains(input.iamf_gains, object.iamf_gains); st != OOA_OK)
            return st;
        el.content = std::move(object);
    } else if (input.kind == OOA_ADM_DIRECT_SPEAKER) {
        AdmDirectSpeaker speaker;
        auto status = make_adm_direct_speaker(input, speaker);
        if (status != OOA_OK)
            return status;
        el.content = std::move(speaker);
    } else if (input.kind == OOA_HOA) {
        if (input.struct_size < OOA_END_FIELD(ooa_element_desc, hoa_normalization))
            return OOA_ABI_MISMATCH;
        if (input.speakers.count || input.motions.count || input.surround_side_pair || input.reserved_hoa ||
            input.hoa_components.count != input.signal_count || input.hoa_normalization > OOA_HOA_FUMA)
            return OOA_INVALID_ARGUMENT;
        HoaScene hoa;
        hoa.normalization = input.hoa_normalization == OOA_HOA_N3D    ? HoaNormalization::n3d
                            : input.hoa_normalization == OOA_HOA_SN3D ? HoaNormalization::sn3d
                                                                      : HoaNormalization::fuma;
        uint32_t index = 0;
        auto status = each<ooa_hoa_component>(
            input.hoa_components, OOA_END_FIELD(ooa_hoa_component, degree), [&](const auto& c) -> ooa_status {
                if (c.reserved)
                    return OOA_INVALID_ARGUMENT;
                hoa.components.push_back({SignalId(input.signal_ids[index++]), c.order, c.degree});
                return OOA_OK;
            });
        if (status != OOA_OK)
            return status;
        if (auto st = iamf_gains(input.iamf_gains, hoa.iamf_gains); st != OOA_OK)
            return st;
        el.content = std::move(hoa);
    } else
        return OOA_UNSUPPORTED;
    data.elements.push_back(std::move(el));
    return OOA_OK;
}

ooa_endpoint endpoint(const ObjectState& s) { return {{s.position.x, s.position.y, s.position.z}, s.gain}; }
ooa_endpoint endpoint(const AdmPolarState& s) { return {{s.azimuth, s.elevation, s.distance}, s.gain}; }
ooa_endpoint endpoint(const AdmCartesianState& s) { return {{s.x, s.y, s.z}, s.gain}; }
uint32_t motion_kind(const PhysicalRamp&) { return OOA_PHYSICAL_LINEAR; }
uint32_t motion_kind(const AdmPolarRamp&) { return OOA_ADM_POLAR; }
uint32_t motion_kind(const AdmCartesianRamp&) { return OOA_ADM_CARTESIAN; }
uint32_t motion_kind(const IamfPositionRamp&) { return OOA_IAMF_MOTION; }
ooa_iamf_curve curve_view(const IamfCurve& c) {
    return {uint32_t(c.shape), 0, c.start, c.end, c.control, c.control_sample};
}

void scene_views(ooa_frame& f) {
    for (const auto& p : f.scene->data().planes) {
        ooa_signal_view v{};
        v.signal_id = uint64_t(p.id);
        v.samples = p.samples.data();
        v.sample_count = p.samples.size();
        v.sample_stride = 1;
        f.signals.push_back(v);
    }
    for (const auto& el : f.scene->data().elements) {
        auto& out = f.elements.emplace_back();
        out.view.element_id = uint64_t(el.id);
        const auto gains = [&](const std::vector<IamfGainTrack>& tracks) {
            for (const auto& track : tracks) {
                auto& subblocks = out.gain_subblocks.emplace_back();
                for (const auto& s : track)
                    subblocks.push_back({sizeof(ooa_iamf_gain_subblock), 0, s.begin_sample, s.end_sample,
                                         curve_view(s.gain_db)});
            }
        };
        if (auto* bed = std::get_if<DirectSpeakers>(&el.content)) {
            out.view.kind = OOA_DIRECT_SPEAKERS;
            gains(bed->iamf_gains);
            out.view.surround_side_pair = bed->surround_reference == SurroundReference::side_pair;
            for (auto id : bed->signals)
                out.signals.push_back(uint64_t(id));
            for (const auto& s : bed->layout)
                out.speakers.push_back(speaker(s));
        } else if (auto* direct = std::get_if<AdmDirectSpeaker>(&el.content)) {
            out.view.kind = OOA_ADM_DIRECT_SPEAKER;
            out.signals.push_back(uint64_t(direct->signal));
            for (const auto& label : direct->speaker_labels)
                out.adm_labels.push_back(label.c_str());
        } else if (auto* hoa = std::get_if<HoaScene>(&el.content)) {
            out.view.kind = OOA_HOA;
            gains(hoa->iamf_gains);
            out.view.hoa_normalization = hoa->normalization == HoaNormalization::n3d    ? OOA_HOA_N3D
                                         : hoa->normalization == HoaNormalization::sn3d ? OOA_HOA_SN3D
                                                                                        : OOA_HOA_FUMA;
            for (const auto& c : hoa->components) {
                out.signals.push_back(uint64_t(c.signal));
                out.hoa_components.push_back({sizeof(ooa_hoa_component), c.order, c.degree, 0});
            }
        } else {
            const auto& obj = std::get<MonoObject>(el.content);
            out.view.kind = OOA_OBJECT;
            out.signals.push_back(uint64_t(obj.signal));
            gains(obj.iamf_gains);
            const auto add = [&](const ObjectMotion& m, uint32_t activation) {
                auto& host_update = f.updates.emplace_back();
                auto& update = host_update.view;
                update.element_id = out.view.element_id;
                update.activation = activation;
                update.absolute_time_known = 1;
                std::visit(
                    [&](const auto& ramp) {
                        using Ramp = std::decay_t<decltype(ramp)>;
                        update.kind = motion_kind(ramp);
                        update.begin_sample = ramp.begin_sample;
                        update.end_sample = ramp.end_sample;
                        if constexpr (std::is_same_v<Ramp, IamfPositionRamp>) {
                            ooa_iamf_position p{sizeof(ooa_iamf_position),
                                                ramp.coordinates == IamfCoordinates::polar ? uint32_t(OOA_IAMF_POLAR)
                                                                                           : uint32_t(OOA_IAMF_CARTESIAN),
                                                {}};
                            for (int c = 0; c < 3; ++c)
                                p.values[c] = curve_view(ramp.values[c]);
                            host_update.iamf_position = p;
                            const auto& v = ramp.values;
                            update.first = {{v[0].start, v[1].start, v[2].start}, 1.0};
                            update.last = {{v[0].end, v[1].end, v[2].end}, 1.0};
                        } else {
                            if constexpr (!std::is_same_v<Ramp, PhysicalRamp>) {
                                update.begin_fraction = {ramp.begin_fraction.numerator,
                                                         ramp.begin_fraction.denominator};
                                update.end_fraction = {ramp.end_fraction.numerator, ramp.end_fraction.denominator};
                                const auto& a = ramp.first.extent;
                                const auto& b = ramp.last.extent;
                                update.first_extent = {a.width, a.height, a.depth};
                                update.last_extent = {b.width, b.height, b.depth};
                                update.first_diffuse = ramp.first.diffuse;
                                update.last_diffuse = ramp.last.diffuse;
                            }
                            if constexpr (std::is_same_v<Ramp, AdmPolarRamp>) {
                                host_update.first_zones = zone_views(ramp.first);
                                host_update.last_zones = zone_views(ramp.last);
                                host_update.first_screen = screen_view(ramp.first);
                                host_update.last_screen = screen_view(ramp.last);
                                host_update.first_params = object_params(ramp.first, host_update.first_zones,
                                                                         host_update.first_screen.get());
                                host_update.last_params = object_params(ramp.last, host_update.last_zones,
                                                                        host_update.last_screen.get());
                            }
                            update.first = endpoint(ramp.first);
                            update.last = endpoint(ramp.last);
                        }
                    },
                    m);
            };
            add(obj.initial, OOA_INITIAL);
            for (const auto& m : obj.updates)
                add(m, OOA_UPDATE);
        }
    }
}
} // namespace

void fill_info(ooa_frame_info& out, const FrameInfo& info) {
    out.epoch = info.epoch;
    out.sample_rate = info.sample_rate;
    out.sample_count = info.sample_count;
    out.start_sample = info.start_sample;
    out.codec_valid = {info.codec_valid.begin.has_value(), info.codec_valid.end.has_value(),
                       info.codec_valid.begin.value_or(0), info.codec_valid.end.value_or(0)};
}

void build_native_views(ooa_frame&);
void build_views(ooa_frame& frame) {
    for (const auto& b : frame.scene->data().blobs) {
        frame.blobs.push_back({0, 0, 0, b.format_namespace.c_str(), b.version, b.payload_id, b.access_unit,
                               b.source_byte_offset, b.source_bit_offset, b.bit_count, b.bytes.data(),
                               b.bytes.size(), b.word_swapped});
    }
#ifdef OOA_HAVE_BINDING
    if (frame.bound)
        build_native_views(frame);
    else
#endif
        scene_views(frame);
    for (auto& e : frame.elements) {
        e.view.signal_ids = e.signals.data();
        e.view.signal_count = e.signals.size();
        e.view.speakers = array(e.speakers);
        e.gain_tracks.clear();
        for (const auto& subblocks : e.gain_subblocks)
            e.gain_tracks.push_back({sizeof(ooa_iamf_gain_track), 0, array(subblocks)});
        e.view.iamf_gains = array(e.gain_tracks);
        e.view.hoa_components = array(e.hoa_components);
    }
    if (!frame.bound)
        std::stable_sort(frame.updates.begin(), frame.updates.end(), [](const auto& lhs, const auto& rhs) {
            // Known absolute times precede unrepresentable inspect times.
            if (lhs.view.absolute_time_known != rhs.view.absolute_time_known)
                return lhs.view.absolute_time_known > rhs.view.absolute_time_known;
            return lhs.view.begin_sample < rhs.view.begin_sample;
        });
    for (auto& u : frame.updates) {
        if (u.view.kind == OOA_OAMD_NATIVE) {
            u.view.native_state = &u.native;
            if (frame.bound)
                u.view.effective_state = &u.effective;
        }
    }
    frame.info.signal_count = frame.signals.size();
    frame.info.element_count = frame.elements.size();
    frame.info.update_count = frame.updates.size();
    frame.info.blob_count = frame.blobs.size();
    frame.info.source_count = frame.sources.size();
    frame.info.control_count = frame.controls.size();
    frame.info.gain_count = frame.gains.size();
}

ooa_status OOA_CALL frame_create(const ooa_frame_desc* desc, ooa_frame** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    return guarded([&]() -> ooa_status {
        ooa_frame_desc d{};
        auto status = input(desc, d, OOA_END_FIELD(ooa_frame_desc, planes));
        if (status != OOA_OK)
            return status;
        if (d.required_flags)
            return OOA_UNSUPPORTED;
        if (d.codec_valid.begin_known > 1 || d.codec_valid.end_known > 1)
            return OOA_INVALID_ARGUMENT;
        SceneFrameData data;
        data.info = {d.epoch, d.sample_rate, d.start_sample, d.sample_count, {}};
        if (d.codec_valid.begin_known)
            data.info.codec_valid.begin = d.codec_valid.begin;
        if (d.codec_valid.end_known)
            data.info.codec_valid.end = d.codec_valid.end;
        status = each<ooa_plane_desc>(
            d.planes, OOA_END_FIELD(ooa_plane_desc, samples), [&](const auto& p) -> ooa_status {
                const uint32_t stride =
                    p.struct_size < OOA_END_FIELD(ooa_plane_desc, sample_stride) ? 1 : p.sample_stride;
                if (!p.samples || !stride ||
                    d.sample_count > std::numeric_limits<ptrdiff_t>::max() / sizeof(float) / stride)
                    return OOA_INVALID_ARGUMENT;
                SignalPlane plane{SignalId(p.signal_id)};
                plane.samples.reserve(d.sample_count);
                for (uint32_t i = 0; i < d.sample_count; ++i)
                    plane.samples.push_back(p.samples[size_t(i) * stride]);
                data.planes.push_back(std::move(plane));
                return OOA_OK;
            });
        if (status != OOA_OK)
            return status;
        status = each<ooa_element_desc>(d.elements, OOA_END_FIELD(ooa_element_desc, signal_count),
                                        [&](const auto& el) { return make_element(el, data); });
        if (status != OOA_OK)
            return status;
        auto result = SceneFrame::create(data);
        if (!result)
            return OOA_INVALID_ARGUMENT;
        auto frame = std::make_unique<ooa_frame>();
        frame->scene = std::move(result.frame);
        fill_info(frame->info, data.info);
        build_views(*frame);
        *out = frame.release();
        return OOA_OK;
    });
}
void OOA_CALL frame_retain(const ooa_frame* f) noexcept {
    if (f)
        f->refs.fetch_add(1, std::memory_order_relaxed);
}
void OOA_CALL frame_release(const ooa_frame* f) noexcept {
    if (f && f->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete f;
}
ooa_status OOA_CALL frame_info(const ooa_frame* f, ooa_frame_info* out) noexcept {
    return f ? output(out, f->info) : OOA_INVALID_ARGUMENT;
}
ooa_status OOA_CALL frame_signal(const ooa_frame* f, uint32_t i, ooa_signal_view* out) noexcept {
    return f && i < f->signals.size() ? output(out, f->signals[i]) : OOA_INVALID_ARGUMENT;
}
ooa_status OOA_CALL frame_element(const ooa_frame* f, uint32_t i, ooa_element_view* out) noexcept {
    if (!f || i >= f->elements.size())
        return OOA_INVALID_ARGUMENT;
    // A view without the gains would describe a gained object as unity, and
    // one without the HOA components an HOA element as plain signals.
    const auto& view = f->elements[i].view;
    if (out && view.iamf_gains.count && out->struct_size < OOA_END_FIELD(ooa_element_view, iamf_gains))
        return OOA_ABI_MISMATCH;
    if (out && view.kind == OOA_HOA && out->struct_size < OOA_END_FIELD(ooa_element_view, hoa_normalization))
        return OOA_ABI_MISMATCH;
    return output(out, view);
}
ooa_status OOA_CALL frame_update(const ooa_frame* f, uint32_t i, ooa_update_view* out) noexcept {
    if (!f || i >= f->updates.size())
        return OOA_INVALID_ARGUMENT;
    const auto& update = f->updates[i];
    auto view = update.view;
    // A view that cannot carry the sizes would describe an extended source as a
    // point, and one without the parameter pointers a processed source as plain.
    if (out && (sized(view.first_extent) || sized(view.last_extent)) &&
        out->struct_size < OOA_END_FIELD(ooa_update_view, last_extent))
        return OOA_ABI_MISMATCH;
    if (out && (update.first_params || update.last_params) &&
        out->struct_size < OOA_END_FIELD(ooa_update_view, last_params))
        return OOA_ABI_MISMATCH;
    if (out && (view.first_diffuse != 0 || view.last_diffuse != 0) &&
        out->struct_size < OOA_END_FIELD(ooa_update_view, last_diffuse))
        return OOA_ABI_MISMATCH;
    if (out && update.iamf_position && out->struct_size < OOA_END_FIELD(ooa_update_view, iamf_position))
        return OOA_ABI_MISMATCH;
    view.first_params = update.first_params ? &*update.first_params : nullptr;
    view.last_params = update.last_params ? &*update.last_params : nullptr;
    view.iamf_position = update.iamf_position ? &*update.iamf_position : nullptr;
    return output(out, view);
}
ooa_status OOA_CALL frame_blob(const ooa_frame* f, uint32_t i, ooa_blob_view* out) noexcept {
    return f && i < f->blobs.size() ? output(out, f->blobs[i]) : OOA_INVALID_ARGUMENT;
}
ooa_status OOA_CALL frame_gain(const ooa_frame* f, uint32_t i, ooa_gain_view* out) noexcept {
    return f && i < f->gains.size() ? output(out, f->gains[i]) : OOA_INVALID_ARGUMENT;
}
ooa_status OOA_CALL frame_control(const ooa_frame* f, uint32_t i, ooa_control_view* out) noexcept {
    return f && i < f->controls.size() ? output(out, f->controls[i].view) : OOA_INVALID_ARGUMENT;
}
ooa_status OOA_CALL frame_issue(const ooa_frame* f, uint32_t source, uint32_t i, ooa_issue_view* out) noexcept {
    if (!f || source >= f->sources.size())
        return OOA_INVALID_ARGUMENT;
    const auto& issues = f->sources[source].native->issues;
    if (i >= issues.size())
        return OOA_INVALID_ARGUMENT;
    return output(out, ooa_issue_view{0, 0, 0, uint32_t(issues[i].issue), issues[i].bit});
}
ooa_status OOA_CALL frame_source(const ooa_frame* f, uint32_t i, ooa_source_view* out) noexcept {
    if (!f || i >= f->sources.size())
        return OOA_INVALID_ARGUMENT;
    const auto& s = f->sources[i];
    const auto& p = s.native->program;
    ooa_source_view view{0,
                         0,
                         0,
                         s.origin.access_unit,
                         s.origin.source_byte_offset,
                         s.origin.source_bit_offset,
                         s.applies_at.value_or(0),
                         s.coverage_end.value_or(0),
                         s.coverage_end.has_value(),
                         s.origin.word_swapped,
                         f->bound && s.binding == f->bound->audio_owner.get(),
                         f->bound && std::ranges::find(f->bound->payloads, s.binding,
                                                       &std::shared_ptr<const JocBindingMetadata>::get) !=
                                         f->bound->payloads.end(),
                         f->bound && s.binding == f->bound->prior_unknown_coverage.get(),
                         p.object_count,
                         p.dynamic_count,
                         p.distribute_bed_channels,
                         s.native->alternate_ids_present,
                         s.native->payload.data(),
                         s.native->payload.size(),
                         uint32_t(s.native->issues.size()),
                         s.applies_at.has_value()};
    const auto& c = s.origin.oamd_config;
    view.sample_offset_known = c.sample_offset.has_value();
    view.sample_offset = c.sample_offset.value_or(0);
    view.duration_known = c.duration.has_value();
    view.duration = c.duration.value_or(0);
    view.group_id_known = c.group_id.has_value();
    view.group_id = c.group_id.value_or(0);
    view.codec_data_known = c.codec_data.has_value();
    view.codec_data = c.codec_data.value_or(0);
    view.discard_unknown = c.discard_unknown;
    view.frame_aligned_known = c.frame_aligned.has_value();
    view.frame_aligned = c.frame_aligned.value_or(false);
    view.create_duplicate = c.create_duplicate;
    view.remove_duplicate = c.remove_duplicate;
    view.priority_known = c.priority.has_value();
    view.priority = c.priority.value_or(0);
    view.proc_allowed_known = c.proc_allowed.has_value();
    view.proc_allowed = c.proc_allowed.value_or(0);
    view.content_description = p.content_description;
    view.dynamic_only = p.dynamic_only;
    view.lfe_present = p.lfe_present;
    view.isf_format_known = p.isf_format.has_value();
    view.isf_format = p.isf_format.value_or(0);
    view.reserved_bit_offset = p.reserved_data.offset;
    view.reserved_bit_count = p.reserved_data.bit_count;
    return output(out, view);
}
} // namespace host
