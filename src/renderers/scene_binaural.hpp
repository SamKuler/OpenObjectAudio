// SPDX-License-Identifier: Apache-2.0
// Scene frames and rendered beds feed liboar's binaural renderer through
// its 9.1.6 virtual loudspeakers. See docs/rendering.md.
#pragma once

#include "external_hrtf.hpp"
#include "head_trajectory.hpp"
#include "ooa/binaural_filters.hpp"
#include "ooa/renderer.hpp"

#include <memory>
#include <optional>
#include <string>

namespace ooa {

struct SceneBinauralConfig {
    // liboar and scene frames use 48 kHz. A rendered bed may also use a
    // precomputed 96 kHz filter bank on a matching 96 kHz clock.
    std::uint32_t sample_rate{48000};
    // liboar filters blocks of this many samples, 32 to 16384; other lengths
    // return invalid_block_length. Frames may have any length: the renderer
    // collects whole blocks, which delays the output by block_samples - 1.
    std::uint32_t block_samples{256};
    std::uint64_t epoch{};
    // Scene renderer options (screen, decorrelation of ADM diffuse).
    EarRendererOptions options{};
    // The name of a filter set: one of liboar's (binaural_filter_sets()) or
    // of external_filters; any other returns unknown_binaural_filters.
    std::string filters{default_binaural_filter_set};
    // The upstream renderer supplies a speaker bed via process_bed().
    // This bypasses the scene renderer and its screen and diffuse options.
    bool rendered_bed{};
    // Keep the virtual loudspeaker history for stationary-listener seek
    // points, whether the input comes from a scene or a rendered bed.
    bool retain_bed_history{};
    // Include bed history, effective block rotations and pending head poses.
    bool retain_head_poses{};
    // Further sets the renderer and its clones can select, rendered by the
    // library's own spherical-harmonic engine (sh_binaural.hpp) through the
    // same virtual loudspeakers. Names must be unique and differ from
    // liboar's. Name conflicts, null entries and invalid banks return
    // unknown_binaural_filters.
    std::vector<std::shared_ptr<const ExternalBinauralFilters>> external_filters;
};

class SceneBinauralRenderer;

struct SceneBinauralSetup {
    RenderError error{};
    std::unique_ptr<SceneBinauralRenderer> renderer;
};

// Serial worker renderer with two outputs, the left and the right ear.
// Allocation failures propagate.
class SceneBinauralRenderer final {
public:
    [[nodiscard]] static SceneBinauralSetup create(const SceneBinauralConfig& config);
    ~SceneBinauralRenderer();
    SceneBinauralRenderer(const SceneBinauralRenderer&) = delete;
    SceneBinauralRenderer& operator=(const SceneBinauralRenderer&) = delete;

    // A live stream with retained history can resume in a new epoch.
    // With any submitted poses this requires retain_head_poses. The copy rebuilds
    // liboar on its first complete block, including a block during flush().
    [[nodiscard]] std::unique_ptr<SceneBinauralRenderer> clone(std::uint64_t new_epoch) const;

    // The virtual loudspeakers in liboar's 9.1.6 order and at the directions
    // of its binaural renderer (upper layer at 45 degrees). The scene renderer
    // renders to them; the LFE feed enters liboar as a source at azimuth 0,
    // elevation -30 degrees, liboar's LFE direction in its smaller layouts.
    [[nodiscard]] static SpeakerLayout virtual_layout();

    // Check continuity and room for the complete response before advancing
    // an upstream renderer.
    [[nodiscard]] RenderError check_frame(const FrameInfo& info) const noexcept;
    // In rendered_bed mode each plane feeds the virtual speaker of its role.
    // The input includes decoder tail frames with their own codec-valid
    // ranges. The output clock and filter response follow process().
    [[nodiscard]] RenderResult process_bed(RenderedAudio&& bed);

    // Output planes 0 and 1 are the left and right ear; the audio's layout is
    // empty. delay_samples() measures direct-path alignment. The diffuse
    // FIR can respond 255 samples earlier with decorrelation. Samples
    // outside the frame's codec-valid range are silenced before rendering. A
    // bed channel without a virtual loudspeaker of its role is a point source
    // at its own position, else at the role's nominal BS.2051 direction, and
    // returns missing_speaker when it has neither; a second LFE joins the
    // first. A frame the scene renderer refuses returns its error. A refused
    // frame leaves the renderer as it was. After a failure inside liboar, an overflow of its
    // output or an exception, frames return backend_failure until reset().
    [[nodiscard]] RenderResult process(const SceneFrame& frame) { return process_with_levels(frame, nullptr); }
    [[nodiscard]] RenderResult process_with_levels(const SceneFrame&, detail::MixLevels*);
    // Takes the filter set (liboar's or an external one of the configuration)
    // for the frames that follow: their sound passes it
    // from the first sample on, while the sound before rings out through the
    // sets it entered. The set stays in effect across reset(). An unknown
    // name returns unknown_binaural_filters and leaves the selection intact.
    // The next process() prepares a new instance if needed.
    [[nodiscard]] RenderError select_filters(std::string_view name);
    [[nodiscard]] const BinauralFilterSet& filters() const noexcept;
    // The head's pose at a sample of the frames' clock, for the sound of the
    // input at that sample: sources keep their place in the scene while the
    // head turns. Poses are given in order of time, in advance of the frames
    // they apply to; between two the head turns by the shortest way at
    // constant speed, before the first it holds that one and after the last it
    // stays. A pose for the last one's sample replaces it. liboar takes the
    // pose at the end of each block and turns there from the last block's in
    // steps of 32 samples; turns below 1.0001 degrees accumulate.
    // reset() discards the poses; without any the head looks along y. A
    // quaternion that is not finite or not of length 1 (within 0.001), or a
    // sample before the last one's, returns invalid_head_pose.
    [[nodiscard]] RenderError add_head_pose(std::int64_t sample, const HeadPose& pose);
    // block_samples - 1, and 255 more with decorrelation.
    [[nodiscard]] std::uint32_t delay_samples() const noexcept;
    // Samples after the last frame: the length of the filters in effect less
    // one, the scene renderer's tail (511 with decorrelation) and
    // block_samples - 1.
    [[nodiscard]] std::uint32_t tail_samples() const noexcept;
    // The samples flush() would return now, based on the sets which
    // actually received input, including earlier responses still ringing; 0
    // after flush or drain and before the first frame.
    [[nodiscard]] std::uint32_t pending_tail_samples() const noexcept;
    // Ends the input. drain() discards the tail; flush() returns it, or no
    // audio when no frame was rendered.
    void drain() noexcept;
    [[nodiscard]] RenderResult flush();
    // Discards the filter history; the next frame renders as in a new
    // instance.
    void reset(std::uint64_t new_epoch) noexcept;

private:
    struct Backend;
    explicit SceneBinauralRenderer(const SceneBinauralConfig& config);
    RenderError prepare_filters();
    RenderResult render_ears(const FrameInfo& info);
    SpeakerLayout layout_;
    std::optional<EarRendererOptions> options_; // Absent for rendered beds.
    std::uint32_t scene_delay_{}, scene_tail_{};
    std::unique_ptr<Backend> backend_;
    std::uint64_t epoch_;
    std::int64_t next_sample_{}; // The sample after the last frame.
    bool rendered_{}, drained_{}, broken_{};
};

} // namespace ooa
