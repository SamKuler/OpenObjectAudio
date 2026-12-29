// SPDX-License-Identifier: Apache-2.0
// C11 client using only the public headers and the two negotiated tables.
#include <ooa/io.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

static ooa_api_v1 core;
static ooa_io_api_v1 io;
static unsigned created, destroyed;

static int supports(uint32_t feature) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(core.query_capability(&query, &info) == OOA_OK);
    return info.supported != 0;
}

static void negotiate(void) {
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(core), &core) == OOA_OK);
    CHECK(ooa_io_get_api(OOA_IO_ABI_MAJOR + 1, 0, sizeof(io), &io) == OOA_ABI_MISMATCH);
    // ABI 1.0 requires the complete table, including the final render_file pointer.
    memset(&io, 0xa5, sizeof(io));
    const uint32_t prefix = offsetof(ooa_io_api_v1, stats);
    CHECK(ooa_io_get_api(OOA_IO_ABI_MAJOR, 0, prefix - 1, &io) == OOA_BUFFER_TOO_SMALL);
    for (size_t i = 0; i < sizeof(io); ++i) CHECK(((unsigned char*)&io)[i] == 0xa5);
    CHECK(ooa_io_get_api(1, 1, prefix, &io) == OOA_BUFFER_TOO_SMALL);
    CHECK(ooa_io_get_api(1, 0, prefix, &io) == OOA_OK);
    CHECK(io.written_size == prefix && io.render_file);
    for (size_t i = prefix; i < sizeof(io); ++i) CHECK(((unsigned char*)&io)[i] == 0xa5);
    const uint32_t v11 = offsetof(ooa_io_api_v1, ac4_mix);
    // ABIs 1.2 through 1.8 share a table size. Older hosts negotiate
    // their own minimum even when newer render flags are available.
    for (uint32_t minor = 2; minor <= OOA_IO_ABI_MINOR; ++minor) {
        CHECK(ooa_io_get_api(1, minor, sizeof(io) - 1, &io) == OOA_BUFFER_TOO_SMALL);
        ooa_io_api_v1 compatible = {0};
        CHECK(ooa_io_get_api(1, minor, sizeof(compatible), &compatible) == OOA_OK);
        CHECK(compatible.abi_minor >= minor && compatible.written_size == sizeof(compatible) && compatible.dts_branch);
    }
    CHECK(ooa_io_get_api(1, 1, v11 - 1, &io) == OOA_BUFFER_TOO_SMALL);
    CHECK(ooa_io_get_api(1, 1, v11, &io) == OOA_OK);
    CHECK(io.written_size == v11 && io.stats);
    CHECK(ooa_io_get_api(1, 0, sizeof(io) - 1, &io) == OOA_OK);
    CHECK(io.written_size == v11);
    for (size_t i = v11; i < sizeof(io); ++i) CHECK(((unsigned char*)&io)[i] == 0xa5);
    CHECK(ooa_io_get_api(OOA_IO_ABI_MAJOR, OOA_IO_ABI_MINOR, sizeof(io), &io) == OOA_OK);
    CHECK(io.abi_major == OOA_IO_ABI_MAJOR && io.abi_minor >= OOA_IO_ABI_MINOR && io.written_size == sizeof(io));
    ooa_io_api_v1 future;
    CHECK(ooa_io_get_api(OOA_IO_ABI_MAJOR, io.abi_minor + 1, sizeof(future), &future) == OOA_ABI_MISMATCH);
    CHECK(io.probe && io.open && io.read && io.seek && io.close && io.render_file);
    CHECK(io.stats && io.ac4_mix && io.dts_mix && io.dts_branch);
}

static ooa_status OOA_CALL short_core(uint32_t major, uint32_t minor, uint32_t size, void* out) {
    const uint32_t prefix = offsetof(ooa_api_v1, decoder_create);
    CHECK(size >= prefix);
    return ooa_get_api(major, minor, prefix, out);
}

static ooa_status OOA_CALL create_decoder(const ooa_decoder_config* config, ooa_decoder** out) {
    const ooa_status status = core.decoder_create(config, out);
    if (status == OOA_OK) ++created;
    return status;
}

static void OOA_CALL destroy_decoder(ooa_decoder* decoder) {
    if (decoder) ++destroyed;
    core.decoder_destroy(decoder);
}

