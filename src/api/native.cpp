// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include "../renderers/oamd_gains.hpp"
#ifdef OOA_ISF_HEADER
#include OOA_ISF_HEADER
#endif

namespace host {
using namespace ooa;
ooa_slot slot_identity(const OamdSlot& slot) {
    ooa_slot out{};
    if (auto* bed = std::get_if<OamdBedSlot>(&slot)) {
        out.kind = OOA_OAMD_BED;
        out.bed_instance = bed->instance;
        out.bed_role = uint32_t(bed->speaker);
    } else if (auto* isf = std::get_if<OamdIsfSlot>(&slot)) {
        out.kind = OOA_OAMD_ISF;
        out.isf_format = isf->format;
        out.isf_number = isf->number;
        out.isf_ring = uint32_t(isf->ring);
    } else {
        out.kind = OOA_OAMD_DYNAMIC;
        out.dynamic_ordinal = std::get<OamdDynamicSlot>(slot).ordinal;
    }
    return out;
}

ooa_status OOA_CALL ac4_slot_gains(uint32_t layout, const ooa_slot* slots, uint32_t signal_count,
                                   uint32_t signal_index, double* gains, uint32_t channels) noexcept {
    std::array<OamdSlot, 18> native; // Up to 17 full-band outputs plus a separate LFE.
    if (!slots || !gains || signal_count > native.size() || signal_index >= signal_count || !channels)
        return OOA_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < signal_count; ++i) {
        const auto& slot = slots[i];
        if (slot.kind == OOA_OAMD_BED) {
            if (slot.bed_role > OOA_BED_LFE2) return OOA_INVALID_ARGUMENT;
            native[i] = OamdBedSlot{slot.bed_instance, OamdSpeaker(slot.bed_role)};
        } else if (slot.kind == OOA_OAMD_ISF) {
            const OamdIsfSlot isf{slot.isf_format, OamdRing(slot.isf_ring), slot.isf_number};
            if (!oamd_render::isf_row_index(isf)) return OOA_INVALID_ARGUMENT;
            native[i] = isf;
        } else if (slot.kind == OOA_OAMD_DYNAMIC && i != signal_index) {
            native[i] = OamdDynamicSlot{slot.dynamic_ordinal};
        } else {
            return OOA_INVALID_ARGUMENT;
        }
    }
    if (layout == OOA_LAYOUT_CUSTOM || layout == OOA_BINAURAL) return OOA_UNSUPPORTED;
    return guarded([&]() -> ooa_status {
        ooa_render_config config{};
        config.layout = layout;
        SpeakerLayout speakers;
        if (render_target(config, speakers) != OOA_OK || speakers.size() != channels)
            return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_OAMD_RENDERER
        auto target = oamd_render::qualify(std::move(speakers));
        if (!target) return OOA_UNSUPPORTED;
        const auto& slot = native[signal_index];
        if (const auto* bed = std::get_if<OamdBedSlot>(&slot)) {
            const auto row = oamd_render::bed_gains(*target, *bed, std::span(native).first(signal_count));
            std::ranges::copy(row, gains);
            return OOA_OK;
        }
#ifdef OOA_ISF_HEADER
        if (oamd_render::prepare_isf(*target, etsi_ts103190::isf_matrices) != OamdRenderError::none)
            return OOA_UNSUPPORTED;
        if (const auto* row = oamd_render::isf_row(target->isf, std::get<OamdIsfSlot>(slot))) {
            std::ranges::copy(*row, gains);
            return OOA_OK;
        }
#endif
#endif
        return OOA_UNSUPPORTED;
    });
}

