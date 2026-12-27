// SPDX-License-Identifier: Apache-2.0
// Ear filters from one AES69 (SOFA) file: SimpleFreeFieldHRIR, FIR data at
// 48 or 96 kHz, two receivers, the listener looking along x with z up, and no
// Data.Delay. The file is read from memory with libmysofa's reader
// (third_party/mysofa); a build without it returns HrtfError::unavailable.
#pragma once

#include "external_hrtf.hpp"

#include <cstddef>
#include <span>
#include <string>

namespace ooa {

inline constexpr std::size_t max_sofa_bytes = std::size_t{256} << 20;

// Files above 256 MiB return invalid_file. Directions come from the
// SourcePosition (spherical in degrees, or cartesian); distances are not
// compensated. The left ear is the receiver with the larger y. The
// provenance carries the file's SHA-256 and its text attributes, each cut
// to 512 bytes.
[[nodiscard]] ExternalFiltersResult load_sofa_hrtf(std::span<const std::byte> file, std::string name);

} // namespace ooa
