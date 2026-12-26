// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/cpp_export.hpp"
#include "ooa/scene_frame.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ooa {

namespace adm_detail { struct SerialDelivery; }

enum class AdmErrorKind {
    invalid_argument, io, invalid_data, unsupported, resource_limit, missing_programme, ambiguous_binding,
    missing_transport, unmapped_track
};
enum class AdmStage { container, xml, binding, timeline, reader };

struct AdmDiagnostic {
    AdmErrorKind kind;
    AdmStage stage;
    std::string message;
    std::optional<std::string> source;
    // Byte offsets are relative to the container or AXML payload, according to stage.
    std::optional<std::uint64_t> byte_offset;
    std::optional<std::size_t> xml_line;   // One-based.
    std::optional<std::size_t> xml_column; // Zero-based.
    std::optional<std::uint32_t> chna_row; // Zero-based.
};

class OOA_CPP_PUBLIC AdmReaderError final : public std::runtime_error {
public:
    explicit AdmReaderError(AdmDiagnostic diagnostic);
    ~AdmReaderError() noexcept override;
    [[nodiscard]] const AdmDiagnostic& diagnostic() const noexcept { return diagnostic_; }

private:
    AdmDiagnostic diagnostic_;
};

struct AdmReaderLimits {
    // All capacities are positive and apply to one reader.
    std::size_t max_axml_bytes = 16 * 1024 * 1024;
    std::size_t max_xml_expanded_name_bytes = 32 * 1024 * 1024;
    std::size_t max_xml_nodes = 250'000;
    std::size_t max_xml_depth = 128;
    std::size_t max_graph_depth = 128;
    std::size_t max_expanded_paths = 100'000;
    std::size_t max_time_digits = 128;
    std::size_t max_binding_work = 2'000'000;
    std::size_t max_compiled_blocks = 100'000;
    std::size_t max_compiled_items = 16'384;
    std::size_t max_endpoint_checks = 2'000'000;
    // Variable-length DirectSpeakers metadata and HOA components in one frame plan.
    std::size_t max_frame_metadata_bytes = 8 * 1024 * 1024;
    std::size_t max_container_chunks = 65'536;
    std::uint32_t max_chna_slots = 65'536;
    std::uint32_t max_ds64_entries = 4'096;
    // Requested encoded, interleaved and planar PCM payload for one read.
    std::size_t max_pcm_bytes_per_read = 1024 * 1024;
    // Matrix history, including the kernel and lookahead windows in FIR mode.
    std::size_t max_matrix_delay_bytes = 16 * 1024 * 1024;
};

enum class AdmXmlCarrier { none, axml, bxml, sxml, serial };

// Exact decimal values preserve half-sample delay decisions. A leading
// minus on a reference in the document negates the named value.
using AdmMatrixVariables = std::map<std::string, std::string, std::less<>>;

// Host choices use absolute object gains (linear), mute (0/1) and offsets
// from the authored block positions. The key is a canonical audioObjectID.
enum class AdmParameter { gain, mute, azimuth, elevation, distance, x, y, z };
using AdmObjectControls = std::map<std::string, std::map<AdmParameter, double>, std::less<>>;

struct AdmControlRange {
    double value, minimum, maximum; // An unbounded end uses the corresponding infinity.
};
// Keys are the active alternativeValueSetID, or audioObjectID on unmodified paths.
using AdmInteractions = std::map<std::string, std::map<AdmParameter, AdmControlRange>, std::less<>>;

struct AdmReaderOptions {
    std::optional<std::string> programme_id;
    // At most one audioObject ID per complementary group: the member to
    // present instead of the group's default. An ID outside the groups,
    // a second choice in one group and a choice the presentation does not
    // reach are invalid arguments.
    std::vector<std::string> complementary_objects;
    std::uint64_t epoch{};
    AdmReaderLimits limits;
    // none chooses AXML, BXML, SXML, then CHNA alone, in that order.
    AdmXmlCarrier xml_carrier{};
    // Require this SXML transportTrackFormat. Implies the SXML carrier.
    std::optional<std::string> transport_id;
    // An engaged map enables the OOA polarity and variable extension.
    std::optional<AdmMatrixVariables> matrix_variables;
    // Opt into centred quadrature filtering. Available on seekable inputs only.
    bool matrix_fir{};
    AdmObjectControls object_controls;
};

