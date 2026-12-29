// SPDX-License-Identifier: Apache-2.0
#include "truehd_playback.hpp"
#include "io_render.hpp"
#include "../api/layout.hpp"
#include "../container/reader.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
namespace ooa::io {
namespace {

void record(ooa_io_error* out, const char* operation, const char* message,
            std::optional<uint64_t> offset = std::nullopt, const Failure* diagnostic = nullptr) noexcept {
    if (!out) return;
    out->written_size = out->required_size = sizeof(*out);
    out->offset_known = offset.has_value();
    out->source_byte_offset = offset.value_or(0);
    out->core_known = diagnostic && diagnostic->stage.has_value();
    out->core_stage = out->core_known ? *diagnostic->stage : 0;
    out->detail = diagnostic ? diagnostic->detail : 0;
    out->bit_known = diagnostic && diagnostic->bit.has_value();
    out->source_bit_offset = out->bit_known ? *diagnostic->bit : 0;
    const auto copy = [](auto& field, std::string_view text) {
        auto n = std::min(text.size(), sizeof(field) - 1);
        while (n && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xc0) == 0x80) --n;
        std::memcpy(field, text.data(), n);
        field[n] = 0;
    };
    copy(out->operation, operation);
    copy(out->message, message);
}

template<class F>
ooa_status call(ooa_io_error* error, const char* operation, F action) noexcept {
    if (error && error->struct_size < sizeof(*error)) return OOA_BUFFER_TOO_SMALL;
    try {
        return action();
    } catch (const Failure& e) {
        record(error, e.operation.c_str(), e.message.c_str(), e.offset, &e);
        return e.status;
    } catch (const TruehdSeekIndex::Error& e) {
        const auto& d = e.diagnostic;
        record(error, "truehd", e.what(), d.byte_known ? std::optional<uint64_t>(d.source_byte_offset) : std::nullopt);
        if (error && d.status == e.status) {
            error->core_known = 1;
            error->core_stage = d.stage;
            error->detail = d.detail;
            error->bit_known = d.bit_known;
            error->source_bit_offset = d.source_bit_offset;
        }
        return e.status;
    } catch (const container::ReadError& e) {
        record(error, "demux", e.what(), e.offset);
        if (e.status == container::Status::unsupported) return OOA_UNSUPPORTED;
        return e.status == container::Status::read_error ? OOA_IO_ERROR : OOA_CORRUPT;
    } catch (const cli::InputError& e) {
        record(error, e.stage, e.what(), e.offset);
        return e.status;
    } catch (const std::bad_alloc&) {
        record(error, operation, "out of memory");
        return OOA_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        record(error, operation, e.what());
        return OOA_IO_ERROR;
    } catch (...) {
        record(error, operation, "file operation failed");
        return OOA_DEPENDENCY_ERROR;
    }
}

ooa_api_v1 bind_core(ooa_io_core core) {
    if (!core) fail(OOA_INVALID_ARGUMENT, "ooa_get_api", "missing core entry point");
    ooa_api_v1 api{};
    const auto status = core(OOA_ABI_MAJOR, 6, sizeof(api), &api);
    if (status != OOA_OK) fail(status, "ooa_get_api", "core API unavailable");
    if (api.abi_major != OOA_ABI_MAJOR || api.abi_minor < 6 ||
        api.written_size < offsetof(ooa_api_v1, renderer_drain_audio) + sizeof(api.renderer_drain_audio))
        fail(OOA_ABI_MISMATCH, "ooa_get_api", "incomplete core API");
    return api;
}

fs::path absolute_path(std::string_view utf8) {
    return fs::absolute(fs::path(std::u8string(utf8.begin(), utf8.end())));
}

fs::path local_path(const char* path) {
    if (!path || !*path) fail(OOA_INVALID_ARGUMENT, "open_input", "missing input path");
    auto source = absolute_path(path);
    if (!fs::exists(source)) fail(OOA_NOT_FOUND, "open_input", "input file not found");
    return source;
}

ooa_io_config validate(const ooa_io_config* config, ooa_io_info* info) {
    if (!config || config->struct_size < offsetof(ooa_io_config, index_path) || config->programme > 7 || !info)
        fail(OOA_INVALID_ARGUMENT, "configure", "expected a file configuration and programme 0..7");
    auto options = sized<ooa_io_config>();
    options.stream = config->stream;
    options.programme = config->programme;
    options.layout = config->layout;
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, index_path)) options.index_path = config->index_path;
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, speakers) && config->speakers.count)
        options.speakers = config->speakers;
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, truehd_render_flags))
        options.truehd_render_flags = config->truehd_render_flags;
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, truehd_assume_au_offset))
        options.truehd_assume_au_offset = config->truehd_assume_au_offset;
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, truehd_segment_mode)) {
        if (config->struct_size < OOA_END_FIELD(ooa_io_config, truehd_segment))
            fail(OOA_INVALID_ARGUMENT, "configure", "incomplete TrueHD segment selection");
        options.truehd_segment_mode = config->truehd_segment_mode;
        options.truehd_segment = config->truehd_segment;
        if (options.truehd_segment_mode > OOA_IO_TRUEHD_ALL_SEGMENTS ||
            (options.truehd_segment && options.truehd_segment_mode != OOA_IO_TRUEHD_SEGMENT))
            fail(OOA_INVALID_ARGUMENT, "configure", "invalid TrueHD segment selection");
    }
    const auto flags = options.truehd_render_flags;
    // The cursor selects its own snapshot policy.
    const bool valid_flags = options.layout == OOA_BINAURAL
        ? !(flags & (OOA_TRUEHD_CLONEABLE | OOA_TRUEHD_CLONE_HEAD_POSES)) && host::truehd_binaural_flags(flags)
        : !flags || host::truehd_speaker_rates(flags);
    if (options.truehd_assume_au_offset > 1 || !valid_flags)
        fail(OOA_INVALID_ARGUMENT, "configure", "invalid TrueHD render rate, clock or offset policy");
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, binaural_sample_rate)) {
        options.binaural_left_acn = config->binaural_left_acn;
        options.binaural_right_acn = config->binaural_right_acn;
        options.binaural_values_per_ear = config->binaural_values_per_ear;
        options.binaural_sample_rate = config->binaural_sample_rate;
        if (!(flags & OOA_TRUEHD_EXTERNAL_FILTERS) && (options.binaural_left_acn || options.binaural_right_acn ||
            options.binaural_values_per_ear || options.binaural_sample_rate))
            fail(OOA_INVALID_ARGUMENT, "configure", "external filters require OOA_TRUEHD_EXTERNAL_FILTERS");
    } else if ((flags & OOA_TRUEHD_EXTERNAL_FILTERS) ||
               config->struct_size >= OOA_END_FIELD(ooa_io_config, binaural_left_acn)) {
        fail(OOA_ABI_MISMATCH, "configure", "incomplete TrueHD binaural filter configuration");
    }
    const auto count = options.speakers.count;
    if ((options.layout == OOA_LAYOUT_CUSTOM) != (count != 0) || count > std::size(ooa_io_info{}.speakers))
        fail(OOA_INVALID_ARGUMENT, "layout", "custom layouts require 1..64 speakers, named layouts take none");
    if (config->struct_size >= OOA_END_FIELD(ooa_io_config, native_profile_known) && config->native_profile_known) {
        if (const auto status = host::validate_native_selection(*config, true); status != OOA_OK)
            fail(status, "configure", "invalid or incomplete native profile selection");
        options.native_profile_known = 1;
        options.native_profile = config->native_profile;
    }
    if (count) {
        if (options.native_profile_known && options.native_profile != OOA_NATIVE_RENDER_OOA_POLAR_V1)
            fail(OOA_INVALID_ARGUMENT, "layout", "custom speakers require the polar profile");
        options.native_profile_known = 1;
        options.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    }
    if (info->struct_size < offsetof(ooa_io_info, speakers) + std::max<uint32_t>(16, count) * sizeof(ooa_speaker))
        fail(OOA_BUFFER_TOO_SMALL, "configure", "short file info");
    return options;
}

