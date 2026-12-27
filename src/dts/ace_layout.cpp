// SPDX-License-Identifier: Apache-2.0
#include "ace_layout.hpp"
#include "ace.hpp"
#include "uhd_layout.hpp"
#include "uhd_rem.hpp"
#include "uhd_static.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <utility>

namespace ooa::dts::ace {
namespace {
using namespace std::string_view_literals;
using enum SpeakerRole;

using uhd_layout_detail::Group;
using uhd_layout_detail::groups;

// Choose the header from its layout before checking the selected
// representation and the range of its gain code.
struct Header {
    SpeakerLayout layout;
    std::shared_ptr<const DtsUhdStaticMetadata> parameters;
    unsigned representation{}, gain{60};
    std::uint32_t activity_mask{};
    std::shared_ptr<const DtsUhdRem> rem;
    std::optional<unsigned> smoothing_code;

    SpeakerLayout commit(Format& fmt) {
        if (representation) throw "unsupported_ace_presentation"sv;
        // Front/rear pairs at 45 and 60 degrees share OOA speaker roles.
        if (!validate_layout(layout, LayoutPurpose::source_description))
            throw "unsupported_ace_speaker"sv;
        if (rem) {
            // §7.8.11.23 leaves the default lambda unspecified. Table 7-36
            // excludes LFE, so a zero-row matrix has no coefficients to smooth.
            if (fmt.full_band_channels() && !smoothing_code) throw "unsupported_ace_rendering_exception"sv;
            for (const auto& matrix : rem->matrices)
                if (!validate_layout(matrix.layout, LayoutPurpose::source_description))
                    throw "unsupported_ace_speaker"sv;
        }
        fmt.activity_mask = activity_mask;
        fmt.object_gain = uhd_gain(gain, "invalid_ace_object_gain"sv);
        fmt.rem = std::move(rem);
        fmt.smoothing_code = smoothing_code;
        fmt.static_metadata = std::move(parameters);
        return std::move(layout);
    }
};

constexpr unsigned explicit_mask_bits(unsigned index) {
    return index == 14 ? 16u : index == 15 ? 32u : 0u;
}

Header mask_layout(Bits bits, unsigned index, const Format& fmt) {
    const auto width = explicit_mask_bits(index);
    const auto mask = width ? bits.read(width) : uhd_presets[index];
    if (!uhd_layout_detail::valid_mask(mask)) throw "invalid_ace_channel_mask"sv;
    const bool rem = index >= 2 && bits.flag();
    Header header;
    header.activity_mask = mask;
    if (bits.flag() && bits.flag()) header.gain = bits.read(6);
    auto channels = uhd_layout_detail::expand(mask);
    // F.2.2 limits the complete mix to nine full-band channels and one LFE.
    if (channels.mono + 2 * channels.stereo > 9 || channels.low > 1) throw "invalid_ace_profile2_layout"sv;
    // Tables 7-28 and 9-17 count speakers and coded streams separately.
    // A left/right mask bit can be carried by two independent mono streams.
    if (channels.low != fmt.lfe || channels.layout.size() != fmt.channels() || channels.stereo < fmt.stereo)
        throw "invalid_ace_stream_layout"sv;
    // §§7.8.11.22–23. Object 256 updates once, at the first tick.
    // A complete REM and its smoothing parameter can make this header
    // as long as an alternative header with inline loudness.
    if (rem) {
        auto matrix = std::make_shared<DtsUhdRem>();
        // Table 7-36 carries the sharing flag only for a nonempty full-band mask.
        const auto rows = fmt.full_band_channels();
        read_rem(bits.cursor(), rows, rows != 0, *matrix, true);
        header.rem = std::move(matrix);
        if (bits.flag() && bits.flag()) header.smoothing_code = bits.read(5);
    }
    // §§4.3.3.2 and 6.3.7: the FTOC bounds this chunk. Unread bits
    // may carry reserved extensions as well as byte alignment.
    header.layout = std::move(channels.layout);
    return header;
}

Header presentation(Bits bits, const Format& fmt, bool loudness) {
    std::shared_ptr<const DtsUhdStaticMetadata> parameters;
    if (loudness) parameters = std::make_shared<const DtsUhdStaticMetadata>(read_full_mix_parameters(bits.cursor()));
    const auto representation = bits.read(3);
    // Table 7-23. Matrix and binaural forms also have a channel mask.
    // Parse it for disambiguation, without offering ordinary bed decoding.
    if (representation > 3) throw "unsupported_ace_presentation"sv;
    // Table 7-26: the binaural representation implies stereo.
    const auto index = representation == 3 ? 1u : bits.read(4);
    auto header = mask_layout(bits, index, fmt);
    header.parameters = std::move(parameters);
    header.representation = representation;
    return header;
}

// Composition fixes the slots for bass, independent mono streams and
// ordered stereo pairs. A mono hint consumes just one speaker of a pair.
ChannelOrder resolve(const Format& format, const SpeakerLayout& layout, std::span<const SpeakerRole> source) {
    const auto n = layout.size();
    if (!source.empty() && source.size() != n) throw "invalid_ace_source_order"sv;
    ChannelOrder order;
    order.coded_roles.resize(n);
    std::vector<std::size_t> slots(n, n);
    const auto hint = [&](std::size_t i) { return source.empty() ? custom : source[i]; };
    const auto assign = [&](std::size_t slot, SpeakerRole role) {
        if (hint(slot) != custom && hint(slot) != role) throw "invalid_ace_source_group"sv;
        const auto pos = std::ranges::find(layout, role, &Speaker::role);
        const auto index = static_cast<std::size_t>(pos - layout.begin());
        if (index == n || slots[index] != n) throw "invalid_ace_source_order"sv;
        slots[index] = slot;
        order.coded_roles[slot] = role;
    };

    if (format.lfe) {
        const auto bass = std::ranges::find_if(layout, [](const Speaker& s) { return s.role == lfe || s.role == lfe2; });
        assign(0, bass->role);
    }
    const auto stereo_begin = format.lfe + format.mono;
    unsigned open_mono = 0, open_pairs = 0;
    std::size_t mono_slot{}, pair_slot{};
    for (auto i = format.lfe; i < stereo_begin; ++i) {
        if (hint(i) == custom) {
            ++open_mono;
            mono_slot = i;
        } else assign(i, hint(i));
    }
    for (auto i = stereo_begin; i < n; i += 2) {
        const auto left = hint(i), right = hint(i + 1);
        if (left == custom && right == custom) {
            ++open_pairs;
            pair_slot = i;
            continue;
        }
        const auto group = left != custom ? std::ranges::find(groups, left, &Group::first)
                                          : std::ranges::find(groups, right, &Group::second);
        if (group == std::end(groups) || group->second == custom) throw "invalid_ace_source_group"sv;
        assign(i, group->first);
        assign(i + 1, group->second);
    }

    // The declared mask expands every pair left then right. Each open
    // stereo stream needs one intact pair. Extra pairs can split into
    // mono slots, whose order is unconstrained.
    unsigned intact = 0;
    std::size_t pair{}, single{};
    for (std::size_t i = 0; i < n; ++i) {
        if (slots[i] != n) continue;
        const auto group = std::ranges::find(groups, layout[i].role, &Group::first);
        if (group != std::end(groups) && group->second != custom && slots[i + 1] == n) {
            ++intact;
            pair = i++;
        } else single = i;
    }
    if (intact < open_pairs) throw "invalid_ace_source_group"sv;
    if (open_mono == 1) assign(mono_slot, layout[single].role);
    if (open_pairs == 1 && intact == 1) {
        assign(pair_slot, layout[pair].role);
        assign(pair_slot + 1, layout[pair + 1].role);
    }
    if (!source.empty() && std::ranges::find(slots, n) == slots.end())
        order.source_for_output = std::move(slots);
    return order;
}

bool matches(LayoutHint hint, const Format& format, const SpeakerLayout& layout) {
    if (hint.channel_mask && uhd_channel_mask(layout) != hint.channel_mask) return false;
    if (hint.source.empty()) return true;
    try {
        resolve(format, layout, hint.source);
        return true;
    } catch (std::string_view) {
        return false;
    }
}
} // namespace

SpeakerLayout read_layout(std::span<const std::uint8_t> metadata, Format& fmt, LayoutHint hint) {
    Bits bits(metadata);
    if (bits.read(8) != 1) throw "unsupported_ace_metadata_chunk"sv;
    if (bits.flag()) throw "invalid_ace_presentation_index"sv;
    // §7.5.2.1 omits the four scale flags. Table 7-5 also occurs on
    // the wire with four zero flags before the static metadata flag.
    if (bits.flag()) return presentation(bits, fmt, true).commit(fmt);
    if (bits.read(3)) throw "unsupported_ace_presentation"sv;
    auto longer = bits;
    const auto index = bits.read(4);
    if (!index) {
        // A zero prefix also encodes an ordinary long-form layout.
        // Only an updated mono gain can overlap its high mask indices.
        auto suffix = bits;
        const auto extended = suffix.read(4);
        // Presets 8..13 require multiple channels. A complete explicit
        // mask takes precedence over the overlapping short gain, including
        // for a single off-centre speaker. Keep its validation mandatory.
        const auto mask_bits = explicit_mask_bits(extended);
        if (fmt.mono == 1 && fmt.channels() == 1 && extended >= 8 && (!mask_bits || suffix.left() < mask_bits))
            return mask_layout(bits, 0, fmt).commit(fmt);
        return mask_layout(suffix, extended, fmt).commit(fmt);
    }
    // With four scale flags, indices 1 and 2 instead signal a matrix
    // representation. Index 3 would imply stereo rather than the short
    // form's 5.1. Types 4..7 fall outside the Profile 2 channel masks.
    // A longer header with loudness needs at least 19 bits.
    if ((index >= 3 && index < 8) || (index >= 8 && longer.left() < 19))
        return mask_layout(bits, index, fmt).commit(fmt);
    const bool loudness = longer.flag();
    Header compact;
    try {
        compact = mask_layout(bits, index, fmt);
    } catch (std::string_view) {
        if (!loudness) throw;
        return presentation(longer, fmt, true).commit(fmt);
    }
    Header extended;
    try {
        extended = presentation(longer, fmt, loudness);
    } catch (std::string_view) {
        return compact.commit(fmt);
    }
    const bool use_short = matches(hint, fmt, compact.layout);
    if (use_short == matches(hint, fmt, extended.layout)) throw "unsupported_ace_metadata_prefix"sv;
    if (use_short) return compact.commit(fmt);
    return extended.commit(fmt);
}

bool Format::compatible_grouping(const Format& previous, LayoutHint hint) const {
    if (lfe != previous.lfe || channels() != previous.channels()) return false;
    if (mono == previous.mono) return true;
    // §3.1 fixes composition within one streamset. Table 9-15 lets a new
    // ID signal its own grouping. Resolve both independently: a stereo
    // pair's implicit order cannot identify two new mono streams.
    if (streamset_id == previous.streamset_id || activity_mask != previous.activity_mask) return false;
    const auto layout = uhd_layout_detail::expand(activity_mask).layout;
    try {
        const auto before = resolve(previous, layout, hint.source).source_for_output;
        const auto after = resolve(*this, layout, hint.source).source_for_output;
        // Calibration requires feasible assignments for both groups.
        // Playback additionally needs one complete, identical assignment.
        return hint.calibration || (!before.empty() && before == after);
    } catch (std::string_view) {
        return false;
    }
}

ChannelOrder channel_order(const Packet& sync, std::span<const SpeakerRole> roles) {
    return resolve(sync.format, sync.layout, roles);
}
} // namespace ooa::dts::ace
