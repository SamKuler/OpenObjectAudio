// SPDX-License-Identifier: Apache-2.0
// frame_create for what readers deliver (ABI 1.5): ADM DirectSpeakers elements and
// ADM polar and Cartesian motions with fractional endpoints, IAMF positions and
// gains, queried back, older structure prefixes, and frames rebuilt from views
// that render alike.
#include <ooa/ooa.h>

#include <float.h>
#include <math.h>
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

/* The same scene in ADM Cartesian coordinates: the cube corners (-1, 1, 0) and
   (1, 1, 0) convert to +30 and -30 degrees. */
static void build_cartesian(scene* s, const char* const* labels) {
    build(s, labels);
    s->right.cartesian = 1;
    s->right.cartesian_position = (ooa_vec3){1, 1, 0};
    s->right.azimuth = 0; /* Not used for a Cartesian block. */
    s->motion.kind = OOA_ADM_CARTESIAN;
    s->motion.first = (ooa_endpoint){{-1, 1, 0}, 1};
    s->motion.last = (ooa_endpoint){{1, 1, 0}, 1};
}

static ooa_status render_stereo(const scene* s, float out[2][samples]) {
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.sample_rate = 48000;
    config.epoch = 3;
    config.layout = OOA_STEREO;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    ooa_frame* frame = NULL;
    CHECK(create(s, &frame) == OOA_OK);
    float* planes[2] = {out[0], out[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    const ooa_status status = api.renderer_process(renderer, frame, &buffer, &result);
    api.frame_release(frame);
    api.renderer_destroy(renderer);
    return status;
}

static void test_cartesian(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build_cartesian(&s, labels);
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    CHECK(api.adm_direct_speaker(frame, 1, &direct) == OOA_OK);
    CHECK(direct.cartesian == 1 && direct.cartesian_position.x == 1 && direct.cartesian_position.y == 1 &&
          direct.cartesian_position.z == 0 && !direct.azimuth_min.present);
    CHECK(api.adm_direct_speaker(frame, 0, &direct) == OOA_OK && direct.cartesian == 0);
    /* A view ending before the Cartesian fields cannot describe a Cartesian block. */
    ooa_adm_direct_speaker_view old = {.struct_size = (uint32_t)offsetof(ooa_adm_direct_speaker_view, cartesian)};
    CHECK(api.adm_direct_speaker(frame, 1, &old) == OOA_ABI_MISMATCH);
    CHECK(api.adm_direct_speaker(frame, 0, &old) == OOA_OK && old.azimuth == 30);
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(update.kind == OOA_ADM_CARTESIAN && update.first.position.x == -1 && update.first.position.y == 1 &&
          update.first.position.z == 0 && update.last.position.x == 1 && update.last.position.y == 1);
    CHECK(update.begin_fraction.numerator == 3 && update.begin_fraction.denominator == 4 &&
          update.end_fraction.numerator == 1 && update.end_fraction.denominator == 4);
    api.frame_release(frame);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        scene polar;
        build(&polar, labels);
        float a[2][samples], b[2][samples];
        CHECK(render_stereo(&polar, a) == OOA_OK && render_stereo(&s, b) == OOA_OK);
        for (int ch = 0; ch < 2; ++ch)
            for (int n = 0; n < samples; ++n) CHECK(fabsf(a[ch][n] - b[ch][n]) <= 1e-6f);
        /* Inside the cube the converted distance is below 1 and the point widens. */
        s.motion.last.position = (ooa_vec3){0.5, 0.5, 0};
        float c[2][samples];
        CHECK(render_stereo(&s, c) == OOA_OK);
        /* Frame sample 2 is past the motion, where the input is -0.5. */
        CHECK(fabsf(c[0][2] - b[0][2]) > 1e-3f || fabsf(c[1][2] - b[1][2]) > 1e-3f);
    }

    build_cartesian(&s, labels);
    s.right.cartesian = 2;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_cartesian(&s, labels);
    s.right.cartesian_reserved = 1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_cartesian(&s, labels);
    s.right.azimuth_min = (ooa_adm_optional_double){1, -45}; /* Polar bounds do not apply. */
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_cartesian(&s, labels);
    s.right.cartesian_position.z = NAN;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_cartesian(&s, labels);
    s.motion.first.position.y = INFINITY;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_cartesian(&s, labels);
    s.motion.last.gain = -1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

/* ADM sizes pass through frame_create and the update view; a view that ends
   before them cannot describe an extended source. */
static void test_extent(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    s.motion.last_extent = (ooa_extent){60, 20, 0.25};
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(update.first_extent.width == 0 && update.first_extent.depth == 0 && update.last_extent.width == 60 &&
          update.last_extent.height == 20 && update.last_extent.depth == 0.25);
    ooa_update_view old = {.struct_size = (uint32_t)offsetof(ooa_update_view, first_extent)};
    CHECK(api.frame_update(frame, 0, &old) == OOA_ABI_MISMATCH);
    api.frame_release(frame);
    build(&s, labels);
    CHECK(create(&s, &frame) == OOA_OK);
    CHECK(api.frame_update(frame, 0, &old) == OOA_OK && old.last.position.x == -30);
    api.frame_release(frame);

    /* A motion structure from before the sizes describes a point source. */
    build(&s, labels);
    s.motion.last_extent = (ooa_extent){60, 20, 0};
    const uint32_t shorter = (uint32_t)offsetof(ooa_motion, first_extent);
    unsigned char storage[sizeof(ooa_motion)];
    memcpy(storage, &s.motion, sizeof(storage));
    memcpy(storage, &shorter, sizeof(shorter));
    s.elements[2].motions = (ooa_array){storage, 1, shorter};
    CHECK(create(&s, &frame) == OOA_OK);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && update.last_extent.width == 0);
    api.frame_release(frame);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        scene point;
        build(&point, labels);
        build(&s, labels);
        s.motion.first_extent = s.motion.last_extent = (ooa_extent){90, 30, 0};
        float a[2][samples], b[2][samples];
        CHECK(render_stereo(&point, a) == OOA_OK && render_stereo(&s, b) == OOA_OK);
        int differs = 0;
        for (int n = 0; n < samples; ++n) differs |= fabsf(a[0][n] - b[0][n]) > 1e-3f || fabsf(a[1][n] - b[1][n]) > 1e-3f;
        CHECK(differs);
    }

    build(&s, labels);
    s.motion.last_extent.width = 361;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.motion.first_extent.height = -1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_cartesian(&s, labels);
    s.motion.last_extent.depth = 1.5; /* Cartesian sizes end at 1. */
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    build(&s, labels);
    s.motion.kind = OOA_PHYSICAL_LINEAR; /* Physical motions have no ADM size. */
    s.motion.first = s.motion.last = (ooa_endpoint){{0, 1, 0}, 1};
    s.motion.begin_fraction = s.motion.end_fraction = (ooa_sample_fraction){0, 0};
    s.motion.last_extent.width = 10;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

/* Channel lock passes through frame_create and the update view; a view that
   ends before the parameter pointers cannot describe a locked source. */
static void test_channel_lock(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    ooa_adm_object_params lock = {sizeof(lock), 1, 1, 0, 0.5};
    s.motion.last_params = &lock;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    lock.max_distance = 2; /* The frame keeps its own copy. */
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(!update.first_params && update.last_params && update.last_params->channel_lock == 1 &&
          update.last_params->max_distance_known == 1 && update.last_params->max_distance == 0.5 &&
          update.last_params->struct_size >= sizeof(ooa_adm_object_params));
    ooa_update_view old = {.struct_size = (uint32_t)offsetof(ooa_update_view, first_params)};
    CHECK(api.frame_update(frame, 0, &old) == OOA_ABI_MISMATCH);
    api.frame_release(frame);

    /* A motion from before the parameters, or a NULL pointer, describes no lock. */
    build(&s, labels);
    lock.max_distance = 0.5;
    s.motion.last_params = &lock;
    const uint32_t shorter = (uint32_t)offsetof(ooa_motion, first_params);
    unsigned char storage[sizeof(ooa_motion)];
    memcpy(storage, &s.motion, sizeof(storage));
    memcpy(storage, &shorter, sizeof(shorter));
    s.elements[2].motions = (ooa_array){storage, 1, shorter};
    CHECK(create(&s, &frame) == OOA_OK);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && !update.last_params);
    CHECK(api.frame_update(frame, 0, &old) == OOA_OK);
    api.frame_release(frame);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        /* At +15 degrees in stereo the lock moves the source onto the left loudspeaker. */
        scene free_source, locked;
        build(&free_source, labels);
        build(&locked, labels);
        ooa_adm_object_params on = {sizeof(on), 1};
        free_source.motion.first.position.x = free_source.motion.last.position.x = 15;
        locked.motion.first.position.x = locked.motion.last.position.x = 15;
        locked.motion.first_params = locked.motion.last_params = &on;
        float a[2][samples], b[2][samples];
        CHECK(render_stereo(&free_source, a) == OOA_OK && render_stereo(&locked, b) == OOA_OK);
        /* Frame sample 2 is past the motion, where the input is -0.5. */
        /* Left: the half-gain loudspeaker plus the whole object; right: its loudspeaker alone. */
        CHECK(fabsf(a[1][2] - pcm[1][2]) > .1f && fabsf(b[1][2] - pcm[1][2]) <= 1e-6f &&
              fabsf(b[0][2] - (.5f * pcm[0][2] + pcm[2][2])) <= 1e-6f);
    }

    const ooa_adm_object_params refused[] = {{sizeof(lock), 2}, {sizeof(lock), 0, 1, 0, 0.5},
                                             {sizeof(lock), 1, 0, 1}, {sizeof(lock), 1, 2}, {sizeof(lock), 1, 1, 0, -1}};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        build(&s, labels);
        s.motion.first_params = &refused[i];
        CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    }
    ooa_adm_object_params on = {sizeof(on), 1};
    build_cartesian(&s, labels);
    s.motion.last_params = &on; /* Cartesian blocks lock in the allocentric panner. */
    CHECK(create(&s, &frame) == OOA_UNSUPPORTED);
    build(&s, labels);
    s.motion.kind = OOA_PHYSICAL_LINEAR;
    s.motion.first = s.motion.last = (ooa_endpoint){{0, 1, 0}, 1};
    s.motion.begin_fraction = s.motion.end_fraction = (ooa_sample_fraction){0, 0};
    s.motion.last_params = &on;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