void write_info(ooa_io_info* out, ooa_io_info info) {
    info.struct_size = out->struct_size;
    const auto capacity = (info.struct_size - offsetof(ooa_io_info, speakers)) / sizeof(ooa_speaker);
    const auto count = std::min(capacity, std::size(info.speakers));
    info.written_size = static_cast<uint32_t>(offsetof(ooa_io_info, speakers) + count * sizeof(ooa_speaker));
    info.required_size = sizeof(info);
    std::memcpy(out, &info, info.written_size);
}

// The cursor may rebuild renderers after the caller releases a strided array.
// Keep only complete fields known to this ABI and let the core check geometry.
std::vector<ooa_speaker> copy_speakers(ooa_array source) {
    if (!source.count) return {};
    if (!source.data || source.stride < OOA_END_FIELD(ooa_speaker, role) ||
        source.count > std::numeric_limits<ptrdiff_t>::max() / source.stride)
        fail(OOA_INVALID_ARGUMENT, "layout", "invalid speaker array");
    std::vector<ooa_speaker> speakers(source.count);
    for (size_t i = 0; i < speakers.size(); ++i) {
        const auto* entry = static_cast<const uint8_t*>(source.data) + i * source.stride;
        uint32_t size{};
        std::memcpy(&size, entry, sizeof(size));
        if (size > source.stride) fail(OOA_INVALID_ARGUMENT, "layout", "speaker exceeds array stride");
        const auto bytes = host::prefix<ooa_speaker>(size);
        if (bytes < OOA_END_FIELD(ooa_speaker, role)) fail(OOA_ABI_MISMATCH, "layout", "short speaker record");
        std::memcpy(&speakers[i], entry, bytes);
        speakers[i].struct_size = bytes;
    }
    return speakers;
}

