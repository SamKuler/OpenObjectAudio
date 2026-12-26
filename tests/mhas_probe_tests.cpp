// SPDX-License-Identifier: Apache-2.0
#include <ooa/mhas_probe.hpp>
#include <ooa/mpegh_stream.hpp>
#include <ooa/bit_reader.hpp>

#include <array>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

void incomplete(Bytes prefix) {
    const auto partial = probe_mhas_packet(prefix);
    CHECK(partial.status == MhasStatus::need_input);
    CHECK(partial.required_bytes > prefix.size());
    CHECK(partial.consumed_bytes == 0 && partial.error.empty() && partial.packet.payload.empty());
    const auto final = probe_mhas_packet(prefix, true);
    CHECK(final.status == MhasStatus::error);
    CHECK(final.consumed_bytes == 0 && !final.error.empty() && final.packet.payload.empty());
}

void sequence() {
    // Opaque test bodies. A sync pattern inside the frame belongs to its payload.
    constexpr std::uint8_t stream[]{
        0xc0, 0x01, 0xa5,
        0x28, 0x02, 0x0b, 0x19,
        0x68, 0x01, 0x80,
        0x48, 0x05, 0xc0, 0x01, 0xa5, 0x00, 0xaa,
        0x58, 0x70, 0x02, 0x00, 0xbb,
        0x00, 0x00,
    };
    struct Expected {
        unsigned type, label, header, payload;
    };
    constexpr Expected packets[]{
        {6, 0, 2, 1}, {1, 1, 2, 2}, {3, 1, 2, 1}, {2, 1, 2, 5}, {2, 17, 3, 2}, {0, 0, 2, 0},
    };
    Bytes input(stream);
    for (const auto& [type, label, header, payload] : packets) {
        const auto total = header + payload;
        for (unsigned size = 1; size < total; ++size) incomplete(input.first(size));
        for (const auto& result : {probe_mhas_packet(input.first(total)), probe_mhas_packet(input, true)}) {
            CHECK(result.status == MhasStatus::packet_ready && result.error.empty());
            CHECK(result.consumed_bytes == total);
            CHECK(result.packet.type == type && result.packet.label == label);
            CHECK(result.packet.header_bytes == header && result.packet.payload.size() == payload);
            CHECK(result.packet.payload.data() == input.data() + header);
        }
        input = input.subspan(total);
    }
    CHECK(input.empty());
    CHECK(probe_mhas_packet(input).status == MhasStatus::need_input);
    const auto end = probe_mhas_packet(input, true);
    CHECK(end.status == MhasStatus::end && end.consumed_bytes == 0 && end.error.empty());
}