static ooa_status OOA_CALL tracked_core(uint32_t major, uint32_t minor, uint32_t size, void* out) {
    ooa_api_v1* table = out;
    CHECK(ooa_get_api(major, minor, size, out) == OOA_OK);
    CHECK(table->written_size >= offsetof(ooa_api_v1, decoder_push));
    table->decoder_create = create_decoder;
    table->decoder_destroy = destroy_decoder;
    return OOA_OK;
}

static void diagnostic(const ooa_io_error* error) {
    CHECK(error->written_size == sizeof(*error) && error->required_size == sizeof(*error));
    CHECK(error->operation[0] && error->message[0]);
}

struct directory {
    unsigned streams, programmes;
    ooa_status status;
};

static ooa_status OOA_CALL stream(void* user, const ooa_io_stream* s) {
    struct directory* dir = user;
    CHECK(s->struct_size >= sizeof(*s) && s->index == 0 && s->codec && !strcmp(s->codec, "eac3"));
    CHECK(s->sample_rate == 48000 && s->channels == 5);  // Encoded 5.0, rendered below to 5.1.
    ++dir->streams;
    return dir->status;
}

static ooa_status OOA_CALL programme(void* user, const ooa_io_programme* p) {
    struct directory* dir = user;
    CHECK(dir->streams == 1 && p->struct_size >= sizeof(*p));
    CHECK(p->stream == 0 && p->programme == 0 && p->sample_rate == 48000 && !p->dependents);
    ++dir->programmes;
    return OOA_OK;
}

static void probe(const char* path) {
    struct directory dir = {0};
    ooa_io_probe_config cfg = {.struct_size = sizeof(cfg), .stream = 0, .user = &dir,
                               .on_stream = stream, .on_programme = programme};
    CHECK(io.probe(short_core, path, &cfg, NULL) == OOA_ABI_MISMATCH);
    CHECK(io.probe(ooa_get_api, path, &cfg, NULL) == OOA_OK);
    CHECK(dir.streams == 1 && dir.programmes == 1);
    dir = (struct directory){.status = OOA_IO_CANCELLED};
    CHECK(io.probe(ooa_get_api, path, &cfg, NULL) == OOA_IO_CANCELLED);
    CHECK(dir.streams == 1 && !dir.programmes);
}

// c_api_room.ec3 is one authored AU. Raw output retains the full JOC filter response.
enum { channels = 6, frames = 577 + 1536 + 575 };
enum { max_channels = 64, old_info = offsetof(ooa_io_info, speakers) + 16 * sizeof(ooa_speaker) };
static float reference[max_channels][frames];
static unsigned reference_channels;

static void render_reference(const char* path, ooa_array speakers) {
    uint8_t bytes[432];
    FILE* file = fopen(path, "rb");
    CHECK(file && fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes) && fclose(file) == 0);
    ooa_decoder_config dc = {.struct_size = sizeof(dc), .intent = OOA_COMPLETE_SCENE};
    ooa_decoder* decoder = NULL;
    CHECK(core.decoder_create(&dc, &decoder) == OOA_OK);
    ooa_input input = {.struct_size = sizeof(input), .bytes = bytes, .byte_count = sizeof(bytes)};
    uint64_t consumed = 0;
    CHECK(core.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == sizeof(bytes));
    CHECK(core.decoder_finish(decoder) == OOA_OK);
    ooa_frame* frame = NULL;
    CHECK(core.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED);
    ooa_stream_config pending = INIT(ooa_stream_config);
    CHECK(core.decoder_pending_config(decoder, &pending) == OOA_OK);
    CHECK(core.decoder_accept_config(decoder, pending.config_id, 0) == OOA_OK);

    ooa_render_config rc = {.struct_size = sizeof(rc), .profile = OOA_OAMD_PROFILE,
                            .layout = OOA_5_1, .sample_rate = 48000};
    reference_channels = speakers.count ? speakers.count : channels;
#if OOA_IO_ABI_MINOR >= 3
    if (speakers.count) {
        rc.layout = OOA_LAYOUT_CUSTOM;
        rc.speakers = speakers;
        rc.native_profile_known = 1;
        rc.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    }
