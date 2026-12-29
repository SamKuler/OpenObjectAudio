// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INIT(type) {.struct_size = sizeof(type)}
#define CHECK(expression)                                                                                   \
    do {                                                                                                    \
        if (!(expression)) {                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression);                               \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

enum { block = 480, units = 4, trim_start = 17, trim_end = 23, speakers = 6, max_speakers = 24,
       parameter_obu = 3, delimiter_obu = 4, delimiter_size = 2 };

typedef struct {
    uint8_t* data;
    unsigned size;
    uint8_t first_unit_obu;
} fixture;

typedef struct {
    ooa_frame* frames[units];
    unsigned count;
} frame_list;

static ooa_api_v1 api;

static fixture read_fixture(const char* path) {
    FILE* file = fopen(path, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    const long size = ftell(file);
    CHECK(size > 0 && size < 65536 && fseek(file, 0, SEEK_SET) == 0);
    fixture input = {malloc((size_t)size), (unsigned)size, delimiter_obu};
    CHECK(input.data && fread(input.data, 1, input.size, file) == input.size);
    CHECK(fclose(file) == 0);
    return input;
}

static void release_frames(frame_list list) {
    for (unsigned i = 0; i < list.count; ++i)
        api.frame_release(list.frames[i]);
}

/* Independent normalization of the integers written by the fixture. */
static float source_sample(unsigned channel, unsigned time) {
    const int lpcm = (int)((time * (channel * 2 + 5)) % (101 + 6 * channel)) * 151 - 7400;
    return (float)lpcm / 32768.0f;
}

static void check_support(uint32_t feature, uint32_t expected) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
    ooa_capability_info result = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &result) == OOA_OK && result.supported == expected);
}

static ooa_frame_info frame_info(const ooa_frame* frame) {
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    return info;
}

static unsigned valid_begin(ooa_range range) {
    return range.begin_known ? range.begin : 0;
}

static unsigned valid_end(ooa_range range) {
    return range.end_known ? range.end : block;
}

static void compare_ranges(ooa_range a, ooa_range b) {
    CHECK(a.begin_known == b.begin_known && a.end_known == b.end_known);
    CHECK(valid_begin(a) == valid_begin(b) && valid_end(a) == valid_end(b));
}

static void render_block(ooa_renderer* renderer, const ooa_frame* frame, const ooa_audio_buffer* buffer) {
    const ooa_frame_info input = frame_info(frame);
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, frame, buffer, &result) == OOA_OK);
    CHECK(result.output_frames == block && result.committed_frames == block && result.required_frames == block);
    CHECK(result.start_sample == input.start_sample && result.epoch == input.epoch && !result.filter_tail);
    compare_ranges(result.codec_valid, input.codec_valid);
}

static void verify_pcm(const ooa_frame* frame, unsigned source_unit, unsigned first_source_channel,
                       uint64_t signal_ids[2]) {
    const ooa_frame_info info = frame_info(frame);
    const unsigned begin = source_unit == 0 ? trim_start : 0;
    const unsigned end = source_unit == units - 1 ? block - trim_end : block;
    CHECK(info.signal_count == (first_source_channel == 0 ? 1u : 2u));
    CHECK(info.codec_valid.begin_known == (begin != 0 || end != block));
    CHECK(info.codec_valid.end_known == info.codec_valid.begin_known);
    CHECK(valid_begin(info.codec_valid) == begin && valid_end(info.codec_valid) == end);
    for (unsigned c = 0; c < info.signal_count; ++c) {
        ooa_signal_view view = INIT(ooa_signal_view);
        CHECK(api.frame_signal(frame, c, &view) == OOA_OK);
        CHECK(view.signal_id && view.samples && view.sample_stride && view.sample_count == block);
        if (signal_ids[c])
            CHECK(view.signal_id == signal_ids[c]);
        signal_ids[c] = view.signal_id;
        for (unsigned n = begin; n < end; ++n)
            CHECK(view.samples[n * view.sample_stride] == source_sample(first_source_channel + c, source_unit * block + n));
    }
}

static double energy(const float* pcm, unsigned length) {
    double sum = 0;
    for (unsigned n = 0; n < length; ++n) {
        CHECK(isfinite(pcm[n]));
        sum += (double)pcm[n] * pcm[n];
    }
    return sum;
}

static void check_dominant(float output[][block], unsigned channels, unsigned offset, unsigned speaker) {
    double total = 0;
    for (unsigned c = 0; c < channels; ++c)
        total += energy(output[c] + offset, 30);
    CHECK(total > 0.01 && energy(output[speaker] + offset, 30) > 0.9 * total);
}

static void check_speaker_pcm(float output[][block], unsigned unit, int bed, unsigned channels, unsigned left) {
    const unsigned right = channels == 1 ? left : left + 1;
    /* A position change may take one position-update sample. */
    const unsigned begin = unit == 0 ? trim_start : 1;
    const unsigned end = unit == units - 1 ? block - trim_end : block;
    for (unsigned n = begin; n < end; ++n) {
        const unsigned time = unit * block + n;
        float expected[max_speakers] = {0};
        if (bed) {
            const float gain = channels == 1 ? 0.5f : 1.0f;
            expected[left] = gain * source_sample(1, time);
            expected[right] += gain * source_sample(2, time);
        } else {
            /* The ramp is linear in dB. Unit 3 combines two -6 dB gains. */
            const double db = unit == 0 ? 0 : unit == 1 ? -6.0 * n / block : -12.0;
            expected[unit == 3 ? right : left] = (float)(source_sample(0, time) * pow(10, db / 20));
        }
        for (unsigned c = 0; c < channels; ++c)
            CHECK(fabsf(output[c][n] - expected[c]) < 2e-5f);
    }
}

