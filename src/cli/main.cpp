// SPDX-License-Identifier: Apache-2.0
#include "adm.hpp"
#include "iamf.hpp"
#include "metadata.hpp"
#include "../decoder_session_input.hpp"
#include <ooa/eac3_access_unit.hpp>
#include <boost/program_options.hpp>
extern "C" {
#include <libavutil/avstring.h>
#include <libavutil/intreadwrite.h>
}
#include <algorithm>
#include <charconv>
#include <array>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <vector>

namespace cli {
namespace fs = std::filesystem;
namespace po = boost::program_options;
using json::object;
using json::value;

struct Options {
    std::string command, input, output, target;
    std::optional<unsigned> stream;
    std::optional<uint32_t> programme;    // E-AC-3 independent programme.
    std::optional<std::string> programme_text; // --programme as given: E-AC-3 ID or ADM audioProgrammeID.
    std::optional<uint32_t> presentation; // IAMF mix presentation.
    std::optional<uint32_t> native_profile;
    bool scene{}, base{}, overwrite{};
};
const std::map<std::string, std::pair<uint32_t, unsigned>> targets{
    {"2.0", {OOA_STEREO, 2}},           {"5.1", {OOA_5_1, 6}},
    {"5.1.2", {OOA_5_1_2_TOP_SIDE, 8}}, {"5.1.2-top-front", {OOA_5_1_2_TOP_FRONT, 8}},
    {"5.1.4", {OOA_5_1_4, 10}},         {"7.1", {OOA_7_1, 8}},
    {"7.1.2", {OOA_7_1_2_TOP_SIDE, 10}}, {"7.1.4", {OOA_7_1_4, 12}},
    {"9.1.6", {OOA_9_1_6, 16}}};
// Every selectable native render profile in ooa.h (ID 0 is historical and never
// supported). render accepts these names and capabilities queries each one.
const std::map<std::string, uint32_t> native_profiles{
    {"s420-s448-v2", OOA_NATIVE_RENDER_S420_S448_V2},
    {"ooa-room-v1", OOA_NATIVE_RENDER_OOA_ROOM_V1},
    {"ooa-isf-reference-v1", OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1}};

void usage() {
    std::cout << "ooa capabilities\n"
                 "ooa tracks INPUT\n"
                 "ooa programmes INPUT [--stream N]\n"
                 "ooa inspect INPUT [--stream N] [--programme N | --presentation ID] [--output REPORT.jsonl] [--overwrite]\n"
                 "ooa decode INPUT [--stream N] [--programme N] (--base | --scene) --output FILE.wav [--overwrite]\n"
                 "ooa inspect ADM.wav [--programme APR_ID] [--output REPORT.jsonl] [--overwrite]\n"
                 "ooa render ADM.wav [--programme APR_ID] --target LAYOUT --output FILE.wav [--overwrite]\n"
                 "ooa render INPUT [--stream N] [--programme N | --presentation ID] "
                 "--target {2.0,5.1,5.1.2,5.1.2-top-front,5.1.4,7.1,7.1.2,7.1.4,9.1.6,binaural} "
                 "[--base | --native-profile {s420-s448-v2,ooa-room-v1,ooa-isf-reference-v1}] "
                 "--output FILE.wav [--overwrite]\n"
                 "--stream N selects the container stream by index.\n"
                 "--programme N selects an independent E-AC-3 programme within that stream (0-7, default 0).\n"
                 "--presentation ID selects an IAMF mix presentation by its mix_presentation_id "
                 "(default: the first in the stream).\n"
                 "programmes lists the independent programmes observed in the stream's first complete access unit,\n"
                 "or the mix presentations of a raw IAMF file.\n"
                 "A raw IAMF file (OBUs starting with an IA sequence header) renders to 2.0, 5.1, 7.1, 5.1.4, 7.1.4,\n"
                 "9.1.6 or binaural; decode, --base and --native-profile apply to E-AC-3 input.\n"
                 "A WAVE, RF64 or BW64 file with ADM metadata (an axml, bxml, sxml or chna chunk) is read by the\n"
                 "ADM reader: programmes lists its audioProgrammes, tracks its PCM tracks with their CHNA rows and\n"
                 "TrackUIDs, and --programme APR_ID selects an audioProgramme (default: the lowest numeric ID).\n";
}
Options parse(int argc, char **argv) {
    Options o;
    o.command = argv[1];
    const auto inspect = o.command == "inspect", decode = o.command == "decode", render = o.command == "render";
    const bool consume = inspect || decode || render;
    const bool catalogue = o.command == "programmes";
    const bool has_input = consume || catalogue || o.command == "tracks";
    if (!has_input && o.command != "capabilities") throw po::error("unknown command");
    po::options_description flags("Options");
    if (has_input)
        flags.add_options()("input", po::value(&o.input)->required(), "local input file");
    if (consume || catalogue)
        flags.add_options()("stream", po::value<int>(), "zero-based container stream index");
    if (o.command == "inspect" || o.command == "render")
        flags.add_options()("presentation", po::value<int64_t>(), "IAMF mix_presentation_id");
    if (consume) {
        flags.add_options()("programme", po::value<std::string>(),
                            "independent E-AC-3 programme ID (0-7, default 0) or ADM audioProgrammeID")(
            "output,o", po::value(&o.output), "output path")(
            "overwrite", po::bool_switch(&o.overwrite), "replace existing output");
    }
    if (decode || render) flags.add_options()("base", po::bool_switch(&o.base), "decode base channels");
    if (decode) flags.add_options()("scene", po::bool_switch(&o.scene), "reconstruct complete scene");
    if (render)
        flags.add_options()("target", po::value(&o.target)->required(), "target layout")(
            "native-profile", po::value<std::string>(), "native OAMD rendering algorithm");
    po::positional_options_description position;
    if (has_input) position.add("input", 1);
    po::variables_map vars;
    po::store(po::command_line_parser(argc - 1, argv + 1)
                  .options(flags)
                  .positional(position)
                  .style(po::command_line_style::default_style & ~po::command_line_style::allow_guessing)
                  .run(),
              vars);
    po::notify(vars);
    if (vars.count("stream")) {
        const int index = vars["stream"].as<int>();
        if (index < 0) throw po::error("--stream must be a non-negative stream index");
        o.stream = static_cast<unsigned>(index);
    }
    if (vars.count("programme")) o.programme_text = vars["programme"].as<std::string>();
    if (vars.count("presentation")) {
        const auto id = vars["presentation"].as<int64_t>();
        if (id < 0 || id > int64_t{UINT32_MAX}) throw po::error("--presentation must be an integer from 0 to 4294967295");
        if (o.programme_text) throw po::error("--programme selects an E-AC-3 programme and --presentation an IAMF one");
        o.presentation = static_cast<uint32_t>(id);
    }
    if (decode && o.base == o.scene) throw po::error("decode requires exactly one of --base and --scene");
    if ((decode || render) && o.output.empty()) throw po::error("--output is required");
    if (render && !targets.contains(o.target) && o.target != "binaural") throw po::error("unknown target layout");
    if (vars.count("native-profile")) {
        if (o.base) throw po::error("--native-profile requires native OAMD rendering");
        const auto it = native_profiles.find(vars["native-profile"].as<std::string>());
        if (it == native_profiles.end()) throw po::error("unknown native profile");
        o.native_profile = it->second;
    }
    return o;
}
// E-AC-3 input takes --programme as an independent programme ID.
void eac3_programme(Options &o) {
    if (!o.programme_text) return;
    const auto &text = *o.programme_text;
    int id = -1;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
    if (error != std::errc{} || end != text.data() + text.size() || id < 0 || id > 7)
        throw po::error("--programme must be an integer from 0 to 7");
    o.programme = static_cast<uint32_t>(id);
}
void tracks(const fs::path &path) {
    const auto input = open_input(path);
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const auto &stream = *input->streams[i];
        const auto &codec = *stream.codecpar;
        const char *media_type = av_get_media_type_string(codec.codec_type);
        const bool audio = codec.codec_type == AVMEDIA_TYPE_AUDIO;
        const auto metadata = [&](const char *key) -> value {
            const auto *entry = av_dict_get(stream.metadata, key, nullptr, 0);
            if (!entry || !*entry->value) return nullptr;
            const std::string_view text(entry->value);
            auto *next = reinterpret_cast<const uint8_t *>(text.data());
            const auto *end = next + text.size();
            while (next < end) {
                int32_t codepoint{};
                if (av_utf8_decode(&codepoint, &next, end, AV_UTF8_FLAG_ACCEPT_NON_CHARACTERS) < 0)
                    return nullptr;
            }
            return value(text);
        };
        emit(std::cout, {{"type", "track"},
                         {"stream", stream.index},
                         {"media_type", media_type ? value(media_type) : value(nullptr)},
                         {"codec", codec.codec_id == AV_CODEC_ID_NONE
                                       ? value(nullptr) : value(avcodec_get_name(codec.codec_id))},
                         {"codec_supported", supported_audio(codec)},
                         {"sample_rate", audio && codec.sample_rate > 0 ? value(codec.sample_rate) : value(nullptr)},
                         {"channels", audio && codec.ch_layout.nb_channels > 0
                                          ? value(codec.ch_layout.nb_channels) : value(nullptr)},
                         {"title", metadata("title")},
                         {"language", metadata("language")},
                         {"default", bool(stream.disposition & AV_DISPOSITION_DEFAULT)}});
    }
}
const char *framing_error_name(ooa::Eac3Error error) {
    static constexpr const char *names[] = {"none",
                                            "end_of_input",
                                            "truncated_header",
                                            "invalid_syncword",
                                            "unsupported_bitstream_id",
                                            "reserved_stream_type",
                                            "reserved_sample_rate",
                                            "invalid_frame_size",
                                            "truncated_frame",
                                            "invalid_substream_order",
                                            "inconsistent_substream_configuration",
                                            "invalid_block_count"};
    const auto index = static_cast<size_t>(error);
    return index < std::size(names) ? names[index] : "unknown";
}
[[noreturn]] void framing_failure(const char *error, std::optional<uint64_t> offset) {
    emit(std::cerr, {{"type", "diagnostic"},
                     {"operation", "programmes"},
                     {"stage", "framing"},
                     {"error", error},
                     {"elementary_offset", offset ? value(*offset) : value(nullptr)}});
    throw std::runtime_error(std::string("first access unit: ") + error +
                             (offset ? " at elementary byte " + std::to_string(*offset) : std::string()));
}
// Lists the independent programmes of the first complete access unit. The same
// grouping as decoding assembles byte streams; MOV samples are complete AUs.
void programmes(const Options &options) {
    InputFile input(options.input, options.stream);
    auto packet = make_packet();
    PacketSamples samples;
    std::vector<uint8_t> unit;
    if (input.mov()) {
        if (!input.read(packet.get(), samples)) framing_failure("end_of_input", 0);
        unit.assign(packet->data, packet->data + packet->size);
    } else {
        ooa::session_detail::StreamAssembly assembly;
        std::optional<ooa::session_detail::AccessUnit> ready;
        ooa::DecoderDiagnostic diagnostic;
        const auto check = [&](ooa::DecoderStatus status) {
            if (status == ooa::DecoderStatus::ok || status == ooa::DecoderStatus::end) return;
            const char *error = status == ooa::DecoderStatus::limit_exceeded   ? "limit_exceeded"
                                : status == ooa::DecoderStatus::out_of_memory ? "out_of_memory"
                                                                               : framing_error_name(
                                                                                     static_cast<ooa::Eac3Error>(diagnostic.detail));
            framing_failure(error, diagnostic.byte_offset);
        };
        while (!ready && input.read(packet.get(), samples)) {
            auto bytes = std::span<const uint8_t>(packet->data, packet->size);
            while (!bytes.empty() && !ready) {
                const auto pushed = assembly.push({.bytes = bytes}, 0, ready, diagnostic);
                check(pushed.status);
                if (!pushed.consumed_bytes && !ready) throw std::runtime_error("framing made no progress");
                bytes = bytes.subspan(pushed.consumed_bytes);
            }
        }
        if (!ready) check(assembly.finish(ready, diagnostic));
        if (!ready) framing_failure("end_of_input", 0);
        unit = std::move(ready->bytes);
    }
    const auto inspected = ooa::inspect_eac3_access_unit(unit);
    if (inspected.error != ooa::Eac3Error::none)
        framing_failure(framing_error_name(inspected.error), inspected.byte_offset);
    const auto &info = inspected.info;
    for (unsigned id = 0; id < info.independent_substreams; ++id) {
        const auto &programme = info.programmes[id];
        const char *type = programme.stream_type == ooa::Eac3StreamType::ac3_core ? "ac3_core"
                           : programme.stream_type == ooa::Eac3StreamType::converted_from_ac3
                               ? "converted_from_ac3"
                               : "independent";
        emit(std::cout, {{"type", "programme"},
                         {"stream", input.stream().index},
                         {"programme", id},
                         {"stream_type", type},
                         {"dependents", unsigned{programme.dependent_substreams}},
                         {"sample_rate", info.sample_rate_hz},
                         {"observation", "first_access_unit"},
                         {"time_groups", unsigned{info.time_groups}},
                         {"syncframes", info.syncframe_count}});
    }
}
void capabilities(const ooa_api_v1 &api) {
    // ooa_capability_query features in enum order.
    static const char *names[] = {"decode", "joc",         "scene_render", "oamd_render", "isf",
                                  "realtime", "iamf_decode", "oar_render",  "adm_read"};
    static_assert(std::size(names) == OOA_CAP_ADM_READ + 1);
    object features;
    value native_profile;
    std::string version;
    for (uint32_t i = 0; i < std::size(names); ++i) {
        auto query = sized<ooa_capability_query>();
        query.feature = i;
        auto info = sized<ooa_capability_info>();
        require(api.query_capability(&query, &info), "query_capability");
        features[names[i]] = bool(info.supported);
        version = info.library_version;
        if (info.native_render_profile_known) native_profile = info.native_render_profile;
    }
    object supported_profiles;
    for (const auto &[name, id] : native_profiles) {
        auto query = sized<ooa_capability_query>();
        query.feature = OOA_CAP_OAMD_RENDER;
        query.native_profile_known = 1;
        query.native_profile = id;
        auto info = sized<ooa_capability_info>();
        require(api.query_capability(&query, &info), "query_capability");
        if (info.supported) supported_profiles[name] = info.native_render_profile;
    }
    emit(std::cout, {{"type", "capabilities"},
                     {"abi_major", api.abi_major},
                     {"abi_minor", api.abi_minor},
                     {"library_version", version},
                     {"native_render_profile", std::move(native_profile)},
                     {"native_render_profiles", std::move(supported_profiles)},
                     {"features", features},
#ifdef OOA_CLI_IAMF
                     {"iamf", iamf_capabilities()}});
#else
                     {"iamf", nullptr}});