struct AdmTransportInfo {
    std::string id;
    std::optional<std::string> name;
    std::uint32_t track_count{}, uid_count{};
};

// The first source carries SXML. All sources start at the same sample.
struct AdmFileTransport {
    std::string transport_id;
    std::unique_ptr<std::istream> stream;
};

struct AdmProgrammeInfo {
    std::string id, name;
    std::optional<std::string> start, end; // Original ADM time strings.
};

struct AdmCatalogue {
    std::uint32_t sample_rate{}, channels{}, bits_per_sample{};
    std::uint64_t source_frames{};
    std::vector<AdmProgrammeInfo> programmes; // In document order.
    // The smallest programme ID. Absent when the file presents root objects or CHNA alone.
    std::optional<std::string> default_programme;
    std::optional<std::string> transport_id;
};

struct AdmPathOccurrence {
    std::string id;
    std::size_t occurrence{}; // Zero-based among references to this ID from the same parent.
    // On an object path: the object's alternativeValueSet that the programme or
    // content activates on this path, whose values replace the object's own.
    std::optional<std::string> alternative_value_set{};
    bool operator==(const AdmPathOccurrence&) const = default;
};

// Mutually exclusive objects (audioComplementaryObjectIDRef) that the
// presentation reaches: the default first, the others in authored order.
struct AdmComplementaryGroup {
    std::vector<std::string> members;
    std::string selected; // The default unless the options chose another.
    bool operator==(const AdmComplementaryGroup&) const = default;
};

// Source of a contribution that traverses both encode and decode matrices.
// The decode term index is local to its block, before expanding the encoder.
struct AdmMatrixEncoding {
    std::string channel_id;
    std::uint64_t decode_term_index{};
    double coefficient_gain{}, block_gain{};
    std::uint64_t delay_samples{};
    double decode_coefficient_gain{}, start_decode_coefficient_gain{};
    std::uint64_t decode_delay_samples{};
    bool operator==(const AdmMatrixEncoding&) const = default;
};

// A flattened path (encoding present) combines both gains and delays.
// A bus reference instead reports just the decoder's gain, phase and delay.
struct AdmMatrixTerm {
    std::string channel_id;
    std::optional<std::string> uid;
    std::optional<std::uint32_t> physical_track, chna_row;
    double gain{};
    std::optional<std::string> transport_id;
    std::optional<std::uint32_t> transport_track;
    std::uint64_t delay_samples{};
    double coefficient_gain{1.0}, start_coefficient_gain{1.0};
    std::optional<AdmMatrixEncoding> encoding;
    // Timed encoders and FIR mode retain intermediate buses.
    std::optional<std::uint64_t> bus_index;
    double phase_degrees{}; // Residual phase after folding polarity into the gains.
    bool operator==(const AdmMatrixTerm&) const = default;
};

// The gain ramp starts at the block start, and may end before the block ends.
// Times are absolute sample ceilings minus their corresponding fractions.
struct AdmMatrixBlock {
    std::uint64_t first_term{}, term_count{};
    AdmGainRamp gain{};
    std::int64_t end_sample{};
    SampleFraction end_fraction{};
    bool operator==(const AdmMatrixBlock&) const = default;
};

struct AdmMatrixBus {
    std::string channel_id;
    std::vector<AdmMatrixTerm> matrix_terms;
    std::vector<AdmMatrixBlock> matrix_blocks;
    bool operator==(const AdmMatrixBus&) const = default;
};

struct AdmElementSource {
    ElementId element{};
    SignalId signal{};
    std::optional<AdmPathOccurrence> content;
    std::vector<AdmPathOccurrence> object_path;
    std::vector<std::string> pack_path;
    std::size_t pack_instance{}, slot{};
    std::string channel_id;
    std::optional<std::string> uid; // Absent for silent slots and calculated matrix outputs.
    std::optional<std::uint32_t> physical_track; // One-based.
    std::optional<std::uint32_t> chna_row;       // Zero-based.
    // physical_track is one-based in the combined PCM input. This pair
    // identifies the one-based interface-local track, when declared.
    std::optional<std::string> transport_id;
    std::optional<std::uint32_t> transport_track;
    std::optional<std::string> matrix_channel_id;
    std::vector<AdmMatrixTerm> matrix_terms;
    std::vector<AdmMatrixBlock> matrix_blocks;
    std::optional<std::string> matrix_encode_pack_id;
    std::vector<AdmMatrixBus> matrix_buses;
    bool operator==(const AdmElementSource&) const = default;
};

