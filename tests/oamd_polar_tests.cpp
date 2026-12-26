// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>
#include "fixtures/oamd_render_stream.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace ooa;
using Role = SpeakerRole;
using Error = OamdRenderError;
constexpr auto polar = OamdRenderProfile::ooa_polar_v1;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + " " #expr); } while (false)

// truehd_render.objects encodes LFE followed by one unsnapped point. Both
// start at 0 dB with trim disabled. Comments give coarse room coordinates.
using Payload = std::array<std::uint8_t, 12>;
constexpr Payload left{0x03, 0x88, 0x58, 0x00, 0x04, 0x42, 0x03, 0xf0, 0x08, 0x00, 0x40, 0x02}; // 0,31,0
constexpr Payload inner{0x03, 0x88, 0x58, 0x00, 0x04, 0x42, 0x7b, 0xf0, 0x08, 0x00, 0x40, 0x02}; // 15,31,0
constexpr Payload centre{0x03, 0x88, 0x58, 0x00, 0x04, 0x42, 0xfb, 0xf0, 0x08, 0x00, 0x40, 0x02}; // 31,31,0
constexpr Payload upper{0x03, 0x88, 0x58, 0x00, 0x04, 0x42, 0x00, 0x1f, 0x08, 0x00, 0x40, 0x02}; // 0,0,15
constexpr Payload screen{0x03, 0x88, 0x58, 0x00, 0x04, 0x42, 0x03, 0xf0, 0x40, 0x00, 0x40, 0x02}; // left, screen only

std::shared_ptr<const JocBoundFrame> bound_frame(const Payload& bytes) {
    const auto decoded = OamdDecoder{}.decode({bytes, 0, bytes.size() * 8});
    CHECK(decoded.error == OamdError::none);
    test::Stream stream;
    stream.submit(decoded.frame);
    return stream.take(1536);
}

Speaker feed(unsigned id, double azimuth, double elevation = 0, double distance = 1) {
    return {Role::custom, PolarPosition{azimuth, elevation, distance}, id};
}

OamdRenderConfig config(SpeakerLayout layout) {
    return {.target = std::move(layout), .sample_rate = 48000, .epoch = 7, .profile = polar};
}

void check_mix(const JocBoundFrame& frame, const SpeakerLayout& layout, const std::vector<double>& gains) {
    auto setup = OamdRenderer::create(config(layout));
    CHECK(setup.renderer && setup.renderer->render_profile() == polar);
    const auto result = setup.renderer->process(frame);
    CHECK(result.error == Error::none && result.audio);
    const auto& out = *result.audio;
    CHECK(out.info.start_sample == -577 && out.info.sample_count == 1536);
    CHECK(out.layout.size() == layout.size() && out.planes.size() == gains.size() && gains.size() == layout.size());
    const auto point = frame.audio.row(0), low = frame.audio.lfe();
    CHECK(*std::ranges::max_element(point.subspan(577)) > .01f && *std::ranges::min_element(low.subspan(577)) < -.01f);
    for (std::size_t c = 0; c < layout.size(); ++c) {
        CHECK(out.layout[c].role == layout[c].role && out.layout[c].custom_id == layout[c].custom_id);
        CHECK(out.planes[c].size() == point.size());
        for (std::size_t n = 0; n < point.size(); ++n) {
            const double expected = n < 577 ? 0 : layout[c].role == Role::lfe ? low[n] : gains[c] * point[n];
            CHECK(std::abs(out.planes[c][n] - expected) < 2e-7);
        }
    }
}