static void verify_speaker_pcm(ooa_renderer* renderer, frame_list list, int bed, const ooa_frame* other_generation) {
    float samples[speakers][block], *planes[speakers];
    for (unsigned c = 0; c < speakers; ++c)
        planes[c] = samples[c];
    const ooa_audio_buffer buffer = {sizeof(buffer), speakers, block, planes, NULL};
    for (unsigned u = 0; u < list.count; ++u) {
        if (u == 1 && other_generation) {
            ooa_render_result result = INIT(ooa_render_result);
            CHECK(api.renderer_process(renderer, other_generation, &buffer, &result) == OOA_INVALID_ARGUMENT);
            CHECK(!result.committed_frames);
            CHECK(api.renderer_process(renderer, list.frames[2], &buffer, &result) == OOA_INVALID_STATE);
            CHECK(!result.committed_frames);
        }
        render_block(renderer, list.frames[u], &buffer);
        if (!bed && u == 2) {
            /* A +30 to -30 degree equatorial arc goes from left through centre to right. */
            check_dominant(samples, speakers, 6, 0);
            check_dominant(samples, speakers, 222, 2);
            check_dominant(samples, speakers, 444, 1);
        } else {
            check_speaker_pcm(samples, u, bed, speakers, 0);
        }
    }
}

static ooa_status receive_frames(ooa_iamf_reader* reader, frame_list* list) {
    for (;;) {
        ooa_frame* frame = NULL;
        const ooa_status status = api.iamf_reader_receive(reader, &frame);
        if (status != OOA_OK) {
            CHECK(!frame);
            return status;
        }
        CHECK(frame && list->count < units);
        list->frames[list->count++] = frame;
    }
}

static frame_list read_stream(ooa_iamf_reader* reader, fixture input, unsigned chunk) {
    frame_list result = {0};
    unsigned pending_probe = 0;
    for (unsigned at = 0; at < input.size;) {
        const unsigned count = input.size - at < chunk ? input.size - at : chunk;
        uint32_t consumed = 0;
        const ooa_status status = api.iamf_reader_push(reader, input.data + at, count, &consumed);
        CHECK(status == OOA_OK || status == OOA_NEED_INPUT || status == OOA_NEED_OUTPUT);
        CHECK(consumed <= count);
        if (at == 0 && chunk == input.size)
            CHECK(status == OOA_NEED_OUTPUT && consumed > 0 && consumed < count);
        if (status != OOA_NEED_OUTPUT) CHECK(consumed == count);
        if (!pending_probe && status == OOA_NEED_OUTPUT && consumed < count) {
            uint32_t pending_consumed = 1;
            CHECK(api.iamf_reader_push(reader, input.data + at + consumed, 1, &pending_consumed) == OOA_NEED_OUTPUT);
            CHECK(pending_consumed == 0);
            pending_probe = 1;
        }
        const unsigned before = result.count;
        CHECK(receive_frames(reader, &result) == OOA_NEED_INPUT);
        CHECK(result.count - before == (status == OOA_NEED_INPUT ? 0u : 1u));
        CHECK(consumed || result.count > before);
        at += consumed;
    }
    const ooa_status status = api.iamf_reader_finish(reader);
    CHECK(status == OOA_OK || status == OOA_END);
    CHECK(receive_frames(reader, &result) == OOA_END);
    uint32_t consumed = 1;
    CHECK(api.iamf_reader_push(reader, input.data, 1, &consumed) == OOA_INVALID_STATE && !consumed);
    if (chunk == input.size) CHECK(pending_probe);
    return result;
}

static void check_presentations(fixture input) {
    const ooa_probe_input probe = {
        .struct_size = sizeof(probe), .bytes = input.data, .byte_count = input.size, .at_end = 1};
    uint32_t ids[2] = {99, 99}, count = 0;
    CHECK(api.iamf_presentations(&probe, NULL, 0, &count) == OOA_BUFFER_TOO_SMALL && count == 2);
    CHECK(api.iamf_presentations(&probe, ids, 2, &count) == OOA_OK && count == 2);
    CHECK(ids[0] == 0 && ids[1] == 200);
}

