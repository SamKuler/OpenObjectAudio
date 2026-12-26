// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INIT(type) {.struct_size = sizeof(type)}
#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        exit(1); \
    } \
} while (0)
#define STATUS(call, expected) do { \
    const ooa_status actual = (call); \
    if (actual != (expected)) { \
        fprintf(stderr, "line %d: %s returned %d, expected %d\n", __LINE__, #call, (int)actual, (int)(expected)); \
        exit(1); \
    } \
} while (0)

static ooa_api_v1 api;
static const float stereo[2][4] = {{.25f, .125f, -.25f, -.125f}, {-.5f, -.25f, .5f, .25f}};

typedef struct {
    uint8_t* bytes;
    size_t size;
    uint64_t fail_at;
    unsigned calls;
    int short_read;
} source;

static source load(const char* dir, const char* filename) {
    const size_t path_size = strlen(dir) + 1 + strlen(filename) + 1;
    char* path = malloc(path_size);
    CHECK(path);
    snprintf(path, path_size, "%s/%s", dir, filename);
    FILE* file = fopen(path, "rb");
    if (!file) perror(path);
    free(path);
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    const long file_size = ftell(file);
    CHECK(file_size > 0 && fseek(file, 0, SEEK_SET) == 0);
    source result = {.bytes = malloc((size_t)file_size), .size = (size_t)file_size, .fail_at = UINT64_MAX};
    CHECK(result.bytes && fread(result.bytes, 1, result.size, file) == result.size);
    CHECK(fclose(file) == 0);
    return result;
}

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    source* input = context;
    ++input->calls;
    CHECK(size && offset <= input->size && size <= input->size - offset);
    if (input->fail_at >= offset && input->fail_at - offset < size) {
        if (input->short_read) memcpy(dst, input->bytes + (size_t)offset, (size_t)size - 1);
        return OOA_IO_ERROR;
    }
    memcpy(dst, input->bytes + (size_t)offset, (size_t)size);
    return OOA_OK;
}

static ooa_adm_input input_for(source* data) {
    return (ooa_adm_input){.struct_size = sizeof(ooa_adm_input), .context = data, .read_at = read_at,
                           .byte_count = data->size};
}

static int has_feature(uint32_t feature) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
    ooa_capability_info result = INIT(ooa_capability_info);
    STATUS(api.query_capability(&query, &result), OOA_OK);
    return result.supported != 0;
}

static uint64_t position(const ooa_adm_reader* reader) {
    uint64_t value = UINT64_MAX;
    STATUS(api.adm_reader_position(reader, &value), OOA_OK);
    return value;
}

static ooa_frame_info info(const ooa_frame* frame, uint64_t epoch, int64_t start, uint32_t count) {
    ooa_frame_info view = INIT(ooa_frame_info);
    STATUS(api.frame_info(frame, &view), OOA_OK);
    CHECK(view.epoch == epoch && view.start_sample == start && view.sample_count == count);
    CHECK(view.sample_rate == 48000 && view.profile == OOA_SCENE_PROFILE);
    CHECK(view.delay_samples == 0 && view.tail_samples == 0);
    return view;
}

static void check_signal(const ooa_frame* frame, uint32_t index, uint64_t id, const float* expected, uint32_t count) {
    ooa_signal_view view = INIT(ooa_signal_view);
    STATUS(api.frame_signal(frame, index, &view), OOA_OK);
    CHECK(view.signal_id == id && view.sample_count == count && view.sample_stride > 0);
    for (uint32_t i = 0; i < count; ++i) CHECK(view.samples[i * view.sample_stride] == expected[i]);
}

static void expect_text(const char* actual, const char* expected) {
    if (!actual || strcmp(actual, expected) != 0) {
        fprintf(stderr, "expected '%s', got '%s'\n", expected, actual ? actual : "(absent)");
        exit(1);
    }
}

static ooa_renderer* renderer(uint32_t layout, uint64_t epoch) {
    const ooa_render_config config = {.struct_size = sizeof(config), .profile = OOA_SCENE_PROFILE,
        .sample_rate = 48000, .epoch = epoch, .layout = layout};
    ooa_renderer* result = NULL;
    STATUS(api.renderer_create(&config, &result), OOA_OK);
    CHECK(result);
    return result;
}

static void render_direct(const ooa_frame* frame) {
    const struct { uint32_t layout, channels; } targets[] = {
        {OOA_STEREO, 2}, {OOA_5_1, 6}, {OOA_5_1_2_TOP_FRONT, 8},
        {OOA_5_1_2_TOP_SIDE, 8}, {OOA_7_1_2_TOP_SIDE, 10},
    };
    for (size_t k = 0; k < sizeof(targets) / sizeof(targets[0]); ++k) {
        ooa_renderer* render = renderer(targets[k].layout, 11);
        float pcm[10][5];
        float* planes[10];
        for (uint32_t ch = 0; ch < targets[k].channels; ++ch) {
            planes[ch] = pcm[ch];
            for (unsigned i = 0; i < 5; ++i) pcm[ch][i] = 99;
        }
        ooa_audio_buffer output = {sizeof(output), targets[k].channels, 3, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_BUFFER_TOO_SMALL);
        CHECK(result.required_frames == 4 && result.committed_frames == 0 && pcm[0][0] == 99);

        output.frame_capacity = 5;
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        CHECK(result.output_frames == 4 && result.committed_frames == 4 &&
              result.start_sample == 0 && result.epoch == 11 && result.delay_samples == 0);
        uint32_t front_roles = 0;
        for (uint32_t ch = 0; ch < targets[k].channels; ++ch) {
            ooa_speaker_view speaker = INIT(ooa_speaker_view);
            STATUS(api.renderer_speaker(render, ch, &speaker), OOA_OK);
            const uint32_t role = speaker.speaker.role;
            if (role == OOA_FRONT_LEFT || role == OOA_FRONT_RIGHT) front_roles |= 1u << role;
            for (unsigned i = 0; i < 4; ++i) {
                const float expected = role == OOA_FRONT_LEFT ? stereo[0][i] :
                                       role == OOA_FRONT_RIGHT ? stereo[1][i] : 0;
                CHECK(pcm[ch][i] == expected);
            }
            CHECK(pcm[ch][4] == 99);
        }
        CHECK(front_roles == ((1u << OOA_FRONT_LEFT) | (1u << OOA_FRONT_RIGHT)));
        STATUS(api.renderer_drain(render, &result), OOA_END);
        api.renderer_destroy(render);
    }

    // The immersive layouts route the stereo pack to their front pair alone.
    const struct { uint32_t layout, channels; } wide[] = {
        {OOA_7_1_4, 12}, {OOA_9_1_6, 16},
#if OOA_ABI_MINOR >= 92
        {OOA_7_1_6, 14}, {OOA_9_1_4, 14},
#endif
    };
    for (size_t i = 0; i < sizeof(wide) / sizeof(wide[0]); ++i) {
        const ooa_render_config config = {.struct_size = sizeof(config), .profile = OOA_SCENE_PROFILE,
            .sample_rate = 48000, .epoch = 11, .layout = wide[i].layout};
        ooa_renderer* render = NULL;
        const ooa_status status = api.renderer_create(&config, &render);
        if (status == OOA_UNSUPPORTED && api.abi_minor < 92) continue;
        CHECK(status == OOA_OK && render);
        float pcm[16][4];
        float* planes[16];
        for (uint32_t ch = 0; ch < wide[i].channels; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), wide[i].channels, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        CHECK(result.output_frames == 4);
        for (uint32_t ch = 0; ch < wide[i].channels; ++ch) {
            ooa_speaker_view speaker = INIT(ooa_speaker_view);
            STATUS(api.renderer_speaker(render, ch, &speaker), OOA_OK);
            const uint32_t role = speaker.speaker.role;
            for (unsigned n = 0; n < 4; ++n)
                CHECK(pcm[ch][n] == (role == OOA_FRONT_LEFT ? stereo[0][n] : role == OOA_FRONT_RIGHT ? stereo[1][n] : 0));
        }
        api.renderer_destroy(render);
    }
}

