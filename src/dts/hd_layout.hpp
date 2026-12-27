// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_access_unit.hpp>

#include <array>
#include <bit>
#include <optional>

namespace ooa::dts {

// TS 102 114 Table 7-10. Each pair contributes a second channel.
inline unsigned exss_speaker_count(unsigned mask) noexcept {
    return static_cast<unsigned>(std::popcount(mask) + std::popcount(mask & 0xae66U));
}

// TS 102 114 Table 7-2. Without bStaticFieldsPresent a directory has one
// presentation and one asset, and its descriptor omits the per-stream
// static block of Table 7-5. The values, including the mixing layout and
// the embedded downmix flags that the dynamic fields depend on, remain those
// of the last declaration with the same ExSS index. Readers keep one record
// per index for a continuous read and clear it on reset.
struct ExssStatics {
    using Layer = DtsHdDeclaration;
    std::array<Layer, 4> layers{};
    void clear() noexcept { layers = {}; }
};

// A shared directory bounds offsets for every asset. For a
// multi-asset AU validate the chosen payload after resolving the mask.
// With inherited, an omitted static block is restored from that record.
// With declared, a present static block is copied for later AUs.
DtsHdResult parse_exss_directory(const DtsFrame& frame, const ExssStatics::Layer* inherited = nullptr,
                                 ExssStatics::Layer* declared = nullptr) noexcept;
constexpr std::size_t core_padding(std::size_t size) noexcept { return (4 - size % 4) % 4; }

// A Type IV wrapper fixes the AU boundary. The separate Core header
// gives the receiver its clock before the compressed payload arrives.
struct HdWrapper {
    std::size_t au_bytes;
    DtsFrame core{};
    DtsFrame exss{}; // A bounded, incomplete ExSS prefix for the Type IV receiver.
};
DtsProbeResult probe_frame(std::span<const std::uint8_t> bytes, bool at_end, HdWrapper* wrapper,
                           std::size_t offset = 0) noexcept;
// Type IV carries ExSS 0 only. Validate every component, including
// secondary assets, and retain its declaration on a complete access unit.
DtsAccessUnitResult inspect_hd_transport(std::span<const std::uint8_t> bytes, bool at_end,
                                          DtsHdDeclaration& declaration, HdWrapper* wrapper = nullptr) noexcept;
DtsAccessUnitResult inspect_programmes(std::span<const std::uint8_t> bytes, bool at_end) noexcept;
// The highest ExSS directory defines the available presentations. In the
// combined directory, bit 8 * substream + asset identifies one voice.
// Without state every layer of a chain must carry its static fields.
DtsAccessUnitResult inspect_exss_chain(std::span<const std::uint8_t> bytes, bool at_end) noexcept;
// A continuous read. Layers of a chain may omit static fields after an
// earlier AU of the same read declared them. Declarations are recorded
// only when the AU is complete and valid.
DtsAccessUnitResult inspect_exss_chain(std::span<const std::uint8_t> bytes, bool at_end,
                                       ExssStatics& statics) noexcept;
std::string_view inspect_components(DtsHdAsset& asset, std::span<const std::uint8_t> exss) noexcept;
std::string_view inspect_lbr_header(DtsHdComponent& component, std::span<const std::uint8_t> data) noexcept;

struct CorePairFlags { bool sumf, sums; };
// Read the raw header bits of a complete, successfully probed Core.
CorePairFlags core_pair_flags(const DtsFrame& frame) noexcept;

// The ExSS directory and component inspection already verified sync and extent.
std::string_view read_embedded_core(std::span<const std::uint8_t> component, DtsFrame& frame) noexcept;

// TS 102 114 F.4.2.3. Convert a parsed ExSS interval to the asset's
// sample clock, including intervals with only a partial contribution.
inline std::optional<unsigned> exss_samples(unsigned duration, unsigned clock, unsigned rate) noexcept {
    const auto ticks = std::uint64_t{duration} * rate;
    if (!clock || ticks % clock) return {};
    return static_cast<unsigned>(ticks / clock);
}

struct HdLayout {
    unsigned clock{}, duration{}, channels{}, groups{}, rate{}, bits{};
    bool operator==(const HdLayout&) const = default;

    std::string_view configure(const DtsHdFrame& frame, const DtsHdAsset& asset, bool mixing = false) noexcept;