static void check_selected_frames(frame_list list, fixture input, uint64_t epoch, int64_t start,
                                  uint32_t selected, unsigned source_unit, uint64_t signal_ids[2]) {
    uint64_t previous_offset = 0;
    for (unsigned u = 0; u < list.count; ++u) {
        const ooa_frame* frame = list.frames[u];
        const ooa_frame_info info = frame_info(frame);
        CHECK(info.profile == OOA_IAMF_PROFILE && info.presentation_id == selected && info.epoch == epoch);
        CHECK(info.access_unit == u && info.start_sample == start + (int64_t)u * block);
        CHECK(info.sample_rate == 48000 && info.sample_count == block);
        CHECK(info.source_byte_offset > previous_offset && info.source_byte_offset < input.size);
        CHECK((input.data[info.source_byte_offset] >> 3) == input.first_unit_obu);
        previous_offset = info.source_byte_offset;

        ooa_iamf_frame_view native = INIT(ooa_iamf_frame_view);
        ooa_iamf_element_view element = INIT(ooa_iamf_element_view);
        CHECK(api.iamf_frame(frame, &native) == OOA_OK && native.element_count == 1 && native.sub_mix_count == 1);
        CHECK(api.iamf_element(frame, 0, &element) == OOA_OK && element.first_signal == 0 && element.sub_mix == 0);
        if (selected == 0) {
            CHECK(element.element_id == 0 && element.type == OOA_IAMF_OBJECT && element.signal_count == 1);
            CHECK(element.position_known && !element.loudspeaker_layout_known);
            /* Animated gains, the move along the great circle and the output gain all bind. */
            CHECK(info.scene_bound && native.binding_status == OOA_OK);
        } else {
            CHECK(element.element_id == 20 && element.type == OOA_IAMF_CHANNEL && element.signal_count == 2);
            CHECK(!element.position_known && element.loudspeaker_layout_known && element.loudspeaker_layout == 1);
            CHECK(info.scene_bound && native.binding_status == OOA_OK);
        }
        verify_pcm(frame, source_unit + u, selected == 0 ? 0 : 1, signal_ids);
    }
}

static void check_animated(const ooa_frame* frame, uint32_t scope, uint32_t id,
                           uint32_t type, uint32_t count, int64_t begin, uint64_t tick,
                           double from, double to) {
    ooa_iamf_parameter_view parameter = INIT(ooa_iamf_parameter_view);
    CHECK(api.iamf_parameter(frame, scope, 0, &parameter) == OOA_OK);
    CHECK(parameter.id == id && parameter.type == type && parameter.rate == 48000);
    CHECK(!parameter.defaulted && parameter.subblock_count == count);

    ooa_iamf_subblock_view curve = INIT(ooa_iamf_subblock_view);
    CHECK(api.iamf_subblock(frame, scope, 0, count - 1, &curve) == OOA_OK);
    CHECK(curve.animation == OOA_IAMF_LINEAR && curve.count == 1);
    CHECK(curve.block_start_sample == begin && curve.begin_sample == begin + (int64_t)tick);
    CHECK(curve.end_sample == begin + block && curve.begin_tick == tick && curve.duration_ticks == block - tick);
    CHECK(curve.values[0][0].start == from && curve.values[0][0].end == to);
}

