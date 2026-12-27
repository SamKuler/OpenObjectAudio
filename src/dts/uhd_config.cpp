// SPDX-License-Identifier: Apache-2.0
#include "uhd_config.hpp"
#include "uhd_layout.hpp"
#include "speaker_masks.hpp"

#include <ooa/bit_reader.hpp>

#include <algorithm>
#include <bit>
#include <initializer_list>

namespace ooa::dts {
namespace {

using Bytes = std::span<const std::uint8_t>;

struct Box {
    std::string_view type;
    std::size_t header, size;
};

// ISO/IEC 14496-12 §4.2. All boxes here are nested, so an extent to EOF
// (size zero) cannot establish a child boundary.
std::optional<Box> child(Bytes bytes) noexcept {
    BitReader bits(bytes);
    std::uint64_t size;
    if (!bits.read(32, size) || !bits.skip(32) || (size == 1 && !bits.read(64, size)))
        return {};
    const std::string_view type(reinterpret_cast<const char*>(bytes.data() + 4), 4);
    const auto header = bits.position() / 8 + (type == "uuid" ? 16 : 0);
    if (size < header || size > bytes.size()) return {};
    return Box{type, header, static_cast<std::size_t>(size)};
}

UhdConfigResult fail(std::string_view error, std::size_t offset) noexcept {
    return {.error = error, .offset = offset};
}

// TS 103 491 Table B-5 assigns one bit per speaker. In Table 7-28
// symmetric pairs share a bit, and the high and top pairs at 45 and
// 60 degrees respectively share OOA roles.
std::uint32_t speaker_bit(const Speaker& speaker) noexcept {
    using enum SpeakerRole;
    const auto high = [&](std::uint32_t top) -> std::uint32_t {
        if (!speaker.position) return 0;
        if (speaker.position->elevation == 60) return top;
        if (speaker.position->elevation == 45) return hd_speaker(speaker.role).bit;
        return 0;
    };
    switch (speaker.role) {
    case bottom_front_centre: return 0x02000000;
    case bottom_front_left:   return 0x04000000;
    case bottom_front_right:  return 0x08000000;
    case top_front_left:      return high(0x10000000);
    case top_front_right:     return high(0x20000000);
    case top_rear_left:       return high(0x40000000);
    case top_rear_right:      return high(0x80000000);
    default:                  return hd_speaker(speaker.role).bit;
    }
}

} // namespace

std::uint32_t uhd_channel_mask(std::span<const Speaker> layout) noexcept {
    if (!validate_layout(layout, LayoutPurpose::source_description)) return 0;
    std::uint32_t mask = 0;
    for (const auto& speaker : layout) {
        const auto bit = speaker_bit(speaker);
        if (!bit) return 0;
        mask |= bit;
    }
    return mask;
}

UhdConfigResult parse_uhd_config(std::string_view fourcc, Bytes entry) noexcept {
    if (fourcc != "dtsx" && fourcc != "dtsy")
        return fail("unsupported_dts_uhd_sample_entry", 0);
    if (entry.size() < 28) return fail("invalid_dts_uhd_sample_entry", entry.size());
    const auto field = [&](std::size_t i) { return unsigned{entry[i]} << 8 | entry[i + 1]; };
    if (field(8)) return fail("unsupported_dts_uhd_sample_entry_version", 8);
    for (const auto at : {0u, 2u, 4u, 10u, 12u, 14u, 20u, 22u})
        if (field(at)) return fail("invalid_dts_uhd_sample_entry_reserved", at);

    UhdConfig config;
    config.data_reference_index = field(6);
    config.waveforms = field(16);
    if (!config.data_reference_index) return fail("invalid_dts_uhd_data_reference", 6);
    if (!config.waveforms) return fail("invalid_dts_uhd_waveforms", 16);
    if (field(18) != 16) return fail("invalid_dts_uhd_sample_size", 18);

    Bytes udts;
    std::size_t base = 0;
    for (std::size_t at = 28; at < entry.size();) {
        const auto box = child(entry.subspan(at));
        if (!box) return fail("invalid_dts_uhd_child_box", at);
        if (box->type == "udts") {
            if (base) return fail("invalid_dts_uhd_duplicate_udts", at);
            base = at + box->header;
            udts = entry.subspan(base, box->size - box->header);
        }
        at += box->size;
    }
    if (!base) return fail("invalid_dts_uhd_missing_udts", entry.size());

    // ETSI TS 103 491 V1.2.1 Tables B-2 to B-8.
    BitReader bits(udts);
    std::uint64_t profile, duration, payload, count, mask, clock, shift, representation, stream, expansion;
    if (!bits.read(6, profile) || !bits.read(2, duration) || !bits.read(3, payload) ||
        !bits.read(5, count) || !bits.read(32, mask) || !bits.read(1, clock) ||
        !bits.read(2, shift) || !bits.read(3, representation) || !bits.read(3, stream) ||
        !bits.read(1, expansion))
        return fail("invalid_dts_uhd_udts", base + udts.size());
    if ((fourcc == "dtsx") != (profile == 0)) return fail("invalid_dts_uhd_profile", base);
    // MP4RA also assigns dtsy to profiles above 3.
    if (profile > 1) return fail("unsupported_dts_uhd_profile", base);
    if (payload == 7) return fail("invalid_dts_uhd_max_payload", base + 1);
    config.profile = static_cast<unsigned>(profile + 2);
    config.frame_ticks = 512u << duration;
    config.max_payload = 2048u << payload;
    config.presentations = static_cast<unsigned>(count + 1);
    config.channel_mask = static_cast<unsigned>(mask);
    config.clock_rate = clock ? 48000 : 44100;
    config.sample_rate = config.clock_rate << shift;
    config.representation = static_cast<unsigned>(representation);
    config.stream_index = static_cast<unsigned>(stream);
    if (field(24) != config.clock_rate || field(26)) return fail("invalid_dts_uhd_sample_rate", 24);
    if ((representation < 3 && !mask) || (representation == 3 && mask != 6) ||
        (representation > 3 && mask))
        return fail("invalid_dts_uhd_channel_mask", base + 2);
    // B.2.2.2 counts all coded waveforms. Profile 3 beds can share signals
    // or leave some inactive, so check the default mask and waveform count
    // independently against the decoded access unit.
    if (mask && (config.profile == 2 || (representation != 0 && config.presentations == 1)) &&
        std::popcount(mask) != static_cast<int>(config.waveforms))
        return fail("invalid_dts_uhd_waveforms", 16);

    std::uint64_t tags;
    if (!bits.read(config.presentations, tags) || !bits.align_to_byte())
        return fail("invalid_dts_uhd_tag_flags", base + udts.size());
    if (config.profile == 2) {
        // F.2.2 specifies one presentation. F.2.3 lists code 1, which
        // B.2.2.3.2 maps to two. Preserve the signalled count in either case.
        if (duration != 1) return fail("invalid_dts_uhd_profile2_duration", base);
        if (payload || count > 1) return fail("invalid_dts_uhd_profile2_header", base + 1);
        if (!valid_ace_channel_mask(config.channel_mask))
            return fail("invalid_dts_uhd_profile2_layout", base + 2);
        if (!clock || shift || stream) return fail("invalid_dts_uhd_profile2_stream", base + 6);
        if (tags) return fail("invalid_dts_uhd_profile2_tags", base + 7);
    }

    std::size_t at = bits.position() / 8;
    for (unsigned i = 0; i < config.presentations; ++i) {
        if (!(tags & (1ULL << (config.presentations - 1 - i)))) continue;
        auto& tag = config.presentation_tags[i].emplace();
        if (tag.size() > udts.size() - at) return fail("invalid_dts_uhd_tag", base + at);
        std::copy_n(udts.data() + at, tag.size(), tag.begin());
        at += tag.size();
    }
    // B.2.2.3.3 permits unknown private boxes filling the rest of udts.
    if ((expansion != 0) != (at < udts.size()))
        return fail("invalid_dts_uhd_expansion", base + at);
    while (at < udts.size()) {
        const auto box = child(udts.subspan(at));
        if (!box) return fail("invalid_dts_uhd_expansion_box", base + at);
        at += box->size;
    }
    return {config};
}

} // namespace ooa::dts
