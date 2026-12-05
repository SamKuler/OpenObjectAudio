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

namespace {
std::optional<double> bound(ooa_adm_optional_double v) {
    return v.present ? std::optional<double>(v.value) : std::nullopt;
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
    if (d.reserved || (d.speaker_label_count && !d.speaker_labels) || d.speaker_label_count > 1024)
        return OOA_INVALID_ARGUMENT;
    out.signal = SignalId(*input.signal_ids);
    out.position = {d.azimuth, d.elevation, d.distance};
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
SampleFraction sample_fraction(ooa_sample_fraction f) {
    return {f.numerator, f.denominator ? f.denominator : 1};
}
ooa_status make_element(const ooa_element_desc& input, SceneFrameData& data) {
    if (!input.signal_count || !input.signal_ids)
        return OOA_INVALID_ARGUMENT;
    SceneElement el{ElementId(input.element_id)};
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
            const auto& a = m.first;
            const auto& b = m.last;
            ObjectMotion motion;
            if (m.kind == OOA_PHYSICAL_LINEAR) {
                if (fractional)
                    return OOA_INVALID_ARGUMENT;
                motion = PhysicalRamp{m.begin_sample,
                                      m.end_sample,
                                      {{a.position.x, a.position.y, a.position.z}, a.gain},
                                      {{b.position.x, b.position.y, b.position.z}, b.gain}};
            } else if (m.kind == OOA_ADM_POLAR) {
                motion = AdmPolarRamp{m.begin_sample,
                                      m.end_sample,
                                      {a.position.x, a.position.y, a.position.z, a.gain},
                                      {b.position.x, b.position.y, b.position.z, b.gain},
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
        el.content = std::move(object);
    } else if (input.kind == OOA_ADM_DIRECT_SPEAKER) {
        AdmDirectSpeaker speaker;
        auto status = make_adm_direct_speaker(input, speaker);
        if (status != OOA_OK)
            return status;
        el.content = std::move(speaker);
    } else
        return OOA_UNSUPPORTED;
    data.elements.push_back(std::move(el));
    return OOA_OK;
}

ooa_endpoint endpoint(const ObjectState& s) { return {{s.position.x, s.position.y, s.position.z}, s.gain}; }
ooa_endpoint endpoint(const AdmPolarState& s) { return {{s.azimuth, s.elevation, s.distance}, s.gain}; }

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
        if (auto* bed = std::get_if<DirectSpeakers>(&el.content)) {
            out.view.kind = OOA_DIRECT_SPEAKERS;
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
        } else {
            const auto& obj = std::get<MonoObject>(el.content);
            out.view.kind = OOA_OBJECT;
            out.signals.push_back(uint64_t(obj.signal));
            const auto add = [&](const ObjectMotion& m, uint32_t activation) {
                auto& update = f.updates.emplace_back().view;
                update.element_id = out.view.element_id;
                update.kind = std::holds_alternative<PhysicalRamp>(m) ? OOA_PHYSICAL_LINEAR : OOA_ADM_POLAR;
                if (const auto* polar = std::get_if<AdmPolarRamp>(&m)) {
                    update.begin_fraction = {polar->begin_fraction.numerator, polar->begin_fraction.denominator};
                    update.end_fraction = {polar->end_fraction.numerator, polar->end_fraction.denominator};
                }
                update.activation = activation;
                update.absolute_time_known = 1;
                std::visit(
                    [&](const auto& ramp) {
                        update.begin_sample = ramp.begin_sample;
                        update.end_sample = ramp.end_sample;
                        update.first = endpoint(ramp.first);
                        update.last = endpoint(ramp.last);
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
    return f && i < f->elements.size() ? output(out, f->elements[i].view) : OOA_INVALID_ARGUMENT;
}
ooa_status OOA_CALL frame_update(const ooa_frame* f, uint32_t i, ooa_update_view* out) noexcept {
    return f && i < f->updates.size() ? output(out, f->updates[i].view) : OOA_INVALID_ARGUMENT;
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
