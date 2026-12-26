// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/eac3_access_unit.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace ooa::eac3 {

struct Header {
    Eac3StreamType stream_type{};
    int substream_id{};
    int acmod{};
    bool lfeon{};
    bool is_eac3{};
    int num_blocks{};
    int sample_rate{};
    int fscod{}; // Base rate code 0..2, including fscod2 at half rate.
    int sr_shift{};
    bool channel_map_present{};
    std::uint16_t channel_map{}; // Effective locations in TS 102 366 Table E.1.4 order.
    std::array<int, 2> dialnorm{}; // Raw five-bit words, second programme only in dual mono.
    std::array<std::optional<std::uint8_t>, 2> compr{};
    std::optional<unsigned> bsmod{}; // Present in E-AC-3 informational metadata.
    bool conversion_sync{}; // convsync (type 0) or blkid (type 2), implicit for six blocks.
    unsigned addbsi_bytes{};
    bool eac3_extension_type_a{};
    unsigned type_a_complexity{}; // TS 103 420 §8.3 prefix 0x01 followed by the index.
    std::size_t bsi_end{}; // First bit of audfrm (E-AC-3) or audblk (AC-3), from syncword.
    int parser_detail{};
};

// acmod is a three-bit code. Dual mono uses the L/R carrier slots until selection.
[[nodiscard]] std::uint16_t default_channel_map(int acmod, bool lfeon) noexcept;
[[nodiscard]] int fullband_channels(int acmod) noexcept;
[[nodiscard]] int mapped_channel_count(std::uint16_t map) noexcept;

// One complete big-endian syncframe. On failure only parser_detail is meaningful.
[[nodiscard]] bool parse_header(std::span<const std::uint8_t> normalized, Header& out) noexcept;
// The declared auxiliary range of a parsed syncframe. A zero-length
// range still marks the upper bound of the audio syntax.
[[nodiscard]] std::optional<BitRange> auxiliary_data(std::span<const std::uint8_t> normalized,
                                                     const Header& header) noexcept;
// Check the original syncframe in standard byte order.
[[nodiscard]] bool valid_crc(std::span<const std::uint8_t> normalized) noexcept;

} // namespace ooa::eac3
