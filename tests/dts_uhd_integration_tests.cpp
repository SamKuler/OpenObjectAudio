// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/transport.h>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_object_stream.hpp"
#include "fixtures/dts_uhd_pbr.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
namespace fixture = dts_uhd_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr std::uint64_t epoch = 0x100000007;
constexpr std::int64_t start = -123;
constexpr double right_gain = 23170.0 / 32768; // TS 103 491 §5.2.2.1, index 54.

// Each authored pair of periods carries the same two waveform identities.
// At tick 512 the sources swap sides, move to the surrounds or rise to
// the top-side pair. Channel 1 mirrors channel 0 about the median plane.
enum class Route { cross, surround, top_side };

struct Targets {
    SpeakerRole channel0, channel1;
    CartesianPosition position0;
};

Targets targets(Route route, unsigned index) {
    using enum SpeakerRole;
    constexpr double cos30 = 0.8660254037844386;
    if (route == Route::surround) index %= 1024; // Repeated front/surround AU pairs.
    if (index < 512) return {front_right, front_left, {0.5, cos30, 0}};
    if (route == Route::cross) return {front_left, front_right, {-0.5, cos30, 0}};
    if (route == Route::top_side) return {top_side_right, top_side_left, {cos30, 0, 0.5}};
    return {surround_right, surround_left, {0.9396926207859084, -0.3420201433256687, 0}};
}

std::vector<std::shared_ptr<const SceneFrame>> decode(Route route, fixture::Rate rate) {
    auto bytes = fixture::frame(route == Route::surround ? 512 : 1024, route == Route::top_side, rate);
    if (route == Route::surround) {
        const auto next = fixture::surround_update(rate);
        bytes.insert(bytes.end(), next.begin(), next.end());
    }
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    std::vector<std::shared_ptr<const SceneFrame>> scenes;
    std::span<const std::uint8_t> input{bytes};
    auto at = start;
    while (!input.empty()) {
        const auto directory = probe.probe_frame(input, true);
        if (directory.status != DtsProbeStatus::frame_ready)
            throw std::runtime_error(std::string(directory.error));
        CHECK(directory.consumed_bytes && directory.consumed_bytes <= input.size());
        const auto scene = decoder.decode(directory.frame, epoch, at);
        if (!scene) throw std::runtime_error(std::string(scene.error));
        scenes.push_back(scene.frame);
        input = input.subspan(directory.consumed_bytes);
        at += directory.frame.samples;
    }
    return scenes;
}

double pcm(unsigned channel, unsigned index) {
    return fixture::sample(channel, index) / 32768.0;
}

void check_sources(const SceneFrame& scene, unsigned offset, unsigned length, Route route, unsigned rate, unsigned multiplier) {
    const auto& data = scene.data();
    CHECK(data.info.epoch == epoch && data.info.sample_rate == rate);
    CHECK(data.info.start_sample == start + offset && data.info.sample_count == length);
    CHECK(data.elements.size() == 2 && data.planes.size() == 2);
    for (unsigned channel : {0u, 1u}) {
        // Object 7 (left at t=0) points at channel 1. Object 11 points at 0.
        const ElementId id{1u + 256u * (channel ? 7u : 11u)};
        const auto element = std::ranges::find(data.elements, id, &SceneElement::id);
        CHECK(element != data.elements.end());
        const auto& object = std::get<MonoObject>(element->content);
        CHECK(object.signal == SignalId{1u + 3u * 256u + channel});
        const auto period = 512 * multiplier;
        CHECK(object.updates.size() + 1 == length / period);
        for (unsigned n = 1; n <= object.updates.size(); ++n)
            CHECK(std::get<PhysicalRamp>(object.updates[n - 1]).begin_sample == start + offset + n * period);
        const auto* plane = scene.plane(object.signal);
        CHECK(plane && plane->samples.size() == length);
        for (unsigned i = 0; i < length; ++i) {
            const auto index = offset + i;
            CHECK(plane->samples[i] == pcm(channel, index));
            const auto at = start + index;
            const auto& step = std::get<PhysicalRamp>(motion_at(object, at));
            const auto state = sample_physical(step, at);
            const auto expected = targets(route, index / multiplier).position0;
            CHECK(std::abs(state.position.x - (channel ? -expected.x : expected.x)) < 1e-12);
            CHECK(std::abs(state.position.y - expected.y) < 1e-12);
            CHECK(std::abs(state.position.z - expected.z) < 1e-12);
            CHECK(state.gain == (channel ? 1.0 : right_gain));
        }
    }
}

