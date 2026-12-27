// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/speaker_layout.hpp>

#include <array>
#include <cstddef>
#include <memory>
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

// Input-major linear gains include the global scale of each assigned EQ.
// With responses enabled, each input gets its relative 58-band amplitude
// response. An empty result means all input EQ responses are flat.
using DownmixResponses = std::vector<std::array<float, 58>>;

// Append one channel group's rows for a common output layout. The reader
// spans exactly DownmixMatrixLenBits, even when groups share a matrix.
[[nodiscard]] std::string_view append_downmix_matrix(BitReader bits, DownmixLayout input,
                                                     DownmixLayout output, std::vector<float>& gains,
                                                     DownmixResponses* responses = nullptr);

void mix_pcm(std::span<const float> source, std::size_t inputs, std::span<const float> gains,
             std::span<float> target) noexcept;

class DownmixStft {
public:
    static constexpr std::size_t hop = 256;
    // Zero active outputs selects passive mixing with frequency-dependent EQ.
    DownmixStft(std::size_t inputs, std::size_t active_outputs, const DownmixResponses& responses);
    DownmixStft(DownmixStft&&) noexcept;
    DownmixStft& operator=(DownmixStft&&) noexcept;
    ~DownmixStft();

    // Consume one interleaved input hop as scratch and return the previous
    // output hop. Discard the first output after construction or reset.
    void process(std::span<float> source, std::span<const float> gains, std::span<float> target) noexcept;
    void reset() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ooa::mpegh
