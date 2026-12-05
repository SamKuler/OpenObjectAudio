// SPDX-License-Identifier: Apache-2.0
// frame_create for what readers deliver (ABI 1.5): ADM DirectSpeakers elements and
// ADM polar motions with fractional endpoints, queried back, older structure
// prefixes, and frames rebuilt from an ADM reader's views that render alike.
#include <ooa/ooa.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                 \
    do {                                                                                 \
        if (!(condition)) {                                                              \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}
#define ARRAY(items) {(items), (uint32_t)(sizeof(items) / sizeof((items)[0])), sizeof((items)[0])}

enum { samples = 4, max_signals = 16, max_elements = 16, max_updates = 32, block = 4096 };

static ooa_api_v1 api;

static int supported(uint32_t feature) {
    const ooa_capability_query query = {sizeof(query), feature, 0};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return (int)info.supported;
}

static const float pcm[3][samples] = {{0.5f, -0.25f, 0.125f, 1}, {-1, 0.75f, 0, 0.5f}, {0.25f, 0.25f, -0.5f, 0}};
static const uint64_t ids[3] = {11, 12, 13};

typedef struct {
    ooa_plane_desc planes[3];
    ooa_adm_direct_speaker_desc left, right;
    ooa_motion motion;
    ooa_element_desc elements[3];
    ooa_frame_desc frame;
} scene;

/* Two ADM loudspeakers at +30 and -30 degrees and an ADM polar object moving
   from +30 to -30 between samples 1.25 and 3.75, in a frame of samples 2 to 5. */
static void build(scene* s, const char* const* labels) {
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < 3; ++i) s->planes[i] = (ooa_plane_desc){sizeof(ooa_plane_desc), ids[i], pcm[i], 1};
    s->left = (ooa_adm_direct_speaker_desc)INIT(ooa_adm_direct_speaker_desc);
    s->left.azimuth = 30;
    s->left.distance = 1;
    s->left.gain = 0.5;
    s->left.azimuth_min = (ooa_adm_optional_double){1, 15};
    s->left.azimuth_max = (ooa_adm_optional_double){1, 45};
    s->left.high_pass = (ooa_adm_optional_double){1, 160};
    s->left.common_pack_id = "AP_00010002";
    s->left.speaker_labels = labels;
    s->left.speaker_label_count = 2;
    s->right = (ooa_adm_direct_speaker_desc)INIT(ooa_adm_direct_speaker_desc);
    s->right.azimuth = -30;
    s->right.distance = 1;
    s->right.gain = 1;
    s->motion = (ooa_motion)INIT(ooa_motion);
    s->motion.kind = OOA_ADM_POLAR;
    s->motion.begin_sample = 2;
    s->motion.end_sample = 4;
    s->motion.first = (ooa_endpoint){{30, 0, 1}, 1};
    s->motion.last = (ooa_endpoint){{-30, 0, 1}, 1};
    s->motion.begin_fraction = (ooa_sample_fraction){3, 4};
    s->motion.end_fraction = (ooa_sample_fraction){1, 4};
    for (int i = 0; i < 3; ++i) {
        s->elements[i] = (ooa_element_desc)INIT(ooa_element_desc);
        s->elements[i].element_id = 100 + (uint64_t)i;
        s->elements[i].signal_ids = &ids[i];
        s->elements[i].signal_count = 1;
    }
    s->elements[0].kind = s->elements[1].kind = OOA_ADM_DIRECT_SPEAKER;
    s->elements[0].adm_direct_speaker = &s->left;
    s->elements[1].adm_direct_speaker = &s->right;
    s->elements[2].kind = OOA_OBJECT;
    s->elements[2].motions = (ooa_array){&s->motion, 1, sizeof(ooa_motion)};
    s->frame = (ooa_frame_desc)INIT(ooa_frame_desc);
    s->frame.epoch = 3;
    s->frame.sample_rate = 48000;
    s->frame.sample_count = samples;
    s->frame.start_sample = 2; /* An initial motion is in effect at the frame start. */
    s->frame.planes = (ooa_array)ARRAY(s->planes);
    s->frame.elements = (ooa_array)ARRAY(s->elements);
}

static ooa_status create(const scene* s, ooa_frame** out) {
    *out = NULL;
    return api.frame_create(&s->frame, out);
}

