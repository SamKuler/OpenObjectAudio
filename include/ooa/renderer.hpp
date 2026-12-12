// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"

namespace ooa {

enum class RenderError {
    none, invalid_layout, invalid_sample_rate, epoch_mismatch, sample_rate_mismatch,
    discontinuity, drained, missing_speaker, unsupported_object_layout,
    unsupported_adm_distance, undefined_physical_direction, numeric_overflow, backend_failure,
    unsupported_adm_direct_speaker, invalid_screen, diffuse_without_decorrelation, unsupported_hoa
};

struct RenderedAudio {
    FrameInfo info;
    SpeakerLayout layout; // The target order is also the PCM plane order.
    std::vector<std::vector<float>> planes;
};

struct RenderResult {
    RenderError error{};
    std::optional<RenderedAudio> audio;
    std::optional<ElementId> element{}; // Source element for a per-element error.
};

class EarRenderer;

struct EarRendererOptions {
    // The reproduction screen for ADM screenRef and screenEdgeLock: by default
    // the BS.2076 default screen. Without a screen both change nothing.
    std::optional<AdmScreen> screen = AdmPolarScreen{};
    // BS.2127 decorrelation of the diffuse part of ADM objects. It delays all
    // output by delay_samples() and leaves tail_samples() after the input.
    // Without it, an object with nonzero diffuse returns
    // diffuse_without_decorrelation.
    bool decorrelate = false;
};

struct RendererSetup {
    RenderError error{};
    std::unique_ptr<EarRenderer> renderer;
};

// Serial worker renderer. Allocation failures propagate. The known-scene input
// consists of the frame's bound elements. Native sidecar blobs remain opaque.
class EarRenderer final {
public:
    // An options screen whose edges are undefined returns invalid_screen.
    [[nodiscard]] static OOA_CPP_PUBLIC RendererSetup create(SpeakerLayout target, std::uint32_t sample_rate,
        std::uint64_t epoch, EarRendererOptions options = {});
    OOA_CPP_PUBLIC ~EarRenderer();

    // Any valid target admits identity-matched DirectSpeakers. Polar point
    // objects require a qualified role set and measured unit response at each
    // installed speaker direction. An uncovered source direction can still
    // return unsupported_object_layout for that frame.
    [[nodiscard]] OOA_CPP_PUBLIC bool supports_objects() const noexcept;
    // Higher-order Ambisonics elements decode on the targets that admit
    // objects (BS.2127 AllRAD design over the same point source panner);
    // other targets return unsupported_hoa.
    [[nodiscard]] OOA_CPP_PUBLIC bool supports_hoa() const noexcept;
    // Qualified target for ADM DirectSpeakers. Source metadata and fallback
    // direction are checked when processing each element.
    [[nodiscard]] OOA_CPP_PUBLIC bool supports_adm_direct_speakers() const noexcept;
    // Renders the entire media interval, including codec preroll and padding.
    // An error returns no audio and preserves the next accepted sample position.
    // With decorrelation, output sample t holds the direct sound of input
    // sample t - delay_samples() and the decorrelated diffuse sound up to t.
    [[nodiscard]] OOA_CPP_PUBLIC RenderResult process(const SceneFrame& frame);
    // Zero without decorrelation; then 255 and 511 samples (BS.2127 filters).
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t delay_samples() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t tail_samples() const noexcept;
    // Ends the input. drain() discards any tail; flush() returns it, as
    // tail_samples() samples after the last processed frame, when a frame was
    // processed and the renderer has a tail, and otherwise no audio.
    void drain() noexcept { drained_ = true; }
    [[nodiscard]] OOA_CPP_PUBLIC RenderResult flush();
    // The samples flush() would return now: tail_samples() once a frame was
    // processed, until flush, drain or reset; otherwise 0.
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t pending_tail_samples() const noexcept;
    // Also clears the delay and filter history.
    OOA_CPP_PUBLIC void reset(std::uint64_t new_epoch) noexcept;

private:
    struct ObjectPanner;
    struct AdmDirectPanner;
    struct Decorrelator;
    struct HoaDecoder;
    EarRenderer(SpeakerLayout target, std::uint32_t sample_rate, std::uint64_t epoch,
                const EarRendererOptions& options);
    SpeakerLayout target_;
    std::uint32_t sample_rate_;
    std::uint64_t epoch_;
    std::optional<std::int64_t> next_sample_;
    bool drained_{};
    std::unique_ptr<ObjectPanner> objects_;
    std::unique_ptr<AdmDirectPanner> adm_direct_;
    std::unique_ptr<Decorrelator> decorrelator_;
    std::unique_ptr<HoaDecoder> hoa_;
};

} // namespace ooa