#ifdef OOA_TEST_EAR_RENDERER
// Each authored direction coincides with an installed speaker. The expected
// signal is the original PCM times the single authored object gain.
void render(const std::vector<std::shared_ptr<const SceneFrame>>& scenes, Route route,
            LayoutPreset preset, unsigned rate, unsigned multiplier, unsigned muted_samples = 0) {
    const auto layout = make_layout(preset);
    auto setup = EarRenderer::create(layout, rate, epoch);
    CHECK(setup.renderer && setup.renderer->supports_objects());
    unsigned index = 0;
    for (const auto& scene : scenes) {
        const auto result = setup.renderer->process(*scene);
        CHECK(result.audio && result.audio->planes.size() == layout.size());
        const auto& audio = *result.audio;
        CHECK(audio.info.start_sample == start + index);
        CHECK(audio.info.sample_count == scene->data().info.sample_count);
        for (const auto& plane : audio.planes) CHECK(plane.size() == audio.info.sample_count);
        for (unsigned i = 0; i < audio.info.sample_count; ++i, ++index) {
            const auto target = targets(route, index / multiplier);
            for (std::size_t c = 0; c < layout.size(); ++c) {
                const auto role = layout[c].role;
                double expected = 0;
                if (index >= muted_samples) {
                    if (role == target.channel1) expected = pcm(1, index);
                    if (role == target.channel0) expected = pcm(0, index) * right_gain;
                }
                CHECK(std::abs(audio.planes[c][i] - expected) < 1e-6);
            }
        }
    }
    CHECK(index == (route == Route::surround ? scenes.size() * 512 : 1024) * multiplier);
}
#endif

void clock_test(fixture::Rate codes, unsigned rate, unsigned multiplier) {
    const auto step = 512 * multiplier;
    const auto crossing = decode(Route::cross, codes);
    CHECK(crossing.size() == 1);
    check_sources(*crossing[0], 0, 2 * step, Route::cross, rate, multiplier);
    const auto surrounds = decode(Route::surround, codes);
    CHECK(surrounds.size() == 2);
    check_sources(*surrounds[0], 0, step, Route::surround, rate, multiplier);
    check_sources(*surrounds[1], step, step, Route::surround, rate, multiplier);
    const auto heights = decode(Route::top_side, codes);
    CHECK(heights.size() == 1);
    check_sources(*heights[0], 0, 2 * step, Route::top_side, rate, multiplier);
#ifdef OOA_TEST_EAR_RENDERER
    for (auto layout : {LayoutPreset::stereo, LayoutPreset::surround_5_1,
                        LayoutPreset::itu_2_5_0, LayoutPreset::surround_7_1_2_top_side})
        render(crossing, Route::cross, layout, rate, multiplier);
    for (auto layout : {LayoutPreset::surround_5_1, LayoutPreset::itu_2_5_0})
        render(surrounds, Route::surround, layout, rate, multiplier);
    for (auto layout : {LayoutPreset::surround_5_1_2_top_side, LayoutPreset::surround_7_1_2_top_side})
        render(heights, Route::top_side, layout, rate, multiplier);
#endif
}

void longest_frame(fixture::Rate codes, unsigned rate, unsigned multiplier) {
    // All eight metadata periods must retain their original tick positions
    // while the scene spans the full number of PCM samples.
    const auto bytes = fixture::frame(4096, false, codes);
    const auto directory = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready && directory.consumed_bytes == bytes.size());
    const auto decoded = DtsUhdSceneDecoder{}.decode(directory.frame, epoch, start);
    CHECK(decoded && decoded.metadata.duration_ticks == 4096 && decoded.metadata.sources.size() == 2);
    for (const auto& source : decoded.metadata.sources) {
        CHECK(source.points.size() == 8);
        for (unsigned n = 0; n < 8; ++n) CHECK(source.points[n].tick_offset == 512 * n);
    }
    check_sources(*decoded.frame, 0, 4096 * multiplier, Route::cross, rate, multiplier);
}

