// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/oamd_renderer.hpp>
#include "../oamd_isf_format.hpp"

#include <numeric>
#include <utility>

namespace ooa::oamd_render {
using Matrix = std::vector<std::vector<float>>; // [bound input slot][actual output plane]

using IsfMatrices = std::array<Matrix, detail::isf_rings.size()>;
using XYZ = std::array<double, 3>;
using Targets = std::vector<XYZ>;
using Gains = std::vector<double>;

struct PannerSpeakers {
    Targets positions; // Full-band speakers in the caller's output order.
    std::vector<std::size_t> channels;
};
inline constexpr std::array isf_reference_roles{
    SpeakerRole::front_left, SpeakerRole::front_right, SpeakerRole::centre,
    SpeakerRole::surround_left, SpeakerRole::surround_right, SpeakerRole::top_front_left,
    SpeakerRole::top_front_right, SpeakerRole::top_rear_left, SpeakerRole::top_rear_right};
struct IsfReference {
    IsfMatrices matrices; // [format][canonical input row][reference role]
    PannerSpeakers speakers;
    std::array<Gains, isf_reference_roles.size()> neutral_sends;
};

// The extended layouts share the reference control residuals.
[[nodiscard]] constexpr bool uses_isf_reference(OamdRenderProfile profile) {
    return profile == OamdRenderProfile::ooa_isf_reference_v1 ||
           profile == OamdRenderProfile::ooa_isf_916_approx_v1 ||
           profile == OamdRenderProfile::ooa_isf_overlap_v1;
}

struct PolarGeometry;
struct Target {
    SpeakerLayout layout;
    IsfMatrices isf; // [format][canonical M/U/L/Z row][target plane]
    unsigned mid{}, top{}; // S448 surround/rear and upper speaker counts.
    OamdRenderProfile profile{OamdRenderer::profile};
    std::optional<IsfReference> reference;
    std::shared_ptr<const PolarGeometry> polar;
};
[[nodiscard]] OamdRenderError prepare_polar(Target&, std::span<const OamdIsfMatrixView>);
[[nodiscard]] Gains polar_gains(const Target&, XYZ, OamdZones, bool snap, const XYZ& size, double divergence);
[[nodiscard]] Gains polar_bed(const Target&, OamdSpeaker, double depth_shift);
[[nodiscard]] std::optional<Target> qualify(SpeakerLayout layout);
[[nodiscard]] Gains bed_gains(const Target&, const OamdBedSlot&, std::span<const OamdSlot>);

[[nodiscard]] XYZ coordinate(SpeakerRole role);
[[nodiscard]] PannerSpeakers panner_speakers(const Target& target, OamdZones zones);
[[nodiscard]] Gains point_gains(const Targets& speakers, const XYZ& position);
[[nodiscard]] double controlled_y(double y, bool warp, double balance);
[[nodiscard]] double trim_db(const OamdTrimConfig& trim, const Target& target, const XYZ& position);

// TS 103 190-2 Table 61 and TS 103 420 Table 11b share the M/U/L/Z sequence.
[[nodiscard]] constexpr std::optional<unsigned> isf_row_index(OamdIsfSlot slot) {
    if (slot.format >= detail::isf_rings.size()) return {};
    const auto& counts = detail::isf_rings[slot.format];
    const auto ring = static_cast<unsigned>(slot.ring);
    if (ring >= counts.size() || slot.number == 0 || slot.number > counts[ring]) return {};
    return std::accumulate(counts.begin(), counts.begin() + ring, slot.number - 1);
}
[[nodiscard]] OamdRenderError prepare_isf(Target& target, std::span<const OamdIsfMatrixView> tables);
[[nodiscard]] const std::vector<float>* isf_row(const IsfMatrices& matrices, OamdIsfSlot slot);

// One gain endpoint selects one layout, warp and trim config. M and U/L/Z
// have separate controls. Exempt slots share only the global warp.
class IsfProjections {
public:
    IsfProjections(const Target& target, const OamdTrimConfig& trim, bool warp)
        : target_(target), trim_(trim), warp_(warp) {}
    [[nodiscard]] OamdRenderError row(OamdIsfSlot slot, Gains& result, bool exempt = false);

private:
    const Target& target_;
    OamdTrimConfig trim_;
    bool warp_;
    struct Send {
        double gain;
        Gains moved; // Empty at the original reference direction.
    };
    using Layer = std::array<std::optional<Send>, isf_reference_roles.size()>;
    std::optional<Layer> listener_, vertical_, untrimmed_;
    [[nodiscard]] OamdRenderError project(const Target&, OamdIsfSlot, Gains&, bool exempt);
};

[[nodiscard]] std::pair<OamdRenderError, std::optional<Target>> setup(OamdRenderConfig& config);
[[nodiscard]] const OamdTrim* controls_of(const OamdFrame& native);
[[nodiscard]] OamdRenderError check_source(const OamdFrame& native, OamdRenderDiagnostic& diagnostic);
[[nodiscard]] OamdRenderError calculate(const Target& target, const std::optional<OamdTargetScreen>& screen,
                                        const OamdFrame& native, const OamdUpdate& update, const OamdFrame& controls,
                                        Matrix& gains, OamdRenderDiagnostic& diagnostic);

// A frame control element applies to the object update carried by its source.
// This also checks unsupported standalone elements before rendering their interval.
[[nodiscard]] OamdRenderError check_source(const std::shared_ptr<const JocBindingMetadata>& source,
                                           OamdRenderDiagnostic& diagnostic);
[[nodiscard]] OamdRenderError endpoint(const Target& target, const std::optional<OamdTargetScreen>& screen,
                                       const JocBoundUpdate& event, Matrix& gains,
                                       OamdRenderDiagnostic& diagnostic);
[[nodiscard]] OamdRenderError compare_controls(const Target& target,
                                               const std::optional<OamdTargetScreen>& screen,
                                               const JocBoundUpdate& event, const Matrix& gains,
                                               const std::shared_ptr<const JocBindingMetadata>& other,
                                               OamdRenderDiagnostic& diagnostic);
} // namespace ooa::oamd_render
