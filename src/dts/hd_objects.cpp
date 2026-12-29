// SPDX-License-Identifier: Apache-2.0
#include "hd_objects.hpp"
#include "hd_fold.hpp"
#include "spatial_codes.hpp"
#include "crc.hpp"
#include "xll.hpp"

#include <algorithm>
#include <iterator>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using xll::Bytes;

void align(xll::Fields& f) {
    if (f.read((8 - f.bits.position() % 8) % 8)) throw "invalid_dts_hd_object_alignment"sv;
}

// One unit-gain, unit-radius point. Shared by individual sources and
// the three components carried inside one D0 declaration.
void coordinates(xll::Fields& f, HdPoint& point) {
    if (f.read(2) || f.read(6) != 61 || f.read(6) != 63)
        throw "unsupported_dts_hd_point_parameters"sv;
    point.azimuth = f.read(8);
    point.elevation = f.read(7);
    if (point.azimuth > 239 || point.elevation > 120 || f.read(1))
        throw "unsupported_dts_hd_point_position"sv;
}

void components(xll::Fields& f, HdObjects& out) {
    // The two 20-bit fields have no verified general interpretation.
    if (f.read(3) != 5 || f.read(20) != 0x81000 || f.read(20) != 0x00940 ||
        f.read(4) != 3 || f.read(7) != 32 || f.read(2) != 3)
        throw "unsupported_dts_hd_components"sv;
    out.fold = DtsHdFold::components;
    constexpr std::array front{120u, 100u, 140u}; // Reference order C, L, R.
    out.count = front.size();
    unsigned seen{};
    for (unsigned i = 0; i < out.count; ++i) {
        auto& point = out.points[i];
        coordinates(f, point);
        const auto column = std::find(front.begin(), front.end(), point.azimuth) - front.begin();
        if (point.elevation != 60 || column == std::ssize(front) || (seen & (1u << column)) ||
            f.read(2) != (i + 1 == out.count ? 0u : 3u))
            throw "unsupported_dts_hd_component_position"sv;
        seen |= 1u << column;
        point.gains[column] = 1;
    }
}

void point_data(xll::Fields& f, HdObjects& out, unsigned index) {
    auto& point = out.points[index];
    const bool positional = out.positional(index);
    const auto flags = f.read(positional ? 4 : 3);
    // In the extended D4 form the leading flag introduces a four-bit
    // qualifier on coded rows. Mode 0 has no corresponding qualifier.
    if ((flags & ~4u) != unsigned(positional) ||
        ((flags & 4) && (!out.independent_modes() || (!positional && f.read(4) != 10))))
        throw "unsupported_dts_hd_point_options"sv;
    const auto options = f.read(7);
    if ((options != 32 && !(options == 36 && (positional || out.independent_modes()))) || f.read(2) != 3)
        throw "unsupported_dts_hd_point_parameters"sv;
    coordinates(f, point);
    if (positional) {
        point.direct = options == 36;
        point.gains = position_fold(azimuth_degrees(point.azimuth), elevation_degrees(point.elevation),
                                    point.direct);
        return;
    }

    const auto rows = f.read(2);
    if (rows == 0 && out.independent_modes()) return;
    if (rows != 2) throw "unsupported_dts_hd_reference_rows"sv;
    const auto mask = f.read(out.bed_channels);
    for (unsigned column = 0; column < out.bed_channels; ++column) {
        if (!(mask & (1u << column))) continue;
        const auto code = f.read(6);
        if (!code || code > 61) throw "unsupported_dts_mode1_fold_gain"sv;
        point.fold_codes[column] = code;
        point.gains[column] = gain_q15(code - 1) / 32768.;
    }
}

// Dynamic positions and auxiliary fields follow declaration order. The
// indices select waveforms and key coefficient history across reordering.
void individual_points(xll::Fields& f, HdObjects& out) {
    out.count = out.declarations;
    std::array<unsigned, HdObjects::max_points> indices{};
    auto order = std::span(indices).first(out.count);
    unsigned seen{};
    for (unsigned i = 0; i < out.count; ++i) {
        const auto active = f.read(1), group = f.read(2), index = f.read(3), mode = f.read(2);
        if (!active || group != (out.has_heights() ? 3u : 1u) ||
            index >= out.count || (seen & (1u << index)) || (!out.independent_modes() && index != i))
            throw "unsupported_dts_hd_object_index"sv;
        if (mode > 1 || (!mode && out.count != 2 && !out.independent_modes()) || f.read(10))
            throw "unsupported_dts_hd_object_mode"sv;
        order[i] = index;
        seen |= 1u << index;
        if (mode == 0) out.position_mask |= 1u << index;
    }
    out.fold = !out.position_mask ? DtsHdFold::explicit_rows :
               out.position_mask == seen ? DtsHdFold::position : DtsHdFold::mixed;
    if (out.fold == DtsHdFold::mixed && !out.independent_modes()) throw "unsupported_dts_hd_object_mode"sv;
    for (const auto index : order) point_data(f, out, index);
    if (!f.read(1)) return;
    if (!out.mode1_v1() && !out.independent_modes()) throw "unsupported_dts_hd_object_auxiliary"sv;
    for (const auto index : order) {
        auto& point = out.points[index];
        point.auxiliary = f.read(1);
        if (point.auxiliary && (f.read(2) || f.read(5) != 8 || f.read(8) != 128 ||
                                f.read(2) != 3 || f.read(6) != 61))
            throw "unsupported_dts_hd_object_auxiliary"sv;
    }
}