static void test_create_and_query(void) {
    char first[] = "private:unmapped", second[] = "M+030";
    const char* labels[2] = {first, second};
    scene s;
    build(&s, labels);
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK && frame);
    first[0] = second[0] = 'X'; /* The frame keeps its own copies. */
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    CHECK(info.signal_count == 3 && info.element_count == 3 && info.update_count == 1 && info.epoch == 3);

    ooa_element_view element = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &element) == OOA_OK);
    CHECK(element.kind == OOA_ADM_DIRECT_SPEAKER && element.element_id == 100 && element.signal_count == 1 &&
          element.signal_ids[0] == 11 && element.speakers.count == 0);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    CHECK(api.adm_direct_speaker(frame, 0, &direct) == OOA_OK);
    CHECK(direct.signal_id == 11 && direct.azimuth == 30 && direct.elevation == 0 && direct.distance == 1 &&
          direct.gain == 0.5);
    CHECK(direct.azimuth_min.present && direct.azimuth_min.value == 15 && direct.azimuth_max.value == 45);
    CHECK(!direct.elevation_min.present && !direct.low_pass.present && direct.high_pass.present &&
          direct.high_pass.value == 160);
    CHECK(direct.common_pack_id && strcmp(direct.common_pack_id, "AP_00010002") == 0);
    CHECK(direct.speaker_label_count == 2 && strcmp(direct.speaker_labels[0], "private:unmapped") == 0 &&
          strcmp(direct.speaker_labels[1], "M+030") == 0);
    CHECK(api.adm_direct_speaker(frame, 1, &direct) == OOA_OK);
    CHECK(direct.azimuth == -30 && direct.speaker_label_count == 0 && !direct.common_pack_id);
    CHECK(api.adm_direct_speaker(frame, 2, &direct) == OOA_INVALID_ARGUMENT);

    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(update.element_id == 102 && update.kind == OOA_ADM_POLAR && update.activation == OOA_INITIAL);
    CHECK(update.begin_sample == 2 && update.end_sample == 4 && update.first.position.x == 30 &&
          update.last.position.x == -30);
    CHECK(update.begin_fraction.numerator == 3 && update.begin_fraction.denominator == 4);
    CHECK(update.end_fraction.numerator == 1 && update.end_fraction.denominator == 4);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        /* The loudspeakers route by their positions: +30 to the left channel at half
           amplitude, -30 to the right. */
        ooa_render_config config = INIT(ooa_render_config);
        config.profile = OOA_SCENE_PROFILE;
        config.sample_rate = 48000;
        config.epoch = 3;
        config.layout = OOA_STEREO;
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
        s.frame.elements.count = 2;
        ooa_frame* bed = NULL;
        CHECK(create(&s, &bed) == OOA_OK);
        float out[2][samples];
        float* planes[2] = {out[0], out[1]};
        const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, bed, &buffer, &result) == OOA_OK && result.output_frames == samples);
        for (int n = 0; n < samples; ++n) CHECK(out[0][n] == 0.5f * pcm[0][n] && out[1][n] == pcm[1][n]);
        api.frame_release(bed);
        api.renderer_destroy(renderer);
    }
    api.frame_release(frame);
}

static void test_prefixes_and_refusals(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    ooa_frame* frame = NULL;

    /* Hosts built before ABI 1.5: motions without fractions (integer endpoints), and
       element descriptions without the DirectSpeakers pointer, which then cannot name one. */
    const uint32_t old_motion = (uint32_t)offsetof(ooa_motion, begin_fraction);
    unsigned char storage[sizeof(ooa_motion)];
    memcpy(storage, &s.motion, sizeof(storage));
    memcpy(storage, &old_motion, sizeof(old_motion));
    s.elements[2].motions = (ooa_array){storage, 1, old_motion};
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(update.begin_fraction.numerator == 0 && update.begin_fraction.denominator == 1 &&
          update.end_fraction.numerator == 0);
    api.frame_release(frame);
    s.elements[0].struct_size = (uint32_t)offsetof(ooa_element_desc, adm_direct_speaker);
    CHECK(create(&s, &frame) == OOA_ABI_MISMATCH && !frame);
    s.elements[0].struct_size = sizeof(ooa_element_desc);
    /* A DirectSpeakers description that ends with its gain: no bounds, labels or pack. */
    s.left.struct_size = (uint32_t)offsetof(ooa_adm_direct_speaker_desc, azimuth_min);
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    CHECK(api.adm_direct_speaker(frame, 0, &direct) == OOA_OK);
    CHECK(!direct.azimuth_min.present && !direct.high_pass.present && direct.speaker_label_count == 0 &&
          !direct.common_pack_id && direct.gain == 0.5);
    api.frame_release(frame);

    build(&s, labels);
    s.motion.begin_fraction = (ooa_sample_fraction){4, 4};
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.motion.kind = OOA_PHYSICAL_LINEAR; /* Physical ramps have no fractions. */
    s.motion.first = s.motion.last = (ooa_endpoint){{0, 1, 0}, 1};
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    s.motion.begin_fraction = s.motion.end_fraction = (ooa_sample_fraction){0, 0};
    CHECK(create(&s, &frame) == OOA_OK);
    api.frame_release(frame);
    build(&s, labels);
    s.left.speaker_labels = NULL;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.left.gain = -1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.left.reserved = 1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.left.elevation_min = (ooa_adm_optional_double){1, 10};
    s.left.elevation_max = (ooa_adm_optional_double){1, -10};
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.elements[0].adm_direct_speaker = NULL;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.elements[0].signal_count = 2;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

typedef struct {
    uint8_t* data;
    uint64_t size;
} bytes;

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    const bytes* b = context;
    if (offset > b->size || size > b->size - offset) return OOA_IO_ERROR;
    memcpy(dst, b->data + offset, (size_t)size);
    return OOA_OK;
}

