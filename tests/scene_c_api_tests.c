// SPDX-License-Identifier: Apache-2.0
// Scene creation, metadata views, older structure prefixes and rendering
// of ADM, IAMF, HOA and physical objects through the C API.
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

static void test_scene_capabilities(void) {
    const uint32_t features[] = {OOA_CAP_SCENE_RENDER, OOA_CAP_SCENE_BINAURAL, OOA_CAP_DTS_UHD_OBJECTS};
    const uint32_t flags[] = {
        OOA_FRAME_GAIN_SMOOTHING, OOA_SCENE_CLONEABLE,
        OOA_FRAME_GAIN_SMOOTHING | OOA_SCENE_CLONEABLE,
#if OOA_ABI_MINOR >= 29
        OOA_FRAME_RESET_GAIN_HISTORY,
        OOA_FRAME_RESET_GAIN_HISTORY | OOA_FRAME_GAIN_SMOOTHING | OOA_SCENE_CLONEABLE,
#endif
#if OOA_ABI_MINOR >= 31
        OOA_FRAME_LAYOUT_MIXES,
        OOA_FRAME_LAYOUT_MIXES | OOA_FRAME_OUTPUT_GAINS | OOA_SCENE_CLONEABLE,
#endif
#if OOA_ABI_MINOR >= 32
        OOA_LAYOUT_MIX_SMOOTHING,
        OOA_LAYOUT_MIX_SMOOTHING | OOA_SCENE_CLONEABLE | OOA_FRAME_RESET_GAIN_HISTORY,
        OOA_LAYOUT_MIX_SMOOTHING | OOA_FRAME_LAYOUT_MIXES | OOA_FRAME_GAIN_SMOOTHING,
#endif
#if OOA_ABI_MINOR >= 33
        OOA_POINT_LAYOUT_MIXES,
        OOA_POINT_LAYOUT_MIXES | OOA_LAYOUT_MIX_SMOOTHING | OOA_SCENE_CLONEABLE,
        OOA_POINT_LAYOUT_MIXES | OOA_FRAME_LAYOUT_MIXES,
#endif
#if OOA_ABI_MINOR >= 97
        OOA_RENDER_CLONE_HEAD_POSES,
        OOA_RENDER_CLONE_HEAD_POSES | OOA_SCENE_CLONEABLE,
#endif
    };
    for (size_t i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
        const uint32_t available = (uint32_t)supported(features[i]);
        ooa_capability_query query = {sizeof(query), features[i], 0};
        ooa_capability_info info = INIT(ooa_capability_info);
        for (size_t j = 0; j < sizeof(flags) / sizeof(flags[0]); ++j) {
            query.required_flags = flags[j];
#if OOA_ABI_MINOR >= 97
            if ((flags[j] & OOA_RENDER_CLONE_HEAD_POSES) &&
                (api.abi_minor < 97 || features[i] != OOA_CAP_SCENE_BINAURAL)) {
                CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
                continue;
            }
#endif
#if OOA_ABI_MINOR >= 33
            if (api.abi_minor < 33 && (flags[j] & OOA_POINT_LAYOUT_MIXES)) {
                CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
                continue;
            }
#endif
#if OOA_ABI_MINOR >= 32
            if (api.abi_minor < 32 && (flags[j] & OOA_LAYOUT_MIX_SMOOTHING)) {
                CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
                continue;
            }
#endif
#if OOA_ABI_MINOR >= 31
            if ((flags[j] & OOA_FRAME_LAYOUT_MIXES) && (api.abi_minor < 31 || features[i] == OOA_CAP_DTS_UHD_OBJECTS)) {
                CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
                continue;
            }
#endif
#if OOA_ABI_MINOR >= 29
            if (api.abi_minor < 29 && (flags[j] & OOA_FRAME_RESET_GAIN_HISTORY)) {
                CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
                continue;
            }
#endif
            CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == available);
            query.required_flags |= OOA_SCENE_ADAPT_BED;
            if (features[i] == OOA_CAP_SCENE_RENDER) {
                CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == available);
            } else {
                CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
            }
        }
        /* ABI 1.34 uses this bit only in frame_create. */
        query.required_flags = UINT32_C(0x80000000);
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 54
        /* The NFC bit is scoped to frame and renderer creation. */
        query.required_flags = OOA_RENDER_HOA_NFC;
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
#endif
    }
    ooa_renderer* copy = (ooa_renderer*)1;
    CHECK(api.renderer_clone(NULL, 1, &copy) == OOA_INVALID_ARGUMENT && !copy);
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_OAMD_PROFILE;
    config.layout = OOA_STEREO;
    config.sample_rate = 48000;
    config.required_flags = OOA_SCENE_CLONEABLE;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.required_flags = OOA_SCENE_ADAPT_BED;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    if (supported(OOA_CAP_OAMD_RENDER)) {
        config.required_flags = 0;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
        copy = renderer;
        CHECK(api.renderer_clone(renderer, 1, &copy) == OOA_UNSUPPORTED && !copy);
        api.renderer_destroy(renderer);
    }
    config.layout = OOA_BINAURAL;
#if OOA_ABI_MINOR >= 97
    const ooa_capability_query native = {sizeof(native), OOA_CAP_OAMD_BINAURAL, OOA_RENDER_CLONE_HEAD_POSES};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&native, &info) == OOA_UNSUPPORTED);
    config.required_flags = OOA_RENDER_CLONE_HEAD_POSES;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
#endif
    config.profile = OOA_SCENE_PROFILE;
#if OOA_ABI_MINOR >= 97
    if (api.abi_minor < 97 || !supported(OOA_CAP_SCENE_BINAURAL))
        CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.layout = OOA_STEREO;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.layout = OOA_BINAURAL;
#endif
    config.required_flags = OOA_SCENE_ADAPT_BED | OOA_SCENE_CLONEABLE;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.layout = OOA_STEREO;
#if OOA_ABI_MINOR >= 33
    config.required_flags = OOA_POINT_LAYOUT_MIXES;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
#endif
#if OOA_ABI_MINOR >= 32
    config.required_flags = OOA_LAYOUT_MIX_SMOOTHING;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.required_flags = OOA_SCENE_ADAPT_BED | OOA_SCENE_CLONEABLE;
#endif
    if (supported(OOA_CAP_SCENE_RENDER)) {
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK && renderer);
        api.renderer_destroy(renderer);
    } else {
        CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    }
}

#if OOA_ABI_MINOR >= 29
static void test_reset_gain_history(ooa_frame_desc desc, ooa_element_desc element) {
    const uint32_t flags = OOA_FRAME_RESET_GAIN_HISTORY | OOA_FRAME_GAIN_SMOOTHING;
    const uint32_t prefix = offsetof(ooa_element_view, reset_gain_history);
    ooa_element_view view = INIT(ooa_element_view);
    ooa_frame* frame = NULL;
    desc.elements = (ooa_array){&element, 1, sizeof(element)};
    element.reset_gain_history = 1;
    if (api.abi_minor < 29) {
        desc.required_flags = flags;
        CHECK(api.frame_create(&desc, &frame) == OOA_UNSUPPORTED && !frame);
        return;
    }

    /* A 1.28 descriptor ends with the coefficient. Bytes past that
       prefix cannot request a reset, even with a larger stride. */
    element.struct_size = offsetof(ooa_element_desc, reset_gain_history);
    CHECK(api.frame_create(&desc, &frame) == OOA_OK && frame);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && !view.reset_gain_history);
    view.struct_size = prefix;
    view.reset_gain_history = UINT32_MAX;
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.written_size == prefix);
    CHECK(view.gain_smoothing == element.gain_smoothing && view.reset_gain_history == UINT32_MAX);
    api.frame_release(frame);

    element.struct_size = sizeof(element);
    CHECK(api.frame_create(&desc, &frame) == OOA_INVALID_ARGUMENT && !frame);
    desc.required_flags = OOA_FRAME_RESET_GAIN_HISTORY;
    CHECK(api.frame_create(&desc, &frame) == OOA_INVALID_ARGUMENT && !frame);
    desc.required_flags = flags;
    CHECK(api.frame_create(&desc, &frame) == OOA_OK && frame);
    element.reset_gain_history = 0; /* The frame owns the reset request. */
    for (uint32_t n = prefix; n < prefix + sizeof(view.reset_gain_history); ++n) {
        view.struct_size = n;
        CHECK(api.frame_element(frame, 0, &view) == OOA_ABI_MISMATCH && view.reset_gain_history == UINT32_MAX);
    }
    view.struct_size = prefix + sizeof(view.reset_gain_history);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.written_size == view.struct_size);
    CHECK(view.reset_gain_history == 1 && view.gain_smoothing == element.gain_smoothing);
    api.frame_release(frame);

    element.reset_gain_history = 2;
    CHECK(api.frame_create(&desc, &frame) == OOA_INVALID_ARGUMENT && !frame);
    element.reset_gain_history = 1;
    element.gain_smoothing = 0;
    CHECK(api.frame_create(&desc, &frame) == OOA_INVALID_ARGUMENT && !frame);
    ooa_motion polar = INIT(ooa_motion);
    polar.kind = OOA_ADM_POLAR;
    polar.begin_sample = polar.end_sample = desc.start_sample;
    polar.first = polar.last = (ooa_endpoint){{30, 0, 1}, 1};
    element.motions = (ooa_array){&polar, 1, sizeof(polar)};
    element.reset_gain_history = 0;
    CHECK(api.frame_create(&desc, &frame) == OOA_OK && frame);
    api.frame_release(frame);
    element.reset_gain_history = 1;
    element.gain_smoothing = 0.75;
    CHECK(api.frame_create(&desc, &frame) == OOA_INVALID_ARGUMENT && !frame);
}
#endif

