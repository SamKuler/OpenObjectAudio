// SPDX-License-Identifier: Apache-2.0
#include "adm.hpp"
#ifdef OOA_CLI_ADM
#include "../api/adm_diagnostic.hpp"
#include "native_options.hpp"
#endif
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace cli {
namespace fs = std::filesystem;
using json::array;
using json::object;
using json::value;

bool has_adm_matrix(const ooa_api_v1 &api) {
    return api.abi_minor >= 54 &&
           api.written_size >= offsetof(ooa_api_v1, adm_matrix_term) + sizeof(api.adm_matrix_term) &&
           api.adm_matrix_term;
}
bool has_adm_matrix_timing(const ooa_api_v1 &api) {
    return api.abi_minor >= 55 && has_adm_matrix(api) &&
           api.written_size >= offsetof(ooa_api_v1, adm_matrix_block) + sizeof(api.adm_matrix_block) &&
           api.adm_matrix_block;
}
bool has_adm_matrix_dynamic(const ooa_api_v1 &api) {
    return api.abi_minor >= 57 && has_adm_matrix_timing(api) &&
           api.written_size >= offsetof(ooa_api_v1, adm_matrix_bus_block) + sizeof(api.adm_matrix_bus_block) &&
           api.adm_matrix_bus && api.adm_matrix_bus_term && api.adm_matrix_bus_block;
}
bool has_adm_object_controls(const ooa_api_v1 &api) {
    return api.abi_minor >= 117 && supports(api, OOA_CAP_ADM_READ, OOA_ADM_OBJECT_CONTROLS);
}

namespace {
uint32_t le32(const unsigned char *p) {
    return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
uint64_t le64(const unsigned char *p) { return le32(p) | uint64_t(le32(p + 4)) << 32; }

#ifdef OOA_CLI_ADM
constexpr uint32_t block_frames = 4096;

template <class T> value known(uint32_t present, T v) { return present ? value(v) : value(nullptr); }
value text(const char *s) { return s ? value(s) : value(nullptr); }
value text(const std::optional<std::string> &s) { return s ? value(*s) : value(nullptr); }

const char *status_name(ooa_status s) {
    static constexpr std::array<const char *, 14> errors{
        "", "buffer_too_small", "invalid_argument", "invalid_state", "unsupported", "binding_unresolved",
        "corrupt", "truncated", "limit_exceeded", "dependency_error", "abi_mismatch", "out_of_memory",
        "not_found", "io_error"};
    if (s == OOA_OK) return "ok";
    if (s == OOA_END) return "end";
    return s < 0 && -s < int32_t(errors.size()) ? errors[size_t(-s)] : "unknown";
}
object adm_diagnostic(const ooa_adm_diagnostic &d) {
    static constexpr const char *stages[] = {"container", "xml", "binding", "timeline", "reader"};
    return {{"status", d.status},
            {"status_name", status_name(d.status)},
            {"stage", d.stage < std::size(stages) ? value(stages[d.stage]) : value(d.stage)},
            {"byte_offset", known(d.byte_known, d.byte_offset)},
            {"xml_line", known(d.xml_line_known, d.xml_line)},
            {"xml_column", known(d.xml_column_known, d.xml_column)},
            {"chna_row", known(d.chna_row_known, d.chna_row)},
            {"message", std::string(d.message)}};
}

[[noreturn]] void fail_adm(const ooa_adm_diagnostic &diagnostic, const char *operation) {
    auto row = adm_diagnostic(diagnostic);
    row["type"] = "diagnostic";
    row["operation"] = operation;
    row["format"] = "adm";
    emit(std::cerr, std::move(row));
    throw std::runtime_error(std::string(operation) + ": " + diagnostic.message);
}

ooa::AdmCatalogue read_catalogue(const ooa_api_v1 &api, const AdmRequest &request) {
    auto carrier = ooa::AdmXmlCarrier::none;
    switch (request.xml_selection) {
    case OOA_ADM_SELECT_AXML: carrier = ooa::AdmXmlCarrier::axml; break;
    case OOA_ADM_SELECT_BXML: carrier = ooa::AdmXmlCarrier::bxml; break;
    case OOA_ADM_SELECT_SXML: carrier = ooa::AdmXmlCarrier::sxml; break;
    }
    try {
        if (request.inputs.size() > 1) {
            std::vector<ooa::AdmFileTransport> inputs;
            for (const auto &input : request.inputs) {
                auto stream = std::make_unique<std::ifstream>(input.path, std::ios::binary);
                if (!*stream) throw std::runtime_error("cannot open " + input.path.string());
                inputs.push_back({*input.transport_id, std::move(stream)});
            }
            return ooa::AdmReader::read_multi_catalogue(std::move(inputs));
        }
        const auto &input = request.inputs.front();
        auto catalogue = ooa::AdmReader::read_catalogue(input.path, {}, carrier, input.transport_id);
        if (api.abi_minor < 52) catalogue.transport_id.reset();
        return catalogue;
    } catch (const ooa::AdmReaderError &error) {
        ooa_adm_diagnostic diagnostic{};
        ooa::adm_detail::copy_diagnostic(diagnostic, error.diagnostic(), {}, request.inputs.size() > 1);
        fail_adm(diagnostic, "adm_read_catalogue");
    } catch (const std::bad_alloc &) {
        ooa_adm_diagnostic diagnostic{};
        diagnostic.status = OOA_OUT_OF_MEMORY;
        diagnostic.stage = OOA_ADM_STAGE_READER;
        fail_adm(diagnostic, "adm_read_catalogue");
    }
}

ooa_status OOA_CALL read_at(void *context, uint64_t offset, uint8_t *dst, uint64_t size) {
    auto &file = *static_cast<std::ifstream *>(context);
    constexpr auto most = uint64_t(std::numeric_limits<std::streamsize>::max());
    if (size > most || offset > most) return OOA_IO_ERROR;
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset));
    file.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(size));
    return file && uint64_t(file.gcount()) == size ? OOA_OK : OOA_IO_ERROR;
}

ooa_adm_input open_adm_input(std::ifstream &file, const fs::path &path) {
    file.open(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + path.string());
    std::error_code ec;
    const auto bytes = fs::file_size(path, ec);
    if (ec) throw std::runtime_error("cannot size " + path.string());
    auto input = sized<ooa_adm_input>();
    input.context = &file;
    input.read_at = read_at;
    input.byte_count = bytes;
    return input;
}