/* A frame built through frame_create from another frame's views alone. */
static ooa_frame* rebuild(const ooa_frame* source) {
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(source, &info) == OOA_OK);
    CHECK(info.signal_count <= max_signals && info.element_count <= max_elements && info.update_count <= max_updates);
    ooa_plane_desc planes[max_signals];
    float* storage[max_signals];
    for (uint32_t i = 0; i < info.signal_count; ++i) {
        ooa_signal_view signal = INIT(ooa_signal_view);
        CHECK(api.frame_signal(source, i, &signal) == OOA_OK);
        storage[i] = malloc(sizeof(float) * info.sample_count);
        CHECK(storage[i]);
        for (uint32_t n = 0; n < info.sample_count; ++n) storage[i][n] = signal.samples[n * signal.sample_stride];
        planes[i] = (ooa_plane_desc){sizeof(ooa_plane_desc), signal.signal_id, storage[i], 1};
    }
    ooa_element_desc elements[max_elements];
    ooa_adm_direct_speaker_desc direct[max_elements];
    ooa_motion motions[max_updates];
    uint64_t signal_ids[max_elements];
    uint32_t used = 0;
    for (uint32_t i = 0; i < info.element_count; ++i) {
        ooa_element_view element = INIT(ooa_element_view);
        CHECK(api.frame_element(source, i, &element) == OOA_OK && element.signal_count == 1);
        signal_ids[i] = element.signal_ids[0];
        elements[i] = (ooa_element_desc)INIT(ooa_element_desc);
        elements[i].kind = element.kind;
        elements[i].element_id = element.element_id;
        elements[i].signal_ids = &signal_ids[i];
        elements[i].signal_count = 1;
        if (element.kind == OOA_ADM_DIRECT_SPEAKER) {
            ooa_adm_direct_speaker_view v = INIT(ooa_adm_direct_speaker_view);
            CHECK(api.adm_direct_speaker(source, i, &v) == OOA_OK);
            direct[i] = (ooa_adm_direct_speaker_desc){sizeof(ooa_adm_direct_speaker_desc), 0, v.azimuth, v.elevation,
                v.distance, v.gain, v.azimuth_min, v.azimuth_max, v.elevation_min, v.elevation_max, v.distance_min,
                v.distance_max, v.low_pass, v.high_pass, v.common_pack_id, v.speaker_labels, v.speaker_label_count};
            elements[i].adm_direct_speaker = &direct[i];
            continue;
        }
        CHECK(element.kind == OOA_OBJECT);
        const uint32_t first = used;
        for (uint32_t u = 0; u < info.update_count; ++u) {
            ooa_update_view update = INIT(ooa_update_view);
            CHECK(api.frame_update(source, u, &update) == OOA_OK);
            if (update.element_id != element.element_id) continue;
            motions[used] = (ooa_motion)INIT(ooa_motion);
            motions[used].kind = update.kind;
            motions[used].begin_sample = update.begin_sample;
            motions[used].end_sample = update.end_sample;
            motions[used].first = update.first;
            motions[used].last = update.last;
            motions[used].begin_fraction = update.begin_fraction;
            motions[used].end_fraction = update.end_fraction;
            ++used;
        }
        elements[i].motions = (ooa_array){&motions[first], used - first, sizeof(ooa_motion)};
    }
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.epoch = info.epoch;
    desc.sample_rate = info.sample_rate;
    desc.sample_count = info.sample_count;
    desc.start_sample = info.start_sample;
    desc.codec_valid = info.codec_valid;
    desc.planes = (ooa_array){planes, info.signal_count, sizeof(ooa_plane_desc)};
    desc.elements = (ooa_array){elements, info.element_count, sizeof(ooa_element_desc)};
    ooa_frame* out = NULL;
    CHECK(api.frame_create(&desc, &out) == OOA_OK && out);
    for (uint32_t i = 0; i < info.signal_count; ++i) free(storage[i]);
    return out;
}

