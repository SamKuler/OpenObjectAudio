// SPDX-License-Identifier: Apache-2.0
#include "adm.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace cli {
namespace fs = std::filesystem;
using json::array;
using json::object;
using json::value;

namespace {
// The CLI's render targets that the scene renderer may accept for ADM content;
// the renderer decides which layouts each kind of element supports.
const std::map<std::string, std::pair<uint32_t, unsigned>> targets{
    {"2.0", {OOA_STEREO, 2}},           {"5.1", {OOA_5_1, 6}},
    {"5.1.2", {OOA_5_1_2_TOP_SIDE, 8}}, {"5.1.2-top-front", {OOA_5_1_2_TOP_FRONT, 8}},
    {"5.1.4", {OOA_5_1_4, 10}},         {"7.1", {OOA_7_1, 8}},
    {"7.1.2", {OOA_7_1_2_TOP_SIDE, 10}}, {"7.1.4", {OOA_7_1_4, 12}},
    {"9.1.6", {OOA_9_1_6, 16}}};
constexpr uint32_t block_frames = 4096;

template <class T> value known(uint32_t present, T v) { return present ? value(v) : value(nullptr); }
value text(const char *s) { return s ? value(s) : value(nullptr); }
uint32_t le32(const unsigned char *p) {
    return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
uint64_t le64(const unsigned char *p) { return le32(p) | uint64_t(le32(p + 4)) << 32; }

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

ooa_status OOA_CALL read_at(void *context, uint64_t offset, uint8_t *dst, uint64_t size) {
    auto &file = *static_cast<std::ifstream *>(context);
    constexpr auto most = uint64_t(std::numeric_limits<std::streamsize>::max());
    if (size > most || offset > most) return OOA_IO_ERROR;
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset));
    file.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(size));
    return file && uint64_t(file.gcount()) == size ? OOA_OK : OOA_IO_ERROR;
}

// One opened programme: its reader, metadata handle and the file it reads.
class Reader {
  public:
    Reader(const ooa_api_v1 &api, const fs::path &path, const std::optional<std::string> &programme, uint64_t epoch)
        : api_(api), file_(path, std::ios::binary) {
        if (!file_) throw std::runtime_error("cannot open " + path.string());
        std::error_code ec;
        const auto bytes = fs::file_size(path, ec);
        if (ec) throw std::runtime_error("cannot size " + path.string());
        auto input = sized<ooa_adm_input>();
        input.context = &file_;
        input.read_at = read_at;
        input.byte_count = bytes;
        auto config = sized<ooa_adm_config>();
        config.programme_id = programme ? programme->c_str() : nullptr;
        config.epoch = epoch;
        diagnostic_ = sized<ooa_adm_diagnostic>();
        status_ = api_.adm_reader_open(&input, &config, &reader_, &diagnostic_);
        if (status_ != OOA_OK) return;
        require(api_.adm_reader_metadata(reader_, &metadata_), "adm_reader_metadata");
        info_ = sized<ooa_adm_metadata_view>();
        require(api_.adm_metadata_info(metadata_, &info_), "adm_metadata_info");
    }
    ~Reader() {
        api_.adm_metadata_release(metadata_);
        api_.adm_reader_destroy(reader_);
    }
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;

    bool opened() const { return status_ == OOA_OK; }
    // Reports the failure of open or of a later call and stops the command.
    [[noreturn]] void fail(const char *operation) const {
        auto row = adm_diagnostic(diagnostic_);
        row["type"] = "diagnostic";
        row["operation"] = operation;
        row["format"] = "adm";
        emit(std::cerr, std::move(row));
        throw std::runtime_error(std::string(operation) + ": " + diagnostic_.message);
    }
    void require_open() const {
        if (!opened()) fail("adm_reader_open");
    }
    const ooa_adm_diagnostic &diagnostic() const { return diagnostic_; }
    const ooa_adm_metadata_view &info() const { return info_; }
    const ooa_adm_metadata *metadata() const { return metadata_; }
    // The next block of frames, or null at the end of the readable programme.
    std::unique_ptr<ooa_frame, decltype(ooa_api_v1::frame_release)> read() {
        ooa_frame *frame = nullptr;
        const auto status = api_.adm_reader_read(reader_, block_frames, &frame, &diagnostic_);
        if (status == OOA_END) return {nullptr, api_.frame_release};
        if (status != OOA_OK) fail("adm_reader_read");
        return {frame, api_.frame_release};
    }

