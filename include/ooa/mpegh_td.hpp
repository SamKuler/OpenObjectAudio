// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/mpegh_stream.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace ooa::mpegh {

struct TdBlock {
    std::string_view error{};
    int backend_error{};
    unsigned td_mask{}; // Bit i is one for a time-domain core in channel i.
    std::span<const float> pcm{}; // Interleaved. Valid until the next call.
};

// Experimental source-tree worker. Feed one bare MPEG-H configuration and
// complete access units in coded order. Reconfigure after a discontinuity
// or a decode error. MHAS truncation always uses the 48 kHz clock.
class TdDecoder {
public:
    enum class Clock { core, playback };
    explicit TdDecoder(Clock clock = Clock::core);
    ~TdDecoder();
    [[nodiscard]] std::string_view configure(std::span<const std::uint8_t> config);
    [[nodiscard]] TdBlock decode(std::span<const std::uint8_t> frame, MpeghTruncation trim = {});
    [[nodiscard]] unsigned sample_rate() const noexcept { return clock_ == Clock::core ? 32000 : 48000; }
    [[nodiscard]] unsigned frame_samples() const noexcept { return clock_ == Clock::core ? 1024 : 1536; }
    // Group delay of the optional 3:2 conversion, in output samples.
    [[nodiscard]] unsigned resampler_delay_samples() const noexcept { return clock_ == Clock::core ? 0 : 30; }
    [[nodiscard]] unsigned channels() const noexcept;

private:
    Clock clock_;
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::mpegh