static ooa_renderer* create_renderer(uint32_t target, const ooa_frame* first, ooa_oar_info* info) {
    const ooa_oar_config config = {.struct_size = sizeof(config), .target = target};
    ooa_renderer* renderer = NULL;
    CHECK(api.oar_create(&config, first, &renderer, NULL) == OOA_OK && renderer);
    CHECK(api.oar_info(renderer, info) == OOA_OK);
#if OOA_ABI_MINOR >= 135
    if (api.abi_minor >= 135) {
        ooa_frame_render_query q = {sizeof(q), OOA_TRY_PROCESS, NULL, &config};
        ooa_frame_render_info a = INIT(ooa_frame_render_info);
        CHECK(api.query_frame_render(first, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_YES &&
              a.channel_count == info->channel_count && a.delay_samples == info->delay_samples);
        q.mode = OOA_TRY_PREPARE;
        CHECK(api.query_frame_render(first, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_NO &&
              a.status == OOA_UNSUPPORTED && a.stage == OOA_STAGE_OAR_RENDER);
    }
#endif
    return renderer;
}

static void test_speakers(frame_list list, int bed, const ooa_frame* other_generation) {
    static const uint32_t roles[] = {
        OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    static const double azimuths[] = {30, -30, 0, 0, 110, -110};
    ooa_oar_info info = INIT(ooa_oar_info);
    ooa_renderer* renderer = create_renderer(OOA_5_1, list.frames[0], &info);
    CHECK(info.channel_count == speakers && !info.delay_samples && !info.tail_samples);
    CHECK(info.position_update_samples == 1);
    for (unsigned c = 0; c < speakers; ++c) {
        ooa_oar_channel_view channel = INIT(ooa_oar_channel_view);
        CHECK(api.oar_channel(renderer, c, &channel) == OOA_OK && channel.speaker_known);
        CHECK(channel.speaker.role == roles[c]);
        CHECK(channel.speaker.position_known == (c != 3));
        if (c != 3)
            CHECK(channel.speaker.azimuth == azimuths[c] && channel.speaker.elevation == 0);
    }
    verify_speaker_pcm(renderer, list, bed, other_generation);
    const ooa_audio_buffer buffer = {.struct_size = sizeof(buffer), .channel_count = speakers};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_END && !result.committed_frames);
    api.renderer_destroy(renderer);
}

#if OOA_ABI_MINOR >= 119
/* Keep all output layouts alive on the same decoded presentation. A host may
   switch between them while their clocks, plane counts and routing stay local. */
static void test_extended_targets(frame_list list, int bed, const ooa_frame* other_generation) {
    static const struct {
        uint32_t id, channels, left, centre;
        uint32_t probe, role;
        int azimuth, elevation;
    } layouts[] = {
        {OOA_OAR_MONO,         1, 0, 0,  0, OOA_CENTRE,                 0,   0},
        {OOA_OAR_3_1_2,        6, 0, 2,  4, OOA_TOP_FRONT_LEFT,        45,  30},
        {OOA_5_1_2_TOP_FRONT,  8, 0, 2,  6, OOA_TOP_FRONT_LEFT,        30,  30},
        {OOA_OAR_7_1_2,       10, 0, 2,  8, OOA_TOP_FRONT_LEFT,        45,  30},
        {OOA_OAR_7_1_5_4,     17, 0, 2, 10, OOA_TOP_CENTRE,             0,  90},
        {OOA_OAR_10_2_9_3,    24, 6, 2, 21, OOA_BOTTOM_FRONT_CENTRE,    0, -30},
        {OOA_OAR_SYSTEM_E,    11, 0, 2, 10, OOA_BOTTOM_FRONT_CENTRE,    0, -30},
        {OOA_OAR_SYSTEM_F,    12, 1, 0,  9, OOA_TOP_REAR_CENTRE,      180,  45},
        {OOA_OAR_SYSTEM_G,    14, 0, 2, 12, OOA_FRONT_LEFT_OF_CENTRE,  25,   0},
    };
    enum { count = sizeof(layouts) / sizeof(layouts[0]) };
    ooa_renderer* renderers[count] = {0};
    const ooa_capability_query query = {sizeof(query), OOA_CAP_OAR_RENDER, OOA_OAR_EXTENDED_TARGETS};
    ooa_capability_info capability = INIT(ooa_capability_info);
    const ooa_status status = api.query_capability(&query, &capability);
    if (api.abi_minor < 119) {
        CHECK(status == OOA_UNSUPPORTED);
        for (unsigned i = 0; i < count; ++i) {
            const ooa_oar_config config = {.struct_size = sizeof(config), .target = layouts[i].id};
            CHECK(api.oar_create(&config, list.frames[0], &renderers[i], NULL) == OOA_UNSUPPORTED && !renderers[i]);
        }
        return;
    }
    CHECK(status == OOA_OK && capability.supported);
    const ooa_oar_config flagged = {.struct_size = sizeof(flagged), .required_flags = OOA_OAR_EXTENDED_TARGETS,
                                    .target = OOA_OAR_MONO};
    CHECK(api.oar_create(&flagged, list.frames[0], &renderers[0], NULL) == OOA_UNSUPPORTED && !renderers[0]);

    for (unsigned i = 0; i < count; ++i) {
        ooa_oar_info info = INIT(ooa_oar_info);
        renderers[i] = create_renderer(layouts[i].id, list.frames[0], &info);
        CHECK(info.channel_count == layouts[i].channels && !info.delay_samples && !info.tail_samples);
        ooa_oar_channel_view channel = INIT(ooa_oar_channel_view);
        CHECK(api.oar_channel(renderers[i], layouts[i].probe, &channel) == OOA_OK && channel.speaker_known);
        CHECK(channel.speaker.role == layouts[i].role && channel.speaker.position_known &&
              channel.speaker.azimuth == layouts[i].azimuth && channel.speaker.elevation == layouts[i].elevation &&
              channel.speaker.distance == 1);
    }
    float pcm[max_speakers][block], *planes[max_speakers];
    float live[max_speakers][block], *live_planes[max_speakers];
    for (unsigned c = 0; c < max_speakers; ++c) {
        planes[c] = pcm[c];
        live_planes[c] = live[c];
    }
    const unsigned active[] = {0, 5, 7, 4};
    ooa_oar_info info = INIT(ooa_oar_info);
    ooa_renderer* changing = create_renderer(layouts[active[0]].id, list.frames[0], &info);
    CHECK(list.count == sizeof(active) / sizeof(active[0]));
    CHECK(api.oar_set_speaker_target(changing, OOA_5_1, list.frames[0]) == OOA_INVALID_STATE);
    for (unsigned u = 0; u < list.count; ++u) {
        if (u) {
            const uint32_t target = layouts[active[u]].id;
            const ooa_frame* last = list.frames[u - 1];
            CHECK(api.oar_set_speaker_target(changing, target, other_generation) == OOA_INVALID_ARGUMENT);
            CHECK(api.oar_set_speaker_target(changing, target, list.frames[u]) == OOA_INVALID_ARGUMENT);
            CHECK(api.oar_set_speaker_target(changing, OOA_BINAURAL, last) == OOA_UNSUPPORTED);
            CHECK(api.oar_set_speaker_target(changing, target, last) == OOA_OK);
            CHECK(api.oar_info(changing, &info) == OOA_OK && info.channel_count == layouts[active[u]].channels);
        }
        for (unsigned i = 0; i < count; ++i) {
            const ooa_audio_buffer buffer = {sizeof(buffer), layouts[i].channels, block, planes, NULL};
            if (u == 1 && i && layouts[i - 1].channels != buffer.channel_count) {
                /* The preceding layout's buffer must not consume this frame. */
                ooa_audio_buffer stale = buffer;
                stale.channel_count = layouts[i - 1].channels;
                ooa_render_result result = INIT(ooa_render_result);
                CHECK(api.renderer_process(renderers[i], list.frames[u], &stale, &result) == OOA_INVALID_ARGUMENT);
                CHECK(!result.committed_frames);
            }
            render_block(renderers[i], list.frames[u], &buffer);
            if (i == active[u]) {
                ooa_audio_buffer current = buffer;
                current.planes = live_planes;
                render_block(changing, list.frames[u], &current);
                CHECK(memcmp(live, pcm, layouts[i].channels * sizeof(pcm[0])) == 0);
            }
            if (!bed && u == 2)
                check_dominant(pcm, layouts[i].channels, 222, layouts[i].centre);
            else
                check_speaker_pcm(pcm, u, bed, layouts[i].channels, layouts[i].left);
        }
    }
    api.renderer_destroy(changing);
    for (unsigned i = 0; i < count; ++i) api.renderer_destroy(renderers[i]);
}
#endif

static void read_binaural(ooa_renderer* renderer, frame_list list, uint32_t tail, float* pcm,
                          int exercise_backpressure) {
    const unsigned main_samples = list.count * block;
    const unsigned stride = main_samples + tail;
    float* planes[2];
    ooa_audio_buffer buffer = {sizeof(buffer), 2, block, planes, NULL};
    for (unsigned u = 0; u < list.count; ++u) {
        planes[0] = pcm + u * block;
        planes[1] = pcm + stride + u * block;
        if (exercise_backpressure && u == 1) {
            ooa_render_result result = INIT(ooa_render_result);
            buffer.frame_capacity = block - 1;
            CHECK(api.renderer_process(renderer, list.frames[u], &buffer, &result) == OOA_BUFFER_TOO_SMALL);
            CHECK(result.required_frames == block && !result.committed_frames);
            CHECK(energy(planes[0], block) == 0 && energy(planes[1], block) == 0);
            buffer.frame_capacity = block;
        }
        render_block(renderer, list.frames[u], &buffer);
    }

    planes[0] = pcm + main_samples;
    planes[1] = pcm + stride + main_samples;
    ooa_render_result result = INIT(ooa_render_result);
    if (exercise_backpressure) {
        CHECK(api.renderer_drain(renderer, &result) == OOA_NEED_OUTPUT && !result.committed_frames);
        const ooa_audio_buffer query = {.struct_size = sizeof(query), .channel_count = 2};
        CHECK(api.renderer_drain_audio(renderer, &query, &result) == OOA_BUFFER_TOO_SMALL);
        CHECK(result.required_frames == tail && !result.committed_frames);
        buffer.frame_capacity = tail - 1;
        CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_BUFFER_TOO_SMALL);
        CHECK(result.required_frames == tail && !result.committed_frames);
        CHECK(energy(planes[0], tail) == 0 && energy(planes[1], tail) == 0);
    }
    buffer.frame_capacity = tail;
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_OK);
    CHECK(result.output_frames == tail && result.committed_frames == tail && result.required_frames == tail);
    CHECK(result.filter_tail && result.epoch == frame_info(list.frames[0]).epoch);
    CHECK(result.start_sample == frame_info(list.frames[list.count - 1]).start_sample + block);
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_END && !result.committed_frames);
}

