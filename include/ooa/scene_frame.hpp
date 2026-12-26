// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene.hpp"

#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <variant>

namespace ooa {

enum class ElementId : std::uint64_t {};
enum class SignalId : std::uint64_t {};

struct CodecValidRange {
    // Known codec trim boundaries within this frame; end is exclusive.
    std::optional<std::uint32_t> begin;
    std::optional<std::uint32_t> end;
};

struct FrameInfo {
    std::uint64_t epoch{};
    std::uint32_t sample_rate{};
    std::int64_t start_sample{};
    std::uint32_t sample_count{};
    CodecValidRange codec_valid;
};

struct SignalPlane {
    SignalId id{};
    std::vector<float> samples;
};

// ADM object size. Polar: width and height in degrees (0 to 360), depth in
// distance units. Cartesian: width along x, depth along y, height along z,
// each 0 to 1. All zero is a point source.
struct AdmExtent {
    double width{};
    double height{};
    double depth{};
};

// ADM channelLock: the object moves to the nearest loudspeaker, or to the
// nearest within max_distance (Cartesian distance, loudspeakers at unit distance).
struct AdmChannelLock {
    std::optional<double> max_distance;
};

// ADM objectDivergence: value 0 (none) to 1 splits the object into a centre
// source and two sources azimuth_range degrees (0 to 180) to either side.
struct AdmDivergence {
    double value{};
    double azimuth_range{};
};

// ADM zoneExclusion zones: loudspeakers whose nominal position lies inside
// are excluded. A polar zone bounds elevation and azimuth in degrees, the
// azimuth range running anticlockwise (leftwards) from min to max; a
// Cartesian zone bounds x, y and z of the nominal direction at unit distance.
struct AdmPolarZone {
    double min_elevation{}, max_elevation{}, min_azimuth{}, max_azimuth{};
};
struct AdmCartesianZone {
    double min_x{}, max_x{}, min_y{}, max_y{}, min_z{}, max_z{};
};
using AdmZone = std::variant<AdmPolarZone, AdmCartesianZone>;

// An ADM screen: a programme's audioProgrammeReferenceScreen, or the screen a
// renderer reproduces to. Polar: centre azimuth and elevation in degrees, its
// distance (0 to 1) and the azimuth opening angle of the width (0 to 180).
// Cartesian: centre X/Y/Z (each within [-1, 1]) and the width along X (0 to
// 2). The aspect ratio is width over height. The defaults give the BS.2076
// default screen.
struct AdmPolarScreen {
    double aspect_ratio{1.78};
    double azimuth{}, elevation{}, distance{1.0};
    double width_azimuth{58.0};
};
struct AdmCartesianScreen {
    double aspect_ratio{1.78};
    double x{}, y{1.0}, z{};
    double width_x{};
};
using AdmScreen = std::variant<AdmPolarScreen, AdmCartesianScreen>;
// Within those ranges, with a positive polar distance, and not reaching
// behind the listener or over a pole, where its edges are undefined.
[[nodiscard]] OOA_CPP_PUBLIC bool is_valid(const AdmScreen& screen) noexcept;

// ADM screenEdgeLock: horizontal is none, left or right; vertical is none,
// top or bottom.
enum class AdmScreenEdge { none, left, right, top, bottom };
struct AdmScreenEdgeLock {
    AdmScreenEdge horizontal{AdmScreenEdge::none};
    AdmScreenEdge vertical{AdmScreenEdge::none};
};

struct AdmPolarState {
    double azimuth{};   // ADM degrees, left positive.
    double elevation{}; // ADM degrees, up positive.
    double distance{1.0};
    double gain{1.0};   // Linear amplitude.
    AdmExtent extent{};
    std::optional<AdmChannelLock> channel_lock; // Absent when the block does not lock.
    AdmDivergence divergence{};
    std::vector<AdmZone> zone_exclusion; // Authored order.
    // Present when the block sets screenRef: the programme's reference screen,
    // or the default screen when the programme states none.
    std::optional<AdmScreen> screen_ref;
    AdmScreenEdgeLock screen_edge_lock{};
    // ADM diffuse (0 to 1): the share of the power a renderer decorrelates.
    double diffuse{};
};

// ADM Cartesian coordinates as authored: x right, y front, z up, with the
// loudspeaker cube spanning [-1, 1] on each axis.
struct AdmCartesianState {
    double x{};
    double y{1.0};
    double z{};
    double gain{1.0};   // Linear amplitude.
    AdmExtent extent{};
    double diffuse{}; // As for AdmPolarState.
};

template <class State>
struct FrameRamp {
    // Original absolute sample positions, including endpoints outside this frame.
    // At and after end_sample, last is held. A zero-duration ramp sets last.
    std::int64_t begin_sample{};
    std::int64_t end_sample{};
    State first;
    State last;
};

using PhysicalRamp = FrameRamp<ObjectState>;

struct SampleFraction {
    std::uint64_t numerator{};
    std::uint64_t denominator{1};
    bool operator==(const SampleFraction&) const = default;
};

// Renderers interpolate the loudspeaker gains of the two endpoints, not the
// coordinates.
template <class State>
struct AdmRamp {
    // Each integer is the ceiling of the original absolute sample position.
    std::int64_t begin_sample{};
    std::int64_t end_sample{};
    State first;
    State last;
    // Subtract each fraction in [0, 1) from its integer to get the true endpoint.
    SampleFraction begin_fraction{};
    SampleFraction end_fraction{};
    bool operator==(const AdmRamp&) const = default;
};

using AdmPolarRamp = AdmRamp<AdmPolarState>;
using AdmCartesianRamp = AdmRamp<AdmCartesianState>;
// A linear amplitude gain moving from first to last over the ramp.
using AdmGainRamp = AdmRamp<double>;

// One animated value of an IAMF parameter subblock (IAMF section 7.5) that
// runs from a begin to an end sample: step holds start; linear moves from
// start to end in proportion to the sample; bezier follows the quadratic
// Bezier through (begin, start), (control_sample, control) and (end, end),
// whose sample time is itself that Bezier, solved for each sample (section
// 7.5.3). A Bezier control point at relative time 0 is linear (section 3.9.1)
// and arrives here as linear. After the end sample the value is end (step:
// start).
enum class IamfCurveShape : std::uint8_t { step, linear, bezier };
struct IamfCurve {
    IamfCurveShape shape{};
    double start{};
    double end{};
    double control{};             // Bezier only.
    std::int64_t control_sample{}; // Bezier only: within [begin, end].
};
[[nodiscard]] OOA_CPP_PUBLIC double iamf_curve_value(const IamfCurve& curve, std::int64_t begin_sample,
                                                     std::int64_t end_sample, std::int64_t sample) noexcept;

// An IAMF object position over one subblock of its position parameter (IAMF
// sections 3.7.2, 3.7.3 and 7.5), from begin_sample to end_sample and held
// after it until the next motion. Polar values are azimuth and elevation in
// degrees (left and up positive) and the normalized distance (0 to 1); a
// linear subblock moves the direction along the shortest great circle and the
// distance linearly (section 7.5.2), and polar positions are never Bezier.
// Cartesian values are x right, y front and z up within the cube [-1, 1],
// each following its own curve.
enum class IamfCoordinates : std::uint8_t { polar, cartesian };
struct IamfPositionRamp {
    std::int64_t begin_sample{};
    std::int64_t end_sample{};
    IamfCoordinates coordinates{};
    std::array<IamfCurve, 3> values{};
};
// The position at a sample: azimuth, elevation and distance, or x, y and z.
[[nodiscard]] OOA_CPP_PUBLIC std::array<double, 3> iamf_position_at(const IamfPositionRamp& ramp,
                                                                    std::int64_t sample) noexcept;

// One subblock of an IAMF gain in dB (element mix gain, element gain offset
// or output mix gain), from begin_sample to end_sample.
struct IamfGainSubblock {
    std::int64_t begin_sample{};
    std::int64_t end_sample{};
    IamfCurve gain_db{};
};
// One IAMF gain over the frame: contiguous subblocks in time order, the first
// beginning at or before the frame start and the last ending at or after its end.
using IamfGainTrack = std::vector<IamfGainSubblock>;
// The track's gain in dB at a sample of the frame.
[[nodiscard]] OOA_CPP_PUBLIC double iamf_gain_db_at(const IamfGainTrack& track, std::int64_t sample) noexcept;

using ObjectMotion = std::variant<PhysicalRamp, AdmPolarRamp, AdmCartesianRamp, IamfPositionRamp>;

struct MonoObject {
    SignalId signal{};
    ObjectMotion initial;               // Already in effect at frame start.
    std::vector<ObjectMotion> updates;  // Subsequent activations in this frame.
    // IAMF gains: at each sample the signal is scaled by the sum of the
    // tracks' values in dB. Empty is unity.
    std::vector<IamfGainTrack> iamf_gains;
};

// Reference playback positions for the bed's native surround_left/right pair.
enum class SurroundReference { as_labelled, side_pair };

struct DirectSpeakers {
    SpeakerLayout layout;
    std::vector<SignalId> signals; // One signal per speaker in layout order.
    SurroundReference surround_reference{SurroundReference::as_labelled};
    // IAMF gains, as for MonoObject: their sum in dB scales every channel.
    std::vector<IamfGainTrack> iamf_gains;

