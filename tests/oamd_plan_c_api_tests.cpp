// SPDX-License-Identifier: Apache-2.0
#include "lifetime_support.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <new>
#include <thread>
#include <utility>
#include <vector>

namespace {
// The C boundary is linked statically. Count only the call on the consumer
// thread, including the first execution and unsuccessful calls.
thread_local bool counting{}, fail_next{};
thread_local std::size_t allocations{}, releases{};
}

void* operator new(std::size_t size) {
    if (counting) ++allocations;
    if (std::exchange(fail_next, false)) throw std::bad_alloc();
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if (counting && p) ++releases;
    std::free(p);
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return ::operator new(size, tag); }
void operator delete(void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }

namespace {
using lifetime::view;
ooa_api_v1 api{};
constexpr uint64_t epoch = (uint64_t{1} << 32) + 7;
constexpr uint64_t source_offset = (uint64_t{1} << 33) + 91;
constexpr uint32_t au_samples = 1536, decoder_tail = 1152;
constexpr int64_t first_sample = -577;
constexpr float untouched = 43.f;
constexpr uint32_t max_outputs = 64;

bool supports(uint32_t feature) {
    auto query = view<ooa_capability_query>();
    query.feature = feature;
    auto info = view<ooa_capability_info>();
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported;
}

using Frames = std::array<ooa_frame*, 2>;

Frames decode(const char* path) {
    std::ifstream file(path, std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
    CHECK(!bytes.empty());
    auto config = view<ooa_decoder_config>();
    config.intent = OOA_COMPLETE_SCENE;
    config.epoch = epoch - 1;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&config, &decoder) == OOA_OK);
    auto input = view<ooa_input>();
    input.epoch = config.epoch;
    input.offset_known = 1;
    input.source_byte_offset = source_offset;
    input.bytes = bytes.data();
    input.byte_count = bytes.size();
    uint64_t consumed{};
    ooa_frame* empty{};
    const auto submit = [&] {
        CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == bytes.size());
        CHECK(api.decoder_finish(decoder) == OOA_OK);
        CHECK(api.decoder_receive(decoder, &empty) == OOA_CONFIG_CHANGED && !empty);
        auto pending = view<ooa_stream_config>();
        CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
        CHECK(api.decoder_accept_config(decoder, pending.config_id, input.epoch) == OOA_OK);
    };
    submit();
    ooa_frame* held{};
    CHECK(api.decoder_receive(decoder, &held) == OOA_OK && held);
    // The signal tail belongs to the last AU, even after the input cursor has reached EOF.
    fail_next = true;
    CHECK(api.decoder_receive(decoder, &empty) == OOA_OUT_OF_MEMORY && !empty && !fail_next);
    auto diag = view<ooa_diagnostic>();
    CHECK(api.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == OOA_OUT_OF_MEMORY &&
          diag.stage == OOA_STAGE_RECONSTRUCTION && diag.epoch == input.epoch &&
          diag.byte_known && diag.source_byte_offset == source_offset && diag.au_known && diag.access_unit == 0 &&
          diag.sample_known && diag.sample == first_sample + au_samples);
    CHECK(api.decoder_receive(decoder, &empty) == OOA_INVALID_STATE && !empty);
    input.epoch = epoch;
    CHECK(api.decoder_reset(decoder, epoch) == OOA_OK);
    submit();
    Frames frames{};
    for (auto& frame : frames) CHECK(api.decoder_receive(decoder, &frame) == OOA_OK && frame);
    CHECK(api.decoder_receive(decoder, &empty) == OOA_END && !empty);
    api.decoder_destroy(decoder);
    auto before = view<ooa_signal_view>(), after = view<ooa_signal_view>();
    CHECK(api.frame_signal(held, 0, &before) == OOA_OK && api.frame_signal(frames.front(), 0, &after) == OOA_OK);
    CHECK(before.sample_count == au_samples && after.sample_count == au_samples &&
          std::equal(before.samples, before.samples + au_samples, after.samples));
    api.frame_release(held);
    return frames;
}

void check_result(const ooa_render_result& result, const ooa_frame_info& info, uint32_t committed,
                  uint32_t profile, uint32_t delay = 0) {
    CHECK(result.required_frames == info.sample_count && result.output_frames == committed &&
          result.committed_frames == committed);
    CHECK(result.start_sample == info.start_sample && result.epoch == epoch && result.filter_tail == info.filter_tail);
    CHECK(result.codec_valid.begin_known && result.codec_valid.end_known &&
          result.codec_valid.begin == info.codec_valid.begin && result.codec_valid.end == info.codec_valid.end);
    CHECK(result.native_profile_known && result.native_profile == profile &&
          result.delay_samples == delay);
}

