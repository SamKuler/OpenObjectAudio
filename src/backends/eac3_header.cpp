// SPDX-License-Identifier: Apache-2.0
#include "eac3_header.hpp"
#include "eac3_bits.hpp"
#include "../audio_math.hpp"

#include <bit>

namespace ooa::eac3 {

std::uint16_t default_channel_map(int acmod, bool lfeon) noexcept {
    // TS 102 366 Tables 4.3 and E.1.4. A single surround uses Cs.
    constexpr std::array<std::uint16_t, 8> modes{
        0xa000, 0x4000, 0xa000, 0xe000, 0xa100, 0xe100, 0xb800, 0xf800};
    return static_cast<std::uint16_t>(modes[static_cast<unsigned>(acmod)] | lfeon);
}

int fullband_channels(int acmod) noexcept {
    return std::popcount(default_channel_map(acmod, false));
}

int mapped_channel_count(std::uint16_t map) noexcept {
    // Lc/Rc, Lrs/Rrs, Lsd/Rsd, Lw/Rw, Vhl/Vhr and Lts/Rts each occupy one bit.
    constexpr std::uint16_t pairs = 0x0400 | 0x0200 | 0x0040 | 0x0020 | 0x0010 | 0x0004;
    return std::popcount(map) + std::popcount(static_cast<std::uint16_t>(map & pairs));
}

namespace {

void skip_optional(Bits& bits, unsigned width) noexcept {
    if (bits.read()) bits.skip(width);
}

// TS 102 366 E.1.2.2. mixdef 3 encloses its own variable syntax in a byte count.
void mixing_metadata(Bits& bits, const Header& h) noexcept {
    if (h.acmod > 2) {
        bits.skip(2); // dmixmod
        if (h.acmod & 1) bits.skip(6); // Lt/Rt and Lo/Ro centre levels
        if (h.acmod & 4) bits.skip(6); // surround levels
    }
    if (h.lfeon) skip_optional(bits, 5);
    if (h.stream_type != Eac3StreamType::independent) return;

    skip_optional(bits, 6); // pgmscl
    if (h.acmod == 0) skip_optional(bits, 6);
    skip_optional(bits, 6); // extpgmscl
    switch (bits.read(2)) {
    case 1: bits.skip(5); break;
    case 2: bits.skip(12); break;
    case 3: bits.skip(8 * (bits.read(5) + 2)); break;
    }
    if (h.acmod < 2) skip_optional(bits, 14); // paninfo
    if (h.acmod == 0) skip_optional(bits, 14);
    if (!bits.read()) return; // frmmixcfginfoe
    if (h.num_blocks == 1) bits.skip(5);
    else
        for (int i = 0; i < h.num_blocks; ++i) skip_optional(bits, 5);
}

bool enhanced_metadata(Bits& bits, Header& h) noexcept {
    if (h.stream_type == Eac3StreamType::dependent && bits.read()) {
        h.channel_map_present = true;
        h.channel_map = static_cast<std::uint16_t>(bits.read(16));
        if (!bits.ok()) return false;
        if (mapped_channel_count(h.channel_map) != fullband_channels(h.acmod) + h.lfeon) {
            h.parser_detail = -0x7030c0a; // Preserve the backend's channel-map diagnostic.
            return false;
        }
    }
    if (bits.read()) mixing_metadata(bits, h);
    if (bits.read()) { // infomdate
        h.bsmod = bits.read(3);
        bits.skip(2); // copyrightb, origbs
        if (h.acmod == 2) bits.skip(4);
        if (h.acmod >= 6) bits.skip(2);
        skip_optional(bits, 8); // audprodi
        if (h.acmod == 0) skip_optional(bits, 8);
        if (h.sr_shift == 0) bits.skip(1); // sourcefscod
    }
    if (h.stream_type != Eac3StreamType::dependent)
        h.conversion_sync = h.num_blocks == 6 || bits.read();
    // Table 4.13 describes the original AC-3 size code. frmsiz delimits this E-AC-3 frame.
    if (h.stream_type == Eac3StreamType::converted_from_ac3 && h.conversion_sync && bits.read(6) > 37)
        return false;
    return bits.ok();
}

} // namespace

bool parse_header(std::span<const std::uint8_t> normalized, Header& out) noexcept {
    out = {};
    const auto [error, prefix] = parse_eac3_syncframe_header(normalized);
    if (error != Eac3Error::none || prefix.byte_order != Eac3ByteOrder::big_endian ||
        prefix.frame_bytes != normalized.size())
        return false;

    out.stream_type = prefix.stream_type;
    out.substream_id = prefix.substream_id;
    out.acmod = prefix.audio_coding_mode;
    out.lfeon = prefix.lfe_on;
    out.num_blocks = prefix.audio_blocks;
    out.sample_rate = static_cast<int>(prefix.sample_rate_hz);
    out.is_eac3 = out.stream_type != Eac3StreamType::ac3_core;
    out.channel_map = default_channel_map(out.acmod, out.lfeon);
    out.fscod = normalized[4] >> 6;

    BitReader reader(normalized);
    // auxdatae, crcrsv and crc2 always occupy the last 18 bits.
    (void)reader.limit(normalized.size() * 8 - 18);
    Bits bits(reader);
    if (out.is_eac3) {
        if (out.fscod == 3) { // TS 102 366 V1.2.1 E.1.3.1.5
            out.fscod = (normalized[4] >> 4) & 3;
            out.sr_shift = 1;
        }
        bits.skip(45); // through bsid
    } else {
        // TS 102 366 4.3.2. AC-3 has a variable-width prefix ending in lfeon.
        if (prefix.bitstream_id > 8) out.sr_shift = prefix.bitstream_id - 8;
        bits.skip(51); // through acmod
        if (out.acmod > 2 && (out.acmod & 1)) bits.skip(2); // cmixlev
        if (out.acmod & 4) bits.skip(2); // surmixlev
        if (out.acmod == 2) bits.skip(2); // dsurmod
        bits.skip(1); // lfeon
    }

    const unsigned programmes = out.acmod == 0 ? 2 : 1;
    for (unsigned i = 0; i < programmes; ++i) {
        out.dialnorm[i] = static_cast<int>(bits.read(5));
        if (bits.read()) out.compr[i] = static_cast<std::uint8_t>(bits.read(8));
        if (!out.is_eac3) {
            skip_optional(bits, 8); // language
            skip_optional(bits, 7); // audio production
        }
    }
    if (out.is_eac3) {
        if (!enhanced_metadata(bits, out)) return false;
    } else {
        bits.skip(2); // copyrightb, origbs
        // Both timecodes and their bsid 6 replacements (D.1.2) use 14-bit fields.
        skip_optional(bits, 14);
        skip_optional(bits, 14);
    }
    if (bits.read()) { // addbsie
        const unsigned extra = bits.read(6);
        const unsigned first = bits.read(8);
        out.addbsi_bytes = extra + 1;
        out.eac3_extension_type_a = out.is_eac3 && (first & 1);
        if (extra) {
            const auto second = bits.read(8);
            if (out.is_eac3 && first == 1) out.type_a_complexity = second;
            bits.skip((extra - 1) * 8);
        }
    }
    out.bsi_end = bits.position();
    return bits.ok();
}

std::optional<BitRange> auxiliary_data(std::span<const std::uint8_t> normalized, const Header& header) noexcept {
    // TS 102 366 §§4.3.4–5, E.1.2.5–6. The final 18 bits carry auxdatae,
    // crcrsv and crc2. The optional 14-bit length excludes leading stuffing.
    const auto size = normalized.size();
    const unsigned footer = (unsigned{normalized[size - 4]} << 8) | normalized[size - 3];
    const bool auxiliary = footer & 2;
    const unsigned length = auxiliary ? footer >> 2 : 0;
    const auto limit = size * 8 - (auxiliary ? 32 : 18);
    if (length > limit || limit - length < header.bsi_end) return std::nullopt;
    return BitRange{normalized, limit - length, length};
}

bool valid_crc(std::span<const std::uint8_t> normalized) noexcept {
    if (normalized.size() < 8) return false;
    if ((normalized[5] >> 3) > 10) return crc16_ansi(normalized.subspan(2)) == 0;

    // TS 102 366 6.10.1 truncates both terms in units of 16-bit words.
    const auto words = normalized.size() / 2;
    const auto split = 2 * (words / 2 + words / 8);
    return crc16_ansi(normalized.subspan(2, split - 2)) == 0 && crc16_ansi(normalized.subspan(split)) == 0;
}

} // namespace ooa::eac3
