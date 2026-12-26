// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_decoder.hpp"
#include "eac3_header.hpp"

namespace ooa::eac3 {

using Stage = Eac3DecodeStage;
using Status = Eac3DecodeStatus;

[[noreturn]] inline void fail(Status status, Stage stage, std::uint64_t source, int detail = 0,
                       std::optional<std::size_t> bit = {}) {
    throw Eac3DecodeDiagnostic{status, stage, detail, source, bit};
}

// Stable diagnostic codes for invalid audio (INDA) and unsupported tools (PAWE).
inline constexpr int invalid_audio = -0x41444e49;
inline constexpr int unsupported_tool = -0x45574150;

// TS 102 366 Table E.1.4 in transmission order. The one-based signal IDs
// preserve the libooa plane order across presentations.
struct Location {
    unsigned id{};
    SpeakerRole role{};
};
inline constexpr Location centre{3, SpeakerRole::centre};

inline std::array<Location, 6> coded_channels(std::uint16_t map) noexcept {
    using R = SpeakerRole;
    struct Field { Location first, second{}; };
    constexpr std::array<Field, 16> locations{{
        {{1, R::front_left}}, {centre}, {{2, R::front_right}},
        {{10, R::surround_left}}, {{11, R::surround_right}},
        {{7, R::front_left_of_centre}, {8, R::front_right_of_centre}},
        {{5, R::rear_left}, {6, R::rear_right}}, {{9, R::back_centre}}, {{12, R::top_centre}},
        {{34, R::surround_direct_left}, {35, R::surround_direct_right}},
        {{32, R::wide_left}, {33, R::wide_right}},
        {{13, R::top_front_left}, {15, R::top_front_right}}, {{14, R::top_front_centre}},
        {{44, R::top_surround_left}, {45, R::top_surround_right}}, {{36, R::lfe2}}, {{4, R::lfe}}
    }};
    std::array<Location, 6> channels{};
    std::size_t count = 0;
    for (std::size_t i = 0; i < locations.size(); ++i) {
        if (!(map & (0x8000U >> i))) continue;
        channels[count++] = locations[i].first;
        if (locations[i].second.id) channels[count++] = locations[i].second;
    }
    return channels;
}

struct SelectedFrame {
    std::size_t byte_offset{};
    bool swapped{};
    std::span<const std::uint8_t> bytes;
    std::vector<std::uint8_t> normalized;
    eac3::Header header;

    void read(const Eac3SyncframeResult& input, std::uint64_t origin) {
        byte_offset = input.byte_offset;
        swapped = input.frame.header.byte_order == Eac3ByteOrder::word_swapped;
        bytes = input.frame.bytes;
        if (swapped) {
            normalized.resize(bytes.size());
            for (std::size_t i = 0; i < bytes.size(); ++i) normalized[i] = bytes[i ^ 1U];
            bytes = normalized;
        }
        // TS 103 420 §8.3 requires the complexity byte when decoding Type A.
        // Generic E-AC-3 carriers leave the contents of addbsi opaque.
        if (!eac3::parse_header(bytes, header) ||
            (header.eac3_extension_type_a && header.addbsi_bytes < 2))
            fail(Status::corrupt_audio, Stage::bitstream_header, origin + byte_offset,
                 header.parser_detail ? header.parser_detail : invalid_audio);
    }
};

} // namespace ooa::eac3