void require_feature(const ooa_api_v1& api, uint32_t feature, const char* name, const ooa_io_config* native = nullptr,
                     uint32_t flags = 0) {
    auto query = sized<ooa_capability_query>();
    query.feature = feature;
    query.required_flags = flags;
    if (native) {
        query.native_profile_known = native->native_profile_known;
        query.native_profile = native->native_profile;
    }
    auto info = sized<ooa_capability_info>();
    const auto status = api.query_capability(&query, &info);
    if (status != OOA_OK || !info.supported)
        fail(status == OOA_OK ? OOA_UNSUPPORTED : status, "query_capability", name);
}

} // namespace
} // namespace ooa::io

struct ooa_pcm_cursor {
    ooa_api_v1 api;
    fs::path path;
    ooa::io::FileIdentity source_id = ooa::io::FileIdentity::read(path);
    ooa_io_config joc_config{};
    std::vector<ooa_speaker> speakers;
    std::unique_ptr<ooa::io::Playback> playback;
    std::unique_ptr<ooa::io::TruehdPlayback> truehd;

    const ooa_io_info& info() const { return truehd ? truehd->info() : playback->info(); }
    uint64_t position() const { return truehd ? truehd->position() : playback->position(); }

    template<class Accept>
    uint32_t take(uint64_t limit, Accept accept) {
        return truehd ? truehd->take(limit, accept) : playback->take(limit, accept);
    }