void clock_boundaries() {
    constexpr fixture::Rate rate{2, 2, 14};
    const auto bytes = fixture::frame(512, false, rate);
    const auto update = fixture::surround_update(rate);
    DtsUhdDirectoryProbe probe;
    const auto first = probe.probe_frame(bytes, true);
    const auto next = probe.probe_frame(update, true);
    CHECK(first.status == DtsProbeStatus::frame_ready && next.status == DtsProbeStatus::frame_ready);
    CHECK(!next.frame.sync_frame && next.frame.frame_duration == 512 && next.frame.samples == 2048);

    // A predictive AU must start at the next PCM sample. A failed
    // prediction loses its history, even if retried at the right offset.
    DtsUhdSceneDecoder decoder;
    CHECK(decoder.decode(first.frame, epoch, start));
    const auto discontinuity = decoder.decode(next.frame, epoch, start + 512);
    CHECK(!discontinuity && discontinuity.stage == DtsUhdSceneStage::timeline);
    CHECK(decoder.decode(next.frame, epoch, start + 2048).error == "dts_uhd_scene_sync_required");
    auto inconsistent = first.frame;
    --inconsistent.samples;
    CHECK(decoder.decode(inconsistent, epoch, start).error == "invalid_dts_uhd_scene_interval");

    // TS 103 491 §6.4.6.8 permits an 8x FTOC multiplier. The scene
    // decoder rejects that clock before inspecting any audio payload.
    const auto fast = uhd_fixture::frame(true, {fixture::metadata(512)}, {}, true, 512, 2, 3);
    const auto directory = DtsUhdDirectoryProbe{}.probe_frame(fast, true);
    CHECK(directory.status == DtsProbeStatus::frame_ready && directory.frame.sample_rate == 384000);
    const auto rejected = decoder.decode(directory.frame, epoch, start);
    CHECK(!rejected && rejected.stage == DtsUhdSceneStage::timeline && rejected.error == "unsupported_dts_uhd_object_clock");
}

void waiting_contract() {
    // No XLL payload is due yet, but the FTOC still identifies the codec
    // and the metadata still governs which adjustments are legal.
    const auto packet = fixture::pbr::units().front();
    auto parsed = DtsUhdDirectoryProbe{}.probe_frame(packet, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready && parsed.frame.pbr->muted);
    const DtsUhdAdjustment request{7, 3};
    DtsUhdSceneDecoder adjusted({}, DtsUhdIndexWidth::automatic, DtsUhdScale::strict, {},
        DtsUhdNewPoints::strict, DtsUhdBedOrder::strict, {&request, 1});
    CHECK(adjusted.decode(parsed.frame, epoch, start).error == "dts_uhd_adjustment_not_interactive");
    const auto reject = [&](std::string_view reason) {
        const auto result = DtsUhdSceneDecoder{}.decode(parsed.frame, epoch, start);
        CHECK(!result && result.stage == DtsUhdSceneStage::audio && result.error == reason);
    };
    parsed.frame.audio.front().id = 1;
    reject("unsupported_dts_uhd_audio_codec");
    parsed.frame.audio.front().id = 0x41;
    reject("missing_dts_uhd_xll_header");
    parsed.frame.audio.front().id = 0x40;
    parsed.frame.audio.back().id = 2;
    reject("unsupported_dts_uhd_xll_chunk");
    parsed.frame.audio.clear();
    reject("missing_dts_uhd_xll_header");
}

