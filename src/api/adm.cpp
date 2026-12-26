// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_ADM
#include "adm_diagnostic.hpp"
#include "../adm/serial_delivery.hpp"
#include <istream>

namespace {
// The stream owns only a cursor. All seeks, including recovery after a read
// error, are local operations on the declared finite byte range.
class ReadAtBuffer : public std::streambuf {
public:
    ReadAtBuffer(const ooa_adm_input& input, std::optional<uint64_t>& failed_offset)
        : input_(input), failed_offset_(failed_offset) {}

private:
    ooa_adm_input input_;
    std::optional<uint64_t>& failed_offset_;
    off_type cursor_{};

    std::streamsize xsgetn(char* dst, std::streamsize count) override {
        const auto remaining = static_cast<off_type>(input_.byte_count) - cursor_;
        const auto size = std::min<std::streamsize>(count, remaining);
        if (size <= 0) return 0;
        if (input_.read_at(input_.context, cursor_, reinterpret_cast<uint8_t*>(dst), size) != OOA_OK) {
            if (!failed_offset_) failed_offset_ = static_cast<uint64_t>(cursor_);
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

// The buffer base outlives the istream that borrows it. Each stream keeps
// its own cursor and reports the first callback failure to its reader.
class ReadAtStream final : private ReadAtBuffer, public std::istream {
public:
    ReadAtStream(const ooa_adm_input& input, std::optional<uint64_t>& failed_offset)
        : ReadAtBuffer(input, failed_offset), std::istream(this) {}
};
} // namespace

struct ooa_adm_reader {
    std::optional<uint64_t> failed_offset;
    std::unique_ptr<ooa::AdmReader> reader;
};
struct ooa_adm_serial_reader {
    std::unique_ptr<ooa::AdmSerialReader> reader;
    ooa::AdmSerialFrame current;
};
struct ooa_adm_metadata {
    std::shared_ptr<const ooa::AdmMetadata> data;
    // Each complementary group's member IDs for its view.
    std::vector<std::vector<const char*>> group_members;
};
#endif

namespace host {
namespace {
#ifdef OOA_HAVE_ADM
template<class Operation>
ooa_status reader_call(std::optional<uint64_t>& failed_offset, ooa_adm_diagnostic& d, Operation operation) {
    failed_offset.reset();
    try {
        return operation();
    } catch (const ooa::AdmReaderError& error) {
        // Callback-backed streams have a source name only for named transports.
        ooa::adm_detail::copy_diagnostic(d, error.diagnostic(), failed_offset, true);
        return d.status;
    }
}

ooa_status limits_for(const ooa_adm_limits* src, ooa::AdmReaderLimits& target) {
    if (!src) return OOA_OK;
    ooa_adm_limits limits{};
    auto status = input(src, limits, sizeof(uint32_t));
    if (status != OOA_OK) return status;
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
        OOA_ADM_LIMIT(max_ds64_entries) && OOA_ADM_LIMIT(max_pcm_bytes_per_read) &&
        OOA_ADM_LIMIT(max_matrix_delay_bytes);
#undef OOA_ADM_LIMIT
    return representable ? OOA_OK : OOA_LIMIT_EXCEEDED;
}

ooa_status file_input(const ooa_adm_input* source, ooa_adm_input& src) {
    const auto status = input(source, src, OOA_END_FIELD(ooa_adm_input, byte_count));
    if (status != OOA_OK) return status;
    if (src.required_flags) return OOA_UNSUPPORTED;
    if (!src.read_at || src.byte_count > INT64_MAX) return OOA_INVALID_ARGUMENT;
    return OOA_OK;
}

template<class Config>
ooa_status matrix_options(Config& c, std::optional<ooa::AdmMatrixVariables>& variables) {
    if (!(c.required_flags & OOA_ADM_MATRIX_CONTROLS))
        return c.matrix_variables || c.matrix_variable_count ? OOA_INVALID_ARGUMENT : OOA_OK;
    if (c.struct_size < OOA_END_FIELD(Config, matrix_variable_count)) return OOA_ABI_MISMATCH;
    if (c.matrix_variable_count && !c.matrix_variables) return OOA_INVALID_ARGUMENT;
    auto& values = variables.emplace();
    for (uint32_t i = 0; i < c.matrix_variable_count; ++i) {
        const auto& v = c.matrix_variables[i];
        if (!v.name || !v.value || !values.try_emplace(v.name, v.value).second)
            return OOA_INVALID_ARGUMENT;
    }
    c.required_flags &= ~OOA_ADM_MATRIX_CONTROLS;
    return OOA_OK;
}

ooa_status read_controls(const ooa_adm_object_control* data, uint32_t count, ooa::AdmObjectControls& controls) {
    if (count && !data) return OOA_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& edit = data[i];
        if (!edit.object_id || edit.parameter >= OOA_ADM_PARAMETER_COUNT ||
            !controls[edit.object_id].try_emplace(static_cast<ooa::AdmParameter>(edit.parameter), edit.value).second)
            return OOA_INVALID_ARGUMENT;
    }
    return OOA_OK;
}

template<class Config>
ooa_status object_options(Config& c, ooa::AdmObjectControls& controls) {
    if (!(c.required_flags & OOA_ADM_OBJECT_CONTROLS))
        return c.object_controls || c.object_control_count ? OOA_INVALID_ARGUMENT : OOA_OK;
    if (c.struct_size < OOA_END_FIELD(Config, object_control_count)) return OOA_ABI_MISMATCH;
    c.required_flags &= ~OOA_ADM_OBJECT_CONTROLS;
    return read_controls(c.object_controls, c.object_control_count, controls);
}

ooa_status options_for(const ooa_adm_config* config, ooa::AdmReaderOptions& options) {
    if (!config) return OOA_OK;
    ooa_adm_config c{};
    auto status = input(config, c, sizeof(uint32_t));
    if (status != OOA_OK) return status;
    if (c.required_flags & ~(OOA_ADM_SELECT_AXML | OOA_ADM_SELECT_BXML | OOA_ADM_SELECT_SXML |
                             OOA_ADM_SELECT_TRANSPORT | OOA_ADM_MATRIX_CONTROLS | OOA_ADM_MATRIX_FIR |
                             OOA_ADM_OBJECT_CONTROLS))
        return OOA_UNSUPPORTED;
    if (c.required_flags & OOA_ADM_MATRIX_FIR) {
        options.matrix_fir = true;
        c.required_flags = (c.required_flags & ~OOA_ADM_MATRIX_FIR) | OOA_ADM_MATRIX_CONTROLS;
    }
    status = object_options(c, options.object_controls);
    if (status != OOA_OK) return status;
    status = matrix_options(c, options.matrix_variables);
    if (status != OOA_OK) return status;
    if (c.required_flags & OOA_ADM_SELECT_TRANSPORT) {
        if (c.struct_size < OOA_END_FIELD(ooa_adm_config, transport_id)) return OOA_ABI_MISMATCH;
        if ((c.required_flags & (OOA_ADM_SELECT_AXML | OOA_ADM_SELECT_BXML)) || !c.transport_id ||
            std::string_view(c.transport_id).find_first_not_of(" \t\r\n") == std::string_view::npos)
            return OOA_INVALID_ARGUMENT;
        options.transport_id = c.transport_id;
        c.required_flags &= ~OOA_ADM_SELECT_TRANSPORT;
    } else if (c.transport_id) {
        return OOA_INVALID_ARGUMENT;
    }
    switch (c.required_flags) {
        case 0: break;
        case OOA_ADM_SELECT_AXML: options.xml_carrier = ooa::AdmXmlCarrier::axml; break;
        case OOA_ADM_SELECT_BXML: options.xml_carrier = ooa::AdmXmlCarrier::bxml; break;
        case OOA_ADM_SELECT_SXML: options.xml_carrier = ooa::AdmXmlCarrier::sxml; break;
        default: return OOA_INVALID_ARGUMENT;
    }
    if (c.programme_id) options.programme_id = c.programme_id;
    options.epoch = c.epoch;
    if (c.complementary_reserved || (c.complementary_object_count && !c.complementary_objects))
        return OOA_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < c.complementary_object_count; ++i) {
        if (!c.complementary_objects[i]) return OOA_INVALID_ARGUMENT;
        options.complementary_objects.emplace_back(c.complementary_objects[i]);
    }
    return limits_for(c.limits, options.limits);
}

std::unique_ptr<ooa_frame> scene_handle(const std::shared_ptr<const ooa::SceneFrame>& scene, bool bound) {
    auto frame = std::make_unique<ooa_frame>();
    frame->scene = scene;
    fill_info(frame->info, scene->data().info);
    frame->info.profile = OOA_SCENE_PROFILE;
    frame->info.intent = OOA_COMPLETE_SCENE;
    frame->info.scene_bound = bound;
    build_views(*frame);
    return frame;
}

ooa_status deliver_serial(ooa_adm_serial_reader& reader, const std::shared_ptr<const ooa::SceneFrame>& scene,
                          ooa_frame** out) {
    if (!scene) return OOA_END;
    try {
        *out = scene_handle(scene, reader.current.status != ooa::AdmSerialStatus::waiting).release();
    } catch (...) {
        ooa::adm_detail::SerialDelivery::undo(*reader.reader, *scene);
        throw;
    }
    return OOA_OK;
}

ooa_status transport_blocks(const ooa_adm_transport_pcm* inputs, uint32_t count,
                            std::vector<ooa::AdmTransportPcm>& blocks) {
    if (count && !inputs) return OOA_INVALID_ARGUMENT;
    if (count > UINT16_MAX) return OOA_LIMIT_EXCEEDED;
    blocks.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& t = inputs[i];
        if (!t.transport_id) return OOA_INVALID_ARGUMENT;
        blocks.push_back({t.transport_id, t.interleaved, t.start_sample, t.epoch, t.sample_rate, t.channels,
                          t.frame_count});
    }
    return OOA_OK;
}

ooa_status write_status(const ooa::AdmSerialReader& reader, uint32_t consumed) noexcept {
    if (consumed) return OOA_OK;
    return reader.remaining() ? OOA_NEED_OUTPUT : OOA_END;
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
    d.status = guarded([&]() -> ooa_status {
#ifdef OOA_HAVE_ADM
        try {
            return operation(d);
        } catch (const ooa::AdmReaderError& error) {
            ooa::adm_detail::copy_diagnostic(d, error.diagnostic());
            return d.status;
        }
#else
        return operation(d);
#endif
    });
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
        auto status = file_input(source, src);
        if (status != OOA_OK) return status;
        ooa::AdmReaderOptions options;
        status = options_for(config, options);
        if (status != OOA_OK) return status;
        auto handle = std::make_unique<ooa_adm_reader>();
        status = reader_call(handle->failed_offset, d, [&] {
            auto stream = std::make_unique<ReadAtStream>(src, handle->failed_offset);
            handle->reader = ooa::AdmReader::open(std::move(stream), std::move(options));
            return OOA_OK;
        });
        if (status == OOA_OK) *out = handle.release();
        return status;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_reader_open_multi(const ooa_adm_file_transport* sources, uint32_t count,
                                          const ooa_adm_config* config, ooa_adm_reader** out,
                                          ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic& d) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!out || !sources || count < 2) return OOA_INVALID_ARGUMENT;
        if (count > UINT16_MAX) return OOA_LIMIT_EXCEEDED;
        ooa::AdmReaderOptions options;
        auto status = options_for(config, options);
        if (status != OOA_OK) return status;
        auto handle = std::make_unique<ooa_adm_reader>();
        std::vector<ooa::AdmFileTransport> inputs;
        inputs.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (!sources[i].transport_id) return OOA_INVALID_ARGUMENT;
            ooa_adm_input src{};
            status = file_input(&sources[i].input, src);
            if (status != OOA_OK) return status;
            inputs.push_back({sources[i].transport_id, std::make_unique<ReadAtStream>(src, handle->failed_offset)});
        }
        status = reader_call(handle->failed_offset, d, [&] {
            handle->reader = ooa::AdmReader::open_multi(std::move(inputs), std::move(options));
            return OOA_OK;
        });
        if (status == OOA_OK) *out = handle.release();
        return status;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_file_transports(const ooa_adm_input* source, const ooa_adm_limits* limits,
                                        ooa_adm_transport_callback visit, void* context,
                                        ooa_adm_diagnostic* diagnostic) noexcept {
    return diagnose(diagnostic, [&](ooa_adm_diagnostic& d) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!visit) return OOA_INVALID_ARGUMENT;
        ooa_adm_input src{};
        auto status = file_input(source, src);
        if (status != OOA_OK) return status;
        ooa::AdmReaderLimits budget;
        status = limits_for(limits, budget);
        if (status != OOA_OK) return status;
        std::optional<uint64_t> failed_offset;
        return reader_call(failed_offset, d, [&]() -> ooa_status {
            const auto entries = ooa::AdmReader::read_transports(std::make_unique<ReadAtStream>(src, failed_offset), budget);
            for (const auto& entry : entries) {
                const auto rc = visit(context, entry.id.c_str(), text(entry.name), entry.track_count, entry.uid_count);
                if (rc != OOA_OK) return rc;
            }
            return OOA_OK;
        });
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
        return reader_call(reader->failed_offset, d, [&]() -> ooa_status {
            const auto previous = reader->reader->metadata();
            auto scene = reader->reader->read(max_frames);
            if (!scene) return OOA_END;
            try {
                *out = scene_handle(scene, true).release();
            } catch (...) {
                ooa::adm_detail::SerialDelivery::undo(*reader->reader, *scene, previous);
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
        return reader_call(reader->failed_offset, d, [&] {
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

#ifdef OOA_HAVE_ADM
namespace {
ooa_status snapshot(std::shared_ptr<const ooa::AdmMetadata> data, ooa_adm_metadata** out) noexcept {
    if (!data) return OOA_NOT_FOUND;
    return guarded([&] {
        auto metadata = std::make_unique<ooa_adm_metadata>();
        metadata->data = std::move(data);
        for (const auto& group : metadata->data->complementary_groups) {
            auto& members = metadata->group_members.emplace_back();
            for (const auto& id : group.members) members.push_back(id.c_str());
        }
        *out = metadata.release();
        return OOA_OK;
    });
}
} // namespace
#endif

ooa_status OOA_CALL adm_reader_metadata(const ooa_adm_reader* reader, ooa_adm_metadata** out) noexcept {
    if (out) *out = nullptr;
#ifdef OOA_HAVE_ADM
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    return snapshot(reader->reader->metadata(), out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_serial_create(const ooa_adm_serial_config* config, ooa_adm_serial_reader** out,
                                      ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!out) return OOA_INVALID_ARGUMENT;
        ooa_adm_serial_config c{};
        auto status = input(config, c, OOA_END_FIELD(ooa_adm_serial_config, channels));
        if (status != OOA_OK) return status;
        if (c.required_flags & ~(OOA_ADM_MULTI_TRANSPORT | OOA_ADM_MATRIX_CONTROLS | OOA_ADM_SERIAL_FIR |
                                 OOA_ADM_OBJECT_CONTROLS))
            return OOA_UNSUPPORTED;
        ooa::AdmSerialOptions options;
        if (c.required_flags & OOA_ADM_SERIAL_FIR) {
            // On LP64 this field occupies tail padding in the 1.59 config.
            if (c.struct_size < OOA_END_FIELD(ooa_adm_serial_config, matrix_max_delay_samples))
                return OOA_ABI_MISMATCH;
            options.matrix_fir = true;
            options.matrix_max_delay_samples = c.matrix_max_delay_samples;
            c.required_flags = (c.required_flags & ~OOA_ADM_SERIAL_FIR) | OOA_ADM_MATRIX_CONTROLS;
        }
        status = object_options(c, options.object_controls);
        if (status != OOA_OK) return status;
        status = matrix_options(c, options.matrix_variables);
        if (status != OOA_OK) return status;
        if (c.required_flags & OOA_ADM_MULTI_TRANSPORT) {
            if (c.struct_size < OOA_END_FIELD(ooa_adm_serial_config, transport_count)) return OOA_ABI_MISMATCH;
            if (!c.transports || c.transport_count < 2) return OOA_INVALID_ARGUMENT;
            if (c.transport_count > UINT16_MAX) return OOA_LIMIT_EXCEEDED;
            options.transports.reserve(c.transport_count);
            for (uint32_t i = 0; i < c.transport_count; ++i) {
                const auto& t = c.transports[i];
                if (!t.id) return OOA_INVALID_ARGUMENT;
                options.transports.push_back({t.id, t.channels});
            }
        } else if (c.transports || c.transport_count) {
            return OOA_INVALID_ARGUMENT;
        }
        options.sample_rate = c.sample_rate;
        options.channels = c.channels;
        options.epoch = c.epoch;
        if (c.programme_id) options.programme_id = c.programme_id;
        if (c.transport_id) options.transport_id = c.transport_id;
        status = limits_for(c.limits, options.limits);
        if (status != OOA_OK) return status;
        auto handle = std::make_unique<ooa_adm_serial_reader>();
        handle->reader = ooa::AdmSerialReader::create(std::move(options));
        *out = handle.release();
        return OOA_OK;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

void OOA_CALL adm_serial_destroy(ooa_adm_serial_reader* reader) noexcept {
#ifdef OOA_HAVE_ADM
    delete reader;
#endif
}

ooa_status OOA_CALL adm_serial_push(ooa_adm_serial_reader* reader, const uint8_t* xml, uint64_t bytes,
                                    ooa_adm_serial_view* out, ooa_adm_diagnostic* diagnostic) noexcept {
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !out || !xml) return OOA_INVALID_ARGUMENT;
        if (out->struct_size < OOA_END_FIELD(ooa_adm_serial_view, sample_count)) return OOA_ABI_MISMATCH;
        if (bytes > std::string_view{}.max_size()) return OOA_LIMIT_EXCEEDED;
        // A malformed document invalidates the previous header. A call
        // out of sequence leaves the reader and the header intact.
        if (!reader->reader->remaining() && !reader->reader->finished()) reader->current = {};
        reader->current = reader->reader->push({reinterpret_cast<const char*>(xml), static_cast<size_t>(bytes)});
        const auto& h = reader->current.header;
        ooa_adm_serial_view view{};
        view.status = static_cast<uint32_t>(reader->current.status);
        view.type = static_cast<uint32_t>(h.type);
        view.time_reference = static_cast<uint32_t>(h.time_reference);
        view.transport_tracks = h.transport_tracks;
        view.epoch = reader->current.epoch;
        view.counter = h.counter;
        view.start_sample = h.start_sample;
        view.sample_count = h.sample_count;
        view.chunk = h.chunk.value_or(0);
        view.chunk_count = h.chunk_count;
        view.count_to_full_known = h.count_to_full.has_value();
        view.count_to_same_chunk_known = h.count_to_same_chunk.has_value();
        view.count_to_full = h.count_to_full.value_or(0);
        view.count_to_same_chunk = h.count_to_same_chunk.value_or(0);
        view.frame_format_id = h.frame_format_id.c_str();
        view.flow_id = text(h.flow_id);
        view.start = h.start.c_str();
        view.duration = h.duration.c_str();
        view.change_count = h.changes.size();
        view.chunk_element_count = h.chunk_elements.size();
        return output(out, view);
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_read(ooa_adm_serial_reader* reader, const float* pcm, uint32_t max_frames,
                                    ooa_frame** out, ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !out) return OOA_INVALID_ARGUMENT;
        return deliver_serial(*reader, reader->reader->read(pcm, max_frames), out);
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_read_multi(ooa_adm_serial_reader* reader, const ooa_adm_transport_pcm* inputs,
                                          uint32_t count, uint32_t max_frames, ooa_frame** out,
                                          ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !out) return OOA_INVALID_ARGUMENT;
        std::vector<ooa::AdmTransportPcm> blocks;
        const auto status = transport_blocks(inputs, count, blocks);
        if (status != OOA_OK) return status;
        return deliver_serial(*reader, reader->reader->read_multi(blocks, max_frames), out);
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_write(ooa_adm_serial_reader* reader, const float* pcm, uint32_t max_frames,
                                     uint32_t* consumed, ooa_adm_diagnostic* diagnostic) noexcept {
    if (consumed) *consumed = 0;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !consumed) return OOA_INVALID_ARGUMENT;
        *consumed = reader->reader->write(pcm, max_frames);
        return write_status(*reader->reader, *consumed);
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_write_multi(ooa_adm_serial_reader* reader, const ooa_adm_transport_pcm* inputs,
                                           uint32_t count, uint32_t max_frames, uint32_t* consumed,
                                           ooa_adm_diagnostic* diagnostic) noexcept {
    if (consumed) *consumed = 0;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !consumed) return OOA_INVALID_ARGUMENT;
        std::vector<ooa::AdmTransportPcm> blocks;
        const auto status = transport_blocks(inputs, count, blocks);
        if (status != OOA_OK) return status;
        *consumed = reader->reader->write_multi(blocks, max_frames);
        return write_status(*reader->reader, *consumed);
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_pull(ooa_adm_serial_reader* reader, uint32_t max_frames, ooa_frame** out,
                                    ooa_adm_metadata** metadata, ooa_adm_diagnostic* diagnostic) noexcept {
    if (out) *out = nullptr;
    if (metadata) *metadata = nullptr;
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader || !out) return OOA_INVALID_ARGUMENT;
        auto result = reader->reader->pull(max_frames);
        if (!result.frame) return reader->reader->finished() ? OOA_END : OOA_NEED_INPUT;
        // A delayed frame can belong to an earlier input snapshot. Keep the
        // cursor unchanged until all requested host views are ready.
        auto frame = scene_handle(result.frame, result.metadata != nullptr);
        if (metadata && result.metadata) {
            const auto status = snapshot(std::move(result.metadata), metadata);
            if (status != OOA_OK) return status;
        }
        reader->reader->commit_pull();
        *out = frame.release();
        return OOA_OK;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_finish(ooa_adm_serial_reader* reader, ooa_adm_diagnostic* diagnostic) noexcept {
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader) return OOA_INVALID_ARGUMENT;
        reader->reader->finish();
        return OOA_OK;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_remaining(const ooa_adm_serial_reader* reader, uint32_t* count) noexcept {
    if (count) *count = 0;
#ifdef OOA_HAVE_ADM
    if (!reader || !count) return OOA_INVALID_ARGUMENT;
    *count = reader->reader->remaining();
    return OOA_OK;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_serial_set_object_controls(ooa_adm_serial_reader* reader,
                                                   const ooa_adm_object_control* data, uint32_t count,
                                                   ooa_adm_diagnostic* diagnostic) noexcept {
    return diagnose(diagnostic, [&](ooa_adm_diagnostic&) -> ooa_status {
#ifdef OOA_HAVE_ADM
        if (!reader) return OOA_INVALID_ARGUMENT;
        ooa::AdmObjectControls controls;
        const auto rc = read_controls(data, count, controls);
        if (rc != OOA_OK) return rc;
        reader->reader->set_object_controls(std::move(controls));
        return OOA_OK;
#else
        return OOA_UNSUPPORTED;
#endif
    });
}

ooa_status OOA_CALL adm_serial_reset(ooa_adm_serial_reader* reader) noexcept {
#ifdef OOA_HAVE_ADM
    if (!reader) return OOA_INVALID_ARGUMENT;
    reader->reader->reset();
    reader->current = {};
    return OOA_OK;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_serial_metadata(const ooa_adm_serial_reader* reader, ooa_adm_metadata** out) noexcept {
    if (out) *out = nullptr;
#ifdef OOA_HAVE_ADM
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    return snapshot(reader->reader->metadata(), out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_serial_change(const ooa_adm_serial_reader* reader, uint64_t index,
                                      const char** id, uint32_t* status) noexcept {
    if (id) *id = nullptr;
#ifdef OOA_HAVE_ADM
    if (!reader || !id || !status) return OOA_INVALID_ARGUMENT;
    const auto& changes = reader->current.header.changes;
    if (index >= changes.size()) return OOA_NOT_FOUND;
    const auto& change = changes[static_cast<size_t>(index)];
    *id = change.id.c_str();
    *status = static_cast<uint32_t>(change.status);
    return OOA_OK;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_serial_chunk_element(const ooa_adm_serial_reader* reader, uint64_t index,
                                             const char** name) noexcept {
    if (name) *name = nullptr;
#ifdef OOA_HAVE_ADM
    if (!reader || !name) return OOA_INVALID_ARGUMENT;
    const auto& elements = reader->current.header.chunk_elements;
    if (index >= elements.size()) return OOA_NOT_FOUND;
    *name = elements[static_cast<size_t>(index)].c_str();
    return OOA_OK;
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
    v.sample_format = m.floating_point ? OOA_PCM_FLOAT : OOA_PCM_INTEGER;
    v.valid_bits_per_sample = m.valid_bits_per_sample;
    v.diffuse = m.diffuse;
    v.declared_programme_frames_known = m.declared_programme_frames.has_value();
    v.explicit_version_known = m.explicit_version.has_value();
    v.explicit_version = m.explicit_version.value_or(0);
    v.source_frames = m.source_frames;
    v.readable_frames = m.readable_frames;
    v.declared_programme_frames = m.declared_programme_frames.value_or(0);
    v.programme_count = m.programmes.size();
    v.complementary_group_count = m.complementary_groups.size();
    v.xml_carrier = static_cast<uint32_t>(m.xml_carrier);
    v.xml_compressed = m.xml_compressed;
    v.serial_documents = m.serial_documents;
    v.serial_document = m.serial_document;
    v.transport_id = text(m.transport_id);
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
    if (e.matrix_channel_id && out && out->struct_size < OOA_END_FIELD(ooa_adm_binding_view, matrix_term_count))
        return OOA_ABI_MISMATCH;
    if (!e.matrix_blocks.empty() && out && out->struct_size < OOA_END_FIELD(ooa_adm_binding_view, matrix_block_count))
        return OOA_ABI_MISMATCH;
    if (!e.matrix_buses.empty() && out && out->struct_size < OOA_END_FIELD(ooa_adm_binding_view, matrix_bus_count))
        return OOA_ABI_MISMATCH;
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
    v.transport_id = text(e.transport_id);
    v.transport_track = e.transport_track.value_or(0);
    v.matrix_channel_id = text(e.matrix_channel_id);
    v.matrix_term_count = e.matrix_terms.size();
    v.matrix_block_count = e.matrix_blocks.size();
    v.matrix_encode_pack_id = text(e.matrix_encode_pack_id);
    v.matrix_bus_count = e.matrix_buses.size();
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}

#ifdef OOA_HAVE_ADM
namespace {
const ooa::AdmMatrixBus* bus_at(const ooa_adm_metadata* metadata, uint64_t binding, uint64_t index) noexcept {
    if (!metadata || binding >= metadata->data->elements.size()) return nullptr;
    const auto& buses = metadata->data->elements[static_cast<size_t>(binding)].matrix_buses;
    return index < buses.size() ? &buses[static_cast<size_t>(index)] : nullptr;
}

ooa_status write_matrix_term(const std::vector<ooa::AdmMatrixTerm>& terms, uint64_t index,
                             ooa_adm_matrix_term_view* out) noexcept {
    if (index >= terms.size()) return OOA_INVALID_ARGUMENT;
    const auto& t = terms[static_cast<size_t>(index)];
    if (t.delay_samples && out && out->struct_size < OOA_END_FIELD(ooa_adm_matrix_term_view, delay_samples))
        return OOA_ABI_MISMATCH;
    if (t.bus_index && out && out->struct_size < OOA_END_FIELD(ooa_adm_matrix_term_view, bus_index))
        return OOA_ABI_MISMATCH;
    if (t.phase_degrees && out && out->struct_size < OOA_END_FIELD(ooa_adm_matrix_term_view, phase_degrees))
        return OOA_ABI_MISMATCH;
    ooa_adm_matrix_term_view v{};
    v.phase_degrees = t.phase_degrees;
    v.bus_index_known = t.bus_index.has_value();
    v.bus_index = t.bus_index.value_or(0);
    v.channel_id = t.channel_id.c_str();
    v.uid = text(t.uid);
    v.physical_track_known = t.physical_track.has_value();
    v.physical_track = t.physical_track.value_or(0);
    v.chna_row_known = t.chna_row.has_value();
    v.chna_row = t.chna_row.value_or(0);
    v.transport_id = text(t.transport_id);
    v.transport_track = t.transport_track.value_or(0);
    v.gain = t.gain;
    v.delay_samples = t.delay_samples;
    v.coefficient_gain = t.coefficient_gain;
    v.start_coefficient_gain = t.start_coefficient_gain;
    if (t.encoding) {
        const auto& src = *t.encoding;
        v.encoding = {src.channel_id.c_str(), src.decode_term_index, src.coefficient_gain, src.block_gain,
                      src.delay_samples, src.decode_coefficient_gain, src.start_decode_coefficient_gain,
                      src.decode_delay_samples};
    }
    return output(out, v);
}

ooa_status write_matrix_block(const std::vector<ooa::AdmMatrixBlock>& blocks, uint64_t index,
                             ooa_adm_matrix_block_view* out) noexcept {
    if (index >= blocks.size()) return OOA_INVALID_ARGUMENT;
    const auto& b = blocks[static_cast<size_t>(index)];
    ooa_adm_matrix_block_view v{};
    v.first_term = b.first_term;
    v.term_count = b.term_count;
    v.begin_sample = b.gain.begin_sample;
    v.end_sample = b.end_sample;
    v.interpolation_end_sample = b.gain.end_sample;
    v.begin_fraction = {b.gain.begin_fraction.numerator, b.gain.begin_fraction.denominator};
    v.end_fraction = {b.end_fraction.numerator, b.end_fraction.denominator};
    v.interpolation_end_fraction = {b.gain.end_fraction.numerator, b.gain.end_fraction.denominator};
    v.start_gain = b.gain.first;
    v.gain = b.gain.last;
    return output(out, v);
}

} // namespace
#endif

ooa_status OOA_CALL adm_matrix_bus(const ooa_adm_metadata* metadata, uint64_t binding, uint64_t index,
                                   ooa_adm_matrix_bus_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    const auto* bus = bus_at(metadata, binding, index);
    if (!bus) return OOA_INVALID_ARGUMENT;
    ooa_adm_matrix_bus_view v{};
    v.channel_id = bus->channel_id.c_str();
    v.matrix_term_count = bus->matrix_terms.size();
    v.matrix_block_count = bus->matrix_blocks.size();
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_matrix_term(const ooa_adm_metadata* metadata, uint64_t binding, uint64_t index,
                                     ooa_adm_matrix_term_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata || binding >= metadata->data->elements.size()) return OOA_INVALID_ARGUMENT;
    return write_matrix_term(metadata->data->elements[static_cast<size_t>(binding)].matrix_terms, index, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_matrix_bus_term(const ooa_adm_metadata* metadata, uint64_t binding, uint64_t bus_index,
                                         uint64_t index, ooa_adm_matrix_term_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    const auto* bus = bus_at(metadata, binding, bus_index);
    if (!bus) return OOA_INVALID_ARGUMENT;
    return write_matrix_term(bus->matrix_terms, index, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_matrix_block(const ooa_adm_metadata* metadata, uint64_t binding, uint64_t index,
                                     ooa_adm_matrix_block_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata || binding >= metadata->data->elements.size()) return OOA_INVALID_ARGUMENT;
    return write_matrix_block(metadata->data->elements[static_cast<size_t>(binding)].matrix_blocks, index, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_matrix_bus_block(const ooa_adm_metadata* metadata, uint64_t binding, uint64_t bus_index,
                                         uint64_t index, ooa_adm_matrix_block_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    const auto* bus = bus_at(metadata, binding, bus_index);
    if (!bus) return OOA_INVALID_ARGUMENT;
    return write_matrix_block(bus->matrix_blocks, index, out);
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
        if (object.alternative_value_set) v.alternative_value_set = object.alternative_value_set->c_str();
        const auto& table = metadata->data->interactions;
        const auto& key = object.alternative_value_set ? *object.alternative_value_set : object.id;
        if (const auto it = table.find(key); it != table.end())
            for (const auto& [id, control] : it->second)
                v.parameters[static_cast<size_t>(id)] = {1, control.value, control.minimum, control.maximum};
    } else if (kind == OOA_ADM_PACK_PATH && index < e.pack_path.size()) {
        v.id = e.pack_path[static_cast<size_t>(index)].c_str();
    } else return OOA_INVALID_ARGUMENT;
    return output(out, v);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL adm_complementary_group(const ooa_adm_metadata* metadata, uint64_t index,
                                            ooa_adm_complementary_group_view* out) noexcept {
#ifdef OOA_HAVE_ADM
    if (!metadata || index >= metadata->data->complementary_groups.size()) return OOA_INVALID_ARGUMENT;
    const auto i = static_cast<size_t>(index);
    const auto& members = metadata->group_members[i];
    ooa_adm_complementary_group_view v{};
    v.members = members.data();
    v.member_count = members.size();
    v.selected = metadata->data->complementary_groups[i].selected.c_str();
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
    if (direct.cartesian && out && out->struct_size < OOA_END_FIELD(ooa_adm_direct_speaker_view, cartesian_position))
        return OOA_ABI_MISMATCH;
    if (direct.gain_ramp && out && out->struct_size < OOA_END_FIELD(ooa_adm_direct_speaker_view, ramp_first_gain))
        return OOA_ABI_MISMATCH;
    const auto& lock = direct.screen_edge_lock;
    const bool locked = lock.horizontal != ooa::AdmScreenEdge::none || lock.vertical != ooa::AdmScreenEdge::none;
    if (locked && out && out->struct_size < OOA_END_FIELD(ooa_adm_direct_speaker_view, screen_edge_vertical))
        return OOA_ABI_MISMATCH;
    if (direct.requires_cartesian_routing() && out &&
        out->struct_size < OOA_END_FIELD(ooa_adm_direct_speaker_view, z_max))
        return OOA_ABI_MISMATCH;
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
    v.x_min = optional_value(direct.x_min);
    v.x_max = optional_value(direct.x_max);
    v.y_min = optional_value(direct.y_min);
    v.y_max = optional_value(direct.y_max);
    v.z_min = optional_value(direct.z_min);
    v.z_max = optional_value(direct.z_max);
    v.low_pass = optional_value(direct.low_pass);
    v.high_pass = optional_value(direct.high_pass);
    v.common_pack_id = text(direct.common_pack_id);
    v.speaker_labels = labels.data();
    v.speaker_label_count = labels.size();
    if (direct.cartesian) {
        v.cartesian = 1;
        v.cartesian_position = {direct.cartesian->x, direct.cartesian->y, direct.cartesian->z};
    }
    if (const auto& ramp = direct.gain_ramp) {
        v.gain_ramp = 1;
        v.ramp_begin_sample = ramp->begin_sample;
        v.ramp_end_sample = ramp->end_sample;
        v.ramp_begin_fraction = {ramp->begin_fraction.numerator, ramp->begin_fraction.denominator};
        v.ramp_end_fraction = {ramp->end_fraction.numerator, ramp->end_fraction.denominator};
        v.ramp_first_gain = ramp->first;
    }
    v.screen_edge_horizontal = uint32_t(lock.horizontal);
    v.screen_edge_vertical = uint32_t(lock.vertical);
    return output(out, v);
}
} // namespace host
