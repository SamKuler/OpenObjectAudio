// SPDX-License-Identifier: Apache-2.0
// Statically link the C boundary to exercise a real throwing allocation without
// changing the installed library or adding allocator hooks to its interface.
#include "fixtures/iamf_stream.hpp"
#include <ooa/ooa.h>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <utility>
#include <vector>

namespace {
thread_local bool fail_next{};
thread_local int allocations_before_failure = -1;
void check(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "allocation test failed at line %d\n", line);
        std::abort();
    }
}
} // namespace
#define CHECK(c) check((c), __LINE__)
void* operator new(std::size_t size) {
    if (allocations_before_failure >= 0 && allocations_before_failure-- == 0)
        throw std::bad_alloc();
    if (std::exchange(fail_next, false))
        throw std::bad_alloc();
    if (auto* ptr = std::malloc(size ? size : 1))
        return ptr;
    throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

void test_oar_failure(const ooa_api_v1& api) {
    const auto stream = iamf_fixture::rate_stream(48000, 1);
    ooa_iamf_config config{sizeof(config)};
    config.epoch = 91;
    ooa_iamf_reader* reader{};
    CHECK(api.iamf_reader_create(&config, &reader) == OOA_OK);
    uint32_t used{};
    const auto pushed = api.iamf_reader_push(reader, stream.bytes.data(), uint32_t(stream.bytes.size()), &used);
    CHECK((pushed == OOA_NEED_INPUT || pushed == OOA_OK) && used == stream.bytes.size());
    CHECK(api.iamf_reader_finish(reader) == OOA_OK);
    ooa_frame* frame{};
    CHECK(api.iamf_reader_receive(reader, &frame) == OOA_OK && frame);
    api.iamf_reader_destroy(reader);
    ooa_frame_info info{sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.source_known);

    ooa_oar_config target{sizeof(target)};
    target.target = OOA_BINAURAL;
    ooa_renderer* renderer{};
    CHECK(api.oar_create(&target, frame, &renderer, nullptr) == OOA_OK);
    std::vector<float> pcm(2 * stream.frame);
    float* planes[]{pcm.data(), pcm.data() + stream.frame};
    ooa_audio_buffer buffer{sizeof(buffer), 2, stream.frame, planes};
    ooa_render_result result{sizeof(result)};
    fail_next = true;
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OUT_OF_MEMORY && !fail_next);
    CHECK(!result.committed_frames && !result.output_frames);
    ooa_head_pose pose{sizeof(pose), 0, 0, 1};
    CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_INVALID_STATE);
    CHECK(api.oar_set_speaker_target(renderer, OOA_STEREO, frame) == OOA_INVALID_STATE);
    ooa_diagnostic diag{sizeof(diag)};
    CHECK(api.renderer_diagnostic(renderer, &diag) == OOA_OK && diag.status == OOA_OUT_OF_MEMORY &&
          diag.stage == OOA_STAGE_OAR_RENDER && diag.epoch == config.epoch &&
          diag.sample_known && diag.sample == info.start_sample && diag.au_known && diag.access_unit == info.access_unit &&
          diag.byte_known && diag.source_byte_offset == info.source_byte_offset);
    CHECK(api.renderer_reset(renderer, config.epoch) == OOA_OK);
    CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_OK);
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.output_frames == stream.frame);
    api.renderer_destroy(renderer);
    api.frame_release(frame);
}

