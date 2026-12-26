// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_seek.hpp>
#include "fixtures/dts_xxch.hpp"

#include <array>
#include <iostream>

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

ooa_dts_config reader() {
    ooa_dts_config input{};
    input.struct_size = sizeof(input);
    input.presentation = OOA_DTS_NATIVE_HRA_V1;
    input.input_mode = OOA_ACCESS_UNIT;
    input.start_sample = -73;
    return input;
}

void exercise(ooa_render_config config, unsigned tick, unsigned signals, auto packet) {
    const auto input = reader();
    std::array<dts_fixture::Bytes, 4> packets;
    ooa::DtsHdSeekIndex index(config, input, tick, packets.size());
    CHECK(index.sample_rate() == config.sample_rate && index.channels() == 8);
    std::vector<float> sequential;
    const auto offset = [](unsigned i) { return UINT64_C(0x200000020) + 4096 * i; };
    for (unsigned i = 0; i < packets.size(); ++i) {
        packets[i] = packet(i);
        const auto info = index.append(offset(i), packets[i], [&](auto& result, auto pcm, unsigned first, unsigned n) {
            CHECK(first == 0 && n == tick && result.start_sample == input.start_sample + i * tick);
            sequential.insert(sequential.end(), pcm.begin(), pcm.end());
        });
        CHECK(info.sample_count == tick && info.signal_count == signals);
    }
    index.finish();
    CHECK(index.frames() == packets.size() * tick && index.checkpoints() == packets.size());
    // The AMODE 8 source carries seven signals on the same 7.1 bus.
    // Its centre output stays silent across every filter checkpoint.
    std::array<bool, 8> active{};
    for (std::size_t i = 0; i < sequential.size(); ++i) active[i % 8] |= sequential[i] != 0;
    CHECK(std::ranges::count(active, true) == signals && active[2] == (signals == 8));

    // Each clone starts at its own AU, including the QMF and LFE histories.
    std::uint64_t epoch = config.epoch;
    const auto replay = [&](unsigned start, unsigned count) {
        unsigned next = start / tick, cursor = start;
        const auto cost = index.read(start, count, ++epoch, [&](auto at, auto bytes) {
            CHECK(next < packets.size() && at == offset(next) && bytes.size() == packets[next].size());
            std::ranges::copy(packets[next++], bytes.begin());
        }, [&](auto& result, auto pcm, unsigned first, unsigned n) {
            CHECK(result.epoch == epoch && result.start_sample + first == input.start_sample + cursor);
            const auto block = pcm.subspan(first * 8, n * 8);
            CHECK(std::ranges::equal(block, std::span(sequential).subspan(cursor * 8, n * 8)));
            cursor += n;
        });
        CHECK(cursor == start + count && cost.decoder_preroll_frames == 0 && cost.preroll_frames == start % tick);
    };
    replay(4 * tick - 1, 1);
    replay(tick + 3, 2 * tick - 2);
    try {
        replay(4 * tick - 1, 2);
        throw std::runtime_error("accepted range beyond the last HRA frame");
    } catch (const std::out_of_range&) {}
    replay(2 * tick - 1, 2);
}
} // namespace

int main() try {
    ooa_render_config config{};
    config.struct_size = sizeof(config);
    config.profile = OOA_SCENE_PROFILE;
    config.layout = OOA_7_1;
    using namespace dts_fixture;
    for (auto layer : {XxchLayer::none, XxchLayer::x96}) {
        const unsigned tick = layer == XxchLayer::x96 ? 1024 : 512;
        config.sample_rate = layer == XxchLayer::x96 ? 96000 : 48000;
        exercise(config, tick, 8, [layer](unsigned i) { return embedded_xxch(layer, {.scale = 55 - i}); });
        exercise(config, tick, 7, [layer](unsigned i) {
            constexpr XxchPrimary quad{8, 4, 0x606, 0x802};
            return quad.packet(false, true, layer, i % 2 ? RearCoding::reversed : RearCoding::pair);
        });
    }
    config.layout = OOA_BINAURAL;
    try {
        ooa::DtsHdSeekIndex index(config, reader());
        throw std::runtime_error("accepted 96 kHz HRA for scene binaural rendering");
    } catch (const std::invalid_argument&) {}
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
