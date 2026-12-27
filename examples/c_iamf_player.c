// SPDX-License-Identifier: Apache-2.0
// Decode and render a raw IAMF sequence on one worker, without an audio device.
// An optional output file receives every rendered block, then the drained
// tail, as interleaved native-endian float32.
#include <ooa/ooa.h>

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INIT(type) {.struct_size = sizeof(type)}

static ooa_api_v1 api;

typedef struct {
    ooa_renderer* renderer;
    uint32_t target;
    float* storage;
    float* planes[6];
    float peaks[6];
    ooa_audio_buffer output;
    ooa_oar_info oar;
    FILE* pcm;
    uint32_t sample_rate;
    uint64_t presentation, raw_frames, valid_frames, drained_frames;
} player;

static int supports(uint32_t feature, uint32_t flags) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature, .required_flags = flags};
    ooa_capability_info capability = INIT(ooa_capability_info);
    return api.query_capability(&query, &capability) == OOA_OK && capability.supported;
}

static ooa_status start_output(player* p, const ooa_frame* frame, const ooa_frame_info* info) {
    const ooa_oar_config target = {.struct_size = sizeof(target), .target = p->target};
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    ooa_status status = api.oar_create(&target, frame, &p->renderer, &diagnostic);
    if (status != OOA_OK) {
        if (diagnostic.message) fprintf(stderr, "%s\n", diagnostic.message);
        return status;
    }
    status = api.oar_info(p->renderer, &p->oar);
    if (status != OOA_OK) return status;
    p->presentation = info->presentation_id;
    p->sample_rate = info->sample_rate;
    const uint32_t capacity = info->sample_count > p->oar.tail_samples ? info->sample_count : p->oar.tail_samples;
    const uint32_t channels = p->oar.channel_count;
    if (channels > sizeof(p->planes) / sizeof(p->planes[0])) return OOA_UNSUPPORTED;
    p->storage = calloc((size_t)capacity * channels, sizeof(float));
    if (!p->storage) return OOA_OUT_OF_MEMORY;
    for (uint32_t c = 0; c < channels; ++c)
        p->planes[c] = p->storage + (size_t)c * capacity;
    p->output = (ooa_audio_buffer){sizeof(p->output), channels, capacity, p->planes, NULL};
    return OOA_OK;
}

static ooa_status write_pcm(player* p, uint32_t frames) {
    for (uint32_t n = 0; p->pcm && n < frames; ++n)
        for (uint32_t c = 0; c < p->output.channel_count; ++c)
            if (fwrite(&p->planes[c][n], sizeof(float), 1, p->pcm) != 1) return OOA_IO_ERROR;
    return OOA_OK;
}

static ooa_status render_frame(player* p, const ooa_frame* frame) {
    if (!p->renderer) {
        ooa_frame_info info = INIT(ooa_frame_info);
        ooa_status status = api.frame_info(frame, &info);
        if (status == OOA_OK) status = start_output(p, frame, &info);
        if (status != OOA_OK) return status;
    }
    ooa_render_result result = INIT(ooa_render_result);
    const ooa_status status = api.renderer_process(p->renderer, frame, &p->output, &result);
    if (status != OOA_OK) return status;
    const uint32_t start = result.codec_valid.begin_known ? result.codec_valid.begin : 0;
    const uint32_t end = result.codec_valid.end_known ? result.codec_valid.end : result.output_frames;
    p->raw_frames += result.output_frames;
    p->valid_frames += end - start;
    if (write_pcm(p, result.output_frames) != OOA_OK) return OOA_IO_ERROR;
    for (uint32_t c = 0; c < p->output.channel_count; ++c)
        for (uint32_t n = start; n < end; ++n) {
            const float sample = p->planes[c][n];
            const float magnitude = sample < 0 ? -sample : sample;
            if (magnitude > p->peaks[c]) p->peaks[c] = magnitude;
        }
    return OOA_OK;
}

static ooa_status receive_frames(ooa_iamf_reader* reader, player* p) {
    for (;;) {
        ooa_frame* frame = NULL;
        ooa_status status = api.iamf_reader_receive(reader, &frame);
        if (status != OOA_OK) return status;
        status = render_frame(p, frame);
        api.frame_release(frame);
        if (status != OOA_OK) return status;
    }
}