static void common_and_callbacks(const char* directory) {
    source data = load(directory, "common-stereo.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    const ooa_adm_config config = {.struct_size = sizeof(config), .epoch = 11};
    ooa_adm_reader *reader = NULL, *other = NULL;
    ooa_frame *retained = NULL, *block = NULL;

    // A short read halfway through the RIFF header fails the whole open.
    // libbw64 groups these fields; the diagnostic identifies the actual callback range.
    data.fail_at = 8;
    data.short_read = 1;
    STATUS(api.adm_reader_open(&input, &config, &reader, &diagnostic), OOA_IO_ERROR);
    CHECK(!reader && diagnostic.status == OOA_IO_ERROR && diagnostic.stage == OOA_ADM_STAGE_CONTAINER &&
          diagnostic.byte_known && diagnostic.byte_offset == 8 && diagnostic.message[0]);
    data.fail_at = UINT64_MAX;

    STATUS(api.adm_reader_open(&input, &config, &reader, &diagnostic), OOA_OK);
    STATUS(api.adm_reader_open(&input, NULL, &other, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 99, &retained, NULL), OOA_OK);
    CHECK(position(reader) == 4 && position(other) == 0);
    block = retained;
    STATUS(api.adm_reader_read(reader, 1, &block, NULL), OOA_END);
    CHECK(!block);
    STATUS(api.adm_reader_seek(reader, 4, 12, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 1, &block, NULL), OOA_END);

    STATUS(api.adm_reader_read(other, 1, &block, NULL), OOA_OK);
    info(block, 0, 0, 1);
    api.frame_release(block);
    STATUS(api.adm_reader_seek(other, 5, 32, &diagnostic), OOA_INVALID_ARGUMENT);
    CHECK(diagnostic.status == OOA_INVALID_ARGUMENT && diagnostic.stage == OOA_ADM_STAGE_READER);
    CHECK(position(other) == 1);

    // The BW64 writer places data at 80; the second stereo PCM16 frame at 84.
    data.fail_at = 84;
    data.short_read = 0;
    block = retained;
    STATUS(api.adm_reader_read(other, 3, &block, &diagnostic), OOA_IO_ERROR);
    CHECK(!block && position(other) == 1 && diagnostic.status == OOA_IO_ERROR &&
          diagnostic.byte_known && diagnostic.byte_offset == 84);
    data.fail_at = UINT64_MAX;
    STATUS(api.adm_reader_seek(other, 1, 42, &diagnostic), OOA_OK);
    CHECK(diagnostic.status == OOA_OK && !diagnostic.byte_known &&
          !diagnostic.xml_line_known && !diagnostic.message_bytes && !diagnostic.message[0]);

    diagnostic.struct_size = sizeof(diagnostic.struct_size);
    STATUS(api.adm_reader_seek(other, 2, 91, &diagnostic), OOA_ABI_MISMATCH);
    block = retained;
    STATUS(api.adm_reader_read(other, 3, &block, &diagnostic), OOA_ABI_MISMATCH);
    CHECK(!block && position(other) == 1);
    STATUS(api.adm_reader_read(other, 1, &block, NULL), OOA_OK);
    info(block, 42, 1, 1);
    check_signal(block, 0, 1, stereo[0] + 1, 1);
    check_signal(block, 1, 2, stereo[1] + 1, 1);
    api.frame_release(block);
    api.adm_reader_destroy(other);

    ooa_adm_metadata *metadata = NULL, *second_metadata = NULL;
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_reader_metadata(reader, &second_metadata), OOA_OK);
    api.adm_reader_destroy(reader);
    api.adm_metadata_release(second_metadata);
    free(data.bytes);

    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    CHECK(view.source_frames == 4 && view.readable_frames == 4 && view.sample_rate == 48000);
    CHECK(view.channels == 2 && view.bits_per_sample == 16 && view.element_count == 2);
    CHECK(view.programme_count == 0 && !view.selected_programme && !view.axml && view.axml_bytes == 0);
    expect_text(view.profile, "adm_direct_polar_v1");
    ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_OK);
    CHECK(binding.signal_id == 1 && binding.physical_track_known && binding.physical_track == 1 &&
          binding.chna_row_known && binding.chna_row == 1);
    expect_text(binding.uid, "ATU_0000000a");
    api.adm_metadata_release(metadata);

    const ooa_frame_info frame_info = info(retained, 11, 0, 4);
    CHECK(frame_info.element_count == 2 && frame_info.signal_count == 2);
    check_signal(retained, 0, 1, stereo[0], 4);
    check_signal(retained, 1, 2, stereo[1], 4);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    STATUS(api.adm_direct_speaker(retained, 0, &direct), OOA_OK);
    expect_text(direct.common_pack_id, "AP_00010002");
    CHECK(direct.signal_id == 1 && direct.azimuth == 30);
    if (has_feature(OOA_CAP_SCENE_RENDER)) render_direct(retained);
    api.frame_release(retained);
}

static const uint8_t* find_bytes(const uint8_t* data, size_t size, const char* needle) {
    const size_t length = strlen(needle);
    for (size_t i = 0; i + length <= size; ++i)
        if (!memcmp(data + i, needle, length)) return data + i;
    return NULL;
}