ooa_status OOA_CALL emit_transport(void *, const char *id, const char *name, uint32_t tracks, uint32_t uids) noexcept {
    try {
        emit(std::cout, {{"type", "transport"}, {"format", "adm"}, {"id", id}, {"name", text(name)},
                         {"track_count", tracks}, {"uid_count", uids}});
        return OOA_OK;
    } catch (const std::bad_alloc &) {
        return OOA_OUT_OF_MEMORY;
    } catch (...) {
        return OOA_IO_ERROR;
    }
}

// The reader borrows each stream's address until destruction.
class Reader {
  public:
    Reader(const ooa_api_v1 &api, const AdmRequest &request, const std::optional<std::string> &programme)
        : api_(api), files_(request.inputs.size()), reader_(nullptr, api.adm_reader_destroy),
          metadata_(nullptr, api.adm_metadata_release) {
        auto config = sized<ooa_adm_config>();
        config.required_flags = request.xml_selection | request.matrix_controls.flags;
        config.programme_id = programme ? programme->c_str() : nullptr;
        config.epoch = 1;
        std::vector<const char *> chosen;
        for (const auto &id : request.complementary) chosen.push_back(id.c_str());
        config.complementary_objects = chosen.data();
        config.complementary_object_count = static_cast<uint32_t>(chosen.size());
        std::vector<ooa_adm_matrix_variable> variables;
        if (!request.matrix_controls.variables.empty()) {
            variables.reserve(request.matrix_controls.variables.size());
            for (const auto &[name, value] : request.matrix_controls.variables)
                variables.push_back({name.c_str(), value.c_str()});
            config.matrix_variables = variables.data();
            config.matrix_variable_count = static_cast<uint32_t>(variables.size());
        }
        std::vector<ooa_adm_object_control> controls;
        if (!request.object_controls.empty()) {
            controls.reserve(request.object_controls.size());
            for (const auto &[key, value] : request.object_controls)
                controls.push_back({key.first.c_str(), key.second, value});
            config.required_flags |= OOA_ADM_OBJECT_CONTROLS;
            config.object_controls = controls.data();
            config.object_control_count = static_cast<uint32_t>(controls.size());
        }
        diagnostic_ = sized<ooa_adm_diagnostic>();
        ooa_adm_reader *reader = nullptr;
        if (files_.size() == 1) {
            const auto &source = request.inputs.front();
            const auto input = open_adm_input(files_.front(), source.path);
            if (source.transport_id) {
                config.required_flags |= OOA_ADM_SELECT_TRANSPORT;
                config.transport_id = source.transport_id->c_str();
            }
            status_ = api_.adm_reader_open(&input, &config, &reader, &diagnostic_);
        } else {
            std::vector<ooa_adm_file_transport> inputs;
            for (size_t i = 0; i < files_.size(); ++i) {
                const auto &source = request.inputs[i];
                inputs.push_back({source.transport_id->c_str(), open_adm_input(files_[i], source.path)});
            }
            status_ = api_.adm_reader_open_multi(inputs.data(), static_cast<uint32_t>(inputs.size()),
                                                 &config, &reader, &diagnostic_);
        }
        if (status_ != OOA_OK) return;
        reader_.reset(reader);
        refresh_metadata();
    }
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;

    bool opened() const { return status_ == OOA_OK; }
    void require_open() const {
        if (!opened()) fail_adm(diagnostic_, files_.size() == 1 ? "adm_reader_open" : "adm_reader_open_multi");
    }
    const ooa_adm_diagnostic &diagnostic() const { return diagnostic_; }
    const ooa_adm_metadata_view &info() const { return info_; }
    const ooa_adm_metadata *metadata() const { return metadata_.get(); }
    bool refresh_metadata() {
        const auto previous = info_.serial_document;
        ooa_adm_metadata *metadata = nullptr;
        require(api_.adm_reader_metadata(reader_.get(), &metadata), "adm_reader_metadata");
        metadata_.reset(metadata);
        info_ = sized<ooa_adm_metadata_view>();
        require(api_.adm_metadata_info(metadata, &info_), "adm_metadata_info");
        return previous != info_.serial_document;
    }
    // The next block of frames, or null at the end of the readable programme.
    std::unique_ptr<ooa_frame, decltype(ooa_api_v1::frame_release)> read() {
        ooa_frame *frame = nullptr;
        const auto status = api_.adm_reader_read(reader_.get(), block_frames, &frame, &diagnostic_);
        if (status == OOA_END) return {nullptr, api_.frame_release};
        if (status != OOA_OK) fail_adm(diagnostic_, "adm_reader_read");
        return {frame, api_.frame_release};
    }

  private:
    const ooa_api_v1 &api_;
    std::vector<std::ifstream> files_;
    std::unique_ptr<ooa_adm_reader, decltype(ooa_api_v1::adm_reader_destroy)> reader_;
    std::unique_ptr<ooa_adm_metadata, decltype(ooa_api_v1::adm_metadata_release)> metadata_;
    ooa_adm_metadata_view info_{};
    ooa_adm_diagnostic diagnostic_{};
    ooa_status status_{};
};

