// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/joc_decoder.hpp>
#include <ooa/scene_frame.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace ooa {

enum class JocSignalStatus {
    ok, need_input, need_output, end_of_stream, input_closed, invalid_chunk_size,
    invalid_interval, invalid_parameters, incompatible_base_layout,
    unsupported_phase_shift, unsupported_clip_gain,
    missing_matrix, numerical_failure
};

enum class JocSignalBoundary { continuous, stream_start, discontinuity, configuration_change };

enum class JocSignalProfile { unshifted, ooa_phase_48k_v1, ooa_phase_hz_v1 };

struct JocSignalTiming {
    std::uint32_t delay_samples{577};
    std::uint32_t tail_samples{1152};
    bool operator==(const JocSignalTiming&) const = default;
};

struct JocSignalFormat {
    JocSignalProfile name;
    JocSignalTiming timing;
};
// Configurations 3 and 4 use coefficients fitted at the source rate.
// The one-argument overload describes 48 kHz streams.
[[nodiscard]] std::optional<JocSignalFormat> joc_signal_format(unsigned downmix_config,
                                                               std::uint32_t sample_rate) noexcept;
[[nodiscard]] std::optional<JocSignalFormat> joc_signal_format(unsigned downmix_config) noexcept;

enum class JocClipGainInterpretation {
    etsi_103420,    // 1 + (y/32) * 2^(x-4), printed in §6.3.3.2.
    encoded_downmix // (1 + y/32) * 2^(x-4) restores the encoded downmix.
};

struct JocSignalOptions {
    JocClipGainInterpretation clip_gain_interpretation{JocClipGainInterpretation::encoded_downmix};
};

struct JocSignalInfo {
    std::uint64_t epoch{};
    std::uint32_t sample_rate{};
    // Media sample of the first PCM value, including preroll. The decoder
    // subtracts timing.delay_samples from the physical output clock.
    std::int64_t start_sample{};
    std::uint32_t sample_count{};
    JocSignalBoundary boundary{};
    bool filter_tail{}; // Samples produced while draining the filter histories.
    JocSignalProfile profile{JocSignalProfile::unshifted};
    JocSignalTiming timing{};
    // Input-domain linear ramp at owner samples 0..256; absent on the filter tail.
    struct ClipRamp { double start{}, target{}; };
    std::optional<ClipRamp> clip_gain;
};

// A slice owns its backing storage. Row indices are JOC matrix indices.
class JocSignalBlock {
public:
    [[nodiscard]] const JocSignalInfo& info() const noexcept { return info_; }
    [[nodiscard]] std::size_t row_count() const noexcept;
    // index must be less than row_count().
    [[nodiscard]] std::span<const float> row(std::size_t index) const noexcept;
    // Empty when the input has no LFE. Uses the same clock as the rows.
    [[nodiscard]] std::span<const float> lfe() const noexcept;

private:
    friend class JocSignalDecoder;
    struct Planes;
    JocSignalInfo info_;
    std::shared_ptr<const Planes> planes_;
    std::size_t offset_{};
};

struct JocSignalResult {
    JocSignalStatus status{};
    JocSignalBlock block; // Populated for ok.
};

// Serial decoder-worker component. Supply the official TS 103 420 §7.4 QWIN.
// The window and all accepted inputs are owned or consumed before return.
class JocSignalDecoder {
public:
    static constexpr std::uint32_t frame_samples = 1536;
    // Unshifted QMF timing. Each delivered slice carries its active timing.
    static constexpr std::uint32_t peak_delay_samples = JocSignalTiming{}.delay_samples;
    static constexpr std::uint32_t tail_samples = JocSignalTiming{}.tail_samples;

    explicit JocSignalDecoder(std::span<const float, 640> window, JocSignalOptions options = {});
    ~JocSignalDecoder();

    // Check profile, timing, available parameter rows and identified source planes
    // before a host acknowledges a pending stream configuration.
    [[nodiscard]] static JocSignalStatus check_input(const JocDecodedFrame& parameters, const SceneFrame& base);

    // One complete parameter frame and one decoded base bed, identified by
    // speaker roles and signal IDs. Drain the previous block before submitting.
    // Configs 0/1/2 use unshifted QMF. Configs 3/4 use the OOA phase
    // model at 16, 22.05, 24, 32, 44.1 or 48 kHz. Gain fields x, y and
    // the printed scalar must agree as supplied by JocDecoder. Object inputs,
    // including LFE, use the selected scale. A continuous change ramps from the
    // previous scale at input sample 0 to the new scale at sample 256.
    // Splices, time gaps and topology changes start with fresh filter history.
    // Each new sequence applies its first scale immediately.
    // The first output slice carries the boundary. To retain a preceding stream's
    // tail, finish and receive through end_of_stream before calling reset().
    // Validation failures preserve history.
    // A float32 numerical failure requires reset().
    [[nodiscard]] JocSignalStatus submit(const JocDecodedFrame& parameters,
                                         const SceneFrame& base);
    [[nodiscard]] JocSignalResult receive(std::size_t max_samples);

    // Closes input. receive() delivers pending PCM, then the endpoint-held QMF
    // tail for the last accepted sequence, then end_of_stream.
    void finish() noexcept;
    void reset() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa
