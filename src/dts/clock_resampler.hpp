// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace ooa::dts {

// Input frame m and output frame n sit at m / input_rate and
// n / output_rate seconds. Positions are kept as exact integers on the
// least common clock, so long streams and late starts do not drift.
// The signal is zero before input frame 0 and, once end() is called, after
// the last pushed frame. A stream of N input frames converts to the output
// frames before the same instant, ceil(N * output_rate / input_rate).
class ClockResampler {
public:
    // Independent 44.1 and 48 kHz programmes. first_output selects the
    // absolute output frame of the first read().
    // Push input from first_input() on: earlier frames do not contribute.
    ClockResampler(unsigned input_rate, unsigned output_rate, unsigned channels,
                   std::uint64_t first_output = 0);
    static bool supported(unsigned input_rate, unsigned output_rate) noexcept;
    // ExSS assets with matching 128 ms intervals on the 32 kHz clock.
    static ClockResampler extended(unsigned input_rate, unsigned output_rate, unsigned channels);

    unsigned channels() const noexcept { return channels_; }
    std::uint64_t first_input() const noexcept { return first_input_; }
    // Input frames after the aligned position, and the same support in output frames.
    unsigned lookahead() const noexcept;
    unsigned output_lookahead() const noexcept;

    void push(std::span<const float> interleaved);
    void end() noexcept { ended_ = true; }
    bool ended() const noexcept { return ended_; }
    std::uint64_t pushed() const noexcept { return pushed_; } // Next absolute input frame.
    std::uint64_t produced() const noexcept { return produced_; } // Next absolute output frame.
    // Output frames after the input end, or all, once end() was called.
    static std::uint64_t output_length(std::uint64_t input_frames, unsigned input_rate,
                                       unsigned output_rate) noexcept;
    std::uint64_t available() const noexcept;
    // The next frames output frames, interleaved. Throws when unavailable.
    std::vector<float> read(unsigned frames);

private:
    struct Bank;
    ClockResampler(std::shared_ptr<const Bank> bank, unsigned channels);
    std::shared_ptr<const Bank> bank_;
    unsigned channels_{};
    bool ended_{};
    std::uint64_t first_input_{}, base_{}, pushed_{}, produced_{};
    std::vector<float> input_; // Interleaved input frames from base_.
};

} // namespace ooa::dts
