// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_ADM
#include <ooa/adm_reader.hpp>
#include <istream>

namespace {
// The stream owns only a cursor. All seeks, including recovery after a read
// error, are local operations on the declared finite byte range.
class ReadAtBuffer final : public std::streambuf {
public:
    explicit ReadAtBuffer(const ooa_adm_input& input) : input_(input) {}
    std::optional<uint64_t> failed_offset;

private:
    ooa_adm_input input_;
    off_type cursor_{};

    std::streamsize xsgetn(char* dst, std::streamsize count) override {
        const auto remaining = static_cast<off_type>(input_.byte_count) - cursor_;
        const auto size = std::min<std::streamsize>(count, remaining);
        if (size <= 0) return 0;
        if (input_.read_at(input_.context, cursor_, reinterpret_cast<uint8_t*>(dst), size) != OOA_OK) {
            failed_offset = static_cast<uint64_t>(cursor_);
            return 0;
        }
        cursor_ += size;
        return size;
    }

    pos_type seekoff(off_type delta, std::ios_base::seekdir direction, std::ios_base::openmode) override {
        const auto end = static_cast<off_type>(input_.byte_count);
        off_type base{};
        if (direction == std::ios_base::cur) base = cursor_;
        else if (direction == std::ios_base::end) base = end;
        else if (direction != std::ios_base::beg) return pos_type(-1);
        if (delta < -base || delta > end - base) return pos_type(-1);
        cursor_ = base + delta;
        return pos_type(cursor_);
    }

    pos_type seekpos(pos_type position, std::ios_base::openmode mode) override {
        return seekoff(static_cast<off_type>(position), std::ios_base::beg, mode);
    }
};
} // namespace

struct ooa_adm_reader {
    explicit ooa_adm_reader(const ooa_adm_input& input) : buffer(input) {}
    ReadAtBuffer buffer;
    std::unique_ptr<ooa::AdmReader> reader;
};
struct ooa_adm_metadata {
    std::shared_ptr<const ooa::AdmMetadata> data;
};
#endif

