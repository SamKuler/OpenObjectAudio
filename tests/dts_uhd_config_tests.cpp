// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/uhd_config.hpp"
#include "../src/dts/uhd_layout.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;
using ooa::dts::parse_uhd_config;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)

// Hand-packed Table B-2 fields. The last five bits of the object entry
// are deliberately nonzero ByteAlign bits (§3.4).
const Bytes objects{5, 0x40, 0, 0, 0, 0, 0xb8, 0x1f};
const Bytes channels{1, 0, 0xf0, 0, 0, 0x3f, 0x80, 0};

void append_box(Bytes& out, std::string_view type, const Bytes& body, bool large = false) {
    const auto size = static_cast<std::uint32_t>(body.size()) + (large ? 16u : 8u);
    const auto word = [&](std::uint32_t value) {
        for (unsigned shift : {24u, 16u, 8u, 0u}) out.push_back(static_cast<std::uint8_t>(value >> shift));
    };
    word(large ? 1 : size);
    out.insert(out.end(), type.begin(), type.end());
    if (large) {
        word(0);
        word(size);
    }
    out.insert(out.end(), body.begin(), body.end());
}

Bytes entry(const Bytes& udts, std::uint8_t waveforms = 2, bool large = false) {
    Bytes out(28);
    out[7] = 1;
    out[17] = waveforms;
    out[19] = 16;
    out[24] = 0xbb;
    out[25] = 0x80;
    append_box(out, "udts", udts, large);
    return out;
}

void invalid(const Bytes& data, std::size_t offset, std::string_view type = "dtsy") {
    const auto result = parse_uhd_config(type, data);
    CHECK(!result && result.error.starts_with("invalid_"));
    CHECK(result.offset == offset);
}

void profiles() {
    const auto result = parse_uhd_config("dtsy", entry(objects));
    const auto& c = result.config;
    CHECK(result && c.profile == 3 && c.frame_ticks == 1024 && c.max_payload == 8192);
    CHECK(c.clock_rate == 48000 && c.sample_rate == 96000 && c.stream_index == 0);
    CHECK(c.waveforms == 2 && c.representation == 6 && c.channel_mask == 0);
    CHECK(c.presentations == 1 && !c.presentation_tags[0] && c.data_reference_index == 1);

    const auto p2 = parse_uhd_config("dtsx", entry(channels, 10));
    CHECK(p2 && p2.config.profile == 2 && p2.config.waveforms == 10);
    CHECK(p2.config.max_payload == 2048 && p2.config.sample_rate == 48000);
    CHECK(p2.config.channel_mask == 0xf000003f && p2.config.presentations == 1);
    auto changed = channels;
    changed[1] = 1; // F.2.3 literal. Keep B.2.2.3.2's count conversion.
    const auto literal = parse_uhd_config("dtsx", entry(changed, 10));
    CHECK(literal && literal.config.presentations == 2);

    invalid(entry(channels, 10), 36);
    invalid(entry(objects), 36, "dtsx");
    changed = objects;
    changed[0] = 9;
    const auto future = parse_uhd_config("dtsy", entry(changed, 2, true));
    CHECK(!future && future.error.starts_with("unsupported_") && future.offset == 44);
    changed[0] = 5;
    changed[1] = 0xe0; // MaxPayloadCode 7 is reserved.
    invalid(entry(changed), 37);

    changed = channels;
    changed[3] = 1; // Second LFE in place of the centre.
    changed[5] = 0x3e;
    invalid(entry(changed, 10), 38, "dtsx");
    changed = channels;
    changed[6] = 0xa0;
    invalid(entry(changed, 10), 42, "dtsx");
    changed = channels;
    changed[7] = 0x20;
    changed.resize(24);
    invalid(entry(changed, 10), 43, "dtsx");
}

void layouts() {
    for (unsigned type = 0; type < 8; ++type) {
        Bytes body{4, 0, 0, 0, 0, 0, static_cast<std::uint8_t>(0x80 | type << 2), 0};
        if (type <= 3) body[5] = 6;
        const auto result = parse_uhd_config("dtsy", entry(body));
        CHECK(result && result.config.representation == type && result.config.frame_ticks == 512);
        // The default mix can change activity without changing its sample entry.
        // A type 7 declaration still permits a point-only or field-only AU.
        CHECK(matches_uhd_representation(result.config, 0) == (type == 0 || type == 4 || type == 6 || type == 7));
        CHECK(matches_uhd_representation(result.config, 0, 6) == (type == 0 || type == 7));
        CHECK(matches_uhd_representation(result.config, 0, 1) == (type == 7));
        CHECK(matches_uhd_representation(result.config, 4) == (type == 4 || type == 7));
        CHECK(matches_uhd_representation(result.config, 6) == (type == 6 || type == 7));
        CHECK(matches_uhd_representation(result.config, 7) == (type == 7));
        CHECK(matches_uhd_representation(result.config, 7, 6) == (type == 7));
        if (type >= 1 && type <= 3) invalid(entry(body, 1), 16);
        body[5] = type == 3 ? 3 : (type < 3 ? 0 : 6);
        invalid(entry(body), 38);
    }
}