object programme_row(value id, value name, value start, value end) {
    return {{"type", "programme"}, {"format", "adm"}, {"id", std::move(id)}, {"name", std::move(name)},
            {"start", std::move(start)}, {"end", std::move(end)}};
}
// The complementary groups the presentation reaches, each with its members
// (the default first) and the one presented.
array complementary_groups(const ooa_api_v1 &api, const ooa_adm_metadata *m, uint64_t count) {
    array groups;
    for (uint64_t i = 0; i < count; ++i) {
        auto g = sized<ooa_adm_complementary_group_view>();
        require(api.adm_complementary_group(m, i, &g), "adm_complementary_group");
        array members;
        for (uint64_t j = 0; j < g.member_count; ++j) members.emplace_back(g.members[j]);
        groups.push_back(object{{"members", std::move(members)}, {"selected", g.selected}});
    }
    return groups;
}
object input_row(const ooa_adm_metadata_view &v, const AdmRequest &request, const char *intent) {
    static constexpr const char *carriers[] = {nullptr, "axml", "bxml", "sxml", "serial"};
    return {{"type", "input"},
            {"format", "adm"},
            {"profile", v.profile},
            {"programme", text(v.selected_programme)},
            {"programme_selected", request.programme.has_value()},
            {"intent", intent},
            {"sample_rate", v.sample_rate},
            {"channels", v.channels},
            {"bits_per_sample", v.bits_per_sample},
            {"sample_format", v.sample_format == OOA_PCM_FLOAT ? "float" : "integer"},
            {"valid_bits_per_sample", v.valid_bits_per_sample},
            {"adm_version", known(v.explicit_version_known, v.explicit_version)},
            {"source_frames", v.source_frames},
            {"declared_programme_frames", known(v.declared_programme_frames_known, v.declared_programme_frames)},
            {"readable_frames", v.readable_frames},
            {"programmes", v.programme_count},
            {"elements", v.element_count},
            {"axml_bytes", v.axml_bytes},
            {"xml_carrier", v.xml_carrier < std::size(carriers) ? text(carriers[v.xml_carrier]) : value(nullptr)},
            {"xml_compressed", bool(v.xml_compressed)},
            {"serial_documents", v.serial_documents},
            {"transport_id", v.written_size >= offsetof(ooa_adm_metadata_view, transport_id) + sizeof(v.transport_id)
                                 ? text(v.transport_id) : value(nullptr)},
            {"diffuse", bool(v.diffuse)},
            {"byte_coordinates", "file"},
            {"export_extent", v.diffuse || request.target == "binaural" ? "readable_frames_then_renderer_tail"
                                                                        : "readable_frames"}};
}
// The same track identity describes a direct binding and each matrix input.
void track_source(object &row, const auto &s, bool transport) {
    row["track_uid"] = text(s.uid);
    row["physical_track"] = known(s.physical_track_known, s.physical_track);
    row["chna_row"] = known(s.chna_row_known, s.chna_row);
    if (transport) {
        row["transport_id"] = text(s.transport_id);
        row["transport_track"] = s.transport_track ? value(s.transport_track) : value(nullptr);
    }
}
struct Matrix {
    std::vector<ooa_adm_matrix_term_view> terms; // Borrowed from the metadata snapshot.
    std::vector<ooa_adm_matrix_block_view> blocks;
};
struct Binding {
    object row;
    Matrix matrix;
    struct Bus {
        const char *channel_id;
        Matrix matrix;
    };
    std::vector<Bus> buses;
};
Matrix read_matrix(const ooa_api_v1 &api, const ooa_adm_metadata *m, uint64_t i, uint64_t term_count,
                   uint64_t block_count, std::optional<uint64_t> bus = {}) {
    Matrix matrix;
    for (uint64_t j = 0; j < term_count; ++j) {
        auto term = sized<ooa_adm_matrix_term_view>();
        if (bus)
            require(api.adm_matrix_bus_term(m, i, *bus, j, &term), "adm_matrix_bus_term");
        else
            require(api.adm_matrix_term(m, i, j, &term), "adm_matrix_term");
        matrix.terms.push_back(term);
    }
    for (uint64_t j = 0; j < block_count; ++j) {
        auto block = sized<ooa_adm_matrix_block_view>();
        if (bus)
            require(api.adm_matrix_bus_block(m, i, *bus, j, &block), "adm_matrix_bus_block");
        else
            require(api.adm_matrix_block(m, i, j, &block), "adm_matrix_block");
        matrix.blocks.push_back(block);
    }
    return matrix;
}
Binding binding(const ooa_api_v1 &api, const ooa_adm_metadata *m, uint64_t i, bool multi) {
    auto b = sized<ooa_adm_binding_view>();
    require(api.adm_binding(m, i, &b), "adm_binding");
    array objects, packs;
    for (uint64_t j = 0; j < b.object_path_count; ++j) {
        auto p = sized<ooa_adm_path_view>();
        require(api.adm_binding_path(m, i, OOA_ADM_OBJECT_PATH, j, &p), "adm_binding_path");
        object entry{{"id", p.id},
                     {"occurrence", p.occurrence},
                     {"alternative_value_set", text(p.alternative_value_set)}};
        if (p.written_size >= offsetof(ooa_adm_path_view, parameters) + sizeof(p.parameters)) {
            object parameters;
            for (size_t k = 0; k < adm_parameter_names.size(); ++k) {
                const auto &control = p.parameters[k];
                if (!control.enabled) continue;
                parameters[adm_parameter_names[k]] =
                    object{{"value", control.value},
                           {"minimum", known(std::isfinite(control.minimum), control.minimum)},
                           {"maximum", known(std::isfinite(control.maximum), control.maximum)}};
            }
            if (!parameters.empty()) entry["parameters"] = std::move(parameters);
        }
        objects.emplace_back(std::move(entry));
    }
    for (uint64_t j = 0; j < b.pack_path_count; ++j) {
        auto p = sized<ooa_adm_path_view>();
        require(api.adm_binding_path(m, i, OOA_ADM_PACK_PATH, j, &p), "adm_binding_path");
        packs.emplace_back(p.id);
    }
    object row{{"type", "binding"},
               {"element_id", b.element_id},
               {"signal_id", b.signal_id},
               {"channel_id", text(b.channel_id)},
               {"content_id", text(b.content_id)},
               {"content_occurrence", b.content_occurrence},
               {"pack_instance", b.pack_instance},
               {"slot", b.slot},
               {"object_path", std::move(objects)},
               {"pack_path", std::move(packs)}};
    track_source(row, b, multi);
    Matrix matrix;
    std::vector<Binding::Bus> buses;
    if (b.written_size >= offsetof(ooa_adm_binding_view, matrix_term_count) + sizeof(b.matrix_term_count) &&
        b.matrix_channel_id) {
        if (!has_adm_matrix(api)) throw std::runtime_error("matrix binding requires libooa ABI 1.54");
        row["matrix_channel_id"] = b.matrix_channel_id;
        if (b.written_size >= offsetof(ooa_adm_binding_view, matrix_encode_pack_id) + sizeof(b.matrix_encode_pack_id) &&
            b.matrix_encode_pack_id)
            row["matrix_encode_pack_id"] = b.matrix_encode_pack_id;
        const auto blocks =
            b.written_size >= offsetof(ooa_adm_binding_view, matrix_block_count) + sizeof(b.matrix_block_count)
                ? b.matrix_block_count : 0;
        if (blocks && !has_adm_matrix_timing(api)) throw std::runtime_error("timed matrix requires libooa ABI 1.55");
        matrix = read_matrix(api, m, i, b.matrix_term_count, blocks);
        if (b.written_size >= offsetof(ooa_adm_binding_view, matrix_bus_count) + sizeof(b.matrix_bus_count) &&
            b.matrix_bus_count) {
            if (!has_adm_matrix_dynamic(api)) throw std::runtime_error("dynamic matrix requires libooa ABI 1.57");
            for (uint64_t j = 0; j < b.matrix_bus_count; ++j) {
                auto bus = sized<ooa_adm_matrix_bus_view>();
                require(api.adm_matrix_bus(m, i, j, &bus), "adm_matrix_bus");
                buses.push_back({bus.channel_id, read_matrix(api, m, i, bus.matrix_term_count, bus.matrix_block_count, j)});
            }
        }
    }
    return {std::move(row), std::move(matrix), std::move(buses)};
}
value fraction(ooa_sample_fraction f) {
    return f.numerator ? value(array{f.numerator, f.denominator}) : value(nullptr);
}
void matrix_details(object &row, const ooa_adm_matrix_term_view &term) {
    if (term.written_size >= offsetof(ooa_adm_matrix_term_view, start_coefficient_gain) +
                                 sizeof(term.start_coefficient_gain)) {
        row["delay_samples"] = term.delay_samples;
        row["coefficient_gain"] = term.coefficient_gain;
        row["start_coefficient_gain"] = term.start_coefficient_gain;
    }
    if (term.written_size >= offsetof(ooa_adm_matrix_term_view, encoding) + sizeof(term.encoding) &&
        term.encoding.channel_id) {
        const auto &e = term.encoding;
        row["encoding"] = object{{"channel_id", e.channel_id},
                                 {"decode_term_index", e.decode_term_index},
                                 {"coefficient_gain", e.coefficient_gain},
                                 {"block_gain", e.block_gain},
                                 {"delay_samples", e.delay_samples},
                                 {"decode_coefficient_gain", e.decode_coefficient_gain},
                                 {"start_decode_coefficient_gain", e.start_decode_coefficient_gain},
                                 {"decode_delay_samples", e.decode_delay_samples}};
    }
    if (term.written_size >= offsetof(ooa_adm_matrix_term_view, bus_index) + sizeof(term.bus_index) &&
        term.bus_index_known)
        row["bus_index"] = term.bus_index;
    if (term.written_size >= offsetof(ooa_adm_matrix_term_view, phase_degrees) + sizeof(term.phase_degrees) &&
        term.phase_degrees != 0)
        row["phase_degrees"] = term.phase_degrees;
}
object matrix_block(const ooa_adm_matrix_block_view &b) {
    return {{"first_term", b.first_term}, {"term_count", b.term_count},
            {"begin_sample", b.begin_sample}, {"end_sample", b.end_sample},
            {"interpolation_end_sample", b.interpolation_end_sample},
            {"begin_fraction", fraction(b.begin_fraction)}, {"end_fraction", fraction(b.end_fraction)},
            {"interpolation_end_fraction", fraction(b.interpolation_end_fraction)},
            {"start_gain", b.start_gain}, {"gain", b.gain}};
}
void matrix_rows(const ooa_api_v1 &api, object &row, const Matrix &matrix) {
    auto &inputs = row["matrix_terms"].emplace_array();
    for (const auto &term : matrix.terms) {
        object input{{"channel_id", term.channel_id}, {"gain", term.gain}};
        track_source(input, term, true);
        matrix_details(input, term);
        inputs.emplace_back(std::move(input));
    }
    if (has_adm_matrix_timing(api)) {
        auto &timing = row["matrix_blocks"].emplace_array();
        for (const auto &block : matrix.blocks) timing.emplace_back(matrix_block(block));
    }
}
object binding_row(const ooa_api_v1 &api, Binding source) {
    auto &row = source.row;
    if (row.contains("matrix_channel_id")) matrix_rows(api, row, source.matrix);
    if (!source.buses.empty()) {
        auto &buses = row["matrix_buses"].emplace_array();
        for (const auto &bus : source.buses) {
            object item{{"channel_id", bus.channel_id}};
            matrix_rows(api, item, bus.matrix);
            buses.emplace_back(std::move(item));
        }
    }
    return std::move(row);
}
value optional_double(ooa_adm_optional_double v) { return v.present ? value(v.value) : value(nullptr); }
// screenEdgeLock as [horizontal, vertical], each an edge name or null.
value edge_lock(uint32_t horizontal, uint32_t vertical) {
    static const char* const names[] = {nullptr, "left", "right", "top", "bottom"};
    const auto name = [](uint32_t edge) { return edge && edge < 5 ? value(names[edge]) : value(nullptr); };
    return array{name(horizontal), name(vertical)};
}
value screen(const ooa_adm_screen &s) {
    if (s.kind == OOA_ADM_POLAR_SCREEN)
        return object{{"aspect_ratio", s.aspect_ratio}, {"azimuth", s.azimuth}, {"elevation", s.elevation},
                      {"distance", s.distance}, {"width_azimuth", s.width_azimuth}};
    return object{{"aspect_ratio", s.aspect_ratio}, {"centre", array{s.centre.x, s.centre.y, s.centre.z}},
                  {"width_x", s.width_x}};
}
object endpoint_row(const ooa_endpoint &e) {
    return {{"position", array{e.position.x, e.position.y, e.position.z}}, {"gain", e.gain}};
}
object endpoint_row(const ooa_endpoint &e, const ooa_extent &size, const ooa_adm_object_params *params,
                    double diffuse) {
    auto row = endpoint_row(e);
    row["extent"] = array{size.width, size.height, size.depth};
    value lock;
    if (params && params->channel_lock)
        lock = object{{"max_distance", params->max_distance_known ? value(params->max_distance) : value(nullptr)}};
    row["channel_lock"] = std::move(lock);
    row["divergence"] = params ? array{params->divergence, params->azimuth_range} : array{0.0, 0.0};
    array zones;
    for (uint32_t i = 0; params && i < params->zones.count; ++i) {
        const auto* bytes = static_cast<const unsigned char*>(params->zones.data) + std::size_t(i) * params->zones.stride;
        const auto& z = *reinterpret_cast<const ooa_adm_zone*>(bytes);
        if (z.kind == OOA_ADM_POLAR_ZONE)
            zones.push_back(object{{"min_elevation", z.min_elevation}, {"max_elevation", z.max_elevation},
                                   {"min_azimuth", z.min_azimuth}, {"max_azimuth", z.max_azimuth}});
        else
            zones.push_back(object{{"min_x", z.min_x}, {"max_x", z.max_x}, {"min_y", z.min_y},
                                   {"max_y", z.max_y}, {"min_z", z.min_z}, {"max_z", z.max_z}});
    }
    row["zone_exclusion"] = std::move(zones);
    row["screen_ref"] = params && params->screen_ref && params->reference_screen ? screen(*params->reference_screen)
                                                                                 : value(nullptr);
    row["screen_edge_lock"] = params ? edge_lock(params->screen_edge_horizontal, params->screen_edge_vertical)
                                     : edge_lock(0, 0);
    row["diffuse"] = diffuse;
    return row;
}
// A frame's scene: PCM signals, speaker and HOA elements, ADM polar and
// Cartesian updates with their exact fractional times, and DirectSpeakers fields.
object frame_row(const ooa_api_v1 &api, const ooa_frame *frame, const ooa_frame_info &f) {
    array signals, elements, updates, direct;
    for (uint32_t i = 0; i < f.signal_count; ++i) {
        auto s = sized<ooa_signal_view>();
        require(api.frame_signal(frame, i, &s), "frame_signal");
        signals.emplace_back(s.signal_id);
    }
    for (uint32_t i = 0; i < f.element_count; ++i) {
        auto e = sized<ooa_element_view>();
        require(api.frame_element(frame, i, &e), "frame_element");
        array ids;
        for (uint32_t j = 0; j < e.signal_count; ++j) ids.emplace_back(e.signal_ids[j]);
        elements.push_back(object{{"id", e.element_id}, {"kind", e.kind}, {"signals", std::move(ids)},
                                  {"speakers", speaker_list(e.speakers)}});
        if (e.kind == OOA_HOA) {
            static constexpr const char *names[] = {"n3d", "sn3d", "fuma"};
            auto &element = elements.back().as_object();
            element["hoa_normalization"] = e.hoa_normalization < std::size(names) ? names[e.hoa_normalization] : "unknown";
            if (e.written_size >= offsetof(ooa_element_view, hoa_nfc_ref_dist) + sizeof(e.hoa_nfc_ref_dist))
                element["nfc_ref_dist"] = e.hoa_nfc_ref_dist;
            array components;
            const auto *data = static_cast<const unsigned char *>(e.hoa_components.data);
            for (uint32_t j = 0; j < e.hoa_components.count; ++j) {
                const auto &c = *reinterpret_cast<const ooa_hoa_component *>(data + size_t(j) * e.hoa_components.stride);
                const auto n = static_cast<int>(c.order);
                components.emplace_back(object{{"signal_id", e.signal_ids[j]}, {"order", c.order},
                                               {"degree", c.degree}, {"acn", n * (n + 1) + c.degree}});
            }
            element["hoa_components"] = std::move(components);
        }
        if (e.kind != OOA_ADM_DIRECT_SPEAKER) continue;
        auto d = sized<ooa_adm_direct_speaker_view>();
        require(api.adm_direct_speaker(frame, i, &d), "adm_direct_speaker");
        array labels;
        for (uint64_t j = 0; j < d.speaker_label_count; ++j) labels.emplace_back(d.speaker_labels[j]);
        value ramp;
        if (d.gain_ramp)
            ramp = object{{"begin_sample", d.ramp_begin_sample}, {"end_sample", d.ramp_end_sample},
                          {"begin_fraction", fraction(d.ramp_begin_fraction)},
                          {"end_fraction", fraction(d.ramp_end_fraction)}, {"first_gain", d.ramp_first_gain}};
        value cartesian;
        if (d.cartesian)
            cartesian = array{d.cartesian_position.x, d.cartesian_position.y, d.cartesian_position.z};
        direct.push_back(object{{"element_id", e.element_id},
                                {"signal_id", d.signal_id},
                                {"azimuth", d.azimuth},
                                {"elevation", d.elevation},
                                {"distance", d.distance},
                                {"gain", d.gain},
                                {"azimuth_min", optional_double(d.azimuth_min)},
                                {"azimuth_max", optional_double(d.azimuth_max)},
                                {"elevation_min", optional_double(d.elevation_min)},
                                {"elevation_max", optional_double(d.elevation_max)},
                                {"distance_min", optional_double(d.distance_min)},
                                {"distance_max", optional_double(d.distance_max)},
                                {"low_pass", optional_double(d.low_pass)},
                                {"high_pass", optional_double(d.high_pass)},
                                {"common_pack_id", text(d.common_pack_id)},
                                {"speaker_labels", std::move(labels)},
                                {"cartesian", std::move(cartesian)},
                                {"gain_ramp", std::move(ramp)},
                                {"screen_edge_lock", edge_lock(d.screen_edge_horizontal, d.screen_edge_vertical)}});
        if (d.written_size >= offsetof(ooa_adm_direct_speaker_view, z_max) + sizeof(d.z_max)) {
            auto &speaker = direct.back().as_object();
            speaker["x_min"] = optional_double(d.x_min);
            speaker["x_max"] = optional_double(d.x_max);
            speaker["y_min"] = optional_double(d.y_min);
            speaker["y_max"] = optional_double(d.y_max);
            speaker["z_min"] = optional_double(d.z_min);
            speaker["z_max"] = optional_double(d.z_max);
        }
    }
    for (uint32_t i = 0; i < f.update_count; ++i) {
        auto u = sized<ooa_update_view>();
        require(api.frame_update(frame, i, &u), "frame_update");
        object row{{"element_id", u.element_id},
                   {"kind", u.kind},
                   {"activation", u.activation},
                   {"begin_sample", known(u.absolute_time_known, u.begin_sample)},
                   {"end_sample", known(u.absolute_time_known, u.end_sample)},
                   {"first", endpoint_row(u.first)},
                   {"last", endpoint_row(u.last)}};
        if (u.kind == OOA_ADM_POLAR || u.kind == OOA_ADM_CARTESIAN) {
            row["first"] = endpoint_row(u.first, u.first_extent, u.first_params, u.first_diffuse);
            row["last"] = endpoint_row(u.last, u.last_extent, u.last_params, u.last_diffuse);
            row["begin_fraction"] = fraction(u.begin_fraction);
            row["end_fraction"] = fraction(u.end_fraction);
        }
        updates.emplace_back(std::move(row));
    }
    return {{"type", "frame"},
            {"epoch", f.epoch},
            {"start_sample", f.start_sample},
            {"sample_count", f.sample_count},
            {"sample_rate", f.sample_rate},
            {"codec_valid", valid_range(f.codec_valid)},
            {"signals", std::move(signals)},
            {"elements", std::move(elements)},
            {"updates", std::move(updates)},
            {"direct_speakers", std::move(direct)}};
}