/* Every frame of the default programme rendered as read and as rebuilt. */
static void test_rebuilt_adm(const char* directory, const char* name, uint32_t layout, uint32_t channels) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    FILE* file = fopen(path, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    bytes source = {NULL, (uint64_t)ftell(file)};
    source.data = malloc((size_t)source.size);
    CHECK(source.data && fseek(file, 0, SEEK_SET) == 0 && fread(source.data, 1, (size_t)source.size, file) == source.size);
    fclose(file);
    const ooa_adm_input input = {sizeof(input), 0, &source, read_at, source.size};
    const ooa_adm_config config = {.struct_size = sizeof(config), .epoch = 5};
    ooa_adm_reader* reader = NULL;
    CHECK(api.adm_reader_open(&input, &config, &reader, NULL) == OOA_OK);
    ooa_render_config render = INIT(ooa_render_config);
    render.profile = OOA_SCENE_PROFILE;
    render.sample_rate = 48000;
    render.epoch = 5;
    render.layout = layout;
    ooa_renderer *as_read = NULL, *as_rebuilt = NULL;
    CHECK(api.renderer_create(&render, &as_read) == OOA_OK && api.renderer_create(&render, &as_rebuilt) == OOA_OK);
    float* a[16];
    float* b[16];
    for (uint32_t c = 0; c < channels; ++c) {
        a[c] = malloc(sizeof(float) * block);
        b[c] = malloc(sizeof(float) * block);
        CHECK(a[c] && b[c]);
    }
    const ooa_audio_buffer out_a = {sizeof(out_a), channels, block, a, NULL};
    const ooa_audio_buffer out_b = {sizeof(out_b), channels, block, b, NULL};
    uint32_t frames = 0;
    for (;;) {
        ooa_frame* frame = NULL;
        const ooa_status s = api.adm_reader_read(reader, block, &frame, NULL);
        if (s == OOA_END) break;
        CHECK(s == OOA_OK);
        ooa_frame* copy = rebuild(frame);
        ooa_render_result ra = INIT(ooa_render_result), rb = INIT(ooa_render_result);
        CHECK(api.renderer_process(as_read, frame, &out_a, &ra) == OOA_OK);
        CHECK(api.renderer_process(as_rebuilt, copy, &out_b, &rb) == OOA_OK);
        CHECK(ra.output_frames == rb.output_frames && ra.start_sample == rb.start_sample);
        for (uint32_t c = 0; c < channels; ++c)
            CHECK(memcmp(a[c], b[c], sizeof(float) * ra.output_frames) == 0);
        api.frame_release(copy);
        api.frame_release(frame);
        ++frames;
    }
    CHECK(frames > 0);
    for (uint32_t c = 0; c < channels; ++c) {
        free(a[c]);
        free(b[c]);
    }
    api.renderer_destroy(as_read);
    api.renderer_destroy(as_rebuilt);
    api.adm_reader_destroy(reader);
    free(source.data);
    printf("%s: %u frames rebuilt through frame_create render alike\n", name, frames);
}

int main(int argc, char** argv) {
    CHECK(argc <= 2);
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 5, sizeof(api), &api) == OOA_OK);
    test_create_and_query();
    test_prefixes_and_refusals();
    if (argc == 2 && supported(OOA_CAP_ADM_READ) && supported(OOA_CAP_SCENE_RENDER)) {
        test_rebuilt_adm(argv[1], "programmes.wav", OOA_STEREO, 2);
        test_rebuilt_adm(argv[1], "height-bed.wav", OOA_7_1_2_TOP_SIDE, 10);
    }
    return 0;
}