  private:
    const ooa_api_v1 &api_;
    std::ifstream file_;
    ooa_adm_reader *reader_{};
    ooa_adm_metadata *metadata_{};
    ooa_adm_metadata_view info_{};
    ooa_adm_diagnostic diagnostic_{};
    ooa_status status_{};
};

array programme_list(const ooa_api_v1 &api, const ooa_adm_metadata *m, uint64_t count) {
    array ids;
    for (uint64_t i = 0; i < count; ++i) {
        auto p = sized<ooa_adm_programme_view>();
        require(api.adm_programme(m, i, &p), "adm_programme");
        ids.emplace_back(p.id);
    }
    return ids;
}
object programme_row(const ooa_adm_programme_view &p) {
    return {{"type", "programme"}, {"format", "adm"}, {"id", p.id}, {"name", p.name},
            {"start", text(p.start)},  {"end", text(p.end)}};
}
object input_row(const ooa_adm_metadata_view &v, const AdmRequest &request, const char *intent) {
    return {{"type", "input"},
            {"format", "adm"},
            {"profile", v.profile},
            {"programme", text(v.selected_programme)},
            {"programme_selected", request.programme.has_value()},
            {"intent", intent},
            {"sample_rate", v.sample_rate},
            {"channels", v.channels},
            {"bits_per_sample", v.bits_per_sample},
            {"adm_version", known(v.explicit_version_known, v.explicit_version)},
            {"source_frames", v.source_frames},
            {"declared_programme_frames", known(v.declared_programme_frames_known, v.declared_programme_frames)},
            {"readable_frames", v.readable_frames},
            {"programmes", v.programme_count},
            {"elements", v.element_count},
            {"axml_bytes", v.axml_bytes},
            {"byte_coordinates", "file"},
            {"export_extent", "readable_frames"}};
}
// The source identity of element binding i: TrackUID, CHNA row and physical
// track (one-based, as CHNA numbers them), and the object and pack paths.
object binding_row(const ooa_api_v1 &api, const ooa_adm_metadata *m, uint64_t i) {
    auto b = sized<ooa_adm_binding_view>();
    require(api.adm_binding(m, i, &b), "adm_binding");
    array objects, packs;
    for (uint64_t j = 0; j < b.object_path_count; ++j) {
        auto p = sized<ooa_adm_path_view>();
        require(api.adm_binding_path(m, i, OOA_ADM_OBJECT_PATH, j, &p), "adm_binding_path");
        objects.push_back(object{{"id", p.id}, {"occurrence", p.occurrence}});
    }
    for (uint64_t j = 0; j < b.pack_path_count; ++j) {
        auto p = sized<ooa_adm_path_view>();
        require(api.adm_binding_path(m, i, OOA_ADM_PACK_PATH, j, &p), "adm_binding_path");
        packs.emplace_back(p.id);
    }
    return {{"type", "binding"},
            {"element_id", b.element_id},
            {"signal_id", b.signal_id},
            {"track_uid", text(b.uid)},
            {"channel_id", text(b.channel_id)},
            {"content_id", text(b.content_id)},
            {"content_occurrence", b.content_occurrence},
            {"physical_track", known(b.physical_track_known, b.physical_track)},
            {"chna_row", known(b.chna_row_known, b.chna_row)},
            {"pack_instance", b.pack_instance},
            {"slot", b.slot},
            {"object_path", std::move(objects)},
            {"pack_path", std::move(packs)}};
}
value fraction(ooa_sample_fraction f) {
    return f.numerator ? value(array{f.numerator, f.denominator}) : value(nullptr);
}
value optional_double(ooa_adm_optional_double v) { return v.present ? value(v.value) : value(nullptr); }
object endpoint_row(const ooa_endpoint &e) {
    return {{"position", array{e.position.x, e.position.y, e.position.z}}, {"gain", e.gain}};
}
// A frame's scene: PCM signals, elements with their speakers, ADM polar updates
// with their exact fractional times, and the native DirectSpeakers fields.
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
        if (e.kind != OOA_ADM_DIRECT_SPEAKER) continue;
        auto d = sized<ooa_adm_direct_speaker_view>();
        require(api.adm_direct_speaker(frame, i, &d), "adm_direct_speaker");
        array labels;
        for (uint64_t j = 0; j < d.speaker_label_count; ++j) labels.emplace_back(d.speaker_labels[j]);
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
                                {"speaker_labels", std::move(labels)}});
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
        if (u.kind == OOA_ADM_POLAR) {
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
        for (const auto &target : {path, fs::path(request.output)})
            if (fs::exists(target) && fs::equivalent(target, request.input))
                throw std::runtime_error("output aliases input");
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
// file of exactly the readable frames, in the renderer's speaker order.
class Render {
  public:
    Render(const ooa_api_v1 &api, const AdmRequest &request, const ooa_adm_metadata_view &info, Report &report)
        : api_(api), report_(report), renderer_(nullptr, api.renderer_destroy) {
        const auto [layout, channels] = targets.at(request.target);
        auto config = sized<ooa_render_config>();
        config.profile = OOA_SCENE_PROFILE;
        config.sample_rate = info.sample_rate;
        config.epoch = 1;
        config.layout = layout;
        ooa_renderer *renderer = nullptr;
        check(api_.renderer_create(&config, &renderer), "renderer_create");
        renderer_.reset(renderer);
        array speakers;
        std::vector<uint32_t> roles;
        for (uint32_t i = 0; i < channels; ++i) {
            auto v = sized<ooa_speaker_view>();
            check(api_.renderer_speaker(renderer, i, &v), "renderer_speaker");
            speakers.push_back(speaker(v.speaker));
            roles.push_back(v.speaker.role);
        }
        const auto mask = ordered_mask(roles);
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
        check(api_.renderer_process(renderer_.get(), frame, &buffer, &result), "renderer_process");
        // The scene renderer has no delay or tail: a frame's output is its own valid range.
        if (result.delay_samples || result.filter_tail) throw std::runtime_error("unexpected renderer delay or tail");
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
        if (status != OOA_END) check(status, "renderer_drain");
        wave_->close();
        emit(report_.out(), {{"type", "segment_end"}, {"file", segment_.filename().string()}, {"samples", wave_->samples()}});
        return wave_->samples();
    }

  private:
    void check(ooa_status status, const char *operation) {
        if (status == OOA_OK) return;
        auto d = sized<ooa_diagnostic>();
        if (renderer_ && api_.renderer_diagnostic(renderer_.get(), &d) == OOA_OK) {
            auto row = diagnostic(d);
            row["operation"] = operation;
            row["format"] = "adm";
            emit(std::cerr, std::move(row));
        }
        require(status, operation);
    }
    const ooa_api_v1 &api_;
    Report &report_;
    std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)> renderer_;
    std::vector<std::vector<float>> planes_;
    std::unique_ptr<WaveFile> wave_;
    fs::path segment_;
};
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

