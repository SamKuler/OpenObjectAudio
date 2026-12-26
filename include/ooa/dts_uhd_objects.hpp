// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

namespace dts { struct ObjectChunk; struct BasicWaveforms; }

// Table 7-32 uses a width function with an unspecified power-of-two
// boundary. An explicit convention applies to every sync interval.
enum class DtsUhdIndexWidth { automatic, last_index, count };

// TS 103 491 Tables 7-32 and 7-34 leave initial presence for later
// registrations unspecified. An explicit rule applies only to new indices.
enum class DtsUhdNewPoints { strict, object_defaults, point_start };

struct DtsUhdPoint {
    unsigned tick_offset{}; // Frame-relative, in steps of 512 clock ticks.
    double azimuth_degrees{}, elevation_degrees{}; // Right and up are positive.
    double radius{1.0}; // Normalized to the reference sphere.
    double gain{1.0};   // Linear object gain, before rendering.
    bool active{true};  // This slot belongs to the current set of positions.
    double radius_aux{1.0};
    unsigned spread_one{}, spread_two{}; // Degrees, TS 103 491 Table 7-34.
};

struct DtsUhdPointControls {
    bool arc_cap{};
    unsigned snap_angle{}, excluded_mask{}; // Full aperture in degrees, Table 7-28 bits.
    bool screen_linked{};
};

struct DtsUhdRemTrack;

// Zero-based indices. Type 6 advances the waveform with each source.
// Type 7 carries distinct source indices sharing one waveform.
struct DtsUhdSource {
    unsigned object_id{}, source_index{};
    unsigned audio_chunk_index{}, waveform_index{};
    bool active{}; // Effective object activity after applying group masks.
    // One entry per sampling period, including inactive periods. A returning
    // source inherits the position parameters of its original index.
    std::vector<DtsUhdPoint> points{};
    std::optional<unsigned> smoothing_code{}; // nullopt: preset. 0: no smoothing.
    unsigned presentation_index{}; // Wire index of the owning metadata chunk.
    unsigned registration_offset{}; // Clock ticks before an index first joins within this AU.
    // All sources of this object share its waveform-indexed matrices.
    std::shared_ptr<const DtsUhdRemTrack> rem{};
    std::optional<DtsUhdPointControls> controls{};
};

// Table 7-36. Row indices count only full-band input waveforms.
// Each update replaces all matrices, including their sharing policy.
struct DtsUhdRem {
    struct Term {
        unsigned input{}, output{};
        double coefficient{};
    };
    struct Matrix {
        SpeakerLayout layout;
        bool extend{};
        std::vector<Term> terms;
    };
    bool share{};
    std::vector<Matrix> matrices;
};

struct DtsUhdRemTrack {
    // Empty without REM. Otherwise one immutable set per 512 clock ticks.
    std::vector<std::shared_ptr<const DtsUhdRem>> periods;
    std::optional<unsigned> smoothing_code;
};

// Type 0. The speaker list is the declared activity mask in bit order.
// Associating it with consecutive XLL planes requires a known input order.
struct DtsUhdBed {
    unsigned object_id{}, audio_chunk_index{}, first_waveform{}, channel_mask{};
    SpeakerLayout layout;
    std::vector<double> gains;
    bool active{};
    unsigned presentation_index{};
    DtsUhdRemTrack rem;
};

// Type 4. A sparse column map from the original XLL waveforms to
// (order + 1)^2 ACN/SN3D components. An omitted coefficient is zero.
struct DtsUhdHoa {
    struct Term {
        unsigned input{}, acn{};
        double coefficient{};
    };
    unsigned object_id{}, audio_chunk_index{}, first_waveform{}, waveform_count{};
    unsigned adapter{}, order{};
    std::vector<Term> terms;
    std::vector<double> gains; // One linear gain per 512 clock ticks.
    bool active{};
    unsigned presentation_index{};
    DtsUhdRemTrack rem;
};

struct DtsUhdGroup {
    unsigned id{};
    bool fixed{}, default_active{}, active{};
    std::uint32_t mask{};
    std::vector<unsigned> members{};
    unsigned presentation_index{};
};

// Table 7-5, in wire order for 11, 7, 5 and 2 full-bandwidth channels.
// The raw five-bit codes have no assumed dB offset.
using DtsUhdScaleCodes = std::array<std::optional<unsigned>, 4>;

// Reference geometry from TS 103 491 §7.8.3. Default members represent
// the implicit studio. The frame lists only transmitted declarations.
struct DtsUhdStudio {
    unsigned presentation_index{};
    std::uint8_t radius_m{8}, horizontal_angle_deg{50}, aspect_ratio{1};
    bool operator==(const DtsUhdStudio&) const = default;
};

// TS 103 491 Table 7-24. The measurement describes the authored
// signal. The two matching requests concern loudness management.
struct DtsUhdLoudness {
    unsigned code{};
    double integrated_loudness{}; // BS.1770-4, dB relative to full scale.
    bool match_replaced{}, match_similar{};
    bool operator==(const DtsUhdLoudness&) const = default;
};