// A restart must discard both the partial carrier period and XLL audio
// prefetched on the previous timeline. Decode at the receiver's clock,
// retaining the original sync AU as the host's absolute sample origin.
void receive_scene(const std::vector<fixture::Bytes>& packets, unsigned rate, unsigned multiplier, bool fefe) {
    ooa_transport_api_v1 api{};
    CHECK(ooa_transport_get_api(1, 8, sizeof(api), &api) == OOA_TRANSPORT_OK);
    ooa_transport* sender{};
    ooa_transport_receiver* receiver{};
    const auto create = fefe ? api.create_dts_uhd_fefe : api.create_dts_uhd;
    CHECK(create(8, 4, 2, &sender) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(sender, 4) == OOA_TRANSPORT_OK);
    CHECK(api.create_dts_receiver(&receiver) == OOA_TRANSPORT_OK);
    constexpr unsigned frames = 4 * 512, bytes = frames * 8 * 2;
    std::vector<std::uint8_t> wire(packets.size() * bytes);
    std::vector<ooa_transport_delivery> blocks(packets.size());
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const auto& packet = packets[i];
        ooa_transport_sequence seq{};
        CHECK(api.push_sequence(sender, packet.data(), static_cast<uint32_t>(packet.size()), &seq) == OOA_TRANSPORT_OK);
        CHECK(api.read_output(sender, wire.data() + i * bytes, bytes, &blocks[i]) == OOA_TRANSPORT_OK);
        CHECK(blocks[i].byte_count == bytes && blocks[i].first_carrier_frame == i * frames);
    }
    api.destroy(sender);

    const unsigned step = 512 * multiplier;
    const unsigned audible[]{3, 4, 5, 6};
    const auto check_packet = [&](const ooa_transport_access_unit& unit, unsigned first, unsigned pos,
                                  DtsUhdDirectoryProbe& probe, DtsUhdSceneDecoder& decoder) {
        CHECK(!unit.pause_carrier_frames && !unit.first_gap_samples);
        CHECK(unit.mapping == (fefe ? OOA_TRANSPORT_DTS_IV_FEFE : OOA_TRANSPORT_DTS_IV_RAW));
        CHECK(unit.carrier_channels == 8 && unit.bursts_per_au == 4);
        CHECK(unit.carrier_rate_hz == 192000 && unit.carrier_frames == frames);
        CHECK(unit.first_carrier_frame == (pos - first) * frames);
        const auto offset = first * step + unit.first_carrier_frame * rate / unit.carrier_rate_hz;
        CHECK(offset == pos * step && unit.carrier_frames * rate == unit.carrier_rate_hz * step);
        const std::span payload(unit.bytes, unit.byte_count);
        CHECK(std::ranges::equal(payload, packets[pos]));
        const auto parsed = probe.probe_frame(payload, true);
        CHECK(parsed.status == DtsProbeStatus::frame_ready && parsed.consumed_bytes == unit.byte_count);
        const auto decoded = decoder.decode(parsed.frame, epoch, start + static_cast<std::int64_t>(offset));
        CHECK(decoded && parsed.frame.pbr);
        CHECK(probe.waiting_for_xll() == (pos < audible[first / 2]));
        if (pos < audible[first / 2]) {
            CHECK(parsed.frame.pbr->muted && decoded.frame->data().planes.empty());
        } else {
            CHECK(!parsed.frame.pbr->muted);
            check_sources(*decoded.frame, pos * step, step, Route::surround, rate, multiplier);
        }
    };
    ooa_transport_access_unit au{};
    for (unsigned first : {0u, 2u, 4u, 6u}) {
        // Interrupt acquisition with a pending pause, one fragment
        // of the next AU and part of the following preamble.
        constexpr std::uint8_t pause[48]{0x72, 0xf8, 0x1f, 0x4e, 3, 0, 32, 0, 0x50, 4};
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts(receiver, wire.data(), bytes, &au) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts(receiver, pause, sizeof(pause), &au) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(receiver, wire.data() + bytes, bytes / 4 + 5, &au) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);

        DtsUhdDirectoryProbe probe;
        DtsUhdSceneDecoder decoder;
        auto pos = first;
        auto tail = std::span(wire).subspan(first * bytes);
        while (!tail.empty()) {
            const auto offer = std::min<std::size_t>(tail.size(), 1021);
            const auto status = api.receive_dts(receiver, tail.data(), static_cast<uint32_t>(offer), &au);
            CHECK(au.consumed_bytes && au.consumed_bytes <= offer);
            tail = tail.subspan(au.consumed_bytes);
            if (status == OOA_TRANSPORT_NEED_INPUT) continue;
            CHECK(status == OOA_TRANSPORT_OK && pos < packets.size());
            check_packet(au, first, pos, probe, decoder);
            ++pos;
        }
        CHECK(pos == packets.size());
        CHECK(api.receive_dts(receiver, nullptr, 0, &au) == OOA_TRANSPORT_END);
    }

    // AU 6 carries the complete current XLL frame and all but the
    // final DWORD of AU 7. The second common header ends in burst 2
    // or 3 depending on the coding rate. Check its last complete LE16 word.
    const auto prefetched = DtsUhdDirectoryProbe{}.probe_frame(packets[6], true);
    CHECK(prefetched.frame.pbr && prefetched.frame.pbr->buffered_bytes >= 16);
    const auto second = packets[6].size() - prefetched.frame.pbr->buffered_bytes;
    const auto part = packets[6].size() / 4;
    CHECK(packets[6].size() % 4 == 0);
    const auto crc = second + 15;
    const auto index = crc / part * (bytes / 4) + 8 + ((crc % part + (fefe ? 12 : 1)) ^ 1);
    const auto at = static_cast<std::uint32_t>((index | 1) + 1);
    auto* block = wire.data() + 6 * bytes;
    for (bool damaged : {true, false}) {
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        if (damaged) block[index] ^= 1;
        CHECK(api.receive_dts(receiver, block, at - 1, &au) == OOA_TRANSPORT_NEED_INPUT);
        const auto status = api.receive_dts(receiver, block + at - 1, 1, &au);
        CHECK(!au.bytes && !au.byte_count && au.consumed_bytes == 1);
        if (damaged) {
            CHECK(status == OOA_TRANSPORT_REJECTED && au.byte_offset == 0);
            block[index] ^= 1;
            continue;
        }
        CHECK(status == OOA_TRANSPORT_NEED_INPUT);
        DtsUhdDirectoryProbe probe;
        DtsUhdSceneDecoder decoder;
        CHECK(api.receive_dts(receiver, block + at, bytes - at, &au) == OOA_TRANSPORT_OK);
        check_packet(au, 6, 6, probe, decoder);
        CHECK(api.receive_dts(receiver, block + bytes, bytes, &au) == OOA_TRANSPORT_OK);
        check_packet(au, 6, 7, probe, decoder);
    }

    // Enter in the last two bursts of a preceding AU 6, followed by
    // predictive AU 7. Lose 17 bytes inside the next run's second burst
    // of AU 2 or 4. The following prediction cannot restart the decoder.
    constexpr unsigned prefix = bytes + bytes / 4 + 13, lost = 17;
    for (unsigned damaged : {2u, 4u}) {
        const auto cut = wire.begin() + damaged * bytes + bytes / 4 + 31;
        fixture::Bytes capture(wire.end() - prefix, wire.end());
        capture.insert(capture.end(), wire.begin(), cut);
        capture.insert(capture.end(), cut + lost, wire.end());
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        auto tail = std::span(capture);
        ooa_transport_sync_unit sync{};
        const auto next = [&] {
            for (;;) {
                const auto offer = std::min<std::size_t>(tail.size(), 1021);
                const auto status = api.receive_dts_sync(receiver, offer ? tail.data() : nullptr,
                                                         static_cast<uint32_t>(offer), &sync);
                CHECK(sync.unit.consumed_bytes <= offer);
                tail = tail.subspan(sync.unit.consumed_bytes);
                if (status != OOA_TRANSPORT_NEED_INPUT) return status;
                CHECK(offer && sync.unit.consumed_bytes == offer);
            }
        };
        for (unsigned segment : {0u, 1u}) {
            // Discard the old XLL prefetch and motion history. AU 4 waits
            // until AU 5, whereas AU 6 already carries its own XLL data.
            DtsUhdDirectoryProbe probe;
            DtsUhdSceneDecoder decoder;
            const auto first = segment ? damaged + 2 : 0u;
            const auto end = segment ? packets.size() : damaged;
            const auto skipped = segment ? 2 * bytes - lost : prefix;
            for (auto pos = first; pos < end; ++pos) {
                CHECK(next() == OOA_TRANSPORT_OK);
                CHECK(sync.segment_index == segment);
                CHECK(sync.unit.byte_offset == prefix + pos * bytes - segment * lost);
                CHECK(sync.discarded_bytes == (pos == first ? skipped : 0u));
                check_packet(sync.unit, first, pos, probe, decoder);
            }
        }
        CHECK(next() == OOA_TRANSPORT_END && tail.empty() && !sync.discarded_bytes);
    }

    // Drop a complete queue delivery. Both adjacent IEC sequences remain
    // intact. Losing AU 4 also leaves prediction 5 without a sync frame.
    constexpr std::uint64_t origin = 0x10000002b;
    struct Gap { unsigned drop, resume; };
    for (const auto [drop, resume] : {Gap{3, 4}, Gap{4, 6}, Gap{5, 6}}) {
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        ooa_transport_timed_unit timed{};
        for (unsigned segment : {0u, 1u}) {
            DtsUhdDirectoryProbe probe;
            DtsUhdSceneDecoder decoder;
            const auto begin = segment ? drop + 1 : 0u;
            const auto first = segment ? resume : 0u;
            const auto end = segment ? packets.size() : drop;
            for (auto pos = begin; pos < end; ++pos) {
                auto block = blocks[pos];
                block.first_carrier_frame += origin;
                const auto status = api.receive_dts_timed(receiver, wire.data() + pos * bytes, &block, &timed);
                const auto& sync = timed.sync;
                CHECK(sync.unit.consumed_bytes == bytes);
                if (pos < first) {
                    CHECK(status == OOA_TRANSPORT_NEED_INPUT);
                    continue;
                }
                CHECK(status == OOA_TRANSPORT_OK && sync.segment_index == segment);
                CHECK(timed.capture_first_carrier_frame == origin + pos * frames);
                CHECK(timed.missing_carrier_frames == (pos == resume ? frames : 0u));
                CHECK(sync.unit.byte_offset == (pos - segment) * bytes);
                CHECK(sync.discarded_bytes == (pos == resume ? (resume - begin) * bytes : 0u));
                check_packet(sync.unit, first, pos, probe, decoder);
            }
        }
        CHECK(api.receive_dts_timed(receiver, nullptr, nullptr, &timed) == OOA_TRANSPORT_END);
        CHECK(!timed.missing_carrier_frames && !timed.sync.discarded_bytes);
    }
    api.destroy_receiver(receiver);
}