/* Divergence passes through frame_create and the view; parameter structures
   from before it carry none; out-of-range values and Cartesian motions are refused. */
static void test_divergence(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    ooa_adm_object_params split = {sizeof(split)};
    split.divergence = 0.5;
    split.azimuth_range = 20;
    s.motion.first_params = &split;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(update.first_params && update.first_params->divergence == 0.5 &&
          update.first_params->azimuth_range == 20 && !update.first_params->channel_lock && !update.last_params);
    api.frame_release(frame);

    split.struct_size = (uint32_t)offsetof(ooa_adm_object_params, divergence);
    CHECK(create(&s, &frame) == OOA_OK);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && !update.first_params);
    api.frame_release(frame);
    split.struct_size = sizeof(split);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        /* At +15 degrees fully diverged over 15, the two halves sit on the left
           loudspeaker and at 0 degrees: left sqrt(3/4) and right 1/2 of the object. */
        scene spread;
        build(&spread, labels);
        ooa_adm_object_params full = {sizeof(full)};
        full.divergence = 1;
        full.azimuth_range = 15;
        spread.motion.first.position.x = spread.motion.last.position.x = 15;
        spread.motion.first_params = spread.motion.last_params = &full;
        float b[2][samples];
        CHECK(render_stereo(&spread, b) == OOA_OK);
        const float left = b[0][2] - .5f * pcm[0][2], right = b[1][2] - pcm[1][2];
        CHECK(fabsf(left - sqrtf(.75f) * pcm[2][2]) <= 1e-6f && fabsf(right - .5f * pcm[2][2]) <= 1e-6f);
    }

    const double refused[][2] = {{1.5, 30}, {-0.1, 30}, {0.5, 181}, {0.5, -1}};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        build(&s, labels);
        split.divergence = refused[i][0];
        split.azimuth_range = refused[i][1];
        s.motion.first_params = &split;
        CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    }
    split.divergence = 0.5;
    split.azimuth_range = 30;
    build_cartesian(&s, labels);
    s.motion.first_params = &split;
    CHECK(create(&s, &frame) == OOA_UNSUPPORTED);
    CHECK(!frame);
}

/* Zones pass through frame_create and the view in order; malformed zones and
   zones on Cartesian motions are refused. */