static void test_gain_smoothing(void) {
    /* A descriptor ending before the coefficient still gives immediate
       gain changes, even with nonzero bytes after the old prefix. */
    const ooa_plane_desc plane = {sizeof(plane), ids[0], pcm[0], 1};
    const ooa_endpoint left = {{-0.5, 0.8660254037844386, 0}, 1};
    ooa_motion motions[2] = {INIT(ooa_motion), INIT(ooa_motion)};
    motions[0].kind = OOA_PHYSICAL_LINEAR;
    motions[0].first = motions[0].last = left;
    ooa_element_desc element = INIT(ooa_element_desc);
    element.struct_size = (uint32_t)offsetof(ooa_element_desc, gain_smoothing);
    element.kind = OOA_OBJECT;
    element.element_id = 77;
    element.signal_ids = ids;
    element.signal_count = 1;
    element.motions = (ooa_array){motions, 1, sizeof(ooa_motion)};
    element.gain_smoothing = 0.75;
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.sample_rate = 48000;
    desc.sample_count = samples;
    desc.planes = (ooa_array){&plane, 1, sizeof(plane)};
    desc.elements = (ooa_array){&element, 1, element.struct_size};
    ooa_frame* first = NULL;
    ooa_frame* second = NULL;
    CHECK(api.frame_create(&desc, &first) == OOA_OK);
    ooa_element_view view = INIT(ooa_element_view);
    CHECK(api.frame_element(first, 0, &view) == OOA_OK && view.gain_smoothing == 0);
    const uint32_t prefix = (uint32_t)offsetof(ooa_element_view, gain_smoothing);
    const uint32_t coefficient_end = prefix + sizeof(view.gain_smoothing);
    ooa_element_view old = {.struct_size = prefix, .gain_smoothing = -1};
    CHECK(api.frame_element(first, 0, &old) == OOA_OK && old.written_size == prefix &&
          old.required_size == view.required_size && old.gain_smoothing == -1);
    if (api.abi_minor == OOA_ABI_MINOR) CHECK(view.required_size == sizeof(view));

    /* Same identity, now at the right speaker, with target amplitudes
       1, 1/2, 0, 0. Smoothing acts on each speaker gain before the PCM. */
    element.struct_size = desc.elements.stride = sizeof(element);
    motions[0].begin_sample = desc.start_sample = samples;
    motions[0].end_sample = samples + 2;
    motions[0].first = motions[0].last = (ooa_endpoint){{0.5, 0.8660254037844386, 0}, 1};
    motions[0].last.gain = 0;
    CHECK(api.frame_create(&desc, &second) == OOA_INVALID_ARGUMENT && !second);
    desc.required_flags = OOA_FRAME_GAIN_SMOOTHING;
#if OOA_ABI_MINOR >= 29
    test_reset_gain_history(desc, element);
#endif
    CHECK(api.frame_create(&desc, &second) == OOA_OK);
    element.gain_smoothing = 0;
    CHECK(api.frame_element(second, 0, &view) == OOA_OK && view.gain_smoothing == 0.75);
    CHECK(view.written_size == (view.required_size < sizeof(view) ? view.required_size : sizeof(view)));
    CHECK(api.frame_element(second, 0, &old) == OOA_ABI_MISMATCH);
    old.struct_size = coefficient_end - 1;
    CHECK(api.frame_element(second, 0, &old) == OOA_ABI_MISMATCH && old.gain_smoothing == -1);

#if OOA_ABI_MINOR >= 135
    if (api.abi_minor >= 135) {
        ooa_render_config target = INIT(ooa_render_config);
        target.sample_rate = desc.sample_rate;
        target.layout = OOA_STEREO;
        ooa_frame_render_query q = {sizeof(q), OOA_TRY_PROCESS, &target, NULL};
        ooa_frame_render_info a = INIT(ooa_frame_render_info);
        CHECK(api.query_frame_render(first, &q, &a) == OOA_OK);
        if (supported(OOA_CAP_SCENE_RENDER)) {
            CHECK(a.support == OOA_SUPPORT_YES && a.status == OOA_OK && a.channel_count == 2);
            target.epoch = 1;
            CHECK(api.query_frame_render(first, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_NO &&
                  a.status == OOA_INVALID_ARGUMENT && !a.channel_count);
            target.epoch = 0;
        } else {
            CHECK(a.support == OOA_SUPPORT_NO && a.status == OOA_UNSUPPORTED);
        }
        q.mode = OOA_TRY_PREPARE;
        a.struct_size = offsetof(ooa_frame_render_info, detail) - 1;
        a.stage = UINT32_MAX;
        CHECK(api.query_frame_render(first, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_NO &&
              a.status == OOA_UNSUPPORTED && a.stage == UINT32_MAX &&
              a.written_size == offsetof(ooa_frame_render_info, stage));
        q.struct_size = offsetof(ooa_frame_render_query, render) + sizeof(q.render) - 1;
        CHECK(api.query_frame_render(first, &q, &a) == OOA_ABI_MISMATCH);
    }
#endif

    if (supported(OOA_CAP_SCENE_RENDER)) {
        ooa_render_config config = INIT(ooa_render_config);
        config.profile = OOA_SCENE_PROFILE;
        config.sample_rate = desc.sample_rate;
        config.layout = OOA_STEREO;
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
        float out[2][samples];
        float* planes[] = {out[0], out[1]};
        ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, first, &buffer, &result) == OOA_OK);
        api.frame_release(first); /* The renderer owns the preceding speaker gains. */
        buffer.frame_capacity = samples - 1;
        CHECK(api.renderer_process(renderer, second, &buffer, &result) == OOA_BUFFER_TOO_SMALL &&
              result.required_frames == samples && result.committed_frames == 0);
        buffer.frame_capacity = samples;
        CHECK(api.renderer_process(renderer, second, &buffer, &result) == OOA_OK && result.output_frames == samples);
        const double gains[2][samples] = {{0.75, 0.5625, 0.421875, 0.31640625},
                                          {0.25, 0.3125, 0.234375, 0.17578125}};
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < samples; ++n)
                CHECK(fabs(out[c][n] - pcm[0][n] * gains[c][n]) < 1e-6);

        /* The target is now silent. Both output planes depend entirely on
           the gain history at the end of the second frame. */
        const uint64_t epoch = UINT64_C(0x100000003);
        ooa_renderer* copy = NULL;
        CHECK(api.renderer_clone(renderer, epoch, NULL) == OOA_INVALID_ARGUMENT);
        CHECK(api.renderer_clone(renderer, epoch, &copy) == OOA_OK && copy && copy != renderer);
        ooa_frame_desc next = desc;
        element.gain_smoothing = 0.75;
        next.start_sample += samples;
        ooa_frame* frame = NULL;
        CHECK(api.frame_create(&next, &frame) == OOA_OK);
        CHECK(api.renderer_process(copy, frame, &buffer, &result) == OOA_INVALID_ARGUMENT && !result.committed_frames);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.epoch == desc.epoch);
        api.frame_release(frame);
        float expected[2][samples];
        memcpy(expected, out, sizeof(expected));
        CHECK(expected[0][0] > 0 && expected[1][0] > 0);

        /* The zero target began one block ago. Its decay continues
           across both the shorter blocks and the return to full size. */
        double history[] = {gains[0][samples - 1] * pow(0.75, samples),
                            gains[1][samples - 1] * pow(0.75, samples)};
        ooa_frame_desc resized = next;
        const uint32_t lengths[] = {1, 1, samples};
        for (size_t i = 0; i < sizeof(lengths) / sizeof(*lengths); ++i) {
            resized.start_sample += resized.sample_count;
            resized.sample_count = lengths[i];
            CHECK(api.frame_create(&resized, &frame) == OOA_OK);
            for (int c = 0; c < 2; ++c)
                for (int n = 0; n < samples; ++n) out[c][n] = -2;
            CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK &&
                  result.start_sample == resized.start_sample && result.output_frames == lengths[i]);
            api.frame_release(frame);
            for (int c = 0; c < 2; ++c) {
                for (uint32_t n = 0; n < lengths[i]; ++n) {
                    history[c] *= 0.75;
                    CHECK(fabs(out[c][n] - pcm[0][n] * history[c]) < 1e-6);
                }
                for (uint32_t n = lengths[i]; n < samples; ++n) CHECK(out[c][n] == -2);
            }
        }

        /* Starting at the second frame after reset gives zero prior gains. */
        CHECK(api.renderer_reset(renderer, desc.epoch) == OOA_OK);
        CHECK(api.renderer_process(renderer, second, &buffer, &result) == OOA_OK);
        for (int n = 0; n < samples; ++n)
            CHECK(fabs(out[0][n]) < 1e-6 && fabs(out[1][n] - pcm[0][n] * gains[1][n]) < 1e-6);
        api.renderer_destroy(renderer);

        next.epoch = epoch;
        ++next.start_sample;
        CHECK(api.frame_create(&next, &frame) == OOA_OK);
        CHECK(api.renderer_process(copy, frame, &buffer, &result) == OOA_INVALID_STATE && !result.committed_frames);
        api.frame_release(frame);
        --next.start_sample;
        CHECK(api.frame_create(&next, &frame) == OOA_OK);
        CHECK(api.renderer_process(copy, frame, &buffer, &result) == OOA_OK && result.epoch == epoch &&
              result.start_sample == next.start_sample && result.output_frames == samples);
        CHECK(memcmp(out, expected, sizeof(out)) == 0);
        api.frame_release(frame);
        CHECK(api.renderer_drain(copy, &result) == OOA_END && result.epoch == epoch);
        ooa_renderer* ended = copy;
        CHECK(api.renderer_clone(copy, 9, &ended) == OOA_INVALID_STATE && !ended);
        api.renderer_destroy(copy);
    } else {
        api.frame_release(first);
    }
    api.frame_release(second);

    ooa_frame* refused = NULL;
    const double invalid[] = {-0.5, 1.0, INFINITY, NAN};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        element.gain_smoothing = invalid[i];
        CHECK(api.frame_create(&desc, &refused) == OOA_INVALID_ARGUMENT && !refused);
    }
    element.gain_smoothing = 0.5;
    motions[1].kind = OOA_ADM_POLAR;
    motions[1].begin_sample = motions[1].end_sample = samples + 2;
    motions[1].first = motions[1].last = (ooa_endpoint){{30, 0, 1}, 1};
    element.motions.count = 2;
    CHECK(api.frame_create(&desc, &refused) == OOA_INVALID_ARGUMENT && !refused);
    element.kind = OOA_DIRECT_SPEAKERS;
    element.motions.count = 0;
    const ooa_speaker speaker = {sizeof(speaker), OOA_FRONT_LEFT};
    element.speakers = (ooa_array){&speaker, 1, sizeof(speaker)};
    CHECK(api.frame_create(&desc, &refused) == OOA_INVALID_ARGUMENT && !refused);
}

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