// Report rows go to stdout, or to a file published with the other outputs.
class Report {
  public:
    Report(const AdmRequest &request, bool inspect) {
        if (request.output.empty()) return;
        outputs_ = std::make_unique<Outputs>(request.output, request.overwrite);
        const fs::path path = inspect ? request.output : request.output + ".jsonl";
        const auto check_output = [&](const fs::path &target) {
            if (!fs::exists(target)) return;
            for (const auto &input : request.inputs)
                if (fs::equivalent(target, input.path)) throw std::runtime_error("output aliases input");
        };
        check_output(path);
        if (!inspect) check_output(request.output);
        file_.exceptions(std::ios::badbit | std::ios::failbit);
        file_.open(outputs_->stage(path));
        out_ = &file_;
    }
    std::ostream &out() { return *out_; }
    Outputs &outputs() { return *outputs_; }
    void publish() {
        if (!outputs_) return;
        file_.close();
        outputs_->publish();
    }

  private:
    std::unique_ptr<Outputs> outputs_;
    std::ofstream file_;
    std::ostream *out_{&std::cout};
};

// Renders the selected programme through the scene renderer into one WAVE
// file in the renderer's speaker order: exactly the readable frames, or for a
// diffuse programme, which needs decorrelation, and for binaural output, the
// readable frames' output (delayed by the renderer) and then the renderer's
// tail.
class Render {
  public:
    Render(const ooa_api_v1 &api, const AdmRequest &request, const ooa_adm_metadata_view &info, Report &report)
        : api_(api), report_(report), renderer_(nullptr, api.renderer_destroy),
          playback_distance_m_(request.hoa_playback_distance_m) {
        const auto [layout, channels] = targets.at(request.target);
        const bool binaural = layout == OOA_BINAURAL;
        if (binaural && info.sample_rate != 48000)
            throw std::runtime_error("binaural rendering takes 48 kHz; this file has " +
                                     std::to_string(info.sample_rate) + " Hz");
        auto config = sized<ooa_render_config>();
        config.profile = OOA_SCENE_PROFILE;
        config.sample_rate = info.sample_rate;
        config.epoch = 1;
        config.layout = layout;
        config.decorrelation = info.diffuse;
        config.required_flags = request.cartesian.render_flags;
        if (playback_distance_m_) {
            config.required_flags |= OOA_RENDER_HOA_NFC;
            config.hoa_playback_distance_m = playback_distance_m_;
        }
        const std::string filters = request.binaural_filters.empty() ? "oar-ambient" : request.binaural_filters;
        if (binaural) config.binaural_filters = filters.c_str();
        ooa_renderer *renderer = nullptr;
        check(api_.renderer_create(&config, &renderer), "renderer_create");
        renderer_.reset(renderer);
        array speakers;
        std::vector<uint32_t> roles;
        for (uint32_t i = 0; i < channels; ++i) {
            if (binaural) {
                speakers.push_back(ear(i));
                continue;
            }
            auto v = sized<ooa_speaker_view>();
            check(api_.renderer_speaker(renderer, i, &v), "renderer_speaker");
            speakers.push_back(speaker(v.speaker));
            roles.push_back(v.speaker.role);
        }
        const auto mask = binaural ? 0 : ordered_mask(roles);
        planes_.assign(channels, std::vector<float>(block_frames));
        segment_ = request.output;
        wave_ = std::make_unique<WaveFile>(report.outputs().stage(segment_), static_cast<int>(info.sample_rate),
                                           static_cast<int>(channels), mask);
        emit(report_.out(), {{"type", "segment"},
                             {"config", 1},
                             {"file", segment_.filename().string()},
                             {"channels", channels},
                             {"rate", info.sample_rate},
                             {"wave_mask", channels > 2 ? mask : 0},
                             {"speakers", std::move(speakers)},
                             {"signal_ids", nullptr},
                             {"target", request.target},
                             {"render_profile", "scene"},
                             {"adm_cartesian", request.cartesian.name},
                             {"decorrelation", bool(info.diffuse)},
                             {"hoa_playback_distance_m", playback_distance_m_ ? value(playback_distance_m_) : value(nullptr)},
                             {"binaural_filters", binaural ? value(filters) : value(nullptr)},
                             {"input_profile", info.profile},
                             {"programme", text(info.selected_programme)}});
    }
    void frame(const ooa_frame *frame, object row) {
        std::vector<float *> outputs;
        for (auto &p : planes_) outputs.push_back(p.data());
        auto buffer = sized<ooa_audio_buffer>();
        buffer.channel_count = static_cast<uint32_t>(outputs.size());
        buffer.planes = outputs.data();
        buffer.frame_capacity = block_frames;
        auto result = sized<ooa_render_result>();
        check(api_.renderer_process(renderer_.get(), frame, &buffer, &result), "renderer_process", &row);
        const auto begin = result.codec_valid.begin_known ? result.codec_valid.begin : 0;
        const auto end = result.codec_valid.end_known ? result.codec_valid.end : result.output_frames;
        array slices;
        if (end > begin) {
            std::vector<Plane> view;
            for (auto *p : outputs) view.push_back({p, 1});
            slices.push_back(object{{"source_sample", result.start_sample + begin},
                                    {"output_sample", wave_->samples()},
                                    {"samples", end - begin}});
            wave_->append(view, begin, end - begin);
        }
        row["render"] = object{{"start_sample", result.start_sample},
                               {"output_frames", result.output_frames},
                               {"codec_valid", valid_range(result.codec_valid)},
                               {"delay_samples", result.delay_samples}};
        row["written"] = std::move(slices);
        emit(report_.out(), std::move(row));
    }
    int64_t finish() {
        auto result = sized<ooa_render_result>();
        const auto status = api_.renderer_drain(renderer_.get(), &result);
        if (status == OOA_NEED_OUTPUT) {
            // The tail of a decorrelating or binaural renderer follows the last frame.
            for (auto &p : planes_) p.resize(std::max<std::size_t>(p.size(), result.required_frames));
            std::vector<float *> outputs;
            for (auto &p : planes_) outputs.push_back(p.data());
            auto buffer = sized<ooa_audio_buffer>();
            buffer.channel_count = static_cast<uint32_t>(outputs.size());
            buffer.planes = outputs.data();
            buffer.frame_capacity = result.required_frames;
            auto tail = sized<ooa_render_result>();
            check(api_.renderer_drain_audio(renderer_.get(), &buffer, &tail), "renderer_drain_audio");
            std::vector<Plane> view;
            for (auto *p : outputs) view.push_back({p, 1});
            emit(report_.out(), {{"type", "tail"},
                                 {"start_sample", tail.start_sample},
                                 {"output_sample", wave_->samples()},
                                 {"samples", tail.output_frames},
                                 {"delay_samples", tail.delay_samples}});
            wave_->append(view, 0, tail.output_frames);
            tail_ = tail.output_frames;
            if (api_.renderer_drain(renderer_.get(), &result) != OOA_END) throw std::runtime_error("renderer_drain");
        } else if (status != OOA_END)
            check(status, "renderer_drain");
        wave_->close();
        emit(report_.out(), {{"type", "segment_end"}, {"file", segment_.filename().string()}, {"samples", wave_->samples()}});
        return wave_->samples();
    }
    uint32_t tail_samples() const { return tail_; }

