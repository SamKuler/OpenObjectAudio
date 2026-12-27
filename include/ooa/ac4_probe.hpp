// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa {

enum class Ac4Status { need_input, frame_ready, end, error };

struct Ac4Frame {
    std::size_t byte_count{}; // Sync word, size field, raw frame and optional CRC.
    std::size_t raw_frame_bytes{};
    unsigned bitstream_version{}, sequence_counter{};
    unsigned sample_rate{}; // Base sampling frequency in Hz, before any substream multiplier.
    unsigned frame_rate_index{}, frame_rate_num{}, frame_rate_den{}; // Sync frames per second.
    unsigned presentations{}; // Count signalled in the TOC.
    unsigned payload_base{}; // Bytes from the end of the aligned TOC to substream 0.
    bool iframe_global{};
    bool crc_present{}; // Verified on frame_ready.
};

struct Ac4Result {
    Ac4Status status{};
    std::size_t consumed_bytes{};
    std::size_t required_bytes{}; // Total prefix size to supply next on need_input.
    std::string_view error{};
    Ac4Frame frame{}; // Valid only on frame_ready.
};

// Start at an AC40/AC41 sync word. Only frame_ready consumes bytes.
// Retain the full prefix on need_input. At EOF, resubmit the remaining
// suffix with at_end until end (empty) or error (invalid or incomplete).
// Inspects the common TOC prefix through payload_base. No audio decoding.
[[nodiscard]] Ac4Result probe_ac4_frame(std::span<const std::uint8_t> bytes,
                                        bool at_end = false) noexcept;

struct Ac4Substream {
    std::size_t byte_offset{}, byte_count{}; // Offsets from sync word. Count includes possible tail fill if implicit.
    bool size_present{};
    // Only populated for unfragmented audio. Excludes the size header and subsequent metadata.
    std::optional<std::size_t> audio_offset{}, audio_bytes{};
    // One representative descriptor per fragmented audio payload, even
    // when several presentations or groups refer to this table entry.
    struct Source {
        unsigned rate_fraction{}, group_index{}, audio_index{};
        bool associated{}, dialogue{}; // Version-0 audio metadata syntax.
    };
    std::optional<Source> fragment_source{};
};

// Part 2 Tables 61 and 63–66. Each Core or Full assignment has at most one static prefix.
// The separate b_lfe is outside these masks. An unordered or repeated
// individual assignment still defines a count for Full matrix decoding.
struct Ac4AjocAssignment {
    enum class Kind : std::uint8_t { none, standard_bed, individual_bed, isf };
    Kind kind{};
    std::uint16_t value{}; // Standard group mask, individual speaker mask, or isf_config.
    bool is_bed() const noexcept { return kind == Kind::standard_bed || kind == Kind::individual_bed; }
    bool operator==(const Ac4AjocAssignment&) const = default;
};

// Part 2 Tables 61, 62, 64 and 65. Direct beds retain both LFE bits.
// A continuation declares its family only, with no new mask or ISF format.
struct Ac4DirectAssignment {
    enum class Kind : std::uint8_t { none, standard_bed, individual_bed, isf, bed_continuation, isf_continuation };
    Kind kind{};
    std::uint32_t value{}; // 10-bit group mask, 17-bit speaker mask, or isf_config.
    bool is_bed() const noexcept {
        return kind == Kind::standard_bed || kind == Kind::individual_bed || kind == Kind::bed_continuation;
    }
    bool is_isf() const noexcept { return kind == Kind::isf || kind == Kind::isf_continuation; }
    // Tables 62, 64 and 65 list L, R and C before the first LFE.
    std::optional<unsigned> lfe_index() const noexcept {
        if (kind == Kind::standard_bed && (value & 4u))
            return 2 * (value & 1u) + ((value >> 1) & 1u);
        if (kind == Kind::individual_bed && (value & 8u))
            return static_cast<unsigned>(std::popcount(value & 7u));
        return std::nullopt;
    }
    bool operator==(const Ac4DirectAssignment&) const = default;
};

// Part 2 tables 114–120. Code zero is +6 dB for centre. Omitted
// coefficients have no effect and are outside the four-bit code range.
struct Ac4Trim {
    static constexpr std::uint8_t absent = 16;
    std::uint8_t centre{absent}, surround{absent}, height{absent};
    bool use_default{};
    // Signed units of 1/16, positive towards the rear. Zero denotes omission.
    std::int8_t balance_top_bottom{}, balance_listener{};
    bool operator==(const Ac4Trim&) const = default;
};

// Part 2 §6.2.8.1. Only explicit trim declarations set a warp mode.
// Headphone settings alone leave the loudspeaker controls unspecified.
struct Ac4OamdControl {
    enum Mode : std::uint8_t { none, unwarped, warp_y, unsupported };
    Mode mode{};
    std::array<Ac4Trim, 9> configs{};
    bool operator==(const Ac4OamdControl&) const = default;
};

