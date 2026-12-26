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

[[nodiscard]] std::string_view truehd_render_error(OamdRenderError code) noexcept;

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
    // Opt in for encoders that omit an AU-relative offset of zero.
    [[nodiscard]] static TruehdRendererSetup create(OamdRenderConfig config, bool assume_au_offset = false);
    ~TruehdRenderer();
    [[nodiscard]] TruehdRenderResult push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] TruehdRenderResult finish() noexcept;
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