    [[nodiscard]] OOA_CPP_PUBLIC SpeakerRole playback_role(std::size_t channel) const noexcept;
};

// One ADM DirectSpeakers channel with constant metadata over the frame.
struct AdmDirectSpeaker {
    SignalId signal{};
    // Authored polar position; not used when cartesian is present.
    PolarPosition position{};
    // Present when the block is Cartesian: its X/Y/Z as authored.
    std::optional<CartesianPosition> cartesian;
    std::vector<std::string> speaker_labels; // Authored order.
    std::optional<std::string> common_pack_id; // Common pack directly referencing the channel.
    // Absent bounds use the nominal coordinate. An azimuth range may wrap at 180 degrees.
    std::optional<double> azimuth_min, azimuth_max;
    std::optional<double> elevation_min, elevation_max;
    std::optional<double> distance_min, distance_max;
    std::optional<double> low_pass, high_pass; // ADM channel frequency metadata in Hz.
    double gain{1.0}; // Effective linear amplitude gain.
    // BS.2076-3 jumpPosition gain automation from the preceding block, whose
    // routing is the same: the gain moves from first to last (equal to gain)
    // over the ramp and holds after it.
    std::optional<AdmGainRamp> gain_ramp;
    // Moves the nominal position to the screen edges after label routing.
    AdmScreenEdgeLock screen_edge_lock{};
    // Cartesian bounds in the ADM speaker cube. Missing bounds use the
    // nominal coordinate of that axis.
    std::optional<double> x_min, x_max, y_min, y_max, z_min, z_max;

    bool requires_cartesian_routing() const noexcept {
        return cartesian && (x_min || x_max || y_min || y_max || z_min || z_max ||
                             screen_edge_lock.horizontal != AdmScreenEdge::none ||
                             screen_edge_lock.vertical != AdmScreenEdge::none);
    }
};

// Normalisation of a higher-order Ambisonics signal's spherical harmonics
// (ITU-R BS.2076-2 section 9.2): N3D, SN3D (Schmidt semi-normalised, as in
// AmbiX and IAMF) or FuMa (up to order 3).
enum class HoaNormalization : std::uint8_t { n3d, sn3d, fuma };

// One Ambisonics component: its signal and the order n and degree m of its
// real spherical harmonic, |m| <= n (ACN = n * n + n + m).
struct HoaComponent {
    SignalId signal{};
    std::uint32_t order{};
    std::int32_t degree{};
    double gain{1.}; // Nonnegative linear amplitude, applied before NFC and AllRAD.
};

// A scene-based element: higher-order Ambisonics components, each its own
// signal, in any order and up to order 31; no order and degree twice.
struct HoaScene {
    std::vector<HoaComponent> components;
    HoaNormalization normalization{HoaNormalization::sn3d};
    // IAMF gains, as for MonoObject: their sum in dB scales every component.
    std::vector<IamfGainTrack> iamf_gains;
    double nfc_ref_dist{}; // Production reference radius in metres. Zero disables NFC.
};

// The order and degree of an Ambisonics Channel Number.
[[nodiscard]] constexpr HoaComponent hoa_acn_component(SignalId signal, std::uint32_t acn) noexcept {
    std::int64_t n = 0;
    while ((n + 1) * (n + 1) <= acn) ++n;
    return {signal, static_cast<std::uint32_t>(n), static_cast<std::int32_t>(acn - n * (n + 1))};
}

// Layout-specific replacement of an element's full-band output. Each
// term maps a frame signal directly to one index in the named bus.
// A physical MonoObject can only route its own signal. Its matrix gains
// replace the position-derived gains before per-speaker smoothing.
struct LayoutMixTerm {
    SignalId signal{};
    std::uint32_t output{};
    double gain{};
};

struct LayoutMix {
    std::uint32_t begin{}, end{}; // Half-open sample offsets within this frame.
    bool extend{}, fallback{};    // Accept supersets; defer to a primary match.
    SpeakerLayout layout;
    std::vector<LayoutMixTerm> terms;
};

// Angles are full apertures in degrees. Spans can have gaps, during
// which the source is a point. Snap and exclusions apply to the frame.
struct PointSpread {
    std::uint32_t begin{}, end{}; // Half-open sample offsets within the frame.
    double first{}, second{};    // Width and height, or latitude arc and cap.
};

struct PointControls {
    double snap_angle{};
    bool arc_cap{};
    SpeakerLayout excluded;
    std::vector<PointSpread> spreads;
};

// An authored reference screen centred on the front direction. Only
// directions inside it are linked to the renderer's playback screen.
struct PointScreen {
    double width_azimuth{}, aspect_ratio{}; // Full horizontal angle in degrees, width/height.
};

// Radial endpoints relative to a unit listening sphere. Motion carries
// the direction even at radius zero. Equal radii describe a single point.
struct PointRadius {
    std::uint32_t begin{}, end{};
    double radius{1.0}, radius_aux{1.0};
};

struct PointGeometry {
    std::optional<PointScreen> screen{};
    std::vector<PointRadius> radii; // Frame-relative [begin, end). Gaps use unit radius.
};

struct SceneElement {
    ElementId id{};
    std::variant<MonoObject, DirectSpeakers, AdmDirectSpeaker, HoaScene> content;
    std::vector<LayoutMix> layout_mixes{};
    std::optional<PointControls> point_controls{};
    std::optional<PointGeometry> point_geometry{};
};

struct NativeBlob {
    std::string format_namespace;
    std::uint64_t version{};
    std::uint64_t payload_id{};
    std::uint64_t access_unit{};
    std::uint64_t source_byte_offset{}; // Original stream offset of source syncframe.
    bool word_swapped{}; // Source bit coordinates refer to the unswapped syncframe.
    std::uint64_t source_bit_offset{};
    std::uint64_t bit_count{};
    std::vector<std::uint8_t> bytes; // Normalized MSB-first; unused low bits zero.
};

struct SceneFrameData {
    FrameInfo info;
    std::vector<SignalPlane> planes;
    // Adapter supplies the active set at start_sample. Introductions and removals
    // start a new frame; subsequent frames can carry an unfinished initial ramp.
    std::vector<SceneElement> elements;
    std::vector<NativeBlob> blobs;
};

enum class FrameError {
    none, invalid_sample_rate, invalid_interval, invalid_codec_range,
    invalid_signal_id, duplicate_signal_id, invalid_pcm_length, nonfinite_pcm,
    invalid_element_id, duplicate_element_id, unknown_signal, invalid_bed,
    invalid_motion, conflicting_update, invalid_blob, invalid_adm_direct_speaker, invalid_hoa, invalid_output_gains,
    invalid_layout_mix, invalid_point_controls
};

class SceneFrame;
struct SceneFrameResult {
    FrameError error{};
    std::shared_ptr<const SceneFrame> frame;
    explicit operator bool() const noexcept { return frame != nullptr; }
};

// A positive coefficient below one filters the panned gains of a physical
// object or the selected layout mix's signal-to-speaker gains, once per
// PCM sample. Omitted elements switch immediately.
using ObjectSmoothing = std::map<ElementId, double>;
// Smoothed objects starting a new lifetime despite reusing an element ID.
using GainHistoryResets = std::set<ElementId>;

// One gain per output size, ordered by strictly increasing upper bounds.
// This scales the mixture once, independently of individual object history.
struct OutputGain {
    std::uint32_t full_band_channels;
    double gain;
};

class SceneFrame final {
public:
    // Worker operation. Copies PCM and metadata into independent storage.
    // Allocation errors propagate.
    [[nodiscard]] static OOA_CPP_PUBLIC SceneFrameResult create(const SceneFrameData& input);
    [[nodiscard]] static OOA_CPP_PUBLIC SceneFrameResult create(const SceneFrameData& input,
                                                                ObjectSmoothing smoothing);
    [[nodiscard]] static OOA_CPP_PUBLIC SceneFrameResult create(const SceneFrameData& input,
                                                                ObjectSmoothing smoothing,
                                                                std::vector<OutputGain> output_gains);
    [[nodiscard]] static OOA_CPP_PUBLIC SceneFrameResult create(const SceneFrameData& input,
                                                                ObjectSmoothing smoothing,
                                                                std::vector<OutputGain> output_gains,
                                                                GainHistoryResets resets);
    [[nodiscard]] const GainHistoryResets& gain_history_resets() const noexcept { return resets_; }
    [[nodiscard]] const SceneFrameData& data() const noexcept { return data_; }
    [[nodiscard]] const ObjectSmoothing& smoothing() const noexcept { return smoothing_; }
    [[nodiscard]] const std::vector<OutputGain>& output_gains() const noexcept { return output_gains_; }
    [[nodiscard]] double output_gain(std::size_t full_band_channels) const noexcept {
        for (const auto& level : output_gains_)
            if (full_band_channels <= level.full_band_channels) return level.gain;
        return output_gains_.empty() ? 1.0 : output_gains_.back().gain;
    }
    [[nodiscard]] double gain_smoothing(ElementId id) const noexcept {
        const auto it = smoothing_.find(id);
        return it == smoothing_.end() ? 0.0 : it->second;
    }
    [[nodiscard]] OOA_CPP_PUBLIC const SignalPlane* plane(SignalId id) const noexcept;
private:
    SceneFrame(const SceneFrameData& input, ObjectSmoothing smoothing, std::vector<OutputGain> output_gains,
               GainHistoryResets resets)
        : data_(input), smoothing_(std::move(smoothing)), output_gains_(std::move(output_gains)),
          resets_(std::move(resets)) {}
    SceneFrame(const SceneFrame&) = delete;
    SceneFrame& operator=(const SceneFrame&) = delete;
    SceneFrameData data_;
    ObjectSmoothing smoothing_;
    std::vector<OutputGain> output_gains_;
    GainHistoryResets resets_;
};

// Borrowed from a validated frame, with sample in the frame's half-open interval.
[[nodiscard]] OOA_CPP_PUBLIC const ObjectMotion& motion_at(const MonoObject& object, std::int64_t sample) noexcept;
[[nodiscard]] OOA_CPP_PUBLIC ObjectState sample_physical(const PhysicalRamp& ramp, std::int64_t sample) noexcept;
// Interpolate the two endpoint loudspeaker gain vectors of a valid ramp.
[[nodiscard]] OOA_CPP_PUBLIC double gain_ramp_fraction(const AdmPolarRamp& ramp, std::int64_t sample) noexcept;
[[nodiscard]] OOA_CPP_PUBLIC double gain_ramp_fraction(const AdmCartesianRamp& ramp, std::int64_t sample) noexcept;
[[nodiscard]] OOA_CPP_PUBLIC double gain_ramp_fraction(const AdmGainRamp& ramp, std::int64_t sample) noexcept;

} // namespace ooa