  private:
    void check(ooa_status status, const char *operation, const object *frame = nullptr) {
        if (status == OOA_OK) return;
        auto d = sized<ooa_diagnostic>();
        if (renderer_ && api_.renderer_diagnostic(renderer_.get(), &d) == OOA_OK) {
            auto row = diagnostic(d);
            row["operation"] = operation;
            row["format"] = "adm";
            if (status == OOA_UNSUPPORTED && frame && !playback_distance_m_) {
                for (const auto &element : frame->at("elements").as_array()) {
                    const auto *radius = element.as_object().if_contains("nfc_ref_dist");
                    if (radius && radius->as_double() > 0) {
                        row["hint"] = "HOA with positive nfcRefDist requires --hoa-playback-distance METRES";
                        break;
                    }
                }
            }
            emit(std::cerr, std::move(row));
        }
        require(status, operation);
    }
    const ooa_api_v1 &api_;
    Report &report_;
    std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)> renderer_;
    double playback_distance_m_;
    std::vector<std::vector<float>> planes_;
    std::unique_ptr<WaveFile> wave_;
    fs::path segment_;
    uint32_t tail_ = 0; // Samples after the readable frames' output.
};
#endif // OOA_CLI_ADM
} // namespace

bool adm_wave(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    unsigned char head[12];
    if (!file.read(reinterpret_cast<char *>(head), sizeof head)) return false;
    const std::string_view form(reinterpret_cast<const char *>(head), 4);
    if ((form != "RIFF" && form != "RF64" && form != "BW64") ||
        std::string_view(reinterpret_cast<const char *>(head + 8), 4) != "WAVE")
        return false;
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) return false;
    // RF64 and BW64 give 64-bit chunk sizes in ds64: the data chunk's directly,
    // others through its table. The walk is bounded by the file and a chunk count.
    std::map<std::string, uint64_t, std::less<>> sizes;
    uint64_t offset = 12;
    for (unsigned chunks = 0; chunks < 4096 && offset + 8 <= size; ++chunks) {
        unsigned char header[8];
        file.clear();
        file.seekg(static_cast<std::streamoff>(offset));
        if (!file.read(reinterpret_cast<char *>(header), sizeof header)) return false;
        const std::string id(reinterpret_cast<const char *>(header), 4);
        if (id == "axml" || id == "bxml" || id == "sxml" || id == "chna") return true;
        uint64_t length = le32(header + 4);
        if (id == "ds64" && chunks == 0 && length >= 28 && form != "RIFF") {
            std::vector<unsigned char> ds64(static_cast<size_t>(std::min<uint64_t>(length, 28 + 64 * 12)));
            if (!file.read(reinterpret_cast<char *>(ds64.data()), static_cast<std::streamsize>(ds64.size())))
                return false;
            sizes["data"] = le64(ds64.data() + 8);
            const auto entries = std::min<uint64_t>(le32(ds64.data() + 24), (ds64.size() - 28) / 12);
            for (uint64_t i = 0; i < entries; ++i) {
                const auto *entry = ds64.data() + 28 + 12 * i;
                sizes.emplace(std::string(reinterpret_cast<const char *>(entry), 4), le64(entry + 4));
            }
        } else if (length == 0xFFFFFFFF && form != "RIFF") {
            const auto found = sizes.find(id);
            if (found == sizes.end()) return false;
            length = found->second;
        }
        if (length > size) return false;
        offset += 8 + length + (length & 1);
    }
    return false;
}