static void test_zones(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    ooa_adm_zone zones[2] = {{sizeof(ooa_adm_zone), OOA_ADM_POLAR_ZONE, -10, 10, 20, 40},
                             {sizeof(ooa_adm_zone), OOA_ADM_CARTESIAN_ZONE}};
    zones[1].min_x = -1;
    zones[1].max_x = 1;
    zones[1].min_y = -1;
    zones[1].max_y = -0.5;
    zones[1].min_z = -1;
    zones[1].max_z = 1;
    ooa_adm_object_params params = {sizeof(params)};
    params.zones = (ooa_array){zones, 2, sizeof(ooa_adm_zone)};
    scene s;
    build(&s, labels);
    s.motion.last_params = &params;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    zones[0].min_azimuth = 0; /* The frame keeps its own copy. */
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && update.last_params &&
          update.last_params->zones.count == 2 && update.last_params->zones.stride >= sizeof(ooa_adm_zone));
    const ooa_adm_zone* first = (const ooa_adm_zone*)update.last_params->zones.data;
    const ooa_adm_zone* second = (const ooa_adm_zone*)((const unsigned char*)first + update.last_params->zones.stride);
    CHECK(first->kind == OOA_ADM_POLAR_ZONE && first->min_azimuth == 20 && first->max_azimuth == 40);
    CHECK(second->kind == OOA_ADM_CARTESIAN_ZONE && second->max_y == -0.5 && second->min_elevation == 0);
    api.frame_release(frame);
    zones[0].min_azimuth = 20;

    if (supported(OOA_CAP_SCENE_RENDER)) {
        /* Excluding the stereo left loudspeaker sends the whole object right. */
        scene excluded;
        build(&excluded, labels);
        ooa_adm_zone left = {sizeof(left), OOA_ADM_POLAR_ZONE, -10, 10, 20, 40};
        ooa_adm_object_params only_left = {sizeof(only_left)};
        only_left.zones = (ooa_array){&left, 1, sizeof(left)};
        excluded.motion.first_params = excluded.motion.last_params = &only_left;
        float b[2][samples];
        CHECK(render_stereo(&excluded, b) == OOA_OK);
        CHECK(fabsf(b[0][2] - .5f * pcm[0][2]) <= 1e-6f && fabsf(b[1][2] - pcm[1][2] - pcm[2][2]) <= 1e-6f);
    }

    build(&s, labels);
    s.motion.last_params = &params;
    zones[1].kind = 2;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    zones[1].kind = OOA_ADM_CARTESIAN_ZONE;
    zones[1].struct_size = (uint32_t)offsetof(ooa_adm_zone, max_z);
    CHECK(create(&s, &frame) == OOA_ABI_MISMATCH); /* A zone must carry every bound. */
    zones[1].struct_size = sizeof(ooa_adm_zone);
    zones[1].max_z = INFINITY;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    zones[1].max_z = 1;
    build_cartesian(&s, labels);
    s.motion.last_params = &params;
    CHECK(create(&s, &frame) == OOA_UNSUPPORTED);
    CHECK(!frame);
}

/* A DirectSpeakers gain ramp passes through frame_create and the view;
   inconsistent ramps are refused. */
static void test_direct_gain_ramp(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    s.right.gain_ramp = 1;
    s.right.ramp_begin_sample = 1;
    s.right.ramp_end_sample = 5;
    s.right.ramp_first_gain = 0;
    s.right.ramp_begin_fraction = (ooa_sample_fraction){1, 2};
    s.frame.elements.count = 2;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    CHECK(api.adm_direct_speaker(frame, 1, &direct) == OOA_OK);
    CHECK(direct.gain_ramp == 1 && direct.ramp_begin_sample == 1 && direct.ramp_end_sample == 5 &&
          direct.ramp_first_gain == 0 && direct.ramp_begin_fraction.numerator == 1 &&
          direct.ramp_begin_fraction.denominator == 2 && direct.gain == 1);
    api.frame_release(frame);
    if (supported(OOA_CAP_SCENE_RENDER)) {
        /* From 0 at 0.5 to 1 at 5: frame samples 2 to 5 take 1.5/4.5 to 4.5/4.5. */
        float out[2][samples];
        CHECK(render_stereo(&s, out) == OOA_OK);
        for (int n = 0; n < samples; ++n) {
            const float gain = n + 2 >= 5 ? 1.0f : (float)(n + 1.5) / 4.5f;
            CHECK(fabsf(out[1][n] - gain * pcm[1][n]) <= 1e-6f);
        }
    }
    s.right.gain_ramp = 2;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    s.right.gain_ramp = 1;
    s.right.gain_ramp_reserved = 1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    s.right.gain_ramp_reserved = 0;
    s.right.ramp_end_sample = 0; /* Ends before it begins. */
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    s.right.ramp_end_sample = 5;
    s.right.ramp_first_gain = -1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

static ooa_status render_stereo_screen(const scene* s, float out[2][samples], uint32_t mode,
                                       const ooa_adm_screen* screen) {
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.sample_rate = 48000;
    config.epoch = 3;
    config.layout = OOA_STEREO;
    config.adm_screen_mode = mode;
    config.adm_screen = screen;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    ooa_frame* frame = NULL;
    CHECK(create(s, &frame) == OOA_OK);
    float* planes[2] = {out[0], out[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    const ooa_status status = api.renderer_process(renderer, frame, &buffer, &result);
    api.frame_release(frame);
    api.renderer_destroy(renderer);
    return status;
}

/* screenRef with its reference screen and screenEdgeLock pass through
   frame_create and the views; the reproduction screen moves the source. */
static void test_screens(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    ooa_adm_screen narrow = {sizeof(narrow), OOA_ADM_POLAR_SCREEN, 1.33, 0, 0, 1, 40};
    ooa_adm_object_params params = {sizeof(params)};
    params.screen_ref = 1;
    params.reference_screen = &narrow;
    params.screen_edge_vertical = OOA_ADM_EDGE_TOP;
    scene s;
    build(&s, labels);
    s.motion.first_params = s.motion.last_params = &params;
    s.left.screen_edge_horizontal = OOA_ADM_EDGE_RIGHT;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    narrow.width_azimuth = 50; /* The frame keeps its own copy. */
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && update.last_params);
    const ooa_adm_object_params* p = update.last_params;
    CHECK(p->screen_ref == 1 && p->reference_screen && p->reference_screen->kind == OOA_ADM_POLAR_SCREEN &&
          p->reference_screen->width_azimuth == 40 && p->reference_screen->aspect_ratio == 1.33 &&
          p->screen_edge_horizontal == OOA_ADM_EDGE_NONE && p->screen_edge_vertical == OOA_ADM_EDGE_TOP);
    ooa_adm_direct_speaker_view direct = INIT(ooa_adm_direct_speaker_view);
    CHECK(api.adm_direct_speaker(frame, 0, &direct) == OOA_OK &&
          direct.screen_edge_horizontal == OOA_ADM_EDGE_RIGHT && direct.screen_edge_vertical == OOA_ADM_EDGE_NONE);
    /* A view ending before the edges cannot describe a locked loudspeaker. */
    direct.struct_size = (uint32_t)offsetof(ooa_adm_direct_speaker_view, screen_edge_horizontal);
    CHECK(api.adm_direct_speaker(frame, 0, &direct) == OOA_ABI_MISMATCH);
    api.frame_release(frame);
    narrow.width_azimuth = 40;
    params.reference_screen = NULL; /* The default screen. */
    CHECK(create(&s, &frame) == OOA_OK);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && update.last_params->reference_screen &&
          update.last_params->reference_screen->width_azimuth == 58 &&
          update.last_params->reference_screen->aspect_ratio == 1.78);
    api.frame_release(frame);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        /* A static source on the narrow screen's left edge (+20 degrees) maps to
           the reproduction screen's: +29 by default and +45 for a 90 degree
           screen, past the left loudspeaker. Without a screen it stays. */
        scene still;
        build(&still, labels);
        still.motion.first = still.motion.last = (ooa_endpoint){{20, 0, 1}, 1};
        params.reference_screen = &narrow;
        params.screen_edge_vertical = OOA_ADM_EDGE_NONE;
        still.motion.first_params = still.motion.last_params = &params;
        still.frame.elements = (ooa_array){&still.elements[2], 1, sizeof(ooa_element_desc)};
        const ooa_adm_screen wide = {sizeof(wide), OOA_ADM_POLAR_SCREEN, 1.78, 0, 0, 1, 90};
        float none[2][samples], plain[2][samples], wider[2][samples];
        CHECK(render_stereo_screen(&still, none, OOA_ADM_SCREEN_NONE, NULL) == OOA_OK);
        CHECK(render_stereo_screen(&still, plain, OOA_ADM_SCREEN_DEFAULT, NULL) == OOA_OK);
        CHECK(render_stereo_screen(&still, wider, OOA_ADM_SCREEN_GIVEN, &wide) == OOA_OK);
        for (int n = 0; n < samples; ++n) {
            if (pcm[2][n] == 0) continue;
            CHECK(fabsf(none[1][n]) > fabsf(plain[1][n]) + 1e-3f && fabsf(plain[1][n]) > 1e-4f);
            CHECK(fabsf(wider[1][n]) <= 1e-6f);
        }
    }

    build(&s, labels);
    s.motion.last_params = &params;
    params.reference_screen = &narrow;
    params.screen_ref = 2;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    params.screen_ref = 0; /* A reference screen without screenRef. */
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    params.screen_ref = 1;
    params.screen_reserved = 1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    params.screen_reserved = 0;
    narrow.kind = 2;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    narrow.kind = OOA_ADM_POLAR_SCREEN;
    narrow.azimuth = 180; /* Behind the listener. */
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    narrow.azimuth = 0;
    ooa_adm_screen polar = {sizeof(polar), OOA_ADM_POLAR_SCREEN, 1.78, 0, 0, 1, 58};
    params.reference_screen = &polar;
    for (int side = 1; side >= -1; side -= 2) {
        polar.elevation = side * 85;
        polar.width_azimuth = 58;
        CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT && !frame);
        polar.width_azimuth = 16;
        CHECK(create(&s, &frame) == OOA_OK);
        api.frame_release(frame);
        frame = NULL;
    }
    params.reference_screen = &narrow;
    params.screen_edge_horizontal = OOA_ADM_EDGE_TOP;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    params.screen_edge_horizontal = OOA_ADM_EDGE_BOTTOM + 1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    params.screen_edge_horizontal = OOA_ADM_EDGE_NONE;
    s.left.screen_edge_vertical = OOA_ADM_EDGE_LEFT;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    s.left.screen_edge_vertical = OOA_ADM_EDGE_NONE;
    build_cartesian(&s, labels);
    s.motion.last_params = &params;
    CHECK(create(&s, &frame) == OOA_UNSUPPORTED);
    CHECK(!frame);
}