struct Block {
    ooa_render_plan* plan{};
    ooa_frame_info info = view<ooa_frame_info>();
    uint32_t channels{}, profile{OOA_NATIVE_RENDER_OOA_ROOM_V1};
    std::vector<float> reference, pcm;

    void prepare(ooa_renderer* serial, ooa_renderer* ahead, const ooa_frame* frame, bool tail) {
        CHECK(api.frame_info(frame, &info) == OOA_OK && info.scene_bound && info.signals_reconstructed);
        CHECK(info.epoch == epoch && info.filter_tail == tail &&
              info.start_sample == first_sample + (tail ? au_samples : 0));
        CHECK(info.sample_count == (tail ? decoder_tail : au_samples));
        pcm.resize((channels + 1) * info.sample_count);
        reference.resize(channels * info.sample_count, std::numeric_limits<float>::quiet_NaN());
        float* planes[max_outputs];
        for (uint32_t c = 0; c < channels; ++c) planes[c] = reference.data() + c * info.sample_count;
        ooa_audio_buffer buffer{sizeof(buffer), channels, info.sample_count, planes, nullptr};
        auto result = view<ooa_render_result>();
        CHECK(api.renderer_process(serial, frame, &buffer, &result) == OOA_OK);
        check_result(result, info, info.sample_count, profile);
        CHECK(std::ranges::all_of(reference, [](float x) { return std::isfinite(x); }));
        CHECK(std::ranges::any_of(reference, [](float x) { return std::abs(x) > 1e-6f; }));
        if (!plan) CHECK(api.render_plan_create(&plan) == OOA_OK && plan);
        CHECK(api.renderer_prepare(ahead, frame, plan, &result) == OOA_OK);
        check_result(result, info, 0, profile);
    }

    void execute(bool interleaved) {
        const auto n = info.sample_count;
        const uint32_t stride = interleaved ? channels + 1 : 1;
        std::ranges::fill(pcm, untouched);
        float* planes[max_outputs];
        uint32_t strides[max_outputs];
        for (uint32_t c = 0; c < channels; ++c) {
            planes[c] = pcm.data() + (interleaved ? c : c * n);
            strides[c] = stride;
        }
        ooa_audio_buffer buffer{sizeof(buffer), channels, n - 1, planes, interleaved ? strides : nullptr};
        auto result = view<ooa_render_result>();
        const auto run = [&] {
            counting = true;
            const auto status = api.render_plan_execute(plan, &buffer, &result);
            counting = false;
            CHECK(!allocations && !releases);
            return status;
        };
        CHECK(run() == OOA_BUFFER_TOO_SMALL && result.required_frames == n &&
              !result.committed_frames && !result.output_frames);
        buffer.frame_capacity = n;
        if (interleaved) {
            strides[channels - 1] = 0;
            CHECK(run() == OOA_INVALID_ARGUMENT);
            strides[channels - 1] = stride;
        }
        CHECK(std::ranges::all_of(pcm, [](float x) { return x == untouched; }));
        CHECK(run() == OOA_OK);
        check_result(result, info, n, profile);
        for (uint32_t i = 0; i < n; ++i) {
            for (uint32_t c = 0; c < channels; ++c)
                CHECK(std::bit_cast<uint32_t>(planes[c][stride * i]) == std::bit_cast<uint32_t>(reference[c * n + i]));
            CHECK(pcm[interleaved ? i * stride + channels : channels * n + i] == untouched);
        }
    }
};

