// SPDX-License-Identifier: Apache-2.0
// Consume a raw AC-3/E-AC-3 byte stream through the installed C API.
#include <ooa/ooa.h>
#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct signal_statistics {
    uint64_t id, samples;
    double peak;
};

struct consumer {
    ooa_api_v1 api;
    ooa_decoder* decoder;
    uint64_t epoch, configurations, frames, pcm_frames, sample_values;
    uint64_t input_bytes, backpressure_events, partial_pushes;
    uint32_t signal_count;
    struct signal_statistics* signals;
};

static void usage(const char* executable) {
    fprintf(stderr, "Usage: %s [--scene] [--chunk-size N] FILE.ac3|FILE.ec3\n", executable);
}

static void report_error(const struct consumer* c, const char* operation, ooa_status status) {
    fprintf(stderr, "%s failed: status=%" PRId32, operation, status);
    if (status == OOA_UNSUPPORTED)
        fputs(" (unsupported by this build or decoding mode)", stderr);
    else if (status == OOA_TRUNCATED)
        fputs(" (truncated input)", stderr);
    if (c->decoder) {
        ooa_diagnostic diagnostic = {.struct_size = sizeof(diagnostic)};
        if (c->api.decoder_diagnostic(c->decoder, &diagnostic) == OOA_OK) {
            fprintf(stderr, ", stage=%u, detail=%" PRId32, diagnostic.stage, diagnostic.detail);
            if (diagnostic.byte_known)
                fprintf(stderr, ", byte=%" PRIu64, diagnostic.source_byte_offset);
            if (diagnostic.bit_known)
                fprintf(stderr, ", bit=%" PRIu64, diagnostic.source_bit_offset);
            if (diagnostic.message)
                fprintf(stderr, ": %s", diagnostic.message);
        }
    }
    fputc('\n', stderr);
}

static void print_signals(const struct consumer* c) {
    for (uint32_t i = 0; i < c->signal_count; ++i)
        printf("signal epoch=%" PRIu64 " id=%" PRIu64 " samples=%" PRIu64 " peak=%.9g\n",
               c->epoch, c->signals[i].id, c->signals[i].samples, c->signals[i].peak);
}

static int accept_config(struct consumer* c) {
    ooa_stream_config config = {.struct_size = sizeof(config)};
    ooa_status status = c->api.decoder_pending_config(c->decoder, &config);
    if (status != OOA_OK) {
        report_error(c, "decoder_pending_config", status);
        return 0;
    }
    struct signal_statistics* signals = calloc(config.signal_count, sizeof(*signals));
    if (config.signal_count && !signals) {
        fputs("Cannot allocate per-signal statistics\n", stderr);
        return 0;
    }
    // The first configuration keeps the creation epoch. Later ones use a new epoch.
    const uint64_t epoch = c->epoch + (c->configurations != 0);
    status = c->api.decoder_accept_config(c->decoder, config.config_id, epoch);
    if (status != OOA_OK) {
        free(signals);
        report_error(c, "decoder_accept_config", status);
        return 0;
    }
    print_signals(c);
    free(c->signals);
    c->signals = signals;
    c->signal_count = config.signal_count;
    c->epoch = epoch;
    ++c->configurations;
    printf("config id=%" PRIu64 " epoch=%" PRIu64 " sample_rate=%u signals=%u elements=%u\n",
           config.config_id, epoch, config.sample_rate, config.signal_count, config.element_count);
    return 1;
}

static int consume_frame(struct consumer* c, const ooa_frame* frame) {
    ooa_frame_info info = {.struct_size = sizeof(info)};
    ooa_status status = c->api.frame_info(frame, &info);
    if (status != OOA_OK) {
        report_error(c, "frame_info", status);
        return 0;
    }
    for (uint32_t i = 0; i < c->signal_count; ++i) {
        ooa_signal_view signal = {.struct_size = sizeof(signal)};
        status = c->api.frame_signal(frame, i, &signal);
        if (status != OOA_OK) {
            report_error(c, "frame_signal", status);
            return 0;
        }
        struct signal_statistics* stats = &c->signals[i];
        stats->id = signal.signal_id;
        stats->samples += signal.sample_count;
        c->sample_values += signal.sample_count;
        for (uint32_t j = 0; j < signal.sample_count; ++j) {
            const double value = signal.samples[(size_t)j * signal.sample_stride];
            const double magnitude = value < 0 ? -value : value;
            if (magnitude > stats->peak)
                stats->peak = magnitude;
        }
    }
    ++c->frames;
    c->pcm_frames += info.sample_count;
    return 1;
}