#endif
    ooa_renderer* renderer = NULL;
    CHECK(core.renderer_create(&rc, &renderer) == OOA_OK);
    uint32_t at = 0;
    ooa_status status;
    while ((status = core.decoder_receive(decoder, &frame)) == OOA_OK) {
        CHECK(at < frames);
        float* planes[max_channels];
        for (unsigned c = 0; c < reference_channels; ++c) planes[c] = reference[c] + at;
        ooa_audio_buffer out = {sizeof(out), reference_channels, frames - at, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(core.renderer_process(renderer, frame, &out, &result) == OOA_OK);
        CHECK(result.output_frames > 0 && result.output_frames <= frames - at);
        at += result.output_frames;
        core.frame_release(frame);
    }
    CHECK(status == OOA_END && at == frames);
    core.renderer_destroy(renderer);
    core.decoder_destroy(decoder);
    for (unsigned c = reference_channels > 1 ? reference_channels - 2 : 0; c < reference_channels; ++c) {
        int signal = 0;
        for (unsigned i = 0; i < frames; ++i) signal |= reference[c][i] > 0.01f;
        CHECK(signal);
    }
}

static void read_range(ooa_pcm_cursor* cursor, uint32_t at, uint32_t end, int interleaved) {
    // Padding separates neighbouring interleaved frames in the host's ring buffer.
    enum { capacity = 257 };
    const unsigned stride = reference_channels + 1;
    float samples[capacity * (max_channels + 1)], *planes[max_channels];
    uint32_t strides[max_channels];
    for (unsigned c = 0; c < reference_channels; ++c) {
        planes[c] = samples + (interleaved ? c : c * capacity);
        strides[c] = interleaved ? stride : 1;
    }
    while (at < end) {
        for (unsigned i = 0; i < capacity * stride; ++i) samples[i] = 123;
        const uint32_t request = end - at < capacity ? end - at : capacity;
        ooa_audio_buffer out = {sizeof(out), reference_channels, request, planes, interleaved ? strides : NULL};
        ooa_io_block block = INIT(ooa_io_block);
        CHECK(io.read(cursor, &out, &block, NULL) == OOA_OK);
        CHECK(block.written_size == sizeof(block) && block.start_sample == at);
        CHECK(block.frames && block.frames <= request);
        for (unsigned i = 0; i < capacity; ++i) {
            for (unsigned c = 0; c < reference_channels; ++c)
                CHECK(planes[c][i * strides[c]] == (i < block.frames ? reference[c][at + i] : 123));
            if (interleaved) CHECK(samples[i * stride + reference_channels] == 123);
        }
        at += block.frames;
    }
}

static uint32_t OOA_CALL cancel(void* user) {
    ++*(unsigned*)user;
    return 1;
}