#ifdef OOA_CLI_ADM
void adm_transports(const ooa_api_v1 &api, const AdmRequest &request) {
    std::ifstream file;
    const auto input = open_adm_input(file, request.inputs.front().path);
    auto diagnostic = sized<ooa_adm_diagnostic>();
    if (api.adm_file_transports(&input, nullptr, emit_transport, nullptr, &diagnostic) != OOA_OK)
        fail_adm(diagnostic, "adm_file_transports");
}

void adm_programmes(const ooa_api_v1 &api, const AdmRequest &request) {
    const auto catalogue = read_catalogue(api, request);
    const auto describe = [&](const std::optional<std::string> &id, object row) {
        row["default"] = id == catalogue.default_programme;
        row["transport_id"] = text(catalogue.transport_id);
        // Each programme is opened as render or inspect would open it.
        Reader selected(api, request, id);
        const bool readable = selected.opened();
        const auto &info = selected.info();
        row["readable"] = readable;
        row["elements"] = readable ? value(info.element_count) : value(nullptr);
        row["readable_frames"] = readable ? value(info.readable_frames) : value(nullptr);
        if (id) {
            row["declared_programme_frames"] =
                readable ? known(info.declared_programme_frames_known, info.declared_programme_frames) : value(nullptr);
        }
        row["diagnostic"] = readable ? value(nullptr) : value(adm_diagnostic(selected.diagnostic()));
        emit(std::cout, std::move(row));
    };
    if (catalogue.programmes.empty())
        describe(std::nullopt, programme_row(nullptr, nullptr, nullptr, nullptr));
    for (const auto &p : catalogue.programmes)
        describe(p.id, programme_row(value(p.id), value(p.name), text(p.start), text(p.end)));
}