#endif
}
ooa_time media_time(int64_t ticks, AVRational tb) {
    return {ticks, {tb.num, tb.den}, ticks != AV_NOPTS_VALUE, 0};
}
struct Interval {
    int64_t begin, end;
};
// Cuts stay on the source clock through decoder delay and output frame splitting.
class ContainerCuts {
  public:
    int64_t add(const InputFile &input, const AVPacket &packet, const PacketSamples &samples,
                uint64_t &leading, uint64_t &trailing) {
        const auto sample_count = samples.count;
        if (next_ > INT64_MAX - sample_count) throw std::runtime_error("container sample clock overflow");
        remaining_skip_ = std::max(leading, remaining_skip_);
        int64_t begin = std::min<uint64_t>(sample_count, remaining_skip_);
        remaining_skip_ -= begin;
        if (input.matroska()) {
            // CodecDelay advances independently, even where Block padding overlaps it.
            begin = std::max(begin, samples.block_leading);
            leading = begin;
            trailing = std::max<uint64_t>(trailing, samples.block_trailing);
        }
        if (trailing > static_cast<uint64_t>(sample_count)) throw std::runtime_error("discard padding reaches an earlier container packet");
        int64_t end = sample_count - static_cast<int64_t>(trailing);
        const auto &stream = input.stream();
        const auto rate = stream.codecpar->sample_rate;
        if (input.mov() && rate > 0) {
            const auto delta = [&](int64_t ticks) {
                // Only offsets inside this AU affect its intersection.
                if (ticks <= 0) return int64_t{0};
                if (av_compare_ts(ticks, stream.time_base, sample_count, AVRational{1, rate}) >= 0) return sample_count;
                return av_rescale_q_rnd(ticks, stream.time_base, {1, rate}, AV_ROUND_UP);
            };
            if (packet.duration > 0) end = std::min(end, delta(packet.duration));
            if (stream.start_time != AV_NOPTS_VALUE && packet.pts != AV_NOPTS_VALUE) {
                const auto start = av_sat_sub64(stream.start_time, packet.pts);
                begin = std::max(begin, delta(start));
                if (stream.duration > 0) end = std::min(end, delta(av_sat_add64(start, stream.duration)));
            }
        }
        if (!(packet.flags & AV_PKT_FLAG_DISCARD) && begin < end) {
            if (!spans_.empty() && spans_.back().end == next_ + begin)
                spans_.back().end = next_ + end;
            else
                spans_.push_back({next_ + begin, next_ + end});
        }
        const auto first = next_;
        next_ += sample_count;
        return first;
    }
    template <class F> void intersect(int64_t begin, int64_t end, F visit) const {
        auto it =
            std::lower_bound(spans_.begin(), spans_.end(), begin, [](auto s, auto n) { return s.end <= n; });
        for (; it != spans_.end() && it->begin < end; ++it)
            visit(std::max(begin, it->begin), std::min(end, it->end));
    }