struct Ac4Audio {
    std::optional<unsigned> substream_index{}, hsf_substream{}; // Absent for external groups.
    unsigned sample_rate{}, substream_version{};
    unsigned independent_mask{}; // Bit i describes substream_index + i.
    std::optional<unsigned> channel_mode{}; // ch_mode in Part 1 table 88 or Part 2 table 56.
    unsigned channel_count{}, original_channel_count{}; // Encoded width and signalled original width.
    // Object counts include the LFE declared by b_lfe or by the direct bed. A-JOC reports the full and core modes separately.
    unsigned object_count{}, ajoc_downmix_count{};
    bool ajoc{}, lfe{}, dynamic_objects{}; // b_dynamic_objects for direct coding only.
    bool ajoc_static_downmix{}; // b_static_dmx. Five adaptive inputs need not form a 5.0 bed.
    bool ajoc_dynamic_only{}; // b_dyn_objects_only for the fullband upmix.
    bool ajoc_oamd_extension{}; // Additional common data in ac4_substream_info_ajoc.
    bool ajoc_downmix_dynamic_only{}; // Adaptive downmix assignment, excluding the separate LFE.
    std::uint8_t ajoc_downmix_static_count{}; // Bed or ISF prefix of the 1–16 full-band inputs.
    bool ajoc_distribute_bed{}; // Common OAMD, applies to the bed of the selected decode mode.
    bool ajoc_oamd_common_present{}; // Distinguish an explicit zero from group-only signalling.
    bool ajoc_empty_oamd_extension{}; // Present with no active controls or extra data.
    Ac4OamdControl ajoc_oamd_control{};
    unsigned ajoc_upmix_static_count{}; // Excludes the optional LFE, like the downmix count above.
    Ac4AjocAssignment ajoc_downmix_assignment{}, ajoc_upmix_assignment{};
    Ac4DirectAssignment direct_assignment{};
    bool operator==(const Ac4Audio&) const = default;
};

struct Ac4Group {
    std::optional<unsigned> oamd_substream{}, content_classifier{};
    std::vector<Ac4Audio> audio{};
    bool oamd_independent{}; // b_oamd_ndot for the separate OAMD substream.
};

struct Ac4Presentation {
    unsigned version{}, rate_factor{1}, rate_fraction{1};
    std::optional<unsigned> id{}, config{}, md_compat{}, presentation_substream{};
    std::vector<unsigned> groups{}; // Role order, indices into Ac4Inspection::groups.
    std::vector<unsigned> emdf_substreams{};
    bool enabled{true}, pre_virtualized{}, multi_pid{}, alternative{};
    bool independent{}; // b_pres_ndot for presentation_substream.
};

struct Ac4Inspection : Ac4Result {
    std::size_t toc_bytes{}; // Byte-aligned TOC, excluding sync and size fields.
    std::optional<std::uint16_t> program_id{}; // short_program_id, bitstream version 2 only.
    std::vector<Ac4Presentation> programs{};
    std::vector<Ac4Group> groups{};
    std::vector<Ac4Substream> substreams{};
};

// Same framing contract as probe_ac4_frame. Resolves the full directory on a
// worker thread. The result owns its descriptors and retains no input spans.
[[nodiscard]] Ac4Inspection inspect_ac4_frame(std::span<const std::uint8_t> bytes,
                                              bool at_end = false);

// One complete raw_ac4_frame, as stored in an MP4 sample. All byte offsets
// refer to the first byte of the TOC, without a sync word or length prefix.
[[nodiscard]] Ac4Inspection inspect_ac4_sample(std::span<const std::uint8_t> bytes);

struct Ac4Fragment {
    unsigned sequence{};
    std::uint64_t frame_offset{}; // Supplied by the caller.
    std::size_t byte_offset{}, byte_count{}; // Relative to that frame's sync word.
};

struct Ac4Assembled {
    unsigned substream_index{}, rate_fraction{};
    std::vector<std::uint8_t> bytes{}; // One complete ac4_substream including its metadata.
    std::size_t audio_offset{}, audio_bytes{}; // Relative to bytes.
    std::vector<Ac4Fragment> fragments{};
};

struct Ac4Assembly {
    std::string_view error{};
    std::vector<Ac4Assembled> completed{}; // Only fragmented local audio, once per physical substream.
};

// One assembler per elementary stream on a worker thread. Supply consecutive
// frame_ready inspections and the corresponding sync frames. Errors and finish
// clear all partial payloads. Use reset at an intentional seek.
class Ac4Assembler {
public:
    [[nodiscard]] Ac4Assembly push(const Ac4Inspection& inspection,
                                   std::span<const std::uint8_t> bytes, std::uint64_t frame_offset);
    // Limit assembly to a single physical fragmented audio substream.
    // Other presentations can be at different points in their own units.
    [[nodiscard]] Ac4Assembly push(const Ac4Inspection& inspection,
                                   std::span<const std::uint8_t> bytes, std::uint64_t frame_offset,
                                   std::optional<unsigned> substream);
    [[nodiscard]] std::string_view finish() noexcept;
    void reset() noexcept;

private:
    struct Partial {
        Ac4Assembled packet{};
        Ac4Audio coding{};
        bool associated{}, dialogue{};
    };
    std::vector<Partial> pending_{};
    std::size_t substreams_{};
    unsigned sequence_{}, version_{}, rate_index_{};
};

} // namespace ooa