void adm_tracks(const ooa_api_v1 &api, const AdmRequest &request) {
    const auto catalogue = read_catalogue(api, request);
    const bool multi = request.inputs.size() > 1;
    // Each physical track with the bindings that every readable programme makes to it.
    std::vector<array> bindings(catalogue.channels);
    array details;
    const auto collect = [&](const std::optional<std::string> &programme) {
        Reader selected(api, request, programme);
        if (!selected.opened()) {
            details.push_back(object{{"type", "programme_unreadable"}, {"format", "adm"},
                                     {"transport_id", text(catalogue.transport_id)},
                                     {"programme", text(programme)},
                                     {"diagnostic", adm_diagnostic(selected.diagnostic())}});
            return;
        }
        const auto add_track = [&](object row) {
            const auto track = row.at("physical_track");
            if (!track.is_number()) return; // A silent slot occupies no track.
            const auto index = track.to_number<uint64_t>();
            if (index < 1 || index > bindings.size()) throw std::runtime_error("binding names a track beyond the file");
            row.erase("type");
            row["programme"] = text(programme);
            bindings[index - 1].push_back(std::move(row));
        };
        const auto add_matrix = [&](object row, const Matrix &matrix) {
            const auto add_input = [&](const ooa_adm_matrix_term_view &term) {
                auto input = row;
                track_source(input, term, multi);
                input["input_channel_id"] = term.channel_id;
                input["gain"] = term.gain;
                matrix_details(input, term);
                add_track(std::move(input));
            };
            if (matrix.blocks.empty()) {
                for (const auto &term : matrix.terms) add_input(term);
            } else {
                for (const auto &block : matrix.blocks) {
                    row["matrix_block"] = matrix_block(block);
                    for (uint64_t j = 0; j < block.term_count; ++j) add_input(matrix.terms.at(block.first_term + j));
                }
            }
        };
        for (uint64_t i = 0; i < selected.info().element_count; ++i) {
            auto source = binding(api, selected.metadata(), i, multi);
            if (source.matrix.terms.empty()) {
                add_track(std::move(source.row)); // Direct or already mixed.
            } else if (source.buses.empty()) {
                add_matrix(std::move(source.row), source.matrix);
            } else {
                // The two stages run on independent timelines. Report each physical
                // tap with its bus, and the full routing once per output.
                for (size_t j = 0; j < source.buses.size(); ++j) {
                    auto row = source.row;
                    row["bus_index"] = j;
                    row["bus_channel_id"] = source.buses[j].channel_id;
                    add_matrix(std::move(row), source.buses[j].matrix);
                }
                source.row["programme"] = text(programme);
                details.emplace_back(binding_row(api, std::move(source)));
            }
        }
    };
    if (catalogue.programmes.empty()) collect(std::nullopt);
    for (const auto &p : catalogue.programmes) collect(p.id);
    for (uint32_t i = 0; i < catalogue.channels; ++i) {
        object row{{"type", "track"},
                   {"format", "adm"},
                   {"transport_id", text(catalogue.transport_id)},
                   {"track", i + 1},
                   {"codec", "pcm"},
                   {"bits_per_sample", catalogue.bits_per_sample},
                   {"sample_rate", catalogue.sample_rate},
                   {"frames", catalogue.source_frames}};
        if (multi) {
            const auto *source = bindings[i].empty() ? nullptr : &bindings[i].front().as_object();
            row["transport_id"] = source ? source->at("transport_id") : value(nullptr);
            row["transport_track"] = source ? source->at("transport_track") : value(nullptr);
        }
        row["bindings"] = std::move(bindings[i]);
        emit(std::cout, std::move(row));
    }
    for (auto &row : details) emit(std::cout, std::move(row.as_object()));
}