void general_mix_beds() {
    using namespace ooa::dts;
    using enum ooa::SpeakerRole;
    // A 5.1 default presentation with two extra, inactive waveforms.
    const Bytes bed{5, 0x80, 0, 0, 0, 0x3f, 0x80, 0};
    const auto sample = parse_uhd_config("dtsy", entry(bed, 8));
    CHECK(sample && sample.config.waveforms == 8 && sample.config.presentations == 1);
    CHECK(matches_uhd_representation(sample.config, 0, uhd_channel_mask(uhd_layout(0x00f))));
    CHECK(!matches_uhd_representation(sample.config, 0, uhd_channel_mask(uhd_layout(0x04b))));
    // A centre bed can use the first waveform of a stereo bed.
    const auto shared = parse_uhd_config("dtsy", entry({5, 0x40, 0, 0, 0, 7, 0x80, 0}, 2));
    CHECK(shared && shared.config.waveforms == 2 && matches_uhd_representation(shared.config, 0, 7));
    invalid(entry(channels, 11), 16, "dtsx");

    // B-5 gives symmetric partners separate bits and distinguishes
    // high (45 degrees) from top (60 degrees) speakers.
    auto high = uhd_layout(0x8020);
    const auto top = uhd_layout(0xc0000);
    CHECK(uhd_channel_mask(high) == 0x0180a000);
    CHECK(uhd_channel_mask(top) == 0xf0000000);
    high.push_back(top.front());
    CHECK(uhd_channel_mask(high) == 0); // Duplicate named identity at a different angle.
    CHECK(uhd_channel_mask(uhd_layout(0x1008)) == 0x00010020);
    CHECK(uhd_channel_mask(uhd_layout(0x3790)) == 0x003f5840);
    CHECK(uhd_channel_mask(uhd_layout(uhd_presets[9])) == 0x0180a7a7);
    CHECK(uhd_channel_mask(ooa::SpeakerLayout{{centre, {}}, {top_side_left, {}}}) == 0);
    CHECK(uhd_channel_mask(uhd_layout(0x4000)) == 0x00400000);
    CHECK(uhd_channel_mask(uhd_layout(0x10000)) == 0x02000000);
    CHECK(uhd_channel_mask(uhd_layout(0x20000)) == 0x0c000000);
    CHECK(uhd_layout(uhd_presets[8]).size() == 11);
    const auto nhk = uhd_layout(uhd_presets[10]);
    CHECK(nhk.size() == 24 && uhd_channel_mask(nhk) == 0x0ff9ffe7);
    for (const auto mask : {0u, 0x100000u, 0x40020u, 0x88000u}) {
        try {
            (void)uhd_layout(mask);
            CHECK(false);
        } catch (std::string_view error) {
            CHECK(error == (!mask || mask >= 0x100000u ? "invalid_dts_uhd_channel_mask" : "unsupported_dts_uhd_speaker"));
        }
    }
}

void ace_layouts() {
    using ooa::dts::uhd_channel_mask;
    using enum ooa::SpeakerRole;
    const auto high = parse_uhd_config("dtsx", entry({1, 0, 1, 0x80, 0xa0, 0x3f, 0x80, 0}, 10));
    const auto top = parse_uhd_config("dtsx", entry(channels, 10));
    CHECK(high && top);
    auto mix = ooa::make_layout(ooa::LayoutPreset::surround_5_1);
    CHECK(uhd_channel_mask(mix) != high.config.channel_mask);
    mix.push_back({top_front_left, ooa::PolarPosition{45, 45}});
    mix.push_back({top_front_right, ooa::PolarPosition{-45, 45}});
    mix.push_back({top_rear_left, ooa::PolarPosition{135, 45}});
    mix.push_back({top_rear_right, ooa::PolarPosition{-135, 45}});
    CHECK(uhd_channel_mask(mix) == high.config.channel_mask);
    CHECK(uhd_channel_mask(mix) != top.config.channel_mask);
    for (std::size_t i = 6; i < mix.size(); ++i) mix[i].position->elevation = 60;
    CHECK(uhd_channel_mask(mix) != high.config.channel_mask);
    CHECK(uhd_channel_mask(mix) == top.config.channel_mask);
    std::ranges::reverse(mix);
    CHECK(uhd_channel_mask(mix) == top.config.channel_mask);
    mix.front().position.reset();
    CHECK(uhd_channel_mask(mix) != top.config.channel_mask);

    const auto surround = parse_uhd_config("dtsx", entry({1, 0, 0, 0, 7, 0xa7, 0x80, 0}, 8));
    CHECK(surround);
    ooa::SpeakerLayout sides{{centre, {}}, {front_left, {}}, {front_right, {}}, {lfe, {}},
                             {side_left, {}}, {side_right, {}}, {rear_left, {}}, {rear_right, {}}};
    CHECK(uhd_channel_mask(sides) == surround.config.channel_mask);
    sides[3].role = lfe2;
    CHECK(uhd_channel_mask(sides) != surround.config.channel_mask);
    sides[3].role = lfe;
    sides[4].role = surround_left;
    sides[5].role = surround_right;
    CHECK(uhd_channel_mask(sides) != surround.config.channel_mask);
}

