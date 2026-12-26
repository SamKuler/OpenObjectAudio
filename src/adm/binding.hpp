// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "document.hpp"
#include "ooa/adm_reader.hpp"

#include <set>
#include <tuple>
#include <variant>

namespace adm {
class AudioChannelFormat;
}

namespace ooa::adm_detail {

// A finite xs:double-like value with optional surrounding whitespace, or nothing.
std::optional<double> xml_number(std::string_view value);

// Finite linear result. Matrix terms allow polarity inversion; object gains
// and their interaction bounds also require a nonnegative value.
std::optional<double> linear_gain(std::string_view value, std::string_view unit);

enum class BindingErrorKind {
    missing_programme,
    missing_track,
    invalid,
    contradictory,
    ambiguous,
    unsupported,
    resource_limit,
    invalid_request // A host selection that the document cannot satisfy.
};

struct BindingError : std::runtime_error {
    BindingError(BindingErrorKind cause, std::string path, XmlLocation where, std::string detail);
    BindingErrorKind kind;
    std::string path;
    XmlLocation where;
};

// The work limit accounts for graph visits, expanded slots, indexed candidates
// and search transitions over the entire presentation, including repeated paths.
struct BindingLimits {
    std::size_t max_work;
    std::size_t max_time_digits = AdmReaderLimits{}.max_time_digits;
};

struct PathOccurrence {
    std::string id;
    std::size_t occurrence{}; // Zero-based among references to the same ID from this parent.
    XmlLocation where;        // Origin of this reference (definition for a selected root).
    std::string alternative;  // An object's alternativeValueSet active on this path, if any.
};

// A set of mutually exclusive objects (audioComplementaryObjectIDRef) that the
// presentation reaches: the default object first, then the others in
// authored order, and the one in effect.
struct BoundComplementaryGroup {
    std::vector<std::string> members;
    std::string chosen;
};

struct ObjectBound {
    std::string id;
    ExactSeconds start, end;
};

struct BoundChannel {
    std::string id;
    std::shared_ptr<const adm::AudioChannelFormat> definition;
    // Timeline consumes all processing properties owned by this channel
    // (including its block-indexed properties) and its SourceElement.blocks.
};

// Explicit values on one root-to-channel path. The timeline combines
// these with the block's declarations before applying the HOA defaults.
struct HoaPackParameters {
    std::optional<std::string> normalization;
    std::optional<double> nfc_ref_dist;
    std::optional<bool> screen_ref;
};

// Only a decoder expanded through a static encoder has a different
// number of terms per block than the authored row.
using MatrixTimingKey = std::pair<std::string, std::optional<std::string>>;

// Initial displacement on the selected object path, in the block's own coordinates.
struct ObjectOffset {
    double azimuth{}, elevation{}, distance{};
    double x{}, y{}, z{};
    bool polar() const { return azimuth != 0 || elevation != 0 || distance != 0; }
    bool cartesian() const { return x != 0 || y != 0 || z != 0; }
};

struct BoundItem {
    ElementId element{}; // All slots of one allocated HOA stream share this ID.
    SignalId signal{};
    std::optional<PathOccurrence> content;
    std::vector<PathOccurrence> objects;
    std::vector<std::string> pack_path; // Root through immediate containing pack.
    std::size_t pack_instance{}, slot{}, channel_index{};
    std::optional<std::string> common_pack_id;
    // Physical source of a direct slot. A mixed signal carries its sources in matrix_terms.
    std::optional<std::string> uid;
    std::optional<ChnaEntry> track;
    ExactSeconds start;
    std::optional<ExactSeconds> duration;
    std::vector<ObjectBound> ancestors; // Only authored finite ancestors.
    double gain{1.0};
    ObjectOffset offset;
    std::optional<HoaPackParameters> hoa;
    std::optional<std::string> matrix_channel_id;
    std::optional<std::string> matrix_encode_pack_id;
    std::vector<AdmMatrixTerm> matrix_terms; // Empty for a matrix already applied to the PCM.
    std::vector<AdmMatrixBlock> matrix_blocks; // Timeline indexes timed raw terms on the final object clock.
    std::vector<AdmMatrixBus> matrix_buses;
    std::optional<ExactSeconds> matrix_end; // Latest authored end of either stage relative to the object.

    MatrixTimingKey matrix_timing_key() const {
        return {*matrix_channel_id, matrix_terms.front().encoding ? matrix_encode_pack_id : std::nullopt};
    }
};

// Shared by all raw bindings of a timed Matrix channel until timeline compilation.
// The source blocks retain their exact object-relative rtime and duration.
struct MatrixBlockTiming {
    std::size_t term_count;
    double start_gain, gain;
    ExactSeconds interpolation;
};

struct BoundPresentation {
    std::shared_ptr<const ParsedDocument> document;
    PcmFormat source;
    std::optional<std::string> programme;
    // The selected programme's audioProgrammeReferenceScreen.
    std::optional<AdmScreen> reference_screen;
    std::vector<BoundComplementaryGroup> complementary_groups;
    AdmInteractions interactions;
    std::optional<ExactSeconds> declared_duration;
    std::optional<std::uint64_t> declared_frames;
    std::uint64_t readable_frames{};
    std::vector<BoundChannel> channels;
    std::vector<BoundItem> items;
    // Timeline validates all authored blocks against explicit bounds first.
    // Then any unresolved implicit nested duration disqualifies the presentation.
    std::optional<BindingError> implicit_containment;
    std::size_t work{};
    std::size_t matrix_block_count{}; // Shared Matrix blocks compiled before the output channels.
    std::map<MatrixTimingKey, std::vector<MatrixBlockTiming>> matrix_timing;
    // S-ADM also localises encoder channels temporarily unused by the decoder.
    std::map<std::string, std::set<ExactSeconds>> matrix_encoder_clocks;
};

// A decoder may stop using a bus and resume later. Keep the complete static
// definition, or the raw input identities for an independently timed encoder.
struct SerialEncoders {
    using Instance = std::tuple<std::string, std::string, std::size_t, std::string>;
    using Tap = std::tuple<std::string, std::string, double, double, std::optional<std::uint64_t>>;
    using StaticRows = std::map<std::string, std::vector<Tap>>;
    // A file pre-scan and subsequent serial frames must address the same
    // delay histories, even when the decoder uses only a subset of the buses.
    struct TimedInputs {
        std::map<std::string, std::string> raw; // AC to UID, empty for silence.
        std::set<std::string> buses;
        bool operator==(const TimedInputs&) const = default;
    };
    std::map<Instance, std::variant<StaticRows, TimedInputs>> rows;
    std::map<std::string, std::uint32_t> tracks;
};

// complementary_objects selects one object in each of their complementary
// groups; the others keep their default.
// Serial bindings retain unused encoder channels for delayed reads in later frames.
BoundPresentation compile_presentation(std::shared_ptr<const ParsedDocument> document, const PcmFormat& pcm,
                                       std::optional<std::string> programme, const BindingLimits& limits,
                                       const std::vector<std::string>& complementary_objects = {},
                                       SerialEncoders* serial = nullptr,
                                       const std::optional<AdmMatrixVariables>& variables = std::nullopt,
                                       bool matrix_fir = false,
                                       const AdmObjectControls& controls = {});

} // namespace ooa::adm_detail