/* Diffuse passes through frame_create and the view. A decorrelating renderer
   delays its output, reports the tail through renderer_drain and delivers it
   through renderer_drain_audio; a plain one refuses a diffuse object. */
static void test_diffuse(void) {
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    s.motion.first_diffuse = 0.5;
    s.motion.last_diffuse = 1;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK);
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK && update.first_diffuse == 0.5 && update.last_diffuse == 1);
    update.struct_size = (uint32_t)offsetof(ooa_update_view, first_diffuse);
    CHECK(api.frame_update(frame, 0, &update) == OOA_ABI_MISMATCH);
    if (supported(OOA_CAP_SCENE_RENDER)) {
        ooa_render_config config = INIT(ooa_render_config);
        config.profile = OOA_SCENE_PROFILE;
        config.sample_rate = 48000;
        config.epoch = 3;
        config.layout = OOA_STEREO;
        float pcm_out[2][samples];
        float* planes[2] = {pcm_out[0], pcm_out[1]};
        const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_UNSUPPORTED);
        api.renderer_destroy(renderer);
        config.decorrelation = 2;
        CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
        config.decorrelation = 1;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
        ooa_render_result drained = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.delay_samples == 255 &&
              result.start_sample == 2 && result.output_frames == samples);
        CHECK(api.renderer_drain(renderer, &drained) == OOA_NEED_OUTPUT && drained.required_frames == 511 &&
              drained.delay_samples == 255);
        float* tail = malloc(sizeof(float) * 2 * 511);
        CHECK(tail);
        float* tail_planes[2] = {tail, tail + 511};
        const ooa_audio_buffer small = {sizeof(small), 2, 510, tail_planes, NULL};
        CHECK(api.renderer_drain_audio(renderer, &small, &drained) == OOA_BUFFER_TOO_SMALL &&
              drained.required_frames == 511);
        const ooa_audio_buffer whole = {sizeof(whole), 2, 511, tail_planes, NULL};
        CHECK(api.renderer_drain_audio(renderer, &whole, &drained) == OOA_OK && drained.output_frames == 511 &&
              drained.filter_tail == 1 && drained.start_sample == 6 && drained.delay_samples == 255);
        /* The direct sound of samples 2 to 5 leaves 255 samples later, inside the tail. */
        for (int n = 0; n < 2 * 511; ++n) CHECK(isfinite(tail[n]));
        double direct = 0;
        for (int n = 251; n < 255; ++n) direct += (double)tail[n] * tail[n];
        CHECK(direct > 1e-3);
        CHECK(api.renderer_drain(renderer, &drained) == OOA_END);
        CHECK(api.renderer_drain_audio(renderer, &whole, &drained) == OOA_END);
        free(tail);
        api.renderer_destroy(renderer);
    }
    api.frame_release(frame);
    s.motion.first_diffuse = 1.5;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    s.motion.first_diffuse = 0.5;
    s.motion.kind = OOA_PHYSICAL_LINEAR;
    s.motion.begin_fraction = s.motion.end_fraction = (ooa_sample_fraction){0, 0};
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

static void test_decorrelation_overflow(void) {
    if (!supported(OOA_CAP_SCENE_RENDER)) return;
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    const float huge = FLT_MAX, valid = -.25f;
    s.left.gain = 2;
    s.planes[0].samples = &huge;
    s.frame.sample_count = s.frame.planes.count = s.frame.elements.count = 1;
    ooa_frame* frame = NULL;
    CHECK(create(&s, &frame) == OOA_OK && frame);
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.sample_rate = 48000;
    config.epoch = 3;
    config.layout = OOA_STEREO;
    config.decorrelation = 1;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    float pcm_out[2][511] = {{1}, {1}};
    float* planes[2] = {pcm_out[0], pcm_out[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, 511, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_DEPENDENCY_ERROR);
    CHECK(result.committed_frames == 0 && result.output_frames == 0);
    CHECK(pcm_out[0][0] == 1 && pcm_out[1][0] == 1);
    api.frame_release(frame);
    s.planes[0].samples = &valid;
    CHECK(create(&s, &frame) == OOA_OK && frame);
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_INVALID_STATE);
    CHECK(api.renderer_reset(renderer, 3) == OOA_OK);
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.output_frames == 1 &&
          result.delay_samples == 255 && pcm_out[0][0] == 0 && pcm_out[1][0] == 0);
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_OK && result.output_frames == 511 &&
          result.start_sample == 3 && result.filter_tail == 1);
    for (int n = 0; n < 511; ++n) {
        CHECK(pcm_out[0][n] == (n == 254 ? -.5f : 0));
        CHECK(pcm_out[1][n] == 0);
    }
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_END);
    api.frame_release(frame);
    api.renderer_destroy(renderer);
}

