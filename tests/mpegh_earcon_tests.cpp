// SPDX-License-Identifier: Apache-2.0
#include <ooa/mpegh_earcon.hpp>

#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

void mono() {
    // Self-authored complete MHAS packets. The first signed sample begins
    // 30 bits into PCMDATA. The attenuation code belongs to PCMCONFIG.
    constexpr std::uint8_t stream[]{
        0xe1, 0x9f, 0xf8, 0x00, 0x00, 0x37, 0xf8, 0x04, 0x01, 0x00, 0xb0, 0x10,
        0xe1, 0xbf, 0xf8, 0x00, 0x00, 0x37, 0xf8, 0x06, 0x00, 0x18, 0xc0, 0x17, 0x59, 0xe0,
        0xe1, 0x5f, 0xf8, 0x00, 0x00, 0x37, 0xf8, 0x02, 0x80, 0x00,
        0xe1, 0xdf, 0xf8, 0x00, 0x00, 0x37, 0xf8, 0x0e, 0x00, 0x00, 0x00, 0x16,
        0x00, 0x03, 0xff, 0xfc, 0x00, 0x00, 0x00, 0x05, 0xff, 0xfc,
    };
    MpeghEarcons reader;
    for (std::size_t pos = 0; pos < sizeof(stream);) {
        const auto result = probe_mhas_packet(Bytes(stream).subspan(pos), true);
        CHECK(result.status == MhasStatus::packet_ready);
        const auto event = reader.push(result.packet, pos);
        CHECK(event.error.empty());
        pos += result.consumed_bytes;
        if (pos != sizeof(stream)) {
            CHECK(!event.pcm && !reader.finish().empty());
            continue;
        }
        CHECK(event.pcm && event.pcm->last);
        const auto& pcm = *event.pcm;
        CHECK(pcm.sample_rate == 48000 && pcm.channels == 1 && pcm.frames == 5);
        CHECK(pcm.info_offset == 0 && pcm.config_offset == 12 && pcm.data_offset == 36);
        CHECK(pcm.signal_ids[0] == 0 && pcm.speakers[0] == 2);
        CHECK(pcm.loudness_code == 93 && pcm.attenuation_code == 158);
        CHECK(pcm.samples == std::vector<std::int16_t>({-32768, -1, 0, 1, 32767}));
    }
    CHECK(reader.finish().empty());
}

// Active L/R signals with IDs 37 and 5. Per-frame attenuation precedes the
// 16-bit sample count, placing the first interleaved sample at bit 45.
constexpr std::uint8_t info[]{0x03, 0x4a, 0xb0, 0x01, 0x0a, 0xb0, 0x08};
constexpr std::uint8_t config[]{0x02, 0x18, 0xc9, 0x42, 0xae, 0xc0};
constexpr std::uint8_t data[]{
    0x02, 0x94, 0x2b, 0x00, 0x00, 0x24, 0x00, 0x03, 0xff, 0xf8, 0x00,
    0x0f, 0xff, 0xf8, 0x00, 0x00, 0x91, 0xa5, 0xd4, 0xca, 0xb3, 0xc0,
};
constexpr std::uint8_t end_marker[]{0x80, 0};
constexpr std::uint8_t frame[]{0x80};

void stereo() {
    MpeghEarcons reader;
    CHECK(reader.push({19, 2049, 8, info}, 0).error.empty());
    CHECK(reader.push({20, 2049, 8, config}, 15).error.empty());
    CHECK(reader.push({17, 1, 3, end_marker}, 29).error.empty()); // Main-stream trim.
    const auto first = reader.push({21, 2049, 8, data}, 34);
    CHECK(first.pcm && !first.pcm->last && first.pcm->attenuation_code == 96);
    CHECK(!reader.finish().empty());
    CHECK(reader.push({2, 17, 3, frame}, 64).error.empty()); // Auxiliary frame.
    CHECK(!reader.push({19, 2049, 8, info}, 68).error.empty());
    CHECK(reader.push({2, 1, 2, frame}, 68).error.empty());

    auto changed = std::to_array(info);
    changed[4] = 0x0c; // A different right signal ID.
    CHECK(!reader.push({19, 2049, 8, changed}, 71).error.empty());
    CHECK(reader.push({19, 2049, 8, info}, 71).error.empty());
    auto gain = std::to_array(config);
    gain[4] = 0x96; // Configuration loudness changed without an end marker.
    CHECK(!reader.push({20, 2049, 8, gain}, 86).error.empty());
    CHECK(reader.push({20, 2049, 8, config}, 86).error.empty());
    CHECK(reader.push({17, 2049, 8, end_marker}, 100).error.empty());
    auto second = std::to_array(data);
    second[2] = 0x29;
    second[3] = 0x60; // Per-frame attenuation can change.
    const auto last = reader.push({21, 2049, 8, second}, 110);
    CHECK(last.pcm && last.pcm->last && last.pcm->attenuation_code == 44);
    second.fill(0);
    const auto& pcm = *last.pcm;
    CHECK(pcm.channels == 2 && pcm.frames == 4 && pcm.config_offset == 86);
    CHECK(pcm.signal_ids[0] == 37 && pcm.signal_ids[1] == 5);
    CHECK(pcm.speakers[0] == 0 && pcm.speakers[1] == 1);
    CHECK(pcm.samples == std::vector<std::int16_t>({-32768, 32767, 1, -1, 0, 0x1234, -0x4567, 0x5678}));
    CHECK(first.pcm->samples == pcm.samples && reader.finish().empty());
}

