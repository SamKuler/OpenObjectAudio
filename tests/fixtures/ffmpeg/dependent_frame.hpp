#pragma once

#include "mono_frame.hpp"

#include <array>
#include <optional>
#include <span>

namespace eac3_fixture {

struct ProgrammeGain {
    unsigned dialnorm = 31;
    std::optional<uint8_t> compr;
    std::optional<uint8_t> dynrng;
};

// TS 102 366 E.1.2.2. An empty size code marks a short continuation
// syncframe (blkid = 0) within the original AC-3 frame.
struct Ac3Source {
    std::optional<unsigned> size_code;
};

struct ChannelCoding {
    // One entry per block after the first. An absent programme-one dynrng word
    // reuses the preceding block's value.
    std::span<const std::optional<uint8_t>> later_dynrng{};
    unsigned short_transform_mask{};
    bool dither_only{};
    unsigned substream_id{};
    bool last_dependent = true;
    uint16_t second_mantissa{};
    std::optional<Ac3Source> ac3_source{};
    unsigned fscod{};
    std::optional<uint8_t> type_a_complexity{};
    bool half_rate{};
};

// TS 102 366 E.1.2: Uncoupled channels. Half-rate frames always contain six blocks.
// At maximum SNR and exponent zero, each coefficient has a 16-bit mantissa.
inline std::vector<uint8_t> channel_frame(unsigned acmod, bool lfe, unsigned first_mantissa,
                                          bool dependent = false,
                                          std::optional<uint16_t> chanmap = std::nullopt,
                                          std::array<ProgrammeGain, 2> gain = {}, ChannelCoding coding = {}) {
    constexpr std::array<unsigned, 8> full_band_channels{2, 1, 2, 3, 3, 4, 4, 5};
    const unsigned fbw = full_band_channels.at(acmod);
    const unsigned channels = fbw + lfe;
    const unsigned type = coding.ac3_source ? 2 : dependent;
    if (coding.later_dynrng.size() > 2 && coding.later_dynrng.size() != 5)
        throw std::invalid_argument("block count");
    const auto blocks = 1u + static_cast<unsigned>(coding.later_dynrng.size());
    std::vector<uint8_t> bytes(128 + (coding.dither_only ? 0 : (fbw * 73 + lfe * 7) * 2 * blocks));
    if (bytes.size() > 4096) throw std::invalid_argument("syncframe size");
    if (type == 1 && coding.last_dependent && !gain[0].compr) gain[0].compr = 0;
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(bytes, pos, width, value);
        pos += width;
    };

    put(16, 0x0b77);
    put(2, type);
    put(3, coding.substream_id);
    put(11, bytes.size() / 2 - 1);
    if (coding.half_rate && blocks != 6) throw std::invalid_argument("half-rate block count");
    put(2, coding.half_rate ? 3 : coding.fscod);
    put(2, coding.half_rate ? coding.fscod : blocks == 6 ? 3 : blocks - 1); // fscod2 or numblkscod
    put(3, acmod);
    put(1, lfe);
    put(5, 16);                      // bsid
    for (unsigned program = 0; program < (acmod ? 1u : 2u); ++program) {
        put(5, gain[program].dialnorm);
        put(1, gain[program].compr.has_value());
        if (gain[program].compr) put(8, *gain[program].compr);
    }
    if (type == 1) {
        put(1, chanmap.has_value());
        if (chanmap) put(16, *chanmap);
    }
    put(2, 0);                       // mixmdate, infomdate
    if (type == 0 && blocks < 6) put(1, 1); // convsync
    if (coding.ac3_source) {
        const auto code = coding.ac3_source->size_code;
        if (blocks < 6) put(1, code.has_value()); // blkid
        if (blocks == 6 || code) put(6, code.value());
    }
    put(1, coding.type_a_complexity.has_value());
    if (coding.type_a_complexity) {
        put(6, 1);                   // addbsil
        put(8, 1);                   // flag_ec3_extension_type_a
        put(8, *coding.type_a_complexity);
    }
    if (blocks == 6) put(2, 2);      // AC-3 style exponents, AHT disabled
    put(10, coding.short_transform_mask ? 64 : 0); // blkswe
    if (acmod > 1) put(blocks, 0);   // cplinu then cplstre reuse
    for (unsigned block = 0; block < blocks; ++block)
        for (unsigned ch = 0; ch < fbw; ++ch) put(2, block == 0 ? 3 : 0); // D45 then reuse
    if (lfe) put(blocks, 1u << (blocks - 1)); // LFE D15 then reuse
    if (type == 0) put(blocks == 6 ? 5 * fbw : 1, 0); // converter exponents
    put(10, coding.dither_only ? 0 : 1023);
    if (blocks > 1) put(1, 0);       // blkstrtinfoe

