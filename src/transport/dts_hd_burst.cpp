// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_hd_burst.hpp>

#include "../dts/hd_layout.hpp"
#include "../dts/lbr_clock.hpp"
#include "../dts/lbr_frame.hpp"
#include "iec61937_internal.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace ooa {

Iec61937Result pack_iec61937_dts_hd(std::span<const std::uint8_t> au) {
    return DtsHdBurstPacker{}.push(au);
}

Iec61937Result DtsHdBurstPacker::push(std::span<const std::uint8_t> au) {
    DtsAccessUnitResult parsed;
    return push_inspected(au, parsed);
}

Iec61937Result DtsHdBurstPacker::push_inspected(std::span<const std::uint8_t> au, DtsAccessUnitResult& parsed) {
    auto next = declaration_;
    parsed = dts::inspect_hd_transport(au, true, next);
    if (parsed.status == DtsProbeStatus::error) return {parsed.error, parsed.byte_offset};
    const auto& core = parsed.core;
    if (parsed.consumed_bytes != au.size())
        return {"trailing data after DTS-HD access unit", parsed.consumed_bytes};
    if (!parsed.has_hd()) return {"missing DTS-HD ExSS", parsed.consumed_bytes};
    const auto& hd = parsed.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    if (std::ranges::none_of(assets, &DtsHdAsset::component_count))
        return {"DTS-HD ExSS has no recognized audio component", parsed.exss_offset};

    // TS 102 114 §7.5.2, Tables 7-2 and 7-3. ExSS duration is measured
    // in reference ticks, independent of the rate of any decoded asset.
    if ((hd.inherited_static || (!hd.static_fields && lbr_assets_)) && declared_core_ != parsed.has_core())
        return {"DTS-HD inherited presentation changed Core presence", parsed.exss_offset};
    unsigned clock = hd.reference_clock;
    unsigned ticks = hd.duration_samples;
    if (parsed.has_core()) {
        if (core.termination || (core.sample_rate != 32000 && core.sample_rate != 44100 && core.sample_rate != 48000))
            return {"expected a normal 32, 44.1 or 48 kHz DTS-HD Core"};
        clock = core.sample_rate;
        ticks = core.samples;
    } else {
        if (!clock) return {"standalone DTS-HD requires initial ExSS timing"};
        const auto presentations = std::span(hd.presentations).first(hd.presentation_count);
        if (std::ranges::any_of(presentations, &DtsHdPresentation::core_present))
            return {"missing DTS-HD Core presentation"};
    }

    // TS 102 114 §§7.3.1, 9.3, 9.6.1 and E.2.2.3.2. An independent
    // LBR asset may accompany a separate Core. Its initialization sets
    // the duration until reinitialization, regardless of the PCM rate.
    unsigned lbr_assets{};
    for (const auto& asset : assets) {
        using enum DtsHdComponentKind;
        if (dts::unbound_xll_residual(asset))
            return {"DTS-HD XLL residual has no matching Core", parsed.exss_offset + asset.byte_offset};
        if (asset.component_mask != static_cast<unsigned>(lbr)) {
            if (parsed.has_core() || asset.component_mask == static_cast<unsigned>(xll)) continue;
            return {"expected independent XLL or LBR", asset.byte_offset};
        }
        const auto& component = asset.components[0];
        const auto offset = parsed.exss_offset + component.byte_offset;
        const auto id = 1u << asset.index;
        unsigned samples = lbr_ticks_, rate = lbr_clock_;
        if (component.header_bytes == 16) {
            const auto init = dts::lbr::read_initialization(au.subspan(offset).first<16>());
            rate = init.rate;
            samples = dts::lbr_clock(rate, init.flags).frames;
            if (!rate || !samples) return {"unsupported DTS LBR timing", offset};
        } else if (!(lbr_assets_ & id)) {
            return {"standalone DTS LBR requires initialization", offset};
        }
        if (samples * clock != ticks * rate)
            return {"dts_substream_duration_mismatch", offset};
        lbr_assets |= id;
    }

    // IEC 61937-5:2006/AMD1:2019 Table 6, profile 0. A carrier frame
    // contains one or four IEC 60958 frames. Pc codes 6 and 7 are reserved.
    const std::uint16_t channels = carrier_ == Carrier::two_channel ? 2 : 8;
    const auto frames = ticks * 4;
    const auto period = frames * (channels / 2);
    if (ticks < 512 || !std::has_single_bit(period) || period > 16384)
        return {"unsupported DTS-HD burst period"};
    const auto pc = static_cast<std::uint16_t>(0x11 | ((std::countr_zero(period) - 9) << 8));

    // FFmpeg 9.1 spdif, -dtshd_rate 768000. The wrapper carries the
    // unpadded AU length. Pd extends to a 16-byte boundary even for two
    // lanes, excluding the eight-byte IEC preamble.
    constexpr std::uint8_t prefix[]{1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe};
    constexpr std::size_t wrapper = sizeof(prefix) + 2;
    const auto pd = detail::dts_hd_pd(wrapper + au.size());
    if (pd > period * 4 - detail::iec61937_overhead)
        return {"DTS-HD access unit exceeds burst capacity", parsed.exss_offset};

    std::vector<std::uint8_t> payload(wrapper + au.size());
    std::ranges::copy(prefix, payload.begin());
    payload[sizeof(prefix)] = static_cast<std::uint8_t>(au.size() >> 8);
    payload[sizeof(prefix) + 1] = static_cast<std::uint8_t>(au.size());
    std::ranges::copy(au, payload.begin() + wrapper);
    auto burst = detail::pack_iec61937_be(payload, clock * 4, channels, static_cast<std::uint16_t>(frames), pc,
                                          static_cast<std::uint16_t>(pd));
    declaration_ = next;
    declared_core_ = parsed.has_core();
    lbr_assets_ = lbr_assets;
    lbr_clock_ = clock;
    lbr_ticks_ = ticks;
    return {{}, 0, std::move(burst)};
}

} // namespace ooa