  private:
    std::vector<Interval> spans_;
    int64_t next_{};
    uint64_t remaining_skip_{};
};

class Consumer {
  public:
    Consumer(const ooa_api_v1 &api, const Options &options)
        : api_(api), options_(options), input_(options.input, options.stream), renderer_(nullptr, api.renderer_destroy),
          decoder_(nullptr, api.decoder_destroy) {
        inspect_ = options.command == "inspect";
        render_ = options.command == "render";
        if (!options.output.empty()) {
            outputs_ = std::make_unique<Outputs>(options.output, options.overwrite);
            const auto path = inspect_ ? options.output : options.output + ".jsonl";
            file_.exceptions(std::ios::badbit | std::ios::failbit);
            file_.open(stage(path));
            report_ = &file_;
        }
        auto cfg = sized<ooa_decoder_config>();
        cfg.epoch = epoch_;
        cfg.intent = inspect_ ? OOA_INSPECT : (options.base ? OOA_BASE_AUDIO : OOA_COMPLETE_SCENE);
        cfg.input_mode = input_.mov() ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM;
        cfg.presentation_source_id = options.programme.value_or(0);
        cfg.clip_policy = OOA_CLIP_ENCODED_DOWNMIX;
        ooa_decoder *decoder = nullptr;
        require(api_.decoder_create(&cfg, &decoder), "decoder_create");
        decoder_.reset(decoder);
        const auto &s = input_.stream();
        emit(*report_,
             {{"type", "input"},
              {"format", input_.format()},
              {"stream", s.index},
              {"programme", options.programme.value_or(0)},
              {"intent", cfg.intent},
              {"mode", cfg.input_mode},
              {"byte_coordinates",
               input_.raw() || input_.mov() ? "file_or_elementary_if_unavailable" : "elementary"},
              {"time_base", json::array{s.time_base.num, s.time_base.den}},
              {"start", input_.raw() ? value(nullptr) : timestamp(media_time(s.start_time, s.time_base))},
              {"duration", input_.raw() ? value(nullptr) : timestamp(media_time(s.duration, s.time_base))},
              {"initial_padding", s.codecpar->initial_padding},
              {"trailing_padding", s.codecpar->trailing_padding},
              {"author_content_extent", "unknown"},
              {"export_extent",
               input_.raw() ? "decoded_including_filter_preroll_and_tail" : "container_packet_intersections"}});
    }