#ifdef OOA_HAVE_BINDING
namespace {
template <class T> ooa_value value(const OamdValue<T>& item) {
    return {item.value.has_value(), uint32_t(item.origin), double(item.value.value_or(T{}))};
}
ooa_value scalar(std::optional<double> v, uint32_t origin = OOA_SIGNALLED) {
    return {v.has_value(), origin, v.value_or(0)};
}
template <class T> void axes(int32_t (&out)[3], const T& data) { std::copy(data.begin(), data.end(), out); }
ooa_oamd_state state(const OamdObjectState& s) {
    ooa_oamd_state out{};
    out.active = s.active;
    out.basic_mode = uint32_t(s.basic_mode);
    out.render_mode = uint32_t(s.render_mode);
    out.basic_mask_known = s.basic_mask.has_value();
    out.basic_mask = s.basic_mask.value_or(0);
    out.render_mask_known = s.render_mask.has_value();
    out.render_mask = s.render_mask.value_or(0);
    out.gain_previous_object = s.gain_from_previous_object;
    out.divergence_reused = s.divergence_reused;
    out.gain_db = value(s.gain_db);
    out.priority = value(s.priority);
    out.divergence = value(s.divergence);
    out.snap = value(s.snap);
    out.temporal_candidate_known = s.divergence_temporal_candidate.has_value();
    if (s.divergence_temporal_candidate)
        out.divergence_temporal = value(*s.divergence_temporal_candidate);
    out.position_origin = uint32_t(s.position.origin);
    if (const auto& pos = s.position.value) {
        out.position_known = 1;
        out.position = {pos->coordinates[0], pos->coordinates[1], pos->coordinates[2]};
        out.distance_factor = scalar(pos->distance_factor, out.position_origin);
        out.differential = pos->differential;
        axes(out.coarse, pos->coarse);
    }
    if (const auto& delta = s.position_delta) {
        out.delta_known = 1;
        axes(out.delta, delta->axes);
        out.delta_distance = scalar(delta->distance_factor);
    }
    if (s.precision_fifths) {
        out.precision_known = 1;
        axes(out.precision_fifths, *s.precision_fifths);
    }
    out.base_origin = uint32_t(s.base_without_precision.origin);
    if (const auto& base = s.base_without_precision.value) {
        out.base_known = 1;
        out.base_differential = base->differential;
        axes(out.base_coarse, base->coarse);
        out.base_distance = scalar(base->distance_factor, out.base_origin);
    }
    out.zones_origin = uint32_t(s.zones.origin);
    if (const auto& zones = s.zones.value) {
        out.zones_known = 1;
        out.horizontal_zone = uint32_t(zones->horizontal);
        out.elevation_zone = zones->elevation;
    }
    out.size_origin = uint32_t(s.size.origin);
    if (const auto& size = s.size.value) {
        out.size_known = 1;
        out.size = {(*size)[0], (*size)[1], (*size)[2]};
    }
    out.screen_origin = uint32_t(s.screen.origin);
    if (const auto& screen = s.screen.value) {
        out.screen_known = 1;
        out.screen_referenced = screen->referenced;
        out.screen_factor = screen->screen_factor;
        out.depth_factor = screen->depth_factor;
    }
    out.additional_bit_offset = s.additional_table_data.offset;
    out.additional_bit_count = s.additional_table_data.bit_count;
    return out;
}

void controls(ooa_frame& f, uint32_t index) {
    const auto& native = *f.sources[index].native;
    for (size_t i = 0; i < native.elements.size(); ++i) {
        const auto& e = native.elements[i];
        auto& control = f.controls.emplace_back();
        auto& v = control.view;
        v.source_index = index;
        v.native_element_index = i;
        v.id = e.id;
        v.alternate_id = e.alternate_id;
        v.discard_unknown = e.discard_unknown;
        v.body_bit_offset = e.body.offset;
        v.body_bit_count = e.body.bit_count;
        if (const auto* trim = std::get_if<OamdTrim>(&e.data)) {
            v.trim_present = 1;
            v.trim_mode = uint32_t(trim->mode);
            v.warp_mode = trim->warp_mode;
            v.trim_reserved = trim->reserved;
            for (const auto& c : trim->configs)
                control.trims.push_back({uint32_t(c.mode), scalar(c.centre_db), scalar(c.surround_db),
                                         scalar(c.height_db), scalar(c.balance_top_bottom),
                                         scalar(c.balance_listener)});
            control.disable.assign(trim->disable_for_object.begin(), trim->disable_for_object.end());
            v.trim_configs = control.trims.data();
            v.trim_count = control.trims.size();
            v.disable_for_object = control.disable.data();
            v.disable_count = control.disable.size();
        }
    }
}
uint32_t source(ooa_frame& f, const std::shared_ptr<const JocBindingMetadata>& s) {
    const auto it = std::ranges::find(f.sources, s.get(), &HostSource::binding);
    if (it != f.sources.end())
        return uint32_t(it - f.sources.begin());
    const auto index = uint32_t(f.sources.size());
    f.sources.push_back(
        {std::shared_ptr<const OamdFrame>(s, &s->native), s.get(), s->origin, s->applies_at, s->coverage_end});
    controls(f, index);
    return index;
}
void add_event(ooa_frame& f, const JocBoundUpdate& e, uint32_t activation) {
    const uint32_t idx = source(f, e.source);
    const auto& native = e.native();
    const auto& effective = e.effective();
    for (size_t i = 0; i < native.objects.size(); ++i) {
        auto& u = f.updates.emplace_back();
        u.view.element_id = uint64_t(e.source->slots.at(i).element);
        u.view.kind = OOA_OAMD_NATIVE;
        u.view.activation = activation;
        u.view.begin_sample = e.start_sample;
        u.view.end_sample = e.end_sample;
        u.view.source_index = idx;
        u.view.absolute_time_known = 1;
        u.view.slot_known = 1;
        u.view.slot = slot_identity(e.source->slots.at(i).slot);
        u.view.native_element_index = e.element_index;
        u.view.native_update_index = e.update_index;
        u.view.slot_index = i;
        u.view.block_offset_factor = native.block_offset_factor;
        u.view.payload_sample_offset = native.start_sample;
        u.view.ramp_samples = native.ramp_samples;
        u.native = state(native.objects[i]);
        u.effective = state(effective.objects.at(i));
    }
}
} // namespace

