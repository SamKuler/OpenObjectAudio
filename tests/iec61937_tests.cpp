// SPDX-License-Identifier: Apache-2.0
#include <ooa/iec61937.hpp>

#include "fixtures/ffmpeg/dependent_frame.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

using Bytes = std::vector<std::uint8_t>;

void check(bool condition, const char* expression, int line) {
    if (!condition)
        throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check((expression), #expression, __LINE__)

Bytes swapped(Bytes frame) {
    if (frame.size() % 2) frame.push_back(0);
    for (std::size_t i = 0; i < frame.size(); i += 2)
        std::swap(frame[i], frame[i + 1]);
    return frame;
}

void append(Bytes& target, const Bytes& frame) {
    target.insert(target.end(), frame.begin(), frame.end());
}

void verify(const ooa::Iec61937Result& result, const Bytes& payload, unsigned rate,
            unsigned frames, unsigned pc, std::size_t pd) {
    CHECK(result.error.empty());
    const auto& burst = result.burst;
    CHECK(burst.carrier_rate_hz == rate && burst.carrier_channels == 2);
    CHECK(burst.carrier_frames == frames && burst.bytes.size() == 4 * frames);
    CHECK(burst.pc == pc && burst.pd == pd);
    const auto word = [&](std::size_t n) -> unsigned {
        return burst.bytes.at(2 * n) + 256U * burst.bytes.at(2 * n + 1);
    };
    CHECK(word(0) == 0xf872 && word(1) == 0x4e1f);
    CHECK(word(2) == pc && word(3) == pd);
    std::size_t n = 4;
    for (std::size_t i = 0; i < payload.size(); i += 2) {
        const unsigned low = i + 1 < payload.size() ? payload[i + 1] : 0;
        CHECK(word(n) == 256U * payload[i] + low);
        ++n;
    }
    CHECK(n + 4 <= burst.bytes.size() / 2);
    while (n < burst.bytes.size() / 2) CHECK(word(n++) == 0);
}

void reject(const ooa::Iec61937Result& result, std::size_t offset = 0) {
    CHECK(!result.error.empty() && result.byte_offset == offset);
    CHECK(result.burst.bytes.empty());
}

void ac3() {
    using ooa::pack_iec61937_ac3;
    auto mono = eac3_fixture::ac3_mono();
    verify(pack_iec61937_ac3(mono), mono, 48000, 1536, 1, 1024);
    mono[5] |= 5; // bsmod in the fixed BSI prefix.
    verify(pack_iec61937_ac3(swapped(mono)), mono, 48000, 1536, 0x501, 1024);
    reject(pack_iec61937_ac3({}));
    reject(pack_iec61937_ac3(std::span(mono).first(mono.size() - 1)));
    auto extra = mono;
    append(extra, mono);
    reject(pack_iec61937_ac3(extra), mono.size());
    extra = mono;
    append(extra, eac3_fixture::mono_frame(6, false, false, true).bytes);
    reject(pack_iec61937_ac3(extra), mono.size());
    mono[5] = 9 << 3; // Half-rate AC-3.
    reject(pack_iec61937_ac3(mono));

    const auto joc = eac3_fixture::mono_with_joc_oamd();
    verify(pack_iec61937_ac3(joc), joc, 192000, 6144, 21, joc.size());
    verify(pack_iec61937_ac3(swapped(joc)), joc, 192000, 6144, 21, joc.size());
}

Bytes short_frame(int blocks, bool first) {
    auto frame = eac3_fixture::mono_frame(blocks, false, false).bytes;
    eac3_fixture::write(frame, 53, 1, first); // convsync
    eac3_fixture::update_crc(frame);
    return frame;
}

void eac3_groups() {
    using ooa::pack_iec61937_ac3;
    for (int blocks : {1, 2, 3}) {
        Bytes canonical, wire;
        const auto dependent = eac3_fixture::mono_frame(blocks, false, false, true).bytes;
        for (int i = 0; i < 6; i += blocks) {
            const auto primary = short_frame(blocks, i == 0);
            append(canonical, primary);
            append(canonical, dependent);
            append(wire, swapped(primary));
            append(wire, dependent);
        }
        verify(pack_iec61937_ac3(wire), canonical, 192000, 6144, 21, canonical.size());
        wire.pop_back();
        reject(pack_iec61937_ac3(wire), canonical.size() - dependent.size());
    }

    auto pair = short_frame(3, true);
    reject(pack_iec61937_ac3(pair), pair.size());
    append(pair, short_frame(3, false));
    verify(pack_iec61937_ac3(pair), pair, 192000, 6144, 21, pair.size());
    eac3_fixture::write(pair, 53, 1, 0);
    reject(pack_iec61937_ac3(pair));
    auto varying = short_frame(1, true);
    const auto second = varying.size();
    append(varying, short_frame(2, false));
    append(varying, short_frame(3, false));
    reject(pack_iec61937_ac3(varying), second);

    // Six one-block frames. Five maximum frames plus one shorter frame
    // leave exactly four zero subframes after the payload.
    for (unsigned last : {4080U, 4082U}) {
        Bytes unit;
        for (int i = 0; i < 6; ++i) {
            auto frame = short_frame(1, i == 0);
            const unsigned size = i == 5 ? last : 4096;
            frame.resize(size);
            eac3_fixture::write(frame, 21, 11, size / 2 - 1);
            append(unit, frame);
        }
        if (last == 4080) verify(pack_iec61937_ac3(unit), unit, 192000, 6144, 21, 24560);
        else reject(pack_iec61937_ac3(unit));
    }
}

void eac3_converted() {
    using ooa::pack_iec61937_ac3;
    // Type 2 has an implicit blkid in a six-block frame. Short continuations
    // carry neither the original AC-3 size code nor a new sync boundary.
    const std::array<std::optional<std::uint8_t>, 5> reuse{};
    for (unsigned blocks : {3u, 6u}) {
        const auto frame = [&](std::optional<unsigned> code) {
            eac3_fixture::ChannelCoding coding{.later_dynrng = std::span(reuse).first(blocks - 1),
                                               .ac3_source = eac3_fixture::Ac3Source{code}};
            return eac3_fixture::channel_frame(1, false, 2048, false, {}, {}, coding);
        };
        auto unit = frame(37);
        auto reserved = frame(38);
        if (blocks == 3) {
            const auto continuation = frame(std::nullopt);
            append(unit, continuation);
            append(reserved, continuation);
            auto orphan = continuation;
            append(orphan, continuation);
            reject(pack_iec61937_ac3(orphan));
        }
        verify(pack_iec61937_ac3(swapped(unit)), unit, 192000, 6144, 21, unit.size());
        reject(pack_iec61937_ac3(reserved));
    }
}

// Transport-only vectors. Exercise the variable-length BSI prefix in front
// of bsmod and convsync, leaving the audio blocks opaque.
Bytes dual_mono(unsigned mode, bool first) {
    Bytes frame{0x0b, 0x77, 0x00, 0x1f, 0x60, 0x80}; // 44.1 kHz, 3 blocks.
    frame.resize(64);
    int pos = 45;
    const auto put = [&](int width, unsigned value) {
        eac3_fixture::write(frame, pos, width, value);
        pos += width;
    };
    put(6, 63); put(8, 9); put(6, 62); // dialnorm, compression, second programme
    put(1, 1); // mixmdate
    put(7, 87); put(1, 0); put(1, 0); // scale factors
    put(2, 3); put(5, 0); put(16, 0); // mixdeflen+2 bytes
    put(1, 0); put(1, 1); put(14, 7); // second pan
    put(1, 1); put(6, 47); put(1, 0); put(6, 53); // block mix
    put(1, 1); put(3, mode); put(2, 0); // infomdate, bsmod, copyright, original
    put(1, 0); put(1, 1); put(8, 14); put(1, 0); // production, sourcefscod
    put(1, first);
    return frame;
}

void eac3_declarations() {
    using namespace eac3_fixture;
    const auto evidence = [](const Bytes& frame, bool declared, bool paired) {
        for (bool reverse : {false, true}) {
            const auto result = ooa::pack_iec61937_ac3(reverse ? swapped(frame) : frame);
            verify(result, frame, 192000, 6144, 21, frame.size());
            CHECK(result.eac3_type_a == declared && result.eac3_joc_aux == paired);
        }
    };
    auto frame = five_channel_frame(true, true);
    evidence(frame, true, true);
    evidence(five_channel_frame(false, true), false, false);
    evidence(five_channel_frame(true, false), true, false);
    evidence(mono_with_joc_oamd(), true, false); // Wrong base for cfg0.
    frame.back() ^= 1;
    evidence(frame, false, false);
    for (const auto [offset, width, value] : {std::array{54, 6, 0}, {60, 8, 3}, {68, 8, 0}, {68, 8, 17}}) {
        auto incomplete = five_channel_frame(true, true);
        write(incomplete, offset, width, value);
        update_crc(incomplete);
        evidence(incomplete, false, false);
    }
    auto conflict = five_channel_frame(true, true);
    write(conflict, 68, 8, 1); // Complexity disagrees with the two slots.
    update_crc(conflict);
    evidence(conflict, true, false);

    // Neither a signature outside auxdata nor an unrelated payload
    // group establishes a pair. Preserve every byte as ordinary DD+.
    auto misplaced = five_channel_frame(true, true);
    write(misplaced, static_cast<int>(misplaced.size() * 8) - 18, 1, 0);
    update_crc(misplaced);
    evidence(misplaced, true, false);
    for (const auto [offset, width, value] : {
             std::array{197, 5, 11}, // Two OAMD payloads.
             {205, 2, 1},            // JOC group 1, OAMD group 2.
             {237, 3, 1},            // JOC requires a seven-channel base.
             {240, 6, 2},            // Three matrix rows, two OAMD slots.
             {77, 2, 1}}) {          // Unsupported OAMD version.
        auto emdf = Bytes(two_slot_emdf.begin(), two_slot_emdf.end());
        write(emdf, offset, width, value);
        auto mismatched = five_channel_frame(true, false);
        put_auxiliary_data(mismatched, emdf);
        evidence(mismatched, true, false);
    }

    // The last dependent owns metadata. Here it replaces the centre.
    const std::array<std::optional<uint8_t>, 5> blocks{};
    auto centre = channel_frame(1, false, 128, true, 0x4000, {},
                                {.later_dynrng = blocks, .type_a_complexity = 2});
    put_auxiliary_data(centre, two_slot_emdf);
    auto group = five_channel_frame(false, false);
    append(group, centre);
    evidence(group, true, true);
    auto wrong = five_channel_frame(true, true);
    append(wrong, channel_frame(1, false, 128, true, 0x4000, {}, {.later_dynrng = blocks}));
    evidence(wrong, false, false);
    auto multiple = five_channel_frame(false, false);
    auto alternate = five_channel_frame(true, true);
    write(alternate, 18, 3, 1);
    update_crc(alternate);
    append(multiple, alternate);
    evidence(multiple, false, false);
}

void eac3_metadata() {
    using ooa::pack_iec61937_ac3;
    // TS 102 366 §4.4.2.31: addbsi is opaque to the carrier, including a
    // one-byte payload whose low bit would signal Type A in a JOC stream.
    Bytes metadata{0x0b, 0x77, 0x00, 0x1f, 0x32, 0x85, 0x04};
    metadata.resize(64);
    for (const auto byte : {0xfe, 0xff}) {
        eac3_fixture::write(metadata, 60, 8, byte);
        verify(pack_iec61937_ac3(metadata), metadata, 192000, 6144, 21, metadata.size());
    }
    eac3_fixture::write(metadata, 54, 6, 63); // Claims 64 bytes inside a 64-byte frame.
    reject(pack_iec61937_ac3(metadata));

    auto pair = dual_mono(4, true);
    const auto second = pair.size();
    append(pair, dual_mono(4, false));
    verify(pack_iec61937_ac3(pair), pair, 176400, 6144, 0x415, pair.size());
    pair.resize(second);
    append(pair, dual_mono(1, false));
    reject(pack_iec61937_ac3(pair), second);
    auto short_bsi = dual_mono(4, true);
    short_bsi.resize(12);
    short_bsi[3] = 5;
    append(short_bsi, dual_mono(4, false));
    reject(pack_iec61937_ac3(short_bsi));

    // A later frame still needs the entire BSI before its own CRC.
    pair = dual_mono(4, true);
    auto truncated = dual_mono(4, false);
    truncated.resize(20); // Contains bsmod, but production info runs into the trailer.
    truncated[3] = 9;
    append(pair, truncated);
    reject(pack_iec61937_ac3(pair), second);
}

// ETSI TS 102 114 Table 5-1, normal core, stereo, 48 kHz.
Bytes core(unsigned blocks, unsigned size) {
    Bytes frame{0x7f, 0xfe, 0x80, 0x01, 0xfc, 0, 0, 0, 0xb5, 0xe0, 1, 0x38, 0, 3};
    frame.resize(size, 0x93);
    eac3_fixture::write(frame, 39, 7, blocks - 1);
    eac3_fixture::write(frame, 46, 14, size - 1);
    return frame;
}

void dts() {
    using ooa::pack_iec61937_dts_core;
    unsigned pc = 11;
    for (unsigned samples : {512U, 1024U, 2048U}) {
        const auto limit = samples * 4 - 16;
        for (auto size : {1019U, limit}) {
            const auto frame = core(samples / 32, size);
            verify(pack_iec61937_dts_core(frame), frame, 48000, samples, pc, 8 * size);
            verify(pack_iec61937_dts_core(swapped(frame)), frame, 48000, samples, pc, 8 * size);
        }
        reject(pack_iec61937_dts_core(core(samples / 32, limit + 1)));
        ++pc;
    }
    // The same 112-byte frame in 64 sign-extended 14-bit words.
    auto unpacked = core(16, 112);
    std::fill(unpacked.begin() + 14, unpacked.end(), 0);
    Bytes packed{0x1f, 0xff, 0xe8, 0x00, 0x07, 0xf0, 0xfc, 0x06,
                 0xfc, 0x2d, 0x1e, 0x00, 0x04, 0xe0, 0x00, 0x03};
    packed.resize(128);
    verify(pack_iec61937_dts_core(packed), unpacked, 48000, 512, 11, 896);
    verify(pack_iec61937_dts_core(swapped(packed)), unpacked, 48000, 512, 11, 896);

    reject(pack_iec61937_dts_core({}));
    reject(pack_iec61937_dts_core(core(8, 128)));
    reject(pack_iec61937_dts_core(core(128, 128)));
    auto frame = core(16, 128);
    frame[4] &= 0x7f; // Termination.
    reject(pack_iec61937_dts_core(frame));
    frame = core(16, 128);
    frame.push_back(0x80);
    reject(pack_iec61937_dts_core(frame), 128);
    reject(pack_iec61937_dts_core(std::span(frame).first(127)));
}

} // namespace

int main() {
    try {
        ac3();
        eac3_groups();
        eac3_converted();
        eac3_metadata();
        eac3_declarations();
        dts();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