    void run() {
        auto packet = make_packet();
        PacketSamples samples;
        while (input_.read(packet.get(), samples))
            push(*packet, samples);
        fail(api_.decoder_finish(decoder_.get()), false, "decoder_finish");
        if (receive() != OOA_END) throw std::runtime_error("decoder requested input after finish");
        finish_segment();
        if (frames_ == 0) throw std::runtime_error("input produced no frames");
        emit(*report_, {{"type", "end"},
                        {"frames", frames_},
                        {"packets", packets_},
                        {"segments", segments_},
                        {"exported_samples", exported_}});
        if (outputs_) {
            file_.close();
            outputs_->publish();
        }
    }

  private:
    const ooa_api_v1 &api_;
    const Options &options_;
    InputFile input_;
    std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)> renderer_;
    std::unique_ptr<ooa_decoder, decltype(ooa_api_v1::decoder_destroy)> decoder_;
    std::unique_ptr<Outputs> outputs_;
    std::ofstream file_;
    std::ostream *report_{&std::cout};
    std::unique_ptr<WaveFile> wave_;
    ContainerCuts cuts_;
    uint64_t epoch_{1}, config_{}, packets_{}, frames_{}, segments_{}, exported_{}, elementary_{};
    fs::path segment_;
    bool inspect_{}, render_{};
    json::array speakers_;
    std::vector<uint32_t> roles_;

    fs::path stage(const fs::path &path) {
        if (fs::exists(path) && fs::equivalent(path, options_.input))
            throw std::runtime_error("output aliases input");
        return outputs_->stage(path);
    }
    void fail(ooa_status status, bool renderer, const char *name) {
        if (status == OOA_OK) return;
        auto d = sized<ooa_diagnostic>();
        auto result = renderer ? api_.renderer_diagnostic(renderer_.get(), &d)
                               : api_.decoder_diagnostic(decoder_.get(), &d);
        if (result == OOA_OK) {
            auto row = diagnostic(d);
            row["operation"] = name;
            emit(std::cerr, std::move(row));
        }
        require(status, name);
    }
    void finish_segment() {
        if (renderer_) {
            auto result = sized<ooa_render_result>();
            auto status = api_.renderer_drain(renderer_.get(), &result);
            if (status != OOA_END) fail(status, true, "renderer_drain");
            renderer_.reset();
        }
        if (wave_) {
            wave_->close();
            emit(*report_, {{"type", "segment_end"},
                            {"file", segment_.filename().string()},
                            {"samples", wave_->samples()}});
            wave_.reset();
        }
    }
    void configure() {
        auto c = sized<ooa_stream_config>();
        fail(api_.decoder_pending_config(decoder_.get(), &c), false, "decoder_pending_config");
        finish_segment();
        if (config_) ++epoch_;
        config_ = c.config_id;
        auto accepted = configuration(c, epoch_);
        speakers_ = speaker_list(c.speakers);
        roles_.clear();
        if (render_) {
            auto rc = sized<ooa_render_config>();
            rc.epoch = epoch_;
            rc.profile = c.profile;
            rc.native_profile_known = options_.native_profile.has_value();
            rc.native_profile = options_.native_profile.value_or(0);
            rc.sample_rate = c.sample_rate;
            rc.layout = targets.at(options_.target).first;
            ooa_renderer *r = nullptr;
            require(api_.renderer_create(&rc, &r), "renderer_create");
            renderer_.reset(r);
            speakers_.clear();
            for (uint32_t i = 0; i < targets.at(options_.target).second; ++i) {
                auto v = sized<ooa_speaker_view>();
                fail(api_.renderer_speaker(r, i, &v), true, "renderer_speaker");
                speakers_.push_back(speaker(v.speaker));
                roles_.push_back(v.speaker.role);
            }
        } else if (options_.base) {
            for (auto &s : speakers_)
                roles_.push_back(static_cast<uint32_t>(s.as_object().at("role").to_number<uint64_t>()));
        } else
            speakers_.clear();
        fail(api_.decoder_accept_config(decoder_.get(), config_, epoch_), false, "decoder_accept_config");
        emit(*report_, std::move(accepted));
    }
    ooa_status receive() {
        for (;;) {
            ooa_frame *raw = nullptr;
            auto status = api_.decoder_receive(decoder_.get(), &raw);
            if (status == OOA_NEED_INPUT || status == OOA_END) return status;
            if (status == OOA_CONFIG_CHANGED) {
                configure();
                continue;
            }
            fail(status, false, "decoder_receive");
            std::unique_ptr<ooa_frame, decltype(api_.frame_release)> frame(raw, api_.frame_release);
            output(frame.get());
        }
    }
    void push(const AVPacket &p, const PacketSamples &samples) {
        const auto &s = input_.stream();
        auto pts = media_time(p.pts, s.time_base), dts = media_time(p.dts, s.time_base);
        size_t size = 0;
        const auto *skip = av_packet_get_side_data(&p, AV_PKT_DATA_SKIP_SAMPLES, &size);
        if (skip && size < 10) throw std::runtime_error("truncated packet trim side data");
        uint64_t leading = skip ? AV_RL32(skip) : 0;
        uint64_t trailing = skip ? AV_RL32(skip + 4) : 0;
        const auto rate = s.codecpar->sample_rate;
        // On sequential AC-3/E-AC-3 reads, FFmpeg 9.0.2 MOV injects
        // edit-list leading trim in media ticks. Trailing discard uses PCM samples.
        if (leading && input_.mov() && rate > 0)
            leading = av_rescale_q_rnd(leading, s.time_base, {1, rate}, AV_ROUND_UP);
        value sample_begin;
        if (!input_.raw()) {
            if (!samples.first_primary && (pts.valid || dts.valid || leading || trailing))
                throw std::runtime_error("timed container packet has no primary frame start");
            sample_begin = cuts_.add(input_, p, samples, leading, trailing);
        }
        const bool file_offset = (input_.raw() || input_.mov()) && p.pos >= 0;
        const bool payload_position = file_offset || (p.pos >= 0 && std::string_view(input_.format()) == "wav");
        emit(*report_, {{"type", "packet"},
                        {"index", packets_++},
                        {"bytes", p.size},
                        {"file_position", p.pos >= 0 ? value(p.pos) : value(nullptr)},
                        {"elementary_offset", elementary_},
                        {"source_offset_is_file", file_offset},
                        {"file_position_is_payload", payload_position},
                        {"start_sample", sample_begin},
                        {"sample_count", input_.raw() ? value(nullptr) : value(samples.count)},
                        {"pts", timestamp(pts)},
                        {"dts", timestamp(dts)},
                        {"duration_ticks", p.duration > 0 ? value(p.duration) : value(nullptr)},
                        {"discard", bool(p.flags & AV_PKT_FLAG_DISCARD)},
                        {"skip_samples", leading},
                        {"discard_padding", trailing}});
        uint64_t offset = 0;
        while (offset < static_cast<unsigned>(p.size)) {
            auto in = sized<ooa_input>();
            in.epoch = epoch_;
            in.bytes = p.data + offset;
            in.byte_count = p.size - offset;
            in.offset_known = 1;
            in.source_byte_offset = (file_offset ? uint64_t(p.pos) : elementary_) + offset;
            if (samples.first_primary && offset < *samples.first_primary)
                in.byte_count = *samples.first_primary - offset;
            if (samples.first_primary == offset) {
                in.pts = pts;
                in.dts = dts;
            }
            uint64_t consumed = 0;
            auto status = api_.decoder_push(decoder_.get(), &in, &consumed);
            if (status != OOA_NEED_OUTPUT && status != OOA_NEED_INPUT) fail(status, false, "decoder_push");
            if (consumed > in.byte_count || (!consumed && status != OOA_NEED_OUTPUT))
                throw std::runtime_error("decoder consumed invalid byte count");
            offset += consumed;
            receive();
        }
        elementary_ += static_cast<unsigned>(p.size);
    }
    void output(const ooa_frame *frame) {
        auto info = sized<ooa_frame_info>();
        require(api_.frame_info(frame, &info), "frame_info");
        std::vector<Plane> planes;
        auto row = frame_metadata(api_, frame, info, planes);
        ++frames_;
        if (inspect_) {
            emit(*report_, std::move(row));
            return;
        }
        auto start = info.start_sample;
        auto count = info.sample_count;
        auto valid = info.codec_valid;
        std::vector<std::vector<float>> storage;
        if (render_) {
            storage.resize(roles_.size(), std::vector<float>(count));
            std::vector<float *> outputs;
            for (auto &channel : storage)
                outputs.push_back(channel.data());
            auto b = sized<ooa_audio_buffer>();
            b.channel_count = static_cast<uint32_t>(outputs.size());
            b.planes = outputs.data();
            b.frame_capacity = count;
            auto rr = sized<ooa_render_result>();
            fail(api_.renderer_process(renderer_.get(), frame, &b, &rr), true, "renderer_process");
            start = rr.start_sample;
            count = rr.output_frames;
            valid = rr.codec_valid;
            planes.clear();
            for (auto p : outputs)
                planes.push_back({p, 1});
            row["render"] = object{{"start_sample", start},
                                   {"native_profile", rr.native_profile_known ? value(rr.native_profile) : value(nullptr)},
                                   {"output_frames", count},
                                   {"codec_valid", valid_range(valid)},
                                   {"delay_samples", rr.delay_samples},
                                   {"filter_tail", bool(rr.filter_tail)}};
        }
        if (!wave_) {
            segment_ = options_.output;
            if (segments_++)
                segment_ = segment_.parent_path() / (segment_.stem().string() + ".config-" +
                                                     std::to_string(config_) + segment_.extension().string());
            const auto mask = ordered_mask(roles_);
            wave_ = std::make_unique<WaveFile>(stage(segment_), info.sample_rate,
                                               static_cast<int>(planes.size()), mask);
            emit(*report_, {{"type", "segment"},
                            {"config", config_},
                            {"file", segment_.filename().string()},
                            {"channels", planes.size()},
                            {"rate", info.sample_rate},
                            {"wave_mask", planes.size() > 2 || info.sample_rate > 48000 ? mask : 0},
                            {"speakers", speakers_},
                            {"signal_ids", render_ ? value(nullptr) : row.at("signal_ids")},
                            {"target", render_ ? value(options_.target) : value(nullptr)}});
        }
        json::array slices;
        const auto write = [&](int64_t begin, int64_t end) {
            if (begin >= end) return;
            auto length = static_cast<uint32_t>(end - begin);
            slices.push_back(
                object{{"source_sample", begin}, {"output_sample", wave_->samples()}, {"samples", length}});
            wave_->append(planes, static_cast<uint32_t>(begin - start), length);
            exported_ += length;
        };
        if (input_.raw())
            write(start, start + count);
        else
            cuts_.intersect(start + (valid.begin_known ? valid.begin : 0),
                            start + (valid.end_known ? valid.end : count), write);
        row["written"] = std::move(slices);
        emit(*report_, std::move(row));
    }
};
bool is_iamf_mp4(const fs::path &path) {
#ifdef OOA_CLI_IAMF
    return iamf_mp4(path);
#else
    (void)path;
    return false;
#endif
}
int run_iamf(const Options &options) {
    if (options.programme_text) throw po::error("--programme selects an E-AC-3 programme; use --presentation for IAMF");
    if (options.command == "decode") throw po::error("decode applies to E-AC-3; render or inspect an IAMF file");
    if (options.base || options.native_profile) throw po::error("--base and --native-profile apply to E-AC-3 input");
#ifdef OOA_CLI_IAMF
    if (options.command == "render" && !iamf_target(options.target))
        throw po::error("IAMF renders to 2.0, 5.1, 7.1, 5.1.4, 7.1.4, 9.1.6 or binaural");
    const IamfRequest request{options.command, options.input,         options.output, options.target,
                              options.presentation, options.stream, options.overwrite};
    if (options.command == "tracks")
        iamf_tracks(options.input);
    else if (options.command == "programmes")
        iamf_presentations(request);
    else
        iamf_consume(request);
    return 0;
#else
    throw std::runtime_error("this ooa build has no IAMF support (configure with OOA_OAR_PREFIX and OOA_IAMF_PREFIX)");
#endif
}
bool supports(const ooa_api_v1 &api, uint32_t feature) {
    auto query = sized<ooa_capability_query>();
    query.feature = feature;
    auto info = sized<ooa_capability_info>();
    require(api.query_capability(&query, &info), "query_capability");
    return info.supported;
}
int run_adm(const Options &options) {
    if (options.presentation) throw po::error("--presentation selects an IAMF mix presentation; use --programme for ADM");
    if (options.stream) throw po::error("an ADM file has no container streams to select; use --programme for ADM");
    if (options.command == "decode") throw po::error("decode applies to E-AC-3; render or inspect an ADM file");
    if (options.base || options.native_profile) throw po::error("--base and --native-profile apply to E-AC-3 input");
    if (options.target == "binaural") throw po::error("binaural rendering applies to IAMF input");
    ooa_api_v1 api{};
    require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
    if (!supports(api, OOA_CAP_ADM_READ))
        throw std::runtime_error("this libooa has no ADM reader (configure with OOA_ADM_PREFIX and OOA_BW64_PREFIX)");
    if (options.command == "render" && !supports(api, OOA_CAP_SCENE_RENDER))
        throw std::runtime_error("this libooa has no scene renderer for ADM content (configure with OOA_LIBEAR_PREFIX)");
    const AdmRequest request{options.command, options.input, options.output, options.target, options.programme_text,
                             options.overwrite};
    if (options.command == "tracks")
        adm_tracks(api, request);
    else if (options.command == "programmes")
        adm_programmes(api, request);
    else
        adm_consume(api, request);
    return 0;
}
} // namespace cli
int main(int argc, char **argv) {
    using namespace cli;
    if (argc < 2 || std::string_view(argv[1]) == "--help" ||
        (argc == 3 && std::string_view(argv[2]) == "--help")) {
        usage();
        return argc < 2 ? 2 : 0;
    }
    try {
        auto options = parse(argc, argv);
        if (!options.input.empty() && (is_iamf(options.input) || is_iamf_mp4(options.input))) return run_iamf(options);
        if (!options.input.empty() && adm_wave(options.input)) return run_adm(options);
        eac3_programme(options);
        if (options.presentation) throw po::error("--presentation selects a mix presentation of an IAMF file");
        if (options.target == "binaural") throw po::error("binaural rendering applies to IAMF input");
        if (options.command == "tracks") {
            tracks(options.input);
            return 0;
        }
        if (options.command == "programmes") {
            programmes(options);
            return 0;
        }
        ooa_api_v1 api{};
        require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
        if (options.command == "capabilities")
            capabilities(api);
        else
            Consumer(api, options).run();
        return 0;
    } catch (const boost::program_options::error &e) {
        std::cerr << e.what() << '\n';
        return 2;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
