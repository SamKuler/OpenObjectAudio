// SPDX-License-Identifier: Apache-2.0
#include "eac3_track.hpp"
#include "native_options.hpp"
#include "render_buffer.hpp"
#include "wave_input.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace cli {
namespace {
template<class T> T sized() {
    T t{};
    t.struct_size = sizeof(T);
    return t;
}

void check(ooa_status status, const char* operation) {
    if (status != OOA_OK)
        throw std::runtime_error(std::string(operation) + " returned " + std::to_string(status));
}

struct Request {
    std::filesystem::path input, output;
    std::optional<uint32_t> stream;
    unsigned programme{};
    bool scene{}, overwrite{};
    std::string target;
};

void convert(const Request& request) {
    std::ifstream input(request.input, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() < 0) throw std::runtime_error("cannot open input");
    uint64_t remaining = static_cast<uint64_t>(input.tellg());
    ooa::container::Reader reader(input, remaining);
    std::optional<Eac3Track> track;
    if (reader.file) {
        track.emplace(reader, request.stream);
    } else if (request.stream.value_or(0)) {
        throw std::runtime_error("elementary streams and WAVE have only stream 0");
    } else if (const auto wave = wave_audio_range(input)) {
        input.seekg(static_cast<std::streamoff>(wave->first));
        remaining = wave->second;
    }

    // Native speakers drain without audio. Only binaural rendering uses
    // the delayed-output entry, with OAMD support from ABI 1.6.
    ooa_api_v1 api{};
    const bool binaural = request.target == "binaural";
    check(ooa_get_api(OOA_ABI_MAJOR, binaural ? 6 : 1, sizeof(api), &api), "ooa_get_api");
    auto required = offsetof(ooa_api_v1, frame_signal) + sizeof(api.frame_signal);
    if (binaural)
        required = offsetof(ooa_api_v1, renderer_drain_audio) + sizeof(api.renderer_drain_audio);
    else if (!request.target.empty())
        required = offsetof(ooa_api_v1, renderer_speaker) + sizeof(api.renderer_speaker);
    if (api.written_size < required) throw std::runtime_error("incomplete OOA function table");
    auto dc = sized<ooa_decoder_config>();
    dc.input_mode = track && track->is_movie() ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM;
    dc.intent = request.scene ? OOA_COMPLETE_SCENE : OOA_BASE_AUDIO;
    dc.presentation_source_id = request.programme;
    ooa_decoder* ptr{};
    check(api.decoder_create(&dc, &ptr), "decoder_create");
    std::unique_ptr<ooa_decoder, decltype(api.decoder_destroy)> decoder(ptr, api.decoder_destroy);
    std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)> renderer(nullptr, api.renderer_destroy);
    if (request.overwrite && std::filesystem::exists(request.output) &&
        std::filesystem::equivalent(request.input, request.output))
        throw std::runtime_error("input and output must be different files");
    Outputs outputs(request.output, request.overwrite);
    std::unique_ptr<WaveFile> wave;
    RenderBuffer pcm;
    uint32_t channels{}, rate{};
    uint64_t epoch{};
    std::vector<uint32_t> roles;
    // Valid input is contiguous within a configuration. Delayed output
    // may deliver its final samples in a later block or during drain.
    int64_t cursor{}, requested{};
    const auto write = [&](std::span<const Plane> planes, int64_t start, uint32_t count) {
        const auto end = std::min(requested, start + count);
        if (end <= cursor) return;
        if (start > cursor) throw std::runtime_error("missing PCM on the source clock");
        const auto offset = static_cast<uint32_t>(cursor - start);
        const auto length = static_cast<uint32_t>(end - cursor);
        if (track) track->write(*wave, planes, cursor, offset, length);
        else wave->append(planes, offset, length);
        cursor = end;
    };
    const auto rendered = [&](const ooa_render_result& r) {
        write(pcm.planes(), r.start_sample - r.delay_samples, r.output_frames);
    };
    const auto drain = [&] {
        if (!renderer) return;
        pcm.drain(api, renderer.get(), channels, check, rendered);
        if (cursor != requested) throw std::runtime_error("renderer ended before the requested source samples");
        renderer.reset();
    };
    const auto configure = [&] {
        auto cfg = sized<ooa_stream_config>();
        check(api.decoder_pending_config(ptr, &cfg), "decoder_pending_config");
        if (wave) {
            drain();
            ++epoch;
        }
        std::vector<uint32_t> next;
        auto count = cfg.signal_count;
        if (!request.target.empty()) {
            const auto [layout, n] = targets.at(request.target);
            count = n;
            auto rc = sized<ooa_render_config>();
            rc.profile = cfg.profile;
            rc.sample_rate = cfg.sample_rate;
            rc.epoch = epoch;
            rc.layout = layout;
            ooa_renderer* out{};
            check(api.renderer_create(&rc, &out), "renderer_create");
            renderer.reset(out);
            for (unsigned i = 0; layout != OOA_BINAURAL && i < n; ++i) {
                auto view = sized<ooa_speaker_view>();
                check(api.renderer_speaker(out, i, &view), "renderer_speaker");
                next.push_back(view.speaker.role);
            }
        } else if (!request.scene) {
            const auto* data = static_cast<const uint8_t*>(cfg.speakers.data);
            for (unsigned i = 0; i < cfg.speakers.count; ++i)
                next.push_back(reinterpret_cast<const ooa_speaker*>(data + i * cfg.speakers.stride)->role);
        }
        if (wave && (rate != cfg.sample_rate || channels != count || roles != next))
            throw std::runtime_error("a single WAVE file requires a constant sample rate and channel layout");
        if (!wave) {
            rate = cfg.sample_rate;
            channels = count;
            roles = std::move(next);
            wave = std::make_unique<WaveFile>(outputs.stage(request.output), rate, channels, ordered_mask(roles));
            if (track) track->prepare(*wave, rate);
        }
        // Raw exports retain each JOC filter's preroll and tail.
        cursor = requested = cfg.start_sample - (track ? 0 : cfg.delay_samples);
        check(api.decoder_accept_config(ptr, cfg.config_id, epoch), "decoder_accept_config");
    };
    std::array<uint8_t, 32768> bytes;
    std::span<const uint8_t> pending;
    bool finishing{};
    for (;;) {
        ooa_frame* raw{};
        const auto status = api.decoder_receive(ptr, &raw);
        if (status == OOA_END) break;
        if (status == OOA_NEED_INPUT) {
            if (finishing) throw std::runtime_error("input requested after EOF");
            if (pending.empty()) {
                if (track) {
                    pending = track->next();
                } else if (remaining) {
                    const auto size = std::min<uint64_t>(remaining, bytes.size());
                    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
                        throw std::runtime_error("short audio read");
                    pending = std::span(bytes).first(size);
                    remaining -= size;
                }
                if (pending.empty()) {
                    check(api.decoder_finish(ptr), "decoder_finish");
                    finishing = true;
                    continue;
                }
            }
            auto src = sized<ooa_input>();
            src.bytes = pending.data();
            src.byte_count = pending.size();
            src.epoch = epoch;
            uint64_t consumed{};
            const auto pushed = api.decoder_push(ptr, &src, &consumed);
            if (pushed != OOA_NEED_INPUT && pushed != OOA_NEED_OUTPUT) check(pushed, "decoder_push");
            pending = pending.subspan(consumed);
            continue;
        }
        if (status == OOA_CONFIG_CHANGED) {
            configure();
            continue;
        }
        if (status != OOA_OK) {
            auto diagnostic = sized<ooa_diagnostic>();
            if (api.decoder_diagnostic(ptr, &diagnostic) == OOA_OK && diagnostic.message)
                throw std::runtime_error(std::string(diagnostic.message) + " (status " + std::to_string(status) + ")");
            check(status, "decoder_receive");
        }
        std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(raw, api.frame_release);
        auto info = sized<ooa_frame_info>();
        check(api.frame_info(raw, &info), "frame_info");
        const auto valid = track ? info.codec_valid : ooa_range{};
        const auto begin = info.start_sample + (valid.begin_known ? valid.begin : 0);
        const auto end = info.start_sample + (valid.end_known ? valid.end : info.sample_count);
        if (begin < end) {
            if (begin != requested) throw std::runtime_error("discontinuous decoded sample range");
            requested = end;
        }
        if (renderer) {
            rendered(pcm.render(api, renderer.get(), raw, channels, info.sample_count, check));
        } else {
            std::vector<Plane> planes;
            for (uint32_t i = 0; i < info.signal_count; ++i) {
                auto signal = sized<ooa_signal_view>();
                check(api.frame_signal(raw, i, &signal), "frame_signal");
                planes.push_back({signal.samples, signal.sample_stride});
            }
            write(planes, info.start_sample, info.sample_count);
        }
    }
    drain();
    if (!wave || !wave->samples()) throw std::runtime_error("no audio in stream");
    if (track) track->finish(*wave);
    wave->close();
    outputs.publish();
}
} // namespace

