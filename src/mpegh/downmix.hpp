// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/speaker_layout.hpp>

#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

// Nominal direction in degrees (azimuth positive to the left). A role
// can correspond to several distinct CICP loudspeaker indices.
struct BedSpeaker {
    unsigned index;
    int azimuth, elevation;
    SpeakerRole role;
};

struct DownmixLayout {
    unsigned cicp; // Zero for explicit lists and flexible layouts.
    std::span<const BedSpeaker> speakers;
};

// Input-major linear gains. The reader spans exactly DownmixMatrixLenBits.
[[nodiscard]] std::string_view decode_downmix_matrix(BitReader bits, DownmixLayout input,
                                                     DownmixLayout output, std::vector<float>& gains);

} // namespace ooa::mpegh