void presentation_tags() {
    // 44.1 kHz x8, 32 presentations. Only indices 0 and 31 carry IDs.
    Bytes body{7, 0xdf, 0, 0, 0, 0, 0x7f, 0xe0, 0, 0, 0, 0x7f};
    for (unsigned i = 0; i < 32; ++i) body.push_back(static_cast<std::uint8_t>(i));
    append_box(body, "uuid", Bytes(17, 0xcc), true);
    const auto make = [](const Bytes& contents) {
        auto data = entry(contents, 20, true);
        data[7] = 2;
        data[24] = 0xac;
        data[25] = 0x44;
        return data;
    };
    const auto result = parse_uhd_config("dtsy", make(body));
    const auto& c = result.config;
    CHECK(result && c.presentations == 32 && c.data_reference_index == 2);
    CHECK(c.clock_rate == 44100 && c.sample_rate == 352800 && c.frame_ticks == 4096);
    CHECK(c.max_payload == 131072 && c.stream_index == 7 && c.waveforms == 20);
    CHECK(c.presentation_tags[0] && c.presentation_tags[31]);
    for (unsigned i = 1; i < 31; ++i) CHECK(!c.presentation_tags[i]);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK((*c.presentation_tags[0])[i] == i);
        CHECK((*c.presentation_tags[31])[i] == i + 16);
    }
    // Keep the udts box size valid as the tag flags, IDs and extension are truncated.
    while (!body.empty()) {
        body.pop_back();
        const auto data = make(body);
        const auto truncated = parse_uhd_config("dtsy", data);
        CHECK(!truncated && truncated.error.starts_with("invalid_"));
        CHECK(truncated.offset >= 44 && truncated.offset <= data.size());
    }
}

void box_boundaries() {
    auto data = entry(objects, 2, true);
    for (std::size_t cut = 0; cut < data.size(); ++cut) {
        const auto result = parse_uhd_config("dtsy", std::span(data).first(cut));
        CHECK(!result && result.offset <= cut);
    }
    data[36] = 1; // High half of largesize.
    invalid(data, 28);
    data = entry(objects);
    data.resize(28);
    append_box(data, "free", objects);
    invalid(data, 44);
    append_box(data, "udts", objects, true);
    append_box(data, "free", {});
    CHECK(parse_uhd_config("dtsy", data));
    const auto duplicate = data.size();
    append_box(data, "udts", objects);
    invalid(data, duplicate);

    auto body = objects;
    append_box(body, "priv", {});
    invalid(entry(body), 44); // Extra bytes without ExpansionBoxPresent.
    body[7] |= 0x40;
    append_box(body, "more", {1, 2});
    CHECK(parse_uhd_config("dtsy", entry(body)));
    body[19] = 11; // Second box cannot borrow a byte from a sibling of udts.
    data = entry(body);
    append_box(data, "free", {});
    invalid(data, 52);
    body[19] = 0;
    invalid(entry(body), 52);
    body.resize(16);
    append_box(body, "uuid", Bytes(15));
    invalid(entry(body), 52);
}

void audio_sample_entry() {
    const auto change = [](std::size_t at, std::uint8_t value) {
        auto data = entry(objects);
        data[at] = value;
        return data;
    };
    const auto version = parse_uhd_config("dtsy", change(9, 1));
    CHECK(!version && version.error.starts_with("unsupported_") && version.offset == 8);
    invalid(change(7, 0), 6);
    invalid(change(14, 1), 14);
    invalid(change(17, 0), 16);
    invalid(change(19, 24), 18);
    invalid(change(24, 0xac), 24);
    invalid(change(27, 1), 24);
}

} // namespace

int main() try {
    profiles();
    layouts();
    general_mix_beds();
    ace_layouts();
    presentation_tags();
    box_boundaries();
    audio_sample_entry();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
