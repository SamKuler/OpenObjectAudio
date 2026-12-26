// SPDX-License-Identifier: Apache-2.0
#include "core_xbr.hpp"
#include "crc.hpp"

#include <ooa_dts_tables.hpp>

#include <tuple>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using core::Fields;

struct Band {
    unsigned allocation{}, transition{};
    int scale[2]{};
};

struct Channel {
    unsigned count{}, allocation_bits{}, scale_bits{};
    std::array<Band, std::tuple_size_v<CoreBlock96>> bands{};
};

// Table 6-14. Widths are transmitted for the entire set before the
// corresponding values. Only allocated bands consume scale indices.
void side_info(Fields& bits, std::span<Channel> channels, std::span<const XbrLink> links,
               unsigned sf, bool use_transients) {
    for (auto& ch : channels) ch.allocation_bits = bits.read(2) + 2;
    for (auto& ch : channels) {
        for (auto& band : std::span(ch.bands).first(ch.count)) {
            band.allocation = bits.read(ch.allocation_bits);
            if (band.allocation > 26) throw "invalid_dts_xbr_allocation"sv;
        }
    }
    for (auto& ch : channels) {
        ch.scale_bits = bits.read(3);
        if (!ch.scale_bits) throw "invalid_dts_xbr_scale_width"sv;
    }
    for (unsigned i = 0; i < channels.size(); ++i) {
        auto& ch = channels[i];
        const auto& link = links[i];
        const auto scales = link.seven ? std::span<const int>(tables::scale7)
                                       : std::span<const int>(tables::scale6);
        const auto& modes = link.transient[sf];
        for (unsigned n = 0; n < ch.count; ++n) {
            auto& band = ch.bands[n];
            if (!band.allocation) continue;
            // §6.3.5 inherits TMODE from Core, XCh and XXCH only.
            band.transition = use_transients && n < modes.size() ? modes[n] : 0;
            for (unsigned k = 0; k < (band.transition ? 2u : 1u); ++k) {
                const auto index = bits.read(ch.scale_bits);
                if (index >= scales.size()) throw "invalid_dts_xbr_scale"sv;
                band.scale[k] = scales[index];
            }
        }
    }
}

// Tables 6-15/16. One residual code group covers eight QMF blocks.
// Saturate the correction before adding it to the reconstructed sample.
template<class Block>
void add_group(Fields& bits, const Channel& ch, unsigned group, std::span<Block> blocks) {
    for (unsigned n = 0; n < ch.count; ++n) {
        const auto& band = ch.bands[n];
        if (!band.allocation) continue;
        const auto scale = band.scale[band.transition && group >= band.transition];
        const auto residual = core::read_lossless(bits, band.allocation, scale);
        for (unsigned i = 0; i < residual.size(); ++i) blocks[i][n] += residual[i];
    }
}
} // namespace

template<class Block>
void apply_xbr(std::span<const std::uint8_t> bytes, std::span<std::vector<Block>> pcm,
               std::span<const XbrLink> links, std::span<const unsigned> groups, bool sync_each) {
    // Tables 6-12/13. Even one channel requires 65 header bits plus CRC.
    Fields prefix{BitReader(bytes)};
    if (prefix.read(32) != 0x655e315e) throw "invalid_dts_xbr_sync"sv;
    const auto size = prefix.read(6) + 1;
    const auto sets = prefix.read(2) + 1;
    if (size < 11 || size > bytes.size() || !valid_crc(bytes.subspan(4, size - 4)))
        throw "invalid_dts_xbr_header"sv;
    Fields header{BitReader(bytes.subspan(5, size - 7))};
    bytes = bytes.subspan(size);
    std::array<unsigned, 4> sizes{};
    for (unsigned i = 0; i < sets; ++i) sizes[i] = header.read(14) + 1;
    const bool use_transients = header.read(1);
    for (unsigned s = 0; s < sets; ++s) {
        const auto count = header.read(3) + 1;
        if (count > pcm.size()) throw "unsupported_dts_xbr_channels"sv;
        const auto width = header.read(2) + 5;
        std::array<Channel, 8> storage{};
        auto channels = std::span(storage).first(count);
        for (auto& ch : channels) {
            ch.count = header.read(width) + 1;
            if (ch.count > std::tuple_size_v<Block>) throw "unsupported_dts_xbr_bands"sv;
        }

        if (sizes[s] > bytes.size()) throw "invalid_dts_xbr_set_size"sv;
        Fields bits{BitReader(bytes.first(sizes[s]))};
        bytes = bytes.subspan(sizes[s]);
        unsigned start{};
        for (unsigned sf = 0; sf < groups.size(); ++sf) {
            side_info(bits, channels, links, sf, use_transients);
            for (unsigned g = 0; g < groups[sf]; ++g) {
                for (unsigned i = 0; i < count; ++i)
                    add_group(bits, channels[i], g, std::span(pcm[i]).subspan(start, 8));
                if ((sync_each || g + 1 == groups[sf]) && bits.read(16) != 0xffff)
                    throw "invalid_dts_xbr_dsync"sv;
                start += 8;
            }
        }
        pcm = pcm.subspan(count);
        links = links.subspan(count);
    }
    if (!pcm.empty()) throw "unsupported_dts_xbr_channels"sv;
}

template void apply_xbr(std::span<const std::uint8_t>, std::span<std::vector<CoreBlock>>,
                        std::span<const XbrLink>, std::span<const unsigned>, bool);
template void apply_xbr(std::span<const std::uint8_t>, std::span<std::vector<CoreBlock96>>,
                        std::span<const XbrLink>, std::span<const unsigned>, bool);

} // namespace ooa::dts