void invalidation(ooa_renderer* renderer, ooa_render_plan* plan, const Frames& frames,
                  ooa_render_config config) {
    std::array<float, 2 * au_samples> pcm;
    float* planes[]{pcm.data(), pcm.data() + au_samples};
    ooa_audio_buffer buffer{sizeof(buffer), 2, au_samples, planes, nullptr};
    auto result = view<ooa_render_result>();
    const auto empty = [&] {
        pcm.fill(untouched);
        CHECK(api.render_plan_execute(plan, &buffer, &result) == OOA_INVALID_STATE);
        CHECK(!result.committed_frames && !result.output_frames);
        CHECK(std::ranges::all_of(pcm, [](float x) { return x == untouched; }));
    };
    empty();
    // Fail the first worker allocation, then recover using the same slot.
    fail_next = true;
    CHECK(api.renderer_prepare(renderer, frames[0], plan, &result) == OOA_OUT_OF_MEMORY && !fail_next);
    empty();
    CHECK(api.renderer_reset(renderer, epoch) == OOA_OK);
    CHECK(api.renderer_prepare(renderer, frames[0], plan, &result) == OOA_OK);
    CHECK(api.renderer_prepare(renderer, frames[0], plan, &result) == OOA_INVALID_STATE);
    empty();
    CHECK(api.renderer_prepare(renderer, frames[1], plan, &result) == OOA_OK);
    CHECK(api.renderer_reset(renderer, epoch + 1) == OOA_OK);
    CHECK(api.render_plan_execute(plan, &buffer, &result) == OOA_OK && result.epoch == epoch &&
          result.filter_tail && result.output_frames == decoder_tail);
    // Grow the occupied stereo slot for a different renderer. A failed
    // replacement must not replay the previous producer's tail.
    config.layout = OOA_9_1_6;
    ooa_renderer *wide{}, *serial{};
    CHECK(api.renderer_create(&config, &wide) == OOA_OK);
    fail_next = true;
    CHECK(api.renderer_prepare(wide, frames[0], plan, &result) == OOA_OUT_OF_MEMORY && !fail_next);
    CHECK(!result.committed_frames && !result.output_frames);
    auto diag = view<ooa_diagnostic>();
    CHECK(api.renderer_diagnostic(wide, &diag) == OOA_OK && diag.status == OOA_OUT_OF_MEMORY &&
          diag.stage == OOA_STAGE_OAMD_RENDER && diag.sample_known && diag.sample == first_sample &&
          diag.epoch == epoch && diag.au_known && diag.access_unit == 0 &&
          diag.byte_known && diag.source_byte_offset == source_offset && !diag.bit_known);
    empty();
    CHECK(api.renderer_prepare(wide, frames[0], plan, &result) == OOA_INVALID_STATE);
    CHECK(api.renderer_reset(wide, epoch) == OOA_OK);
    CHECK(api.renderer_create(&config, &serial) == OOA_OK);
    Block recovered;
    recovered.channels = 16;
    recovered.plan = plan;
    recovered.prepare(serial, wide, frames[0], false);
    api.renderer_destroy(serial);
    api.renderer_destroy(wide);
    recovered.execute(true);

    CHECK(api.renderer_prepare(renderer, frames[0], plan, &result) == OOA_INVALID_ARGUMENT);
    empty();
    CHECK(api.renderer_reset(renderer, epoch) == OOA_OK);
}

