// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ooa {

// ETSI TS 102 114 Tables 7-9 and 8-5. ExSS and XLL use the same indices.
inline constexpr std::array<unsigned, 16> dts_hd_sample_rates{
    8000, 16000, 32000, 64000, 128000, 22050, 44100, 88200,
    176400, 352800, 12000, 24000, 48000, 96000, 192000, 384000};

enum class DtsHdFold { none, explicit_rows, position, components, mixed };

// Values match the ExSS portion of ETSI TS 102 114, Table 7-15.
enum class DtsHdComponentKind : unsigned {
    core = 0x010, xbr = 0x020, xxch = 0x040, x96 = 0x080, lbr = 0x100, xll = 0x200
};

struct DtsHdComponent {
    DtsHdComponentKind kind{};
    std::size_t byte_offset{}, byte_count{}; // Relative to the ExSS start.
    bool sync_present{}; // Verified at the signalled position, including XLL fragments.
    std::size_t sync_offset{}; // Relative to this component when sync_present.
    std::size_t header_bytes{}; // Protected XBR, XXCH, X96 or XLL header, or LBR sync/init length.
    unsigned sync_distance{}; // Core: 1, 2, 4 or 8 ExSS AUs. Zero on continuation fragments.
};

// First signalled XLL sync. A v1 common header can declare a frame spanning
// multiple ExSS contributions. Offsets are relative to the start of this ExSS.
struct DtsXllFrame {
    unsigned version{}, channel_sets{}, segments{};
    unsigned segment_size_bits{}, samples_per_segment{}, band_crc{}, fixed_lsb_width{}, mask_bits{};
    bool scalable_lsb{};
    bool has_core_residual{}; // Selected sets need Core, or any set if speaker mapping is unresolved.
    std::uint16_t inactive_sets{}; // One bit per wire set skipped by Table 8-4.
    // Union of selected XLL speaker positions for a one-to-one ExSS asset.
    // Zero if incomplete. The caller resolves inherited ExSS static fields.
    unsigned direct_speaker_mask{};
    std::uint64_t byte_count{};
    // NAVI covers every channel set and coded frequency band.
    std::size_t navi_offset{}, navi_bytes{};
    std::size_t tail_offset{}, tail_bytes{}; // After coded bands, including any alignment.
    // Remaining region after zero padding to an XLL-relative DWORD boundary.
    std::size_t aligned_tail_offset{}, aligned_tail_bytes{};
    std::uint32_t aligned_tail_word{}; // First big-endian word when at least four bytes remain.
    unsigned bands{}, band_rate{}; // Per-set count and base rate, zero for mixed or unknown clocks.
};

// One code per frame or per 256 ticks. A newer revision with no
// readable codes explicitly supersedes earlier coefficients.
struct DtsDrc {
    unsigned count{}, revision{};
    std::array<std::uint8_t, 16> codes{};
};

// Bit positions in the CRC-protected ExSS header. Each configuration
// begins with main-channel scales and optionally a full-mix matrix.
struct DtsHdMix {
    bool matrix{}, direct{}, secondary{}, external{}, per_channel{};
    bool frame_drc_present{};
    // TS 102 114 §7.5.3.3 supplies per-AU defaults even when routing
    // and post gain are inherited from an earlier matrix.
    unsigned post_gain{}, drc_mode{2}, drc_code{7};
    std::array<unsigned, 4> scale_bits{}, map_bits{};
    std::string_view tail_error{};
};

struct DtsHdAsset {
    unsigned index{};
    std::size_t byte_offset{}, byte_count{}; // Relative to the ExSS start.
    // Static declarations. Rates and bit depths are source maxima.
    unsigned sample_rate{}, channels{}, pcm_bits{};
    bool one_to_one{};
    unsigned channel_mask{}; // Table 7-10 speaker groups. Zero if unavailable.
    unsigned representation_type{}; // When static fields are present and !one_to_one.

    unsigned coding_mode{};
    unsigned component_mask{}; // Includes core-substream flags. Modes 1 and 2 imply XLL and LBR.
    unsigned component_count{};
    std::array<DtsHdComponent, 6> components{}; // Known components within this ExSS only.
    unsigned xll_stream_id{};
    unsigned xll_buffer_bytes{}; // Declared peak-rate buffer at the first sync in this component.
    std::uint32_t xll_delay_frames{}; // Initial decoding delay when XLL sync is present.
    DtsXllFrame xll{};
    DtsHdMix mix{};
    DtsDrc drc{};

    // Table 7-7 places the optional in-asset Core before all extensions.
    [[nodiscard]] unsigned first_extension_index() const noexcept {
        return components[0].kind == DtsHdComponentKind::core ? 1u : 0u;
    }
};

struct DtsHdPresentation {
    unsigned substream_mask{};
    std::array<unsigned, 4> asset_masks{}; // Indexed by ExSS number.
    bool core_present{};
    unsigned core_substream{}, core_asset{};
};

struct DtsHdFrame {
    std::size_t byte_count{}, header_bytes{};
    unsigned index{};
    // Directory values are known. In an ExSS chain read with a reader's
    // inheritance state, inherited_static marks values that a substream
    // omitted and took from its last declaration in the same read.
    bool static_fields{}, inherited_static{};
    unsigned reference_clock{}, duration_samples{}; // Hz and cycles at that clock, if static.
    unsigned presentation_count{}, asset_count{};
    std::array<DtsHdPresentation, 8> presentations{};
    std::array<DtsHdAsset, 8> assets{}; // Wire order, use index for presentation masks.
    unsigned mix_count{};
    std::array<unsigned, 4> mix_groups{}; // Table 7-10, in signalled configuration order.
    std::optional<std::uint64_t> timecode{}; // Decoder delivery time in reference-clock ticks.
    bool has_external_primary() const noexcept {
        if (index || !mix_count) return false;
        for (unsigned i = 0; i < asset_count; ++i)
            if (!assets[i].index) return false;
        return true;
    }
    bool multiple_assets() const noexcept { return asset_count > 1 || has_external_primary(); }
    bool requires_presentation() const noexcept {
        return presentation_count > 1 || multiple_assets();
    }
};

enum class DtsHdStatus { need_input, frame_ready, error };

struct DtsHdResult {
    DtsHdStatus status{};
    std::size_t required_bytes{}; // Total prefix size to resubmit on need_input.
    std::string_view error{};
    DtsHdFrame frame{}; // Valid only on frame_ready.
};

// Inspect one big-endian extension substream at a sync boundary. Checks the ExSS
// header CRC and component navigation. Audio and object metadata are not decoded.
[[nodiscard]] DtsHdResult parse_dts_hd(std::span<const std::uint8_t> bytes) noexcept;

} // namespace ooa
