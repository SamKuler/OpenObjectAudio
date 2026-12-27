// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fixtures/ffmpeg/mono_frame.hpp"

#include <optional>

namespace eac3_fixture {

// A/52:2018 Table E2.3, mono with informational metadata (no sourcefscod).
// At SNR +96 and exponents 15,15,15,15,17,19,21,23,24,... the parent
// hearing thresholds yield BAPs 1112, 0012 and 0011 respectively, then
// zeroes. Only bin 2 is nonzero. A shifted threshold index loses framing.
inline Frame half_rate_frame(unsigned fscod2) {
    Frame frame;
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, frame.bytes.size() / 2 - 1);
    put(2, 3);
    put(2, fscod2);
    put(4, 2);             // mono, no LFE
    put(5, 16);
    put(5, 31);
    put(3, 1);             // compre, mixmdate, infomdate
    put(7, 0);             // bsmod, copyrightb, origbs, audprodie, addbsie
    put(4, 8);             // per-block exponents, no AHT, frame SNR
    put(8, 0x22);          // dithflage and skipflde
    put(12, 1 << 10);      // D15, then reuse
    put(5, 0);
    put(10, 264);
    put(1, 0);
    for (int block = 0; block < 6; ++block) {
        put(3, 0);         // no dither, dynrng or SPX
        if (!block) {
            put(6, 0);     // 73 bins
            put(4, 15);
            put(7, 62);
            put(7, 124);
            put(7, 117);
            for (int i = 3; i < 24; ++i) put(7, 62);
            put(2, 0);
        }
        put(1, 0);         // convsnroffste
        put(10, 513);      // one skip byte
        frame.skips.push_back({pos, 8, 0xa0u + static_cast<unsigned>(block)});
        put(8, frame.skips.back().value);
        // Base-3 group with bin 2 at the lowest or highest digit.
        put(5, fscod2 == 0 ? 14 : 22);
        if (fscod2 != 2) put(7, 62); // neutral base-5 group for bin 3
    }
    frame.audio_end = pos;
    update_crc(frame.bytes);
    return frame;
}

// TS 102 366 Table E.1.9, in block order. Digits 0..3 are reuse, D15,
// D25 and D45. The encoder writes the transmitted groups directly.
inline Frame spx_frame(unsigned code, bool explicit_first = false,
                       std::optional<unsigned> location = 64, unsigned length = 12) {
    constexpr std::array<const char*, 32> strategies{
        "100000", "100003", "100020", "100033", "200200", "200203", "200320", "200333",
        "201000", "202003", "202020", "202033", "203200", "203203", "203320", "203333",
        "310000", "310003", "320020", "320033", "320200", "320203", "320320", "320333",
        "331000", "332003", "332020", "332033", "333200", "333203", "333320", "333333"};
    Frame frame;
    frame.bytes.resize(386); // 193 words, 12 bits per block start.
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 192); // Independent 0, frmsiz = 192.
    put(8, 0x32); // 48 kHz, six blocks, mono.
    put(5, 16);
    put(5, 31);
    put(4, 0); // No compression, mixing, informational or additional BSI.
    put(4, 0); // Frame exponent strategy, AHT off, frame SNR.
    put(8, 0xff); // All optional audfrm syntax enabled.
    put(5, code);
    put(5, 0); // Converter exponent strategy.
    put(10, 0); // Zero SNR codes imply no mantissas.
    put(1, location.has_value());
    if (location) {
        put(10, *location);
        put(8, length);
    }
    put(1, 1);
    put(5, 3); // SPX attenuation.
    put(1, !explicit_first);
    const int offsets = pos;
    if (!explicit_first) pos += 5 * 12;
    for (int i = 0; i < 6; ++i) {
        if (i && !explicit_first) write(frame.bytes, offsets + 12 * (i - 1), 12, pos);
        put(3, 2); // Long transform, dither, no dynrng.
        if (i) put(1, 1); // New SPX strategy.
        put(1, i != 0);
        if (i) {
            // Subbands 4..8 begin at bin 73. First use the default four
            // bands, then transmit a three-band grouping and reuse it.
            put(2, 0);
            put(3, 2);
            put(3, 3);
            put(1, i == 2 || (i == 1 && explicit_first));
            if (i == 1 && explicit_first) put(4, 0b0001);
            if (i == 2) put(4, 0b0101);
            if (i != 1) put(1, 1); // First coordinates are implicit.
            put(7, 0);
            put(i == 1 ? 24 : 18, 0);
        }
        if (!i) put(6, 0); // 73 bins below SPX.
        const auto strategy = strategies.at(code)[i] - '0';
        if (strategy) {
            put(4, 10);
            for (int j = 0; j < (24 >> (strategy - 1)); ++j) put(7, 62);
            put(2, 0);
        }
        put(1, !i);
        if (!i) put(11, 0b10010110111); // Standard allocation parameters.
        put(1, 1);
        put(3, 4); // Fast gain.
        put(1, 0); // No converter SNR.
        put(1, 1);
        put(2, !i); // One new delta segment, then reuse.
        if (!i) put(15, 0b000000010001011);
        put(1, 1);
        put(9, 1);
        frame.skips.push_back({pos, 8, 0xb0u + static_cast<unsigned>(i)});
        put(8, frame.skips.back().value);
    }
    frame.audio_end = pos;
    update_crc(frame.bytes);
    return frame;
}