    ooa_pcm_cursor(ooa_io_core core, const char* source, ooa_io_config config,
                   cli::Outputs* batch = nullptr, uint64_t start = 0)
        : api(ooa::io::bind_core(core)), path(ooa::io::local_path(source)),
          speakers(ooa::io::copy_speakers(config.speakers)) {
        using namespace ooa::io;
        if (!speakers.empty()) config.speakers = {speakers.data(), config.speakers.count, sizeof(ooa_speaker)};
        auto input = open_directory(path);
        config.stream = select_audio(input, config.stream);
        if (is_truehd(input, config.stream)) {
            if (config.truehd_segment_mode && (!input || !input.matroska()))
                fail(OOA_INVALID_ARGUMENT, "select_segment", "TrueHD segments require Matroska");
            if (!speakers.empty() && api.abi_minor < 107)
                fail(OOA_ABI_MISMATCH, "layout", "custom TrueHD rendering requires core ABI 1.107");
            const bool binaural = config.layout == OOA_BINAURAL;
            if (config.truehd_render_flags && binaural) {
                if ((config.truehd_render_flags & OOA_TRUEHD_EXTERNAL_FILTERS) && api.abi_minor < 134)
                    fail(OOA_ABI_MISMATCH, "configure", "external TrueHD filters require core ABI 1.134");
                if (api.abi_minor < 114)
                    fail(OOA_ABI_MISMATCH, "configure", "96 kHz TrueHD binaural input requires core ABI 1.114");
                require_feature(api, OOA_CAP_TRUEHD_BINAURAL, "TrueHD binaural mode unavailable", nullptr,
                                config.truehd_render_flags | OOA_TRUEHD_CLONEABLE);
            }
            // Binaural flags describe the filter stage. Profile selection
            // applies to the virtual speakers that feed it.
            const auto speaker_flags = binaural ? 0u : config.truehd_render_flags;
            if (speaker_flags || config.native_profile_known) {
                if (speaker_flags && api.abi_minor < 111)
                    fail(OOA_ABI_MISMATCH, "configure", "96 kHz TrueHD rendering requires core ABI 1.111");
                require_feature(api, OOA_CAP_TRUEHD_RENDER, "TrueHD speaker render mode unavailable",
                                &config, speaker_flags);
            }
            std::optional<uint32_t> movie;
            std::vector<TruehdMap::Gap> gaps;
            const bool decimate = config.truehd_render_flags & OOA_TRUEHD_BINAURAL_96K;
            if (input && (config.index_path || decimate)) {
                const auto& file = input.file();
                const auto track = std::ranges::find(file.tracks, config.stream, &ooa::container::AudioTrack::index);
                if (track->status != ooa::container::Status::ok) throw ooa::container::ReadError(*track);
                if (input.mov()) {
                    if (config.index_path) movie = cache::movie_index(*track);
                    if (decimate) gaps = TruehdMap::movie_gaps(*track, file.movie_timescale);
                }
            }
            input.reset();
            fs::path index;
            if (config.index_path) {
                if (!*config.index_path) fail(OOA_INVALID_ARGUMENT, "index", "empty index path");
                index = absolute_path(config.index_path);
                config.index_path = nullptr;
            }
            truehd = std::make_unique<TruehdPlayback>(api, path, source_id, config, index, movie, gaps, batch, start);
            source_id.verify(path);
            return;
        }
        if (config.truehd_render_flags || config.truehd_assume_au_offset || config.truehd_segment_mode)
            fail(OOA_INVALID_ARGUMENT, "configure", "TrueHD options require a TrueHD track");
        if (config.index_path) fail(OOA_UNSUPPORTED, "index", "file index requires TrueHD");
        require_feature(api, OOA_CAP_JOC, "JOC decoder unavailable");
        if (config.layout == OOA_BINAURAL)
            require_feature(api, OOA_CAP_OAMD_BINAURAL, "OAMD headphone renderer unavailable");
        if (config.layout != OOA_BINAURAL || config.native_profile_known)
            require_feature(api, OOA_CAP_OAMD_RENDER, "OAMD renderer unavailable", &config);
        joc_config = config;
        playback = std::make_unique<Playback>(api, eac3_audio(std::move(input), config.stream), config);
        source_id.verify(path);
    }
};

