// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace ooa {

// Interleaved PCM conversion within one 32, 44.1 or 48 kHz clock family.
// Sample k at the lower rate and sample k * ratio at the higher rate
// describe the same instant. The symmetric FIR needs
// lookahead() input frames after each output position. The signal is zero
// before the first input frame and, once end() is called, after the last.
// Copies continue independently, which keeps snapshots and preroll exact.
class MixResampler {
public:
    MixResampler(unsigned input_rate, unsigned output_rate, unsigned channels);
    static bool supported(unsigned input_rate, unsigned output_rate) noexcept;

    unsigned channels() const noexcept { return channels_; }
    // FIR support after the aligned position, on the input and output clocks.
    unsigned lookahead() const noexcept;
    unsigned output_lookahead() const noexcept;

    void push(std::span<const float> interleaved);
    void end() noexcept { ended_ = true; }
    bool ended() const noexcept { return ended_; }
    std::uint64_t pushed() const noexcept { return pushed_; }
    std::uint64_t produced() const noexcept { return produced_; }
    // Output frames that can be produced from the input received so far.
    std::uint64_t available() const noexcept;
    // The next frames output frames, interleaved. Throws when unavailable.
    std::vector<float> read(unsigned frames);

    // Symmetric prototype on the higher clock, unit DC gain.
    const std::vector<double>& prototype() const noexcept;

private:
    struct Taps;
    const Taps* taps_; // Immutable coefficients shared by normalised transition and ratio.
    unsigned channels_{};
    bool up_{}, ended_{};
    std::uint64_t base_{}, pushed_{}, produced_{};
    std::vector<float> input_; // Interleaved input frames from base_.
};

} // namespace ooa