static void check_trim_source(frame_list raw, frame_list masked) {
    const unsigned frame_indices[] = {0, units - 1};
    const unsigned pad_begin[] = {0, block - trim_end};
    const unsigned pad_end[] = {trim_start, block};
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned u = frame_indices[i];
        ooa_signal_view a = INIT(ooa_signal_view), b = INIT(ooa_signal_view);
        CHECK(api.frame_signal(raw.frames[u], 0, &a) == OOA_OK);
        CHECK(api.frame_signal(masked.frames[u], 0, &b) == OOA_OK);
        for (unsigned n = pad_begin[i]; n < pad_end[i]; ++n) {
            CHECK(a.samples[n * a.sample_stride] == source_sample(0, u * block + n));
            CHECK(b.samples[n * b.sample_stride] == 0);
        }
    }
}

#if OOA_ABI_MINOR >= 131
static void test_external_filters(frame_list list) {
    enum { taps = 31, values = 16 * taps, tail = taps - 1, stride = units * block + tail };
    float left[values] = {1}, right[values] = {-0.5f};
    left[tail] = 0.25f;
    right[tail] = -0.125f;
    ooa_oar_config config = {.struct_size = sizeof(config), .required_flags = OOA_OAR_EXTERNAL_FILTERS,
                             .target = OOA_BINAURAL, .binaural_left_acn = left, .binaural_right_acn = right,
                             .binaural_values_per_ear = values};
    ooa_renderer* r = NULL;
    if (api.abi_minor < 131) {
        CHECK(api.oar_create(&config, list.frames[0], &r, NULL) == OOA_UNSUPPORTED && !r);
        return;
    }
    config.struct_size = offsetof(ooa_oar_config, binaural_values_per_ear);
    CHECK(api.oar_create(&config, list.frames[0], &r, NULL) == OOA_ABI_MISMATCH && !r);
    config.struct_size = sizeof(config);
    config.binaural_filters = "oar-direct";
    CHECK(api.oar_create(&config, list.frames[0], &r, NULL) == OOA_INVALID_ARGUMENT && !r);
    config.binaural_filters = NULL;
    config.required_flags = 0;
    CHECK(api.oar_create(&config, list.frames[0], &r, NULL) == OOA_INVALID_ARGUMENT && !r);
    config.required_flags = OOA_OAR_EXTERNAL_FILTERS;
    config.binaural_values_per_ear = values - 1;
    CHECK(api.oar_create(&config, list.frames[0], &r, NULL) == OOA_INVALID_ARGUMENT && !r);
    config.binaural_values_per_ear = values;
    CHECK(api.oar_create(&config, list.frames[0], &r, NULL) == OOA_OK);
    memset(left, 0, sizeof(left));
    memset(right, 0, sizeof(right));
    ooa_oar_info info = INIT(ooa_oar_info);
    CHECK(api.oar_info(r, &info) == OOA_OK && info.channel_count == 2 && info.tail_samples == tail);
    float pcm[2 * stride] = {0}, replay[2 * stride] = {0};
    CHECK(list.count == units);
    read_binaural(r, list, tail, pcm, 0);
    CHECK(energy(pcm, units * block) > 1e-4 && energy(pcm + units * block, tail) > 1e-8);
    for (unsigned i = 0; i < stride; ++i)
        CHECK(fabsf(pcm[stride + i] + 0.5f * pcm[i]) < 1e-6f);
    CHECK(api.renderer_reset(r, frame_info(list.frames[0]).epoch) == OOA_OK);
    read_binaural(r, list, tail, replay, 1);
    for (unsigned i = 0; i < 2 * stride; ++i) CHECK(fabsf(replay[i] - pcm[i]) < 1e-7f);
    api.renderer_destroy(r);
}
#endif