void adm_programmes(const ooa_api_v1 &api, const AdmRequest &request) {
    Reader file(api, request.input, std::nullopt, 1);
    file.require_open();
    const auto &info = file.info();
    if (!info.programme_count) {
        // Without an audioProgramme the reader presents the root objects.
        emit(std::cout, {{"type", "programme"}, {"format", "adm"}, {"id", nullptr}, {"name", nullptr},
                         {"start", nullptr}, {"end", nullptr}, {"default", true}, {"readable", true},
                         {"elements", info.element_count}, {"readable_frames", info.readable_frames},
                         {"diagnostic", nullptr}});
        return;
    }
    const std::string fallback = info.selected_programme ? info.selected_programme : "";
    for (uint64_t i = 0; i < info.programme_count; ++i) {
        auto p = sized<ooa_adm_programme_view>();
        require(api.adm_programme(file.metadata(), i, &p), "adm_programme");
        auto row = programme_row(p);
        row["default"] = fallback == p.id;
        // Each programme is opened as render or inspect would open it.
        Reader selected(api, request.input, std::string(p.id), 1);
        row["readable"] = selected.opened();
        row["elements"] = selected.opened() ? value(selected.info().element_count) : value(nullptr);
        row["readable_frames"] = selected.opened() ? value(selected.info().readable_frames) : value(nullptr);
        row["declared_programme_frames"] =
            selected.opened() ? known(selected.info().declared_programme_frames_known,
                                      selected.info().declared_programme_frames)
                              : value(nullptr);
        row["diagnostic"] = selected.opened() ? value(nullptr) : value(adm_diagnostic(selected.diagnostic()));
        emit(std::cout, std::move(row));
    }
}

