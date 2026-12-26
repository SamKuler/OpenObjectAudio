// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/speaker_layout.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

// Nominal direction in degrees (azimuth positive to the left). A role
// can correspond to several distinct CICP loudspeaker indices.
struct BedSpeaker {
    std::optional<unsigned> index; // Absent for an angle without a nominal CICP speaker.
    int azimuth, elevation;
    SpeakerRole role;
    bool low_frequency() const noexcept { return role == SpeakerRole::lfe || role == SpeakerRole::lfe2; }
    bool mirrors(const BedSpeaker& other) const noexcept {
        return azimuth == -other.azimuth && elevation == other.elevation && low_frequency() == other.low_frequency();
    }
    bool operator==(const BedSpeaker&) const = default;
};

struct DownmixLayout {
    unsigned cicp; // Zero for explicit lists and flexible layouts.
    std::span<const BedSpeaker> speakers;
};

// Input-major linear gains. The reader spans exactly DownmixMatrixLenBits.
[[nodiscard]] std::string_view decode_downmix_matrix(BitReader bits, DownmixLayout input,
                                                     DownmixLayout output, std::vector<float>& gains);

} // namespace ooa::mpegh
