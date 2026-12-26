// SPDX-License-Identifier: Apache-2.0
// ABI 1.5: the IAMF descriptor catalogue and IAMF tracks of MP4 files for C hosts.
#include "internal.hpp"

#ifdef OOA_HAVE_IAMF
#include <ooa/iamf_mp4.hpp>
#include <ooa/iamf_reader.hpp>
#include <string>

struct ooa_iamf_catalogue {
    struct Presentation {
        std::vector<ooa_iamf_label> labels;
        std::optional<ooa::IamfDiagnostic> support;
        // One pointer array per mix element of each sub-mix: its annotations.
        std::vector<std::vector<std::vector<const char*>>> annotations;
    };
    ooa::IamfDescriptors descriptors;
    std::vector<std::string> decoded;
    std::vector<Presentation> presentations;
};

struct ooa_iamf_mp4 {
    ooa::IamfMp4File file;
    // Per summary: the sample entry types as C strings, and the readable track it describes.
    std::vector<std::vector<const char*>> entries;
    std::vector<const ooa::IamfMp4Track*> readable;
};
#endif

namespace host {
#ifdef OOA_HAVE_IAMF
namespace {
// The message of the last failed create or open on this thread.
thread_local std::string failure_message;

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
ooa_status status(ooa::IamfMp4Status s) {
    using enum ooa::IamfMp4Status;
    switch (s) {
    case ok:
        return OOA_OK;
    case not_mp4:
    case unsupported:
        return OOA_UNSUPPORTED;
    case no_iamf_track:
        return OOA_NOT_FOUND;
    case invalid_data:
        return OOA_CORRUPT;
    case read_error:
        return OOA_IO_ERROR;
    }
    return OOA_DEPENDENCY_ERROR;
}
constexpr uint32_t stage(ooa::IamfStage s) {
    constexpr uint32_t stages[]{OOA_STAGE_IAMF_OBU, OOA_STAGE_IAMF_CODEC, OOA_STAGE_IAMF_ELEMENT,
                                OOA_STAGE_IAMF_BINDING};
    return stages[static_cast<unsigned>(s)];
}
// Fills an optional diagnostic for a failure that leaves no handle behind.
ooa_status fail(ooa_diagnostic* out, ooa_status s, uint32_t where, std::string message,
                std::optional<uint64_t> byte, std::optional<uint32_t> element = {}) {
    failure_message = std::move(message);
    if (out) {
        ooa_diagnostic d{};
        d.status = s;
        d.stage = where;
        d.byte_known = byte.has_value();
        d.source_byte_offset = byte.value_or(0);
        d.element_known = element.has_value();
        d.element_index = element.value_or(0);
        d.message = failure_message.c_str();
        if (output(out, d) != OOA_OK) return OOA_ABI_MISMATCH;
    }
    return s;
}
const ooa::IamfSubMixDescriptor* sub_mix(const ooa_iamf_catalogue* c, uint32_t p, uint32_t s) {
    if (!c || p >= c->descriptors.presentations.size()) return nullptr;
    const auto& mixes = c->descriptors.presentations[p].sub_mixes;
    return s < mixes.size() ? &mixes[s] : nullptr;
}
const ooa::IamfMp4Track* track(const ooa_iamf_mp4* m, uint32_t index) {
    return m && index < m->readable.size() ? m->readable[index] : nullptr;
}
} // namespace
#endif

ooa_status OOA_CALL iamf_catalogue_create(const ooa_probe_input* probe, ooa_iamf_catalogue** out,
                                          ooa_diagnostic* diagnostic) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_IAMF
    return guarded([&]() -> ooa_status {
        ooa_probe_input in{};
        auto s = input(probe, in, OOA_END_FIELD(ooa_probe_input, byte_count));
        if (s != OOA_OK) return s;
        if (in.required_flags || in.reserved) return OOA_UNSUPPORTED;
        if (in.at_end > 1 || (in.byte_count && !in.bytes)) return OOA_INVALID_ARGUMENT;
        if (in.byte_count > PTRDIFF_MAX) return OOA_LIMIT_EXCEEDED;
        const std::span<const uint8_t> bytes{in.bytes, static_cast<size_t>(in.byte_count)};
        auto c = std::make_unique<ooa_iamf_catalogue>();
        ooa::IamfDiagnostic d;
        s = status(ooa::describe_iamf(bytes, in.at_end, c->descriptors, d));
        if (s == OOA_NEED_INPUT) return s;
        if (s != OOA_OK) return fail(diagnostic, s, stage(d.stage), d.message, d.byte_offset, d.element_id);
        const auto& all = c->descriptors;
        if (all.codecs.size() > UINT32_MAX || all.elements.size() > UINT32_MAX || all.presentations.size() > UINT32_MAX)
            return OOA_LIMIT_EXCEEDED;
        c->decoded = ooa::iamf_decoded_codecs();
        const auto descriptor_bytes = bytes.first(static_cast<size_t>(all.descriptor_bytes));
        for (const auto& p : all.presentations) {
            auto& entry = c->presentations.emplace_back();
            for (const auto& label : p.annotations) entry.labels.push_back({label.language.c_str(), label.text.c_str()});
            entry.support = ooa::iamf_presentation_support(descriptor_bytes, {.mix_presentation_id = p.id});
            for (const auto& mix : p.sub_mixes) {
                auto& elements = entry.annotations.emplace_back();
                for (const auto& e : mix.elements) {
                    auto& texts = elements.emplace_back();
                    for (const auto& text : e.annotations) texts.push_back(text.c_str());
                }
            }
        }
        *out = c.release();
        return OOA_OK;
    });
#else
    (void)probe;
    if (diagnostic) {
        ooa_diagnostic d{};
        d.status = OOA_UNSUPPORTED;
        d.stage = OOA_STAGE_IAMF_OBU;
        d.message = "libooa was built without IAMF";
        output(diagnostic, d);
    }
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL iamf_catalogue_release(ooa_iamf_catalogue* c) noexcept {
#ifdef OOA_HAVE_IAMF
    delete c;
#else
    (void)c;
#endif
}

ooa_status OOA_CALL iamf_catalogue_info(const ooa_iamf_catalogue* c, ooa_iamf_catalogue_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!c) return OOA_INVALID_ARGUMENT;
    const auto& d = c->descriptors;
    ooa_iamf_catalogue_view v{};
    v.primary_profile = d.primary_profile;
    v.additional_profile = d.additional_profile;
    v.codec_count = static_cast<uint32_t>(d.codecs.size());
    v.element_count = static_cast<uint32_t>(d.elements.size());
    v.presentation_count = static_cast<uint32_t>(d.presentations.size());
    v.descriptor_bytes = d.descriptor_bytes;
    return output(out, v);
#else
    (void)c, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_codec(const ooa_iamf_catalogue* c, uint32_t index, ooa_iamf_codec_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!c || index >= c->descriptors.codecs.size()) return OOA_INVALID_ARGUMENT;
    const auto& codec = c->descriptors.codecs[index];
    ooa_iamf_codec_view v{};
    v.id = codec.id;
    v.samples_per_frame = codec.samples_per_frame;
    v.codec = codec.codec.c_str();
    v.roll_distance = codec.roll_distance;
    v.decoded = std::find(c->decoded.begin(), c->decoded.end(), codec.codec) != c->decoded.end();
    v.sample_rate_known = codec.sample_rate.has_value();
    v.sample_rate = codec.sample_rate.value_or(0);
    v.sample_size_known = codec.sample_size.has_value();
    v.sample_size = codec.sample_size.value_or(0);
    return output(out, v);
#else
    (void)c, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_audio_element(const ooa_iamf_catalogue* c, uint32_t index,
                                       ooa_iamf_audio_element_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!c || index >= c->descriptors.elements.size()) return OOA_INVALID_ARGUMENT;
    const auto& e = c->descriptors.elements[index];
    ooa_iamf_audio_element_view v{};
    v.id = e.id;
    v.type = static_cast<uint32_t>(e.type);
    v.codec_config_id = e.codec_config_id;
    v.channels = e.channels;
    v.layers = e.layers;
    v.loudspeaker_layout_known = e.loudspeaker_layout.has_value();
    v.loudspeaker_layout = e.loudspeaker_layout.value_or(0);
    v.substream_count = static_cast<uint32_t>(e.substreams.size());
    v.substreams = e.substreams.data();
    return output(out, v);
#else
    (void)c, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_presentation(const ooa_iamf_catalogue* c, uint32_t index,
                                      ooa_iamf_presentation_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!c || index >= c->descriptors.presentations.size()) return OOA_INVALID_ARGUMENT;
    const auto& p = c->descriptors.presentations[index];
    const auto& entry = c->presentations[index];
    ooa_iamf_presentation_view v{};
    v.id = p.id;
    v.label_count = static_cast<uint32_t>(entry.labels.size());
    v.sub_mix_count = static_cast<uint32_t>(p.sub_mixes.size());
    v.labels = entry.labels.data();
    if (entry.support) {
        v.support = status(entry.support->status);
        v.support_stage = stage(entry.support->stage);
        v.support_element_known = entry.support->element_id.has_value();
        v.support_element = entry.support->element_id.value_or(0);
        v.support_message = entry.support->message.c_str();
    }
    return output(out, v);
#else
    (void)c, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_sub_mix(const ooa_iamf_catalogue* c, uint32_t presentation, uint32_t index,
                                 ooa_iamf_sub_mix_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto* mix = sub_mix(c, presentation, index);
    if (!mix) return OOA_INVALID_ARGUMENT;
    ooa_iamf_sub_mix_view v{};
    v.element_count = static_cast<uint32_t>(mix->elements.size());
    v.layout_count = static_cast<uint32_t>(mix->layouts.size());
    v.output_mix_gain_parameter_id = mix->output_mix_gain_parameter_id;
    v.default_output_mix_gain_db = mix->default_output_mix_gain_db;
    return output(out, v);
#else
    (void)c, (void)presentation, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mix_element(const ooa_iamf_catalogue* c, uint32_t presentation, uint32_t sub_mix_index,
                                     uint32_t index, ooa_iamf_mix_element_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto* mix = sub_mix(c, presentation, sub_mix_index);
    if (!mix || index >= mix->elements.size()) return OOA_INVALID_ARGUMENT;
    const auto& e = mix->elements[index];
    const auto& texts = c->presentations[presentation].annotations[sub_mix_index][index];
    ooa_iamf_mix_element_view v{};
    v.element_id = e.element_id;
    v.headphones_rendering_mode = e.headphones_rendering_mode;
    v.binaural_filter_profile = e.binaural_filter_profile;
    v.mix_gain_parameter_id = e.mix_gain_parameter_id;
    v.default_mix_gain_db = e.default_mix_gain_db;
    v.annotations = texts.data();
    v.annotation_count = static_cast<uint32_t>(texts.size());
    return output(out, v);
#else
    (void)c, (void)presentation, (void)sub_mix_index, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mix_layout(const ooa_iamf_catalogue* c, uint32_t presentation, uint32_t sub_mix_index,
                                    uint32_t index, ooa_iamf_layout_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto* mix = sub_mix(c, presentation, sub_mix_index);
    if (!mix || index >= mix->layouts.size()) return OOA_INVALID_ARGUMENT;
    const auto& l = mix->layouts[index];
    ooa_iamf_layout_view v{};
    v.layout_type = l.layout_type;
    v.sound_system_known = l.sound_system.has_value();
    v.sound_system = l.sound_system.value_or(0);
    return output(out, v);
#else
    (void)c, (void)presentation, (void)sub_mix_index, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mp4_open(const ooa_iamf_mp4_input* source, ooa_iamf_mp4** out,
                                  ooa_diagnostic* diagnostic) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_IAMF
    return guarded([&]() -> ooa_status {
        ooa_iamf_mp4_input in{};
        auto s = input(source, in, OOA_END_FIELD(ooa_iamf_mp4_input, byte_count));
        if (s != OOA_OK) return s;
        if (in.required_flags || in.reserved) return OOA_UNSUPPORTED;
        if (!in.read_at || in.byte_count > INT64_MAX || in.max_depth > 1024) return OOA_INVALID_ARGUMENT;
        ooa::IamfMp4Limits limits;
        if (in.max_box_bytes) limits.max_box_bytes = in.max_box_bytes;
        if (in.max_samples) limits.max_samples = in.max_samples;
        if (in.max_depth) limits.max_depth = in.max_depth;
        const auto read = [&](uint64_t offset, std::span<uint8_t> bytes) {
            return bytes.empty() || in.read_at(in.context, offset, bytes.data(), bytes.size()) == OOA_OK;
        };
        auto m = std::make_unique<ooa_iamf_mp4>();
        m->file = ooa::read_iamf_mp4(in.byte_count, read, limits);
        const auto& file = m->file;
        if (file.all_tracks.empty())
            return fail(diagnostic, status(file.status), OOA_STAGE_INPUT, file.message, file.error_offset);
        if (file.all_tracks.size() > UINT32_MAX) return OOA_LIMIT_EXCEEDED;
        for (const auto& summary : file.all_tracks) {
            auto& entries = m->entries.emplace_back();
            for (const auto& type : summary.sample_entries) entries.push_back(type.c_str());
        }
        m->readable.assign(file.all_tracks.size(), nullptr);
        for (const auto& t : file.tracks)
            if (t.index < m->readable.size()) m->readable[t.index] = &t;
        *out = m.release();
        return OOA_OK;
    });
#else
    (void)source, (void)diagnostic;
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL iamf_mp4_release(ooa_iamf_mp4* m) noexcept {
#ifdef OOA_HAVE_IAMF
    delete m;
#else
    (void)m;
#endif
}

ooa_status OOA_CALL iamf_mp4_info(const ooa_iamf_mp4* m, ooa_iamf_mp4_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!m) return OOA_INVALID_ARGUMENT;
    ooa_iamf_mp4_view v{};
    v.movie_timescale = m->file.movie_timescale;
    v.track_count = static_cast<uint32_t>(m->file.all_tracks.size());
    v.iamf_track_count = static_cast<uint32_t>(m->file.tracks.size());
    return output(out, v);
#else
    (void)m, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mp4_track(const ooa_iamf_mp4* m, uint32_t index, ooa_iamf_mp4_track_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    if (!m || index >= m->file.all_tracks.size()) return OOA_INVALID_ARGUMENT;
    const auto& s = m->file.all_tracks[index];
    const auto& entries = m->entries[index];
    ooa_iamf_mp4_track_view v{};
    v.index = s.index;
    v.track_id = s.track_id;
    v.iamf = s.iamf;
    v.status = s.iamf ? status(s.status) : OOA_OK;
    v.error_offset = s.error_offset;
    v.message = s.message.c_str();
    v.handler = s.handler.c_str();
    v.sample_entries = entries.data();
    v.sample_entry_count = static_cast<uint32_t>(entries.size());
    if (const auto* t = track(m, index)) {
        v.readable = 1;
        v.timescale = t->timescale;
        v.fragmented = t->fragmented;
        v.sample_count = t->samples.size();
        v.edit_count = static_cast<uint32_t>(t->edits.size());
        v.roll_known = t->roll_distance.has_value();
        v.roll_distance = t->roll_distance.value_or(0);
        v.roll_implied = t->roll_implied;
        v.roll_samples = t->roll_samples;
        v.descriptors = t->descriptors.data();
        v.descriptor_bytes = t->descriptors.size();
        v.descriptors_offset = t->descriptors_offset;
    }
    return output(out, v);
#else
    (void)m, (void)index, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mp4_sample(const ooa_iamf_mp4* m, uint32_t index, uint64_t sample,
                                    ooa_iamf_mp4_sample_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto* t = track(m, index);
    if (!t || sample >= t->samples.size()) return OOA_INVALID_ARGUMENT;
    const auto& s = t->samples[static_cast<size_t>(sample)];
    ooa_iamf_mp4_sample_view v{};
    v.size = s.size;
    v.duration = s.duration;
    v.offset = s.offset;
    v.decode_time = s.decode_time;
    const auto& entry = t->entries[s.entry];
    v.entry = s.entry;
    v.descriptors = entry.descriptors.data();
    v.descriptor_bytes = entry.descriptors.size();
    v.descriptors_offset = entry.descriptors_offset;
    return output(out, v);
#else
    (void)m, (void)index, (void)sample, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mp4_edit(const ooa_iamf_mp4* m, uint32_t index, uint32_t edit,
                                  ooa_iamf_mp4_edit_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto* t = track(m, index);
    if (!t || edit >= t->edits.size()) return OOA_INVALID_ARGUMENT;
    ooa_iamf_mp4_edit_view v{};
    v.segment_duration = t->edits[edit].segment_duration;
    v.media_time = t->edits[edit].media_time;
    return output(out, v);
#else
    (void)m, (void)index, (void)edit, (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL iamf_mp4_locate(const ooa_iamf_mp4* m, uint32_t index, uint64_t decode_time,
                                    ooa_iamf_mp4_locate_view* out) noexcept {
#ifdef OOA_HAVE_IAMF
    const auto* t = track(m, index);
    if (!t) return OOA_INVALID_ARGUMENT;
    const auto& samples = t->samples;
    // Fragment times may leave a gap before the first sample or between runs.
    const auto after = std::upper_bound(samples.begin(), samples.end(), decode_time,
                                        [](uint64_t time, const auto& s) { return time < s.decode_time; });
    if (after == samples.begin()) return OOA_NOT_FOUND;
    const auto at = static_cast<size_t>(after - samples.begin() - 1);
    if (decode_time - samples[at].decode_time >= samples[at].duration) return OOA_NOT_FOUND;
    const auto start = ooa::iamf_mp4_preroll_start(*t, at);
    ooa_iamf_mp4_locate_view v{};
    v.sample = at;
    v.preroll_sample = start;
    v.preroll_decode_time = samples[start].decode_time;
    return output(out, v);
#else
    (void)m, (void)index, (void)decode_time, (void)out;
    return OOA_UNSUPPORTED;
#endif
}
} // namespace host