static void test_binaural(frame_list list, frame_list masked) {
    /* Force a valid target's unsupported update cadence and keep the diagnostic
       through later renderer calls, after the failing call's native object died. */
    const ooa_oar_config invalid = {
        .struct_size = sizeof(invalid), .target = OOA_BINAURAL, .position_unit_samples = 1};
    ooa_renderer* rejected = NULL;
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.oar_create(&invalid, list.frames[0], &rejected, &diagnostic) == OOA_UNSUPPORTED && !rejected);
    CHECK(diagnostic.status == OOA_UNSUPPORTED && diagnostic.stage == OOA_STAGE_OAR_RENDER);

    /* The library's filter sets, and a renderer for each by name. */
    ooa_binaural_filters_view filters = INIT(ooa_binaural_filters_view);
    CHECK(api.binaural_filters(0, &filters) == OOA_OK && filters.count == 3);
    CHECK(api.binaural_filters(3, &filters) == OOA_INVALID_ARGUMENT);
    ooa_oar_config named = {.struct_size = sizeof(named), .target = OOA_BINAURAL};
    for (uint32_t i = 0; i < 3; ++i) {
        static const char* const set_names[] = {"oar-ambient", "oar-direct", "oar-reverberant"};
        CHECK(api.binaural_filters(i, &filters) == OOA_OK && strcmp(filters.name, set_names[i]) == 0);
        CHECK(filters.sample_rate == 48000 && filters.length == (i == 1 ? 256 : 8192) && filters.ambisonic_order == 4);
        CHECK(filters.iamf_profile == i && strlen(filters.sha256) == 64 && filters.source[0] && filters.description[0]);
        named.binaural_filters = filters.name;
        ooa_renderer* selected = NULL;
        ooa_oar_info selected_info = INIT(ooa_oar_info);
        CHECK(api.oar_create(&named, list.frames[0], &selected, NULL) == OOA_OK);
        CHECK(api.oar_info(selected, &selected_info) == OOA_OK && selected_info.tail_samples == filters.length - 1);
        CHECK(api.renderer_set_binaural_filters(selected, "oar-direct") == OOA_UNSUPPORTED);
        api.renderer_destroy(selected);
    }
    named.binaural_filters = "";
    CHECK(api.oar_create(&named, list.frames[0], &rejected, NULL) == OOA_INVALID_ARGUMENT && !rejected);
    named.binaural_filters = "unknown";
    CHECK(api.oar_create(&named, list.frames[0], &rejected, NULL) == OOA_INVALID_ARGUMENT && !rejected);
    named.binaural_filters = "oar-direct";
    named.target = OOA_STEREO;
    CHECK(api.oar_create(&named, list.frames[0], &rejected, NULL) == OOA_INVALID_ARGUMENT && !rejected);

    ooa_oar_info info = INIT(ooa_oar_info);
    ooa_renderer* renderer = create_renderer(OOA_BINAURAL, list.frames[0], &info);
    CHECK(diagnostic.message && diagnostic.message[0]);
    CHECK(info.channel_count == 2 && !info.delay_samples && info.position_update_samples == block);
    CHECK(info.tail_samples == 8191); /* The default binaural profile's 8192-tap filter. */
    const char* names[] = {"left_ear", "right_ear"};
    for (unsigned c = 0; c < 2; ++c) {
        ooa_oar_channel_view channel = INIT(ooa_oar_channel_view);
        CHECK(api.oar_channel(renderer, c, &channel) == OOA_OK && !channel.speaker_known);
        CHECK(channel.name && strcmp(channel.name, names[c]) == 0);
    }

    const unsigned size = list.count * block + info.tail_samples;
    float* uninterrupted = calloc(2 * size, sizeof(float));
    float* retried = calloc(2 * size, sizeof(float));
    float* padded = calloc(2 * size, sizeof(float));
    CHECK(uninterrupted && retried && padded);
    read_binaural(renderer, list, info.tail_samples, uninterrupted, 0);
    CHECK(api.renderer_reset(renderer, frame_info(list.frames[0]).epoch) == OOA_OK);
    read_binaural(renderer, list, info.tail_samples, retried, 1);
    for (unsigned i = 0; i < 2 * size; ++i)
        CHECK(isfinite(uninterrupted[i]) && fabsf(uninterrupted[i] - retried[i]) < 1e-7f);
    /* The first two units are to the left. The drain contains real filter response. */
    CHECK(energy(retried + trim_start, 2 * block - trim_start) >
          energy(retried + size + trim_start, 2 * block - trim_start));
    CHECK(energy(retried + list.count * block, info.tail_samples) > 1e-8);

    ooa_oar_info masked_info = INIT(ooa_oar_info);
    ooa_renderer* masked_renderer = create_renderer(OOA_BINAURAL, masked.frames[0], &masked_info);
    CHECK(masked_info.tail_samples == info.tail_samples);
    read_binaural(masked_renderer, masked, info.tail_samples, padded, 0);
    /* Looking at the first two units, 90 degrees to the left of them, puts
       them on the right; a reset looks ahead again. */
    CHECK(api.renderer_reset(renderer, frame_info(list.frames[0]).epoch) == OOA_OK);
    const ooa_head_pose turned = {sizeof(turned), 0, frame_info(list.frames[0]).start_sample, 0, 0, 0, 1};
    CHECK(api.renderer_add_head_pose(renderer, &turned) == OOA_OK);
    read_binaural(renderer, list, info.tail_samples, retried, 0);
    CHECK(energy(retried + trim_start, 2 * block - trim_start) <
          energy(retried + size + trim_start, 2 * block - trim_start));
    CHECK(api.renderer_reset(renderer, frame_info(list.frames[0]).epoch) == OOA_OK);
    read_binaural(renderer, list, info.tail_samples, retried, 0);
    for (unsigned i = 0; i < 2 * size; ++i) CHECK(retried[i] == uninterrupted[i]);
    ooa_oar_info stereo_info = INIT(ooa_oar_info);
    ooa_renderer* stereo = create_renderer(OOA_STEREO, list.frames[0], &stereo_info);
    CHECK(api.renderer_add_head_pose(stereo, &turned) == OOA_UNSUPPORTED);
    api.renderer_destroy(stereo);

    const unsigned valid_end_with_tail = list.count * block - trim_end + info.tail_samples;
    for (unsigned c = 0; c < 2; ++c) {
        const unsigned base = c * size;
        for (unsigned n = trim_start; n < valid_end_with_tail; ++n)
            CHECK(fabsf(uninterrupted[base + n] - padded[base + n]) < 1e-7f);
        CHECK(energy(uninterrupted + base + valid_end_with_tail, size - valid_end_with_tail) < 1e-9);
    }
    api.renderer_destroy(masked_renderer);
    free(padded);
    free(retried);
    free(uninterrupted);
    api.renderer_destroy(renderer);
}