// An empty decoder queue allocates on some standard libraries. Exercise
// each allocation, including a failure after the first programme reset.
void test_ac4_reset(const ooa_api_v1& api) {
    ooa_ac4_config configs[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        configs[i].struct_size = sizeof(ooa_ac4_config);
        configs[i].input_mode = OOA_BYTE_STREAM;
        configs[i].required_flags = OOA_AC4_PRESENTATION_ID;
        configs[i].presentation = i;
        configs[i].epoch = 79;
    }
    ooa_ac4_playback* p{};
    CHECK(api.ac4_playback_create({configs, 2, sizeof(ooa_ac4_config)}, &p) == OOA_OK);
    constexpr uint8_t sync[]{0xac, 0x40};
    ooa_ac4_interval interval{sizeof(interval)};
    uint32_t used{};
    CHECK(api.ac4_playback_push(p, sync, sizeof(sync), &used, &interval) == OOA_NEED_INPUT && used == sizeof(sync));
    ooa_diagnostic diag{sizeof(diag)};
    for (int allocation = 0;; ++allocation) {
        allocations_before_failure = allocation;
        const auto status = api.ac4_playback_reset(p, 80);
        if (std::exchange(allocations_before_failure, -1) >= 0) {
            CHECK(status == OOA_OK);
            break;
        }
        CHECK(status == OOA_OUT_OF_MEMORY);
        CHECK(api.ac4_playback_diagnostic(p, &diag) == OOA_OK && diag.status == status &&
              diag.stage == OOA_STAGE_INPUT && diag.element_known && diag.element_index < 2 &&
              !diag.byte_known && !diag.au_known);
        CHECK(api.ac4_playback_push(p, sync, sizeof(sync), &used, &interval) == status && used == 0);
        CHECK(api.ac4_playback_finish(p, &interval) == status);
    }
    CHECK(api.ac4_playback_diagnostic(p, &diag) == OOA_OK && diag.status == OOA_OK);
    CHECK(api.ac4_playback_finish(p, &interval) == OOA_END);
    api.ac4_playback_destroy(p);
}

// Sweep the allocations in one receive until the C delivery step fails.
// Earlier failures belong to the decoder itself and retain its stage.
void test_delivery(const ooa_api_v1& api, const uint8_t (&bytes)[128], bool pending) {
    for (int allocation = 0;; ++allocation) {
        ooa_decoder_config cfg{sizeof(cfg)};
        cfg.epoch = 79;
        ooa_decoder* d{};
        CHECK(api.decoder_create(&cfg, &d) == OOA_OK);
        ooa_input input{};
        input.struct_size = sizeof(input);
        input.epoch = 79;
        input.bytes = bytes;
        input.byte_count = sizeof(bytes);
        input.offset_known = 1;
        input.source_byte_offset = 900;
        uint64_t consumed{};
        CHECK(api.decoder_push(d, &input, &consumed) == OOA_OK && consumed == sizeof(bytes));
        ooa_frame* f{};
        if (!pending) {
            CHECK(api.decoder_receive(d, &f) == OOA_CONFIG_CHANGED && !f);
            ooa_stream_config p{sizeof(p)};
            CHECK(api.decoder_pending_config(d, &p) == OOA_OK);
            CHECK(api.decoder_accept_config(d, p.config_id, 79) == OOA_OK);
        }
        allocations_before_failure = allocation;
        auto status = api.decoder_receive(d, &f);
        allocations_before_failure = -1;
        CHECK(status == OOA_OUT_OF_MEMORY && !f);
        ooa_diagnostic diag{sizeof(diag)};
        CHECK(api.decoder_diagnostic(d, &diag) == OOA_OK && diag.status == status);
        CHECK(diag.epoch == 79 && diag.byte_known && diag.source_byte_offset == 900 && diag.au_known &&
              diag.access_unit == 0 && diag.sample_known && diag.sample == 0);
        bool delivered = diag.stage == OOA_STAGE_HOST_DELIVERY;
        if (delivered) {
            CHECK(!diag.backend_known);
            CHECK(api.decoder_receive(d, &f) == OOA_INVALID_STATE && !f);
            CHECK(api.decoder_reset(d, 80) == OOA_OK && api.decoder_receive(d, &f) == OOA_NEED_INPUT);
        }
        api.decoder_destroy(d);
        if (delivered)
            return;
    }
}