static void playback(const char* path, int enabled) {
    ooa_io_config cfg = {.struct_size = sizeof(cfg), .stream = OOA_IO_AUTO_STREAM, .layout = OOA_5_1};
    ooa_io_info info = INIT(ooa_io_info);
    ooa_io_error error = INIT(ooa_io_error);
    ooa_pcm_cursor *first = NULL, *second = NULL;
    CHECK(io.open(short_core, path, &cfg, &first, &info, &error) == OOA_ABI_MISMATCH && !first);
    diagnostic(&error);
    error = (ooa_io_error)INIT(ooa_io_error);
    const ooa_status status = io.open(tracked_core, path, &cfg, &first, &info, &error);
    if (!enabled) {
        CHECK(status == OOA_UNSUPPORTED && !first);
        diagnostic(&error);
        return;
    }
    CHECK(status == OOA_OK && first);
    CHECK(info.written_size == sizeof(info) && info.stream == 0 && info.programme == 0);
    CHECK(info.layout == OOA_5_1 && info.sample_rate == 48000 && info.channels == channels);
    CHECK(!info.frame_count_known || info.frame_count == frames);
    const uint32_t roles[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE,
                              OOA_LFE, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    for (unsigned c = 0; c < channels; ++c) CHECK(info.speakers[c].role == roles[c]);
    render_reference(path, (ooa_array){0});
    read_range(first, 0, 913, 1);
    CHECK(created > 0);
    const unsigned opened = created;
    CHECK(io.seek(first, 123, NULL, NULL, NULL) == OOA_OK);
    read_range(first, 123, 913, 0);
    CHECK(created == opened);
    ooa_io_stats stats = INIT(ooa_io_stats);
    CHECK(io.stats(first, &stats) == OOA_UNSUPPORTED);
    cfg.struct_size = offsetof(ooa_io_config, index_path);  // ABI 1.0
    cfg.index_path = "must not be read";
    cfg.stream = info.stream;
    CHECK(io.open(ooa_get_api, path, &cfg, &second, &info, NULL) == OOA_OK && second);
    read_range(second, 0, 1123, 0);

    float values[channels], *planes[channels];
    for (unsigned c = 0; c < channels; ++c) planes[c] = values + c;
    ooa_audio_buffer out = {sizeof(out), channels, 0, planes, NULL};
    ooa_io_block block = INIT(ooa_io_block);
    CHECK(io.read(first, &out, &block, NULL) == OOA_BUFFER_TOO_SMALL);
    read_range(first, 913, 914, 0);
    CHECK(io.seek(first, frames + 1, NULL, NULL, &error) == OOA_INVALID_ARGUMENT);
    diagnostic(&error);
    read_range(first, 914, 1179, 1);
    unsigned calls = 0;
    CHECK(io.seek(first, 2200, cancel, &calls, NULL) == OOA_IO_CANCELLED && calls);
    read_range(first, 1179, frames, 0);
    out.frame_capacity = 1;
    CHECK(io.read(first, &out, &block, NULL) == OOA_END);
    CHECK(io.seek(first, 1511, NULL, NULL, NULL) == OOA_OK);
    read_range(first, 1511, 1949, 1);
    CHECK(io.seek(first, frames, NULL, NULL, NULL) == OOA_OK);
    CHECK(io.read(first, &out, &block, NULL) == OOA_END);
    io.close(first);
    read_range(second, 1123, frames, 1);
    CHECK(io.read(second, &out, &block, NULL) == OOA_END);
    io.close(second);
}

#if OOA_IO_ABI_MINOR >= 3
static void legacy_info(const char* path) {
    ooa_io_info info;
    memset(&info, 0xa5, sizeof(info));
    info.struct_size = old_info;
    ooa_io_config cfg = {.struct_size = offsetof(ooa_io_config, speakers), .layout = OOA_5_1,
                         .index_path = "unused.idx", .speakers = {NULL, 64, 0}};
    ooa_pcm_cursor* cursor = NULL;
    // A 1.1 caller passes index_path but has no speaker array. JOC rejects a TrueHD index.
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_UNSUPPORTED && !cursor);
    cfg.index_path = NULL;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_OK);
    CHECK(info.struct_size == old_info && info.written_size == old_info && info.channels == channels);
    CHECK(info.required_size == sizeof(info) && info.speakers[5].role == OOA_SURROUND_RIGHT);
    for (size_t i = old_info; i < sizeof(info); ++i) CHECK(((unsigned char*)&info)[i] == 0xa5);
    io.close(cursor);
#if OOA_IO_ABI_MINOR >= 4
    // A 1.3 configuration ends after speakers. Make an accidental read of
    // either 1.4 field observable on a JOC stream.
    cfg.struct_size = offsetof(ooa_io_config, truehd_render_flags);
    cfg.speakers.count = 0;
    cfg.truehd_render_flags = OOA_TRUEHD_RENDER_96K;
    cfg.truehd_assume_au_offset = 1;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_OK);
    read_range(cursor, 0, 1536, 1);
    io.close(cursor);
    cfg.struct_size = sizeof(cfg);
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
#endif
#if OOA_IO_ABI_MINOR >= 6
    // A 1.5 host owns only the prefix, even when a later caller reuses the buffer.
    cfg.struct_size = offsetof(ooa_io_config, truehd_segment_mode);
    cfg.truehd_render_flags = cfg.truehd_assume_au_offset = 0;
    cfg.truehd_segment_mode = OOA_IO_TRUEHD_SEGMENT;
    cfg.truehd_segment = 1;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_OK);
    read_range(cursor, 0, 1536, 1);
    io.close(cursor);
    cfg.struct_size = sizeof(cfg);
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
#endif
#if OOA_IO_ABI_MINOR >= 7
    // A 1.6 prefix ends before the bank. Extending the prefix without
    // the opt-in flag must reject the now-visible filter settings.
    cfg.struct_size = offsetof(ooa_io_config, binaural_left_acn);
    cfg.truehd_segment_mode = cfg.truehd_segment = 0;
    cfg.binaural_sample_rate = 96000;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_OK);
    read_range(cursor, 0, 1536, 1);
    io.close(cursor);
    cfg.struct_size = sizeof(cfg);
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
    cfg.struct_size = offsetof(ooa_io_config, binaural_sample_rate);
    cfg.layout = OOA_BINAURAL;
    cfg.truehd_render_flags = OOA_TRUEHD_EXTERNAL_FILTERS;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_ABI_MISMATCH && !cursor);