void inspect_source(ooa_frame& f, const std::shared_ptr<const OamdFrame>& native,
                    const JocBindingOrigin& origin) {
    const auto interval = origin.interval();
    const std::optional<int64_t> onset = interval ? std::optional{interval->applies_at} : std::nullopt;
    f.sources.push_back({native, nullptr, origin, onset, interval ? interval->coverage_end : std::nullopt});
    controls(f, 0);
    for (size_t e = 0; e < native->elements.size(); ++e) {
        const auto* objects = std::get_if<OamdObjects>(&native->elements[e].data);
        if (!objects)
            continue;
        for (size_t j = 0; j < objects->updates.size(); ++j) {
            const auto& event = objects->updates[j];
            for (size_t i = 0; i < event.objects.size(); ++i) {
                auto& update = f.updates.emplace_back();
                auto& u = update.view;
                u.activation = OOA_UNBOUND_UPDATE;
                u.kind = OOA_OAMD_NATIVE;
                u.native_element_index = e;
                u.native_update_index = j;
                u.slot_index = i;
                if (i < native->program.slots.size()) {
                    u.slot_known = 1;
                    u.slot = slot_identity(native->program.slots[i]);
                }
                u.block_offset_factor = event.block_offset_factor;
                u.payload_sample_offset = event.start_sample;
                u.ramp_samples = event.ramp_samples;
                if (onset && *onset <= INT64_MAX - int64_t(event.start_sample) - event.ramp_samples) {
                    u.absolute_time_known = 1;
                    u.begin_sample = *onset + event.start_sample;
                    u.end_sample = u.begin_sample + event.ramp_samples;
                }
                update.native = state(event.objects[i]);
            }
        }
    }
}
void build_native_views(ooa_frame& f) {
    const auto& b = *f.bound;
    source(f, b.audio_owner);
    for (const auto& s : b.payloads)
        source(f, s);
    if (b.prior_unknown_coverage)
        source(f, b.prior_unknown_coverage);
    for (const auto& slot : b.audio_owner->slots) {
        auto samples = b.samples(slot.signal);
        f.signals.push_back({0, 0, 0, uint64_t(slot.signal), samples.data(), uint32_t(samples.size()), 1});
        auto& e = f.elements.emplace_back();
        auto& v = e.view;
        v.element_id = uint64_t(slot.element);
        e.signals.push_back(uint64_t(slot.signal));
        if (auto* bed = std::get_if<OamdBedSlot>(&slot.slot)) {
            v.kind = OOA_OAMD_BED;
            v.bed_instance = bed->instance;
            v.bed_role = uint32_t(bed->speaker);
        } else if (auto* isf = std::get_if<OamdIsfSlot>(&slot.slot)) {
            v.kind = OOA_OAMD_ISF;
            v.isf_ring = uint32_t(isf->ring);
            v.isf_format = isf->format;
            v.isf_number = isf->number;
        } else {
            v.kind = OOA_OAMD_DYNAMIC;
            v.dynamic_ordinal = std::get<OamdDynamicSlot>(slot.slot).ordinal;
        }
        if (auto* row = std::get_if<JocRow>(&slot.source))
            v.joc_row = row->index;
        else
            v.lfe_bypass = 1;
    }
    if (b.previous)
        add_event(f, *b.previous, OOA_PREVIOUS);
    if (b.current)
        add_event(f, *b.current, OOA_INITIAL);
    for (const auto& e : b.updates)
        add_event(f, e, OOA_UPDATE);
}
#endif
} // namespace host
