// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace ooa::dts {

// Rate conversion for one ExSS mix voice between 48 and 96 kHz on a shared
// reference clock. Input sample k at 48 kHz and sample 2k at 96 kHz describe
// the same instant, so the conversion adds no delay. A symmetric Kaiser FIR
// of 161 taps at 96 kHz (pass band to 20 kHz, stop band from 24 kHz) needs
// lookahead() input frames after each output position. The signal is zero
// before the first input frame and, once end() is called, after the last.
// Copies continue independently, which keeps snapshots and preroll exact.
class MixResampler {
public:
    static constexpr unsigned half_taps = 80; // Taps on each side of the centre at 96 kHz.

    MixResampler(unsigned input_rate, unsigned output_rate, unsigned channels);
    static bool supported(unsigned input_rate, unsigned output_rate) noexcept;

    unsigned channels() const noexcept { return channels_; }
    unsigned input_rate() const noexcept { return up_ ? 48000 : 96000; }
    unsigned output_rate() const noexcept { return up_ ? 96000 : 48000; }
    // Input frames beyond the aligned position of the last output frame.
    unsigned lookahead() const noexcept { return up_ ? half_taps / 2 : half_taps; }

    void push(std::span<const float> interleaved);
    void end() noexcept { ended_ = true; }
    bool ended() const noexcept { return ended_; }
    std::uint64_t pushed() const noexcept { return pushed_; }
    std::uint64_t produced() const noexcept { return produced_; }
    // Output frames that can be produced from the input received so far.
    std::uint64_t available() const noexcept;
    // The next frames output frames, interleaved. Throws when unavailable.
    std::vector<float> read(unsigned frames);

    // Prototype taps h[0..2 * half_taps], centre at half_taps, unit DC gain.
    static const std::vector<double>& prototype();

private:
    float sample(std::int64_t index, unsigned channel) const noexcept;
    unsigned channels_{};
    bool up_{}, ended_{};
    std::uint64_t base_{}, pushed_{}, produced_{};
    std::vector<float> input_; // Interleaved input frames from base_.
};

} // namespace ooa::dts