void test_stream_assembly(const ooa_api_v1& api, const uint8_t (&bytes)[128], bool timed, bool lookahead = false) {
    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.input_mode = OOA_BYTE_STREAM;
    cfg.intent = OOA_BASE_AUDIO;
    cfg.epoch = 79;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&cfg, &decoder) == OOA_OK);

    ooa_input input{sizeof(input)};
    input.epoch = cfg.epoch;
    input.offset_known = 1;
    uint64_t consumed{};
    auto push_first_byte = [&](int64_t pts, uint64_t offset) {
        input.bytes = bytes;
        input.byte_count = 1;
        input.source_byte_offset = offset;
        input.pts = {pts, {1, 48000}, uint32_t(timed), 0};
        input.dts = {pts - 5, {1, 48000}, uint32_t(timed), 0};
        CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == 1);
        input.bytes = bytes + 1;
        input.byte_count = sizeof(bytes) - 1;
        input.source_byte_offset = offset + 1;
        input.pts = {};
        input.dts = {};
    };

    if (lookahead) {
        push_first_byte(50, 900);
        CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == sizeof(bytes) - 1);
    }
    const auto failing_offset = 900 + (lookahead ? sizeof(bytes) : 0);
    push_first_byte(60, failing_offset);
    // The fixed framer completes the syncframe before allocating for its
    // timestamp (timed) or its owning byte buffer (untimed).
    fail_next = true;
    CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OUT_OF_MEMORY && !fail_next);
    CHECK(consumed == sizeof(bytes) - 1);
    CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_INVALID_STATE && !consumed);
    ooa_frame* frame = reinterpret_cast<ooa_frame*>(1);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_INVALID_STATE && !frame);
    CHECK(api.decoder_finish(decoder) == OOA_INVALID_STATE);
    ooa_diagnostic diag{sizeof(diag)};
    CHECK(api.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == OOA_OUT_OF_MEMORY);
    CHECK(diag.stage == OOA_STAGE_FRAMING && diag.epoch == cfg.epoch && diag.byte_known &&
          diag.source_byte_offset == failing_offset && diag.au_known && diag.access_unit == lookahead);

    input.epoch = 80;
    CHECK(api.decoder_reset(decoder, input.epoch) == OOA_OK);
    CHECK(api.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_NEED_INPUT && !frame);
    push_first_byte(75, 900);
    CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == sizeof(bytes) - 1);
    CHECK(api.decoder_finish(decoder) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED && !frame);
    ooa_stream_config pending{sizeof(pending)};
    CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, pending.config_id, input.epoch) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_OK && frame);
    ooa_frame_info info{sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == input.epoch &&
          info.source_known && info.source_byte_offset == 900);
    CHECK(info.pts.valid == timed && info.source_pts.valid == timed && info.dts.valid == timed);
    if (timed) {
        CHECK(info.pts.ticks == 75 && info.pts.time_base.num == 1 && info.pts.time_base.den == 48000);
        CHECK(info.source_pts.ticks == 75 && info.source_pts.time_base.num == 1 && info.source_pts.time_base.den == 48000);
        CHECK(info.dts.ticks == 70 && info.dts.time_base.num == 1 && info.dts.time_base.den == 48000);
    }
    api.frame_release(frame);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_END && !frame);
    api.decoder_destroy(decoder);
}

