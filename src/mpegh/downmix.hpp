// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

// Nominal direction in degrees (azimuth positive to the left).
struct DownmixSpeaker {
    int azimuth{}, elevation{};
    bool lfe{};
};

// Nominal geometry of the CICP loudspeakers that a supported downmix
// uses (L, R, C, LFE1, Ls, Rs). Other indices return nothing.
[[nodiscard]] std::optional<DownmixSpeaker> downmix_speaker(unsigned cicp_index) noexcept;

// Decodes one DownmixMatrix() into linear gains, input-major:
// gains[i * outputs.size() + o] scales input signal i into output o.
// The reader must span exactly the coded matrix bits. Matrices with an
// equalizer or a compact template are reported as unsupported.
[[nodiscard]] std::string_view decode_downmix_matrix(BitReader bits, std::span<const DownmixSpeaker> inputs,
                                                     std::span<const DownmixSpeaker> outputs,
                                                     std::vector<float>& gains);

} // namespace ooa::mpegh