struct DtsUhdInteraction {
    bool limits_present{};
    unsigned max_boost_db{}, max_attenuation_db{}; // 200 permits attenuation to silence.
    unsigned max_azimuth_delta{}, max_elevation_delta{}; // One-sided limits in degrees.
    bool operator==(const DtsUhdInteraction&) const = default;
};

struct DtsUhdObjectProperties {
    unsigned object_id{}, presentation_index{}, object_type{}, importance{};
    std::optional<DtsUhdLoudness> loudness{};
    std::optional<DtsUhdInteraction> interaction{};
    bool operator==(const DtsUhdObjectProperties&) const = default;
};

// TS 103 491 §§7.6–7.7. Presentation measurements use the table in
// §5.2.2.2. The asset and measurement types are the original indices.
struct DtsUhdMeasurement {
    unsigned loudness_code{}, asset_type{}, measurement_type{};
    double integrated_loudness{};
    bool operator==(const DtsUhdMeasurement&) const = default;
};

struct DtsUhdDrcProfile {
    std::optional<unsigned> curve_index{};
    unsigned curve_code{}; // Explicit index 15 only.
    std::array<double, 7> curve_parameters{}; // Table 7-15 order.
    std::optional<std::array<unsigned, 6>> smoothing_codes{};
    std::array<double, 6> smoothing_parameters{}; // Fast/slow attack, fast/slow release, thresholds.
    bool operator==(const DtsUhdDrcProfile&) const = default;
};

struct DtsUhdStaticMetadata {
    unsigned presentation_index{}, packet_count{}, packet_bytes{}, packets_received{};
    bool update{}, reused{}, complete{}, nominal{};
    unsigned measurement_count{}; // Declared count. Only the first is available during assembly.
    std::optional<bool> offline{}; // Extended description, once complete.
    std::vector<DtsUhdMeasurement> measurements{};
    std::array<DtsUhdDrcProfile, 3> profiles{}; // Low, medium and high, once complete.
    bool operator==(const DtsUhdStaticMetadata&) const = default;
};

struct DtsUhdObjectFrame {
    std::string_view error{};
    unsigned duration_ticks{};
    std::vector<DtsUhdSource> sources{};
    std::vector<DtsUhdGroup> groups{};
    std::optional<DtsUhdScaleCodes> presentation_scale{};
    DtsUhdIndexWidth index_width{}; // Selected or uniquely resolved in this sync interval.
    std::vector<DtsUhdStudio> studios{};
    std::vector<DtsUhdHoa> hoa{};
    std::vector<DtsUhdBed> beds{};
    // One entry per decoded object, including inactive and inherited objects.
    std::vector<DtsUhdObjectProperties> properties{};
    std::vector<DtsUhdStaticMetadata> static_metadata{}; // One entry per participating AP with L&D data.
    explicit operator bool() const noexcept { return error.empty() && duration_ticks != 0; }
};

// One prediction history per presentation. The standalone parser reads
// a single selectable presentation at wire index 0. Times are in
// FTOC clock ticks. Supply the 0x01 chunk with ID and without its verified CRC.
// A predictive frame may omit the entire chunk (an empty span) when
// all objects are fixed and all static packets have arrived. A sync
// frame can reuse the preceding complete L&D block. Reset on a seek.
// An empty selection uses the stream defaults. Otherwise the selected IDs seed activity before group expansion.
class DtsUhdObjects {
public:
    DtsUhdObjects();
    explicit DtsUhdObjects(std::bitset<256> selected, DtsUhdIndexWidth width = DtsUhdIndexWidth::automatic,
                           DtsUhdNewPoints new_points = DtsUhdNewPoints::strict);
    DtsUhdObjects(const DtsUhdObjects&);
    ~DtsUhdObjects();
    DtsUhdObjects(DtsUhdObjects&&) noexcept;
    DtsUhdObjects& operator=(DtsUhdObjects&&) noexcept;

    // interactive_limits is the FTOC flag at sync. It persists until the next sync.
    [[nodiscard]] DtsUhdObjectFrame parse(std::span<const std::uint8_t> metadata,
                                          bool sync_frame, unsigned duration_ticks, bool interactive_limits = false);
    // An error or discontinuity requires a fresh sync frame.
    void reset() noexcept;

private:
    friend class DtsUhdSceneDecoder;
    std::span<const dts::BasicWaveforms> basic_waveforms() const noexcept;
    DtsUhdObjectFrame parse_chunks(std::span<dts::ObjectChunk> chunks, bool sync, unsigned ticks,
                                   bool selectable, std::optional<std::uint32_t> object_mask, bool emit,
                                   bool interactive_limits = false);
    DtsUhdObjectFrame decode_chunks(std::span<const dts::ObjectChunk> chunks,
                                   std::optional<std::uint32_t> object_mask, bool emit);

    struct State;
    std::bitset<256> selected_;
    std::bitset<256> skipped_; // IDs with unavailable prediction history until the next sync.
    DtsUhdIndexWidth width_{};
    DtsUhdNewPoints new_points_{};
    std::unique_ptr<State> state_;
};

} // namespace ooa