namespace host {
namespace {
#ifdef OOA_HAVE_ADM
void message(ooa_adm_diagnostic& d, std::string_view text) noexcept {
    d.message_bytes = text.size();
    const auto bytes = std::min(text.size(), sizeof(d.message) - 1);
    if (bytes) std::memcpy(d.message, text.data(), bytes);
    d.message[bytes] = 0;
}

ooa_status error_status(ooa::AdmErrorKind kind) noexcept {
    using enum ooa::AdmErrorKind;
    switch (kind) {
    case invalid_argument: return OOA_INVALID_ARGUMENT;
    case io: return OOA_IO_ERROR;
    case invalid_data: return OOA_CORRUPT;
    case unsupported: return OOA_UNSUPPORTED;
    case resource_limit: return OOA_LIMIT_EXCEEDED;
    case missing_programme: return OOA_NOT_FOUND;
    case ambiguous_binding: return OOA_BINDING_UNRESOLVED;
    }
    return OOA_DEPENDENCY_ERROR;
}

uint32_t error_stage(ooa::AdmStage stage) noexcept {
    using enum ooa::AdmStage;
    switch (stage) {
    case container: return OOA_ADM_STAGE_CONTAINER;
    case xml: return OOA_ADM_STAGE_XML;
    case binding: return OOA_ADM_STAGE_BINDING;
    case timeline: return OOA_ADM_STAGE_TIMELINE;
    case reader: return OOA_ADM_STAGE_READER;
    }
    return OOA_ADM_STAGE_READER;
}

template<class Operation>
ooa_status reader_call(ReadAtBuffer& buffer, ooa_adm_diagnostic& d, Operation operation) {
    buffer.failed_offset.reset();
    try {
        return operation();
    } catch (const ooa::AdmReaderError& error) {
        const auto& detail = error.diagnostic();
        const auto offset = buffer.failed_offset ? buffer.failed_offset : detail.byte_offset;
        d.stage = error_stage(detail.stage);
        d.byte_known = offset.has_value();
        d.byte_offset = offset.value_or(0);
        d.xml_line_known = detail.xml_line.has_value();
        d.xml_line = detail.xml_line.value_or(0);
        d.xml_column_known = detail.xml_column.has_value();
        d.xml_column = detail.xml_column.value_or(0);
        d.chna_row_known = detail.chna_row.has_value();
        d.chna_row = detail.chna_row.value_or(0);
        message(d, detail.message);
        return buffer.failed_offset ? OOA_IO_ERROR : error_status(detail.kind);
    }
}

ooa_status options_for(const ooa_adm_config* config, ooa::AdmReaderOptions& options) {
    if (!config) return OOA_OK;
    ooa_adm_config c{};
    auto status = input(config, c, sizeof(uint32_t));
    if (status != OOA_OK) return status;
    if (c.required_flags) return OOA_UNSUPPORTED;
    if (c.programme_id) options.programme_id = c.programme_id;
    options.epoch = c.epoch;
    if (!c.limits) return OOA_OK;
    ooa_adm_limits limits{};
    status = input(c.limits, limits, sizeof(uint32_t));
    if (status != OOA_OK) return status;
    auto& target = options.limits;
    // Zero selects that field's AdmReader default. Check addressability before
    // conversion so 32-bit hosts can use the same on-wire capacity fields.
    auto assign = [](auto& field, auto value) {
        if (value > std::numeric_limits<std::remove_reference_t<decltype(field)>>::max()) return false;
        if (value) field = static_cast<std::remove_reference_t<decltype(field)>>(value);
        return true;
    };
#define OOA_ADM_LIMIT(field) assign(target.field, limits.field)
    const bool representable = OOA_ADM_LIMIT(max_axml_bytes) && OOA_ADM_LIMIT(max_xml_expanded_name_bytes) &&
        OOA_ADM_LIMIT(max_xml_nodes) && OOA_ADM_LIMIT(max_xml_depth) && OOA_ADM_LIMIT(max_graph_depth) &&
        OOA_ADM_LIMIT(max_expanded_paths) && OOA_ADM_LIMIT(max_time_digits) && OOA_ADM_LIMIT(max_binding_work) &&
        OOA_ADM_LIMIT(max_compiled_blocks) && OOA_ADM_LIMIT(max_compiled_items) && OOA_ADM_LIMIT(max_endpoint_checks) &&
        OOA_ADM_LIMIT(max_frame_metadata_bytes) && OOA_ADM_LIMIT(max_container_chunks) && OOA_ADM_LIMIT(max_chna_slots) &&
        OOA_ADM_LIMIT(max_ds64_entries) && OOA_ADM_LIMIT(max_pcm_bytes_per_read);
#undef OOA_ADM_LIMIT
    return representable ? OOA_OK : OOA_LIMIT_EXCEEDED;
}

const char* text(const std::optional<std::string>& value) noexcept {
    return value ? value->c_str() : nullptr;
}
ooa_adm_optional_double optional_value(std::optional<double> value) noexcept {
    return {value.has_value(), value.value_or(0)};
}
#endif

template<class Operation>
ooa_status diagnose(ooa_adm_diagnostic* out, Operation operation) noexcept {
    if (out && out->struct_size < OOA_END_FIELD(ooa_adm_diagnostic, required_size))
        return OOA_ABI_MISMATCH;
    ooa_adm_diagnostic d{};
    d.stage = OOA_ADM_STAGE_READER;
    d.status = guarded([&] { return operation(d); });
    if (out) output(out, d);
    return d.status;
}
} // namespace

ooa_status OOA_CALL adm_reader_open(const ooa_adm_input* source, const ooa_adm_config* config,
                                    ooa_adm_reader** out, ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic& d) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!out) return OOA_INVALID_ARGUMENT;
        ooa_adm_input src{};
        auto status = input(source, src, OOA_END_FIELD(ooa_adm_input, byte_count));
        if (status != OOA_OK) return status;
        if (src.required_flags) return OOA_UNSUPPORTED;
        if (!src.read_at || src.byte_count > INT64_MAX) return OOA_INVALID_ARGUMENT;
        ooa::AdmReaderOptions options;
        status = options_for(config, options);
        if (status != OOA_OK) return status;
        auto handle = std::make_unique<ooa_adm_reader>(src);
        status = reader_call(handle->buffer, d, [&] {
            handle->reader = ooa::AdmReader::open(std::make_unique<std::istream>(&handle->buffer), std::move(options));
            return OOA_OK;
        });
        if (status == OOA_OK) *out = handle.release();
        return status;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