    bool matches(const DtsAccessUnitResult& unit, unsigned frames, unsigned sample_rate) const noexcept {
        return (!unit.has_core() || std::uint64_t{frames} * unit.core.sample_rate ==
                                    std::uint64_t{sample_rate} * unit.core.samples) &&
               (!clock || std::uint64_t{frames} * clock == std::uint64_t{sample_rate} * duration);
    }
};

// Tables 7-11 and 8-3. The ExSS mixer owns the output assignment.
inline bool xll_matrix_input(const DtsHdAsset& asset) noexcept {
    return !asset.one_to_one && !asset.representation_type &&
           asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::xll);
}

// TS 102 114 §§7.5.3.4 and 8.5. XLL prediction starts within the
// frame. A parsed NAVI at the declared sync identifies a complete
// frame, which can be followed by bytes for later intervals.
inline bool independent_xll_start(const DtsHdAsset& asset) noexcept {
    return asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::xll) &&
           !asset.xll_delay_frames && asset.xll.navi_bytes && !asset.xll.has_core_residual;
}

std::string_view configure_hd(const DtsAccessUnitResult& unit, HdLayout& hd, bool mixing = false) noexcept;

// On an XLL wait, the compatible Core must fit the full bed's clock
// and speaker map. Otherwise the AU can only prime the reader.
bool xll_requires_preroll(const DtsAccessUnitResult& part) noexcept;

// Resolve one programme by logical ID across descriptor reordering.
// A clone retains the binding, a reset retains only the requested programme.
struct ExssSelection {
    std::optional<unsigned> presentation{}, asset_id{};
    ExssStatics statics{};
    bool standalone_xll{};

    // Byte-stream lookahead uses the decoder's last complete AU, including
    // packet preroll. Only read() advances the directory history.
    DtsAccessUnitResult probe(std::span<const std::uint8_t> bytes, bool at_end) const noexcept;
    DtsAccessUnitResult read(std::span<const std::uint8_t> packet) noexcept;

    std::string_view apply(DtsAccessUnitResult& unit, std::span<const std::uint8_t> au) noexcept;
    static std::string_view select_asset(DtsAccessUnitResult& unit, std::span<const std::uint8_t> au,
                                         unsigned id) noexcept;
};

// Table 7-15 assigns separate X96 bits to Core and ExSS. Both double
// the presentation rate and the number of PCM samples per access unit.
inline bool hra_uses_x96(const DtsHdAsset& asset) noexcept {
    return (asset.component_mask & (0x004u | static_cast<unsigned>(DtsHdComponentKind::x96))) != 0;
}

// An XLL-only asset cannot use the Core of another presentation in the
// same AU. The channel-set header may arrive in a later fragment.
inline bool unbound_xll_residual(const DtsHdAsset& asset) noexcept {
    return asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::xll) && asset.xll.has_core_residual;
}

// Table 7-15. The low four bits belong to the separate Core substream.
// An independent XLL asset can also be selected without that substream.
inline bool matches_components(const DtsAccessUnitResult& unit, unsigned components) noexcept {
    const unsigned mask = unit.asset().component_mask;
    if (unit.core.in_exss) {
        // Table E-2 constructions 20 and 21 each have one extension.
        using enum DtsHdComponentKind;
        return (components == static_cast<unsigned>(xxch) || components == static_cast<unsigned>(xll)) &&
               mask == (components | static_cast<unsigned>(core));
    }
    if (components == static_cast<unsigned>(DtsHdComponentKind::xll) && mask == components)
        return !unit.asset().xll.has_core_residual;
    unsigned base = 0x001;
    if (unit.core.extension_present) {
        switch (unit.core.extension_id) {
        case 0: base |= 0x008; break; // XCh
        case 2: base |= 0x004; break; // X96
        case 6: {
            // §6.3.8 and Table 7-15. A descriptor can name the Core
            // and its XXCH alone, or carry additional XBR/X96 data.
            constexpr auto corrections = static_cast<unsigned>(DtsHdComponentKind::xbr) |
                                         static_cast<unsigned>(DtsHdComponentKind::x96);
            if (components & ~corrections) return false;
            base |= 0x002;
            break;
        }
        default: return false;
        }
    }
    return mask == (components | base);
}

} // namespace ooa::dts
