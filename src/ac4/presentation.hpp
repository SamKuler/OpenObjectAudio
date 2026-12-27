// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ac4_probe.hpp>

#include <optional>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

// Part 2 table 56, in the channel order shared by mixing and export.
enum class ChannelLabel : unsigned char { L, R, C, Ls, Rs, LFE, Lb, Rb, Lw, Rw, Tfl, Tfr };
inline std::vector<ChannelLabel> channel_labels(unsigned mode) {
    using enum ChannelLabel;
    switch (mode) {
    case 0: return {C};
    case 1: return {L, R};
    case 2: return {L, R, C};
    case 3: return {L, R, C, Ls, Rs};
    case 4: return {L, R, C, Ls, Rs, LFE};
    case 5: return {L, R, C, Ls, Rs, Lb, Rb};
    case 6: return {L, R, C, Ls, Rs, Lb, Rb, LFE};
    case 7: return {L, R, C, Ls, Rs, Lw, Rw};
    case 8: return {L, R, C, Ls, Rs, Lw, Rw, LFE};
    case 9: return {L, R, C, Ls, Rs, Tfl, Tfr};
    case 10: return {L, R, C, Ls, Rs, Tfl, Tfr, LFE};
    default: return {};
    }
}

// Part 2 Table A.27. Modes 0–10 have a fixed set of speaker groups.
// Keep LFE in the set even when E.10.3 omits it in the DSI mask.
inline constexpr unsigned lfe_bit = 1u << 6;
constexpr unsigned channel_mask(unsigned mode) noexcept {
    unsigned mask = mode == 0 ? 2u : mode == 1 ? 1u : mode == 2 ? 3u : 7u;
    if (mode >= 5) {
        constexpr unsigned pairs[]{3, 17, 4}; // Back, wide, top front.
        mask |= 1u << pairs[(mode - 5) / 2];
    }
    if (mode >= 4 && mode % 2 == 0) mask |= lfe_bit;
    return mask;
}

// §6.3.3.1.27, pseudocode 25. The union can require a third mode:
// 5.1 + 7.0 needs 7.1. Mono plus stereo is explicitly stereo.
constexpr std::optional<unsigned> presentation_channel_mode(const Ac4Audio& a, const Ac4Audio& b) noexcept {
    const auto x = a.channel_mode, y = b.channel_mode;
    if (!x || !y || *x > 10 || *y > 10) return {};
    if ((x == 0 && y == 1) || (x == 1 && y == 0)) return 1;
    const auto combined = channel_mask(*x) | channel_mask(*y);
    for (unsigned mode = 0; mode <= 10; ++mode)
        if (channel_mask(mode) == combined) return mode;
    return {};
}

// Part 2 Table 55 and pseudocode 26. Count input tracks separately
// from the A-JOC rows. A direct or adaptive element removes the virtual
// 5.X core of a static A-JOC group from the presentation.
struct ObjectPresentation {
    unsigned downmix{}, direct{}, lfe{}, channels{}, channel_lfe{};
    std::uint64_t rows{};
    bool fixed{true};

    void add(const Ac4Audio& a) noexcept {
        if (a.channel_mode) {
            // Modes 0–10 contribute tracks and output signals, but
            // have no channel core of their own (Part 2 Table 71).
            const bool low = *a.channel_mode <= 10 && (channel_mask(*a.channel_mode) & lfe_bit);
            channels += a.channel_count - low;
            channel_lfe += low;
            return;
        }
        lfe += a.lfe;
        fixed &= a.ajoc_static_downmix;
        if (a.ajoc) {
            downmix += a.ajoc_downmix_count - a.lfe;
            rows += a.object_count - a.lfe;
        } else {
            direct += a.object_count - a.lfe;
        }
    }

    std::optional<unsigned> core_mode() const noexcept {
        if (!fixed) return {};
        return lfe ? 4u : 3u;
    }
};

struct PresentationSelection {
    unsigned index{}; // Zero-based index in this frame's TOC.
    std::string_view error{};
};

// At most one explicit selector. Resolve the ID again on every frame
// because TOC order can change while a presentation keeps its ID.
[[nodiscard]] inline PresentationSelection select_presentation(const Ac4Inspection& info,
                                                              std::optional<unsigned> index,
                                                              std::optional<unsigned> id) noexcept {
    if (index) {
        if (*index >= info.programs.size()) return {.error = "unsupported AC-4 presentation index outside TOC"};
    } else if (id) {
        for (unsigned i = 0; i < info.programs.size(); ++i) {
            if (info.programs[i].id != id) continue;
            if (index) return {.error = "unsupported ambiguous AC-4 presentation ID in TOC"};
            index = i;
            // Part 1 membership IDs may repeat. The bitstream v2 TOC
            // parser already enforces Part 2 §6.3.2.2.4a uniqueness.
            if (info.frame.bitstream_version == 2) break;
        }
        if (!index) return {.error = "unsupported missing AC-4 presentation ID in TOC"};
    } else {
        if (info.programs.size() != 1)
            return {.error = "unsupported AC-4 presentation layout (requires one presentation or a selector)"};
        index = 0;
    }
    if (!info.programs[*index].enabled) return {.error = "unsupported disabled AC-4 TOC presentation"};
    return {*index};
}

} // namespace ooa::ac4