static void render_point(const ooa_frame* gap, const ooa_frame* motion) {
    ooa_renderer* render = renderer(OOA_STEREO, 0);
    float left[2], right[2];
    float* planes[] = {left, right};
    const ooa_audio_buffer output = {sizeof(output), 2, 2, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    STATUS(api.renderer_process(render, gap, &output, &result), OOA_OK);
    CHECK(result.start_sample == 0 && result.output_frames == 2 && left[0] == 0 && left[1] == 0 &&
          right[0] == 0 && right[1] == 0);
    STATUS(api.renderer_process(render, motion, &output, &result), OOA_OK);
    CHECK(result.start_sample == 2 && result.output_frames == 2);

    // Two copies of track 2 crossfade linearly between front speaker gains.
    // At samples 2 and 3, the authored ramp is 30% and 70% complete.
    CHECK(fabsf(left[0] - .70f) < 1e-6f && fabsf(right[0] - .30f) < 1e-6f);
    CHECK(fabsf(left[1] - .15f) < 1e-6f && fabsf(right[1] - .35f) < 1e-6f);
    api.renderer_destroy(render);
}

static void check_motion(const ooa_adm_metadata* metadata, const ooa_frame* frame) {
    ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
    ooa_element_view element = INIT(ooa_element_view);
    ooa_adm_path_view path = INIT(ooa_adm_path_view);
    ooa_update_view update = INIT(ooa_update_view);
    uint64_t first_id = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        STATUS(api.adm_binding(metadata, i, &binding), OOA_OK);
        STATUS(api.frame_element(frame, i, &element), OOA_OK);
        CHECK(element.kind == OOA_OBJECT && element.signal_count == 1 && element.signal_ids[0] == 2);
        CHECK(binding.element_id == element.element_id && binding.signal_id == element.signal_ids[0]);
        CHECK(binding.physical_track_known && binding.physical_track == 2 &&
              binding.chna_row_known && binding.chna_row == 0 && binding.slot == 0);
        expect_text(binding.uid, "ATU_00000002");
        expect_text(binding.channel_id, "AC_00031001");
        expect_text(binding.content_id, "ACO_1001");
        CHECK(binding.object_path_count == 1 && binding.pack_path_count == 1);
        STATUS(api.adm_binding_path(metadata, i, OOA_ADM_OBJECT_PATH, 0, &path), OOA_OK);
        expect_text(path.id, "AO_1001");
        CHECK(path.occurrence == i);
        STATUS(api.adm_binding_path(metadata, i, OOA_ADM_PACK_PATH, 0, &path), OOA_OK);
        expect_text(path.id, "AP_00031001");
        if (i == 0) first_id = element.element_id;
        else CHECK(element.element_id != first_id);

        STATUS(api.frame_update(frame, i, &update), OOA_OK);
        CHECK(update.element_id == element.element_id && update.kind == OOA_ADM_POLAR &&
              update.activation == OOA_INITIAL && update.absolute_time_known);
        CHECK(update.begin_sample == 2 && update.end_sample == 4 &&
              update.begin_fraction.numerator == 3 && update.begin_fraction.denominator == 4 &&
              update.end_fraction.numerator == 1 && update.end_fraction.denominator == 4);
        CHECK(update.first.position.x == 30 && update.last.position.x == -30 &&
              update.first.position.y == 0 && update.last.position.y == 0 &&
              update.first.gain == 1 && update.last.gain == 1);
    }

    // A 1.3-size update buffer observes the same motion without overwriting its tail.
    update.struct_size = offsetof(ooa_update_view, begin_fraction);
    update.begin_fraction.numerator = 928;
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.end_sample == 4 && update.required_size == sizeof(update) &&
          update.written_size <= update.struct_size && update.begin_fraction.numerator == 928);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    STATUS(api.adm_direct_speaker(frame, 0, &direct), OOA_INVALID_ARGUMENT);
}

static void check_bed(const ooa_adm_metadata* metadata, const ooa_frame* frame) {
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    expect_text(view.selected_programme, "APR_1002");
    CHECK(view.source_frames == 4 && view.readable_frames == 2 &&
          view.declared_programme_frames_known && view.declared_programme_frames == 2);
    CHECK(info(frame, 16, 0, 2).element_count == 2);

    ooa_adm_binding_view binding = INIT(ooa_adm_binding_view);
    ooa_element_view element = INIT(ooa_element_view);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    STATUS(api.adm_binding(metadata, 0, &binding), OOA_OK);
    CHECK(binding.physical_track_known && binding.physical_track == 1 &&
          binding.chna_row_known && binding.chna_row == 2 && binding.slot == 0);
    STATUS(api.frame_element(frame, 0, &element), OOA_OK);
    CHECK(element.kind == OOA_ADM_DIRECT_SPEAKER && element.element_id == binding.element_id &&
          element.signal_count == 1 && element.signal_ids[0] == binding.signal_id && element.speakers.count == 0);
    STATUS(api.adm_direct_speaker(frame, 0, &direct), OOA_OK);
    CHECK(direct.signal_id == binding.signal_id && direct.azimuth == 30 && direct.elevation == 0 &&
          direct.gain == 1 && !direct.common_pack_id);
    CHECK(direct.azimuth_min.present && direct.azimuth_min.value == 15 &&
          direct.azimuth_max.present && direct.azimuth_max.value == 45);
    CHECK(direct.high_pass.present && direct.high_pass.value == 160 && !direct.low_pass.present);
    CHECK(direct.speaker_label_count == 3);
    expect_text(direct.speaker_labels[0], "private:unmapped");
    expect_text(direct.speaker_labels[1], "M+030");
    expect_text(direct.speaker_labels[2], "private:unmapped");
    check_signal(frame, 0, binding.signal_id, stereo[0], 2);

    STATUS(api.adm_binding(metadata, 1, &binding), OOA_OK);
    CHECK(binding.slot == 1 && !binding.uid && !binding.physical_track_known && !binding.chna_row_known);
    STATUS(api.frame_element(frame, 1, &element), OOA_OK);
    CHECK(element.element_id == binding.element_id && element.signal_count == 1 &&
          element.signal_ids[0] == binding.signal_id);
    const float silence[2] = {0, 0};
    check_signal(frame, 1, binding.signal_id, silence, 2);
}

