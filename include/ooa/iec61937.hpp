// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

// One repetition period of interleaved 16-bit little-endian carrier words,
// including Pa/Pb/Pc/Pd and zero stuffing. The words carry compressed data.
struct Iec61937Burst {
    std::vector<std::uint8_t> bytes;
    std::uint32_t carrier_rate_hz{};
    std::uint16_t carrier_channels{};
    std::uint16_t carrier_frames{};
    std::uint16_t pc{}; // Burst-info.
    std::uint16_t pd{}; // Length-code in the units specified by the data type.
};

struct Iec61937Result {
    std::string_view error{}; // Empty on success. Errors refer to static strings.
    std::size_t byte_offset{}; // Failing input frame or boundary.
    Iec61937Burst burst{}; // Owned output on success, empty on error.
    // Zero when the requested presentation depends on an extension or asset.
    std::uint32_t source_rate_hz{}, source_channels{};
    std::uint8_t blocks_per_syncframe{}; // AC-3 / E-AC-3 primary.
    bool eac3_type_a{}, eac3_joc_aux{}; // Declaration and paired auxiliary evidence, not decoded audio.
    std::uint16_t eac3_channel_map{}; // TS 102 366 Table E.1.4, single programme.
};

// Offline packing checks framing and transport fields. Optional E-AC-3
// evidence never changes the payload or determines packing success.
// Supply one AC-3 frame or one complete six-block E-AC-3 access unit at
// 32, 44.1 or 48 kHz. E-AC-3 requires constant blocks per syncframe and
// convsync or blkid on the first short frame. Word order is per syncframe.
[[nodiscard]] Iec61937Result pack_iec61937_ac3(std::span<const std::uint8_t> access_unit);

// Supply one normal DTS core frame of 512, 1024 or 2048 samples.
// Both byte orders and 14-bit packing are normalized to the core bitstream.
[[nodiscard]] Iec61937Result pack_iec61937_dts_core(std::span<const std::uint8_t> frame);

// Select the backward-compatible Core declared by one DTS-HD presentation.
// A standalone Core is presentation zero. Extensions stay out of this carrier.
// This one-shot call requires a complete frame. For an embedded Core split
// across AUs, use create_dts_compatible in the transport C API.
[[nodiscard]] Iec61937Result pack_iec61937_dts_compatible(std::span<const std::uint8_t> access_unit,
                                                         unsigned presentation);

} // namespace ooa