static void test_decorrelation_tail_diagnostic(void) {
    if (!supported(OOA_CAP_SCENE_RENDER)) return;
    const char* labels[2] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    const float silence = 0, impulse = 1;
    s.left.gain = 1;
    s.motion.begin_sample = s.motion.end_sample = s.frame.start_sample = 47;
    s.motion.begin_fraction = s.motion.end_fraction = (ooa_sample_fraction){0, 0};
    s.motion.last = s.motion.first;
    s.motion.first_diffuse = s.motion.last_diffuse = 1;
    s.elements[1] = s.elements[2];
    s.planes[1] = s.planes[2];
    s.planes[0].samples = &silence;
    s.planes[1].samples = &impulse;
    s.frame.sample_count = 1;
    s.frame.planes.count = s.frame.elements.count = 2;
    ooa_frame* reference = NULL;
    CHECK(create(&s, &reference) == OOA_OK && reference);

    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.sample_rate = s.frame.sample_rate;
    config.epoch = s.frame.epoch;
    config.layout = OOA_STEREO;
    config.decorrelation = 1;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    enum { tail_size = 511 };
    float pcm_out[2][tail_size];
    float* planes[2] = {pcm_out[0], pcm_out[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, tail_size, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, reference, &buffer, &result) == OOA_OK);
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_OK && result.start_sample == 48 &&
          result.output_frames == tail_size && result.delay_samples == 255 && result.filter_tail == 1);
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    const float tap = pcm_out[0][result.delay_samples - 1];
    CHECK(fabsf(tap) > FLT_EPSILON);

    // Two finite impulses overflow only when the delayed direct impulse and the
    // same-sign diffuse response coincide during the tail.
    const float diffuse = FLT_MAX, direct = copysignf(FLT_MAX, tap);
    s.planes[0].samples = &direct;
    s.planes[1].samples = &diffuse;
    ooa_frame* overflowing = NULL;
    CHECK(create(&s, &overflowing) == OOA_OK && overflowing);
    CHECK(api.renderer_reset(renderer, config.epoch) == OOA_OK);
    CHECK(api.renderer_process(renderer, overflowing, &buffer, &result) == OOA_OK && result.start_sample == 47 &&
          result.committed_frames == 1 && result.output_frames == 1);
    CHECK(api.renderer_drain(renderer, &result) == OOA_NEED_OUTPUT && result.required_frames == tail_size);
    const ooa_audio_buffer small = {sizeof(small), 2, tail_size - 1, planes, NULL};
    CHECK(api.renderer_drain_audio(renderer, &small, &result) == OOA_BUFFER_TOO_SMALL &&
          result.required_frames == tail_size);
    CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK && diagnostic.status == OOA_OK &&
          diagnostic.sample_known && diagnostic.sample == 47);
    for (int c = 0; c < 2; ++c)
        for (int n = 0; n < tail_size; ++n) pcm_out[c][n] = 0.25f;
    const ooa_status status = api.renderer_drain_audio(renderer, &buffer, &result);
    CHECK(status == OOA_DEPENDENCY_ERROR && !result.committed_frames && !result.output_frames);
    for (int c = 0; c < 2; ++c)
        for (int n = 0; n < tail_size; ++n) CHECK(pcm_out[c][n] == 0.25f);
    CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK && diagnostic.status == status);
    CHECK(diagnostic.stage == OOA_STAGE_SCENE_RENDER && diagnostic.epoch == config.epoch &&
          diagnostic.detail != 0 && !diagnostic.sample_known);
    CHECK(diagnostic.message && strstr(diagnostic.message, "overflow"));
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_INVALID_STATE);
    CHECK(api.renderer_process(renderer, reference, &buffer, &result) == OOA_INVALID_STATE);

    CHECK(api.renderer_reset(renderer, config.epoch) == OOA_OK);
    CHECK(api.renderer_process(renderer, reference, &buffer, &result) == OOA_OK);
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_OK && result.start_sample == 48 &&
          result.output_frames == tail_size && result.filter_tail == 1);
    CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK && diagnostic.status == OOA_OK &&
          diagnostic.stage == OOA_STAGE_SCENE_RENDER && diagnostic.epoch == config.epoch &&
          diagnostic.detail == 0 && diagnostic.sample_known && diagnostic.sample == 48);
    api.frame_release(overflowing);
    api.frame_release(reference);
    api.renderer_destroy(renderer);
}

typedef struct {
    uint8_t* data;
    uint64_t size;
} bytes;

typedef struct {
    ooa_plane_desc plane;
    ooa_iamf_position polar, cartesian;
    ooa_motion motions[2];
    ooa_iamf_gain_subblock subblocks[2];
    ooa_iamf_gain_track track;
    ooa_element_desc element;
    ooa_frame_desc frame;
} iamf_scene;

/* An object moving along the great circle from +110 to -110 degrees over
   samples 0 to 4, then on a Cartesian path whose x follows a Bezier, under
   a gain falling linearly to -6 dB and returning on a Bezier, in a frame of
   samples 2 to 5. */
static void build_iamf(iamf_scene* s) {
    memset(s, 0, sizeof(*s));
    s->plane = (ooa_plane_desc){sizeof(ooa_plane_desc), ids[0], pcm[0], 1};
    s->polar = (ooa_iamf_position){sizeof(ooa_iamf_position), OOA_IAMF_POLAR,
                                   {{OOA_IAMF_LINEAR, 0, 110, -110, 0, 0}, {OOA_IAMF_LINEAR, 0, 0, 20, 0, 0},
                                    {OOA_IAMF_LINEAR, 0, 1, 0.5, 0, 0}}};
    s->cartesian = (ooa_iamf_position){sizeof(ooa_iamf_position), OOA_IAMF_CARTESIAN,
                                       {{OOA_IAMF_BEZIER, 0, -1, 1, 1, 5}, {OOA_IAMF_LINEAR, 0, 1, 0.5, 0, 0},
                                        {OOA_IAMF_LINEAR, 0, 0, 0.25, 0, 0}}};
    const ooa_iamf_position* positions[2] = {&s->polar, &s->cartesian};
    const int64_t bounds[3] = {0, 4, 9};
    for (int i = 0; i < 2; ++i) {
        s->motions[i] = (ooa_motion)INIT(ooa_motion);
        s->motions[i].kind = OOA_IAMF_MOTION;
        s->motions[i].begin_sample = bounds[i];
        s->motions[i].end_sample = bounds[i + 1];
        s->motions[i].iamf_position = positions[i];
    }
    s->subblocks[0] = (ooa_iamf_gain_subblock){sizeof(ooa_iamf_gain_subblock), 0, 0, 3, {OOA_IAMF_LINEAR, 0, 0, -6, 0, 0}};
    s->subblocks[1] = (ooa_iamf_gain_subblock){sizeof(ooa_iamf_gain_subblock), 0, 3, 10, {OOA_IAMF_BEZIER, 0, -6, 0, -1, 4}};
    s->track = (ooa_iamf_gain_track){sizeof(ooa_iamf_gain_track), 0, ARRAY(s->subblocks)};
    s->element = (ooa_element_desc)INIT(ooa_element_desc);
    s->element.kind = OOA_OBJECT;
    s->element.element_id = 100;
    s->element.signal_ids = &ids[0];
    s->element.signal_count = 1;
    s->element.motions = (ooa_array)ARRAY(s->motions);
    s->element.iamf_gains = (ooa_array){&s->track, 1, sizeof(ooa_iamf_gain_track)};
    s->frame = (ooa_frame_desc)INIT(ooa_frame_desc);
    s->frame.epoch = 3;
    s->frame.sample_rate = 48000;
    s->frame.sample_count = samples;
    s->frame.start_sample = 2;
    s->frame.planes = (ooa_array){&s->plane, 1, sizeof(ooa_plane_desc)};
    s->frame.elements = (ooa_array){&s->element, 1, sizeof(ooa_element_desc)};
}