namespace ooa::io {
namespace {

ooa_status OOA_CALL inspect(ooa_io_core core, const char* path, const ooa_io_probe_config* config,
                             ooa_io_error* error) {
    return call(error, "probe", [&] {
        if (!config || config->struct_size < sizeof(*config) ||
            (!config->on_stream && !config->on_programme) || config->programme_known > 1 ||
            (config->programme_known && (!config->on_programme || config->programme > 7)))
            fail(OOA_INVALID_ARGUMENT, "probe", "invalid probe configuration");
        bind_core(core);
        probe(local_path(path), *config);
        return OOA_OK;
    });
}

ooa_status OOA_CALL open_cursor(ooa_io_core core, const char* path, const ooa_io_config* config,
                                 ooa_pcm_cursor** out, ooa_io_info* info, ooa_io_error* error) {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    return call(error, "open", [&] {
        auto cursor = std::make_unique<ooa_pcm_cursor>(core, path, validate(config, info));
        write_info(info, cursor->info());
        *out = cursor.release();
        return OOA_OK;
    });
}

ooa_status OOA_CALL read(ooa_pcm_cursor* cursor, const ooa_audio_buffer* buffer, ooa_io_block* block,
                          ooa_io_error* error) {
    return call(error, "read", [&] {
        if (!cursor || !buffer || buffer->struct_size < sizeof(*buffer) || !block)
            fail(OOA_INVALID_ARGUMENT, "read", "missing cursor, buffer or block");
        if (block->struct_size < sizeof(*block) || !buffer->frame_capacity)
            fail(OOA_BUFFER_TOO_SMALL, "read", "empty buffer or short output header");
        auto& player = *cursor;
        if (buffer->channel_count != player.info().channels || !buffer->planes)
            fail(OOA_INVALID_ARGUMENT, "read", "output planes do not match layout");
        for (uint32_t i = 0; i < buffer->channel_count; ++i)
            if (!buffer->planes[i] || (buffer->sample_strides && !buffer->sample_strides[i]))
                fail(OOA_INVALID_ARGUMENT, "read", "invalid output plane or stride");
        block->written_size = block->required_size = sizeof(*block);
        block->start_sample = player.position();
        block->frames = player.take(buffer->frame_capacity, [&](auto planes, uint32_t offset, uint32_t count) {
            for (uint32_t i = 0; i < buffer->channel_count; ++i) {
                const float* src = planes[i].data + offset;
                float* dst = buffer->planes[i];
                const size_t stride = buffer->sample_strides ? buffer->sample_strides[i] : 1;
                if (stride == 1) std::copy_n(src, count, dst);
                else for (uint32_t j = 0; j < count; ++j) dst[j * stride] = src[j];
            }
        });
        return block->frames ? OOA_OK : OOA_END;
    });
}

ooa_status OOA_CALL seek(ooa_pcm_cursor* cursor, uint64_t sample, ooa_io_cancel cancel, void* user,
                          ooa_io_error* error) {
    return call(error, "seek", [&] {
        if (!cursor) fail(OOA_INVALID_ARGUMENT, "seek", "missing cursor");
        check_cancel(cancel, user);
        cursor->source_id.verify(cursor->path);
        if (cursor->truehd) {
            cursor->truehd->seek(sample, cancel, user, [&] { cursor->source_id.verify(cursor->path); });
            return OOA_OK;
        }
        if (cursor->info().frame_count_known && sample > cursor->info().frame_count)
            fail(OOA_INVALID_ARGUMENT, "seek", "sample beyond end of file");
        if (cursor->playback->seek_buffered(sample)) return OOA_OK;
        // JOC has no public decoder snapshot. Replay from the first AU to
        // reconstruct both predictor and filter history before swapping.
        auto input = open_directory(cursor->path);
        const auto stream = select_audio(input, cursor->joc_config.stream);
        if (is_truehd(input, stream)) fail(OOA_IO_ERROR, "source", "source file changed");
        auto candidate = std::make_unique<Playback>(cursor->api, eac3_audio(std::move(input), stream),
                                                    cursor->joc_config, cancel, user);
        candidate->skip_to(sample, cancel, user);
        check_cancel(cancel, user);
        cursor->source_id.verify(cursor->path);
        cursor->playback.swap(candidate);
        return OOA_OK;
    });
}

ooa_status OOA_CALL stats(const ooa_pcm_cursor* cursor, ooa_io_stats* out) {
    if (!cursor || !out) return OOA_INVALID_ARGUMENT;
    if (out->struct_size < sizeof(*out)) return OOA_BUFFER_TOO_SMALL;
    if (!cursor->truehd) return OOA_UNSUPPORTED;
    *out = cursor->truehd->stats();
    return OOA_OK;
}

void OOA_CALL close_cursor(ooa_pcm_cursor* cursor) { delete cursor; }

ooa_status OOA_CALL render_file(ooa_io_core core, const char* path, const char* output, const ooa_io_config* config,
                                 uint64_t start, uint64_t count, ooa_io_info* info, ooa_io_error* error) {
    return call(error, "render_file", [&] {
        const auto options = validate(config, info);
        if (!output || !*output || !count || (count != OOA_IO_ALL_FRAMES && count > UINT64_MAX - start))
            fail(OOA_INVALID_ARGUMENT, "render_file", "invalid destination or sample range");
        const auto dst = absolute_path(output);
        cli::Outputs outputs(dst, false);
        const bool adjacent = options.index_path && *options.index_path &&
            fs::equivalent(dst.parent_path(), absolute_path(options.index_path).parent_path());
        const auto stage = outputs.stage(dst);
        ooa_pcm_cursor player(core, path, options, adjacent ? &outputs : nullptr, start);
        const auto& format = player.info();
        if (format.frame_count_known &&
            (start > format.frame_count || (count != OOA_IO_ALL_FRAMES && count > format.frame_count - start)))
            fail(OOA_INVALID_ARGUMENT, "render_file", "range beyond EOF");
        if (player.truehd) {
            if (start) player.truehd->seek(start, nullptr, nullptr, [&] { player.source_id.verify(player.path); });
        } else player.playback->skip_to(start);
        std::vector<uint32_t> roles;
        if (format.layout != OOA_BINAURAL)
            for (uint32_t i = 0; i < format.channels; ++i) roles.push_back(format.speakers[i].role);
        cli::WaveFile wave(stage, format.sample_rate, format.channels, cli::ordered_mask(roles));
        const auto append = [&](auto planes, uint32_t offset, uint32_t n) { wave.append(planes, offset, n); };
        while (count) {
            const auto n = player.take(count, append);
            if (!n) {
                if (count != OOA_IO_ALL_FRAMES) fail(OOA_INVALID_ARGUMENT, "render_file", "range beyond EOF");
                break;
            }
            if (count != OOA_IO_ALL_FRAMES) count -= n;
        }
        if (!count) {
            if (player.truehd) player.truehd->finish_if_complete();
            else if (format.frame_count_known && player.position() == format.frame_count) player.playback->finish();
        }
        wave.close();
        outputs.publish();
        write_info(info, format);
        info->frame_count_known = 1;
        info->frame_count = player.position() - start;
        return OOA_OK;
    });
}

// Render serially. The sink can stop decoding without buffering the rest
// of a programme or asking the host to allocate the maximum block size.
template<class Config, class Render>
ooa_status render_blocks(const char* operation, const char* path, const Config* config,
                         ooa_io_pcm_fn callback, void* user, ooa_io_error* error, Render render) {
    return call(error, operation, [&] {
        if (!config || config->struct_size < sizeof(Config) || !callback)
            fail(OOA_INVALID_ARGUMENT, operation, "expected configuration and PCM callback");
        const auto file = local_path(path);
        if (!fs::is_regular_file(file)) fail(OOA_INVALID_ARGUMENT, operation, "expected a local regular file");
        uint64_t position{};
        uint32_t rate{};
        std::vector<uint32_t> channels;
        const PcmSink sink = [&](uint32_t hz, std::span<const uint32_t> roles, std::span<const float> pcm) {
            if (pcm.empty()) return;
            if (!position) {
                rate = hz;
                channels.assign(roles.begin(), roles.end());
            } else if (hz != rate || !std::ranges::equal(channels, roles)) {
                fail(OOA_UNSUPPORTED, operation, "PCM format changed during rendering");
            }
            const auto frames = static_cast<uint32_t>(pcm.size() / roles.size());
            const ooa_io_pcm block{sizeof(ooa_io_pcm), hz, static_cast<uint32_t>(roles.size()), frames,
                                   position, roles.data(), pcm.data()};
            const auto status = callback(user, &block);
            if (status != OOA_OK)
                fail(status < 0 ? status : OOA_INVALID_ARGUMENT, operation,
                     status == OOA_IO_CANCELLED ? "render cancelled" : "PCM callback failed");
            position += frames;
        };
        render(file, *config, sink);
        if (!position) fail(OOA_INVALID_ARGUMENT, operation, "no PCM in selected interval");
        return OOA_OK;
    });
}

ooa_status OOA_CALL render_ac4_mix(const char* path, const ooa_io_ac4_mix_config* config,
                                    ooa_io_pcm_fn callback, void* user, ooa_io_error* error) {
#ifdef OOA_HAVE_AC4_ASF
    return render_blocks("ac4_mix", path, config, callback, user, error, ac4_mix);
#else
    return call(error, "ac4_mix", []() -> ooa_status {
        fail(OOA_UNSUPPORTED, "ac4_mix", "AC-4 ASF not built");
    });
#endif
}

ooa_status OOA_CALL render_dts_mix(const char* path, const ooa_io_dts_mix_config* config,
                                    ooa_io_pcm_fn callback, void* user, ooa_io_error* error) {
#ifdef OOA_HAVE_DTS_CORE
    return render_blocks("dts_mix", path, config, callback, user, error, dts_mix);
#else
    return call(error, "dts_mix", []() -> ooa_status {
        fail(OOA_UNSUPPORTED, "dts_mix", "DTS mix not built");
    });
#endif
}

ooa_status OOA_CALL render_dts_branch(ooa_io_core core, const char* path, const ooa_io_dts_branch_config* config,
                                       ooa_io_pcm_fn callback, void* user, ooa_io_error* error) {
#ifdef OOA_CLI_DTS
    return render_blocks("dts_branch", path, config, callback, user, error,
        [core](const auto& file, const auto& options, const PcmSink& sink) {
            dts_branch(bind_core(core), file, options, sink);
        });
#else
    return call(error, "dts_branch", []() -> ooa_status {
        fail(OOA_UNSUPPORTED, "dts_branch", "DTS not built");
    });
#endif
}

} // namespace
} // namespace ooa::io

