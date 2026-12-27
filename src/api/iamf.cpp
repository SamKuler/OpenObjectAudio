// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_IAMF
struct ooa_iamf_reader {
    ooa_iamf_reader(ooa::IamfReaderConfig config, ooa::IamfPlayback playback)
        : reader(std::make_unique<ooa::IamfReader>(config, playback)), epoch(config.epoch) {}
    std::unique_ptr<ooa::IamfReader> reader;
    uint64_t epoch;
    std::shared_ptr<const std::vector<ooa::IamfElementInfo>> elements;
    ooa_diagnostic diagnostic{};
    bool ended{}, failed{};
};
#endif

namespace host {
#ifdef OOA_HAVE_IAMF
namespace {
ooa_status status(ooa::IamfStatus s) {
    using enum ooa::IamfStatus;
    switch (s) {
    case ok:
        return OOA_OK;
    case need_input:
        return OOA_NEED_INPUT;
    case end_of_stream:
        return OOA_END;
    case invalid_data:
        return OOA_CORRUPT;
    case unsupported:
        return OOA_UNSUPPORTED;
    case resource_limit:
        return OOA_LIMIT_EXCEEDED;
    case invalid_state:
        return OOA_INVALID_STATE;
    case not_found:
        return OOA_NOT_FOUND;
    }
    return OOA_DEPENDENCY_ERROR;
}
ooa_status new_reader(const ooa_iamf_config* config, std::unique_ptr<ooa_iamf_reader>& out) {
    ooa_iamf_config in{};
    auto s = input(config, in, sizeof(uint32_t));
    if (s != OOA_OK)
        return s;
    if (in.required_flags & ~OOA_IAMF_HEADPHONE_LAYERS)
        return OOA_UNSUPPORTED;
    const bool headphones = in.required_flags & OOA_IAMF_HEADPHONE_LAYERS;
    if (in.presentation_id_known > 1)
        return OOA_INVALID_ARGUMENT;
    if (in.presentation_id_known && in.struct_size < OOA_END_FIELD(ooa_iamf_config, presentation_id))
        return OOA_ABI_MISMATCH;
    if (in.playback_sound_system_known > 1 || (headphones && in.playback_sound_system_known))
        return OOA_INVALID_ARGUMENT;
    if (in.playback_sound_system_known && in.struct_size < OOA_END_FIELD(ooa_iamf_config, playback_sound_system))
        return OOA_ABI_MISMATCH;
    ooa::IamfReaderConfig native;
    if (in.presentation_id_known)
        native.mix_presentation_id = in.presentation_id;
    if (in.playback_sound_system_known)
        native.playback_sound_system = in.playback_sound_system;
    native.epoch = in.epoch;
    native.start_sample = in.start_sample;
    const auto playback = headphones ? ooa::IamfPlayback::headphones : ooa::IamfPlayback::speakers;
    out = std::make_unique<ooa_iamf_reader>(native, playback);
    return OOA_OK;
}
template <class F> ooa_status advance(ooa_iamf_reader* r, F op) {
    if (!r)
        return OOA_INVALID_ARGUMENT;
    if (r->ended || r->failed)
        return OOA_INVALID_STATE;
    const auto s = guarded([&]() { return status(op()); });
    if (s < 0) {
        r->failed = true;
        const auto& d = r->reader->diagnostic();
        auto& out = r->diagnostic;
        out.epoch = r->epoch;
        out.status = s;
        if (d.status == ooa::IamfStatus::ok) {
            out.stage = OOA_STAGE_HOST_DELIVERY;
            out.message = "IAMF reader operation failed";
        } else {
            constexpr uint32_t stages[]{OOA_STAGE_IAMF_OBU, OOA_STAGE_IAMF_CODEC, OOA_STAGE_IAMF_ELEMENT,
                                        OOA_STAGE_IAMF_BINDING};
            out.stage = stages[static_cast<unsigned>(d.stage)];
            out.byte_known = 1;
            out.source_byte_offset = d.byte_offset;
            out.element_known = d.element_id.has_value();
            out.element_index = d.element_id.value_or(0);
            out.detail = d.decoder_error;
            out.backend_known = 1;
            out.backend_stage = static_cast<uint32_t>(d.stage);
            out.backend_status = static_cast<uint32_t>(d.status);
            out.backend_detail = d.decoder_error;
            out.message = d.message.c_str();
        }
    }
    return s;
}
const ooa::IamfParameter* parameter(const ooa::IamfFrame& frame, uint32_t scope, uint32_t owner) {
    if (scope == OOA_IAMF_OUTPUT_GAIN)
        return owner < frame.output_mix_gains.size() ? &frame.output_mix_gains[owner] : nullptr;
    if (owner >= frame.elements.size())
        return nullptr;
    const auto& element = frame.elements[owner];
    if (scope == OOA_IAMF_ELEMENT_GAIN)
        return &element.mix_gain;
    if (scope == OOA_IAMF_POSITION && element.position)
        return &*element.position;
    return nullptr;
}
} // namespace
#endif

ooa_status OOA_CALL iamf_presentations(const ooa_probe_input* probe, uint32_t* ids, uint32_t capacity,
                                       uint32_t* count) noexcept {
    if (!count)
        return OOA_INVALID_ARGUMENT;
    *count = 0;
#ifdef OOA_HAVE_IAMF
    return guarded([&]() -> ooa_status {
        ooa_probe_input in{};
        auto s = input(probe, in, OOA_END_FIELD(ooa_probe_input, byte_count));
        if (s != OOA_OK)
            return s;
        if (in.required_flags || in.reserved)
            return OOA_UNSUPPORTED;
        if (in.at_end > 1 || (in.byte_count && !in.bytes) || (capacity && !ids))
            return OOA_INVALID_ARGUMENT;
        if (in.byte_count > PTRDIFF_MAX)
            return OOA_LIMIT_EXCEEDED;
        ooa::IamfDescriptors result;
        ooa::IamfDiagnostic diagnostic;
        s = status(ooa::describe_iamf({in.bytes, static_cast<size_t>(in.byte_count)}, in.at_end, result,
                                      diagnostic));
        if (s != OOA_OK)
            return s;
        if (result.presentations.size() > UINT32_MAX)
            return OOA_LIMIT_EXCEEDED;
        *count = static_cast<uint32_t>(result.presentations.size());
        if (capacity < *count)
            return OOA_BUFFER_TOO_SMALL;
        std::transform(result.presentations.begin(), result.presentations.end(), ids,
                       [](const auto& p) { return p.id; });
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_reader_create(const ooa_iamf_config* config, ooa_iamf_reader** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_IAMF
    return guarded([&]() -> ooa_status {
        std::unique_ptr<ooa_iamf_reader> r;
        auto s = new_reader(config, r);
        *out = r.release();
        return s;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
void OOA_CALL iamf_reader_destroy(ooa_iamf_reader* r) noexcept {
#ifdef OOA_HAVE_IAMF
    delete r;
#endif
}
ooa_status OOA_CALL iamf_reader_push(ooa_iamf_reader* r, const uint8_t* bytes, uint32_t count,
                                     uint32_t* consumed) noexcept {
    if (!consumed)
        return OOA_INVALID_ARGUMENT;
    *consumed = 0;
#ifdef OOA_HAVE_IAMF
    if (!bytes && count)
        return OOA_INVALID_ARGUMENT;
    size_t accepted = 0;
    const auto s = advance(r, [&]() { return r->reader->push_until_frame({bytes, count}, accepted); });
    *consumed = static_cast<uint32_t>(accepted);
    return s == OOA_OK && (!accepted || accepted < count) ? OOA_NEED_OUTPUT : s;
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_reader_finish(ooa_iamf_reader* r) noexcept {
#ifdef OOA_HAVE_IAMF
    auto s = advance(r, [&]() { return r->reader->finish(); });
    if (s == OOA_OK || s == OOA_END)
        r->ended = true;
    return s;
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_reader_reset(ooa_iamf_reader* r, const ooa_iamf_config* config) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!r)
        return OOA_INVALID_ARGUMENT;
    return guarded([&]() -> ooa_status {
        std::unique_ptr<ooa_iamf_reader> next;
        auto s = new_reader(config, next);
        if (s == OOA_OK)
            *r = std::move(*next);
        return s;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_reader_diagnostic(const ooa_iamf_reader* r, ooa_diagnostic* out) noexcept {
#ifdef OOA_HAVE_IAMF
    return r ? output(out, r->diagnostic) : OOA_INVALID_ARGUMENT;
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_reader_receive(ooa_iamf_reader* r, ooa_frame** out) noexcept {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_IAMF
    if (!r)
        return OOA_INVALID_ARGUMENT;
    if (r->failed)
        return OOA_INVALID_STATE;
    const auto s = guarded([&]() -> ooa_status {
        auto native = r->reader->pop();
        if (!native)
            return r->ended ? OOA_END : OOA_NEED_INPUT;
        if (!r->elements)
            r->elements = std::make_shared<const std::vector<ooa::IamfElementInfo>>(r->reader->elements());
        auto f = std::make_unique<ooa_frame>();
        f->iamf = std::move(native);
        f->iamf_elements = r->elements;
        const auto& data = *f->iamf;
        f->scene = data.scene;
        fill_info(f->info, data.info);
        f->info.profile = OOA_IAMF_PROFILE;
        f->info.presentation_id = *r->reader->mix_presentation_id();
        f->info.access_unit = data.unit;
        f->info.source_byte_offset = data.source_byte_offset;
        f->info.source_known = 1;
        f->info.scene_bound = !!f->scene;
        f->info.base_decoded = 1;
        if (f->scene) {
            build_views(*f);
        } else {
            for (const auto& e : data.elements)
                for (const auto& p : e.planes)
                    f->signals.push_back(
                        {0, 0, 0, uint64_t(p.id), p.samples.data(), uint32_t(p.samples.size()), 1});
            f->info.signal_count = uint32_t(f->signals.size());
        }
        *out = f.release();
        return OOA_OK;
    });
    if (s < 0) {
        r->failed = true;
        r->diagnostic.status = s;
        r->diagnostic.stage = OOA_STAGE_HOST_DELIVERY;
        r->diagnostic.epoch = r->epoch;
        r->diagnostic.message = "IAMF frame delivery failed";
    }
    return s;
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_frame(const ooa_frame* f, ooa_iamf_frame_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!f)
        return OOA_INVALID_ARGUMENT;
    if (!f->iamf)
        return OOA_UNSUPPORTED;
    const auto& native = *f->iamf;
    const auto& d = native.binding_error;
    return output(out, ooa_iamf_frame_view{0, 0, 0, uint32_t(native.elements.size()),
                                           uint32_t(native.output_mix_gains.size()),
                                           d ? status(d->status) : OOA_OK, d ? d->message.c_str() : nullptr});
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_element(const ooa_frame* f, uint32_t index, ooa_iamf_element_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!f)
        return OOA_INVALID_ARGUMENT;
    if (!f->iamf)
        return OOA_UNSUPPORTED;
    const auto& elements = f->iamf->elements;
    if (index >= elements.size())
        return OOA_INVALID_ARGUMENT;
    const auto& e = elements[index];
    const auto desc = std::ranges::find(*f->iamf_elements, e.element_id, &ooa::IamfElementInfo::id);
    if (desc == f->iamf_elements->end())
        return OOA_BINDING_UNRESOLVED;
    uint32_t first = 0;
    for (uint32_t i = 0; i < index; ++i)
        first += uint32_t(elements[i].planes.size());
    return output(out,
                  ooa_iamf_element_view{0, 0, 0, e.element_id, uint32_t(desc->type), desc->sub_mix, first,
                                        uint32_t(e.planes.size()), desc->loudspeaker_layout.has_value(),
                                        desc->loudspeaker_layout.value_or(0), desc->headphones_rendering_mode,
                                        desc->binaural_filter_profile, e.position.has_value(),
                                        desc->gain_offset_db.has_value(), desc->gain_offset_db.value_or(0)});
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_parameter(const ooa_frame* f, uint32_t scope, uint32_t owner,
                                   ooa_iamf_parameter_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!f)
        return OOA_INVALID_ARGUMENT;
    if (!f->iamf)
        return OOA_UNSUPPORTED;
    const auto* p = parameter(*f->iamf, scope, owner);
    if (!p)
        return OOA_INVALID_ARGUMENT;
    return output(out, ooa_iamf_parameter_view{0, 0, 0, p->id, p->rate, uint32_t(p->type), p->defaulted,
                                               uint32_t(p->subblocks.size())});
#else
    return OOA_UNSUPPORTED;
#endif
}
ooa_status OOA_CALL iamf_subblock(const ooa_frame* f, uint32_t scope, uint32_t owner, uint32_t index,
                                  ooa_iamf_subblock_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!f)
        return OOA_INVALID_ARGUMENT;
    if (!f->iamf)
        return OOA_UNSUPPORTED;
    const auto* p = parameter(*f->iamf, scope, owner);
    if (!p || index >= p->subblocks.size())
        return OOA_INVALID_ARGUMENT;
    const auto& b = p->subblocks[index];
    ooa_iamf_subblock_view result{0,
                                  0,
                                  0,
                                  b.begin_sample,
                                  b.end_sample,
                                  b.block_start_sample,
                                  b.begin_tick,
                                  b.duration_ticks,
                                  uint32_t(b.animation),
                                  b.count};
    for (size_t k = 0; k < b.count; ++k)
        for (size_t c = 0; c < 3; ++c) {
            const auto& v = b.values[k][c];
            result.values[k][c] = {v.start, v.end, v.control, v.control_relative_time};
            result.control_samples[k][c] = v.control_sample;
        }
    return output(out, result);
#else
    return OOA_UNSUPPORTED;
#endif
}
} // namespace host