void height_map(xll::Fields& f, HdObjects& out) {
    // Type 3 announces the four overhead signals. Only the observed 7.1.4
    // mapping has a known inverse, with a unit coefficient on each top.
    if (f.read(8) != 3 || f.read(9) || f.read(4) != 1 || f.read(4) != 1 || f.read(6) ||
        f.read(1) != 1 || f.read(6) != 61 || f.read(1) || f.read(3) != 3 || f.read(16) != 0x886b ||
        f.read(5) != 2 || f.read(6) || f.read(2) != 2 || f.read(12) != 0x3fa)
        throw "unsupported_dts_hd_height_layout"sv;
    constexpr unsigned pairs[]{0x012, 0x024, 0x440, 0x880};
    for (unsigned i = 0; i < out.height_codes.size(); ++i) {
        if (f.read(12) != pairs[i]) throw "unsupported_dts_hd_height_map"sv;
        const auto code = f.read(6);
        if ((code != 55 && code != 61) || f.read(6) != 61)
            throw "unsupported_dts_hd_height_gain"sv;
        out.height_codes[i] = code;
    }
}

Bytes metadata(Bytes tail, HdObjects& out) {
    xll::Fields f{BitReader(tail)};
    f.read(28); // Type and profile flags checked by hd_object_prefix.
    out.declarations = f.read(4) + 1;
    if (f.read(4) != 3 || f.read(5)) throw "unsupported_dts_hd_object_layout"sv;
    const auto width = 4 * (1 + f.read(3));
    const auto mask = f.read(width);
    if (width == 4 && mask == 0xf && out.declarations == 1)
        out.bed_channels = 6;
    else if (width == 12 && mask == 0x84b &&
             (out.declarations == 1 || out.declarations == 2 || out.declarations == 4 || out.declarations == 5))
        out.bed_channels = 8;
    else throw "unsupported_dts_hd_reference_layout"sv;

    const auto extra = f.read(8);
    if (extra == 4 && out.has_heights() && out.declarations == 1) components(f, out);
    else if (!extra) individual_points(f, out);
    else throw "unsupported_dts_hd_reference_flags"sv;
    align(f);
    if (out.has_heights()) {
        height_map(f, out);
        align(f);
    }
    f.read(16);
    const auto end = f.bits.position() / 8;
    if (!valid_crc(tail.first(end))) throw "dts_hd_object_metadata_crc"sv;
    return tail.subspan(end);
}

void padding(Bytes bytes) {
    if (bytes.size() > 3 || std::any_of(bytes.begin(), bytes.end(), [](auto b) { return b != 0; }))
        throw "invalid_dts_hd_object_padding"sv;
}

// Each group has an independent common header, set and NAVI. Its declared
// byte count starts at the private sync immediately after the group mask.
Bytes layer(Bytes data, unsigned mask, unsigned channels, auto& output) {
    xll::Fields prefix{BitReader(data)};
    if (prefix.read(8) != mask || prefix.read(32) != 0x34388c4f)
        throw "unsupported_dts_hd_object_layer"sv;
    data = data.subspan(1);
    prefix.read(4);
    const auto header = prefix.read(8) + 1;
    if (header <= 6 || header > data.size()) throw "invalid_dts_hd_object_header_size"sv;
    if (!valid_crc(data.subspan(4, header - 4))) throw "dts_hd_object_header_crc"sv;
    xll::Fields fields{BitReader(data.subspan(4, header - 6))};
    DtsXllFrame frame;
    xll::read_common(fields, frame);
    if (frame.version != 1 || frame.channel_sets != 1 || frame.samples_per_segment < 2 ||
        frame.samples_per_segment > 256 || frame.samples_per_segment * frame.segments != 512)
        throw "unsupported_dts_hd_object_layer_geometry"sv;
    fields.finish("invalid_dts_hd_object_header_padding");
    if (frame.byte_count < header || frame.byte_count > data.size() || frame.byte_count % 4)
        throw "invalid_dts_hd_object_layer_size"sv;

    const auto size = static_cast<std::size_t>(frame.byte_count);
    const auto decoded = xll::decode_extension(data.subspan(header, size - header), frame,
                                               xll::Carrier::hd_objects, std::span(output.pcm).first(channels));
    padding(decoded.trailer);
    output.bits = decoded.bits;
    output.segments = frame.segments;
    return data.subspan(size);
}
} // namespace

HdObjects decode_hd_objects(const DtsXllFrame& frame, xll::Bytes exss) noexcept try {
    if (!hd_object_prefix(frame) ||
        std::uint64_t{frame.samples_per_segment} * frame.segments != 512)
        return {"unsupported_dts_hd_object_frame"};
    if (frame.aligned_tail_offset > exss.size() ||
        frame.aligned_tail_bytes > exss.size() - frame.aligned_tail_offset || frame.aligned_tail_bytes % 4)
        return {"invalid_dts_hd_object_size"};

    HdObjects result;
    auto data = metadata(exss.subspan(frame.aligned_tail_offset, frame.aligned_tail_bytes), result);
    try {
        // Table 8-7 replacement sets and arbitrary set boundaries can
        // carry the same reference. Only active speaker bits name columns.
        if (frame.direct_speaker_mask != (result.has_heights() ? 0x7a7u : 0x03fu))
            throw "unsupported_dts_hd_reference_speakers"sv;
        data = layer(data, result.has_heights() ? 3 : 1, result.count, result.objects);
        if (result.has_heights()) data = layer(data, 2, 4, result.heights);
        padding(data);
    } catch (std::string_view error) {
        // Inspection can retain the CRC-verified carrier identity, but no
        // partially decoded signals or object bindings.
        return {.error = error, .bed_channels = result.bed_channels,
                .declarations = result.declarations, .fold = result.fold};
    }
    return result;
} catch (std::string_view error) {
    return {error};
}

} // namespace ooa::dts