void buffered_scene(fixture::Rate codes, unsigned rate, unsigned multiplier) {
    // The marker arrives in AU 1 and delays playback for two AUs. The
    // current AU's metadata continues to predict through all three waits.
    const auto packets = fixture::pbr::units(codes);
    CHECK(packets.size() == 8);
    for (bool fefe : {false, true}) receive_scene(packets, rate, multiplier, fefe);
    const unsigned step = 512 * multiplier;
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
    std::vector<std::shared_ptr<const SceneFrame>> scenes;
    for (unsigned au = 0; au < packets.size(); ++au) {
        const auto parsed = probe.probe_frame(packets[au], au + 1 == packets.size());
        CHECK(parsed.status == DtsProbeStatus::frame_ready && parsed.consumed_bytes == packets[au].size());
        CHECK(parsed.frame.pbr && parsed.frame.pbr->muted == (au < 3));
        CHECK(probe.waiting_for_xll() == (au < 3));
        const auto decoded = decoder.decode(parsed.frame, epoch, start + au * step);
        CHECK(decoded && decoded.presentation_index == 0 && decoded.presentation_mask == 1);
        CHECK(decoded.metadata.sources.size() == 2 && decoded.metadata.properties.size() == 2);
        for (const auto& source : decoded.metadata.sources) {
            CHECK(source.active && source.points.size() == 1);
            const auto angle = au % 2 ? 110 : 30;
            CHECK(source.points.front().azimuth_degrees == (source.object_id == 7 ? -angle : angle));
        }
        scenes.push_back(decoded.frame);
        if (au < 3) {
            const auto& data = decoded.frame->data();
            CHECK(data.info.sample_rate == rate && data.info.sample_count == step);
            CHECK(data.info.epoch == epoch && data.info.start_sample == start + au * step);
            CHECK(decoded.waveform_count == 0 && data.planes.empty() && data.elements.empty());
        } else {
            CHECK(decoded.waveform_count == 2);
            check_sources(*decoded.frame, au * step, step, Route::surround, rate, multiplier);
        }
    }
#ifdef OOA_TEST_EAR_RENDERER
    render(scenes, Route::surround, LayoutPreset::surround_5_1, rate, multiplier, 3 * step);
#endif
}

} // namespace

