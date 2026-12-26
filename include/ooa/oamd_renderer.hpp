// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/joc_scene_binding.hpp>
#include <ooa/oamd_coordinates.hpp>
#include <ooa/oamd_isf.hpp>
#include <ooa/renderer.hpp>

namespace ooa {

enum class OamdLayout {
    stereo,
    surround_5_1,
    surround_7_1,
    surround_5_1_2_top_side,
    surround_5_1_4,
    surround_7_1_2_top_side,
    surround_7_1_4,
    // L, R, C, LFE, Ls, Rs, Lb, Rb, Lw, Rw, Tfl, Tfr, Tsl, Tsr, Tbl, Tbr: the
    // S448 Table A.9 (22.2) speakers and panner targets of a 9.1.6 room.
    surround_9_1_6,
    surround_7_1_6, // Same order, omitting Lw/Rw.
    surround_9_1_4, // Same order, omitting Tsl/Tsr.
    surround_9_1,   // 7.1 followed by Lw/Rw.
    surround_9_1_2_top_side,
    surround_5_1_6, // 5.1 followed by Tfl/Tfr, Tsl/Tsr, Tbl/Tbr.
    surround_5_1_2_top_front
};
[[nodiscard]] SpeakerLayout make_oamd_layout(OamdLayout preset);

enum class OamdRenderProfile {
    native_room_s420_s448_v1 = 0,
    native_room_s420_s448_v2 = 1,
    ooa_room_v1 = 2,
    ooa_isf_reference_v1 = 3,
    // ooa_isf_reference_v1 plus an approximate ISF matrix for 9.1.6, which
    // TS 103 190-2 does not define: the 7.1.4 matrix through S448 panning.
    ooa_isf_916_approx_v1 = 4,
    // Reference controls plus signed coefficient redistribution from the
    // matching base layout to added wides and top sides (OOA approximation).
    ooa_isf_overlap_v1 = 5,
    // Unit-sphere panning for ordered physical targets. ISF uses the
    // signed 7.1.4 reference followed by a projection onto those directions.
    ooa_polar_v1 = 6,
};
enum class OamdColdStart { silence_until_first_update, first_target };
struct OamdRenderConfig {
    SpeakerLayout target;
    std::uint32_t sample_rate{};
    std::uint64_t epoch{};
    std::optional<OamdTargetScreen> screen;
    OamdColdStart cold_start{OamdColdStart::silence_until_first_update};
    // create() copies the target matrices. Profiles 3–5 also use the 5.1.4
    // reference. Profile 4 uses 7.1.4 for 9.1.6. Profile 5 uses 7.1,
    // 7.1.2, 5.1.4 or 7.1.4 according to the shared speaker roles.
    std::span<const OamdIsfMatrixView> isf_matrices{};
    OamdRenderProfile profile{OamdRenderProfile::native_room_s420_s448_v2};
};

enum class OamdRenderError {
    none,
    invalid_layout,
    invalid_sample_rate,
    invalid_screen,
    epoch_mismatch,
    sample_rate_mismatch,
    discontinuity,
    topology_change,
    drained,
    invalid_bound_frame,
    missing_metadata,
    reserved_metadata,
    unsupported_element,
    ambiguous_frame_controls,
    unsupported_bed_distribution,
    missing_isf_matrix,
    unsupported_isf = missing_isf_matrix, // Previous name for absent ISF support.
    unsupported_balance,
    unsupported_warp,
    missing_screen,
    undefined_position,
    empty_zone,
    numeric_overflow,
    invalid_isf_matrix,
    unsupported_profile,
    unsupported_isf_trim
};
struct OamdRenderDiagnostic {
    std::shared_ptr<const JocBindingMetadata> source;
    std::optional<std::size_t> element_index, slot_index;
    std::optional<OamdDiagnostic> native_issue;
    std::optional<OamdOrigin> property_origin;
};
struct OamdRenderResult {
    OamdRenderError error{};
    std::optional<RenderedAudio> audio;
    std::optional<OamdRenderDiagnostic> diagnostic;
};
class OamdRenderer;

// One bound frame's rendering, prepared by OamdRenderer::prepare on the decoding
// worker: the input rows of the frame and the gain ramps between its OAMD
// activations. It refers to neither the renderer nor anything the renderer
// keeps, and it borrows the frame's PCM: the frame must outlive execute().
// Preparing into a plan reuses its storage; create, prepare into and destroy
// plans on the worker, never while the plan executes.
class OamdRenderPlan {
public:
    OamdRenderPlan() noexcept;
    ~OamdRenderPlan();
    OamdRenderPlan(OamdRenderPlan&&) noexcept;
    OamdRenderPlan& operator=(OamdRenderPlan&&) noexcept;
    // The rendered interval and its output plane count; empty and 0 before a
    // successful prepare and after a failed one.
    [[nodiscard]] FrameInfo info() const noexcept;
    [[nodiscard]] std::size_t channels() const noexcept;
    // Writes channels() planes of info().sample_count samples, in the target
    // order, replacing their contents. It allocates, locks, waits and throws
    // nothing, keeps no state and can run on an audio callback thread while
    // the worker prepares later plans. An empty plan or another plane count
    // returns invalid_bound_frame and writes nothing. A non-finite output
    // sample returns numeric_overflow after the planes are written.
    [[nodiscard]] OamdRenderError execute(std::span<float* const> planes) const noexcept;
    struct Data; // Defined by the renderer.

private:
    friend class OamdRenderer;
    std::unique_ptr<Data> data_;
};

struct OamdRendererSetup {
    OamdRenderError error{};
    std::unique_ptr<OamdRenderer> renderer;
};

// Serial worker: create, process, prepare, drain and reset run on the decoding
// worker; a prepared plan executes on any thread (see OamdRenderPlan). The S420
// room/screen, actual-speaker snap and zone profile uses S448 nominal panner
// targets, Cartesian extent, divergence and D+1 ramps.
// V2 applies the S420 Y warp to direct objects in 5.1 rooms with any upper layer.
// In a two-height room the matching upper bed pair routes at unity and the
// other upper beds fold to their side's height speaker at sqrt(1/2).
// OOA room v1 transports labelled bed sends and applies height-dependent
// front/back balance and capped surround/height trim to beds and points.
// Exterior positions project radially onto the room. LFE routes exclusively to
// a target LFE plane. A stereo target presents the two full-range planes.
// Before the first known event the output is silent. With a current event at
// cold start, the silence policy runs its ramp from zero at its original onset,
// while first_target applies its endpoint immediately. Recovering an interrupted
// pre-seek ramp requires replay. Continuous playback carries the last applied gain.
class OamdRenderer final {
public:
    // Default for configurations that omit the profile field.
    static constexpr auto profile = OamdRenderProfile::native_room_s420_s448_v2;
    static constexpr std::uint32_t latency_samples = 0;
    static constexpr std::size_t max_outputs = 64;
    [[nodiscard]] static constexpr bool supports_profile(OamdRenderProfile value) noexcept {
        return value == profile || value == OamdRenderProfile::ooa_room_v1 ||
               value == OamdRenderProfile::ooa_isf_reference_v1 ||
               value == OamdRenderProfile::ooa_isf_916_approx_v1 ||
               value == OamdRenderProfile::ooa_isf_overlap_v1 || value == OamdRenderProfile::ooa_polar_v1;
    }
    [[nodiscard]] static OamdRendererSetup create(OamdRenderConfig config);
    [[nodiscard]] OamdRenderProfile render_profile() const noexcept;
    ~OamdRenderer();
    // Render the full media interval, including filter preroll and tail. Errors
    // preserve the last successful position and gains for retry.
    [[nodiscard]] OamdRenderResult process(const JocBoundFrame& frame);
    // The worker half of process(): validates the frame and computes its gains
    // into plan, then advances the renderer past the frame. The result carries
    // no audio. An error clears the plan and keeps the renderer's position and
    // gains, as process() does. Gains depend on metadata alone, so the next
    // frame can be prepared before this plan executes, and each plan renders
    // its own interval. An output overflow found by execute() does not roll
    // the renderer back.
    [[nodiscard]] OamdRenderResult prepare(const JocBoundFrame& frame, OamdRenderPlan& plan);
    void drain() noexcept;
    void reset(std::uint64_t new_epoch) noexcept;

private:
    struct State;
    explicit OamdRenderer(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

} // namespace ooa