/* The two ADM feeds and moving point share a custom array. Reverse left
   and right, with 62 other full-band speakers above the horizontal plane. */
static void test_custom_array(const ooa_frame* frame) {
    enum { channels = 64 };
    ooa_speaker speakers[channels];
    float data[channels * samples];
    float* planes[channels];
    uint32_t strides[channels];
    for (unsigned i = 0; i < channels; ++i) {
        speakers[i] = (ooa_speaker){sizeof(ooa_speaker), OOA_CUSTOM, 99 - i, 1, i * 5. - 180., 35, 1};
        planes[i] = data + i;
        strides[i] = channels;
    }
    speakers[0].azimuth = -30;
    speakers[channels - 1].azimuth = 30;
    speakers[0].elevation = speakers[channels - 1].elevation = 0;
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.layout = OOA_LAYOUT_CUSTOM;
    config.speakers = (ooa_array)ARRAY(speakers);
    config.required_flags = OOA_SCENE_ADAPT_BED;
    config.epoch = 3;
    config.sample_rate = 48000;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    memset(speakers, 0, sizeof(speakers));
    ooa_speaker_view last = INIT(ooa_speaker_view);
    CHECK(api.renderer_speaker(renderer, channels - 1, &last) == OOA_OK &&
          last.speaker.custom_id == 36 && last.speaker.azimuth == 30);
    const ooa_audio_buffer buffer = {sizeof(buffer), channels, samples, planes, strides};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK &&
          result.output_frames == samples && !result.delay_samples && !result.native_profile_known);
    const double phase[samples] = {.3, .7, 1, 1};
    for (int i = 0; i < samples; ++i) {
        const float* row = data + i * channels;
        CHECK(fabs(row[0] - (pcm[1][i] + phase[i] * pcm[2][i])) < 1e-6);
        CHECK(fabs(row[channels - 1] - (.5 * pcm[0][i] + (1 - phase[i]) * pcm[2][i])) < 1e-6);
        for (int c = 1; c < channels - 1; ++c) CHECK(row[c] == 0);
    }
    api.renderer_destroy(renderer);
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
        if (api.abi_minor >= 135) test_custom_array(frame);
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

static void test_output_gains(void) {
    const char* labels[] = {"private:unmapped", "M+030"};
    scene s;
    build(&s, labels);
    struct extended_level { ooa_output_gain level; uint64_t extra; };
    struct extended_level levels[] = {{{sizeof(ooa_output_gain), 1, 0.0}, 0},
                                      {{sizeof(struct extended_level), 3, 0.25}, 9}};
    s.frame.output_gains = (ooa_array)ARRAY(levels);
    ooa_frame* frame;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = OOA_FRAME_OUTPUT_GAINS;
    s.frame.struct_size = sizeof(s.frame) - 1;
    CHECK(create(&s, &frame) == OOA_ABI_MISMATCH && !frame);
    s.frame.struct_size = sizeof(s.frame);
    levels[1].level.struct_size = sizeof(ooa_output_gain) - 1;
    CHECK(create(&s, &frame) == OOA_ABI_MISMATCH && !frame);
    levels[1].level.struct_size = sizeof(struct extended_level);
    CHECK(create(&s, &frame) == OOA_OK);
    levels[1].level.gain = 99;
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.output_gains.count == 2);
    const ooa_output_gain* second = (const ooa_output_gain*)((const uint8_t*)info.output_gains.data +
                                                            info.output_gains.stride);
    CHECK(second->full_band_channels == 3 && second->gain == 0.25);

    /* Repeat the mix through the copied table, with stereo between thresholds. */
    if (supported(OOA_CAP_SCENE_RENDER)) {
        float dry[2][samples], scaled[2][samples];
        s.frame.output_gains = info.output_gains;
        CHECK(render_stereo(&s, scaled) == OOA_OK);
        s.frame.struct_size = (uint32_t)offsetof(ooa_frame_desc, output_gains);
        s.frame.required_flags = 0;
        CHECK(render_stereo(&s, dry) == OOA_OK);
        CHECK(dry[0][0] != 0);
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned i = 0; i < samples; ++i) CHECK(scaled[c][i] == dry[c][i] * 0.25f);
    }
    api.frame_release(frame);
    s.frame.struct_size = sizeof(s.frame);
    s.frame.required_flags = OOA_FRAME_OUTPUT_GAINS;
    s.frame.output_gains = (ooa_array)ARRAY(levels);
    const double invalid[] = {-1, INFINITY, NAN};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        levels[1].level.gain = invalid[i];
        CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT && !frame);
    }
    levels[1].level.gain = 0;
    levels[1].level.full_band_channels = 1;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT && !frame);
    levels[0].level.full_band_channels = 0;
    CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT && !frame);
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
#if OOA_ABI_MINOR >= 57
    s.right.x_min = (ooa_adm_optional_double){1, 0};
    s.right.z_max = (ooa_adm_optional_double){1, .5};
    s.frame.required_flags = OOA_FRAME_ADM_CARTESIAN_DIRECT;
    if (api.abi_minor >= 57) {
        CHECK(create(&s, &frame) == OOA_OK && frame);
        old.struct_size = (uint32_t)offsetof(ooa_adm_direct_speaker_view, x_min);
        CHECK(api.adm_direct_speaker(frame, 1, &old) == OOA_ABI_MISMATCH);
        CHECK(api.adm_direct_speaker(frame, 1, &direct) == OOA_OK);
        CHECK(direct.x_min.present && direct.x_min.value == 0 && !direct.x_max.present &&
              !direct.z_min.present && direct.z_max.present && direct.z_max.value == .5);
        api.frame_release(frame);
        s.frame.required_flags = 0;
        CHECK(create(&s, &frame) == OOA_INVALID_ARGUMENT && !frame);
        build_cartesian(&s, labels);
        s.right.struct_size = offsetof(ooa_adm_direct_speaker_desc, cartesian_position);
        CHECK(create(&s, &frame) == OOA_ABI_MISMATCH && !frame);
        s.right.struct_size = offsetof(ooa_adm_direct_speaker_desc, ramp_first_gain);
        s.right.gain_ramp = 1;
        CHECK(create(&s, &frame) == OOA_ABI_MISMATCH && !frame);
    } else {
        CHECK(create(&s, &frame) == OOA_UNSUPPORTED && !frame);
    }
    build_cartesian(&s, labels);
#endif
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

/* A pending tail remains live after a size query. Drain the source first
   and compare both channels of the independent copy in its own epoch. */
