// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/mhas_probe.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace ooa {

struct MpeghPosition {
    std::optional<unsigned> cicp{};
    int azimuth{}, elevation{}; // Degrees, positive left/up. Used with lfe when cicp is absent.
    bool lfe{}, symmetric{}; // symmetric adds a second speaker at the reflected azimuth.
};

struct MpeghLayout {
    unsigned type{}, speaker_count{};
    std::optional<unsigned> cicp{}; // Type 0, CICP layout index.
    std::vector<unsigned> speakers{}; // Type 1, CICP loudspeaker indices in coded order.
    std::vector<MpeghPosition> positions{}; // Type 2, before expanding symmetric pairs.
};

struct MpeghSignalGroup {
    unsigned type{}, signals{}; // 0 channels, 1 objects, 2 SAOC transport, 3 HOA transport.
    std::optional<MpeghLayout> layout{}; // Channel override or SAOC downmix layout.
};

struct MpeghChannelElement {
    enum class Type { single, pair, lfe };
    Type type{};
    unsigned shift{}; // Free slots skipped when assigning the second signal of a pair.
    bool plain{}; // No extra core, SBR or LPD tools.
    bool full_band_lpd_only{}; // Only fullBandLpd is enabled.
};

// Location of the extension configuration within the configuration payload.
// A frame carries its extension after the same number of core elements.
struct MpeghMetadataElement {
    std::size_t bit_offset{}, bytes{}, preceding_elements{};
    unsigned default_bytes{};
    bool fragmented{};
};

using MpeghObjectMetadata = MpeghMetadataElement;

// One coded DownmixMatrix() and the signal groups it applies to. The bits
// start at bit_offset within the configuration payload.
struct MpeghDownmixMatrix {
    std::vector<unsigned> groups{};
    std::size_t bit_offset{}, bits{};
};

struct MpeghDownmixTarget {
    unsigned id{}, type{}, cicp{}; // Type 0 leaves the matrix to the decoder's rules.
    std::vector<MpeghDownmixMatrix> matrices{};
};

// Configuration extension 1. Each target names a CICP output layout.
struct MpeghDownmixConfig {
    unsigned type{}, phase_align{};
    bool passive{}, immersive{};
    std::vector<MpeghDownmixTarget> targets{}; // Coded order.
};

struct MpeghConfig {
    unsigned profile_level{}, sample_rate{}, frame_length_index{}, elements{};
    bool receiver_delay_compensation{};
    MpeghLayout reference_layout{};
    std::vector<MpeghSignalGroup> groups{};
    std::vector<unsigned> element_extensions{}, config_extensions{}; // IDs in coded order.
    bool element_lengths{}, plain_channel_pair{}; // One CPE without additional core, SBR or LPD tools.
    std::size_t syntax_bits{}; // Before byte padding.
    std::vector<MpeghChannelElement> channel_elements{}; // Coded order, excluding extensions.
    std::vector<MpeghMetadataElement> object_metadata{}, hoa_metadata{};
    std::vector<MpeghMetadataElement> fill_elements{}; // ID_EXT_ELE_FILL, payload ignored.
    std::optional<MpeghDownmixConfig> downmix{};
    std::optional<unsigned> compatible_baseline_level{}; // Lowest Level 1–5 in CompatibleProfileLevelSet.
};

struct MpeghGroup {
    unsigned id{};
    bool allow_on_off{}, default_on{}, allow_position{}, allow_gain{};
    // Packed min/max pairs for azimuth (7+7), elevation (5+5), distance (4+4) and gain (6+5), MSB first.
    unsigned position_limits{}, gain_limits{};
    std::vector<unsigned> members{}; // Metadata element IDs.
};

struct MpeghSwitchGroup {
    unsigned id{}, default_group{};
    bool allow_on_off{}, default_on{};
    std::vector<unsigned> members{}; // Group IDs.
};

struct MpeghCondition {
    unsigned reference_id{};
    bool on{}, switch_group{}, requires_gain{}, requires_position{};
    bool disable_gain{}, disable_position{}; // Interaction flags present only for an on condition.
    std::optional<unsigned> gain{}, position{}; // Raw 8-bit gain and packed azimuth/elevation/distance (8/6/4).
};

struct MpeghDownmix {
    unsigned id{};
    std::vector<MpeghCondition> conditions{};
};

struct MpeghPreset {
    unsigned id{}, kind{};
    std::vector<MpeghCondition> conditions{};
    std::vector<MpeghDownmix> downmixes{}; // Alternative condition sets, in coded order.
};

// MAE dataset 9. Both arrays use directory order, independent of IDs.
struct MpeghLoudnessCompensation {
    struct Parameters {
        std::vector<bool> included{}; // Empty includes all groups.
        unsigned min_gain{15}, max_gain{7}; // 3 dB steps, lower code 15 means unbounded.
    };
    std::vector<unsigned> group_loudness{}; // Optional 8-bit codes.
    Parameters defaults{};
    std::vector<Parameters> presets{};
};

struct MpeghScene {
    bool main_stream{};
    std::optional<unsigned> id{};
    unsigned element_offset{}, max_element_id{};
    std::vector<MpeghGroup> groups{};
    std::vector<MpeghSwitchGroup> switch_groups{};
    std::vector<MpeghPreset> presets{};
    std::vector<unsigned> data_types{}; // IDs of length-delimited MAE data sets.
    std::optional<MpeghLoudnessCompensation> compensation{};
};

