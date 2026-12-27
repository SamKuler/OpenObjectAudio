// SPDX-License-Identifier: Apache-2.0
#include "core_xxch.hpp"
#include "core_subbands.hpp"
#include "crc.hpp"
#include "hd_gain.hpp"
#include "speaker_masks.hpp"
#include "xll_bed.hpp"

#include <bit>
#include <cmath>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using core::Fields;

constexpr unsigned lfe1 = 0x20;

// The first channel in a set is its lowest numbered speaker bit.
unsigned first_index(unsigned speakers, unsigned set) {
    const auto first = 1u << std::countr_zero(set);
    return static_cast<unsigned>(std::popcount(speakers & (first - 1)));
}

void read_mix(Fields& bits, unsigned width, unsigned preceding, XxchMix& mix) {
    if (bits.read(1)) mix.targets = preceding;
    const auto scale = bits.read(6);
    if (scale < 11 || scale > 61) throw "invalid_dts_xxch_scale"sv;
    // The six-bit magnitude selects every fourth row of D.11. Scaling
    // spans -40 to 0 dB and coefficient zero denotes silence.
    mix.inverse = static_cast<std::int32_t>(std::lround(65536 / downmix_magnitude(4 * (scale - 1))));
    unsigned masks[8]{};
    for (unsigned src = 0; src < mix.count; ++src) {
        masks[src] = bits.read(width);
        if (masks[src] & ~preceding) throw "invalid_dts_xxch_destination"sv;
    }
    for (unsigned src = 0; src < mix.count; ++src) {
        // Table 6-23 indexes the matrix by speaker bit, including LFE1
        // and the earlier sets, regardless of the order of synthesis.
        for (auto mask = masks[src]; mask; mask &= mask - 1) {
            const auto row = first_index(preceding, mask);
            const auto code = bits.read(7);
            const auto level = code & 63;
            if (!level) continue;
            if (level > 61) throw "invalid_dts_xxch_coefficient"sv;
            const auto magnitude = std::llround(32768 * downmix_magnitude(4 * (level - 1)));
            const auto signed_gain = code & 64 ? magnitude : -magnitude;
            mix.weight[row][src] = static_cast<std::int32_t>((mix.inverse * signed_gain + 32768) >> 16);
        }
    }
}
} // namespace

// TS 102 114 Tables 6-21 and 6-23. A channel set's declared length
// includes its header. Subsequent sets start at the declared end even
// when a preceding audio payload contains reserved bytes.
XxchFrame read_xxch(std::span<const std::uint8_t> data, std::span<const SpeakerRole> core,
                     bool has_lfe, bool embedded) {
    Fields header{BitReader(data)};
    if (header.read(32) != 0x47004a03) throw "invalid_dts_xxch_sync"sv;
    const auto size = header.read(6) + 1;
    const bool crc = header.read(1);
    const auto width = header.read(5) + 1;
    const auto sets = header.read(2) + 1;
    if (width < 7) throw "unsupported_dts_xxch_layout"sv;
    if (size * 8 < header.bits.position() + 14 * sets + width + 16 || size > data.size() ||
        !valid_crc(data.subspan(4, size - 4))) throw "invalid_dts_xxch_header"sv;
    unsigned sizes[4]{};
    for (unsigned i = 0; i < sets; ++i) sizes[i] = header.read(14) + 1;
    const auto primary = header.read(width);
    // §6.5.2. The compatible Ls/Rs pair can carry Lss/Rss. All
    // other positions must agree with the transmitted Core channels.
    unsigned main{};
    for (const auto role : core) main |= hd_speaker(role).bit;
    constexpr unsigned surrounds = 0x018, sides = 0x600;
    if ((main & surrounds) && (primary & sides)) main = (main & ~surrounds) | sides;
    if (primary != (main | (has_lfe ? lfe1 : 0u))) throw "unsupported_dts_xxch_core_layout"sv;
    data = data.subspan(size);

    XxchFrame result;
    // §4.1 limits the extension inside Core to 7.1. In ExSS, §6.5.1
    // permits four sets of eight, subject to the available speaker masks.
    const auto capacity = embedded ? 8u : result.order.size();
    result.sets.reserve(sets);
    unsigned extra{}, masks[4]{};
    for (unsigned i = 0; i < sets; ++i) {
        if (sizes[i] > data.size()) throw "invalid_dts_xxch_set_size"sv;
        const auto set = data.first(sizes[i]);
        data = data.subspan(sizes[i]);
        const auto bytes = (set.front() >> 1) + 1u;
        if (bytes >= set.size() || (crc && (bytes <= 2 || !valid_crc(set.first(bytes)))))
            throw "invalid_dts_xxch_set_header"sv;
        Fields bits{BitReader(set.first(bytes - (crc ? 2 : 0)))};
        bits.read(7);
        const auto count = bits.read(3) + 1;
        const auto preceding = primary | extra;
        const auto mask = bits.read(width - 6) << 6;
        masks[i] = mask;
        if ((mask & preceding) || std::popcount(mask) != static_cast<int>(count))
            throw "invalid_dts_xxch_set_layout"sv;
        extra |= mask;
        if (static_cast<unsigned>(std::popcount(primary | extra)) > capacity)
            throw "unsupported_dts_xxch_layout"sv;
        XxchMix mix{.count = count};
        if (bits.read(1)) read_mix(bits, width, preceding, mix);
        result.sets.push_back({mix, bits.bits, set.subspan(bytes)});
    }
    // Tables 6-22 to 6-25. LFE2 is a coded XXCH plane. Only the Core
    // LFE1 uses the separate decimated samples and interpolation filter.
    if (!xll_speaker_groups(extra)) throw "unsupported_dts_xxch_layout"sv;
    // Synthesis and predictor history use stable positions after the Core.
    result.mask = main | extra;
    auto out = result.order.begin();
    for (auto mask : {main, extra}) {
        for (; mask; mask &= mask - 1) {
            const auto bit = 1u << std::countr_zero(mask);
            *out++ = std::ranges::find(hd_speakers, bit, &HdSpeaker::bit)->role;
        }
    }
    for (unsigned i = 0; i < sets; ++i) {
        auto source = result.sets[i].mix.source.begin();
        for (auto mask = masks[i]; mask; mask &= mask - 1)
            *source++ = static_cast<unsigned>(core.size()) + first_index(extra, mask);
    }
    return result;
}

void restore_xxch(std::span<CorePlane> planes, const XxchMix& mix) {
    // Undo the fold into Core before restoring higher sets.
    for (auto& plane : planes) {
        const auto bit = hd_speaker(plane.role).bit;
        if (!(mix.targets & bit)) continue;
        const auto row = first_index(mix.targets, bit);
        auto& pcm = plane.samples;
        for (std::size_t i = 0; i < pcm.size(); ++i) {
            auto value = (std::int64_t{pcm[i]} * mix.inverse + 32768) >> 16;
            for (unsigned src = 0; src < mix.count; ++src) {
                const auto sample = planes[mix.source[src]].samples[i];
                value -= (std::int64_t{sample} * mix.weight[row][src] + 16384) >> 15;
            }
            pcm[i] = core::clip(value);
        }
    }
}

} // namespace ooa::dts
