// SPDX-License-Identifier: Apache-2.0
// Experimental OAR renderer for IAMF frames: element PCM, positions and gains
// rendered by liboar to named loudspeakers or to two ears.
// See docs/formats/iamf-oar.md.
#pragma once

#include "ooa/binaural_filters.hpp"
#include "ooa/head_pose.hpp"
#include "ooa/iamf_reader.hpp"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ooa {

enum class OarTarget : std::uint8_t {
    stereo,         // L, R
    surround_5_1,   // L, R, C, LFE, Ls, Rs
    surround_7_1,   // L, R, C, LFE, Lss, Rss, Lrs, Rrs
    surround_5_1_4, // 5.1 then Ltf, Rtf, Ltb, Rtb
    surround_7_1_4, // 7.1 then Ltf, Rtf, Ltb, Rtb
    binaural,       // left ear, right ear
    // 16 outputs, liboar's order (BS.2051 system H subset): Lw, Rw, C, LFE,
    // Lrs, Rrs, L, R, Lss, Rss, Ltf, Rtf, Ltb, Rtb, Lts, Rts. The +-60 degree
    // pair, which liboar and BS.2051 call front left/right, has the wide
    // roles; the +-30 degree pair the front left/right roles.
    surround_9_1_6,
    mono,
    surround_3_1_2,   // top fronts at +/-45 degrees
    surround_5_1_2,   // top fronts at +/-30 degrees
    surround_7_1_2,   // top fronts at +/-45 degrees
    surround_7_1_5_4, // Includes four bottom speakers.
    surround_10_2_9_3,
    system_e, system_f, system_g
};

enum class OarStatus : std::uint8_t { ok, invalid_argument, unsupported, renderer_failure, invalid_state };

struct OarChannel {
    std::string name;             // OAR channel label, e.g. "M+030", or "left_ear".
    std::optional<Speaker> speaker; // Role and nominal position; absent for ears.
};

struct OarRendererConfig {
    OarTarget target{OarTarget::stereo};
    // Loudspeaker targets take any rate; binaural takes 48 kHz, the rate of
    // liboar's binaural filters, so that the declared tail holds.
    std::uint32_t sample_rate{48000};
    // Samples per IAMF frame; every frame must have this length. Binaural
    // rendering takes 32 to 16384 samples (liboar's binaural renderer).
    std::uint32_t block_samples{};
    // Samples per object-position update. 0 selects the finest the target
    // supports, as position_update_samples() reports: one sample for
    // loudspeakers, one block for binaural, whose renderer takes the position
    // at the start of each block. Loudspeakers take 1 to block_samples (liboar
    // evaluates a position at the start of each unit and crossfades over it, so
    // one block delays a change by a block); binaural takes only block_samples.
    std::uint32_t position_unit_samples{};
};

struct OarDiagnostic {
    OarStatus status{};
    std::optional<std::uint32_t> element_id;
    int oar_error{};
    std::string message;
};

// Serial worker on the decoding thread; not a realtime renderer. The limiter
// and loudness processing stay off, so the output is the linear OAR rendering.
class OarRenderer final {
public:
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<OarRenderer> create(
        const OarRendererConfig& config, std::span<const IamfElementInfo> elements, OarDiagnostic& diagnostic);
    // A nonempty name overrides the elements' own binaural filter profiles.
    // Keep the original three-argument entry and configuration layout.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<OarRenderer> create(
        const OarRendererConfig& config, std::span<const IamfElementInfo> elements, OarDiagnostic& diagnostic,
        std::string_view binaural_filters);
    // Binaural only. Each ear supplies 16 consecutive real FIR responses in
    // ACN order, SN3D, at 48 kHz. All 32 responses have equal length
    // (16 to 2048 taps) and finite coefficients. Creation copies the
    // coefficients and reset() retains them.
    // Objects and beds use order 3, scenes of order 1 to 3 use their own
    // ACN components. Order 4 is unsupported. Direct feeds bypass the bank.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<OarRenderer> create(
        const OarRendererConfig& config, std::span<const IamfElementInfo> elements, OarDiagnostic& diagnostic,
        std::span<const float> left_acn, std::span<const float> right_acn);
    OOA_CPP_PUBLIC ~OarRenderer();
    OarRenderer(const OarRenderer&) = delete;
    OarRenderer& operator=(const OarRenderer&) = delete;

    [[nodiscard]] OOA_CPP_PUBLIC const std::vector<OarChannel>& channels() const noexcept;
    // Samples before an input sample appears at the output, and the number of
    // samples a response continues after its input sample (filter length - 1).
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t delay_samples() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t tail_samples() const noexcept;
    // Samples per object-position update in effect.
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t position_update_samples() const noexcept;

    // One block per output channel, block_samples long. Codec-invalid input
    // samples are silenced before filtering; source planes remain intact.
    // Submit frames in timeline order; reset before a seek and re-submit
    // head poses, since the trajectory consumes past points.
    // Each sub-mix's output
    // mix gain (frame.output_mix_gains[i] for sub-mix i) applies to its own
    // elements. A frame refused by validation leaves the renderer as it was;
    // if liboar fails after taking part of a frame, the renderer refuses
    // further calls until reset().
    [[nodiscard]] OOA_CPP_PUBLIC OarStatus render(const IamfFrame& frame, std::vector<std::vector<float>>& output);
    // Switch between speaker layouts on a worker. Supply the last accepted
    // frame to prime the new target's position interpolator. No extra samples
    // are delivered. A successful change invalidates references to channels();
    // failure leaves the original renderer ready for the next frame.
    [[nodiscard]] OOA_CPP_PUBLIC OarStatus set_speaker_target(OarTarget target, const IamfFrame& previous);
    // After the last frame: the remaining tail_samples of every channel.
    [[nodiscard]] OOA_CPP_PUBLIC OarStatus drain(std::vector<std::vector<float>>& output);
    // Binaural only: the head's pose at a sample of the frames' clock
    // (IamfFrame::info.start_sample). World-locked elements keep their place in
    // the scene while the head turns; head-locked ones and those rendered as
    // stereo turn with it. Poses are given in order of time, in advance of the
    // frames they apply to; between two the head turns by the shortest way at
    // constant speed, before the first it holds that one and after the last it
    // stays. A pose for the last one's sample replaces it. liboar takes the
    // pose at the end of each block and turns there from the last block's in
    // steps of 32 samples, the first block taking it throughout; it leaves
    // turns of less than one degree for later. reset() discards the poses;
    // without any the head looks along y. invalid_argument for a quaternion
    // that is not finite or not of length 1 (within 0.001) and for a sample
    // before the last one's, unsupported for a loudspeaker target.
    [[nodiscard]] OOA_CPP_PUBLIC OarStatus add_head_pose(std::int64_t sample, const HeadPose& pose);
    // Discards filter history and pending metadata; the next frame renders as from a fresh instance.
    [[nodiscard]] OOA_CPP_PUBLIC OarStatus reset();
    [[nodiscard]] OOA_CPP_PUBLIC const OarDiagnostic& diagnostic() const noexcept;

private:
    struct State;
    explicit OarRenderer(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

} // namespace ooa