void escaped_fields() {
    auto packet = [](std::initializer_list<std::uint8_t> header, unsigned type,
                     std::uint64_t label, std::size_t length) {
        std::vector<std::uint8_t> bytes(header);
        const auto packet_size = header.size() + length;
        bytes.resize(packet_size + 1, 0x5a);
        bytes.back() = 0xcc;
        for (std::size_t i = 1; i <= header.size(); ++i) incomplete(Bytes(bytes).first(i));
        CHECK(probe_mhas_packet(Bytes(bytes).first(header.size())).required_bytes == packet_size);
        incomplete(Bytes(bytes).first(packet_size - 1));
        const auto result = probe_mhas_packet(bytes);
        CHECK(result.status == MhasStatus::packet_ready && result.consumed_bytes == packet_size);
        CHECK(result.packet.type == type && result.packet.label == label);
        CHECK(result.packet.header_bytes == header.size());
        CHECK(result.packet.payload.size() == length && result.packet.payload.back() == 0x5a);
    };
    // Last value before an escape, first value after it, and maximal label.
    packet({0x58, 0x00, 0x01}, 2, 3, 1);
    packet({0xff, 0xdf, 0xf0, 0x01}, 261, 257, 1);
    packet({0xff, 0xe0, 0x1f, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x01}, 262, 258, 1);
    packet({0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf8, 0x01}, 517, 4'294'967'553ULL, 1);
    packet({0xe0, 0x27, 0xfe}, 8, 0, 2046);
    packet({0xe0, 0x27, 0xff, 0x00, 0x00, 0x00}, 8, 0, 2047);
    packet({0xe0, 0x27, 0xff, 0x00, 0x00, 0x0c}, 8, 0, 2059);
    packet({0xe0, 0x27, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x49}, 8, 0, 16'779'335);

    std::array<std::uint8_t, 15> max_header;
    max_header.fill(0xff);
    for (std::size_t i = 1; i <= max_header.size(); ++i) incomplete(Bytes(max_header).first(i));
    packet({0xe0, 0xb8, 0x68, 0x01}, 12, 16, 1);
    packet({0xe1, 0xbf, 0xf8, 0x00, 0x00, 0x37, 0xf8, 0x01}, 20, 2049, 1);
}

void control_payloads() {
    // All these types use the 11-bit type field and label zero. A valid
    // following sync must never complete an undersized control field.
    auto control = [](unsigned type, Bytes body, bool valid) {
        const auto header = 0xe00000U | ((type - 7) << 13) | body.size();
        std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(header >> 16),
                                        static_cast<std::uint8_t>(header >> 8),
                                        static_cast<std::uint8_t>(header)};
        bytes.insert(bytes.end(), body.begin(), body.end());
        const auto packet_size = bytes.size();
        bytes.insert(bytes.end(), {0xc0, 0x01, 0xa5});
        for (bool at_end : {false, true}) {
            const auto result = probe_mhas_packet(bytes, at_end);
            CHECK(result.status == (valid ? MhasStatus::packet_ready : MhasStatus::error));
            CHECK(result.consumed_bytes == (valid ? packet_size : 0));
            CHECK(result.packet.payload.size() == (valid ? body.size() : 0));
        }
        if (valid) incomplete(Bytes(bytes).first(packet_size - 1));
    };
    constexpr std::uint8_t crc[]{0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    struct Crc { unsigned type, size; };
    for (auto [type, size] : {Crc{9, 2}, Crc{10, 4}, Crc{15, 3}, Crc{16, 5}}) {
        control(type, Bytes(crc).first(size - 1), false);
        control(type, Bytes(crc).first(size), true);
        control(type, Bytes(crc).first(size + 1), false);
    }

    constexpr std::uint8_t short_value[]{0x80, 0x01, 0x00, 0x00, 0x00};
    constexpr std::uint8_t medium_value[]{0xff, 0xff, 0x00, 0x00, 0x00};
    constexpr std::uint8_t long_value[]{0xff, 0xff, 0xff, 0xff, 0xff, 0x01, 0x02, 0x03, 0x04};
    for (unsigned type : {7U, 14U}) {
        control(type, Bytes(short_value).first(1), false);
        control(type, Bytes(short_value).first(2), true);
        control(type, short_value, false);
        control(type, Bytes(medium_value).first(2), false);
        control(type, medium_value, true);
        control(type, Bytes(long_value).first(5), false);
        control(type, Bytes(long_value).first(8), type == 7);
        control(type, long_value, type == 14);
    }
    control(14, {}, false);
    control(14, Bytes(crc).first(1), true); // Fullness field absent.
    control(14, Bytes(crc).first(2), false);
}

void malformed() {
    auto reject = [](std::initializer_list<std::uint8_t> bytes) {
        for (bool at_end : {false, true}) {
            const auto result = probe_mhas_packet(bytes, at_end);
            CHECK(result.status == MhasStatus::error && !result.error.empty());
            CHECK(result.consumed_bytes == 0 && result.packet.payload.empty());
        }
    };
    reject({0xc8, 0x01, 0xa5}); // Sync with nonzero label.
    reject({0xc0, 0x00});
    reject({0xc0, 0x02}); // Impossible sync length, even before the payload arrives.
    reject({0xc0, 0x01, 0x5a, 0xc0, 0x01, 0xa5});
    reject({0xe0, 0x00, 0x03}); // Sync gap cannot have a three-byte field.
    reject({0xe0, 0x40, 0x01}); // CRC16 cannot fit in the declared byte.
    reject({0xe0, 0xe7, 0xff, 0x00, 0x00, 0x00}); // Oversized buffer info, header only.
    reject({0xe1, 0x48, 0x00}); // Audio truncation always carries two bytes.
    reject({0xe1, 0x48, 0x01});
    reject({0xe1, 0x48, 0x03});
    reject({0xe1, 0x4f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
    reject({0x08, 0x00}); // Fill with nonzero label.
    reject({0x20, 0x01, 0x0b});
    reject({0x40, 0x01, 0x80});
    reject({0x60, 0x01, 0x80});
    reject({0x28, 0x00});
    reject({0x48, 0x00});
    reject({0x68, 0x00});
    reject({0xe0, 0xb8, 0x70, 0x01, 0x80}); // Interaction on a substream.
    reject({0xe1, 0xbf, 0xf8, 0x00, 0x00, 0x37, 0xf0, 0x01, 0x80}); // PCM label 2048.
}

// Self-authored structural vectors. The coded audio packets exercise
// independence and association only, with no compressed signal body.
constexpr std::uint8_t stereo[]{0x0b, 0x19, 0x00, 0x80, 0x02, 0x02, 0x00};
constexpr std::uint8_t mixed[]{
    // CICP 19 reference, a CPE on explicit speakers 0 and 1, one object SCE.
    // Embedded MAE starts at a non-byte boundary. Group 1 has position
    // controls, group 5 has a discrete member, preset 17 selects group 5.
    0x0d, 0x21, 0x44, 0xc2, 0x03, 0x42, 0x00, 0x09, 0x00, 0xd0, 0x00, 0x21,
    0xf8, 0xac, 0x08, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x88, 0x70, 0x30, 0x01,
    0x78, 0x00, 0x00, 0x00, 0x04, 0x43, 0x80, 0x02, 0x09, 0xb0, 0x81, 0x0a,
    0x14, 0x31, 0x38, 0x05, 0xf0, 0x0a, 0x04, 0x10, 0x3c, 0x00, 0x02, 0x00,
    0x08, 0x00,
};

MpeghEvent configuration(Bytes bytes) {
    MpeghStream stream;
    for (std::size_t n = 1; n < bytes.size(); ++n) {
        const auto bad = stream.push({1, 1, 2, bytes.first(n)}, 0);
        CHECK(!bad.error.empty() && !bad.config && !bad.scene);
    }
    const auto result = stream.push({1, 1, 2, bytes}, 0);
    CHECK(result.error.empty() && result.config);
    return result;
}

void signal_groups() {
    const auto event = configuration(mixed);
    const auto& c = *event.config;
    CHECK(c.profile_level == 13 && c.frame_length_index == 1 && c.receiver_delay_compensation);
    CHECK(c.sample_rate == 44100 && c.reference_layout.cicp == 19 && c.reference_layout.speaker_count == 12);
    CHECK(c.elements == 2 && c.groups.size() == 2);
    CHECK(c.groups[0].type == 0 && c.groups[0].signals == 2 && c.groups[0].layout);
    CHECK(c.groups[0].layout->type == 1 && c.groups[0].layout->speakers == std::vector<unsigned>({0, 1}));
    CHECK(c.groups[1].type == 1 && c.groups[1].signals == 1 && !c.groups[1].layout);
    CHECK(c.config_extensions == std::vector<unsigned>{3} && event.scene);
    const auto& s = *event.scene;
    CHECK(s.main_stream && !s.id && s.groups.size() == 2 && s.max_element_id == 2);
    CHECK(s.groups[0].id == 1 && s.groups[0].allow_position && s.groups[0].allow_gain);
    CHECK(s.groups[0].members == std::vector<unsigned>({0, 1}));
    CHECK(s.groups[1].id == 5 && s.groups[1].members == std::vector<unsigned>{2});
    CHECK(s.switch_groups.size() == 1 && s.switch_groups[0].id == 6);
    CHECK(s.switch_groups[0].members == std::vector<unsigned>({1, 5}));
    CHECK(s.switch_groups[0].allow_on_off && s.switch_groups[0].default_on && s.switch_groups[0].default_group == 5);
    CHECK(s.presets.size() == 1 && s.presets[0].id == 17 && s.presets[0].kind == 7);
    const auto& conditions = s.presets[0].conditions;
    CHECK(conditions.size() == 1 && conditions[0].on && conditions[0].reference_id == 5);
    CHECK(!conditions[0].switch_group && s.data_types == std::vector<unsigned>{14});

    // Explicit frequency, an unknown element with default length, one
    // object, mono SAOC downmix and four HOA transport signals.
    constexpr std::uint8_t transport[]{
        0x07, 0xf8, 0x03, 0x96, 0xc1, 0x01, 0x84, 0x40, 0x81, 0x01, 0x63, 0x47,
        0xee, 0x23, 0xff, 0x00, 0x00, 0xff, 0x80, 0x02, 0x00, 0x80, 0x5f, 0x71,
        0x1f, 0xf0, 0x1a, 0x50,
    };
    const auto t = *configuration(transport).config;
    CHECK(t.sample_rate == 29400 && t.groups.size() == 3 && t.elements == 5);
    CHECK(t.groups[1].type == 2 && t.groups[1].layout && t.groups[1].layout->cicp == 1);
    CHECK(t.groups[2].type == 3 && t.groups[2].signals == 4 && !t.groups[2].layout);
    CHECK(t.element_extensions == std::vector<unsigned>{128});
    CHECK(t.config_extensions == std::vector<unsigned>({128, 0}));

    // Enhanced noise filling, both SBR extra fields and MPS212.
    constexpr std::uint8_t sbr[]{
        0x06, 0x93, 0x00, 0x80, 0x02, 0x02, 0x3f, 0xff, 0x20, 0xfc, 0x99, 0x55,
        0x59, 0x31, 0x10,
    };
    const auto pair = *configuration(sbr).config;
    CHECK(pair.sample_rate == 38400 && pair.frame_length_index == 3 && pair.elements == 1);
    constexpr std::uint8_t shifted[]{0x0b, 0x19, 0, 0xc0, 4, 0x12, 4, 0};
    CHECK(configuration(shifted).config->groups.front().signals == 3); // CPE occupies 0 and 2.
}

void loudspeakers() {
    constexpr std::uint8_t precise[]{
        0x0d, 0x21, 0x62, 0x60, 0x30, 0x4d, 0x5c, 0x83, 0x80, 0x10, 0x44, 0x00, 0x04, 0x00,
    };
    const auto layout = configuration(precise).config->reference_layout;
    CHECK(layout.type == 2 && !layout.cicp && layout.speaker_count == 5 && layout.positions.size() == 3);
    CHECK(layout.positions[0].cicp == 0 && layout.positions[0].symmetric);
    CHECK(layout.positions[1].cicp == 2 && !layout.positions[1].symmetric);
    const auto& right = layout.positions[2];
    CHECK(!right.cicp && right.azimuth == -32 && right.elevation == -43 && right.lfe && right.symmetric);
    constexpr std::uint8_t coarse[]{0x0d, 0x21, 0x60, 0x0c, 0x80, 0, 0, 0};
    const auto back = configuration(coarse).config->reference_layout.positions.at(0);
    CHECK(back.azimuth == 180 && back.elevation == 35 && !back.lfe && !back.symmetric);
    constexpr std::uint8_t contribution[]{0x0d, 0x21, 0x70, 0x80, 0x04, 0x04, 0};
    const auto unpositioned = configuration(contribution).config->reference_layout;
    CHECK(unpositioned.type == 3 && unpositioned.speaker_count == 2 && unpositioned.positions.empty());
}

void invalid_configuration() {
    auto reject = [](std::initializer_list<std::uint8_t> bytes) {
        CHECK(!MpeghStream{}.push({1, 1, 2, bytes}, 0).error.empty());
    };
    reject({0x0b, 0x69, 0, 0x80, 2, 2, 0}); // Reserved rate index.
    reject({0x0b, 0x1f, 0, 0x80, 2, 2, 0}); // Reserved frame length.
    reject({0x0b, 0x19, 0x80, 0x80, 2, 2, 0}); // Reserved bit.
    reject({0x0b, 0x19, 0, 0x80, 2, 2, 0, 0}); // Extra byte after alignment.
    reject({0x0d, 0x21, 0x60, 0x60, 0x20, 0, 0, 0}); // Pair in one speaker slot.
    reject({0x0d, 0x21, 0x60, 0x04, 0xa0, 0, 0, 0}); // 185 degrees.
    reject({0x0d, 0x21, 0x40, 0x40, 2, 2, 0}); // Stereo on a mono layout.
    reject({0x0d, 0x21, 0x40, 0x80, 2, 0, 0}); // One SCE for two signals.
    reject({0x0d, 0x21, 0x40, 0x80, 2, 0x12, 0, 0}); // CPE and SCE for two signals.
    reject({0x0d, 0x21, 0x40, 0x81, 0, 0, 0}); // Undefined group type.
    reject({0x0d, 0x21, 0x70, 0x80, 0x80, 0, 0}); // Object in contribution mode.
    reject({0x0b, 0x19, 0, 0xc0, 4, 0x12, 5, 0}); // Shift beyond the third speaker.
    reject({0x0b, 0x19, 0, 0x82, 2, 0, 0x80, 0x89, 2, 0, 0}); // Shift to a different signal group.

    // Table 3 applies outside the LC decoder too. Only the first FILL
    // declaration has zero config length and clear payload fragmentation.
    constexpr std::uint8_t fill[]{6, 0x19, 0, 0x80, 2, 0x16, 0, 0x20, 0};
    CHECK(configuration(fill).config->fill_elements.size() == 1);
    reject({6, 0x19, 0, 0x80, 2, 0x16, 0, 0xa0, 0});
    reject({6, 0x19, 0, 0x80, 2, 0x16, 2, 0x52, 0xa0, 0});

    // A following extension cannot lend bytes to a truncated embedded ASI.
    std::vector<std::uint8_t> short_scene(std::begin(mixed), std::end(mixed));
    short_scene[11] = 0x29;
    short_scene[13] = 0xa4;
    short_scene[49] = 0x08;
    short_scene.push_back(0);
    CHECK(!MpeghStream{}.push({1, 1, 2, short_scene}, 0).error.empty());
}

void metadata_lifetime() {
    // Two extensions before three CPEs. OAM and HOA have default
    // lengths 1 and 2. The frame prefixes stop before the core audio.
    constexpr std::uint8_t cfg[]{
        0x0c, 0x19, 0x00, 0x82, 0x42, 0xc6, 0x8d, 0x46, 0x01, 0xc8, 0xdd,
        0x60, 0x32, 0x2b, 0x30, 0x89, 0x80, 0x04, 0x01, 0x00, 0x40, 0x00,
    };
    constexpr std::uint8_t head[]{0xf7, 0x97, 0x3f, 0x48, 0x00};
    constexpr std::uint8_t tail[]{0x68, 0xce, 0x84, 0xa4, 0x00};
    constexpr std::uint8_t whole[]{0xff, 0xf0};
    const auto config = inspect_mpegh_config(cfg);
    CHECK(config.config.has_value());
    MpeghMetadataAssembler reader;
    const auto frame = [&](Bytes data) {
        return reader.frame(0, data, inspect_mpegh_frame(data, *config.config));
    };

    auto header = std::to_array(cfg);
    auto bytes = std::to_array(head);
    CHECK(reader.configure(0, *config.config, header).empty());
    const auto first = frame(bytes);
    CHECK(first.error.empty() && first.fragments.size() == 2 && first.payloads.empty());
    header.fill(0);
    bytes.fill(0);
    CHECK(reader.configure(0, *config.config, cfg).empty());
    // The last bit of HOA is missing. Retrying the AU must still find
    // both open blocks, without a duplicate OAM suffix or a clock jump.
    const auto bad = frame(Bytes(tail).first(4));
    CHECK(!bad.error.empty() && bad.payloads.empty());
    const auto done = frame(tail);
    CHECK(done.error.empty() && done.au == 1 && done.payloads.size() == 2 && reader.finish().empty());

    CHECK(frame(head).error.empty() && !reader.finish().empty());
    reader.reset();
    CHECK(reader.finish().empty() && !frame(tail).error.empty());
    CHECK(reader.configure(0, *config.config, cfg).empty());
    CHECK(!frame(tail).error.empty());
    const auto fresh = frame(whole);
    CHECK(fresh.error.empty() && fresh.au == 0 && fresh.payloads.size() == 1);
    CHECK(fresh.payloads[0].bytes == std::vector<std::uint8_t>{0xfe});
    CHECK(done.payloads[0].type == 5 && done.payloads[0].bytes == std::vector<std::uint8_t>({0xf2, 0x19}));
    CHECK(done.payloads[1].type == 7 && done.payloads[1].bytes == std::vector<std::uint8_t>({0x7e, 0x90, 0x09, 0x48}));
}

void associations() {
    MpeghStream stream;
    const auto push = [&](std::initializer_list<std::uint8_t> bytes, std::uint64_t offset) {
        const auto packet = probe_mhas_packet(bytes, true);
        CHECK(packet.status == MhasStatus::packet_ready && packet.consumed_bytes == bytes.size());
        return stream.push(packet.packet, offset);
    };
    CHECK(!push({0x48, 0x01, 0x80}, 0).error.empty());
    CHECK(stream.push({1, 1, 2, mixed}, 0).scene.has_value());
    CHECK(push({0x38, 0x70, 0x07, 0x0b, 0x19, 0, 0x80, 2, 2, 0}, 52).config.has_value());
    const auto sub = push({0x78, 0x70, 0x02, 0x02, 0x08}, 62);
    CHECK(sub.scene && !sub.scene->main_stream && sub.scene->element_offset == 3 && sub.scene->max_element_id == 4);
    CHECK(push({0xe1, 0x48, 0x02, 0x80, 0x60}, 67).truncation.has_value());
    CHECK(!stream.finish().empty());
    CHECK(!push({0xe1, 0x48, 0x02, 0x80, 0x01}, 72).error.empty());
    CHECK(!stream.push({1, 2, 2, stereo}, 72).error.empty());
    const auto other = push({0x58, 0x70, 0x01, 0x00}, 72);
    CHECK(other.config_offset == 52 && other.scene_offset == 62 && !other.independent && !other.truncation);
    CHECK(!stream.finish().empty());
    CHECK(push({0xe0, 0x48, 0x02, 0, 0}, 76).error.empty()); // CRC16 label 1.
    CHECK(!push({0x58, 0x70, 0x01, 0x00}, 81).error.empty());
    const auto first = push({0x48, 0x01, 0x80}, 81);
    CHECK(first.independent && first.scene_offset == 0 && first.truncation && first.truncation->active);
    CHECK(!first.truncation->from_begin && first.truncation->samples == 96 && stream.finish().empty());
    CHECK(!push({0x48, 0x01, 0}, 84).truncation);
    CHECK(!push({0x30, 0x02, 0x0b, 0x19}, 87).error.empty()); // Failed switch keeps the last config.
    CHECK(push({0x48, 0x01, 0}, 87).scene_offset == 0);
    CHECK(stream.push({1, 2, 2, stereo}, 90).config.has_value());
    CHECK(!push({0x48, 0x01, 0}, 99).error.empty()); // Retired main label.
    const auto changed = push({0x50, 0x01, 0x80}, 99);
    CHECK(changed.config_offset == 90 && !changed.scene_offset && !changed.truncation);
    constexpr std::uint8_t short_trim[]{0x80};
    CHECK(!stream.push({17, 2, 3, short_trim}, 102).error.empty());
    CHECK(!push({0xe1, 0x50, 0x02, 0xc0, 0}, 102).error.empty()); // Reserved bit.
    CHECK(push({0xe0, 0x70, 0x04, 0, 0, 0, 0}, 102).error.empty()); // CRC32 label 2.
    CHECK(!stream.finish().empty());
}

void scene_errors() {
    MpeghStream stream;
    CHECK(stream.push({1, 1, 2, mixed}, 0).config.has_value());
    constexpr std::uint8_t scene[]{
        0x81, 0x01, 0xe0, 0x00, 0x00, 0x00, 0x11, 0x0e, 0x06, 0x00, 0x2f, 0x00,
        0x00, 0x00, 0x00, 0x88, 0x70, 0x00, 0x41, 0x36, 0x10, 0x21, 0x42, 0x86,
        0x27, 0x00, 0xbe, 0x01, 0x40, 0x82, 0x07, 0x80, 0x00, 0x40, 0x01, 0x00,
    };
    for (std::size_t n = 1; n < sizeof(scene); ++n)
        CHECK(!stream.push({3, 1, 2, Bytes(scene).first(n)}, 52).error.empty());
    const auto reject = [&](unsigned index, std::uint8_t value) {
        auto body = std::to_array(scene);
        body[index] = value;
        CHECK(!stream.push({3, 1, 2, body}, 52).error.empty());
    };
    auto overflow = std::to_array(scene);
    overflow[8] = 0x07;
    overflow[9] = 0xfc; // Two contiguous member IDs cannot start at 127.
    CHECK(!stream.push({3, 1, 2, overflow}, 52).error.empty());
    reject(10, 0x0f); // Duplicate group ID.
    reject(16, 0x60); // Different gain limits for members of one switch.
    reject(22, 0x43); // Default group is not a member of the switch.
    reject(33, 0x80); // Data set extends into the element limit.
    constexpr std::uint8_t duplicate_conditions[]{
        0x81, 0x01, 0xe0, 0x00, 0x00, 0x00, 0x11, 0x0e, 0x06, 0x00, 0x2f, 0x00,
        0x00, 0x00, 0x00, 0x88, 0x70, 0x00, 0x41, 0x36, 0x10, 0x21, 0x42, 0x86,
        0x27, 0x10, 0x20, 0xbe, 0x01, 0x40, 0x82, 0x07, 0x80, 0x00, 0x40, 0x01,
        0x00,
    };
    CHECK(!stream.push({3, 1, 2, duplicate_conditions}, 52).error.empty());
    constexpr std::uint8_t frame[]{0x80};
    CHECK(stream.push({2, 1, 2, frame}, 52).scene_offset == 0);
    CHECK(stream.push({3, 1, 2, scene}, 55).scene.has_value());
    CHECK(stream.push({2, 1, 2, frame}, 93).scene_offset == 55);
    // Data set 8 selects switch 6 instead of a group, then defines
    // another condition on group 5 for downmix 3.
    constexpr std::uint8_t extended[]{
        0x81, 0x01, 0xe0, 0x00, 0x00, 0x00, 0x11, 0x0e, 0x06, 0x00, 0x2f, 0x00,
        0x00, 0x00, 0x00, 0x88, 0x70, 0x00, 0x41, 0x36, 0x10, 0x21, 0x42, 0x86,
        0x27, 0x00, 0xde, 0x01, 0x40, 0x82, 0x06, 0x00, 0x01, 0x38, 0x41, 0x80,
        0x28, 0x01, 0x00,
    };
    const auto updated = stream.push({3, 1, 2, extended}, 96);
    CHECK(updated.scene && updated.scene->data_types == std::vector<unsigned>{8});
    const auto& condition = updated.scene->presets.at(0).conditions.at(0);
    CHECK(condition.switch_group && condition.reference_id == 6);
}

void switch_constraints() {
    // Each switch member covers one mono signal group. A single stereo
    // group with the same total signal count cannot supply this switch.
    constexpr std::uint8_t two_mono[]{0x0b, 0x19, 0, 0x42, 0, 0, 8, 0, 0};
    constexpr std::uint8_t valid[]{
        0x81, 1, 0xc0, 0x10, 0, 0xb0, 4, 8, 0x43, 0x84, 8, 0x20, 0x20, 0, 0x20,
    };
    MpeghStream stream;
    CHECK(stream.push({1, 1, 2, stereo}, 0).config.has_value());
    CHECK(!stream.push({3, 1, 2, valid}, 9).error.empty());
    CHECK(stream.push({1, 2, 2, two_mono}, 9).config.has_value());
    CHECK(stream.push({3, 2, 2, valid}, 20).scene.has_value());
    auto disabled = std::to_array(valid);
    disabled[2] = 0x40;
    CHECK(!stream.push({3, 2, 2, disabled}, 37).error.empty());
    const auto reject = [&](std::initializer_list<std::uint8_t> bytes) {
        CHECK(!stream.push({3, 2, 2, bytes}, 37).error.empty());
    };
    // Only the second member permits position changes.
    reject({0x81, 1, 0xc0, 0x10, 0, 0xb8, 0, 0, 0, 0, 4, 8, 0x43, 0x84, 8, 0x20, 0x20, 0, 0x20});
    // Two data sets use type 14.
    reject({0x81, 1, 0xc0, 0x10, 0, 0xb0, 4, 8, 0x43, 0x84, 8, 0x20, 0x20, 0x2e, 0, 0, 0xe0, 0, 0, 0x20});
    // Preset refers to missing group 3.
    reject({0x81, 1, 0xc0, 0x10, 0, 0xb0, 4, 8, 0x43, 0x84, 8, 0x20, 0x21, 8, 0, 0x18, 0, 0x80});
}

void preroll() {
    // LC Level 1, extension element 3 followed by a channel pair.
    constexpr std::uint8_t cfg[]{0x0b, 0x19, 0, 0x80, 2, 0x16, 0x60, 0x20, 0};
    constexpr std::uint8_t frame[]{
        0xc1, 0xd2, 0x16, 0x32, 1, 0, 4, 0x2c, 0xc0, 0x40, 1, 0x20, 0, 0x50, 0, 0x2b,
    };
    MpeghStream stream;
    CHECK(stream.push({1, 1, 2, cfg}, 0).config->element_extensions == std::vector<unsigned>{3});
    constexpr std::uint8_t trim[]{0xa0, 0x20};
    CHECK(stream.push({17, 1, 3, trim}, 11).truncation.has_value());
    for (std::size_t n = 1; n < sizeof(frame); ++n)
        CHECK(!stream.push({2, 1, 2, Bytes(frame).first(n)}, 16).error.empty());
    const auto result = stream.push({2, 1, 2, frame}, 16);
    CHECK(result.independent && result.preroll && result.truncation && result.truncation->samples == 32);
    const auto& roll = *result.preroll;
    CHECK(roll.apply_crossfade && roll.config_bytes == sizeof(cfg) && roll.config_bit_offset == 15);
    CHECK(roll.frames.size() == 1 && roll.frames[0].independent);
    auto config_bits = BitReader::from_range({frame, roll.config_bit_offset, roll.config_bytes * 8});
    std::uint64_t value;
    for (const auto byte : cfg) CHECK(config_bits && config_bits->read(8, value) && value == byte);
    const auto& unit = roll.frames[0];
    auto unit_bits = BitReader::from_range({frame, unit.bit_offset, unit.bytes * 8});
    CHECK(unit_bits && unit_bits->read(16, value) && value == 0x8001 && !unit_bits->remaining_bits());
    CHECK(stream.finish().empty());
    constexpr std::uint8_t absent[]{0x80};
    const auto next = stream.push({2, 1, 2, absent}, 34);
    CHECK(next.error.empty() && !next.preroll && !next.truncation);

    const auto reject = [&](std::initializer_list<std::uint8_t> payload) {
        CHECK(!stream.push({2, 1, 2, payload}, 37).error.empty());
    };
    reject({0xe0}); // Default lengths are forbidden for AudioPreRoll.
    reject({0xc0, 0x81, 0x20, 0, 0x38, 0x0b}); // Nested AudioPreRoll.
    reject({0xc0, 0x81, 0x20, 0, 0x20, 0x0b}); // First pre-roll AU depends on earlier audio.
    reject({0xc0, 0x61, 0x20, 0, 0x0b}); // Empty AU.
    reject({0xc0, 0x81, 0x20, 0, 0x50, 0, 0x2b}); // AU extends into the current audio body.
    auto malformed_config = std::to_array(frame);
    malformed_config[3] |= 1; // Reserved bit in the embedded config.
    CHECK(!stream.push({2, 1, 2, malformed_config}, 37).error.empty());

    constexpr std::uint8_t multi[]{0xc1, 0x81, 0x60, 0, 3, 0, 0, 2, 0x20, 0, 4, 2, 4, 0x0b};
    CHECK(!stream.push({2, 1, 2, multi}, 37).error.empty()); // LC permits at most one AU.
    auto high = std::to_array(cfg);
    high[0] = 6;
    CHECK(stream.push({1, 2, 2, high}, 37).config.has_value());
    const auto three = stream.push({2, 2, 2, multi}, 48);
    CHECK(three.preroll && !three.preroll->config_bytes && three.preroll->frames.size() == 3);
    CHECK(three.preroll->frames[0].bit_offset == 39 && !three.preroll->frames[1].independent);
    CHECK(three.preroll->frames[2].bit_offset == 87 && three.preroll->frames[2].bytes == 2);
    // 255 payload bytes encoded as 0xff followed by 2. The nested AU has 252 bytes.
    std::vector<std::uint8_t> wide{0xdf, 0xe0, 0, 0x41, 0x20, 0x1f, 0x90};
    wide.resize(259);
    wide.back() = 0x0b;
    const auto long_frame = stream.push({2, 2, 2, wide}, 64);
    CHECK(long_frame.preroll && long_frame.preroll->frames.at(0).bit_offset == 51);
    CHECK(long_frame.preroll->frames.at(0).bytes == 252);
    constexpr std::uint8_t late[]{0x0b, 0x19, 0, 0x80, 2, 0x12, 1, 0x98, 0};
    constexpr std::uint8_t fragmented[]{0x0b, 0x19, 0, 0x80, 2, 0x16, 0x60, 0xa0, 0};
    constexpr std::uint8_t fixed[]{0x0b, 0x19, 0, 0x80, 2, 0x16, 0x61, 0, 0x20, 0};
    for (const auto invalid : {Bytes(late), Bytes(fragmented), Bytes(fixed)})
        CHECK(!stream.push({1, 1, 2, invalid}, 325).error.empty());
}
} // namespace

int main() try {
    sequence();
    escaped_fields();
    control_payloads();
    malformed();
    signal_groups();
    loudspeakers();
    invalid_configuration();
    metadata_lifetime();
    associations();
    scene_errors();
    switch_constraints();
    preroll();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
