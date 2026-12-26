// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>
#include <ooa/speaker_layout.hpp>

#include <array>
#include <memory>
#include <optional>
#include <vector>

namespace ooa {

// Nominal presentation indices. A declared copy can have fewer speakers.
enum class TruehdPresentation { two_channel, six_channel, eight_channel, fourth, automatic };

struct TruehdPcmResult {
    static constexpr unsigned max_channels = 16;
    static constexpr unsigned max_frames = 160;
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{};
    std::string_view error{};
    std::uint64_t output_sample{};
    unsigned sample_rate{}, frames{}, channels{};
    unsigned presentation{}, substream_mask{};
    // Static storage, valid after reset and destruction. OOA places sides before rears.
    std::span<const SpeakerRole> speakers{};
    // Presentation 3 has signals in declared slot order instead of a speaker layout.
    std::vector<OamdSlot> fourth_slots{};
    // New metadata on this AU only. Coded offsets are preserved as read.
    // TruehdRenderer::push_native specifies the supported timing at 96 kHz.
    std::optional<TruehdOamd> oamd{};
    // Signed 24-bit interleaved PCM at sample_rate Hz. Read frames * channels on unit_ready.
    std::array<std::int32_t, max_frames * max_channels> pcm{};
    // Non-padding EXTRA_DATA without an Evolution declaration in the current major sync.
    bool uninterpreted_extra{};
};

// Serial worker for aligned FBA at a single sample rate. Begin at a major sync.
// Compatibility presentations use 44.1 or 48 kHz and their 2x/4x rates. Fourth signals use 48 or 96 kHz.
// Four-substream carriers require an explicit presentation.
// Resubmit the unconsumed suffix after each AU. A failure is sticky until reset.
class TruehdDecoder {
  public:
    TruehdDecoder();
    explicit TruehdDecoder(TruehdPresentation presentation);
    // Independent checkpoint including partial AU bytes and predictors.
    TruehdDecoder(const TruehdDecoder&);
    ~TruehdDecoder();
    [[nodiscard]] TruehdPcmResult push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdPcmResult finish() noexcept;
    void reset() noexcept;

  private:
    struct State;
    std::unique_ptr<State> state_;
    TruehdPresentation presentation_;
};

} // namespace ooa