static void programmes(const char* directory) {
    source data = load(directory, "programmes.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader *reader = NULL, *bed_reader = NULL;
    ooa_adm_metadata *metadata = NULL, *bed_metadata = NULL;
    ooa_frame *gap = NULL, *frame = NULL, *bed = NULL, *end = NULL;
    ooa_adm_config selection = {.struct_size = sizeof(selection), .programme_id = "APR_1002", .epoch = 16};
#if OOA_ABI_MINOR >= 51
    if (api.abi_minor >= 51) {
        selection.required_flags = OOA_ADM_SELECT_AXML | OOA_ADM_SELECT_SXML;
        STATUS(api.adm_reader_open(&input, &selection, &reader, NULL), OOA_INVALID_ARGUMENT);
        CHECK(!reader && !data.calls);
        selection.required_flags = OOA_ADM_SELECT_AXML;
    }
#endif
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_open(&input, &selection, &bed_reader, NULL), OOA_OK);
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    STATUS(api.adm_reader_metadata(bed_reader, &bed_metadata), OOA_OK);
    STATUS(api.adm_reader_read(reader, 99, &gap, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 99, &frame, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 99, &end, NULL), OOA_END);
    STATUS(api.adm_reader_read(bed_reader, 99, &bed, NULL), OOA_OK);
    STATUS(api.adm_reader_read(bed_reader, 99, &end, NULL), OOA_END);
    api.adm_reader_destroy(reader);
    api.adm_reader_destroy(bed_reader);

    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    expect_text(view.selected_programme, "APR_1001");
#if OOA_ABI_MINOR >= 51
    if (api.abi_minor >= 51) {
        CHECK(view.xml_carrier == OOA_ADM_XML_AXML && !view.xml_compressed && view.serial_documents == 0);
        ooa_adm_metadata_view prefix;
        memset(&prefix, 0x5a, sizeof(prefix));
        prefix.struct_size = offsetof(ooa_adm_metadata_view, xml_carrier) + 1;
        STATUS(api.adm_metadata_info(metadata, &prefix), OOA_OK);
        CHECK(prefix.written_size == offsetof(ooa_adm_metadata_view, xml_carrier));
        CHECK(prefix.xml_carrier == UINT32_C(0x5a5a5a5a) && prefix.serial_document == UINT64_C(0x5a5a5a5a5a5a5a5a));
    }
#endif
    CHECK(view.programme_count == 2 && view.explicit_version_known && view.explicit_version == 2);
    CHECK(view.source_frames == 4 && view.readable_frames == 4 &&
          view.declared_programme_frames_known && view.declared_programme_frames == 8);
    const uint8_t* axml_chunk = find_bytes(data.bytes, data.size, "axml");
    CHECK(axml_chunk && (size_t)(axml_chunk - data.bytes) + 8 <= data.size);
    const uint32_t axml_bytes = (uint32_t)axml_chunk[4] | (uint32_t)axml_chunk[5] << 8 |
                               (uint32_t)axml_chunk[6] << 16 | (uint32_t)axml_chunk[7] << 24;
    CHECK(view.axml && view.axml_bytes == axml_bytes && axml_bytes > 0 &&
          axml_bytes <= data.size - (size_t)(axml_chunk - data.bytes) - 8);
    CHECK(memcmp(view.axml, axml_chunk + 8, axml_bytes) == 0);
    ooa_adm_programme_view programme = INIT(ooa_adm_programme_view);
    STATUS(api.adm_programme(metadata, 0, &programme), OOA_OK);
    expect_text(programme.id, "APR_1002");
    expect_text(programme.name, "Bed");
    STATUS(api.adm_programme(metadata, 1, &programme), OOA_OK);
    expect_text(programme.id, "APR_1001");
    expect_text(programme.start, "01:00:00.00000");
    expect_text(programme.end, "01:00:00.00008S48000");
    STATUS(api.adm_programme(metadata, 2, &programme), OOA_INVALID_ARGUMENT);
    const ooa_frame_info gap_info = info(gap, 0, 0, 2);
    CHECK(gap_info.element_count == 0 && gap_info.signal_count == 0);
    const ooa_frame_info motion_info = info(frame, 0, 2, 2);
    CHECK(motion_info.element_count == 2 && motion_info.signal_count == 1 && motion_info.update_count == 2);
    check_signal(frame, 0, 2, stereo[1] + 2, 2);
    check_motion(metadata, frame);
    check_bed(bed_metadata, bed);
    if (has_feature(OOA_CAP_SCENE_RENDER)) render_point(gap, frame);

    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    selection.programme_id = "APR_10AA";
    reader = NULL;
    STATUS(api.adm_reader_open(&input, &selection, &reader, &diagnostic), OOA_NOT_FOUND);
    CHECK(!reader && diagnostic.status == OOA_NOT_FOUND && diagnostic.stage == OOA_ADM_STAGE_BINDING);

    ooa_adm_limits limits = {.struct_size = offsetof(ooa_adm_limits, max_xml_expanded_name_bytes),
        .max_axml_bytes = axml_bytes - 1};
    selection.programme_id = NULL;
    selection.limits = &limits;
    STATUS(api.adm_reader_open(&input, &selection, &reader, &diagnostic), OOA_LIMIT_EXCEEDED);
    CHECK(!reader && diagnostic.status == OOA_LIMIT_EXCEEDED && diagnostic.stage == OOA_ADM_STAGE_CONTAINER);

    limits.struct_size = sizeof(limits);
    limits.max_axml_bytes = 0;
    // Stereo PCM16 uses 4 encoded + 8 interleaved + 24 planar bytes per frame.
    limits.max_pcm_bytes_per_read = 36;
    STATUS(api.adm_reader_open(&input, &selection, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 99, &end, NULL), OOA_OK);
    info(end, 16, 0, 1);
    api.frame_release(end);
    api.adm_reader_destroy(reader);

    // Corrupt an authored value without changing the chunk size.
    const uint8_t* azimuth = find_bytes(axml_chunk + 8, axml_bytes, "azimuth\">30");
    CHECK(azimuth);
    memcpy(data.bytes + (azimuth - data.bytes) + strlen("azimuth\">"), "xx", 2);
    reader = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, &diagnostic), OOA_CORRUPT);
    CHECK(!reader && diagnostic.status == OOA_CORRUPT && diagnostic.stage == OOA_ADM_STAGE_XML &&
          diagnostic.byte_known && diagnostic.xml_line_known && diagnostic.xml_line > 1 &&
          diagnostic.xml_column_known && diagnostic.message[0]);
    CHECK(memcmp(view.axml, axml_chunk + 8, axml_bytes) != 0);

    api.adm_metadata_release(bed_metadata);
    api.adm_metadata_release(metadata);
    api.frame_release(gap);
    api.frame_release(frame);
    api.frame_release(bed);
    free(data.bytes);
}

