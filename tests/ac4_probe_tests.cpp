// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_probe.hpp>

#include <array>
#include <bitset>
#include <iostream>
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

// Self-authored TS 103 190-1 version 0. One mono presentation, one
// eight-byte substream, SIMPLE/ASF long window with zero coded bands.
// The two CRCs are polynomial long-division remainders of
// (size field || raw frame || 16 zero bits) divided by 0x18005.
constexpr std::uint8_t plain[]{
    0xac, 0x40, 0x00, 0x10, 0x00, 0x14, 0xf4, 0x00, 0x00, 0x20, 0xc0, 0x40,
    0x00, 0x06, 0x20, 0x00, 0x00, 0xb8, 0x01, 0x00};
constexpr std::uint8_t protected_frame[]{
    0xac, 0x41, 0x00, 0x10, 0x00, 0x24, 0xf4, 0x00, 0x00, 0x20, 0xc0, 0x40,
    0x00, 0x06, 0x20, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x87, 0xb4};
constexpr std::uint8_t extended[]{
    0xac, 0x41, 0xff, 0xff, 0x00, 0x00, 0x10, 0x3f, 0xcb, 0x1b, 0xa0, 0x00, 0x04, 0x18, 0x08,
    0x00, 0x06, 0x20, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x37, 0xc4};

void reject(Bytes bytes) {
    const auto result = probe_ac4_frame(bytes, true);
    CHECK(result.status == Ac4Status::error && !result.error.empty());
    CHECK(result.consumed_bytes == 0 && result.required_bytes == 0);
}

void reject_toc(Bytes bytes) {
    CHECK(probe_ac4_frame(bytes, true).status == Ac4Status::frame_ready);
    const auto r = inspect_ac4_frame(bytes, true);
    CHECK(r.status == Ac4Status::error && !r.error.empty() && r.consumed_bytes == 0);
    CHECK(r.programs.empty() && r.groups.empty() && r.substreams.empty());
}

Ac4Inspection inspect(Bytes bytes) {
    auto r = inspect_ac4_frame(bytes, true);
    if (!r.error.empty()) throw std::runtime_error(std::string(r.error));
    CHECK(r.status == Ac4Status::frame_ready && r.consumed_bytes == bytes.size());
    CHECK(r.programs.size() == r.frame.presentations);
    return r;
}

Ac4Frame complete(Bytes bytes) {
    const auto result = probe_ac4_frame(bytes);
    CHECK(result.status == Ac4Status::frame_ready && result.error.empty());
    CHECK(result.consumed_bytes == bytes.size() && result.frame.byte_count == bytes.size());
    return result.frame;
}