static void drain_with_copy(ooa_renderer* renderer, const ooa_audio_buffer* buffer, ooa_render_result* result) {
    const uint64_t epoch = result->epoch + 1;
    ooa_renderer* copy = NULL;
    CHECK(api.renderer_clone(renderer, epoch, &copy) == OOA_OK && copy);
    CHECK(api.renderer_drain_audio(renderer, buffer, result) == OOA_OK);
    const uint32_t count = buffer->frame_capacity;
    float* pcm_copy = malloc(2 * sizeof(float) * count);
    CHECK(pcm_copy);
    float* planes[] = {pcm_copy, pcm_copy + count};
    const ooa_audio_buffer output = {sizeof(output), 2, count, planes, NULL};
    ooa_render_result replay = INIT(ooa_render_result);
    CHECK(api.renderer_drain_audio(copy, &output, &replay) == OOA_OK && replay.filter_tail && replay.epoch == epoch &&
          replay.start_sample == result->start_sample && replay.delay_samples == result->delay_samples &&
          replay.output_frames == count && result->output_frames == count);
    for (int c = 0; c < 2; ++c) CHECK(memcmp(planes[c], buffer->planes[c], sizeof(float) * count) == 0);
    free(pcm_copy);
    api.renderer_destroy(copy);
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
        config.required_flags = OOA_SCENE_CLONEABLE;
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
        drain_with_copy(renderer, &whole, &drained);
        CHECK(drained.filter_tail == 1 && drained.start_sample == 6 && drained.delay_samples == 255);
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
    ooa_renderer* copy = renderer;
    CHECK(api.renderer_clone(renderer, 4, &copy) == OOA_INVALID_STATE && !copy);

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

#if OOA_ABI_MINOR >= 31
/* The replacement bus lists R before L. Its second interval carries
   no terms, so it silences both outputs for the last two samples. */
static void test_layout_mixes(void) {
    hoa_scene s;
    build_hoa(&s);
    s.element.iamf_gains = (ooa_array){0};
    /* Signal 13 is a raw input used only by the matrix, outside the W element. */
    s.element.signal_count = s.element.hoa_components.count = 1;
    ooa_speaker bus[] = {{.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_RIGHT},
                         {.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_LEFT}};
    struct extended_term { ooa_mix_term term; uint64_t extra; };
    struct extended_term terms[] = {{{sizeof(ooa_mix_term), 0, ids[0], -0.5}, 9},
                                    {{sizeof(struct extended_term), 1, ids[2], 1.0}, 7}};
    ooa_layout_mix mixes[] = {
        {sizeof(ooa_layout_mix), 0, 2, 1, 0, ARRAY(bus), ARRAY(terms)},
        {sizeof(ooa_layout_mix), 2, samples, 0, 1, ARRAY(bus), {0}}
    };
    s.element.layout_mixes = (ooa_array)ARRAY(mixes);
    s.frame.required_flags = OOA_FRAME_LAYOUT_MIXES;
    ooa_frame* frame = NULL;
    if (api.abi_minor < 31) {
        CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
        return;
    }
#if OOA_ABI_MINOR >= 117
    if (api.abi_minor >= 117) {
        const double attenuated = 0.25;
        s.frame.required_flags |= OOA_FRAME_HOA_COMPONENT_GAIN;
        s.element.hoa_component_gains = &attenuated;
        CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
        s.frame.required_flags = OOA_FRAME_LAYOUT_MIXES;
        s.element.hoa_component_gains = NULL;
    }
#endif

    /* Fields outside an older descriptor are ignored even with a larger stride. */
    s.element.struct_size = offsetof(ooa_element_desc, layout_mixes);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    ooa_element_view v = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK && !v.layout_mixes.count);
    v.struct_size = offsetof(ooa_element_view, layout_mixes);
    v.layout_mixes.count = UINT32_MAX;
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK && v.written_size == v.struct_size);
    CHECK(v.layout_mixes.count == UINT32_MAX);
    api.frame_release(frame);

    s.element.struct_size = sizeof(s.element);
    s.frame.required_flags = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = OOA_FRAME_LAYOUT_MIXES;
    mixes[0].struct_size--;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    mixes[0].struct_size++;
    terms[0].term.struct_size--;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    terms[0].term.struct_size++;
    mixes[1].fallback = 2;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    mixes[1].fallback = 1;
    terms[1].term.signal_id = 999;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    terms[1].term.signal_id = ids[2];
    ooa_element_desc pair[] = {s.element, s.element};
    pair[1].struct_size = offsetof(ooa_element_desc, layout_mixes);
    pair[1].element_id++;
    pair[1].signal_ids = ids + 1;
    s.frame.elements = (ooa_array)ARRAY(pair);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    ooa_element_view plain = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 1, &plain) == OOA_OK && !plain.layout_mixes.count);
    terms[0].term.gain = 17;
    bus[0].role = OOA_CENTRE;
    mixes[0].end = 1;
    for (; v.struct_size < offsetof(ooa_element_view, layout_mixes) + sizeof(v.layout_mixes); ++v.struct_size)
        CHECK(api.frame_element(frame, 0, &v) == OOA_ABI_MISMATCH && v.layout_mixes.count == UINT32_MAX);
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK && v.layout_mixes.count == 2 && v.layout_mixes.data);
    const ooa_layout_mix* first = v.layout_mixes.data;
    const ooa_layout_mix* last = (const ooa_layout_mix*)((const uint8_t*)first + v.layout_mixes.stride);
    CHECK(first->begin == 0 && first->end == 2 && first->extend && !first->fallback);
    CHECK(first->terms.count == 2 && first->speakers.count == 2);
    CHECK(((const ooa_speaker*)first->speakers.data)->role == OOA_FRONT_RIGHT);
    CHECK(((const ooa_mix_term*)first->terms.data)->gain == -0.5);
    CHECK(last->begin == 2 && last->end == samples && !last->extend && last->fallback && !last->terms.count);

    /* Rebuild with the borrowed arrays, then release their owner before rendering. */
    s.frame.elements = (ooa_array){&s.element, 1, sizeof(s.element)};
    s.element.layout_mixes = v.layout_mixes;
    ooa_frame* copy = NULL;
    CHECK(api.frame_create(&s.frame, &copy) == OOA_OK && copy);
    api.frame_release(frame);
    if (supported(OOA_CAP_SCENE_RENDER)) {
        float out[2][samples];
        render_iamf(copy, out);
        for (int i = 0; i < samples; ++i) {
            CHECK(out[0][i] == (i < 2 ? pcm[2][i] : 0));
            CHECK(out[1][i] == (i < 2 ? -0.5f * pcm[0][i] : 0));
        }
    }
    api.frame_release(copy);
}
#endif

#if OOA_ABI_MINOR >= 32
/* A signed term follows the left speaker even when the bus order changes.
   A zero-lambda frame seeds the filter, and the last frame omits the term. */
static void test_layout_mix_smoothing(uint32_t kind) {
    hoa_scene s;
    build_hoa(&s);
    s.element.iamf_gains = (ooa_array){0};
    s.element.kind = kind;
    s.element.signal_count = 1;
    const ooa_speaker left = {sizeof(left), OOA_FRONT_LEFT}, right = {sizeof(right), OOA_FRONT_RIGHT};
    if (kind == OOA_DIRECT_SPEAKERS) {
        s.element.speakers = (ooa_array){&left, 1, sizeof(left)};
        s.element.hoa_components = (ooa_array){0};
        s.element.hoa_normalization = 0;
    } else s.element.hoa_components.count = 1;
    ooa_speaker bus[] = {left, right};
    ooa_mix_term term = {sizeof(term), 0, ids[1], 1};
    ooa_layout_mix mix = {sizeof(mix), 0, samples, 0, 0, ARRAY(bus), {&term, 1, sizeof(term)}};
    s.element.layout_mixes = (ooa_array){&mix, 1, sizeof(mix)};
    s.element.gain_smoothing = 0.5;
    const uint32_t flags = OOA_FRAME_LAYOUT_MIXES | OOA_FRAME_GAIN_SMOOTHING;
    ooa_frame* frame = NULL;
    s.frame.required_flags = flags | OOA_LAYOUT_MIX_SMOOTHING;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
    if (api.abi_minor < 32) {
        s.frame.required_flags = flags;
        CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
        return;
    }
    s.frame.required_flags = OOA_FRAME_GAIN_SMOOTHING;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = OOA_FRAME_LAYOUT_MIXES;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = flags;
    s.element.layout_mixes.count = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.element.layout_mixes.count = 1;
    s.element.reset_gain_history = 1;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags |= OOA_FRAME_RESET_GAIN_HISTORY;
    s.element.gain_smoothing = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);

    ooa_renderer* renderer = NULL;
    if (supported(OOA_CAP_SCENE_RENDER)) {
        const ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE,
            .sample_rate = s.frame.sample_rate, .epoch = s.frame.epoch, .layout = OOA_STEREO};
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
    }
    double history = 0;
    for (unsigned f = 0; f < 4; ++f) {
        if (f == 1) {
            bus[0] = right;
            bus[1] = left;
            term.output = 1;
            term.gain = -1;
        }
        if (f == 3) mix.terms.count = 0;
        s.element.gain_smoothing = f ? 0.5 : 0;
        s.element.reset_gain_history = f == 2;
        s.frame.required_flags = flags | (f == 2 ? OOA_FRAME_RESET_GAIN_HISTORY : 0);
        CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
        ooa_element_view v = INIT(ooa_element_view);
        CHECK(api.frame_element(frame, 0, &v) == OOA_OK && v.kind == kind && v.layout_mixes.count == 1);
        CHECK(v.gain_smoothing == s.element.gain_smoothing && v.reset_gain_history == (f == 2));
        if (renderer) {
            float out[2][samples];
            float* planes[2] = {out[0], out[1]};
            const ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
            ooa_render_result result = INIT(ooa_render_result);
            CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.output_frames == samples);
            if (f == 2) history = 0;
            for (unsigned i = 0; i < samples; ++i) {
                history = f ? 0.5 * (history + (f == 3 ? 0 : -1)) : 1;
                CHECK(out[0][i] == history * pcm[1][i] && out[1][i] == 0);
            }
        }
        api.frame_release(frame);
        s.frame.start_sample += samples;
    }
    if (renderer) api.renderer_destroy(renderer);
}
#endif

#if OOA_ABI_MINOR >= 33
/* Pan left at 1/4 gain, replace the two middle samples with a signed
   right feed and then return to panning, keeping one continuous filter. */