extern "C" OOA_IO_PUBLIC ooa_status OOA_CALL ooa_io_get_api(uint32_t major, uint32_t minor,
                                                             uint32_t capacity, void* out) {
    using namespace ooa::io;
    if (!out) return OOA_INVALID_ARGUMENT;
    if (major != OOA_IO_ABI_MAJOR || minor > OOA_IO_ABI_MINOR) return OOA_ABI_MISMATCH;
    // An older caller can request its own minor with a larger buffer.
    // Write only complete ABI revisions, even for intermediate capacities.
    // ABI 1.2 through 1.8 share one function table.
    constexpr uint32_t sizes[]{offsetof(ooa_io_api_v1, stats), offsetof(ooa_io_api_v1, ac4_mix), sizeof(ooa_io_api_v1)};
    if (capacity < sizes[std::min<size_t>(minor, std::size(sizes) - 1)]) return OOA_BUFFER_TOO_SMALL;
    const auto size = *std::prev(std::ranges::upper_bound(sizes, capacity));
    const ooa_io_api_v1 api{OOA_IO_ABI_MAJOR, OOA_IO_ABI_MINOR, size, inspect, open_cursor,
                             ooa::io::read, seek, close_cursor, render_file, stats,
                             render_ac4_mix, render_dts_mix, render_dts_branch};
    std::memcpy(out, &api, size);
    return OOA_OK;
}