static void check_reader_recovered(const ooa_iamf_reader* reader) {
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.iamf_reader_diagnostic(reader, &diagnostic) == OOA_OK);
    CHECK(diagnostic.status == OOA_OK && !diagnostic.byte_known && !diagnostic.message);
}

static void reject_partial_gain(ooa_renderer* renderer, const ooa_frame* frame, const ooa_audio_buffer* output) {
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(renderer, frame, output, &result) == OOA_UNSUPPORTED);
    CHECK(!result.committed_frames);
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK);
    CHECK(diagnostic.status == OOA_UNSUPPORTED && diagnostic.stage == OOA_STAGE_OAR_RENDER);
    CHECK(diagnostic.backend_known && diagnostic.element_known && diagnostic.element_index == 0);
    CHECK(diagnostic.sample_known && diagnostic.sample == frame_info(frame).start_sample && diagnostic.message);
}

static void check_renderer_recovered(const ooa_renderer* renderer) {
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK);
    CHECK(diagnostic.status == OOA_OK && !diagnostic.backend_known && !diagnostic.backend_detail);
    CHECK(!diagnostic.element_known && !diagnostic.message);
}

static void test_seek(frame_list seek) {
    const ooa_frame* refused = seek.frames[0];
    const ooa_frame* start = seek.frames[1];
    ooa_iamf_subblock_view gain = INIT(ooa_iamf_subblock_view);
    CHECK(api.iamf_subblock(refused, OOA_IAMF_ELEMENT_GAIN, 0, 0, &gain) == OOA_OK);
    CHECK(gain.animation == OOA_IAMF_STEP && gain.values[0][0].start == -6);
    CHECK(gain.end_sample - gain.begin_sample == block / 2 && gain.control_samples[0][0] == gain.begin_sample);

    ooa_oar_info info = INIT(ooa_oar_info);
    ooa_renderer* renderer = create_renderer(OOA_5_1, start, &info);
    float pcm[speakers][block], *planes[speakers];
    for (unsigned c = 0; c < speakers; ++c)
        planes[c] = pcm[c];
    const ooa_audio_buffer output = {sizeof(output), speakers, block, planes, NULL};
    const uint64_t epoch = frame_info(start).epoch;
    reject_partial_gain(renderer, refused, &output);
    const ooa_head_pose pose = {sizeof(pose), 0, 123, 1, 0, 0, 0};
    CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_UNSUPPORTED);
    ooa_diagnostic pose_error = INIT(ooa_diagnostic);
    CHECK(api.renderer_diagnostic(renderer, &pose_error) == OOA_OK);
    CHECK(pose_error.status == OOA_UNSUPPORTED && pose_error.stage == OOA_STAGE_OAR_RENDER &&
          !pose_error.element_known && pose_error.sample_known && pose_error.sample == pose.sample &&
          pose_error.message && strstr(pose_error.message, "binaural"));
    render_block(renderer, start, &output);
    check_renderer_recovered(renderer);
    check_speaker_pcm(pcm, units - 1, 0, speakers, 0);

    CHECK(api.renderer_reset(renderer, epoch) == OOA_OK);
    reject_partial_gain(renderer, refused, &output);
    CHECK(api.renderer_reset(renderer, epoch) == OOA_OK);
    check_renderer_recovered(renderer);
    render_block(renderer, start, &output);
    check_speaker_pcm(pcm, units - 1, 0, speakers, 0);
    api.renderer_destroy(renderer);
}