static void test_point_layout_mix(void) {
    iamf_scene s;
    build_iamf(&s);
    const ooa_plane_desc planes[] = {s.plane, {sizeof(ooa_plane_desc), ids[1], pcm[1], 1}};
    s.frame.planes = (ooa_array)ARRAY(planes);
    const ooa_speaker bus[] = {{sizeof(ooa_speaker), OOA_FRONT_LEFT}, {sizeof(ooa_speaker), OOA_FRONT_RIGHT}};
    ooa_mix_term term = {sizeof(term), 1, ids[0], -1};
    const ooa_layout_mix mix = {sizeof(mix), 1, 3, 0, 0, ARRAY(bus), {&term, 1, sizeof(term)}};
    s.element.layout_mixes = (ooa_array){&mix, 1, sizeof(mix)};
    const ooa_array gains = s.element.iamf_gains;
    s.element.iamf_gains = (ooa_array){0};
    s.frame.required_flags = OOA_FRAME_LAYOUT_MIXES;
    ooa_frame* frame = NULL;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame); /* IAMF motion. */
    ooa_motion hold = INIT(ooa_motion);
    hold.kind = OOA_PHYSICAL_LINEAR;
    hold.begin_sample = hold.end_sample = s.frame.start_sample;
    hold.first = hold.last = (ooa_endpoint){{-0.5, 0.8660254037844386, 0}, 0.25};
    s.element.motions = (ooa_array){&hold, 1, sizeof(hold)};
    if (api.abi_minor < 33) {
        CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
        return;
    }
    s.element.iamf_gains = gains;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.element.iamf_gains = (ooa_array){0};
    term.signal_id = ids[1]; /* Available in the frame, owned by a different signal. */
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    term.signal_id = ids[0];
    s.frame.required_flags = OOA_POINT_LAYOUT_MIXES | OOA_FRAME_LAYOUT_MIXES;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
    s.frame.required_flags = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = OOA_FRAME_LAYOUT_MIXES | OOA_FRAME_GAIN_SMOOTHING;
    s.element.gain_smoothing = 0.5;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    ooa_element_view v = {.struct_size = offsetof(ooa_element_view, layout_mixes)};
    CHECK(api.frame_element(frame, 0, &v) == OOA_ABI_MISMATCH);
    v.struct_size = sizeof(v);
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK && v.kind == OOA_OBJECT);
    CHECK(v.gain_smoothing == 0.5 && v.layout_mixes.count == 1);
    if (supported(OOA_CAP_SCENE_RENDER)) {
        float out[2][samples];
        render_iamf(frame, out);
        const double expected[2][samples] = {{0.125, 0.0625, 0.03125, 0.140625},
                                             {0, -0.5, -0.75, -0.375}};
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < samples; ++i)
                CHECK(fabs(out[c][i] - pcm[0][i] * expected[c][i]) < 1e-7);
    }
    api.frame_release(frame);
}
#endif

#if OOA_ABI_MINOR >= 34
static void test_point_controls(void) {
    iamf_scene s;
    build_iamf(&s);
    ooa_point_controls controls = INIT(ooa_point_controls);
    s.element.point_controls = &controls;
    s.frame.required_flags = OOA_FRAME_POINT_CONTROLS;
    ooa_frame* frame = NULL;
    if (api.abi_minor < 34) {
        CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
        return;
    }
    const ooa_array gains = s.element.iamf_gains;
    s.element.iamf_gains = (ooa_array){0};
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame); /* IAMF motion. */
    ooa_motion hold = INIT(ooa_motion);
    hold.kind = OOA_PHYSICAL_LINEAR;
    hold.begin_sample = hold.end_sample = s.frame.start_sample;
    hold.first = hold.last = (ooa_endpoint){{-0.10452846326765347, 0.9945218953682733, 0}, 1};
    s.element.motions = (ooa_array){&hold, 1, sizeof(hold)};
    s.element.iamf_gains = gains;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.element.iamf_gains = (ooa_array){0};
    s.frame.required_flags = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);

    /* An old descriptor has no controls even if a larger stride follows it. */
    s.element.struct_size = offsetof(ooa_element_desc, point_controls);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    ooa_element_view view = {.struct_size = offsetof(ooa_element_view, point_controls), .point_controls = &controls};
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.written_size == view.struct_size);
    CHECK(view.point_controls == &controls);
    api.frame_release(frame);
    s.element.struct_size = sizeof(s.element);
    s.frame.required_flags = OOA_FRAME_POINT_CONTROLS;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    for (; view.struct_size < offsetof(ooa_element_view, point_controls) + sizeof(view.point_controls); ++view.struct_size)
        CHECK(api.frame_element(frame, 0, &view) == OOA_ABI_MISMATCH && view.point_controls == &controls);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.point_controls);
    CHECK(!view.point_controls->spreads.count && !view.point_controls->excluded.count);
    api.frame_release(frame);

    struct extended_spread { ooa_point_spread interval; uint64_t extra; };
    struct extended_spread spans[] = {{{sizeof(ooa_point_spread), 0, 1, 18, 24}, 1},
                                      {{sizeof(struct extended_spread), 2, samples, 360, 180}, 2}};
    ooa_speaker centre = {sizeof(centre), OOA_CENTRE, 0, 1, 0, 0, 1};
    controls.snap_angle = 72;
    controls.excluded = (ooa_array){&centre, 1, sizeof(centre)};
    controls.spreads = (ooa_array)ARRAY(spans);
    controls.struct_size--;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    controls.struct_size++;
    spans[0].interval.struct_size--;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    spans[0].interval.struct_size++;
    controls.arc_cap = 2;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    controls.arc_cap = 1;
    spans[1].interval.begin = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    spans[1].interval.begin = 2;
    centre.role = OOA_LFE;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    centre.role = OOA_CENTRE;

    const ooa_speaker bus[] = {{sizeof(ooa_speaker), OOA_FRONT_LEFT}, {sizeof(ooa_speaker), OOA_FRONT_RIGHT}};
    const ooa_mix_term term = {sizeof(term), 1, ids[0], -0.5};
    const ooa_layout_mix mix = {sizeof(mix), 2, samples, 0, 0, ARRAY(bus), {&term, 1, sizeof(term)}};
    s.element.layout_mixes = (ooa_array){&mix, 1, sizeof(mix)};
    s.frame.required_flags |= OOA_FRAME_LAYOUT_MIXES;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    controls.snap_angle = 0;
    centre.role = OOA_FRONT_RIGHT;
    spans[1].interval.first = 1;
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.point_controls && view.layout_mixes.count == 1);
    const ooa_point_controls* p = view.point_controls;
    CHECK(p->struct_size >= sizeof(*p) && p->snap_angle == 72 && p->arc_cap == 1);
    CHECK(p->excluded.count == 1 && p->excluded.data && p->spreads.count == 2 && p->spreads.data);
    const ooa_speaker* excluded = p->excluded.data;
    CHECK(excluded->role == OOA_CENTRE && excluded->position_known && excluded->distance == 1);
    const ooa_point_spread* first = p->spreads.data;
    const ooa_point_spread* last = (const ooa_point_spread*)((const uint8_t*)first + p->spreads.stride);
    CHECK(first->begin == 0 && first->end == 1 && first->first == 18 && first->second == 24);
    CHECK(last->begin == 2 && last->end == samples && last->first == 360 && last->second == 180);
    s.element.point_controls = p;
    s.element.layout_mixes = view.layout_mixes;
    ooa_frame* copy = NULL;
    CHECK(api.frame_create(&s.frame, &copy) == OOA_OK && copy);
    api.frame_release(frame);
    if (supported(OOA_CAP_SCENE_RENDER)) {
        float out[2][samples];
        render_iamf(copy, out);
        /* The gap snaps to the left. The matrix replaces both spread and snap. */
        CHECK(out[0][1] == pcm[0][1] && out[1][1] == 0);
        for (int i = 2; i < samples; ++i) CHECK(out[0][i] == 0 && out[1][i] == -0.5f * pcm[0][i]);
    }
    api.frame_release(copy);
}
#endif

#if OOA_ABI_MINOR >= 35
/* Old callers pass sizeof, including any padding after the controls
   pointer. A new pointer must start beyond that whole prefix. */
#define END_134(T) (offsetof(T, point_controls) + sizeof(const ooa_point_controls*))
#define SIZE_134(T) ((END_134(T) + _Alignof(T) - 1) / _Alignof(T) * _Alignof(T))
_Static_assert(offsetof(ooa_element_view, point_geometry) >= SIZE_134(ooa_element_view), "ABI 1.34 view");
_Static_assert(offsetof(ooa_element_desc, point_geometry) >= SIZE_134(ooa_element_desc), "ABI 1.34 descriptor");