static ooa_status create_iamf(const iamf_scene* s, ooa_frame** out) {
    *out = NULL;
    return api.frame_create(&s->frame, out);
}

/* A copy of an IAMF object frame made from its views alone. */
static ooa_frame* rebuild_iamf(const ooa_frame* source) {
    ooa_element_view element = INIT(ooa_element_view);
    CHECK(api.frame_element(source, 0, &element) == OOA_OK && element.kind == OOA_OBJECT);
    iamf_scene s;
    build_iamf(&s);
    ooa_update_view updates[2];
    for (uint32_t u = 0; u < 2; ++u) {
        updates[u] = (ooa_update_view)INIT(ooa_update_view);
        CHECK(api.frame_update(source, u, &updates[u]) == OOA_OK && updates[u].iamf_position);
        s.motions[u].begin_sample = updates[u].begin_sample;
        s.motions[u].end_sample = updates[u].end_sample;
        s.motions[u].iamf_position = updates[u].iamf_position; /* Borrowed from the source frame. */
    }
    s.element.iamf_gains = element.iamf_gains;
    ooa_frame* out = NULL;
    CHECK(create_iamf(&s, &out) == OOA_OK);
    return out;
}

static void render_iamf(const ooa_frame* frame, float out[2][samples]) {
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.sample_rate = 48000;
    config.epoch = 3;
    config.layout = OOA_STEREO;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    float* planes[2] = {out[0], out[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.output_frames == samples);
    api.renderer_destroy(renderer);
}

static void test_iamf_motion_on_sample_clock_limits(void) {
    if (!supported(OOA_CAP_SCENE_RENDER)) return;
    const struct {
        int64_t begin, control, end, first;
        double phase, phase_step;
    } intervals[] = {
        {INT64_MIN, 0, INT64_MAX, 0, 0.5, 0},
        {INT64_MIN, INT64_MIN + 4, INT64_MIN + 8, INT64_MIN + 2, 0.25, 0.125},
        {-4, 0, 4, -2, 0.25, 0.125},
        {INT64_MAX - 8, INT64_MAX - 4, INT64_MAX, INT64_MAX - 6, 0.25, 0.125},
    };
    const uint32_t shapes[] = {OOA_IAMF_LINEAR, OOA_IAMF_BEZIER};
    const float input[samples] = {0.5f, 0.5f, 0.5f, 0.5f};

    for (size_t i = 0; i < sizeof(intervals) / sizeof(intervals[0]); ++i) {
        for (size_t j = 0; j < sizeof(shapes) / sizeof(shapes[0]); ++j) {
            const uint32_t shape = shapes[j];
            const int64_t begin = intervals[i].begin, end = intervals[i].end;
            const int64_t first = intervals[i].first, control = intervals[i].control;
            iamf_scene s;
            build_iamf(&s);
            s.plane.samples = input;
            s.frame.start_sample = first;
            s.element.motions.count = 1;
            s.motions[0].begin_sample = begin;
            s.motions[0].end_sample = end;
            s.motions[0].iamf_position = &s.cartesian;
            s.cartesian.values[0] = (ooa_iamf_curve){shape, 0, -0.75, 0.75, 0.5, control};
            s.cartesian.values[1] = (ooa_iamf_curve){OOA_IAMF_LINEAR, 0, 1, 1, 1, 0};
            s.cartesian.values[2] = (ooa_iamf_curve){OOA_IAMF_LINEAR, 0, 0, 0, 0, 0};
            s.track.subblocks.count = 1;
            s.subblocks[0].begin_sample = begin;
            s.subblocks[0].end_sample = end;
            s.subblocks[0].gain_db = (ooa_iamf_curve){shape, 0, -12, 0, -4, control};
            ooa_frame* frame = NULL;
            CHECK(create_iamf(&s, &frame) == OOA_OK);
            float actual[2][samples], expected[2][samples];
            render_iamf(frame, actual);
            api.frame_release(frame);

            // The midpoint time control gives a uniform Bezier phase. Render
            // explicit positions and scale input PCM using the analytic gain.
            ooa_iamf_position positions[samples];
            ooa_motion steps[samples];
            float scaled[samples];
            for (int n = 0; n < samples; ++n) {
                const double a = intervals[i].phase + n * intervals[i].phase_step;
                const double b = 1 - a;
                const double x = shape == OOA_IAMF_LINEAR ? -0.75 * b + 0.75 * a
                                                           : -0.75 * b * b + a * b + 0.75 * a * a;
                const double db = shape == OOA_IAMF_LINEAR ? -12 * b : -12 * b * b - 8 * a * b;
                scaled[n] = (float)(input[n] * pow(10, db / 20));
                positions[n] = (ooa_iamf_position){sizeof(ooa_iamf_position), OOA_IAMF_CARTESIAN,
                                                   {{OOA_IAMF_STEP, 0, x, x, 0, 0},
                                                    {OOA_IAMF_STEP, 0, 1, 1, 0, 0},
                                                    {OOA_IAMF_STEP, 0, 0, 0, 0, 0}}};
                steps[n] = s.motions[0];
                steps[n].begin_sample = first + n;
                steps[n].end_sample = first + n + 1;
                steps[n].iamf_position = &positions[n];
            }
            s.plane.samples = scaled;
            s.element.motions = (ooa_array)ARRAY(steps);
            s.element.iamf_gains = (ooa_array){NULL, 0, 0};
            CHECK(create_iamf(&s, &frame) == OOA_OK);
            render_iamf(frame, expected);
            api.frame_release(frame);

            for (int n = 0; n < samples; ++n) {
                CHECK(fabsf(expected[0][n]) + fabsf(expected[1][n]) > 0.05f);
                for (int c = 0; c < 2; ++c)
                    CHECK(isfinite(actual[c][n]) && fabsf(actual[c][n] - expected[c][n]) < 2e-6f);
            }
            if (intervals[i].phase_step != 0) {
                const float balance_start = expected[0][0] - expected[1][0];
                const float balance_end = expected[0][samples - 1] - expected[1][samples - 1];
                CHECK(balance_start * balance_end < -1e-4f);
            }
        }
    }
}

/* IAMF positions and gains pass through frame_create and the views; views
   that end before them, and malformed curves, tracks and positions, are
   refused; a frame rebuilt from the views renders alike. */
static void test_iamf_motion(void) {
    iamf_scene s;
    build_iamf(&s);
    ooa_frame* frame = NULL;
    CHECK(create_iamf(&s, &frame) == OOA_OK);
    ooa_update_view update = INIT(ooa_update_view);
    CHECK(api.frame_update(frame, 0, &update) == OOA_OK);
    CHECK(update.kind == OOA_IAMF_MOTION && update.activation == OOA_INITIAL && update.begin_sample == 0 &&
          update.end_sample == 4 && update.iamf_position && update.iamf_position->coordinates == OOA_IAMF_POLAR);
    CHECK(update.first.position.x == 110 && update.last.position.x == -110 && update.last.position.y == 20 &&
          update.last.position.z == 0.5 && update.first.gain == 1 && update.iamf_position->values[1].shape == OOA_IAMF_LINEAR);
    CHECK(api.frame_update(frame, 1, &update) == OOA_OK);
    CHECK(update.activation == OOA_UPDATE && update.begin_sample == 4 && update.end_sample == 9 &&
          update.iamf_position->coordinates == OOA_IAMF_CARTESIAN);
    CHECK(update.iamf_position->values[0].shape == OOA_IAMF_BEZIER && update.iamf_position->values[0].control == 1 &&
          update.iamf_position->values[0].control_sample == 5);
    ooa_element_view element = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &element) == OOA_OK && element.iamf_gains.count == 1);
    const ooa_iamf_gain_track* track = element.iamf_gains.data;
    CHECK(track->subblocks.count == 2);
    const ooa_iamf_gain_subblock* subblocks = track->subblocks.data;
    CHECK(subblocks[1].begin_sample == 3 && subblocks[1].end_sample == 10 && subblocks[1].gain_db.shape == OOA_IAMF_BEZIER &&
          subblocks[1].gain_db.start == -6 && subblocks[1].gain_db.control == -1 && subblocks[1].gain_db.control_sample == 4);
    /* Views that cannot carry the position or the gains are refused. */
    ooa_update_view old_update = {.struct_size = (uint32_t)offsetof(ooa_update_view, iamf_position)};
    CHECK(api.frame_update(frame, 0, &old_update) == OOA_ABI_MISMATCH);
    ooa_element_view old_element = {.struct_size = (uint32_t)offsetof(ooa_element_view, iamf_gains)};
    CHECK(api.frame_element(frame, 0, &old_element) == OOA_ABI_MISMATCH);

    if (supported(OOA_CAP_SCENE_RENDER)) {
        ooa_frame* copy = rebuild_iamf(frame);
        float a[2][samples], b[2][samples], c[2][samples];
        render_iamf(frame, a);
        render_iamf(copy, b);
        CHECK(memcmp(a, b, sizeof(a)) == 0);
        api.frame_release(copy);
        /* The gain stays below 0 dB after the frame start: without it every later sample is louder. */
        s.element.iamf_gains = (ooa_array){NULL, 0, 0};
        CHECK(create_iamf(&s, &copy) == OOA_OK);
        render_iamf(copy, c);
        for (int n = 1; n < samples; ++n)
            if (pcm[0][n] != 0) CHECK(fabsf(c[0][n]) + fabsf(c[1][n]) > fabsf(a[0][n]) + fabsf(a[1][n]) + 1e-4f);
        api.frame_release(copy);
    }
    api.frame_release(frame);

    /* Malformed descriptions. */
    build_iamf(&s);
    s.polar.values[0].shape = s.polar.values[1].shape = s.polar.values[2].shape = OOA_IAMF_BEZIER;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT); /* Polar positions are never Bezier. */
    build_iamf(&s);
    s.polar.values[2].shape = OOA_IAMF_STEP;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT); /* One animation type per subblock. */
    build_iamf(&s);
    s.polar.values[1].end = 91;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.cartesian.values[0].control = 1.5;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.cartesian.values[0].control_sample = 10;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.cartesian.values[2].shape = 3;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.cartesian.values[2].reserved = 1;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.cartesian.coordinates = OOA_IAMF_MIX_GAIN;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.motions[1].iamf_position = NULL;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.motions[0].begin_fraction = (ooa_sample_fraction){1, 2};
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.motions[0].struct_size = (uint32_t)offsetof(ooa_motion, iamf_position);
    CHECK(create_iamf(&s, &frame) == OOA_ABI_MISMATCH);
    build_iamf(&s);
    s.subblocks[1].begin_sample = 4; /* A gap in the gain. */
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.subblocks[0].begin_sample = 3;
    s.subblocks[0].end_sample = 3; /* An empty subblock, and none at the frame start. */
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.subblocks[1].end_sample = 5; /* Ends before the frame does. */
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.subblocks[1].gain_db.start = NAN;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.track.reserved = 1;
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    build_iamf(&s);
    s.element.kind = OOA_ADM_DIRECT_SPEAKER; /* Only objects and beds take IAMF gains. */
    s.element.motions = (ooa_array){NULL, 0, 0};
    CHECK(create_iamf(&s, &frame) == OOA_INVALID_ARGUMENT);
    CHECK(!frame);
}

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
                v.distance_max, v.low_pass, v.high_pass, v.common_pack_id, v.speaker_labels, v.speaker_label_count,
                v.cartesian, 0, v.cartesian_position, v.gain_ramp, 0, v.ramp_begin_sample, v.ramp_end_sample,
                v.ramp_begin_fraction, v.ramp_end_fraction, v.ramp_first_gain, v.screen_edge_horizontal,
                v.screen_edge_vertical};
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
            motions[used].first_extent = update.first_extent;
            motions[used].last_extent = update.last_extent;
            motions[used].first_params = update.first_params; /* Borrowed from the source frame. */
            motions[used].last_params = update.last_params;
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