void OOA_CALL adm_reader_destroy(ooa_adm_reader* reader) noexcept {
#ifdef OOA_HAVE_ADM
    delete reader;
#endif
}

ooa_status OOA_CALL adm_reader_read(ooa_adm_reader* reader, uint32_t max_frames, ooa_frame** out,
                                    ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic& d) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !out) return OOA_INVALID_ARGUMENT;
        return reader_call(reader->buffer, d, [&]() -> ooa_status {
            auto scene = reader->reader->read(max_frames);
            if (!scene) return OOA_END;
            const auto& info = scene->data().info;
            try {
                auto frame = std::make_unique<ooa_frame>();
                frame->scene = scene;
                fill_info(frame->info, info);
                frame->info.profile = OOA_SCENE_PROFILE;
                frame->info.intent = OOA_COMPLETE_SCENE;
                frame->info.scene_bound = 1;
                build_views(*frame);
                *out = frame.release();
            } catch (...) {
                // Delivery failed after AdmReader committed. Restore the validated
                // start position using the local seekable buffer before reporting.
                reader->reader->seek(static_cast<uint64_t>(info.start_sample), info.epoch);
                throw;
            }
            return OOA_OK;
        });
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_reader_seek(ooa_adm_reader* reader, uint64_t sample, uint64_t epoch,
                                    ooa_adm_diagnostic* diagnostic) noexcept {
    return diagnose(diagnostic, [&](ooa_adm_diagnostic& d) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader) return OOA_INVALID_ARGUMENT;
        return reader_call(reader->buffer, d, [&] {
            reader->reader->seek(sample, epoch);
            return OOA_OK;
        });
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_reader_position(const ooa_adm_reader* reader, uint64_t* out) noexcept {
    if (out) *out = 0;
#ifdef OOA_HAVE_ADM
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    *out = reader->reader->position();
    return OOA_OK;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_reader_metadata(const ooa_adm_reader* reader, ooa_adm_metadata** out) noexcept {
    if (out) *out = nullptr;
#ifdef OOA_HAVE_ADM
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    return guarded([&] {
        *out = new ooa_adm_metadata{reader->reader->metadata()};
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL adm_metadata_release(ooa_adm_metadata* metadata) noexcept {
#ifdef OOA_HAVE_ADM
    delete metadata;
#endif
}

ooa_status OOA_CALL adm_metadata_info(const ooa_adm_metadata* metadata, ooa_adm_metadata_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata) return OOA_INVALID_ARGUMENT;
    const auto& m = *metadata->data;
    ooa_adm_metadata_view v{};
    v.sample_rate = m.sample_rate;
    v.channels = m.channels;
    v.bits_per_sample = m.bits_per_sample;
    v.declared_programme_frames_known = m.declared_programme_frames.has_value();
    v.explicit_version_known = m.explicit_version.has_value();
    v.explicit_version = m.explicit_version.value_or(0);
    v.source_frames = m.source_frames;
    v.readable_frames = m.readable_frames;
    v.declared_programme_frames = m.declared_programme_frames.value_or(0);
    v.programme_count = m.programmes.size();
    v.element_count = m.elements.size();
    v.profile = m.profile.data();
    v.selected_programme = text(m.selected_programme);
    if (m.axml) {
        v.axml = reinterpret_cast<const uint8_t*>(m.axml->data());
        v.axml_bytes = m.axml->size();
    }
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_programme(const ooa_adm_metadata* metadata, uint64_t index, ooa_adm_programme_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata || index >= metadata->data->programmes.size()) return OOA_INVALID_ARGUMENT;
    const auto& p = metadata->data->programmes[static_cast<size_t>(index)];
    return output(out, ooa_adm_programme_view{0, 0, 0, p.id.c_str(), p.name.c_str(), text(p.start), text(p.end)});
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_binding(const ooa_adm_metadata* metadata, uint64_t index, ooa_adm_binding_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata || index >= metadata->data->elements.size()) return OOA_INVALID_ARGUMENT;
    const auto& e = metadata->data->elements[static_cast<size_t>(index)];
    ooa_adm_binding_view v{};
    v.element_id = static_cast<uint64_t>(e.element);
    v.signal_id = static_cast<uint64_t>(e.signal);
    if (e.content) {
        v.content_id = e.content->id.c_str();
        v.content_occurrence = e.content->occurrence;
    }
    v.channel_id = e.channel_id.c_str();
    v.uid = text(e.uid);
    v.object_path_count = e.object_path.size();
    v.pack_path_count = e.pack_path.size();
    v.pack_instance = e.pack_instance;
    v.slot = e.slot;
    v.physical_track_known = e.physical_track.has_value();
    v.physical_track = e.physical_track.value_or(0);
    v.chna_row_known = e.chna_row.has_value();
    v.chna_row = e.chna_row.value_or(0);
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_binding_path(const ooa_adm_metadata* metadata, uint64_t binding_index, uint32_t kind,
                                     uint64_t index, ooa_adm_path_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata || binding_index >= metadata->data->elements.size()) return OOA_INVALID_ARGUMENT;
    const auto& e = metadata->data->elements[static_cast<size_t>(binding_index)];
    ooa_adm_path_view v{};
    if (kind == OOA_ADM_OBJECT_PATH && index < e.object_path.size()) {
        const auto& object = e.object_path[static_cast<size_t>(index)];
        v.id = object.id.c_str();
        v.occurrence = object.occurrence;
    } else if (kind == OOA_ADM_PACK_PATH && index < e.pack_path.size()) {
        v.id = e.pack_path[static_cast<size_t>(index)].c_str();
    } else return OOA_INVALID_ARGUMENT;
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}

// Reads scene data only, so frames that a host created carry the view in every build.
ooa_status OOA_CALL adm_direct_speaker(const ooa_frame* frame, uint32_t index, ooa_adm_direct_speaker_view* out) noexcept {
    const auto text = [](const std::optional<std::string>& value) { return value ? value->c_str() : nullptr; };
    const auto optional_value = [](std::optional<double> value) {
        return ooa_adm_optional_double{value.has_value(), value.value_or(0)};
    };
    if (!frame || index >= frame->elements.size() || frame->elements[index].view.kind != OOA_ADM_DIRECT_SPEAKER)
        return OOA_INVALID_ARGUMENT;
    const auto& direct = std::get<ooa::AdmDirectSpeaker>(frame->scene->data().elements[index].content);
    const auto& labels = frame->elements[index].adm_labels;
    ooa_adm_direct_speaker_view v{};
    v.signal_id = static_cast<uint64_t>(direct.signal);
    v.azimuth = direct.position.azimuth;
    v.elevation = direct.position.elevation;
    v.distance = direct.position.distance;
    v.gain = direct.gain;
    v.azimuth_min = optional_value(direct.azimuth_min);
    v.azimuth_max = optional_value(direct.azimuth_max);
    v.elevation_min = optional_value(direct.elevation_min);
    v.elevation_max = optional_value(direct.elevation_max);
    v.distance_min = optional_value(direct.distance_min);
    v.distance_max = optional_value(direct.distance_max);
    v.low_pass = optional_value(direct.low_pass);
    v.high_pass = optional_value(direct.high_pass);
    v.common_pack_id = text(direct.common_pack_id);
    v.speaker_labels = labels.data();
    v.speaker_label_count = labels.size();
    return output(out, v);
}
} // namespace host