int eac3_stream(int argc, char** argv) {
    const bool render = std::string_view(argv[1]) == "render";
    const auto usage = [&] {
        std::cerr << "Usage: ooa " << (render ? "render --target LAYOUT" : "decode --base|--scene")
                  << " INPUT -o OUTPUT.wav [--stream N] [--programme 0..7] [--overwrite]\n";
    };
    Request req;
    bool base{};
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help") { usage(); return 0; }
        if (arg == "--base" && !render) base = true;
        else if (arg == "--scene" && !render) req.scene = true;
        else if (arg == "--overwrite") req.overwrite = true;
        else if ((arg == "-o" || arg == "--output") && i+1 < argc) req.output = argv[++i];
        else if (arg == "--target" && render && i+1 < argc) req.target = argv[++i];
        else if ((arg == "--programme" || (arg == "--stream" && !req.stream)) && i+1 < argc) {
            const std::string_view value(argv[++i]);
            const auto end = value.data() + value.size();
            uint32_t n{};
            const auto parsed = std::from_chars(value.data(), end, n);
            if (parsed.ec != std::errc{} || parsed.ptr != end || (arg == "--programme" && n > 7)) {
                usage();
                return 2;
            }
            if (arg == "--stream") req.stream = n;
            else req.programme = n;
        } else if (!arg.starts_with('-') && req.input.empty()) req.input = argv[i];
        else { usage(); return 2; }
    }
    if (req.input.empty() || req.output.empty() ||
        (render ? !targets.contains(req.target) : base == req.scene)) { usage(); return 2; }
    req.scene = req.scene || render;
    try {
        convert(req);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
} // namespace cli