typedef struct {
    ooa_plane_desc planes[3];
    ooa_hoa_component components[3];
    ooa_iamf_gain_subblock subblock;
    ooa_iamf_gain_track track;
    ooa_element_desc element;
    ooa_frame_desc frame;
} hoa_scene;

/* First-order components W, Y and X of three signals, SN3D, under a -6 dB
   IAMF gain, in a frame of samples 2 to 5. */
static void build_hoa(hoa_scene* s) {
    memset(s, 0, sizeof(*s));
    const uint32_t orders[3] = {0, 1, 1};
    const int32_t degrees[3] = {0, -1, 1};
    for (int i = 0; i < 3; ++i) {
        s->planes[i] = (ooa_plane_desc){sizeof(ooa_plane_desc), ids[i], pcm[i], 1};
        s->components[i] = (ooa_hoa_component){sizeof(ooa_hoa_component), orders[i], degrees[i], 0};
    }
    s->subblock = (ooa_iamf_gain_subblock){sizeof(ooa_iamf_gain_subblock), 0, 0, 9, {OOA_IAMF_STEP, 0, -6, -6, 0, 0}};
    s->track = (ooa_iamf_gain_track){sizeof(ooa_iamf_gain_track), 0, {&s->subblock, 1, sizeof(ooa_iamf_gain_subblock)}};
    s->element = (ooa_element_desc)INIT(ooa_element_desc);
    s->element.kind = OOA_HOA;
    s->element.element_id = 200;
    s->element.signal_ids = ids;
    s->element.signal_count = 3;
    s->element.hoa_components = (ooa_array)ARRAY(s->components);
    s->element.hoa_normalization = OOA_HOA_SN3D;
    s->element.iamf_gains = (ooa_array){&s->track, 1, sizeof(ooa_iamf_gain_track)};
    s->frame = (ooa_frame_desc)INIT(ooa_frame_desc);
    s->frame.epoch = 3;
    s->frame.sample_rate = 48000;
    s->frame.sample_count = samples;
    s->frame.start_sample = 2;
    s->frame.planes = (ooa_array)ARRAY(s->planes);
    s->frame.elements = (ooa_array){&s->element, 1, sizeof(ooa_element_desc)};
}

