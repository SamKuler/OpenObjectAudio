// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd_renderer.hpp>
#include <ooa/truehd_decoder.hpp>

namespace ooa {

// One decoded 48 kHz AU. On unit_ready, planes are in config.target order
// and own their samples. output_sample is the unwrapped restart clock.
struct TruehdRenderResult {
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{};
    std::string_view error{};
    OamdRenderError render_error{};
    std::uint64_t epoch{}, output_sample{};
    unsigned frames{}, channels{}, substream_mask{};
    std::array<std::array<float, 40>, OamdRenderer::max_outputs> planes{};
};

// One speaker AU at the source sample rate. On unit_ready the native
// output_sample clock and the owned planes use sample_rate Hz.
struct TruehdNativeRenderResult {
    TruehdStatus status{};
    std::size_t consumed_bytes{};
    std::uint64_t byte_offset{};
    std::string_view error{};
    OamdRenderError render_error{};
    std::uint64_t epoch{}, output_sample{};
    unsigned sample_rate{}, frames{}, channels{}, substream_mask{};
    std::array<std::array<float, 80>, OamdRenderer::max_outputs> planes{};
};

[[nodiscard]] std::string_view truehd_render_error(OamdRenderError code) noexcept;

// Units of the outer Evolution sample offset and coverage duration.
// At 96 kHz select an explicit convention only for a known source.
// Both conventions have the same timing at 48 kHz.
enum class TruehdEvolutionClock {
    unambiguous, // At 96 kHz require a zero offset and no declared duration.
    pcm,         // One unit is one source PCM sample.
    metadata_48k // One unit is one 48 kHz sample.
};

class TruehdRenderer;
struct TruehdRendererSetup {
    OamdRenderError error{};
    std::unique_ptr<TruehdRenderer> renderer;
};

// Serial worker for the fourth presentation of a continuous FBA stream.
// Start at the first major sync. Resubmit any unconsumed suffix. AUs before
// the first activation are silent. Check finish() even after the last PCM
// block: a stream without updates or with an onset beyond the tail fails.
// To seek exactly, replay from the beginning or a saved worker state.
class TruehdRenderer {
public:
    // Set config.sample_rate to 48000. The target geometry and gain
    // matrices are shared by both input rates. Opt in for encoders that
    // omit an AU-relative offset of zero.
    [[nodiscard]] static TruehdRendererSetup create(OamdRenderConfig config, bool assume_au_offset = false);
    // create() uses the unambiguous policy. The selected clock survives reset and clone.
    [[nodiscard]] static TruehdRendererSetup create_native(OamdRenderConfig config, bool assume_au_offset,
                                                          TruehdEvolutionClock clock);
    ~TruehdRenderer();
    [[nodiscard]] TruehdRenderResult push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdRenderResult finish() noexcept;
    // push() accepts 48 kHz only. push_native() follows a 48 or 96 kHz
    // stream. At 96 kHz each inner OAMD offset and ramp step spans two
    // PCM samples. Ambiguous outer timing returns unsupported_oamd_clock
    // unless create_native() selected the source's Evolution convention.
    // Both entry points use the same state, reset and finish checks.
    [[nodiscard]] TruehdNativeRenderResult push_native(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdNativeRenderResult finish_native() noexcept;
    void reset(std::uint64_t epoch) noexcept;
    // Independently resume the same stream at the next unconsumed byte.
    // The caller retains that byte position alongside the copy. Buffered
    // input, predictors, metadata, ramps and terminal status are preserved.
    [[nodiscard]] std::unique_ptr<TruehdRenderer> clone(std::uint64_t epoch) const;

private:
    struct State;
    explicit TruehdRenderer(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};
} // namespace ooa