struct MpeghTruncation {
    bool active{}, from_begin{};
    unsigned samples{};
};

// Derived from the coded access unit, before container edits. The retained
// interval is [first_sample, first_sample + samples) in the full output AU.
struct MpeghFrameTiming {
    unsigned sample_rate{}, frame_samples{}, first_sample{}, samples{};
};

struct MpeghPreRoll {
    struct AccessUnit {
        std::size_t bit_offset{}, bytes{};
        bool independent{};
    };
    // Bit offsets are relative to the first bit of the current frame payload.
    std::size_t config_bit_offset{}, config_bytes{};
    bool apply_crossfade{};
    std::vector<AccessUnit> frames{};
};

struct MpeghEvent {
    std::string_view error{};
    std::optional<MpeghConfig> config{}; // Configuration packet.
    std::optional<MpeghScene> scene{}; // Scene packet or embedded configuration extension.
    std::optional<MpeghTruncation> truncation{}; // Truncation packet and corresponding frame.
    std::optional<MpeghPreRoll> preroll{}; // Present AudioPreRoll extension.
    std::optional<MpeghFrameTiming> timing{}; // Frame with a single known output rate.
    std::uint64_t config_offset{}; // Configuration header for types 1, 2, 3 and coded-stream truncation.
    std::optional<std::uint64_t> scene_offset{}; // Source packet of the frame's scene, if present.
    bool independent{}; // First bit of a frame. Does not establish audio pre-roll.
    std::size_t audio_bit_offset{}; // After independence and any leading AudioPreRoll element.
};

// Single-stream sample entries carry a separate configuration and bare
// frames. The spans start at the first config or frame bit, without MHAS.
[[nodiscard]] MpeghEvent inspect_mpegh_config(std::span<const std::uint8_t> bytes);
[[nodiscard]] MpeghEvent inspect_mpegh_frame(std::span<const std::uint8_t> bytes, const MpeghConfig& config);

// Worker-thread inspection of one raw MHAS sequence. Pass packet_ready packets
// in order with their byte offsets. Events own their data. Errors do not advance
// stream state. Construct a new stream after a discontinuity.
class MpeghStream {
public:
    [[nodiscard]] MpeghEvent push(const MhasPacket& packet, std::uint64_t offset);
    [[nodiscard]] std::string_view finish() const noexcept;

private:
    struct Track {
        std::uint64_t label{}, config_offset{};
        std::optional<std::uint64_t> scene_offset{};
        std::optional<MpeghTruncation> truncation{};
        std::vector<unsigned> group_sizes{}; // Metadata element counts for local switch members.
        std::optional<MpeghFrameTiming> timing{};
        bool preroll{}, low_complexity{}, unsized_baseline{};
    };
    std::vector<Track> tracks_{};
    std::optional<std::uint64_t> crc_label_{};
};

// Optional inspection of coded OAM (type 5) and HOA (type 7) payloads.
// Index is zero-based within the extension type and configuration. A bit
// offset addresses the first payload bit in this AU, after the segment flags.
struct MpeghMetadataSegment {
    unsigned type{}, index{};
    std::size_t bit_offset{}, bytes{};
    bool start{}, end{};
};

struct MpeghMetadataPayload {
    unsigned type{}, index{};
    std::uint64_t first_au{}, last_au{};
    unsigned segments{};
    std::vector<std::uint8_t> bytes{};
};

struct MpeghMetadataResult {
    std::string_view error{};
    std::uint64_t au{};
    std::vector<MpeghMetadataSegment> fragments{};
    std::vector<MpeghMetadataPayload> payloads{}; // Only blocks completed by this AU.
};

namespace mpegh { class Prefix; }

// Feed inspected configurations and outer frames in coded order. Use label
// zero for bare mha1. AU numbers count outer frames from zero per coded
// stream, before truncation and movie edits. Completion says nothing about
// the samples to which an extension applies. No PCM state is retained.
class MpeghMetadataAssembler {
public:
    MpeghMetadataAssembler();
    ~MpeghMetadataAssembler();
    MpeghMetadataAssembler(const MpeghMetadataAssembler&) = delete;
    MpeghMetadataAssembler& operator=(const MpeghMetadataAssembler&) = delete;

    [[nodiscard]] std::string_view configure(std::uint64_t label, const MpeghConfig& config,
                                             std::span<const std::uint8_t> config_bytes);
    // Optional worker for channels without explicit bit counts. The
    // packet-only inspector has no dependency on the frequency decoder.
    // Identical label and config bytes reuse the existing worker in either overload.
    using PrefixFactory = std::string_view (*)(const MpeghConfig&, std::size_t, std::unique_ptr<mpegh::Prefix>&);
    [[nodiscard]] std::string_view configure(std::uint64_t label, const MpeghConfig& config,
                                             std::span<const std::uint8_t> config_bytes, PrefixFactory make_prefix);
    [[nodiscard]] MpeghMetadataResult frame(std::uint64_t label, std::span<const std::uint8_t> payload,
                                            const MpeghEvent& event);
    [[nodiscard]] std::string_view finish() const noexcept;
    void reset() noexcept;

private:
    struct Track;
    std::vector<Track> tracks_;
    std::size_t retained_{};
};

} // namespace ooa