void adm_consume(const ooa_api_v1 &api, const AdmRequest &request) {
    const bool inspect = request.command == "inspect";
    const char *operation = inspect ? "inspect" : "render";
    if (!inspect && !targets.contains(request.target)) throw std::runtime_error("unknown target layout");
    constexpr auto group_end = offsetof(ooa_api_v1, adm_complementary_group) + sizeof(api.adm_complementary_group);
    if (!request.complementary.empty() && (api.written_size < group_end || !api.adm_complementary_group))
        throw std::runtime_error("--complementary requires a libooa with adm_complementary_group");
    Reader file(api, request, request.programme);
    file.require_open();
    Report report(request, inspect);
    const auto &info = file.info();
    auto input = input_row(info, request, operation);
    input["complementary_groups"] = complementary_groups(api, file.metadata(), info.complementary_group_count);
    emit(report.out(), std::move(input));
    for (uint64_t i = 0; i < info.programme_count; ++i) {
        auto p = sized<ooa_adm_programme_view>();
        require(api.adm_programme(file.metadata(), i, &p), "adm_programme");
        auto row = programme_row(p.id, p.name, text(p.start), text(p.end));
        row["selected"] = info.selected_programme && std::string_view(info.selected_programme) == p.id;
        emit(report.out(), std::move(row));
    }
    const bool multi = request.inputs.size() > 1;
    const bool serial_controls = info.serial_documents > 1 && has_adm_object_controls(api);
    std::map<uint64_t, object> serial_bindings;
    for (uint64_t i = 0; i < info.element_count; ++i) {
        auto row = binding_row(api, binding(api, file.metadata(), i, multi));
        if ((info.serial_documents > 1 && row.contains("matrix_blocks")) ||
            (serial_controls && !row.at("object_path").as_array().empty()))
            serial_bindings.emplace(i, row);
        emit(report.out(), std::move(row));
    }
    std::optional<Render> render;
    if (!inspect) render.emplace(api, request, info, report);
    uint64_t frames = 0, samples = 0;
    while (auto frame = file.read()) {
        auto f = sized<ooa_frame_info>();
        require(api.frame_info(frame.get(), &f), "frame_info");
        auto row = frame_row(api, frame.get(), f);
        // A new SXML snapshot can change the mix or grant and revoke object controls.
        if (!serial_bindings.empty() && frames && file.refresh_metadata()) {
            array matrices, objects;
            for (auto &[index, previous] : serial_bindings) {
                auto current = binding_row(api, binding(api, file.metadata(), index, multi));
                if (current == previous) continue;
                previous = current;
                auto &changes = current.contains("matrix_blocks") ? matrices : objects;
                changes.emplace_back(std::move(current));
            }
            if (!matrices.empty() || !objects.empty()) row["serial_document"] = info.serial_document;
            if (!matrices.empty()) row["matrix_bindings"] = std::move(matrices);
            if (!objects.empty()) row["object_bindings"] = std::move(objects);
        }
        ++frames;
        samples += f.sample_count;
        if (render)
            render->frame(frame.get(), std::move(row));
        else
            emit(report.out(), std::move(row));
    }
    const auto exported = render ? render->finish() : 0;
    if (render && uint64_t(exported) != info.readable_frames + render->tail_samples())
        throw std::runtime_error("rendered sample count differs from the readable frames and tail");
    emit(report.out(), {{"type", "end"}, {"frames", frames}, {"samples", samples}, {"exported_samples", exported}});
    report.publish();
}
#endif // OOA_CLI_ADM
} // namespace cli