static void test_point_geometry(void) {
    iamf_scene s;
    build_iamf(&s);
    ooa_point_geometry geometry = INIT(ooa_point_geometry);
    s.element.point_geometry = &geometry;
    s.frame.required_flags = OOA_FRAME_POINT_GEOMETRY;
    ooa_frame* frame = NULL;
    if (api.abi_minor < 35) {
        CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
        return;
    }

    const ooa_array gains = s.element.iamf_gains;
    s.element.iamf_gains = (ooa_array){0};
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame); /* IAMF motion. */
    ooa_motion hold = INIT(ooa_motion);
    hold.kind = OOA_PHYSICAL_LINEAR;
    hold.begin_sample = hold.end_sample = s.frame.start_sample;
    hold.first = hold.last = (ooa_endpoint){{-0.5, 0.8660254037844386, 0}, 1};
    s.element.motions = (ooa_array){&hold, 1, sizeof(hold)};
    s.element.iamf_gains = gains;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.element.iamf_gains = (ooa_array){0};
    s.frame.required_flags = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);

    /* The final pointer is absent from ABI 1.34 descriptors and views. */
    s.element.struct_size = SIZE_134(ooa_element_desc);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    ooa_element_view view = {.struct_size = SIZE_134(ooa_element_view), .point_geometry = &geometry};
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.written_size == view.struct_size);
    CHECK(view.point_geometry == &geometry);
    api.frame_release(frame);
    s.element.struct_size = sizeof(s.element);
    s.frame.required_flags = OOA_FRAME_POINT_GEOMETRY;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    const size_t end = offsetof(ooa_element_view, point_geometry) + sizeof(view.point_geometry);
    for (; view.struct_size < end; ++view.struct_size)
        CHECK(api.frame_element(frame, 0, &view) == OOA_ABI_MISMATCH && view.point_geometry == &geometry);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.point_geometry && !view.point_controls);
    CHECK(!view.point_geometry->screen_linked && !view.point_geometry->radii.count);
    api.frame_release(frame);

    struct extended_radius { ooa_point_radius interval; uint64_t extra; };
    struct extended_radius spans[] = {{{sizeof(ooa_point_radius), 0, 1, 0, 0}, 5},
                                      {{sizeof(struct extended_radius), 2, samples, 0.5, 2}, 3}};
    geometry.radii = (ooa_array)ARRAY(spans);
    geometry.struct_size--;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    geometry.struct_size++;
    spans[0].interval.struct_size--;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    spans[0].interval.struct_size++;
    spans[1].interval.begin = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    spans[1].interval.begin = 2;
    spans[1].interval.radius_aux = NAN;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    spans[1].interval.radius_aux = 2;
    geometry.width_azimuth = 80;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    geometry.width_azimuth = 0;
    geometry.aspect_ratio = 1.78;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    geometry.screen_linked = 1;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    geometry.width_azimuth = 80;
    geometry.screen_linked = 2;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    geometry.screen_linked = 1;

    const ooa_point_controls controls = {.struct_size = sizeof(controls), .snap_angle = 36};
    s.element.point_controls = &controls;
    s.frame.required_flags |= OOA_FRAME_POINT_CONTROLS;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
    geometry.width_azimuth = 100;
    spans[1].interval.radius = 9;
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.point_geometry && view.point_controls);
    CHECK(view.point_controls->snap_angle == 36);
    s.element.point_controls = view.point_controls;
    s.element.point_geometry = view.point_geometry;
    ooa_frame* copy = NULL;
    CHECK(api.frame_create(&s.frame, &copy) == OOA_OK && copy);
    api.frame_release(frame);
    CHECK(api.frame_element(copy, 0, &view) == OOA_OK && view.point_geometry && view.point_controls);
    const ooa_point_geometry* g = view.point_geometry;
    CHECK(g->struct_size >= sizeof(*g) && g->screen_linked && g->width_azimuth == 80 && g->aspect_ratio == 1.78);
    CHECK(g->radii.count == 2 && g->radii.data && g->radii.stride >= sizeof(ooa_point_radius));
    const ooa_point_radius* first = g->radii.data;
    const ooa_point_radius* last = (const ooa_point_radius*)((const uint8_t*)first + g->radii.stride);
    CHECK(first->begin == 0 && first->end == 1 && first->radius == 0 && first->radius_aux == 0);
    CHECK(last->begin == 2 && last->end == samples && last->radius == 0.5 && last->radius_aux == 2);
    api.frame_release(copy);

    /* Normalized distances 2, gap, 4, 4 at the left speaker. */
    if (supported(OOA_CAP_SCENE_RENDER)) {
        geometry.screen_linked = 0;
        geometry.width_azimuth = geometry.aspect_ratio = 0;
        spans[0].interval.radius = spans[0].interval.radius_aux = 2;
        spans[1].interval.radius = spans[1].interval.radius_aux = 4;
        s.element.point_controls = NULL;
        s.element.point_geometry = &geometry;
        s.frame.required_flags = OOA_FRAME_POINT_GEOMETRY;
        CHECK(api.frame_create(&s.frame, &frame) == OOA_OK && frame);
        float out[2][samples];
        render_iamf(frame, out);
        const float gain[samples] = {0.5f, 1, 0.25f, 0.25f};
        for (int i = 0; i < samples; ++i) {
            CHECK(fabs(out[0][i] - gain[i] * pcm[0][i]) < 1e-7);
            CHECK(fabs(out[1][i]) < 1e-7);
        }
        api.frame_release(frame);
    }
}
#endif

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
    object.element.reserved_hoa = 1;
    CHECK(api.frame_create(&object.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_iamf(&object);
    object.element.struct_size = (uint32_t)offsetof(ooa_element_desc, hoa_normalization);
    object.element.hoa_components = s.element.hoa_components;
    CHECK(api.frame_create(&object.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
    build_iamf(&object);
    object.element.hoa_normalization = OOA_HOA_SN3D;
    CHECK(api.frame_create(&object.frame, &refused) == OOA_INVALID_ARGUMENT && !refused);
}

#if OOA_ABI_MINOR >= 117
static void test_hoa_component_gains(void) {
    hoa_scene s;
    build_hoa(&s);
    double levels[] = {0., 0.25, 2.};
    s.frame.required_flags = OOA_FRAME_HOA_COMPONENT_GAIN;
    s.element.hoa_component_gains = levels;
    ooa_frame* frame = NULL;
    if (api.abi_minor < 117) {
        CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
        return;
    }

    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK);
    levels[1] = 1.;
    ooa_element_view v = {.struct_size = offsetof(ooa_element_view, hoa_component_gains)};
    CHECK(api.frame_element(frame, 0, &v) == OOA_ABI_MISMATCH);
    v.struct_size = sizeof(v);
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK && v.hoa_component_gains);
    CHECK(v.hoa_component_gains[0] == 0 && v.hoa_component_gains[1] == 0.25 && v.hoa_component_gains[2] == 2);
    /* The borrowed levels survive a frame_create copy. The IAMF track
       and the per-component gains must both act on the audio. */
    s.element.hoa_component_gains = v.hoa_component_gains;
    ooa_frame* copy = NULL;
    CHECK(api.frame_create(&s.frame, &copy) == OOA_OK);
    api.frame_release(frame);
    float scaled[3][samples];
    levels[1] = 0.25;
    for (int i = 0; i < 3; ++i) {
        for (int n = 0; n < samples; ++n) scaled[i][n] = (float)(pcm[i][n] * levels[i]);
        s.planes[i].samples = scaled[i];
    }
    s.element.hoa_component_gains = levels;
    s.element.struct_size = offsetof(ooa_element_desc, hoa_component_gains);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    s.frame.required_flags = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK);
    v.struct_size = offsetof(ooa_element_view, hoa_component_gains);
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK);
    if (supported(OOA_CAP_SCENE_RENDER)) {
        float out[2][samples], expected[2][samples];
        render_iamf(copy, out);
        render_iamf(frame, expected);
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < samples; ++n) CHECK(fabs(out[c][n] - expected[c][n]) < 1e-6);
    }
    api.frame_release(frame);
    api.frame_release(copy);

    s.element.struct_size = sizeof(s.element);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = OOA_FRAME_HOA_COMPONENT_GAIN;
    const double invalid[] = {-1., NAN, INFINITY};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        levels[2] = invalid[i];
        CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    }
    levels[0] = levels[1] = levels[2] = 1.;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK);
    v.struct_size = sizeof(v);
    CHECK(api.frame_element(frame, 0, &v) == OOA_OK && !v.hoa_component_gains);
    api.frame_release(frame);
    iamf_scene object;
    build_iamf(&object);
    object.frame.required_flags = OOA_FRAME_HOA_COMPONENT_GAIN;
    object.element.hoa_component_gains = levels;
    CHECK(api.frame_create(&object.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
}
#endif

#if OOA_ABI_MINOR >= 54
/* Compare a first-order impulse corrected by the renderer with an ordinary
   HOA input carrying the bilinear impulse response of (s + c/Rref)/(s + c/Rplay). */
static void test_hoa_nfc_audio(uint32_t layout, double play) {
    enum { count = 1024 };
    const float impulse[count] = {1};
    const double ref = 0.5;
    const double a = 343.0 / (2 * 48000 * ref), b = 343.0 / (2 * 48000 * play);
    float filtered[count] = {(float)((1 + a) / (1 + b))};
    double tap = 2 * (a - b) / ((1 + b) * (1 + b));
    for (int i = 1; i < count; ++i) {
        filtered[i] = (float)tap;
        tap *= (1 - b) / (1 + b);
    }

    hoa_scene s;
    build_hoa(&s);
    s.frame.sample_count = count;
    s.frame.planes.count = s.element.signal_count = s.element.hoa_components.count = 1;
    s.element.iamf_gains = (ooa_array){0};
    s.components[0] = s.components[1]; /* Y. */
    s.planes[0].samples = impulse;
    s.element.hoa_nfc_ref_dist = ref;
    s.frame.required_flags = OOA_FRAME_HOA_NFC;
    ooa_frame *source = NULL, *reference = NULL;
    CHECK(api.frame_create(&s.frame, &source) == OOA_OK);
    s.planes[0].samples = filtered;
    s.element.hoa_nfc_ref_dist = 0;
    CHECK(api.frame_create(&s.frame, &reference) == OOA_OK);

    ooa_render_config config = {.struct_size = offsetof(ooa_render_config, hoa_playback_distance_m),
                                .profile = OOA_SCENE_PROFILE, .sample_rate = 48000, .epoch = 3,
                                .layout = layout, .hoa_playback_distance_m = play};
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    float out[2][count] = {{0}}, expected[2][count];
    float* planes[] = {out[0], out[1]};
    const ooa_audio_buffer buffer = {sizeof(buffer), 2, count, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, source, &buffer, &result) == OOA_UNSUPPORTED && !result.committed_frames);
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK && diagnostic.status == OOA_UNSUPPORTED &&
          diagnostic.stage == OOA_STAGE_SCENE_RENDER && diagnostic.sample_known &&
          diagnostic.sample == s.frame.start_sample);
    CHECK(api.renderer_process(renderer, reference, &buffer, &result) == OOA_OK && result.output_frames == count);
    memcpy(expected, out, sizeof(out));
    memset(out, 0, sizeof(out));
    api.renderer_destroy(renderer);

    config.struct_size = sizeof(config);
    config.required_flags = OOA_RENDER_HOA_NFC | OOA_SCENE_CLONEABLE;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    CHECK(api.renderer_process(renderer, source, &buffer, &result) == OOA_OK && result.output_frames == count);
    double peak = 0;
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < count; ++i) {
            CHECK(fabs(out[c][i] - expected[c][i]) < 1e-6);
            peak = fmax(peak, fabs(out[c][i]));
        }
    CHECK(peak > 0.001);
    api.renderer_destroy(renderer);
    api.frame_release(source);
    api.frame_release(reference);
}