inline Frame gaq_escape_frame() {
    auto frame = mono_frame(6, true, false);
    // Table E.2.5, hebap 16 and gain 4. Replace the first nine-bit
    // mantissa with an escape followed by an eleven-bit large mantissa.
    const int first = frame.gaq_group_offset + 5;
    for (int pos = frame.audio_end - 1; pos >= first + 9; --pos) {
        const auto bit = (frame.bytes.at(pos / 8) >> (7 - pos % 8)) & 1;
        write(frame.bytes, pos + 11, 1, bit);
    }
    write(frame.bytes, first, 9, 0x100);
    write(frame.bytes, first + 9, 11, 0x153);
    for (std::size_t i = 1; i < frame.skips.size(); ++i)
        frame.skips[i].offset += 11;
    frame.audio_end += 11;
    update_crc(frame.bytes);
    return frame;
}

// Stereo AC-3. Only the coupling channel has energy.
// The right channel switches from inverted to in-phase and back while
// retaining identical coordinates (TS 102 366 §§4.3.3 and 6.4).
inline std::vector<std::uint8_t> phase_ac3(bool retransmit, bool compact = false) {
    // 320 kb/s at 44.1 kHz, or 384 kb/s at 48 kHz. The compact case
    // leaves seven spare bits before the CRC.
    std::vector<std::uint8_t> bytes(compact ? 1394 : 1536);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(16, 0);
    put(8, compact ? 0x40 | 27 : 28);
    put(8, 8 << 3);
    put(6, 0b010000); // Stereo, no surround flags or LFE.
    put(5, 31);
    put(7, 0);
    const bool fill = compact && !retransmit;
    put(1, fill); // addbsie
    if (fill) {
        put(6, 18);
        pos += 19 * 8;
    }
    for (int i = 0; i < 6; ++i) {
        put(5, 0); // blksw, dithflag, dynrnge
        put(1, i <= 2);
        if (i <= 2) {
            put(3, 7); // Both channels coupled.
            put(1, i != 1);
            put(10, 0); // Three separate coupling bands from bin 37.
        }
        const bool update = !i || (retransmit && i <= 2);
        for (int ch = 0; ch < 2; ++ch) {
            const bool fresh = !i || (ch && update);
            put(1, fresh);
            if (fresh) put(26, 0x303030);
        }
        if (update && i != 1) put(3, 7);
        put(1, !i);
        if (!i) put(2, 0); // No rematrixing.
        put(6, i ? 0 : 63);
        if (!i) {
            for (int ch = 0; ch < 3; ++ch) {
                put(4, 0);
                for (int j = 0; j < 3; ++j) put(7, 62);
                if (ch) put(2, 0);
            }
        }
        put(1, !i);
        if (!i) put(11, 0b10010110111);
        put(1, !i);
        if (!i) {
            put(6, 63);
            for (int ch = 0; ch < 3; ++ch) put(7, 0b1111100);
        }
        put(1, !i);
        if (!i) put(6, 0);
        put(2, 0); // No delta allocation or skip.
        pos += 37 * 16; // Left
        put(16, 8192); // First coupling mantissa
        pos += (35 + 37) * 16; // Remaining coupling and right
    }
    // Invert the CRC shift register from the 5/8 split to the first word.
    std::uint16_t crc = 0;
    for (auto i = 2 * (bytes.size() / 4 + bytes.size() / 16); i-- > 2;) {
        for (int j = 0; j < 8; ++j)
            crc = static_cast<std::uint16_t>((crc >> 1) ^ ((crc & 1) ? 0xc002 : 0));
        crc ^= static_cast<std::uint16_t>(bytes[i] << 8);
    }
    write(bytes, 16, 16, crc);
    update_crc(bytes);
    return bytes;
}

} // namespace eac3_fixture
