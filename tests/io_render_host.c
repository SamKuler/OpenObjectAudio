// SPDX-License-Identifier: Apache-2.0
// C11 consumer of the three file renderers. io_render.py compares the PCM to the CLI.
#include <ooa/io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

struct sink {
    FILE* file;
    const uint32_t* roles;
    uint32_t channels;
    uint64_t frames;
};

static ooa_status OOA_CALL write_block(void* user, const ooa_io_pcm* block) {
    struct sink* sink = user;
    CHECK(block && block->struct_size >= sizeof(*block) && block->roles && block->samples);
    CHECK(block->sample_rate == 48000 && block->channels == sink->channels);
    CHECK(memcmp(block->roles, sink->roles, sink->channels * sizeof(*sink->roles)) == 0);
    CHECK(block->start_sample == sink->frames && block->frames > 0);
    sink->frames += block->frames;
    if (!sink->file) {
        CHECK(block->start_sample == 0);  // The first failed write must be the last callback.
        return OOA_LIMIT_EXCEEDED;
    }
    const size_t count = (size_t)block->frames * block->channels;
    CHECK(fwrite(block->samples, sizeof(float), count, sink->file) == count);
    return OOA_OK;
}

static ooa_status render(const ooa_io_api_v1* api, const char* kind, const char* path,
                         const char* external, struct sink* sink, ooa_io_error* error) {
    static const uint32_t ac4[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE,
                                   OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_LFE};
    static const uint32_t dts[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE,
                                   OOA_LFE, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    if (!strcmp(kind, "ac4")) {
        const ooa_io_mix_switch switches[] = {{2, OOA_IO_MIX_ASSOCIATED, 0}, {4, OOA_IO_MIX_COMBINED, 0}};
        const ooa_io_ac4_mix_config config = {
            .struct_size = sizeof(config), .stream = OOA_IO_AUTO_STREAM,
            .selector = OOA_IO_SELECT_ID, .presentation = 7, .mode = OOA_IO_MIX_MAIN,
            .associated_gain_db = -6, .preroll = 1, .switches = switches, .switch_count = 2};
        sink->roles = ac4;
        sink->channels = 6;
        return api->ac4_mix(path, &config, write_block, sink, error);
    }
    sink->roles = dts;
    if (!strcmp(kind, "dts-track")) {
        const ooa_io_dts_mix_config config = {
            .struct_size = sizeof(config), .stream = 1, .preroll = 1, .drc_percent = 100};
        sink->channels = 2;
        return api->dts_mix(path, &config, write_block, sink, error);
    }
    if (!strcmp(kind, "dts")) {
        const ooa_io_dts_mix_config config = {
            .struct_size = sizeof(config), .stream = OOA_IO_AUTO_STREAM, .preroll = 1,
            .external_path = external, .external_presentation = 1, .drc_percent = 37};
        sink->channels = 6;
        return api->dts_mix(path, &config, write_block, sink, error);
    }
    CHECK(!strcmp(kind, "branch"));
    const ooa_io_branch branches[] = {{0, OOA_IO_BRANCH_END}, {OOA_IO_BRANCH_START, 1}, {1, 0}};
    const ooa_io_dts_branch_config config = {
        .struct_size = sizeof(config), .profile = OOA_DTS_NATIVE_CORE_V1, .layout = OOA_STEREO,
        .branches = branches, .branch_count = 3};
    sink->channels = 2;
    return api->dts_branch(ooa_get_api, path, &config, write_block, sink, error);
}

int main(int argc, char** argv) {
    CHECK(argc == 4 || argc == 5);
    const char* external = argc == 5 ? argv[4] : NULL;
    ooa_io_api_v1 api;
    CHECK(ooa_io_get_api(1, 2, sizeof(api), &api) == OOA_OK);
    struct sink sink = {0};
    CHECK(render(&api, argv[1], argv[2], external, &sink, NULL) == OOA_LIMIT_EXCEEDED);
    CHECK(sink.frames > 0);
    sink.frames = 0;
    sink.file = fopen(argv[3], "wb");
    CHECK(sink.file);
    ooa_io_error error = {.struct_size = sizeof(error)};
    const ooa_status status = render(&api, argv[1], argv[2], external, &sink, &error);
    CHECK(fclose(sink.file) == 0);
    if (status != OOA_OK) fprintf(stderr, "%s: %d: %s\n", error.operation, (int)status, error.message);
    CHECK(status == OOA_OK && sink.frames > 0);
    return 0;
}