struct AdmMetadata {
    std::uint32_t sample_rate{}, channels{}, bits_per_sample{}; // bits_per_sample: container word.
    bool floating_point{};                // IEEE float rather than integer PCM.
    std::uint32_t valid_bits_per_sample{}; // Bits carrying signal.
    // A selected Objects block has a nonzero diffuse: render with decorrelation.
    bool diffuse{};
    std::vector<AdmComplementaryGroup> complementary_groups;
    std::uint64_t source_frames{}, readable_frames{};
    std::optional<std::uint64_t> declared_programme_frames;
    std::optional<std::string> selected_programme;
    std::vector<AdmProgrammeInfo> programmes;
    std::optional<unsigned> explicit_version;
    std::string_view profile = "adm_direct_polar_v1";
    std::vector<AdmElementSource> elements;
    // Original AXML, decoded BXML or the current accumulated serial snapshot.
    std::shared_ptr<const std::string> axml;
    AdmXmlCarrier xml_carrier{};
    bool xml_compressed{};
    std::uint64_t serial_documents{}, serial_document{}; // Count and one-based SXML document index.
    std::optional<std::string> transport_id; // Active mapping, including inherited assignments.
    AdmInteractions interactions; // Enabled controls at each object, before hierarchy composition.
};

// Experimental matching-compiler/stdlib interface. Serialize calls on one worker.
// Accepts BW64, RF64 and RIFF PCM. SXML metadata follows the last read or seek.
// Input and request failures use AdmReaderError. Allocation failures propagate.
class AdmReader final {
public:
    // In authored order, from the initial SXML frame. Selection and track
    // validation take place when opening a specific presentation.
    [[nodiscard]] static OOA_CPP_PUBLIC std::vector<AdmTransportInfo> read_transports(
        const std::filesystem::path& path, const AdmReaderLimits& limits = {});
    [[nodiscard]] static OOA_CPP_PUBLIC std::vector<AdmTransportInfo> read_transports(
        std::unique_ptr<std::istream> stream, const AdmReaderLimits& limits = {});
    // Returns source format, programme definitions and the default programme. Binding happens in open().
    [[nodiscard]] static OOA_CPP_PUBLIC AdmCatalogue read_catalogue(
        const std::filesystem::path& path, const AdmReaderLimits& limits = {},
        AdmXmlCarrier xml_carrier = AdmXmlCarrier::none,
        std::optional<std::string> transport_id = {});
    [[nodiscard]] static OOA_CPP_PUBLIC AdmCatalogue read_multi_catalogue(
        std::vector<AdmFileTransport> inputs, const AdmReaderLimits& limits = {});
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmReader> open_multi(
        std::vector<AdmFileTransport> inputs, AdmReaderOptions options = {});
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmReader> open(
        const std::filesystem::path& path, AdmReaderOptions options = {});
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmReader> open(
        std::unique_ptr<std::istream> stream, AdmReaderOptions options = {});
    OOA_CPP_PUBLIC ~AdmReader() noexcept;
    AdmReader(const AdmReader&) = delete;
    AdmReader& operator=(const AdmReader&) = delete;

    // A positive request may return fewer frames at a scene boundary or resource limit.
    // A null frame indicates exact EOF. Delivered frames own their data.
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const SceneFrame> read(std::uint32_t max_frames);
    // Readable EOF is a legal seek position. Failure preserves logical position and epoch.
    // A successful seek reestablishes the input cursor after an I/O failure.
    OOA_CPP_PUBLIC void seek(std::uint64_t sample, std::uint64_t new_epoch);
    [[nodiscard]] OOA_CPP_PUBLIC std::uint64_t position() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC std::shared_ptr<const AdmMetadata> metadata() const noexcept;

private:
    friend struct adm_detail::SerialDelivery;
    struct Impl;
    explicit AdmReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace ooa