    for (unsigned block = 0; block < blocks; ++block) {
        if (coding.short_transform_mask) put(fbw, coding.short_transform_mask);
        for (unsigned program = 0; program < (acmod ? 1u : 2u); ++program) {
            auto word = block && !program ? coding.later_dynrng[block - 1] : gain[program].dynrng;
            put(1, word.has_value());
            if (word) put(8, *word);
        }
        put(1, 0);                   // spxinu or spxstre
        if (acmod == 2) put(block ? 1 : 4, 0); // rematstr or rematflg
        if (!block) {
            for (unsigned ch = 0; ch < fbw; ++ch) put(6, 0); // 73 bins
            for (unsigned ch = 0; ch < channels; ++ch) {
                put(4, 0);
                for (int group = 0; group < (ch < fbw ? 6 : 2); ++group) put(7, 62);
                if (ch < fbw) put(2, 0); // gainrng
            }
        }
        if (type == 0) put(1, 0);    // convsnroffste
        if (!coding.dither_only) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                put(16, first_mantissa + 512 * ch);
                put(16, coding.second_mantissa);
                pos += ((ch < fbw ? 73 : 7) - 2) * 16;
            }
        }
    }
    update_crc(bytes);
    return bytes;
}

// Six 5.0 blocks, cfg0 with two dynamic slots. Keep the same syncframe
// size, speaker layout and clock when omitting the declaration or pair.
inline std::vector<uint8_t> five_channel_frame(bool declared, bool paired, unsigned sequence = 1, unsigned fscod = 0) {
    const std::array<std::optional<uint8_t>, 5> blocks{};
    ChannelCoding coding{.later_dynrng = blocks, .dither_only = true, .fscod = fscod};
    if (declared) coding.type_a_complexity = 2;
    auto frame = channel_frame(7, false, 0, false, {}, {}, coding);
    if (paired) {
        std::vector<uint8_t> emdf(two_slot_emdf.begin(), two_slot_emdf.end());
        write(emdf, 237 + 20, 10, sequence); // Sequence count within the cfg0 JOC header.
        put_auxiliary_data(frame, emdf);
    }
    return frame;
}

// Add Lrs/Rrs (cfg1) or Vhl/Vhr (cfg2) to the same 5.0 primary.
inline std::vector<uint8_t> seven_channel_frame(bool heights, bool paired, unsigned sequence) {
    const std::array<std::optional<uint8_t>, 5> blocks{};
    ChannelCoding coding{.later_dynrng = blocks, .dither_only = true};
    if (paired) coding.type_a_complexity = 2;
    auto pair = channel_frame(2, false, 0, true, heights ? 0x0010 : 0x0200, {}, coding);
    if (paired) {
        std::vector<uint8_t> emdf(two_slot_emdf.begin(), two_slot_emdf.end());
        constexpr int joc = 237;
        write(emdf, joc, 3, heights ? 2 : 1);
        write(emdf, joc + 20, 10, sequence);
        // Two 7-column dense rows with coarse +3 on Ls and Rs.
        constexpr int matrix = joc + 30 + 2 * 8;
        write(emdf, matrix, 26, 0);
        write(emdf, matrix + 3, 7, 0b1010100);
        write(emdf, matrix + 13 + 4, 7, 0b1010100);
        put_auxiliary_data(pair, emdf);
    }
    auto frame = five_channel_frame(false, false);
    frame.insert(frame.end(), pair.begin(), pair.end());
    return frame;
}

} // namespace eac3_fixture