void directions() {
    // A disabled upper speaker cannot change the direction of a lower ray.
    constexpr Payload lower{0x03, 0x88, 0x58, 0, 4, 0x42, 0xf8, 0x0f, 0x40, 0, 0x40, 2};
    auto below = bound_frame(lower);
    check_mix(*below, {feed(1, 0), feed(2, 0, -45)}, {0, 1});
    check_mix(*below, {feed(1, 0), feed(2, 0, -45), feed(3, 0, 45)}, {0, 1, 0});

    // The cuboid corner (-1,1,1) lies outside the unit ball. The two
    // coincident rays share power equally despite different distances.
    const double elevation = std::atan(1 / std::numbers::sqrt2) * 180 / std::numbers::pi;
    const double half = std::numbers::sqrt2 / 2;
    const SpeakerLayout room{feed(81, -45, elevation), {Role::lfe}, feed(4, 45, elevation),
                             feed(12, 45, -elevation), feed(2, 45, elevation, 3), feed(9, 133)};
    check_mix(*bound_frame(upper), room, {0, 0, half, 0, half, 0});
    check_mix(*bound_frame(left), {feed(7, -127, 21)}, {1});

    // On the left-right diameter the distances to the two unit speakers
    // are 15/31 and 47/31. Inverse-square gains have ratio 47² : 15².
    SpeakerLayout pair{feed(31, 90), {Role::lfe}, feed(7, -90)};
    const double norm = std::hypot(47 * 47, 15 * 15);
    const auto inside = bound_frame(inner);
    check_mix(*inside, pair, {47 * 47 / norm, 0, 15 * 15 / norm});
    check_mix(*bound_frame(left), pair, {1, 0, 0});
    std::ranges::reverse(pair);
    check_mix(*inside, pair, {15 * 15 / norm, 0, 47 * 47 / norm});

    // The screen restriction excludes both the exact left ray and the
    // elevated speaker. A retry on the same timeline can use all zones.
    const auto restricted = bound_frame(screen);
    check_mix(*restricted, {feed(2, 90), feed(3, 13), feed(5, 0, 37), feed(7, -155)}, {0, 1, 0, 0});
    auto setup = OamdRenderer::create(config(pair));
    CHECK(setup.renderer);
    CHECK(setup.renderer->process(*restricted).error == Error::empty_zone);
    CHECK(setup.renderer->process(*inside).audio);
}

SpeakerLayout large_room() {
    SpeakerLayout room;
    for (int i = 0; i < 61; ++i)
        room.push_back(feed(100 + i, (137 * i) % 351 - 175, (19 * i) % 77 - 38));
    room.push_back(feed(3, 45));
    room.push_back({Role::lfe});
    room.push_back(feed(1, -45));
    return room;
}

void capacity() {
    auto room = large_room();
    // At the listener all 63 full-range directions carry equal energy.
    check_mix(*bound_frame(centre), room, std::vector<double>(64, 1 / std::sqrt(63.)));
    room.push_back(feed(999, 0, 90));
    for (const auto& invalid : {room, SpeakerLayout{{Role::lfe}}, SpeakerLayout{feed(2, 17), feed(2, -29)}}) {
        const auto setup = OamdRenderer::create(config(invalid));
        CHECK(setup.error == Error::invalid_layout && !setup.renderer);
    }
}

// truehd_render.timeline interrupts the first of two 65-step ramps at
// step 32. The active L, LFE and R feeds occupy the final three ports.
void truehd(const char* path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file);
    const std::vector<std::uint8_t> input{std::istreambuf_iterator<char>(file), {}};
    auto setup = TruehdRenderer::create(config(large_room()));
    CHECK(setup.renderer);
    unsigned total = 0;
    std::span<const std::uint8_t> bytes(input);
    while (!bytes.empty()) {
        const auto block = setup.renderer->push(bytes);
        CHECK(block.consumed_bytes && block.consumed_bytes <= bytes.size());
        bytes = bytes.subspan(block.consumed_bytes);
        if (block.status == TruehdStatus::need_input) continue;
        CHECK(block.status == TruehdStatus::unit_ready && block.channels == 64 && block.epoch == 7);
        CHECK(block.output_sample == 65520 + total && block.frames == (total == 320 ? 33 : 40));
        for (unsigned n = 0; n < block.frames; ++n, ++total) {
            const double in = std::clamp((total - 86.) / 65, 0., 1.);
            const double out = std::clamp(total - 54., 0., 32.) / 65 * (1 - in);
            for (unsigned c = 0; c < 61; ++c) CHECK(block.planes[c][n] == 0);
            CHECK(std::abs(block.planes[61][n] + 96 * out / 512) < 1e-7);
            CHECK(std::abs(block.planes[62][n] - 64 * out / 512) < 1e-7);
            CHECK(std::abs(block.planes[63][n] - (32 + total / 40) * in / 512) < 1e-7);
        }
    }
    CHECK(total == 353 && setup.renderer->finish().status == TruehdStatus::end);
}
} // namespace

int main(int argc, char** argv) try {
    CHECK(argc >= 2);
    directions();
    capacity();
    truehd(argv[1]);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