void no_attenuation() {
    // Bit 37 starts a single stereo pair, with no gain code before the frame size.
    constexpr std::uint8_t cfg[]{0x02, 0x18, 0xc9, 0x42, 0xae, 0x80};
    constexpr std::uint8_t pair[]{0x02, 0x94, 0x28, 0x00, 0x0c, 0x00, 0x03, 0xff, 0xf8};
    MpeghEarcons reader;
    CHECK(reader.push({19, 2049, 8, info}, 0).error.empty());
    CHECK(reader.push({20, 2049, 8, cfg}, 15).error.empty());
    CHECK(reader.push({17, 2049, 8, end_marker}, 29).error.empty());
    const auto event = reader.push({21, 2049, 8, pair}, 39);
    CHECK(event.pcm && !event.pcm->attenuation_code);
    CHECK(event.pcm->samples == std::vector<std::int16_t>({-32768, 32767}));
}

void fixed_tail() {
    constexpr std::uint8_t cfg[]{0x02, 0x18, 0x49, 0x42, 0xae, 0xc0};
    constexpr std::uint8_t trim[]{0x83, 0xff}; // Retain the first of 1024 pairs.
    // Samples start at bit 29, immediately after the per-frame gain.
    constexpr std::array<std::uint8_t, 4 + 4 * 1024> pcm{
        0x02, 0x94, 0x2b, 0x04, 0x00, 0x03, 0xff, 0xf8};
    MpeghEarcons reader;
    CHECK(reader.push({19, 2049, 8, info}, 0).error.empty());
    CHECK(reader.push({20, 2049, 8, cfg}, 15).error.empty());
    CHECK(reader.push({17, 2049, 8, trim}, 29).error.empty());
    // Even a dry read must account for the whole transmitted tail. Retry
    // with the complete payload after the short packet has been rejected.
    CHECK(!reader.validate({21, 2049, 11, Bytes(pcm).first(8)}, 39).empty());
    const auto event = reader.push({21, 2049, 11, pcm}, 39);
    CHECK(event.pcm && event.pcm->last && event.pcm->attenuation_code == 96);
    CHECK(event.pcm->frames == 1 && event.pcm->fixed_frames == 1024);
    CHECK(event.pcm->samples == std::vector<std::int16_t>({-32768, 32767}));
    CHECK(reader.finish().empty());
}

void malformed() {
    MpeghEarcons reader;
    const auto reject = [&](std::uint16_t type, Bytes bytes) {
        const auto event = reader.push({type, 2049, 8, bytes}, 0);
        CHECK(!event.error.empty() && !event.pcm);
    };
    reject(20, config);
    reject(21, data);
    reject(19, Bytes(info).first(6));
    auto duplicate = std::to_array(info);
    duplicate[4] = 0x4a;
    reject(19, duplicate);
    CHECK(reader.push({19, 2049, 8, info}, 0).error.empty());
    CHECK(!reader.push({2, 1, 2, frame}, 15).error.empty());
    auto other = std::to_array(config);
    other[1] = 0x20; // 44.1 kHz.
    reject(20, other);
    reject(20, Bytes(config).first(5));
    CHECK(reader.push({20, 2049, 8, config}, 15).error.empty());
    constexpr std::uint8_t trim[]{0x80, 1};
    reject(17, trim);
    CHECK(reader.push({17, 2049, 8, end_marker}, 29).error.empty());
    reject(17, end_marker);
    reject(21, Bytes(data).first(5)); // Incomplete variable frame size.
    reject(21, Bytes(data).first(sizeof(data) - 1));
    auto wrong = std::to_array(data);
    wrong[1] = 0x15; // Right signal first.
    reject(21, wrong);
    std::vector<std::uint8_t> extra(std::begin(data), std::end(data));
    extra.push_back(0);
    reject(21, extra);
    CHECK(reader.push({21, 2049, 8, data}, 39).pcm.has_value());
    CHECK(reader.finish().empty());
}
} // namespace

int main() try {
    mono();
    stereo();
    no_attenuation();
    fixed_tail();
    malformed();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
