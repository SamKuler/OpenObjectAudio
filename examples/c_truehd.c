// SPDX-License-Identifier: Apache-2.0
// Read aligned FBA from a worker and measure the valid PCM interval.
#include <ooa/ooa.h>

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int measure(FILE* input, const ooa_api_v1* api, ooa_truehd_reader* reader) {
    uint8_t bytes[4096];
    uint32_t position = 0, size = 0, skip = 0, channels = 0, rate = 0;
    uint64_t units = 0, frames = 0;
    float peak = 0;
    for (;;) {
        if (position == size) {
            size = (uint32_t)fread(bytes, 1, sizeof(bytes), input);
            if (ferror(input)) {
                perror("TrueHD input");
                return 1;
            }
            position = 0;
        }
        ooa_truehd_block block = {.struct_size = sizeof(block)};
        ooa_status status;
        if (size) {
            uint32_t used;
            status = api->truehd_push(reader, bytes + position, size - position, &used, &block);
            position += used;
        } else {
            status = api->truehd_finish(reader, &block);
        }
        if (status == OOA_NEED_INPUT) continue;
        if (status == OOA_END) break;
        if (status != OOA_OK) {
            ooa_diagnostic d = {.struct_size = sizeof(d)};
            api->truehd_diagnostic(reader, &d);
            fprintf(stderr, "TrueHD error %d", (int)status);
            if (d.byte_known) fprintf(stderr, " at byte %" PRIu64, d.source_byte_offset);
            fprintf(stderr, ": %s\n", d.message ? d.message : "no detail");
            return 1;
        }

        // Borrowed planes are valid until the next mutable reader call.
        if (!units) {
            rate = block.sample_rate;
            channels = block.channels;
            skip = block.delay_samples;
        }
        if (!block.filter_tail) ++units;
        // The first delay_samples of the drain complete the media interval.
        const uint32_t end = block.filter_tail ? block.delay_samples : block.frames;
        const uint32_t start = skip < end ? skip : end;
        skip -= start;
        for (uint32_t c = 0; c < channels; ++c) {
            for (uint32_t i = start; i < end; ++i) {
                const float x = block.planes[c][i];
                const float absolute = x < 0 ? -x : x;
                if (absolute > peak) peak = absolute;
            }
        }
        frames += end - start;
    }
    printf("%" PRIu32 " Hz, %" PRIu64 " access units, %" PRIu64 " frames, %" PRIu32 " channels, peak %.9g\n",
           rate, units, frames, channels, (double)peak);
    return 0;
}

int main(int argc, char** argv) {
    ooa_truehd_config config = {.struct_size = sizeof(config), .presentation = OOA_TRUEHD_FOURTH};
    if (argc < 2 || argc > 4 || (argc == 4 && strcmp(argv[3], "--assume-au-offset") != 0)) {
        fprintf(stderr, "usage: ooa_c_truehd input.thd [base|signals|7.1.4|binaural] [--assume-au-offset]\n");
        return 2;
    }
    if (argc >= 3) {
        if (!strcmp(argv[2], "base") && argc == 3) config.presentation = OOA_TRUEHD_EIGHT;
        else if (!strcmp(argv[2], "7.1.4")) config.layout = OOA_7_1_4;
        else if (!strcmp(argv[2], "binaural")) config.layout = OOA_BINAURAL;
        else if (strcmp(argv[2], "signals") || argc == 4) return 2;
    }
    config.assume_au_offset = argc == 4;
    ooa_api_v1 api = {0};
    if (ooa_get_api(1, 7, sizeof(api), &api) != OOA_OK) {
        fprintf(stderr, "This example requires libooa ABI 1.7\n");
        return 1;
    }
    if (config.layout != OOA_BINAURAL) {
        ooa_capability_query query = {.struct_size = sizeof(query)};
        if (config.layout == OOA_TRUEHD_SIGNALS) {
            query.feature = OOA_CAP_TRUEHD_DECODE;
            query.required_flags = config.presentation == OOA_TRUEHD_FOURTH ? OOA_TRUEHD_FOURTH_96K
                                                                             : OOA_TRUEHD_NATIVE_RATES;
        } else {
            query.feature = OOA_CAP_TRUEHD_RENDER;
            query.required_flags = OOA_TRUEHD_RENDER_96K;
        }
        ooa_capability_info info = {.struct_size = sizeof(info)};
        const ooa_status probe = api.query_capability(&query, &info);
        if (probe != OOA_OK && probe != OOA_UNSUPPORTED) {
            fprintf(stderr, "query_capability returned %d\n", (int)probe);
            return 1;
        }
        if (probe == OOA_OK && info.supported) config.required_flags = query.required_flags;
    }
    FILE* input = fopen(argv[1], "rb");
    if (!input) {
        perror(argv[1]);
        return 1;
    }
    ooa_truehd_reader* reader = NULL;
    const ooa_status status = api.truehd_create(&config, &reader);
    if (status != OOA_OK) {
        fprintf(stderr, "truehd_create returned %d\n", (int)status);
        fclose(input);
        return 1;
    }
    const int result = measure(input, &api, reader);
    api.truehd_destroy(reader);
    fclose(input);
    return result;
}