static void test_hoa_nfc(void) {
    hoa_scene s;
    build_hoa(&s);
    s.frame.required_flags = OOA_FRAME_HOA_NFC;
    s.element.hoa_nfc_ref_dist = 1.25;
    ooa_frame* frame = NULL;
    ooa_renderer* renderer = NULL;
    ooa_render_config config = {.struct_size = sizeof(config), .required_flags = OOA_RENDER_HOA_NFC,
                                .profile = OOA_SCENE_PROFILE, .sample_rate = 48000, .epoch = 3,
                                .layout = OOA_STEREO, .hoa_playback_distance_m = 2};
    if (api.abi_minor < 54) {
        CHECK(api.frame_create(&s.frame, &frame) == OOA_UNSUPPORTED && !frame);
        CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
        return;
    }

    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK);
    ooa_element_view view = {.struct_size = offsetof(ooa_element_view, hoa_nfc_ref_dist), .hoa_nfc_ref_dist = -1};
    for (; view.struct_size < offsetof(ooa_element_view, hoa_nfc_ref_dist) + sizeof(double); ++view.struct_size)
        CHECK(api.frame_element(frame, 0, &view) == OOA_ABI_MISMATCH && view.hoa_nfc_ref_dist == -1);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.hoa_nfc_ref_dist == 1.25);
    api.frame_release(frame);

    s.element.struct_size = offsetof(ooa_element_desc, hoa_nfc_ref_dist);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_ABI_MISMATCH && !frame);
    s.frame.required_flags = 0;
    CHECK(api.frame_create(&s.frame, &frame) == OOA_OK);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.hoa_nfc_ref_dist == 0);
    view.struct_size = offsetof(ooa_element_view, hoa_nfc_ref_dist);
    view.hoa_nfc_ref_dist = -1;
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.hoa_nfc_ref_dist == -1);
    api.frame_release(frame);
    s.element.struct_size = sizeof(s.element);
    CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    s.frame.required_flags = OOA_FRAME_HOA_NFC;
    const double invalid[] = {-1, INFINITY, NAN};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        s.element.hoa_nfc_ref_dist = invalid[i];
        CHECK(api.frame_create(&s.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);
    }
    iamf_scene object;
    build_iamf(&object);
    object.frame.required_flags = OOA_FRAME_HOA_NFC;
    object.element.hoa_nfc_ref_dist = 1;
    CHECK(api.frame_create(&object.frame, &frame) == OOA_INVALID_ARGUMENT && !frame);

    config.profile = OOA_OAMD_PROFILE;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.profile = OOA_SCENE_PROFILE;
    config.struct_size = offsetof(ooa_render_config, hoa_playback_distance_m);
    CHECK(api.renderer_create(&config, &renderer) == OOA_ABI_MISMATCH && !renderer);
    config.struct_size = sizeof(config);
    config.required_flags = 0;
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.required_flags = OOA_RENDER_HOA_NFC;
    const double bad_playback[] = {0, 0.099, 100.01, INFINITY, NAN};
    for (size_t i = 0; i < sizeof(bad_playback) / sizeof(bad_playback[0]); ++i) {
        config.hoa_playback_distance_m = bad_playback[i];
        CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    }
    if (supported(OOA_CAP_SCENE_RENDER)) test_hoa_nfc_audio(OOA_STEREO, 0.1);
    if (supported(OOA_CAP_SCENE_BINAURAL)) test_hoa_nfc_audio(OOA_BINAURAL, 100);
}
#endif

#if OOA_ABI_MINOR >= 97
static void test_head_pose_clone(ooa_render_config config, const ooa_frame* frame, const ooa_audio_buffer* buffer) {
    const uint64_t epoch = UINT64_C(0x100000005);
    config.required_flags = OOA_RENDER_CLONE_HEAD_POSES;
    /* The new flag alone retains history. An explicit request for both
       kinds of history has the same timeline and ownership semantics. */
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) config.required_flags |= OOA_SCENE_CLONEABLE;
        ooa_renderer* source = NULL;
        CHECK(api.renderer_create(&config, &source) == OOA_OK && source);
        ooa_head_pose pose = {sizeof(pose), 0, 0, sqrt(0.5), 0, 0, sqrt(0.5)};
        CHECK(api.renderer_add_head_pose(source, &pose) == OOA_OK);
        pose = (ooa_head_pose){sizeof(pose), 0, 1024, 1, 0, 0, 0};
        CHECK(api.renderer_add_head_pose(source, &pose) == OOA_OK);
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(source, frame, buffer, &result) == OOA_OK && result.epoch == config.epoch);
        ooa_renderer* copy = NULL;
        CHECK(api.renderer_clone(source, epoch, &copy) == OOA_OK && copy && copy != source);
        pose.sample = 2048;
        CHECK(api.renderer_add_head_pose(source, &pose) == OOA_OK);
        api.renderer_destroy(source);

        /* The copy inherited sample 1024 and owns its future queue. */
        pose.sample = 1023;
        CHECK(api.renderer_add_head_pose(copy, &pose) == OOA_INVALID_ARGUMENT);
        pose.sample = 1536;
        CHECK(api.renderer_add_head_pose(copy, &pose) == OOA_OK);
        CHECK(api.renderer_drain(copy, &result) == OOA_NEED_OUTPUT && result.required_frames && result.epoch == epoch);
        CHECK(api.renderer_reset(copy, 6) == OOA_OK);
        pose.sample = 0;
        CHECK(api.renderer_add_head_pose(copy, &pose) == OOA_OK);
        CHECK(api.renderer_drain(copy, &result) == OOA_END && result.epoch == 6);
        ooa_renderer* ended = copy;
        CHECK(api.renderer_clone(copy, 7, &ended) == OOA_INVALID_STATE && !ended);
        api.renderer_destroy(copy);
    }
}
#endif

/* The scene profile renders to two ears where liboar is built in: an object to
   the left is louder in the left ear, frames of any length pass, and the delay
   and the tail are reported and delivered like the decorrelating renderer's. */
