// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"

namespace ooa {

enum class RenderError {
    none, invalid_layout, invalid_sample_rate, epoch_mismatch, sample_rate_mismatch,
    discontinuity, drained, missing_speaker, unsupported_object_layout,
    unsupported_adm_distance, undefined_physical_direction, numeric_overflow, backend_failure,
    unsupported_adm_direct_speaker, invalid_screen, diffuse_without_decorrelation, unsupported_hoa,
    invalid_block_length, unknown_binaural_filters, invalid_head_pose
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
namespace detail { struct LayoutMixHistory; struct MixLevels; }

struct EarRendererOptions {
    // Playback screen for linked physical points and ADM screenRef and
    // screenEdgeLock. The BS.2076 screen is the default. nullopt disables mapping.
    std::optional<AdmScreen> screen = AdmPolarScreen{};
    // BS.2127 decorrelation of the diffuse part of ADM objects. It delays all
    // output by delay_samples() and leaves tail_samples() after the input.
    // Without it, an object with nonzero diffuse returns
    // diffuse_without_decorrelation.
    bool decorrelate = false;
    // Preserve identity matches and route missing bed channels by direction
    // on qualified loudspeaker layouts. LFE needs a dedicated output.
    // With at least one custom ID, enable the OOA equal-power panner on
    // 1..64 feeds. This supports point sources, direct beds and HOA.
    bool adapt_bed = false;
    // Common physical or virtual loudspeaker radius in metres, 0.1 to 100.
    // Zero leaves it unspecified. HOA with nonzero nfc_ref_dist then
    // returns unsupported_hoa, even on a layout with unit directions.
    double hoa_playback_distance_m{};
    // Physical point panning on the nominal 5.1 bus (TS 103 584).
    bool psr_5_1{};
    // Use automatic virtual speakers on nominal 7.1, 5.1.4 or 7.1.4.
    bool psr_auto{};
    // Use the loudspeaker cube for ADM Cartesian objects.
    bool adm_allocentric{};
    // Native Cartesian routing for ADM DirectSpeakers is separately selectable.
    bool adm_allocentric_direct{};
};

struct RendererSetup {
    RenderError error{};
    std::unique_ptr<EarRenderer> renderer;
};

// Serial worker renderer. Allocation failures propagate. The known-scene input
// consists of the frame's bound elements. Native sidecar blobs remain opaque.
class EarRenderer final {
public:
    // Undefined screen edges return invalid_screen. A nonzero playback
    // radius outside the supported range returns unsupported_hoa.
    [[nodiscard]] static OOA_CPP_PUBLIC RendererSetup create(SpeakerLayout target, std::uint32_t sample_rate,
        std::uint64_t epoch, EarRendererOptions options = {});
    OOA_CPP_PUBLIC ~EarRenderer();

    // Resume a live stream independently in a new epoch, at the same next
    // sample and with its object gains, delay and filter history. Returns null
    // after drain or a successful flush, until reset.
    [[nodiscard]] OOA_CPP_PUBLIC std::unique_ptr<EarRenderer> clone(std::uint64_t new_epoch) const;

    // Any valid target admits identity-matched DirectSpeakers. Named
    // layouts qualify by measured unit response at each speaker direction.
    // Custom arrays require adapt_bed and share power at coincident feeds.
    // An uncovered direction or unsupported extent can still return
    // unsupported_object_layout for that frame.
    [[nodiscard]] OOA_CPP_PUBLIC bool supports_objects() const noexcept;
    // Higher-order Ambisonics elements decode on the targets that admit
    // objects (BS.2127 AllRAD design over the same point source panner);
    // other targets return unsupported_hoa. Near-field compensation also
    // requires a playback radius. Conversion between unequal radii covers
    // orders 1 to 7 at 8 to 384 kHz. Its IIR state ends with each component
    // and adds no delay or flush samples.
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
    void drain() noexcept {
        reset(epoch_);
        drained_ = true;
    }
    [[nodiscard]] OOA_CPP_PUBLIC RenderResult flush();
    // The samples flush() would return now: tail_samples() once a frame was
    // processed, until flush, drain or reset; otherwise 0.
    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t pending_tail_samples() const noexcept;
    // Also clears the delay, filters and per-object loudspeaker gains.
    OOA_CPP_PUBLIC void reset(std::uint64_t new_epoch) noexcept;

private:
    friend class SceneBinauralRenderer;
    friend void recycle_output(EarRenderer&, RenderedAudio&&) noexcept;
    friend struct detail::MixLevels;
    RenderResult process_with_levels(const SceneFrame&, detail::MixLevels*);
    // Filter changes preserve panning on the same virtual speaker layout.
    RenderResult process_continuing(const SceneFrame& frame, const EarRenderer& previous, double output_gain,
                                    detail::MixLevels* levels);
    struct ObjectPanner;
    struct AdmDirectPanner;
    struct Decorrelator;
    struct HoaDecoder;
    EarRenderer(SpeakerLayout target, std::uint32_t sample_rate, std::uint64_t epoch,
                const EarRendererOptions& options);
    EarRenderer(const EarRenderer& source, std::uint64_t new_epoch);
    SpeakerLayout target_;
    std::uint32_t sample_rate_;
    std::uint64_t epoch_;
    std::optional<std::int64_t> next_sample_;
    bool drained_{};
    bool adapt_bed_{};
    std::unique_ptr<ObjectPanner> objects_;
    std::unique_ptr<AdmDirectPanner> adm_direct_;
    std::unique_ptr<Decorrelator> decorrelator_;
    std::unique_ptr<HoaDecoder> hoa_;
    std::shared_ptr<const detail::LayoutMixHistory> mix_history_;
};

} // namespace ooa