int main() try {
    // TS 103 491 Table 6-14 clock codes and TS 102 114 Table 8-5 XLL rates.
    clock_test({0, 0, 2}, 32000, 1);
    clock_test({1, 0, 6}, 44100, 1);
    clock_test({2, 0, 12}, 48000, 1);
    clock_test({0, 1, 3}, 64000, 2);
    clock_test({1, 1, 7}, 88200, 2);
    clock_test({2, 1, 13}, 96000, 2);
    clock_test({0, 2, 4}, 128000, 4);
    clock_test({1, 2, 8}, 176400, 4);
    clock_test({2, 2, 14}, 192000, 4);
    longest_frame({2, 1, 13}, 96000, 2);
    longest_frame({2, 2, 14}, 192000, 4);
    clock_boundaries();
    waiting_contract();
    buffered_scene({2, 0, 12}, 48000, 1);
    buffered_scene({2, 2, 14}, 192000, 4);
    // An XLL set at 48 kHz cannot supply the 96 kHz declared by the directory.
    const auto mismatch = fixture::frame(512, false, {2, 1, 12});
    const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(mismatch, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready);
    const auto rejected = DtsUhdSceneDecoder{}.decode(parsed.frame, epoch, 0);
    CHECK(!rejected && rejected.stage == DtsUhdSceneStage::audio);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