static void test_binaural(void) {
    enum { total = 1000, first = 700, tail = 8191 + 255 };
    ooa_render_config config = INIT(ooa_render_config);
    config.profile = OOA_SCENE_PROFILE;
    config.sample_rate = 48000;
    config.epoch = 3;
    config.layout = OOA_BINAURAL;
    ooa_renderer* renderer = NULL;
    if (!supported(OOA_CAP_SCENE_BINAURAL)) {
        CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
        if (!supported(OOA_CAP_OAR_RENDER)) {
            ooa_binaural_filters_view none = INIT(ooa_binaural_filters_view);
            CHECK(api.binaural_filters(0, &none) == OOA_UNSUPPORTED);
        }
        return;
    }
    /* Refused configurations. */
    config.sample_rate = 44100;
    CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    config.sample_rate = 48000;
    config.binaural_block_samples = 31;
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.binaural_block_samples = 16385;
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.binaural_block_samples = 0;
    config.binaural_reserved = 1;
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.binaural_reserved = 0;
    config.binaural_block_samples = 256;
    config.layout = OOA_STEREO;
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.binaural_block_samples = 0;
    config.binaural_filters = "oar-direct";
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.layout = OOA_BINAURAL;
    config.binaural_filters = "direct";
    CHECK(api.renderer_create(&config, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    config.binaural_filters = NULL;
    config.binaural_block_samples = 256;
    config.profile = OOA_OAMD_PROFILE;
    if (supported(OOA_CAP_OAMD_BINAURAL)) {
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
        ooa_speaker_view view = INIT(ooa_speaker_view);
        CHECK(api.renderer_speaker(renderer, 0, &view) == OOA_UNSUPPORTED);
        CHECK(api.renderer_speaker(renderer, 2, &view) == OOA_INVALID_ARGUMENT);
        api.renderer_destroy(renderer);
    } else {
        CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
    }
    config.profile = OOA_SCENE_PROFILE;
    config.binaural_block_samples = 32;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    ooa_renderer* copy = renderer;
    CHECK(api.renderer_clone(renderer, 4, &copy) == OOA_UNSUPPORTED && !copy);
    api.renderer_destroy(renderer);
    /* A configuration that ends before the block length takes 256. */
    config.struct_size = (uint32_t)offsetof(ooa_render_config, binaural_block_samples);
    config.required_flags = OOA_SCENE_CLONEABLE;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);

    ooa_speaker_view ear = INIT(ooa_speaker_view);
    CHECK(api.renderer_speaker(renderer, 0, &ear) == OOA_UNSUPPORTED &&
          api.renderer_speaker(renderer, 1, &ear) == OOA_UNSUPPORTED &&
          api.renderer_speaker(renderer, 2, &ear) == OOA_INVALID_ARGUMENT);

    float* signal = malloc(sizeof(float) * total);
    float* out = malloc(sizeof(float) * 2 * (total + tail));
    CHECK(signal && out);
    uint32_t seed = 1;
    for (int n = 0; n < total; ++n) {
        seed = seed * 1664525u + 1013904223u;
        signal[n] = (float)(seed >> 8) / (float)(1u << 24) - 0.5f;
    }
    ooa_motion motion = INIT(ooa_motion);
    motion.kind = OOA_ADM_POLAR;
    motion.first = motion.last = (ooa_endpoint){{90, 0, 1}, 1};
    ooa_element_desc element = INIT(ooa_element_desc);
    element.kind = OOA_OBJECT;
    element.element_id = 1;
    element.signal_ids = ids;
    element.signal_count = 1;
    element.motions = (ooa_array){&motion, 1, sizeof(motion)};
    for (int pass = 0; pass < 2; ++pass) { /* The second after a reset. */
        ooa_render_result result = INIT(ooa_render_result);
        uint32_t at = 0;
        while (at < total) {
            const uint32_t count = at ? total - first : first;
            ooa_plane_desc plane = {sizeof(plane), ids[0], signal + at, 1};
            ooa_frame_desc desc = INIT(ooa_frame_desc);
            desc.epoch = 3 + (uint64_t)pass;
            desc.sample_rate = 48000;
            desc.sample_count = count;
            desc.start_sample = at;
            desc.planes = (ooa_array){&plane, 1, sizeof(plane)};
            desc.elements = (ooa_array){&element, 1, sizeof(element)};
            ooa_frame* frame = NULL;
            CHECK(api.frame_create(&desc, &frame) == OOA_OK);
            float* planes[2] = {out + at, out + total + tail + at};
            const ooa_audio_buffer one = {sizeof(one), 1, count, planes, NULL};
            CHECK(api.renderer_process(renderer, frame, &one, &result) == OOA_INVALID_ARGUMENT);
            const ooa_audio_buffer buffer = {sizeof(buffer), 2, count, planes, NULL};
#if OOA_ABI_MINOR >= 97
            if (api.abi_minor >= 97 && !pass && !at) test_head_pose_clone(config, frame, &buffer);
#endif
            CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.output_frames == count &&
                  result.start_sample == at && result.delay_samples == 255);
            api.frame_release(frame);
            at += count;
        }
        CHECK(api.renderer_drain(renderer, &result) == OOA_NEED_OUTPUT && result.required_frames == tail &&
              result.delay_samples == 255);
        float* planes[2] = {out + total, out + total + tail + total};
        const ooa_audio_buffer buffer = {sizeof(buffer), 2, tail, planes, NULL};
        drain_with_copy(renderer, &buffer, &result);
        CHECK(result.filter_tail == 1 && result.start_sample == total);
        CHECK(api.renderer_drain(renderer, &result) == OOA_END);
        double energy[2] = {0, 0};
        for (int c = 0; c < 2; ++c) {
            const float* samples_out = out + (size_t)c * (total + tail);
            for (int n = 0; n < 255; ++n) CHECK(fabs(samples_out[n]) < 1e-5);
            for (int n = 0; n < total + tail; ++n) {
                CHECK(isfinite(samples_out[n]));
                energy[c] += (double)samples_out[n] * samples_out[n];
            }
        }
        CHECK(energy[1] > 0 && energy[0] > 4 * energy[1]);
        CHECK(api.renderer_reset(renderer, 4) == OOA_OK);
    }
    /* Another filter set between two frames: the tail covers the longer set
       that still rings, and after a reset only the one in effect. */
    CHECK(api.renderer_set_binaural_filters(renderer, NULL) == OOA_INVALID_ARGUMENT &&
          api.renderer_set_binaural_filters(renderer, "unknown") == OOA_INVALID_ARGUMENT);
    for (int pass = 0; pass < 2; ++pass) {
        ooa_plane_desc plane = {sizeof(plane), ids[0], signal, 1};
        ooa_frame_desc desc = INIT(ooa_frame_desc);
        desc.epoch = 4;
        desc.sample_rate = 48000;
        desc.sample_count = 500;
        desc.planes = (ooa_array){&plane, 1, sizeof(plane)};
        desc.elements = (ooa_array){&element, 1, sizeof(element)};
        float* planes[2] = {out, out + total + tail};
        const ooa_audio_buffer buffer = {sizeof(buffer), 2, 500, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        for (int f = 0; f < 2; ++f) {
            desc.start_sample = 500 * f;
            ooa_frame* frame = NULL;
            CHECK(api.frame_create(&desc, &frame) == OOA_OK);
            CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK);
            api.frame_release(frame);
            if (f == 0) CHECK(api.renderer_set_binaural_filters(renderer, "oar-direct") == OOA_OK);
        }
        CHECK(api.renderer_drain(renderer, &result) == OOA_NEED_OUTPUT);
        CHECK(result.required_frames == (pass == 0 ? tail - 500 : 255 + 255));
        CHECK(api.renderer_reset(renderer, 4) == OOA_OK);
    }
    /* The head turned to the object on the left: as loud in both ears. */
    for (int pass = 0; pass < 2; ++pass) {
        ooa_head_pose pose = {sizeof(pose), 0, 0, sqrt(0.5), 0, 0, sqrt(0.5)};
        if (pass == 0) {
            CHECK(api.renderer_add_head_pose(renderer, NULL) == OOA_INVALID_ARGUMENT);
            CHECK(api.renderer_add_head_pose(NULL, &pose) == OOA_INVALID_ARGUMENT);
            CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_OK);
            copy = renderer;
            CHECK(api.renderer_clone(renderer, 5, &copy) == OOA_UNSUPPORTED && !copy);
            pose.sample = -1;
            CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_INVALID_ARGUMENT);
            pose.sample = 1;
            pose.reserved = 1;
            CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_INVALID_ARGUMENT);
            pose.reserved = 0;
            pose.w = 2;
            CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_INVALID_ARGUMENT);
            pose.struct_size = (uint32_t)offsetof(ooa_head_pose, z);
            CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_ABI_MISMATCH);
        } /* renderer_reset discarded the pose in the second pass. */
        ooa_plane_desc plane = {sizeof(plane), ids[0], signal, 1};
        ooa_frame_desc desc = INIT(ooa_frame_desc);
        desc.epoch = 4;
        desc.sample_rate = 48000;
        desc.sample_count = total;
        desc.planes = (ooa_array){&plane, 1, sizeof(plane)};
        desc.elements = (ooa_array){&element, 1, sizeof(element)};
        ooa_frame* frame = NULL;
        CHECK(api.frame_create(&desc, &frame) == OOA_OK);
        float* planes[2] = {out, out + total};
        const ooa_audio_buffer buffer = {sizeof(buffer), 2, total, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK);
        api.frame_release(frame);
        double energy[2] = {0, 0};
        for (int c = 0; c < 2; ++c)
            for (int n = 0; n < total; ++n) energy[c] += (double)planes[c][n] * planes[c][n];
        CHECK(pass == 0 ? fabs(energy[0] / energy[1] - 1) < 0.1 : energy[0] > 4 * energy[1]);
        CHECK(api.renderer_reset(renderer, 4) == OOA_OK);
    }
    free(out);
    free(signal);
    api.renderer_destroy(renderer);
    config.layout = OOA_STEREO;
    config.struct_size = sizeof(config);
    config.binaural_block_samples = 0;
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    CHECK(api.renderer_set_binaural_filters(renderer, "oar-direct") == OOA_UNSUPPORTED);
    const ooa_head_pose straight = {sizeof(straight), 0, 0, 1, 0, 0, 0};
    CHECK(api.renderer_add_head_pose(renderer, &straight) == OOA_UNSUPPORTED);
    api.renderer_destroy(renderer);
}

int main(int argc, char** argv) {
    CHECK(argc <= 2);
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 10, sizeof(api), &api) == OOA_OK && api.renderer_clone);
    test_scene_capabilities();
    test_create_and_query();
    test_prefixes_and_refusals();
    test_gain_smoothing();
    if (api.abi_minor >= 27) test_output_gains();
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
#if OOA_ABI_MINOR >= 117
    test_hoa_component_gains();
#endif
#if OOA_ABI_MINOR >= 54
    test_hoa_nfc();
#endif
#if OOA_ABI_MINOR >= 31
    test_layout_mixes();
#endif
#if OOA_ABI_MINOR >= 32
    if (api.abi_minor >= 31) {
        test_layout_mix_smoothing(OOA_DIRECT_SPEAKERS);
        test_layout_mix_smoothing(OOA_HOA);
    }
#endif
#if OOA_ABI_MINOR >= 33
    if (api.abi_minor >= 31) test_point_layout_mix();
#endif
#if OOA_ABI_MINOR >= 34
    test_point_controls();
#endif
#if OOA_ABI_MINOR >= 35
    test_point_geometry();
#endif
    test_binaural();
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