int main(int argc, char** argv) {
    CHECK(argc == 4);
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 3, sizeof(api), &api) == OOA_OK);
    check_support(OOA_CAP_IAMF_DECODE, 1);
    check_support(OOA_CAP_OAR_RENDER, 1);
    check_support(OOA_CAP_REALTIME, 0);
    const fixture input = read_fixture(argv[1]), seek_input = read_fixture(argv[2]);
    fixture masked_input = read_fixture(argv[3]);
    masked_input.first_unit_obu = parameter_obu;
    check_presentations(input);

    ooa_iamf_reader* reader = NULL;
    ooa_iamf_config config = {.struct_size = sizeof(config), .presentation_id_known = 1, .presentation_id = 999};
    CHECK(api.iamf_reader_create(&config, &reader) == OOA_OK && reader);
    uint32_t accepted = 0;
    CHECK(api.iamf_reader_push(reader, input.data, input.size, &accepted) == OOA_NOT_FOUND);
    ooa_diagnostic reader_error = INIT(ooa_diagnostic);
    CHECK(api.iamf_reader_diagnostic(reader, &reader_error) == OOA_OK);
    CHECK(reader_error.stage == OOA_STAGE_IAMF_OBU && reader_error.status == OOA_NOT_FOUND);
    CHECK(reader_error.byte_known && reader_error.source_byte_offset < input.size && reader_error.message);

    config.presentation_id_known = 0;
    config.epoch = 7;
    CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
    check_reader_recovered(reader);
    const frame_list whole = read_stream(reader, input, input.size);
    CHECK(whole.count == units);
    check_reader_recovered(reader);
    uint64_t object_signals[2] = {0};
    check_selected_frames(whole, input, config.epoch, 0, 0, 0, object_signals);
    check_animated(whole.frames[1], OOA_IAMF_ELEMENT_GAIN, 30, OOA_IAMF_MIX_GAIN, 1, block, 0, 0, -6);
    check_animated(whole.frames[2], OOA_IAMF_POSITION, 0, OOA_IAMF_POLAR, 2, 2 * block, 1, 30, -30);

    ooa_frame* held = whole.frames[2];
    ooa_signal_view borrowed = INIT(ooa_signal_view);
    CHECK(api.frame_signal(held, 0, &borrowed) == OOA_OK);
    api.frame_retain(held);
    config.presentation_id_known = 1;
    config.presentation_id = 0;
    ++config.epoch;
    CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
    const frame_list split = read_stream(reader, input, 7);
    CHECK(split.count == whole.count);
    check_selected_frames(split, input, config.epoch, 0, 0, 0, object_signals);
    for (unsigned u = 0; u < split.count; ++u)
        CHECK(frame_info(split.frames[u]).source_byte_offset == frame_info(whole.frames[u]).source_byte_offset);
    release_frames(split);

    config.presentation_id = 200;
    ++config.epoch;
    CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
    const frame_list bed = read_stream(reader, input, 257);
    CHECK(bed.count == units);
    uint64_t bed_signals[2] = {0};
    check_selected_frames(bed, input, config.epoch, 0, 200, 0, bed_signals);
    CHECK(bed_signals[0] != bed_signals[1] && bed_signals[0] != object_signals[0] && bed_signals[1] != object_signals[0]);

    config.presentation_id = 0;
    config.start_sample = -block - 12;
    ++config.epoch;
    CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
    const frame_list seek = read_stream(reader, seek_input, 1);
    CHECK(seek.count == 2);
    check_selected_frames(seek, seek_input, config.epoch, config.start_sample, 0, units - 2, object_signals);

    config.start_sample = 0;
    config.epoch = frame_info(whole.frames[0]).epoch;
    CHECK(api.iamf_reader_reset(reader, &config) == OOA_OK);
    const frame_list masked = read_stream(reader, masked_input, 1024);
    CHECK(masked.count == units);
    check_selected_frames(masked, masked_input, config.epoch, 0, 0, 0, object_signals);
    /* The masked stream omits the empty delimiter in each unit. In presentation
       0 the bed OBU was unselected, but belongs to the preceding temporal unit. */
    for (unsigned u = 0; u < units; ++u)
        CHECK(frame_info(masked.frames[u]).source_byte_offset + u * delimiter_size ==
              frame_info(whole.frames[u]).source_byte_offset);
    check_trim_source(whole, masked);
    api.iamf_reader_destroy(reader);

    /* Render frames after the reader has been reset several times and destroyed. */
    test_speakers(whole, 0, masked.frames[1]);
    test_speakers(bed, 1, NULL);
#if OOA_ABI_MINOR >= 119
    test_extended_targets(whole, 0, masked.frames[0]);
    test_extended_targets(bed, 1, whole.frames[0]);
#endif
#if OOA_ABI_MINOR >= 131
    test_external_filters(whole);
#endif
    test_binaural(whole, masked);
    test_seek(seek);

    release_frames(whole);
    release_frames(bed);
    release_frames(seek);
    release_frames(masked);
    CHECK(borrowed.samples[71 * borrowed.sample_stride] == source_sample(0, 2 * block + 71));
    check_animated(held, OOA_IAMF_POSITION, 0, OOA_IAMF_POLAR, 2, 2 * block, 1, 30, -30);
    api.frame_release(held);
    free(input.data);
    free(seek_input.data);
    free(masked_input.data);
    return 0;
}