#endif
#if OOA_IO_ABI_MINOR >= 8
    // An unavailable profile beyond the 1.7 prefix must leave the original
    // samples intact. A known selection needs its complete identifier.
    cfg = (ooa_io_config){.struct_size = offsetof(ooa_io_config, native_profile_known), .layout = OOA_5_1,
                          .native_profile_known = 1, .native_profile = UINT32_MAX};
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_OK);
    read_range(cursor, 0, frames, 1);
    io.close(cursor);
    cfg.struct_size = offsetof(ooa_io_config, native_profile);
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_ABI_MISMATCH && !cursor);
    cfg.struct_size = sizeof(cfg);
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_UNSUPPORTED && !cursor);
    cfg.native_profile_known = 2;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
#endif
}

static void invalid_target(const char* path) {
    ooa_speaker speaker = {sizeof(speaker), OOA_CUSTOM, 7, 1, 26, 0, 1};
    ooa_io_config cfg = {.struct_size = sizeof(cfg), .layout = OOA_STEREO,
                         .speakers = {&speaker, 1, sizeof(speaker)}};
    ooa_io_info info = INIT(ooa_io_info);
    ooa_pcm_cursor* cursor = NULL;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
    cfg.layout = OOA_LAYOUT_CUSTOM;
    cfg.speakers.count = 0;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
    cfg.speakers.count = max_channels + 1;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
    cfg.speakers.count = 1;
    cfg.speakers.stride = sizeof(speaker) - 1;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
#if OOA_IO_ABI_MINOR >= 8
    cfg.speakers.stride = sizeof(speaker);
    cfg.native_profile_known = 1;
    cfg.native_profile = OOA_NATIVE_RENDER_OOA_ROOM_V1;
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_INVALID_ARGUMENT && !cursor);
#endif
}

static void custom_target(const char* path, unsigned count) {
    // Extended records exercise byte strides. Place both active bed labels
    // on the final pair to verify routing beyond the legacy 16 planes.
    struct entry { ooa_speaker speaker; uint64_t extra; } entries[max_channels] = {0};
    for (unsigned i = 0; i < count; ++i) {
        ooa_speaker* s = &entries[i].speaker;
        *s = (ooa_speaker){sizeof(struct entry), OOA_CUSTOM, i + 1, 1, 170.0 - i * 5.0, 5.0, 1.5};
        if (count > 1 && i + 2 >= count) {
            s->role = i + 1 == count ? OOA_TOP_REAR_RIGHT : OOA_TOP_REAR_LEFT;
            s->custom_id = 0;
        }
    }
    ooa_io_config cfg = {.struct_size = sizeof(cfg), .layout = OOA_LAYOUT_CUSTOM,
                         .speakers = {entries, count, sizeof(struct entry)}};
    ooa_pcm_cursor* cursor = NULL;
    ooa_io_info info = INIT(ooa_io_info);
    if (count > 16) {
        info.struct_size = old_info;
        CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_BUFFER_TOO_SMALL && !cursor);
        info.struct_size = sizeof(info);
    }
    render_reference(path, cfg.speakers);
    CHECK(io.open(ooa_get_api, path, &cfg, &cursor, &info, NULL) == OOA_OK);
    CHECK(info.layout == OOA_LAYOUT_CUSTOM && info.channels == count);
    for (unsigned i = 0; i < count; ++i) {
        const ooa_speaker* s = &info.speakers[i];
        const ooa_speaker* in = &entries[i].speaker;
        CHECK(s->struct_size == sizeof(*s) && s->role == in->role && s->custom_id == in->custom_id);
        CHECK(s->position_known && s->azimuth == in->azimuth && s->elevation == in->elevation &&
              s->distance == in->distance);
    }
    memset(entries, 0, sizeof(entries));
    read_range(cursor, 0, frames, 1);
    CHECK(io.seek(cursor, 313, NULL, NULL, NULL) == OOA_OK);
    read_range(cursor, 313, frames, 0);
    io.close(cursor);
}

#endif

int main(int argc, char** argv) {
    CHECK(argc == 2 || argc == 3);
    negotiate();
    const int enabled = supports(OOA_CAP_JOC) && supports(OOA_CAP_OAMD_RENDER);
    if (argc == 3) CHECK(!strcmp(argv[2], enabled ? "1" : "0"));
    probe(argv[1]);
    playback(argv[1], enabled);
#if OOA_IO_ABI_MINOR >= 3
    if (enabled) {
        legacy_info(argv[1]);
        invalid_target(argv[1]);
        custom_target(argv[1], 1);
        custom_target(argv[1], max_channels);
    }
#endif
    CHECK(created == destroyed);
    return 0;
}