static ooa_status play(FILE* input, ooa_iamf_reader* reader, player* p) {
    uint8_t bytes[4096];
    size_t count;
    while ((count = fread(bytes, 1, sizeof(bytes), input)) != 0) {
        for (size_t at = 0; at < count;) {
            uint32_t accepted = 0;
            ooa_status status = api.iamf_reader_push(reader, bytes + at, (uint32_t)(count - at), &accepted);
            if (status != OOA_OK && status != OOA_NEED_INPUT && status != OOA_NEED_OUTPUT) return status;
            at += accepted;
            status = receive_frames(reader, p);
            if (status != OOA_NEED_INPUT) return status;
        }
    }
    if (ferror(input)) {
        perror("Read IAMF input");
        return OOA_INVALID_STATE;
    }
    ooa_status status = api.iamf_reader_finish(reader);
    if (status != OOA_OK && status != OOA_END) return status;
    status = receive_frames(reader, p);
    if (status != OOA_END) return status;
    if (!p->renderer) return OOA_TRUNCATED;

    for (;;) {
        ooa_render_result result = INIT(ooa_render_result);
        status = api.renderer_drain_audio(p->renderer, &p->output, &result);
        if (status == OOA_END) return OOA_OK;
        if (status != OOA_OK) return status;
        p->drained_frames += result.output_frames;
        if (write_pcm(p, result.output_frames) != OOA_OK) return OOA_IO_ERROR;
    }
}

static int presentation_id(const char* text, uint32_t* id) {
    char* end = NULL;
    errno = 0;
    const unsigned long n = strtoul(text, &end, 10);
    if (text[0] < '0' || text[0] > '9' || *end || errno || n > UINT32_MAX) return 0;
    *id = (uint32_t)n;
    return 1;
}

int main(int argc, char** argv) {
    ooa_iamf_config config = INIT(ooa_iamf_config);
    if (argc < 3 || argc > 5 || (strcmp(argv[2], "5.1") && strcmp(argv[2], "binaural")) ||
        (argc >= 4 && !presentation_id(argv[3], &config.presentation_id))) {
        fprintf(stderr, "usage: ooa_c_iamf_player <input.iamf> <5.1|binaural> [presentation-id [output.f32]]\n");
        return 2;
    }
    config.presentation_id_known = argc >= 4;
    const ooa_status negotiation = ooa_get_api(OOA_ABI_MAJOR, 3, sizeof(api), &api);
    if (negotiation != OOA_OK) {
        fprintf(stderr, "IAMF playback needs OpenObjectAudio ABI 1.3 (OOA status %d).\n", (int)negotiation);
        return 1;
    }
    if (!supports(OOA_CAP_IAMF_DECODE, 0) || !supports(OOA_CAP_OAR_RENDER, 0)) {
        fprintf(stderr, "IAMF/OAR is unavailable in this SDK (OOA status %d).\n", (int)OOA_UNSUPPORTED);
        return 1;
    }
    FILE* input = fopen(argv[1], "rb");
    if (!input) {
        perror(argv[1]);
        return 1;
    }

    player p = {.target = strcmp(argv[2], "5.1") == 0 ? OOA_5_1 : OOA_BINAURAL,
                .oar = INIT(ooa_oar_info)};
    // Let older libraries retain their original highest-layer behaviour.
    if (p.target == OOA_BINAURAL) {
        if (supports(OOA_CAP_IAMF_DECODE, OOA_IAMF_HEADPHONE_LAYERS))
            config.required_flags = OOA_IAMF_HEADPHONE_LAYERS;
    } else if (api.abi_minor >= 5) {
        config.playback_sound_system_known = 1;
        config.playback_sound_system = 1;  // IAMF system B, 5.1.
    }
    if (argc == 5 && !(p.pcm = fopen(argv[4], "wb"))) {
        perror(argv[4]);
        fclose(input);
        return 1;
    }
    ooa_iamf_reader* reader = NULL;
    ooa_status status = api.iamf_reader_create(&config, &reader);
    if (status == OOA_OK) status = play(input, reader, &p);
    fclose(input);
    if (status == OOA_OK) {
        for (uint32_t c = 0; c < p.oar.channel_count; ++c) {
            ooa_oar_channel_view channel = INIT(ooa_oar_channel_view);
            status = api.oar_channel(p.renderer, c, &channel);
            if (status != OOA_OK) break;
            printf("channel=%s peak=%g\n", channel.name, (double)p.peaks[c]);
        }
    }
    if (status == OOA_OK) {
        printf("presentation=%" PRIu64 " sample_rate=%" PRIu32 " raw_frames=%" PRIu64
               " valid_frames=%" PRIu64 " delay=%" PRIu32 " drained_frames=%" PRIu64 "\n",
               p.presentation, p.sample_rate, p.raw_frames, p.valid_frames, p.oar.delay_samples, p.drained_frames);
    } else {
        ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
        if (reader && api.iamf_reader_diagnostic(reader, &diagnostic) == OOA_OK && diagnostic.message)
            fprintf(stderr, "IAMF stage %" PRIu32 " at byte %" PRIu64 ": %s\n", diagnostic.stage,
                    diagnostic.source_byte_offset, diagnostic.message);
        fprintf(stderr, "IAMF playback failed with OOA status %d\n", (int)status);
    }
    if (p.pcm && fclose(p.pcm) != 0 && status == OOA_OK) {
        perror(argv[4]);
        status = OOA_IO_ERROR;
    }
    api.renderer_destroy(p.renderer);
    api.iamf_reader_destroy(reader);
    free(p.storage);
    return status == OOA_OK ? 0 : 1;
}