int main(int argc, char** argv) {
    ooa_api_v1 api{};
    CHECK(ooa_get_api(1, 0, sizeof(api), &api) == OOA_OK);
    float sample = 0.75f;
    const uint64_t id = 11;
    ooa_plane_desc plane{sizeof(plane), id, &sample, 1};
    ooa_speaker sp{sizeof(sp), OOA_FRONT_LEFT};
    ooa_element_desc bed{sizeof(bed), OOA_DIRECT_SPEAKERS, 42, &id, 1, {&sp, 1, sizeof(sp)}};
    ooa_frame_desc desc{};
    desc.struct_size = sizeof(desc);
    desc.sample_rate = 48000;
    desc.sample_count = 1;
    desc.planes = {&plane, 1, sizeof(plane)};
    desc.elements = {&bed, 1, sizeof(bed)};
    ooa_frame* frame = reinterpret_cast<ooa_frame*>(1);
    fail_next = true;
    CHECK(api.frame_create(&desc, &frame) == OOA_OUT_OF_MEMORY && !frame && !fail_next);
    CHECK(api.frame_create(&desc, &frame) == OOA_OK);

    ooa_capability_info cap{sizeof(cap)};
    ooa_capability_query query{sizeof(query), OOA_CAP_SCENE_RENDER};
    CHECK(api.query_capability(&query, &cap) == OOA_OK);
    if (cap.supported) {
        ooa_render_config cfg{};
        cfg.struct_size = sizeof(cfg);
        cfg.layout = OOA_STEREO;
        cfg.sample_rate = 48000;
        ooa_renderer* renderer{};
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK);
        float left = 32, right = 41;
        float* planes[]{&left, &right};
        ooa_audio_buffer out{sizeof(out), 2, 1, planes};
        ooa_render_result result{sizeof(result)};
        fail_next = true;
        CHECK(api.renderer_process(renderer, frame, &out, &result) == OOA_OUT_OF_MEMORY && !fail_next);
        CHECK(!result.committed_frames && !result.output_frames && left == 32 && right == 41);
        CHECK(api.renderer_process(renderer, frame, &out, &result) == OOA_INVALID_STATE);
        CHECK(api.renderer_reset(renderer, 0) == OOA_OK);
        CHECK(api.renderer_process(renderer, frame, &out, &result) == OOA_OK && left == sample && right == 0);
        api.renderer_destroy(renderer);
    }
    query.feature = OOA_CAP_OAR_RENDER;
    CHECK(api.query_capability(&query, &cap) == OOA_OK);
    if (cap.supported) test_oar_failure(api);
    query.feature = OOA_CAP_AC4_PLAYBACK;
    CHECK(api.query_capability(&query, &cap) == OOA_OK);
    if (cap.supported) test_ac4_reset(api);
    query.feature = OOA_CAP_DECODE;
    CHECK(api.query_capability(&query, &cap) == OOA_OK);
    if (cap.supported) {
        CHECK(argc == 2);
        const auto file = std::fopen(argv[1], "rb");
        uint8_t fixture[128];
        CHECK(file && std::fread(fixture, 1, sizeof(fixture), file) == sizeof(fixture));
        std::fclose(file);
        test_delivery(api, fixture, false);
        test_delivery(api, fixture, true);
        test_stream_assembly(api, fixture, false);
        test_stream_assembly(api, fixture, true);
        test_stream_assembly(api, fixture, true, true);
        ooa_decoder_config cfg{sizeof(cfg)};
        ooa_decoder* decoder = reinterpret_cast<ooa_decoder*>(1);
        fail_next = true;
        CHECK(api.decoder_create(&cfg, &decoder) == OOA_OUT_OF_MEMORY && !decoder);
        CHECK(api.decoder_create(&cfg, &decoder) == OOA_OK);
        const uint8_t byte = 0x0b;
        ooa_input in{};
        in.struct_size = sizeof(in);
        in.bytes = &byte;
        in.byte_count = 1;
        uint64_t consumed = 7;
        fail_next = true;
        CHECK(api.decoder_push(decoder, &in, &consumed) == OOA_OUT_OF_MEMORY && !consumed && !fail_next);
        ooa_frame* empty = reinterpret_cast<ooa_frame*>(1);
        CHECK(api.decoder_receive(decoder, &empty) == OOA_INVALID_STATE && !empty);
        ooa_diagnostic diagnostic{sizeof(diagnostic)};
        CHECK(api.decoder_diagnostic(decoder, &diagnostic) == OOA_OK && diagnostic.status == OOA_OUT_OF_MEMORY);
        CHECK(api.decoder_reset(decoder, 1) == OOA_OK);
        CHECK(api.decoder_finish(decoder) == OOA_OK && api.decoder_receive(decoder, &empty) == OOA_END);
        api.decoder_destroy(decoder);
    }
    api.frame_release(frame);
}