/* An HOA element made with frame_create reads back with its signals,
   components, normalisation and gain; a copy made from the view alone is the
   same; shorter views and invalid descriptions are refused. */
static void test_hoa(void) {
    hoa_scene s;
    build_hoa(&s);
    ooa_frame* frame = NULL;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    ooa_element_view view = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK);
    CHECK(view.kind == OOA_HOA && view.element_id == 200 && view.signal_count == 3 && view.speakers.count == 0 &&
          view.hoa_normalization == OOA_HOA_SN3D && view.hoa_components.count == 3 && view.iamf_gains.count == 1);
    for (uint32_t i = 0; i < 3; ++i) {
        const ooa_hoa_component* c =
            (const ooa_hoa_component*)((const unsigned char*)view.hoa_components.data + i * view.hoa_components.stride);
        CHECK(view.signal_ids[i] == ids[i] && c->struct_size == sizeof(ooa_hoa_component) &&
              c->order == s.components[i].order && c->degree == s.components[i].degree);
    }
    /* A copy made from the view. */
    hoa_scene copy;
    build_hoa(&copy);
    copy.element.signal_ids = view.signal_ids;
    copy.element.hoa_components = view.hoa_components;
    copy.element.hoa_normalization = view.hoa_normalization;
    copy.element.iamf_gains = view.iamf_gains;
    ooa_frame* again = NULL;
    CHECK(api.frame_create(&copy.frame, &again) == OOA_OK && again);
    ooa_element_view copied = INIT(ooa_element_view);
    CHECK(api.frame_element(again, 0, &copied) == OOA_OK && copied.kind == OOA_HOA && copied.hoa_components.count == 3);
    api.frame_release(again);
    /* Rendered to stereo, the Y component alone tells the loudspeakers apart:
       left minus right is a positive multiple of its signal. */
    if (supported(OOA_CAP_SCENE_RENDER)) {
        float out[2][samples];
        render_iamf(frame, out);
        double ratio = 0;
        for (int n = 0; n < samples; ++n) {
            CHECK(isfinite(out[0][n]) && isfinite(out[1][n]));
            if (pcm[1][n] == 0) {
                CHECK(fabs(out[0][n] - out[1][n]) < 1e-6);
                continue;
            }
            const double r = (out[0][n] - out[1][n]) / pcm[1][n];
            CHECK(r > 0.1 && (ratio == 0 || fabs(r - ratio) < 1e-5));
            ratio = r;
        }
    }
    /* A view that ends before the components cannot describe the element. */
    ooa_element_view old = INIT(ooa_element_view);
    old.struct_size = (uint32_t)offsetof(ooa_element_view, hoa_components);
    CHECK(api.frame_element(frame, 0, &old) == OOA_ABI_MISMATCH);
    api.frame_release(frame);

    /* Refusals: a description without the HOA fields, components that do not
       match the signals, reserved fields, an unknown normalisation, |m| > n,
       a repeated harmonic, FuMa above order 3, and HOA fields on an object. */
    ooa_frame* refused = NULL;
    build_hoa(&s);
    s.element.struct_size = (uint32_t)offsetof(ooa_element_desc, hoa_components);
    CHECK(api.frame_create(&s.frame, &refused) == OOA_ABI_MISMATCH && !refused);
    build_hoa(&s);
    s.element.hoa_components.count = 2;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.components[1].reserved = 1;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.element.reserved_hoa = 1;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.element.hoa_normalization = OOA_HOA_FUMA + 1;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.components[1].degree = -2;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.components[2].degree = -1;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.element.hoa_normalization = OOA_HOA_FUMA;
    s.components[2].order = 4;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_hoa(&s);
    s.element.hoa_normalization = OOA_HOA_FUMA;
    CHECK(api.frame_create(&s.frame, &refused) == OOA_OK && refused);
    api.frame_release(refused);
    refused = NULL;
    iamf_scene object;
    build_iamf(&object);
    object.element.hoa_normalization = OOA_HOA_SN3D;
    CHECK(api.frame_create(&object.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
}

int main(int argc, char** argv) {
    CHECK(argc <= 2);
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 5, sizeof(api), &api) == OOA_OK);
    test_create_and_query();
    test_prefixes_and_refusals();
    test_cartesian();
    test_extent();
    test_channel_lock();
    test_divergence();
    test_zones();
    test_direct_gain_ramp();
    test_screens();
    test_diffuse();
    test_iamf_motion();
    test_iamf_motion_on_sample_clock_limits();
    test_hoa();
    test_decorrelation_overflow();
    test_decorrelation_tail_diagnostic();
    if (argc == 2 && supported(OOA_CAP_ADM_READ) && supported(OOA_CAP_SCENE_RENDER)) {
        test_rebuilt_adm(argv[1], "programmes.wav", OOA_STEREO, 2);
        test_rebuilt_adm(argv[1], "height-bed.wav", OOA_7_1_2_TOP_SIDE, 10);
        test_rebuilt_adm(argv[1], "cartesian.wav", OOA_5_1, 6);
        test_rebuilt_adm(argv[1], "extent.wav", OOA_7_1_4, 12);
        test_rebuilt_adm(argv[1], "channel-lock.wav", OOA_5_1, 6);
        test_rebuilt_adm(argv[1], "divergence.wav", OOA_7_1_4, 12);
        test_rebuilt_adm(argv[1], "zones.wav", OOA_5_1, 6);
        test_rebuilt_adm(argv[1], "parents.wav", OOA_STEREO, 2);
        test_rebuilt_adm(argv[1], "ds-gain.wav", OOA_5_1, 6);
        test_rebuilt_adm(argv[1], "screen.wav", OOA_5_1, 6);
        test_rebuilt_adm(argv[1], "selection.wav", OOA_5_1, 6);
    }
    return 0;
}