void incremental() {
    std::vector<std::uint8_t> stream;
    for (const auto frame : {Bytes(plain), Bytes(protected_frame), Bytes(extended)}) {
        for (std::size_t n = 0; n < frame.size(); ++n) {
            const auto prefix = frame.first(n);
            const auto result = probe_ac4_frame(prefix);
            CHECK(result.status == Ac4Status::need_input && result.consumed_bytes == 0);
            CHECK(result.required_bytes > n && result.required_bytes <= frame.size());
            const auto deep = inspect_ac4_frame(prefix);
            CHECK(deep.status == result.status && deep.required_bytes == result.required_bytes);
            if (n) reject(prefix);
        }
        const auto r = inspect(frame);
        CHECK(r.toc_bytes == 8 && r.programs[0].groups == std::vector<unsigned>{0});
        const auto& a = r.groups.at(0).audio.at(0);
        CHECK(a.channel_mode == 0 && a.channel_count == 1 && a.original_channel_count == 1);
        CHECK(a.substream_index == 0 && a.independent_mask == 1 && a.sample_rate == r.frame.sample_rate);
        const auto& s = r.substreams.at(0);
        CHECK(s.size_present && s.byte_count == 8 && s.byte_offset == (frame.size() == sizeof(extended) ? 15 : 12));
        CHECK(s.audio_offset == s.byte_offset + 2 && s.audio_bytes == 3);
        CHECK(frame[*s.audio_offset] == 0x20 && frame[*s.audio_offset + *s.audio_bytes] == 0xb8);
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    // Keep the last frame incomplete. A valid first frame still consumes exactly its own bytes.
    stream.pop_back();
    Bytes remaining(stream);
    for (unsigned seq : {1U, 2U}) {
        const auto result = probe_ac4_frame(remaining, true);
        CHECK(result.status == Ac4Status::frame_ready);
        CHECK(result.consumed_bytes == (seq == 1 ? sizeof(plain) : sizeof(protected_frame)));
        const auto& frame = result.frame;
        CHECK(frame.byte_count == result.consumed_bytes && frame.raw_frame_bytes == 16);
        CHECK(frame.crc_present == (seq == 2));
        CHECK(frame.bitstream_version == 0 && frame.sequence_counter == seq);
        CHECK(frame.sample_rate == 48000 && frame.frame_rate_index == 3);
        CHECK(frame.frame_rate_num == 30000 && frame.frame_rate_den == 1001);
        CHECK(frame.iframe_global && frame.presentations == 1 && frame.payload_base == 0);
        remaining = remaining.subspan(result.consumed_bytes);
    }
    reject(remaining);
    const auto frame = complete(extended); // wait_frames = 3 followed by two more bits.
    CHECK(frame.sequence_counter == 1020 && frame.sample_rate == 44100 && frame.frame_rate_index == 13);
    CHECK(frame.frame_rate_num == 11025 && frame.frame_rate_den == 512);
    CHECK(frame.iframe_global && frame.presentations == 1 && frame.crc_present);
    CHECK(probe_ac4_frame({}, true).status == Ac4Status::end);
}

void toc() {
    // Signalled wait_frames = 0, six presentation IDs sharing one mono
    // substream. Both count (2 + 4) and offset (32 + 9) use two groups.
    std::vector<std::uint8_t> multi{
        0xac, 0x40, 0x00, 0x4f, 0x00, 0x08, 0xa5, 0x23, 0xf1, 0x28, 0x40, 0x00, 0x08, 0x42,
        0x80, 0x00, 0x42, 0x18, 0x00, 0x02, 0x10, 0xe0, 0x00, 0x10, 0x84, 0x80, 0x00, 0x10,
        0x84, 0xa0, 0x00, 0x10, 0x60, 0x20};
    multi.insert(multi.end(), 41, 0);
    const auto audio = Bytes(plain).last(8);
    multi.insert(multi.end(), audio.begin(), audio.end());
    const auto frame = complete(multi);
    CHECK(frame.sequence_counter == 0 && frame.frame_rate_num == 30 && frame.frame_rate_den == 1);
    CHECK(frame.presentations == 6 && frame.payload_base == 41);
    const auto r = inspect(multi);
    CHECK(r.toc_bytes == 30 && r.substreams.size() == 1 && r.substreams[0].byte_offset == 75);
    for (unsigned i = 0; i < 6; ++i) {
        CHECK(r.programs.at(i).id == i && r.programs[i].groups.at(0) == i);
        CHECK(r.groups.at(i).audio.at(0).substream_index == 0);
    }

    // Zero presentations. Exercise each defined clock without relying on audio decoding.
    std::uint8_t empty[]{0xac, 0x40, 0x00, 0x06, 0x40, 0x07, 0x41, 0x80, 0x10, 0x00};
    constexpr std::array<unsigned, 14> fps{24, 24, 25, 30, 30, 48, 48, 50, 60, 60, 100, 120, 120, 0};
    for (unsigned i = 0; i < fps.size(); ++i) {
        empty[5] = static_cast<std::uint8_t>(4 | (i >> 2));
        empty[6] = static_cast<std::uint8_t>(((i & 3) << 6) | 1);
        const auto current = complete(empty);
        CHECK(current.bitstream_version == 1 && current.presentations == 0 && !current.iframe_global);
        CHECK(current.frame_rate_index == i && current.sample_rate == 48000);
        const bool fractional = i == 0 || i == 3 || i == 5 || i == 8 || i == 11;
        CHECK(current.frame_rate_num == (i == 13 ? 375 : fps[i] * (fractional ? 1000 : 1)));
        CHECK(current.frame_rate_den == (i == 13 ? 16U : fractional ? 1001U : 1U));
    }
    const std::uint8_t v2[]{0xac, 0x40, 0x00, 0x06, 0x80, 0x07, 0x40, 0xc0, 0x08, 0x00};
    CHECK(complete(v2).bitstream_version == 2);
}

// Handwritten MSB-first TOC fields, followed by opaque test payloads.
// The payload marker bytes test bounds and ownership, not audio decoding.
using Data = std::vector<std::uint8_t>;
Data packet(std::string_view fields, Data payload) {
    Data bytes{0xac, 0x40, 0, 0};
    unsigned bit{};
    for (const auto c : fields) {
        if (c == ' ') continue;
        CHECK(c == '0' || c == '1');
        if (!(bit % 8)) bytes.push_back(0);
        if (c == '1') bytes.back() |= static_cast<std::uint8_t>(0x80U >> (bit % 8));
        ++bit;
    }
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    bytes[2] = static_cast<std::uint8_t>((bytes.size() - 4) >> 8);
    bytes[3] = static_cast<std::uint8_t>(bytes.size() - 4);
    return bytes;
}

void shared_groups() {
    // Presentation 1 uses M+E and dialogue. Disabled presentation 2 reuses
    // the M+E group. Only the dialogue group references an OAMD substream.
    const std::string first = "10 0000000001 0 1 0011 1 01 000 0 0 "
                              "0 000 10 111 1 010 0 0000000000 0 0 000 001 0 0 01 00 ";
    const std::string second = "1 10 111 1 100 0 0000000000 10 000 0 0 01 01 ";
    const std::string groups = "1 0 1 1 11111101 0 1 10 0 0 1 10 1 001 0 "
                               "1 0 1 0 1 1 11 000 0 001 1 0 0 0 1 11 010 1 100 0 ";
    const std::string table = "00 010 00000000010 00000000011 00000001000 00000000010 00000001000";
    Data data{1, 2, 3, 4, 5, 0, 6, 7, 8, 9, 10, 11, 12, 13, 14, 0, 6, 17, 18, 19, 20, 21, 22};
    auto frame = packet(first + second + groups + table, data);
    const auto r = inspect(frame);
    CHECK(r.toc_bytes == 27 && r.programs.size() == 2 && r.groups.size() == 2 && r.substreams.size() == 5);
    const auto& p = r.programs.front();
    CHECK(p.version == 1 && p.config == 0 && p.id == 1 && p.enabled && p.presentation_substream == 0);
    CHECK((p.groups == std::vector<unsigned>{0, 1}) && p.md_compat == 7);
    const auto& q = r.programs.back();
    CHECK(!q.enabled && q.id == 2 && q.presentation_substream == 1 && q.groups == std::vector<unsigned>{0});
    CHECK(r.groups[0].content_classifier == 1 && r.groups[1].content_classifier == 4);
    const auto& music = r.groups[0].audio.at(0);
    CHECK(music.channel_mode == 12 && music.channel_count == 12 && music.original_channel_count == 8);
    CHECK(music.substream_index == 2 && music.sample_rate == 48000);
    CHECK(r.groups[1].oamd_substream == 3 && r.substreams[3].byte_offset == 44 && !r.substreams[3].audio_bytes);
    const auto& dialogue = r.groups[1].audio.at(0);
    CHECK(!dialogue.channel_mode && !dialogue.ajoc && dialogue.object_count == 1 && dialogue.substream_index == 4);
    CHECK(r.substreams[2].audio_offset == 38 && r.substreams[4].audio_offset == 48);
    CHECK(frame[*r.substreams[2].audio_offset] == 7 && frame[*r.substreams[4].audio_offset] == 17);

    // An audio_size crossing into the next substream must fail even though
    // enough bytes remain in the complete input.
    frame[37] = 14;
    reject_toc(frame);
    data.pop_back();
    reject_toc(packet(first + second + groups + table, data));
    data.push_back(22);
    reject_toc(packet(first + "1 10 111 1 100 10 0000000000 10 000 0 0 01 01 " + groups + table, data));
    reject_toc(packet(first + "1 10 111 1 100 0 0000000000 10 000 0 0 01 10 " + groups + table, data));
}

void embedded_and_fragmented() {
    // Bitstream v1, config 7. The nested group starts off the byte boundary.
    const std::string wrapper = "01 0000000001 0 1 1101 1 1 0 0 111 000 10 011 1 100 0000000000 0 ";
    const std::string stereo = "0000000000 0 1 0 1 1 1 10 0 0 1 01 0 0 0 11 00 ";
    const std::string table = "0 0 10 00000000010 00000001000";
    const Data data{0, 0, 0, 6, 1, 2, 3, 4, 5, 6};
    // The wrapper declares ID 2. The embedded presentation can omit
    // its own ID or explicitly signal zero.
    const auto v1 = inspect(packet(wrapper + "00100 0 1 0 " + stereo + table, data));
    CHECK(v1.programs.at(0).version == 1 && v1.programs[0].alternative && v1.programs[0].md_compat == 3);
    CHECK(!v1.programs[0].id);
    const auto identified = inspect(packet(wrapper + "00101 0 1 1 000 " + stereo + "00000 " + table, data));
    CHECK(identified.programs.at(0).id == 0);
    CHECK(v1.groups.at(0).audio.at(0).substream_version == 1 && v1.groups[0].audio[0].channel_count == 2);
    CHECK(v1.substreams.at(1).audio_offset == 22 && v1.substreams[1].audio_bytes == 3);
    reject_toc(packet(wrapper + "00011 0 1 0 " + stereo + table, data));
    // A length-delimited extension in version 0 may resemble a nested
    // presentation, but configuration 7 is defined only in version 1.
    reject_toc(packet("00 0000000001 0 1 1101 1 1 0 0 111 000 0 011 0 0000000000 0 00101 0 "
                      "1 000 0 0000000000 0 1 0 1 1 10 0 0 1 01 0 0 0 11 00 000000 "
                      "0 0 10 00000000010 00000001000", data));

    // 120 fps, 1/4-rate A-JOC. Three fullband downmix assignments, common
    // OAMD extension and 17 fullband upmix signals plus an explicit LFE.
    const std::string prefix = "10 0000000100 0 1 1100 0 1 0 0 1 110 111 0 11 0000000000 0 000 0 0 01 00 "
                               "1 0 1 0 0 1 1 0 0010 0 0 0 0 10 0000 0001 0010 "
                               "1 0 11001 1 1 ";
    const std::string suffix = "0 0 0 1 0 0000001111 0 0 1 01 0 10 00000000010 00000000000";
    const auto build = [&](const std::string& header) {
        return packet(prefix + "0 " + header + " 1111 0010 " + suffix, {1, 2});
    };
    const auto fragment = inspect(build("00000000"));
    CHECK(fragment.programs.at(0).rate_fraction == 4 && fragment.programs[0].version == 2);
    const auto& a = fragment.groups.at(0).audio.at(0);
    CHECK(a.ajoc && a.lfe && a.ajoc_downmix_count == 4 && a.object_count == 18);
    CHECK(a.ajoc_oamd_extension && a.ajoc_empty_oamd_extension && a.ajoc_distribute_bed);
    CHECK(fragment.substreams.at(1).byte_count == 0 && !fragment.substreams[1].audio_offset);
    reject_toc(packet(prefix + "0 00000000 0011 " + suffix, {1, 2})); // Five static signals in four tracks.
    // A headphone-only table carries no loudspeaker controls. Its
    // head-tracking flag must fit before the upmix count starts.
    const auto manual = inspect(build("01001011"));
    const auto& hp = manual.groups.at(0).audio.at(0);
    CHECK(hp.object_count == 18 && hp.ajoc_oamd_extension && !hp.ajoc_empty_oamd_extension);
    CHECK(hp.ajoc_oamd_control.mode == Ac4OamdControl::none);
    reject_toc(build("01001001"));

    // Four-byte table. Config 0 sends top/bottom -1 and listener
    // +1/16. The remaining eight defaults end exactly at the byte limit.
    const auto balanced = inspect(packet(prefix + "1 100 1 00 00 10 00 11000 0 1111 1 0000 11111111 1111 0010 "
                                         + suffix, {1, 2}));
    const auto& controls = balanced.groups[0].audio[0].ajoc_oamd_control;
    CHECK(controls.mode == Ac4OamdControl::unwarped && controls.configs[8].use_default);
    CHECK(controls.configs[0].balance_top_bottom == -16 && controls.configs[0].balance_listener == 1);
    // The sign and one of the four amount bits fit in this two-byte
    // table. The remaining bits belong to the following upmix count.
    reject_toc(packet(prefix + "1 000 1 00 00 10 00 10000 1 0 1111 0010 " + suffix, {1, 2}));
}

void external_groups() {
    // Config 5. Group 0 lives on another PID. Local group 1 carries two
    // channel descriptions and appears first in presentation order.
    const std::string header = "10 0000000001 0 1 1101 1 1 0 1 0000000000000001 1 " + std::string(128, '0');
    const std::string program = "0 101 10 111 0 0000000000 0 1 00 ";
    const std::string groups = "0 0 1 0 1 1 0 001 1 1 0 0 1 1 100 0 "
                               "1 0 0 00 1 111111101 1 1 11 11 0 1 01 111111110 0 0 1 10 1 000 0 ";
    const auto r = inspect(packet(header + program + "001 000 0 0 01 00 " + groups +
                                  "11 00000000010 00000001000 00000001000",
                                  {0, 1, 0, 6, 1, 2, 3, 4, 5, 6, 0, 6, 7, 8, 9, 10, 11, 12}));
    const auto& p = r.programs.at(0);
    CHECK((p.multi_pid && p.config == 5 && p.groups == std::vector<unsigned>{1, 0}));
    const auto& external = r.groups.at(0).audio.at(0);
    CHECK(!r.groups[0].oamd_substream && !external.substream_index && external.lfe && external.object_count == 2);
    const auto& local = r.groups.at(1).audio;
    CHECK(local.at(0).sample_rate == 192000 && local[0].channel_mode == 14 && local[0].channel_count == 14);
    CHECK(local.at(1).channel_mode == 15 && local[1].channel_count == 24 && local[1].substream_index == 2);

    // group_index = UINT32_MAX. Extending the clock array by max_index+1
    // must fail before allocating storage.
    reject_toc(packet(header + program +
        "111 101 101 101 101 101 101 101 101 101 101 101 101 101 101 011 000 000 0 0 01 00", {}));

    const auto emdf = inspect(packet("00 0000000001 0 1 0011 1 1 0 0 110 0 01 00 000 1 00 00 00 01 0",
                                     {1, 2, 3}));
    CHECK(emdf.groups.empty() && !emdf.programs.at(0).md_compat && emdf.programs[0].config == 6);
    CHECK(emdf.programs[0].emdf_substreams.at(0) == 0 && !emdf.substreams.at(0).audio_bytes);
}

void legacy_components() {
    // Config 2: 7.1 plus HSF, stereo associate, two forms of language tag,
    // 5- and 3-bit bitrate indicators, and an additional EMDF substream.
    const auto r = inspect(packet(
        "00 0000000001 0 1 0011 1 1 0 0 010 0 100 1 010 0 0000000000 1 "
        "1111011 10 1 00111 1 1 000 1 0 000011 01100101 01101110 01100111 1 00 10 "
        "10 0 1 010 1 101 1 1 1 1001111111111111 1 01 "
        "1 1 01 00 000 1 11 000 01 00 00000000 "
        "00 000 00000001000 00000001000 00000000001 00000000001",
        {0, 6, 1, 2, 3, 4, 5, 6, 0, 6, 7, 8, 9, 10, 11, 12, 13, 14}));
    const auto& p = r.programs.at(0);
    CHECK(p.config == 2 && p.pre_virtualized && p.emdf_substreams == std::vector<unsigned>{3});
    const auto& main = r.groups.at(0).audio.at(0);
    CHECK(main.hsf_substream == 2 && main.channel_mode == 8 && main.sample_rate == 96000);
    CHECK(r.groups.at(1).content_classifier == 5 && r.groups[1].audio.at(0).sample_rate == 48000);
    CHECK(r.substreams.at(2).byte_offset == 47 && r.substreams.at(3).byte_offset == 48);

    const std::string clock = "00 0000000001 0 1 0011 1 1 0 1 0 000 0 11 0000000000 0 0 0 0 1010 ";
    const std::string table = "0 0 00 000 00000001000 00000001000 00000001000 00000001000";
    Data data;
    for (unsigned i = 0; i < 4; ++i) data.insert(data.end(), std::end(plain) - 8, std::end(plain));
    const auto many = inspect(packet(clock + "00 " + table, data));
    CHECK(many.programs.at(0).rate_factor == 4 && many.groups.at(0).audio.at(0).independent_mask == 5);
    for (unsigned i = 0; i < 4; ++i) CHECK(many.substreams.at(i).audio_offset == 19 + 8 * i);
    reject_toc(packet(clock + "01 " + table, data)); // Span, not just its first index, must fit.
}

void size_extensions() {
    const std::string mono = "00 0000000001 0 1 0011 1 1 0 1 0 000 0 0 0000000000 0 0 0 0 1 00 0 0 01 ";
    const auto implicit = inspect(packet(mono + "0", {0, 2, 0x11, 0x22, 0x33, 0x44}));
    const auto& s = implicit.substreams.at(0);
    CHECK(!s.size_present && s.byte_count == 6 && s.audio_bytes == 1);

    // Substream = 32*1024 + 5 bytes. audio_size = 32768, one metadata
    // byte, and two bytes of frame fill outside the substream.
    Data data(32775);
    data[1] = 1;
    data[2] = 2;
    const auto large = inspect(packet(mono + "1 1 0000000101 001 111 000", data));
    const auto& a = large.substreams.at(0);
    CHECK(a.byte_count == 32773 && a.audio_offset == a.byte_offset + 3 && a.audio_bytes == 32768);
    reject_toc(packet(mono + "1 0 0000000010", {0, 1, 0, 0})); // Truncated size extension.
    reject_toc(packet(mono + "1 1 0000000000 001 111 000", {0, 2, 0x11}));
}

void presentation_ids() {
    const std::string legacy = "1 0 000 1 010 0 0000000000 0 0 0 0 1 00 0 0 ";
    const auto r = inspect(packet("00 0000000001 0 1 0011 1 01 000 0 " + legacy + legacy + "01 0",
                                  {0, 6, 1, 2, 3, 4, 5, 6}));
    CHECK(r.programs.at(0).id == 1 && r.programs.at(1).id == 1);
    const std::string grouped = "1 10 111 1 010 01 0000000000 0 000 0 0 01 00 ";
    const std::string header = "10 0000000000 0 1 1000 1 01 000 0 0 ";
    const std::string tail = "1 0 1 1 0 0 0 1 01 0 10 00000000001 00000000001";
    reject_toc(packet(header + grouped + grouped + tail, {1, 2}));
}

void shared_payloads() {
    // Two Part 1 presentations share a mono payload. Only one labels it
    // with a content classifier. Channel mode and I-frame state select
    // the syntax of the same physical audio bytes.
    const std::string pair = "00 0000000010 0 1 0011 0 01 000 0 "
                             "1 0 010 1 010 0 0000000000 0 0 0 0 0 00 0 0 "
                             "1 0 010 1 100 0 0000000000 ";
    const Data mono{0, 6, 0x20, 0, 0, 0xb8, 1, 0};
    const auto shared = inspect(packet(pair + "0 0 0 1 000 0 0 00 0 0 01 0", mono));
    CHECK(!shared.groups.at(0).content_classifier && shared.groups.at(1).content_classifier == 0);
    reject_toc(packet(pair + "10 0 0 0 0 00 0 0 01 0", mono));
    reject_toc(packet(pair + "0 0 0 0 1 00 0 0 01 0", mono));
    reject_toc(packet(pair + "0 0 0 1 100 0 0 00 0 0 01 0", mono)); // Dialogue metadata.
    reject_toc(packet(pair + "0 0 0 1 010 0 0 00 0 0 01 0", mono)); // Associated audio.

    // The dialogue role of config 0 and an explicit dialogue classifier
    // both select the same metadata syntax for substream 1.
    const std::string dialogue = "00 0000000010 0 1 0011 0 01 000 0 "
                                 "0 000 0 010 0 0 0000000000 0 0 0 0 0 0 00 0 0 0 0 0 01 0 0 "
                                 "1 0 010 0 0 0000000000 0 0 0 1 100 0 0 01 0 0 "
                                 "10 00000001000 00000001000";
    Data repeated = mono;
    repeated.insert(repeated.end(), mono.begin(), mono.end());
    CHECK(inspect(packet(dialogue, repeated)).groups.at(2).audio.at(0).substream_index == 1);

    // With a multiplier, check the dependency bit for the shared
    // physical index (second of 0..1, first of 1..2).
    const std::string twice = "00 0000000010 0 1 0011 0 01 000 0 "
                              "1 0 000 1 010 10 0000000000 0 0 0 0 10 00 0 0 "
                              "1 0 000 1 100 10 0000000000 0 0 0 0 ";
    const std::string table = "01 0 0 11 00000001000 00000001000 00000001000";
    repeated.insert(repeated.end(), mono.begin(), mono.end());
    const auto overlap = inspect(packet(twice + "01 " + table, repeated));
    CHECK(overlap.groups.at(0).audio.at(0).independent_mask == 1);
    CHECK(overlap.groups.at(1).audio.at(0).independent_mask == 2);
    reject_toc(packet(twice + "11 " + table, repeated));

    // Two distinct Part 2 groups share all three physical entries.
    // Each test changes one dependency flag or one coding parameter.
    const std::string first = "10 0000000100 0 1 1100 0 01 000 0 0 "
                              "1 10 111 1 010 10 0000000000 0 000 0 0 00 00 "
                              "1 10 111 1 100 ";
    const std::string group = "1 0 1 0 1 0 01 0 001 1 0 0 0 1 10 0 ";
    const auto frame = [&](const std::string& flags, const std::string& other) {
        return packet(first + "10 0000000000 0 001 0 0 " + flags + " 00 " + group + other +
                      "11 00000000001 00000000001 00000000000", {0xaa, 0xbb});
    };
    // Version 1 carries the dialogue flag in the audio payload.
    const auto shared_objects = inspect(frame("00", "1 0 1 0 1 0 01 0 001 1 0 0 0 1 10 1 100 0 "));
    CHECK(shared_objects.groups.at(1).content_classifier == 4);
    CHECK(shared_objects.substreams.at(2).fragment_source.value().rate_fraction == 2);
    reject_toc(frame("01", group)); // Presentation.
    reject_toc(frame("10", group)); // Alternative presentation header.
    reject_toc(frame("00", "1 0 1 0 1 1 01 0 001 1 0 0 0 1 10 0 ")); // OAMD.
    reject_toc(frame("00", "1 0 1 0 1 0 01 0 001 1 0 0 0 0 10 0 ")); // Audio.
    reject_toc(frame("00", "1 0 1 0 1 0 01 0 010 1 0 0 0 1 10 0 ")); // Object count.

    // Distinct /2 and /4 audio fragments can coexist, but reusing the
    // same OAMD fragment would give it two assembly intervals.
    const auto mixed = first + "11 0000000000 0 001 0 0 00 00 " + group;
    const std::string tail = "0 001 1 0 0 0 1 11 000 0 00 000 00000000001 00000000001 00000000000 00000000000";
    const auto split = inspect(packet(mixed + "1 0 1 0 0 " + tail, {0xaa, 0xbb}));
    CHECK(split.substreams.at(3).fragment_source.value().rate_fraction == 4);
    reject_toc(packet(mixed + "1 0 1 0 1 0 01 " + tail, {0xaa, 0xbb}));
}

void shared_direct_objects() {
    // Two presentations have distinct OAMD (2, 3), but read the same
    // stereo audio (4). Swap their group positions between fragments.
    const auto frame = [](const std::string& second, bool reverse = false,
                          bool same_oamd = false, bool alternative = false,
                          const std::string& clock = "10") {
        const std::string header = reverse ? "10 0000000101 " : "10 0000000100 ";
        const std::string a = reverse ? "001" : "000";
        const std::string b = reverse ? "000" : "001";
        const auto programmes = header + "0 1 1100 0 01 000 0 0 "
            "1 10 111 1 010 10 0000000000 0 " + a + " 0 0 00 00 "
            "1 10 111 1 100 " + clock + " 0000000000 0 " + b + " 0 0 " +
            (alternative ? "10" : "00") + " 01 ";
        const std::string bed = "1 0 1 0 1 0 10 0 010 0111 000 0 0 1 11 010 0 ";
        const auto other = std::string("1 0 1 0 1 0 ") + (same_oamd ? "10" : "11 000") +
                           " 0 " + second + " 11 010 0 ";
        const auto toc = programmes + (reverse ? other + bed : bed + other) +
                         "00 010 00000000000 00000000000 00000000000 00000000000 ";
        return reverse ? packet(toc + "00000000010", {2, 0xa5}) : packet(toc + "00000000001", {0});
    };
    const std::string dynamic = "010 1 0 0 0 1";
    Ac4Assembler decoder;
    for (bool reverse : {false, true}) {
        const auto bytes = frame(dynamic, reverse);
        const auto unit = inspect(bytes);
        CHECK(unit.groups[reverse].audio[0].direct_assignment.is_bed());
        CHECK(unit.groups[!reverse].audio[0].dynamic_objects);
        const auto result = decoder.push(unit, bytes, 0);
        CHECK(result.error.empty() && result.completed.size() == unsigned(reverse));
        if (reverse) CHECK(result.completed.front().bytes == Data({0, 2, 0xa5}));
    }
    reject_toc(frame(dynamic, false, true)); // One OAMD cannot describe this pair both ways.
    reject_toc(frame(dynamic, false, false, true)); // Inline alternative metadata.
    reject_toc(frame(dynamic, false, false, false, "11")); // Different fragment clock.
    reject_toc(frame("010 1 0 0 0 0")); // Independent flag.
    reject_toc(frame("001 1 0 0 0 1")); // Width.
    reject_toc(frame("001 1 1 0 0 1")); // Same total, dedicated LFE and mono instead of stereo.
    reject_toc(frame("010 1 0 1 00 0 1")); // Different sample rate.

    // Both groups use OAMD 2 in the order bed, bed, dynamic, dynamic.
    // The two physical stereo pairs exchange roles between presentations.
    const auto swapped = inspect(packet(
        "10 0000000000 0 1 1101 1 01 000 0 0 "
        "1 10 111 1 010 0000000000 0 000 0 0 01 00 "
        "1 10 111 1 100 0000000000 0 001 0 0 01 01 "
        "1 0 0 00 0 1 1 10 0 010 0111 000 0 0 1 11 000 0 010 1 0 0 0 1 11 010 0 "
        "1 0 0 00 0 1 1 10 0 010 0111 000 0 0 1 11 010 0 010 1 0 0 0 1 11 000 0 "
        "00 010 00000000000 00000000000 00000000000 00000000010 00000000010", {0, 0, 0, 0}));
    CHECK(swapped.groups[0].audio[0].substream_index == swapped.groups[1].audio[1].substream_index);
    CHECK(swapped.groups[0].audio[1].substream_index == swapped.groups[1].audio[0].substream_index);
}

// At 120 fps two presentations share the /2 payload (index 2), a third
// uses /4 (index 3). Presentation metadata is in the respective first frame.
Data mixed_frame(unsigned sequence, const Data& half, const Data& quarter, bool stereo = false) {
    const bool first2 = sequence % 2 == 0;
    const bool first4 = sequence % 4 == 0;
    const std::string sync2 = first2 ? "1" : "0";
    const std::string sync4 = first4 ? "1" : "0";
    const auto length = [](std::size_t n) { return std::bitset<11>(n).to_string(); };
    const auto fields = "10 " + std::bitset<10>(sequence).to_string() + " 0 1 1100 " + sync4 + " 01 010 0 0 "
        "1 10 111 1 010 10 0000000000 0 000 0 0 0 " + sync2 + " 00 "
        "1 10 111 1 100 10 0000000000 0 000 0 0 0 " + sync2 + " 00 "
        "1 10 111 1 110 11 0000000000 0 001 0 0 0 " + sync4 + " 01 "
        "1 0 1 1 " + (stereo ? "10" : "0") + " 0 0 " + sync2 + " 10 0 "
        "1 0 1 1 0 0 0 " + sync4 + " 11 000 0 "
        "00 000 " + length(first2) + length(first4) + length(half.size()) + length(quarter.size());
    Data data;
    if (first2) data.push_back(0xaa);
    if (first4) data.push_back(0xbb);
    data.insert(data.end(), half.begin(), half.end());
    data.insert(data.end(), quarter.begin(), quarter.end());
    return packet(fields, data);
}

void assembly() {
    const Data first{0, 6, 0x20, 0, 0, 0xb8, 1, 0};
    const Data second{0, 7, 0, 0x44, 0x55, 0x66, 0x77};
    // 1020 -> 1 wraps in the middle of both units. Split audio_size, its
    // extension, and the audio itself across boundaries including empty pieces.
    const std::array frames{
        mixed_frame(1020, {0}, {}),
        mixed_frame(1, {6, 0x20, 0, 0, 0xb8, 1, 0}, {0, 7}),
        mixed_frame(2, first, {0, 0x44}),
        mixed_frame(3, {}, {0x55, 0x66, 0x77})};
    Ac4Assembler assembler;
    std::uint64_t offset = 1ULL << 33;
    std::array<std::uint64_t, 4> offsets{};
    for (unsigned i = 0; i < frames.size(); ++i) {
        offsets[i] = offset;
        const auto ready = assembler.push(inspect(frames[i]), frames[i], offset);
        offset += frames[i].size();
        CHECK(ready.error.empty());
        CHECK(ready.completed.size() == (i == 3 ? 2U : i % 2));
        if (!(i % 2)) continue;
        const auto& a = ready.completed.front();
        CHECK(a.substream_index == 2 && a.rate_fraction == 2 && a.fragments.size() == 2);
        CHECK(a.bytes == first && a.audio_offset == 2 && a.audio_bytes == 3);
        CHECK(a.fragments[0].sequence == (i == 1 ? 1020U : 2U) && a.fragments[1].sequence == i);
        if (i == 3) {
            const auto& b = ready.completed.back();
            CHECK(b.substream_index == 3 && b.rate_fraction == 4 && b.fragments.size() == 4);
            CHECK(b.bytes == second && b.audio_offset == 3 && b.audio_bytes == 3);
            Data recovered;
            for (unsigned j = 0; j < 4; ++j) {
                const auto& f = b.fragments[j];
                CHECK(f.frame_offset == offsets[j]);
                const auto piece = Bytes(frames[j]).subspan(f.byte_offset, f.byte_count);
                recovered.insert(recovered.end(), piece.begin(), piece.end());
            }
            CHECK(recovered == second && b.fragments[0].byte_count == 0);
        }
    }
    CHECK(assembler.finish().empty());

    auto wrong = frames[2];
    wrong[6] |= 0x20; // First /2 frame, still a /4 continuation.
    reject_toc(wrong);
    const auto push = [&](const Data& frame) { return assembler.push(inspect(frame), frame, 0); };
    CHECK(!push(frames[1]).error.empty()); // Standalone continuation.
    CHECK(push(frames[0]).error.empty() && !push(frames[2]).error.empty()); // Missing frame 1.
    CHECK(push(frames[0]).error.empty() && !push(mixed_frame(1, {}, {}, true)).error.empty());
    CHECK(push(frames[0]).error.empty() && !push(mixed_frame(1, {30}, {})).error.empty()); // Audio overrun.
    CHECK(push(frames[0]).error.empty() && !assembler.finish().empty());
    CHECK(assembler.finish().empty());
    const auto splice = mixed_frame(0, first, first);
    CHECK(push(frames[0]).error.empty() && !push(splice).error.empty());
    CHECK(push(splice).error.empty() && !push(mixed_frame(6, {}, {})).error.empty()); // Wrong /4 phase.
    CHECK(push(splice).error.empty() && push(mixed_frame(5, {}, {})).completed.size() == 1);
    CHECK(push(mixed_frame(6, first, {})).error.empty());
    CHECK(push(mixed_frame(7, {}, {})).completed.size() == 2 && assembler.finish().empty());
    CHECK(push(frames[0]).error.empty());
    assembler.reset();
    CHECK(push(Data(std::begin(plain), std::end(plain))).completed.empty() && assembler.finish().empty());
}

void boundaries() {
    // A 24-bit raw size larger than any short size, with trailing fill_area.
    std::vector<std::uint8_t> large{0xac, 0x40, 0xff, 0xff, 0x01, 0x00, 0x00};
    const auto raw = Bytes(plain).subspan(4);
    large.insert(large.end(), raw.begin(), raw.end());
    CHECK(probe_ac4_frame(large).required_bytes == 65536 + 7);
    large.resize(65536 + 7);
    CHECK(complete(large).raw_frame_bytes == 65536);
    constexpr std::uint8_t largest[]{0xac, 0x41, 0xff, 0xff, 0xff, 0xff, 0xff};
    CHECK(probe_ac4_frame(largest).required_bytes == 0xffffff + 9);
    reject(largest);

    for (const auto source : {Bytes(protected_frame), Bytes(extended)}) {
        for (std::size_t i = 2; i < source.size(); ++i) {
            std::vector<std::uint8_t> changed(source.begin(), source.end());
            changed[i] ^= 1;
            reject(changed);
        }
    }
    constexpr std::uint8_t no_raw[]{0xac, 0x40, 0, 0};
    reject(no_raw);
    auto invalid = std::to_array(plain);
    invalid[1] = 0x42;
    reject(invalid);
    invalid = std::to_array(plain);
    invalid[4] = 0xc0; // Version escape announces a version above 2.
    reject(invalid);
    invalid[4] = 0x3f;
    invalid[5] = 0xd4; // Sequence 1021.
    reject(invalid);
    invalid[4] = 0;
    invalid[5] = 0x10; // 44.1 kHz with index 3.
    reject(invalid);
    invalid[5] = 0x17;
    for (const auto reserved : {0xb4, 0xf4}) {
        invalid[6] = static_cast<std::uint8_t>(reserved);
        reject(invalid);
    }
    // Extra input cannot supply bits to a TOC truncated by its declared raw size.
    invalid = std::to_array(plain);
    invalid[3] = 2;
    CHECK(probe_ac4_frame(invalid).status == Ac4Status::error);
    invalid[3] = 4;
    reject(invalid); // Single presentation cannot fit.
    invalid[5] = 0x07;
    invalid[6] = 0x47;
    invalid[7] = 0xff;
    reject(invalid); // Unterminated payload_base extension.
    invalid[7] = 0xc0;
    reject(invalid); // Offset beyond raw frame.
    invalid[6] = 0x4f;
    invalid[7] = 0xff;
    reject(invalid); // Unterminated presentation count.
    invalid[3] = 16;
    for (std::size_t i = 7; i < invalid.size(); ++i) invalid[i] = 0xff;
    reject(invalid); // Oversized presentation count.
}
} // namespace

int main() try {
    incremental();
    toc();
    shared_groups();
    embedded_and_fragmented();
    external_groups();
    legacy_components();
    size_extensions();
    presentation_ids();
    shared_payloads();
    shared_direct_objects();
    assembly();
    boundaries();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