// Receive until input is needed or EOF is completely drained. Each frame is
// released here; borrowed PCM pointers never survive the owning frame.
static ooa_status receive_available(struct consumer* c) {
    for (;;) {
        ooa_frame* frame = NULL;
        const ooa_status status = c->api.decoder_receive(c->decoder, &frame);
        if (status == OOA_NEED_INPUT || status == OOA_END)
            return status;
        if (status == OOA_CONFIG_CHANGED) {
            if (!accept_config(c))
                return OOA_INVALID_STATE;
            continue;
        }
        if (status != OOA_OK) {
            report_error(c, "decoder_receive", status);
            return status;
        }
        const int consumed = consume_frame(c, frame);
        c->api.frame_release(frame);
        if (!consumed)
            return OOA_INVALID_STATE;
    }
}

int main(int argc, char** argv) {
    const char* path = NULL;
    uint32_t intent = OOA_BASE_AUDIO;
    size_t chunk_size = 4096;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--scene") == 0) {
            intent = OOA_COMPLETE_SCENE;
        } else if (strcmp(argv[i], "--chunk-size") == 0 && i + 1 < argc) {
            char* end;
            const char* value = argv[++i];
            errno = 0;
            const uintmax_t parsed = strtoumax(value, &end, 10);
            if (value[0] == '-' || !value[0] || *end || errno || !parsed || parsed > PTRDIFF_MAX) {
                fputs("Chunk size must be a positive byte count that fits PTRDIFF_MAX\n", stderr);
                return 2;
            }
            chunk_size = (size_t)parsed;
        } else if (argv[i][0] == '-' || path) {
            usage(argv[0]);
            return 2;
        } else {
            path = argv[i];
        }
    }
    if (!path) {
        usage(argv[0]);
        return 2;
    }

    struct consumer c = {.epoch = 1};
    FILE* file = NULL;
    unsigned char* bytes = NULL;
    int result = 1;
    ooa_status status = ooa_get_api(OOA_ABI_MAJOR, 1, sizeof(c.api), &c.api);
    if (status != OOA_OK || c.api.written_size < offsetof(ooa_api_v1, frame_signal) + sizeof(c.api.frame_signal)) {
        fprintf(stderr, "Decoding requires the OOA C ABI 1.1 entries through frame_signal\n");
        return 1;
    }
    const ooa_decoder_config config = {.struct_size = sizeof(config),
                                       .input_mode = OOA_BYTE_STREAM,
                                       .intent = intent,
                                       .epoch = c.epoch};
    status = c.api.decoder_create(&config, &c.decoder);
    if (status != OOA_OK) {
        report_error(&c, "decoder_create", status);
        goto cleanup;
    }
    file = fopen(path, "rb");
    if (!file) {
        perror(path);
        goto cleanup;
    }
    bytes = malloc(chunk_size);
    if (!bytes) {
        fputs("Cannot allocate the file read buffer\n", stderr);
        goto cleanup;
    }

    size_t count;
    while ((count = fread(bytes, 1, chunk_size, file)) != 0) {
        size_t offset = 0;
        while (offset < count) {
            const ooa_input input = {.struct_size = sizeof(input),
                                     .bytes = bytes + offset,
                                     .byte_count = count - offset,
                                     .epoch = c.epoch,
                                     .offset_known = 1,
                                     .source_byte_offset = c.input_bytes};
            uint64_t accepted = 0;
            status = c.api.decoder_push(c.decoder, &input, &accepted);
            if (status != OOA_OK && status != OOA_NEED_OUTPUT && status != OOA_NEED_INPUT) {
                report_error(&c, "decoder_push", status);
                goto cleanup;
            }
            offset += (size_t)accepted;
            c.input_bytes += accepted;
            if (accepted && accepted < input.byte_count)
                ++c.partial_pushes;
            if (status == OOA_NEED_OUTPUT) {
                ++c.backpressure_events;
                if (receive_available(&c) != OOA_NEED_INPUT)
                    goto cleanup;
            }
        }
    }
    if (ferror(file)) {
        perror("Reading the input file");
        goto cleanup;
    }
    // finish also works while output/configuration events remain queued.
    status = c.api.decoder_finish(c.decoder);
    if (status != OOA_OK) {
        report_error(&c, "decoder_finish", status);
        goto cleanup;
    }
    if (receive_available(&c) != OOA_END)
        goto cleanup;
    if (!c.frames) {
        fputs("The input contains no decoded audio\n", stderr);
        goto cleanup;
    }
    print_signals(&c);
    printf("summary mode=%s bytes=%" PRIu64 " configs=%" PRIu64 " frames=%" PRIu64
           " pcm_frames=%" PRIu64 " sample_values=%" PRIu64 " backpressure=%" PRIu64
           " partial_pushes=%" PRIu64 "\n",
           intent == OOA_BASE_AUDIO ? "base" : "scene", c.input_bytes, c.configurations, c.frames,
           c.pcm_frames, c.sample_values, c.backpressure_events, c.partial_pushes);
    if (fflush(stdout) != 0) {
        perror("Writing statistics");
        goto cleanup;
    }
    result = 0;

cleanup:
    free(bytes);
    free(c.signals);
    if (file && fclose(file) != 0) {
        perror("Closing the input file");
        result = 1;
    }
    c.api.decoder_destroy(c.decoder);
    return result;
}