void binaural(ooa_render_config config, ooa_render_plan* plan, const Frames& frames) {
    config.layout = OOA_BINAURAL;
    ooa_renderer* renderer{};
    if (!supports(OOA_CAP_OAMD_BINAURAL)) {
        CHECK(api.renderer_create(&config, &renderer) == OOA_UNSUPPORTED && !renderer);
        return;
    }
    CHECK(api.renderer_create(&config, &renderer) == OOA_OK);
    auto result = view<ooa_render_result>();
    CHECK(api.renderer_prepare(renderer, frames[0], plan, &result) == OOA_UNSUPPORTED);
    constexpr uint32_t delay = 255, tail = delay + 8191;
    std::vector<float> pcm(2 * tail);
    float* planes[]{pcm.data(), pcm.data() + tail};
    ooa_audio_buffer buffer{sizeof(buffer), 2, tail, planes, nullptr};
    const ooa_head_pose pose{sizeof(pose), 0, first_sample, 1};
    fail_next = true;
    CHECK(api.renderer_process(renderer, frames[0], &buffer, &result) == OOA_OUT_OF_MEMORY && !fail_next);
    CHECK(!result.committed_frames && !result.output_frames);
    CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_INVALID_STATE);
    auto diag = view<ooa_diagnostic>();
    CHECK(api.renderer_diagnostic(renderer, &diag) == OOA_OK && diag.status == OOA_OUT_OF_MEMORY &&
          diag.stage == OOA_STAGE_OAMD_RENDER && diag.sample_known && diag.sample == first_sample &&
          diag.byte_known && diag.source_byte_offset == source_offset);
    CHECK(api.renderer_reset(renderer, epoch) == OOA_OK);
    CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_OK);
    for (auto* frame : frames) {
        auto info = view<ooa_frame_info>();
        CHECK(api.frame_info(frame, &info) == OOA_OK);
        std::ranges::fill(pcm, std::numeric_limits<float>::quiet_NaN());
        lifetime::short_output(api, renderer, frame, buffer, info.sample_count);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK);
        check_result(result, info, info.sample_count, config.native_profile, delay);
        for (auto* plane : planes) {
            const std::span samples(plane, info.sample_count);
            CHECK(std::ranges::all_of(samples, [](float x) { return std::isfinite(x); }));
            CHECK(std::ranges::any_of(samples, [](float x) { return std::abs(x) > 1e-6f; }));
        }
    }
    CHECK(api.renderer_drain(renderer, &result) == OOA_NEED_OUTPUT && result.required_frames == tail);
    std::ranges::fill(pcm, untouched);
    buffer.frame_capacity = tail - 1;
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_BUFFER_TOO_SMALL);
    CHECK(std::ranges::all_of(pcm, [](float x) { return x == untouched; }));
    buffer.frame_capacity = tail;
    CHECK(api.renderer_drain_audio(renderer, &buffer, &result) == OOA_OK && result.filter_tail &&
          result.start_sample == first_sample + au_samples + decoder_tail &&
          result.output_frames == tail && result.delay_samples == delay);
    CHECK(std::ranges::all_of(pcm, [](float x) { return std::isfinite(x) && x != untouched; }));
    CHECK(std::ranges::any_of(pcm, [](float x) { return std::abs(x) > 1e-6f; }));
    CHECK(api.renderer_drain(renderer, &result) == OOA_END);
    CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_INVALID_STATE);
    api.renderer_destroy(renderer);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(ooa_get_api(1, 6, sizeof(api), &api) == OOA_OK);
    CHECK(!supports(OOA_CAP_REALTIME));
    CHECK(supports(OOA_CAP_OAMD_PREPARE) == supports(OOA_CAP_OAMD_RENDER));
    ooa_render_plan* plan{};
    if (!supports(OOA_CAP_OAMD_PREPARE)) {
        CHECK(api.render_plan_create(&plan) == OOA_UNSUPPORTED && !plan);
        return 0;
    }
    fail_next = true;
    plan = reinterpret_cast<ooa_render_plan*>(1);
    CHECK(api.render_plan_create(&plan) == OOA_OUT_OF_MEMORY && !plan && !fail_next);
    CHECK(api.render_plan_create(&plan) == OOA_OK && plan);
    if (!supports(OOA_CAP_JOC)) {
        api.render_plan_destroy(plan);
        return 0;
    }
    CHECK(argc == 2);
    const auto frames = decode(argv[1]);
    auto config = view<ooa_render_config>();
    config.profile = OOA_OAMD_PROFILE;
    config.sample_rate = 48000;
    config.epoch = epoch;
    config.native_profile_known = 1;
    config.native_profile = OOA_NATIVE_RENDER_OOA_ROOM_V1;
    std::vector<Block> blocks;
    const auto prepare = [&](uint32_t channels) {
        ooa_renderer *serial{}, *ahead{};
        CHECK(api.renderer_create(&config, &serial) == OOA_OK);
        CHECK(api.renderer_create(&config, &ahead) == OOA_OK);
        if (config.layout == OOA_STEREO) invalidation(ahead, plan, frames, config);
        for (auto* frame : frames) {
            auto& block = blocks.emplace_back();
            block.channels = channels;
            block.profile = config.native_profile;
            block.prepare(serial, ahead, frame, frame == frames.back());
        }
        api.renderer_destroy(ahead);
        api.renderer_destroy(serial);
    };
    struct Layout { uint32_t preset, channels; };
    constexpr Layout layouts[]{{OOA_STEREO, 2}, {OOA_5_1, 6}, {OOA_5_1_2_TOP_SIDE, 8}, {OOA_5_1_2_TOP_FRONT, 8},
                               {OOA_5_1_4, 10}, {OOA_5_1_6, 12}, {OOA_7_1, 8}, {OOA_7_1_2_TOP_SIDE, 10},
                               {OOA_7_1_4, 12}, {OOA_7_1_6, 14}, {OOA_9_1, 10}, {OOA_9_1_2_TOP_SIDE, 12},
                               {OOA_9_1_4, 14}, {OOA_9_1_6, 16}};
    for (const auto [layout, channels] : layouts) {
        config.layout = layout;
        prepare(channels);
    }
    binaural(config, plan, frames);
    {
        std::array<ooa_speaker, max_outputs> speakers{};
        for (uint32_t i = 0; i < speakers.size(); ++i)
            speakers[i] = {sizeof(ooa_speaker), OOA_CUSTOM, i + 1, 1, 360. * i / max_outputs - 180, 0, 1};
        config.layout = OOA_LAYOUT_CUSTOM;
        config.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
        config.speakers = {speakers.data(), max_outputs, sizeof(ooa_speaker)};
        prepare(max_outputs);
    }
    api.render_plan_destroy(plan);
    for (auto* frame : frames) api.frame_release(frame);

    // All producer handles have gone away. Replay each plan twice, tail first.
    std::thread consumer([&] {
        for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
            it->execute(true);
            it->execute(false);
        }
    });
    consumer.join();
    for (const auto& block : blocks) api.render_plan_destroy(block.plan);
}