void adm_tracks(const ooa_api_v1 &api, const AdmRequest &request) {
    Reader file(api, request.input, std::nullopt, 1);
    file.require_open();
    const auto &info = file.info();
    // Each physical track with the bindings that every readable programme makes to it.
    std::vector<array> bindings(info.channels);
    std::vector<std::optional<std::string>> programmes;
    if (!info.programme_count)
        programmes.emplace_back();
    for (const auto &id : programme_list(api, file.metadata(), info.programme_count))
        programmes.emplace_back(std::string(id.as_string()));
    array unreadable;
    for (const auto &programme : programmes) {
        Reader selected(api, request.input, programme, 1);
        if (!selected.opened()) {
            auto d = adm_diagnostic(selected.diagnostic());
            unreadable.push_back(object{{"programme", programme ? value(*programme) : value(nullptr)},
                                        {"diagnostic", std::move(d)}});
            continue;
        }
        for (uint64_t i = 0; i < selected.info().element_count; ++i) {
            auto row = binding_row(api, selected.metadata(), i);
            const auto track = row.at("physical_track");
            if (!track.is_number()) continue; // A silent slot occupies no track.
            const auto index = track.to_number<uint64_t>();
            if (index < 1 || index > bindings.size()) throw std::runtime_error("binding names a track beyond the file");
            row.erase("type");
            row["programme"] = programme ? value(*programme) : value(nullptr);
            bindings[index - 1].push_back(std::move(row));
        }
    }
    for (uint32_t i = 0; i < info.channels; ++i)
        emit(std::cout, {{"type", "track"},
                         {"format", "adm"},
                         {"track", i + 1},
                         {"codec", "pcm"},
                         {"bits_per_sample", info.bits_per_sample},
                         {"sample_rate", info.sample_rate},
                         {"frames", info.source_frames},
                         {"bindings", std::move(bindings[i])}});
    for (auto &row : unreadable) {
        auto r = std::move(row.as_object());
        r["type"] = "programme_unreadable";
        r["format"] = "adm";
        emit(std::cout, std::move(r));
    }
}

void adm_consume(const ooa_api_v1 &api, const AdmRequest &request) {
    const bool inspect = request.command == "inspect";
    const char *operation = inspect ? "inspect" : "render";
    if (!inspect && !targets.contains(request.target)) throw std::runtime_error("unknown target layout");
    Reader file(api, request.input, request.programme, 1);
    file.require_open();
    Report report(request, inspect);
    const auto &info = file.info();
    emit(report.out(), input_row(info, request, operation));
    for (uint64_t i = 0; i < info.programme_count; ++i) {
        auto p = sized<ooa_adm_programme_view>();
        require(api.adm_programme(file.metadata(), i, &p), "adm_programme");
        auto row = programme_row(p);
        row["selected"] = info.selected_programme && std::string_view(info.selected_programme) == p.id;
        emit(report.out(), std::move(row));
    }
    for (uint64_t i = 0; i < info.element_count; ++i) emit(report.out(), binding_row(api, file.metadata(), i));
    std::optional<Render> render;
    if (!inspect) render.emplace(api, request, info, report);
    uint64_t frames = 0, samples = 0;
    while (auto frame = file.read()) {
        auto f = sized<ooa_frame_info>();
        require(api.frame_info(frame.get(), &f), "frame_info");
        auto row = frame_row(api, frame.get(), f);
        ++frames;
        samples += f.sample_count;
        if (render)
            render->frame(frame.get(), std::move(row));
        else
            emit(report.out(), std::move(row));
    }
    const auto exported = render ? render->finish() : 0;
    if (render && uint64_t(exported) != info.readable_frames)
        throw std::runtime_error("rendered sample count differs from the readable frames");
    emit(report.out(), {{"type", "end"}, {"frames", frames}, {"samples", samples}, {"exported_samples", exported}});
    report.publish();
}
} // namespace cli