static void height_bed(const char* directory) {
    source data = load(directory, "height-bed.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 2, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    const ooa_frame_info view = info(frame, 0, 0, 2);
    CHECK(view.signal_count == 10 && view.element_count == 10);

    const uint32_t roles[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
        OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT, OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT};
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_7_1_2_TOP_SIDE, 0);
        float pcm[10][2];
        float* planes[10];
        for (uint32_t ch = 0; ch < 10; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 10, 2, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        CHECK(result.output_frames == 2);
        for (uint32_t ch = 0; ch < 10; ++ch) {
            ooa_speaker_view speaker = INIT(ooa_speaker_view);
            STATUS(api.renderer_speaker(render, ch, &speaker), OOA_OK);
            const float value = (float)(ch + 1) / 32;
            CHECK(speaker.speaker.role == roles[ch] && pcm[ch][0] == value && pcm[ch][1] == -value);
        }
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

/* Cartesian X/Y/Z as authored; the cube corners render as the matching speakers. */
static void cartesian(const char* directory) {
    source data = load(directory, "cartesian.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    const ooa_frame_info view = info(frame, 0, 0, 4);
    CHECK(view.signal_count == 3 && view.element_count == 3 && view.update_count == 1);

    ooa_update_view update = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.kind == OOA_ADM_CARTESIAN && update.activation == OOA_INITIAL && update.begin_sample == 0 &&
          update.end_sample == 4 && update.first.position.x == -1 && update.first.position.y == 1 &&
          update.first.position.z == 0 && update.last.position.x == 1 && update.last.position.y == 1 &&
          update.last.position.z == 0 && update.first.gain == 1 && update.last.gain == 1 &&
          update.begin_fraction.numerator == 0 && update.end_fraction.numerator == 0);
    unsigned speakers = 0;
    for (uint32_t i = 0; i < view.element_count; ++i) {
        ooa_element_view element = INIT(ooa_element_view);
        STATUS(api.frame_element(frame, i, &element), OOA_OK);
        if (element.kind != OOA_ADM_DIRECT_SPEAKER) continue;
        ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
        STATUS(api.adm_direct_speaker(frame, i, &direct), OOA_OK);
        const int labelled = direct.speaker_label_count == 1;
        CHECK(direct.cartesian == 1 && direct.cartesian_position.x == -1 &&
              direct.cartesian_position.y == (labelled ? 1 : -1) && direct.cartesian_position.z == 0 &&
              !direct.azimuth_min.present && !direct.distance_max.present);
        if (labelled) expect_text(direct.speaker_labels[0], "M+030");
        speakers |= 1u << labelled;
        ooa_adm_direct_speaker_view old = {.struct_size = (uint32_t)offsetof(ooa_adm_direct_speaker_view, cartesian)};
        STATUS(api.adm_direct_speaker(frame, i, &old), OOA_ABI_MISMATCH);
    }
    CHECK(speakers == 3);

    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        /* The object pans from left to right over the frame; the labelled channel
           joins the left speaker and the rear-left corner is the left surround. */
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        CHECK(result.output_frames == 4);
        for (uint32_t ch = 0; ch < 6; ++ch) {
            ooa_speaker_view speaker = INIT(ooa_speaker_view);
            STATUS(api.renderer_speaker(render, ch, &speaker), OOA_OK);
            for (unsigned n = 0; n < 4; ++n) {
                const float phase = (float)n / 4;
                const uint32_t role = speaker.speaker.role;
                const float expected = role == OOA_FRONT_LEFT ? .25f * (1 - phase) + .125f :
                                       role == OOA_FRONT_RIGHT ? .25f * phase :
                                       role == OOA_SURROUND_LEFT ? -.125f : 0;
                CHECK(fabsf(pcm[ch][n] - expected) <= 1e-6f);
            }
        }
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

/* Sizes as authored; the point at +30 degrees spreads as it grows. */
static void extent_file(const char* directory) {
    source data = load(directory, "extent.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    const ooa_frame_info view = info(frame, 0, 0, 4);
    CHECK(view.signal_count == 1 && view.element_count == 1 && view.update_count == 1);
    ooa_update_view update = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.kind == OOA_ADM_POLAR && update.begin_sample == 0 && update.end_sample == 4 &&
          update.first.position.x == 30 && update.last.position.x == 30 && update.first_extent.width == 0 &&
          update.first_extent.height == 0 && update.first_extent.depth == 0 && update.last_extent.width == 60 &&
          update.last_extent.height == 20 && update.last_extent.depth == .25);
    ooa_update_view old = {.struct_size = (uint32_t)offsetof(ooa_update_view, first_extent)};
    STATUS(api.frame_update(frame, 0, &old), OOA_ABI_MISMATCH);

    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        CHECK(result.output_frames == 4);
        for (unsigned n = 0; n < 4; ++n) {
            double power = 0;
            unsigned sounding = 0;
            for (uint32_t ch = 0; ch < 6; ++ch) {
                power += (double)pcm[ch][n] * pcm[ch][n];
                sounding += fabsf(pcm[ch][n]) > 1e-3f;
            }
            /* A crossfade of power-normalised gains never exceeds the source power. */
            CHECK(power <= .0625 + 1e-6 && power > .03);
            CHECK(n == 0 ? sounding == 1 : sounding >= 3);
        }
        ooa_speaker_view left = INIT(ooa_speaker_view);
        STATUS(api.renderer_speaker(render, 0, &left), OOA_OK);
        CHECK(left.speaker.role == OOA_FRONT_LEFT && fabsf(pcm[0][0] - .25f) <= 1e-6f && pcm[0][3] < pcm[0][0]);
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

/* The lock as authored; the source starts on the centre and leaves it. */
static void channel_lock_file(const char* directory) {
    source data = load(directory, "channel-lock.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    ooa_update_view update = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.kind == OOA_ADM_POLAR && update.first_params && update.first_params->channel_lock == 1 &&
          !update.first_params->max_distance_known && update.last_params && update.last_params->channel_lock == 1 &&
          update.last_params->max_distance_known && fabs(update.last_params->max_distance - .1) < 1e-6);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        ooa_speaker_view left = INIT(ooa_speaker_view), centre = INIT(ooa_speaker_view);
        STATUS(api.renderer_speaker(render, 0, &left), OOA_OK);
        STATUS(api.renderer_speaker(render, 2, &centre), OOA_OK);
        CHECK(left.speaker.role == OOA_FRONT_LEFT && centre.speaker.role == OOA_CENTRE);
        CHECK(fabsf(pcm[2][0] - .25f) <= 1e-6f && pcm[0][0] == 0 && pcm[0][3] > .1f && pcm[2][3] < pcm[2][0]);
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

/* Divergence as authored; the centre source plays on the front pair alone. */
static void divergence_file(const char* directory) {
    source data = load(directory, "divergence.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    ooa_update_view update = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.last_params && update.last_params->divergence == 1 && update.last_params->azimuth_range == 30 &&
          !update.last_params->channel_lock);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        for (unsigned n = 0; n < 4; ++n)
            CHECK(fabsf(pcm[0][n] - .25f * sqrtf(.5f)) <= 1e-6f && fabsf(pcm[1][n] - .25f * sqrtf(.5f)) <= 1e-6f &&
                  fabsf(pcm[2][n]) <= 1e-6f);
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

/* Zones as authored; the excluded front left hands its power to the centre. */
static void zones_file(const char* directory) {
    source data = load(directory, "zones.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    ooa_update_view update = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.last_params && update.last_params->zones.count == 2);
    const ooa_adm_zone* polar = (const ooa_adm_zone*)update.last_params->zones.data;
    const ooa_adm_zone* box = (const ooa_adm_zone*)((const unsigned char*)update.last_params->zones.data +
                                                    update.last_params->zones.stride);
    CHECK(polar->kind == OOA_ADM_POLAR_ZONE && polar->min_elevation == -10 && polar->max_elevation == 10 &&
          polar->min_azimuth == 20 && polar->max_azimuth == 40 && polar->max_x == 0);
    CHECK(box->kind == OOA_ADM_CARTESIAN_ZONE && box->min_x == -1 && box->max_y == -.5 && box->max_z == 1);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        for (unsigned n = 0; n < 4; ++n)
            CHECK(fabsf(pcm[2][n] - .25f) <= 1e-6f && pcm[0][n] == 0 && pcm[1][n] == 0);
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

static ooa_renderer* screen_renderer(uint32_t mode, const ooa_adm_screen* screen) {
    const ooa_render_config config = {.struct_size = sizeof(config), .profile = OOA_SCENE_PROFILE,
        .sample_rate = 48000, .layout = OOA_5_1, .adm_screen_mode = mode, .adm_screen = screen};
    ooa_renderer* result = NULL;
    STATUS(api.renderer_create(&config, &result), OOA_OK);
    return result;
}

/* The programme's reference screen reaches the screen-related source; the
   edge locks of an object and a loudspeaker follow the reproduction screen. */
static void screen_file(const char* directory) {
    source data = load(directory, "screen.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    ooa_update_view on_screen = INIT(ooa_update_view), right = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &on_screen), OOA_OK);
    STATUS(api.frame_update(frame, 1, &right), OOA_OK);
    const ooa_adm_object_params* p = on_screen.last_params;
    CHECK(p && p->screen_ref == 1 && p->reference_screen && p->reference_screen->kind == OOA_ADM_POLAR_SCREEN &&
          p->reference_screen->aspect_ratio == 1.33 && p->reference_screen->width_azimuth == 40 &&
          p->reference_screen->distance == 1 && p->screen_edge_horizontal == OOA_ADM_EDGE_NONE);
    CHECK(right.last_params && !right.last_params->screen_ref && !right.last_params->reference_screen &&
          right.last_params->screen_edge_horizontal == OOA_ADM_EDGE_RIGHT &&
          right.last_params->screen_edge_vertical == OOA_ADM_EDGE_NONE);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    STATUS(api.adm_direct_speaker(frame, 2, &direct), OOA_OK);
    CHECK(direct.screen_edge_horizontal == OOA_ADM_EDGE_LEFT && direct.screen_edge_vertical == OOA_ADM_EDGE_NONE);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        /* With the default screen the screen-related source (+20 on the 40
           degree reference screen) and the loudspeaker sit on its left edge,
           +29 degrees, and the edge-locked source on its right edge: left
           and right then mirror each other. Without a screen nothing
           reaches the right loudspeaker. */
        float with[6][4], without[6][4];
        float* a[6];
        float* b[6];
        for (uint32_t ch = 0; ch < 6; ++ch) {
            a[ch] = with[ch];
            b[ch] = without[ch];
        }
        const ooa_audio_buffer out_a = {sizeof(out_a), 6, 4, a, NULL}, out_b = {sizeof(out_b), 6, 4, b, NULL};
        ooa_renderer* screen = screen_renderer(OOA_ADM_SCREEN_DEFAULT, NULL);
        ooa_renderer* none = screen_renderer(OOA_ADM_SCREEN_NONE, NULL);
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(screen, frame, &out_a, &result), OOA_OK);
        STATUS(api.renderer_process(none, frame, &out_b, &result), OOA_OK);
        for (unsigned n = 0; n < 4; ++n)
            CHECK(with[1][n] > .1f && fabsf(with[0][n] - with[1][n]) <= 1e-6f && fabsf(without[1][n]) <= 1e-6f);
        api.renderer_destroy(screen);
        api.renderer_destroy(none);
        const ooa_adm_screen behind = {sizeof(behind), OOA_ADM_POLAR_SCREEN, 1.78, 180, 0, 1, 58};
        ooa_render_config bad = {.struct_size = sizeof(bad), .profile = OOA_SCENE_PROFILE, .sample_rate = 48000,
            .layout = OOA_5_1, .adm_screen_mode = OOA_ADM_SCREEN_GIVEN, .adm_screen = &behind};
        ooa_renderer* refused = NULL;
        STATUS(api.renderer_create(&bad, &refused), OOA_INVALID_ARGUMENT);
        bad.adm_screen = NULL;
        STATUS(api.renderer_create(&bad, &refused), OOA_INVALID_ARGUMENT);
        bad.adm_screen_mode = OOA_ADM_SCREEN_NONE + 1;
        STATUS(api.renderer_create(&bad, &refused), OOA_INVALID_ARGUMENT);
        CHECK(!refused);
    }
    api.frame_release(frame);
}

/* A diffuse programme says so in its metadata. A decorrelating renderer puts
   the source's direct and diffuse parts on the front left loudspeaker alone:
   the direct part 255 samples later, the decorrelated part until the tail
   ends. */
static void diffuse_file(const char* directory) {
    source data = load(directory, "diffuse.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    CHECK(view.diffuse == 1);
    api.adm_metadata_release(metadata);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    ooa_update_view update = INIT(ooa_update_view);
    STATUS(api.frame_update(frame, 0, &update), OOA_OK);
    CHECK(update.first_diffuse == .5 && update.last_diffuse == .5);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* plain = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(plain, frame, &output, &result), OOA_UNSUPPORTED);
        api.renderer_destroy(plain);
        const ooa_render_config config = {.struct_size = sizeof(config), .profile = OOA_SCENE_PROFILE,
            .sample_rate = 48000, .layout = OOA_5_1, .decorrelation = 1};
        ooa_renderer* decorrelating = NULL;
        STATUS(api.renderer_create(&config, &decorrelating), OOA_OK);
        STATUS(api.renderer_process(decorrelating, frame, &output, &result), OOA_OK);
        CHECK(result.delay_samples == 255);
        float* tail = malloc(sizeof(float) * 6 * 511);
        CHECK(tail);
        float* tails[6];
        for (uint32_t ch = 0; ch < 6; ++ch) tails[ch] = tail + 511 * ch;
        const ooa_audio_buffer rest = {sizeof(rest), 6, 511, tails, NULL};
        STATUS(api.renderer_drain(decorrelating, &result), OOA_NEED_OUTPUT);
        STATUS(api.renderer_drain_audio(decorrelating, &rest, &result), OOA_OK);
        CHECK(result.start_sample == 4 && result.output_frames == 511 && result.filter_tail == 1);
        double left = 0;
        for (unsigned n = 0; n < 4; ++n) left += (double)pcm[0][n] * pcm[0][n];
        for (unsigned n = 0; n < 511; ++n) {
            left += (double)tail[n] * tail[n];
            for (uint32_t ch = 1; ch < 6; ++ch) CHECK(tail[511 * ch + n] == 0);
        }
        /* The direct part alone carries half of 4 * 0.25^2. */
        CHECK(left > .125 && pcm[0][0] != 0);
        free(tail);
        api.renderer_destroy(decorrelating);
    }
    api.frame_release(frame);
}

static ooa_status open_selection(const char* directory, const char* const* chosen, uint32_t count,
                                 ooa_adm_reader** reader) {
    source data = load(directory, "selection.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_config config = INIT(ooa_adm_config);
    config.complementary_objects = chosen;
    config.complementary_object_count = count;
    *reader = NULL;
    const ooa_status status = api.adm_reader_open(&input, &config, reader, NULL);
    free(data.bytes); /* The reader keeps reading through the callback, so only check openings here. */
    return status;
}

/* The complementary group and the active alternativeValueSet as metadata,
   and their effect on the centre loudspeaker: English dialogue (0.25) by
   default or French (0.125) on request, plus the music (-0.125) at half gain. */
#if OOA_ABI_MINOR >= 117
static void object_controls(const char* directory) {
    source data = load(directory, "selection.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_adm_object_control edits[] = {{"AO_1003", OOA_ADM_GAIN, 2}, {"AO_1003", OOA_ADM_AZIMUTH, 60}};
    ooa_adm_config config = INIT(ooa_adm_config);
    config.required_flags = OOA_ADM_OBJECT_CONTROLS;
    config.object_controls = edits;
    config.object_control_count = 2;
    if (api.abi_minor < 117) {
        STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_UNSUPPORTED);
        free(data.bytes);
        return;
    }
    config.struct_size = offsetof(ooa_adm_config, object_control_count);
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_ABI_MISMATCH);
    config.struct_size = sizeof(config);
    config.object_controls = NULL;
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    config.object_controls = edits;
    edits[0].value = NAN;
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_INVALID_ARGUMENT);
    edits[0].value = 2;
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_OK);
    edits[1].value = 0; /* The reader has already consumed this array. */
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    ooa_adm_path_view item = INIT(ooa_adm_path_view);
    item.struct_size = sizeof(item) - 1;
    memset(item.parameters, 0x5a, sizeof(item.parameters));
    STATUS(api.adm_binding_path(metadata, 1, OOA_ADM_OBJECT_PATH, 0, &item), OOA_OK);
    CHECK(item.written_size == offsetof(ooa_adm_path_view, parameters));
    for (size_t i = 0; i < sizeof(item.parameters); ++i) CHECK(((unsigned char*)item.parameters)[i] == 0x5a);
    item.struct_size = sizeof(item);
    STATUS(api.adm_binding_path(metadata, 1, OOA_ADM_OBJECT_PATH, 0, &item), OOA_OK);
    CHECK(item.parameters[OOA_ADM_GAIN].enabled && item.parameters[OOA_ADM_GAIN].value == .75 &&
          item.parameters[OOA_ADM_AZIMUTH].minimum == -30 && item.parameters[OOA_ADM_AZIMUTH].value == 30 &&
          item.parameters[OOA_ADM_MUTE].enabled && !item.parameters[OOA_ADM_ELEVATION].enabled);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_frame* frame = NULL;
        STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][4];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        for (unsigned ch = 0; ch < 6; ++ch)
            for (unsigned n = 0; n < 4; ++n)
                CHECK(fabsf(pcm[ch][n] - (ch == 0 ? -.09375f : ch == 2 ? .25f : 0.f)) < 1e-6f);
        api.renderer_destroy(render);
        api.frame_release(frame);
    }
    api.adm_metadata_release(metadata);
    api.adm_reader_destroy(reader);
    free(data.bytes);

    ooa_adm_serial_config serial = INIT(ooa_adm_serial_config);
    serial.sample_rate = 48000;
    serial.channels = 1;
    ooa_adm_serial_reader* live = NULL;
    STATUS(api.adm_serial_create(&serial, &live, NULL), OOA_OK);
    edits[0] = (ooa_adm_object_control){"AO_100a", OOA_ADM_GAIN, .5};
    edits[1] = (ooa_adm_object_control){"AO_100A", OOA_ADM_MUTE, 0};
    STATUS(api.adm_serial_set_object_controls(live, edits, 2, NULL), OOA_OK);
    edits[1].parameter = OOA_ADM_GAIN;
    STATUS(api.adm_serial_set_object_controls(live, edits, 2, NULL), OOA_INVALID_ARGUMENT);
    STATUS(api.adm_serial_set_object_controls(live, NULL, 0, NULL), OOA_OK);
    api.adm_serial_destroy(live);
}
#endif

static void selection_file(const char* directory) {
    const char* french[1] = {"AO_1002"};
    const char* both[2] = {"AO_1001", "AO_1002"};
    const char* music[1] = {"AO_1003"};
    ooa_adm_reader* reader = NULL;
    STATUS(open_selection(directory, both, 2, &reader), OOA_INVALID_ARGUMENT);
    STATUS(open_selection(directory, music, 1, &reader), OOA_INVALID_ARGUMENT);
    STATUS(open_selection(directory, NULL, 1, &reader), OOA_INVALID_ARGUMENT);
    CHECK(!reader);
    for (int chosen = 0; chosen < 2; ++chosen) {
        source data = load(directory, "selection.wav");
        const ooa_adm_input input = input_for(&data);
        ooa_adm_config config = INIT(ooa_adm_config);
        config.complementary_objects = french;
        config.complementary_object_count = (uint32_t)chosen;
        STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_OK);
        ooa_adm_metadata* metadata = NULL;
        STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
        ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
        STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
        CHECK(view.complementary_group_count == 1 && view.element_count == 2);
        ooa_adm_complementary_group_view group = INIT(ooa_adm_complementary_group_view);
        STATUS(api.adm_complementary_group(metadata, 0, &group), OOA_OK);
        CHECK(group.member_count == 2 && strcmp(group.members[0], "AO_1001") == 0 &&
              strcmp(group.members[1], "AO_1002") == 0 &&
              strcmp(group.selected, chosen ? "AO_1002" : "AO_1001") == 0);
        STATUS(api.adm_complementary_group(metadata, 1, &group), OOA_INVALID_ARGUMENT);
        ooa_adm_path_view dialogue = INIT(ooa_adm_path_view), score = INIT(ooa_adm_path_view);
        STATUS(api.adm_binding_path(metadata, 0, OOA_ADM_OBJECT_PATH, 0, &dialogue), OOA_OK);
        STATUS(api.adm_binding_path(metadata, 1, OOA_ADM_OBJECT_PATH, 0, &score), OOA_OK);
        CHECK(strcmp(dialogue.id, chosen ? "AO_1002" : "AO_1001") == 0 && !dialogue.alternative_value_set &&
              strcmp(score.id, "AO_1003") == 0 && strcmp(score.alternative_value_set, "AVS_1003_0001") == 0);
        api.adm_metadata_release(metadata);
        if (has_feature(OOA_CAP_SCENE_RENDER)) {
            ooa_frame* frame = NULL;
            STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
            ooa_renderer* render = renderer(OOA_5_1, 0);
            float pcm[6][4];
            float* planes[6];
            for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
            const ooa_audio_buffer output = {sizeof(output), 6, 4, planes, NULL};
            ooa_render_result result = INIT(ooa_render_result);
            STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
            for (unsigned n = 0; n < 4; ++n) CHECK(fabsf(pcm[2][n] - (chosen ? .0625f : .1875f)) <= 1e-6f);
            api.renderer_destroy(render);
            api.frame_release(frame);
        }
        api.adm_reader_destroy(reader);
        free(data.bytes);
    }
}

/* Integer PCM with padding bits, offset-binary 8-bit words and IEEE float,
   each read to the exact value its format defines. */
static void read_format(const char* directory, const char* name, uint32_t format, uint32_t bits, uint32_t valid,
                        const float left[4], const float right[4]) {
    source data = load(directory, name);
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    ooa_adm_metadata* metadata = NULL;
    STATUS(api.adm_reader_metadata(reader, &metadata), OOA_OK);
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    STATUS(api.adm_metadata_info(metadata, &view), OOA_OK);
    CHECK(view.sample_format == format && view.bits_per_sample == bits && view.valid_bits_per_sample == valid &&
          view.readable_frames == 4);
    api.adm_metadata_release(metadata);
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    check_signal(frame, 0, 1, left, 4);
    check_signal(frame, 1, 2, right, 4);
    api.frame_release(frame);
    api.adm_reader_destroy(reader);
    /* Encoded stereo, interleaved float, and two copies of the three
       possible planes (two physical tracks and one shared silent plane). */
    ooa_adm_limits limits = INIT(ooa_adm_limits);
    limits.max_pcm_bytes_per_read = 2 * (bits / 8) + 8 * sizeof(float) - 1;
    const ooa_adm_config config = {.struct_size = sizeof(config), .limits = &limits};
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_LIMIT_EXCEEDED);
    ++limits.max_pcm_bytes_per_read;
    STATUS(api.adm_reader_open(&input, &config, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    check_signal(frame, 0, 1, left, 1);
    check_signal(frame, 1, 2, right, 1);
    api.frame_release(frame);
    api.adm_reader_destroy(reader);
    free(data.bytes);
}

/* The leaf below a quiet parent plays at 0.25 x 2; below the muted parent, not at all. */
static void parents_file(const char* directory) {
    source data = load(directory, "parents.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    const ooa_frame_info view = info(frame, 0, 0, 4);
    CHECK(view.element_count == 2 && view.update_count == 2);
    double gains[2];
    for (uint32_t i = 0; i < 2; ++i) {
        ooa_update_view update = INIT(ooa_update_view);
        STATUS(api.frame_update(frame, i, &update), OOA_OK);
        gains[i] = update.last.gain;
    }
    CHECK((gains[0] == .5 && gains[1] == 0) || (gains[0] == 0 && gains[1] == .5));
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_STEREO, 0);
        float pcm[2][4];
        float* planes[2] = {pcm[0], pcm[1]};
        const ooa_audio_buffer output = {sizeof(output), 2, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        for (unsigned n = 0; n < 4; ++n) CHECK(fabsf(pcm[0][n] - .125f) <= 1e-6f && pcm[1][n] == 0);
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

/* The gain ramp as authored: from 1 at sample 1 to 0.25 at sample 4. */
static void ds_gain_file(const char* directory) {
    source data = load(directory, "ds-gain.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 4, &frame, NULL), OOA_OK);
    CHECK(info(frame, 0, 0, 1).element_count == 1); /* The first block alone. */
    api.frame_release(frame);
    STATUS(api.adm_reader_read(reader, 3, &frame, NULL), OOA_OK);
    api.adm_reader_destroy(reader);
    free(data.bytes);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    STATUS(api.adm_direct_speaker(frame, 0, &direct), OOA_OK);
    CHECK(direct.gain == .25 && direct.gain_ramp == 1 && direct.ramp_begin_sample == 1 && direct.ramp_end_sample == 4 &&
          direct.ramp_first_gain == 1 && direct.ramp_begin_fraction.numerator == 0 &&
          direct.ramp_end_fraction.numerator == 0);
    ooa_adm_direct_speaker_view old = {.struct_size = (uint32_t)offsetof(ooa_adm_direct_speaker_view, gain_ramp)};
    STATUS(api.adm_direct_speaker(frame, 0, &old), OOA_ABI_MISMATCH);
    if (has_feature(OOA_CAP_SCENE_RENDER)) {
        ooa_renderer* render = renderer(OOA_5_1, 0);
        float pcm[6][3];
        float* planes[6];
        for (uint32_t ch = 0; ch < 6; ++ch) planes[ch] = pcm[ch];
        const ooa_audio_buffer output = {sizeof(output), 6, 3, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        STATUS(api.renderer_process(render, frame, &output, &result), OOA_OK);
        CHECK(result.start_sample == 1 && fabsf(pcm[2][0] - .25f) <= 1e-6f && fabsf(pcm[2][1] - .1875f) <= 1e-6f &&
              fabsf(pcm[2][2] - .125f) <= 1e-6f && pcm[0][1] == 0);
        api.renderer_destroy(render);
    }
    api.frame_release(frame);
}

static void pcm_formats(const char* directory) {
    const float l32[4] = {.5f, 1.5f, 1e-30f, -2}, r32[4] = {-.25f, -1, .125f, 0};
    read_format(directory, "float32.wav", OOA_PCM_FLOAT, 32, 32, l32, r32);
    const float l64[4] = {(float).1, .75f, (float)1e-3, -1}, r64[4] = {(float)-.1, -.75f, 3, 1};
    read_format(directory, "float64.wav", OOA_PCM_FLOAT, 64, 64, l64, r64);
    const float step = 1.0f / 8388608; /* One 24-bit step; 20-bit signal moves in 16 of them. */
    const float l20[4] = {8388592 * step, .5f, 0, 16 * step}, r20[4] = {-1, -.5f, -16 * step, -16 * step};
    read_format(directory, "pcm20in24.wav", OOA_PCM_INTEGER, 24, 20, l20, r20);
    const float l8[4] = {0, -1, -.5f, -1.0f / 128}, r8[4] = {127.0f / 128, .5f, 1.0f / 128, 0};
    read_format(directory, "pcm8.wav", OOA_PCM_INTEGER, 8, 8, l8, r8);

    /* A NaN in frame 2 fails that read and keeps the position; earlier frames read. */
    source data = load(directory, "float-nan.wav");
    const ooa_adm_input input = input_for(&data);
    ooa_adm_reader* reader = NULL;
    ooa_frame* frame = NULL;
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    STATUS(api.adm_reader_open(&input, NULL, &reader, NULL), OOA_OK);
    STATUS(api.adm_reader_read(reader, 2, &frame, NULL), OOA_OK);
    api.frame_release(frame);
    frame = NULL;
    STATUS(api.adm_reader_read(reader, 2, &frame, &diagnostic), OOA_CORRUPT);
    CHECK(!frame && position(reader) == 2 && strstr(diagnostic.message, "non-finite"));
    api.adm_reader_destroy(reader);
    free(data.bytes);

    /* IEEE float whose valid bits do not fill the word has no defined decoding. */
    data = load(directory, "float-narrow.wav");
    const ooa_adm_input narrow = input_for(&data);
    STATUS(api.adm_reader_open(&narrow, NULL, &reader, &diagnostic), OOA_UNSUPPORTED);
    CHECK(!reader && diagnostic.stage == OOA_ADM_STAGE_CONTAINER);
    free(data.bytes);
}

int main(int argc, char** argv) {
    CHECK(argc == 2 || (argc == 3 && strcmp(argv[2], "--disabled") == 0));
    STATUS(ooa_get_api(OOA_ABI_MAJOR, 4, sizeof(api), &api), OOA_OK);
    CHECK(api.adm_reader_open && api.adm_metadata_release);
    if (argc == 3) {
        CHECK(!has_feature(OOA_CAP_ADM_READ));
        uint8_t byte = 0;
        source unused = {.bytes = &byte, .size = 1, .fail_at = UINT64_MAX};
        const ooa_adm_input input = input_for(&unused);
        ooa_adm_reader* reader = NULL;
        ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
        STATUS(api.adm_reader_open(&input, NULL, &reader, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!reader && unused.calls == 0 && diagnostic.status == OOA_UNSUPPORTED);
        ooa_frame* frame = NULL;
        STATUS(api.adm_reader_read(reader, 1, &frame, &diagnostic), OOA_UNSUPPORTED);
        CHECK(!frame);
        ooa_adm_metadata* metadata = NULL;
        STATUS(api.adm_reader_metadata(reader, &metadata), OOA_UNSUPPORTED);
        CHECK(!metadata);
        uint64_t cursor = 42;
        STATUS(api.adm_reader_position(reader, &cursor), OOA_UNSUPPORTED);
        CHECK(cursor == 0);
        api.adm_metadata_release(metadata);
        api.adm_reader_destroy(reader);
        return 0;
    }
    CHECK(has_feature(OOA_CAP_ADM_READ));
    common_and_callbacks(argv[1]);
    programmes(argv[1]);
    height_bed(argv[1]);
    cartesian(argv[1]);
    extent_file(argv[1]);
    channel_lock_file(argv[1]);
    divergence_file(argv[1]);
    zones_file(argv[1]);
    screen_file(argv[1]);
    diffuse_file(argv[1]);
    selection_file(argv[1]);
#if OOA_ABI_MINOR >= 117
    object_controls(argv[1]);
#endif
    pcm_formats(argv[1]);
    parents_file(argv[1]);
    ds_gain_file(argv[1]);
    return 0;
}
