// SPDX-License-Identifier: Apache-2.0
#include <ooa/bit_reader.hpp>
#include <ooa/dts_hd.hpp>
#include <ooa/dts_probe.hpp>
#include "crc.hpp"
#include "hd_layout.hpp"
#include "xll.hpp"

#include <bit>

namespace ooa {
namespace {
using Bytes = std::span<const std::uint8_t>;
using Kind = DtsHdComponentKind;
struct Failure { std::string_view reason; };

unsigned bit_count(unsigned mask) {
    return static_cast<unsigned>(std::popcount(mask));
}

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw Failure{"short_dts_hd_header"};
        return static_cast<unsigned>(value);
    }

    void skip(unsigned width) {
        if (!bits.skip(width)) throw Failure{"short_dts_hd_header"};
    }

    // The descriptor size includes its own nine bits and starts at an arbitrary bit.
    Fields descriptor() {
        const unsigned length = (read(9) + 1) * 8;
        Fields child = *this;
        if (length < 12 || !child.bits.limit(length - 9)) throw Failure{"exss_descriptor_size"};
        skip(length - 9);
        return child;
    }
};

// Tables 6-3, 6-12, 6-13 and 6-21. The channel sets follow the protected header.
void check_channel_sets(Fields& fields, Kind kind, std::size_t data_bytes) {
    unsigned mask_bits{};
    fields.skip(6); // Header size.
    if (kind == Kind::xxch) {
        fields.skip(1);
        mask_bits = fields.read(5) + 1;
    } else if (kind == Kind::x96) {
        fields.skip(5);
    }
    const unsigned sets = fields.read(2) + 1;
    std::size_t total{};
    for (unsigned i = 0; i < sets; ++i)
        total += fields.read(kind == Kind::x96 ? 12 : 14) + 1;
    if (total > data_bytes) throw Failure{"exss_channel_set_size"};
    if (kind == Kind::xxch) {
        fields.skip(mask_bits);
    } else if (kind == Kind::x96) {
        fields.skip(3 * sets);
    } else {
        fields.skip(1);
        for (unsigned i = 0; i < sets; ++i) {
            const unsigned channels = fields.read(3) + 1;
            fields.skip(channels * (fields.read(2) + 5));
        }
    }
}

// TS 102 114 Tables 8-4 and 8-8. Retain the one-to-one interpretation
// for the decoder, which owns the static ExSS mapping across packets.
// Other mappings still permit NAVI and payload inspection.
struct XllSpeakerMap {
    unsigned groups{}, selected{};
    std::array<unsigned, 4> speakers{};
    dts::xll::MappingPrefix previous{};
    bool complete{true};

    void add(BitReader& bits, unsigned channels, const DtsXllFrame& frame, Bytes following,
             unsigned group, bool active) {
        // Table 8-7 and §8.6.2.1. A replacement is local to this XLL
        // frame. It never changes which ExSS assets enter the mixer.
        if (group) {
            groups |= 1u << group;
            if (active) {
                if (selected & (1u << group)) throw Failure{"exss_xll_replacement_conflict"};
                selected |= 1u << group;
            }
        }
        if (!complete) return;
        const auto mapping = dts::xll::read_mapping(bits, channels, previous, frame, following);
        if (!mapping) {
            complete = false;
            return;
        }
        if (group) {
            // The fixed-source rule in §§8.6.2.3–4 applies to supplementary
            // folds. Version-owned compatibility folds stay parallel and
            // limited to selected targets.
            if (mapping->matrix && !mapping->primary &&
                (mapping->hierarchical || mapping->matrix->columns.inactive.any())) complete = false;
            auto& roles = speakers[group];
            if (roles && roles != mapping->speakers) complete = false;
            roles = mapping->speakers;
        }
        previous.add(*mapping, channels, active);
    }
};

// Tables 8-1, 8-4 and Figure 8-4. Only the first indicated sync is inspected.
// The ExSS size bounds our view even when a later frame completes this XLL frame.
void read_xll(Fields& header, const DtsHdComponent& component, Bytes data, DtsXllFrame& xll,
              bool speaker_feeds) {
    dts::xll::read_common(header, xll);
    if (xll.version != 1) return;
    if (xll.byte_count <= component.header_bytes) throw Failure{"exss_xll_frame_size"};
    if (xll.samples_per_segment > 512) throw Failure{"xll_segment_samples"};
    if (xll.byte_count > data.size()) return;

    data = data.first(static_cast<std::size_t>(xll.byte_count));
    auto offset = component.header_bytes;
    // Table 8-4. For non-speaker assets the bit after replacement
    // signalling selects internal coefficients, not a primary set.
    XllSpeakerMap mapping{.complete = speaker_feeds};
    unsigned band_sets{};
    bool known = true, selected_residual = false;
    for (unsigned i = 0; i < xll.channel_sets; ++i) {
        auto set = data.subspan(offset);
        Fields prefix{BitReader(set)};
        const auto size = prefix.read(10) + 1;
        if (size < 7 || size > set.size()) throw Failure{"xll_channel_set_size"};
        set = set.first(size);
        if (!dts::valid_crc(set)) throw Failure{"xll_channel_set_crc"};
        Fields fields{BitReader(set.first(size - 2))};
        fields.skip(10);
        const auto channels = fields.read(4) + 1;
        const auto residual = fields.read(channels) != (1U << channels) - 1;
        fields.skip(5 + 5);
        const auto rate = dts_hd_sample_rates[fields.read(4)];
        // §8.3.1 defines the encoded count per band of the first channel set.
        if (i == 0 && rate <= 48000 && xll.samples_per_segment > 256)
            throw Failure{"xll_segment_samples"};
        fields.skip(2); // Sampling-frequency modifier.
        const auto group = fields.read(2);
        const bool active = !group || fields.read(1);
        xll.has_core_residual |= residual;
        if (!active) xll.inactive_sets |= static_cast<std::uint16_t>(1u << i);
        else selected_residual |= residual;
        mapping.add(fields.bits, channels, xll, data.subspan(offset + size), group, active);
        // Table 8-4 places the extra-band flag after either mapping
        // branch. Without speaker feeds we can locate it when the
        // channel set leaves all mapping to the ExSS matrix.
        if (rate > 96000 && (speaker_feeds ? !mapping.complete : fields.read(1) != 0)) known = false;
        if (known) {
            const auto count = dts::xll::read_band_count(fields.bits, rate);
            if (!count) throw Failure{"short_dts_xll_band_header"};
            band_sets += count;
            if (i == 0) {
                xll.bands = count;
                xll.band_rate = rate / count;
            } else if (xll.bands != count || xll.band_rate != rate / count) {
                xll.bands = xll.band_rate = 0;
            }
        }
        offset += size;
    }
    // The direct replacement profile has one selected version per group.
    if (mapping.complete && mapping.groups == mapping.selected) {
        xll.direct_speaker_mask = mapping.previous.speakers;
        xll.has_core_residual = selected_residual;
    }
    if (!known) {
        xll.bands = xll.band_rate = 0;
        return;
    }

    const auto entries = xll.segments * band_sets;
    const auto bits = entries * xll.segment_size_bits;
    const auto size = (bits + 7) / 8 + 2;
    if (size > data.size() - offset) throw Failure{"xll_navi_size"};
    const auto navi = data.subspan(offset, size);
    if (!dts::valid_crc(navi)) throw Failure{"xll_navi_crc"};
    Fields index{BitReader(navi.first(size - 2))};
    const auto start = component.byte_offset + component.sync_offset;
    xll.navi_offset = start + offset;
    xll.navi_bytes = size;
    offset += size;
    for (unsigned i = 0; i < entries; ++i) {
        const auto count = std::uint64_t{index.read(xll.segment_size_bits)} + 1;
        if (count > data.size() - offset) throw Failure{"xll_band_size"};
        offset += static_cast<std::size_t>(count);
    }
    if (index.read((8 - bits % 8) % 8)) throw Failure{"xll_navi_padding"};
    xll.tail_offset = start + offset;
    xll.tail_bytes = data.size() - offset;
    const auto padding = (4 - offset % 4) % 4;
    if (xll.tail_bytes < padding) return;
    Fields tail{BitReader(data.subspan(offset))};
    if (tail.read(static_cast<unsigned>(padding * 8))) return;
    xll.aligned_tail_offset = xll.tail_offset + padding;
    xll.aligned_tail_bytes = xll.tail_bytes - padding;
    if (xll.aligned_tail_bytes >= 4) xll.aligned_tail_word = tail.read(32);
}

void check_sync(DtsHdComponent& component, Bytes data, unsigned expected, DtsXllFrame& frame,
                bool speaker_feeds) {
    if (component.sync_offset > data.size()) throw Failure{"exss_sync_offset"};
    data = data.subspan(component.sync_offset);
    Fields fields{BitReader(data)};
    if (fields.read(32) != expected) throw Failure{"exss_component_sync"};
    if (component.kind == Kind::core) return;
    const bool xll = component.kind == Kind::xll;
    if (xll) {
        // An XLL frame may straddle ExSS frames in the smoothing buffer.
        if (data.size() < 6) return;
        fields.skip(4); // Version.
    }
    const auto size = fields.read(xll ? 8 : 6) + 1;
    if (xll && size > data.size()) return;
    if (size < 7 || size > data.size()) throw Failure{"exss_component_header_size"};
    if (!dts::valid_crc(data.subspan(4, size - 4))) throw Failure{"exss_component_crc"};
    Fields header{BitReader(data.subspan(4, size - 6))};
    component.header_bytes = size;
    if (xll) read_xll(header, component, data, frame, speaker_feeds);
    else check_channel_sets(header, component.kind, data.size() - size);
}

// Tables 7-1, 7-7 and 7-15. Low mask bits describe the separate core substream.
constexpr unsigned lbr_sync = 0x0a801921;
constexpr struct { Kind kind; unsigned sync, width; } navigation[] = {
    {Kind::core, 0x02b09261, 14}, {Kind::xbr, 0x655e315e, 14},
    {Kind::xxch, 0x47004a03, 14}, {Kind::x96, 0x1d95f262, 12},
    {Kind::lbr, lbr_sync, 14}, {Kind::xll, 0x41a29547, 0}
};

void read_navigation(Fields& fields, unsigned size_bits, DtsHdAsset& asset) {
    asset.coding_mode = fields.read(2);
    switch (asset.coding_mode) {
    case 0: asset.component_mask = fields.read(12); break;
    case 1: asset.component_mask = static_cast<unsigned>(Kind::xll); break;
    case 2: asset.component_mask = static_cast<unsigned>(Kind::lbr); break;
    case 3: // Reserved auxiliary codec. Keep the asset opaque.
        if (fields.read(14) + 1 > asset.byte_count) throw Failure{"exss_aux_size"};
        fields.skip(8);
        if (fields.read(1)) fields.skip(3);
        return;
    }

    auto offset = asset.byte_offset;
    for (const auto& nav : navigation) {
        if (!(asset.component_mask & static_cast<unsigned>(nav.kind))) continue;
        auto& component = asset.components[asset.component_count++];
        component.kind = nav.kind;
        component.byte_offset = offset;
        component.byte_count = fields.read(nav.width ? nav.width : size_bits) + 1;
        offset += component.byte_count;
        if (offset > asset.byte_offset + asset.byte_count) throw Failure{"exss_component_size"};
        if (nav.kind == Kind::xll) {
            component.sync_present = fields.read(1);
            if (component.sync_present) {
                asset.xll_buffer_bytes = fields.read(4) * 16384u;
                asset.xll_delay_frames = fields.read(fields.read(5) + 1);
                component.sync_offset = fields.read(size_bits);
            }
        } else if (nav.kind == Kind::core || nav.kind == Kind::lbr) {
            component.sync_present = fields.read(1);
            if (component.sync_present) {
                const auto distance = fields.read(2);
                if (nav.kind == Kind::core) component.sync_distance = 1u << distance;
            }
        } else {
            component.sync_present = true;
        }
    }
    fields.skip(16 * bit_count(asset.component_mask & 0xc00U));
    if (asset.component_mask & static_cast<unsigned>(Kind::xll)) asset.xll_stream_id = fields.read(3);
}

void read_static(Fields& fields, DtsHdFrame& frame) {
    constexpr unsigned clocks[]{32000, 44100, 48000, 0};
    frame.reference_clock = clocks[fields.read(2)];
    if (!frame.reference_clock) throw Failure{"exss_reference_clock"};
    frame.duration_samples = (fields.read(3) + 1) * 512;
    if (fields.read(1)) {
        const auto high = fields.read(32);
        frame.timecode = (std::uint64_t{high} << 4) | fields.read(4);
    }
    frame.presentation_count = fields.read(3) + 1;
    frame.asset_count = fields.read(3) + 1;
    auto presentations = std::span(frame.presentations).first(frame.presentation_count);
    for (auto& p : presentations) p.substream_mask = fields.read(frame.index + 1);
    for (auto& p : presentations)
        for (unsigned i = 0; i <= frame.index; ++i)
            if (p.substream_mask & (1U << i)) p.asset_masks[i] = fields.read(8);
    if (fields.read(1)) {
        fields.skip(2);
        const unsigned width = (fields.read(2) + 1) * 4;
        frame.mix_count = fields.read(2) + 1;
        for (unsigned i = 0; i < frame.mix_count; ++i) frame.mix_groups[i] = fields.read(width);
    }
}

// Table 7-5. Remapping sizes depend on the speaker groups, not the channel count.
void read_mapping(Fields& fields, DtsHdAsset& asset, bool& stereo, bool& six) {
    if (fields.read(1)) fields.skip(4);
    if (fields.read(1)) fields.skip(24);
    if (fields.read(1)) fields.skip((fields.read(10) + 1) * 8);
    asset.pcm_bits = fields.read(5) + 1;
    asset.sample_rate = dts_hd_sample_rates[fields.read(4)];
    asset.channels = fields.read(8) + 1;
    asset.one_to_one = fields.read(1);
    if (!asset.one_to_one) {
        asset.representation_type = fields.read(3);
        return;
    }
    stereo = asset.channels > 2 && fields.read(1);
    six = asset.channels > 6 && fields.read(1);
    unsigned width{};
    if (fields.read(1)) {
        width = (fields.read(2) + 1) * 4;
        asset.channel_mask = fields.read(width);
        // A one-to-one asset has at least one feed. Reserve zero for an
        // omitted mask so a declared empty layout cannot be inferred.
        if (!asset.channel_mask) throw Failure{"exss_empty_speaker_mask"};
    }
    const unsigned sets = fields.read(3);
    if (sets && !width) throw Failure{"exss_missing_remap_mask"};
    std::array<unsigned, 7> outputs{};
    for (unsigned i = 0; i < sets; ++i) outputs[i] = dts::exss_speaker_count(fields.read(width));
    for (unsigned i = 0; i < sets; ++i) {
        const unsigned inputs = fields.read(5) + 1;
        for (unsigned n = 0; n < outputs[i]; ++n)
            fields.skip(5 * bit_count(fields.read(inputs)));
    }
}

void read_scales(Fields& fields, const DtsHdFrame& frame, DtsHdMix& mix) {
    mix.per_channel = fields.read(1);
    for (unsigned i = 0; i < frame.mix_count; ++i) {
        mix.scale_bits[i] = static_cast<unsigned>(fields.bits.position());
        fields.skip(6 * (mix.per_channel ? dts::exss_speaker_count(frame.mix_groups[i]) : 1));
    }
}

void read_dynamic(Fields& fields, const DtsHdFrame& frame, DtsHdAsset& asset, bool stereo, bool six) {
    const bool drc = fields.read(1);
    if (drc) {
        asset.mix.frame_drc_present = true;
        asset.drc.count = 1;
        asset.drc.codes[0] = static_cast<std::uint8_t>(fields.read(8));
    }
    if (fields.read(1)) fields.skip(5);
    if (drc && stereo) fields.skip(8); // Separate gain for an embedded downmix.
    if (!frame.mix_count || !fields.read(1)) return;
    auto& mix = asset.mix;
    mix.matrix = true;
    mix.external = fields.read(1);
    mix.post_gain = fields.read(6);
    mix.drc_mode = fields.read(2);
    mix.drc_code = fields.read(mix.drc_mode == 3 ? 8 : 3);
    read_scales(fields, frame, mix);
    const unsigned inputs = asset.channels + (stereo ? 2 : 0) + (six ? 6 : 0);
    for (unsigned i = 0; i < frame.mix_count; ++i) {
        const auto count = dts::exss_speaker_count(frame.mix_groups[i]);
        mix.map_bits[i] = static_cast<unsigned>(fields.bits.position());
        for (unsigned n = 0; n < inputs; ++n)
            fields.skip(6 * bit_count(fields.read(count)));
    }
}

// Table 7-7. Only the one-to-one control needs a local mix layout.
// An upper ExSS can mix this asset using its own layout and this asset's DRC.
void read_asset_tail(Fields& descriptor, const DtsHdFrame& frame, DtsHdAsset& asset) try {
    auto& mix = asset.mix;
    if (frame.mix_count && asset.one_to_one && !mix.matrix && descriptor.read(1)) {
        mix.direct = true;
        read_scales(descriptor, frame, mix);
    }
    mix.secondary = descriptor.read(1);
    // TS 102 114 V1.3.1 §7.4.2 ends here when the descriptor is byte-aligned.
    // Once Rev2 is signalled its version and coefficients must fit in this descriptor.
    if (!descriptor.bits.remaining_bits() || !descriptor.read(1)) return;
    // A newer Rev2 version supersedes the frame code even if its syntax is unknown.
    auto& drc = asset.drc;
    drc.revision = descriptor.read(4);
    if (!drc.revision) throw Failure{"exss_drc_version"};
    drc.count = drc.revision == 1 ? frame.duration_samples / 256 : 0;
    for (unsigned i = 0; i < drc.count; ++i)
        drc.codes[i] = static_cast<std::uint8_t>(descriptor.read(8));
} catch (const Failure& failure) {
    asset.mix.tail_error = failure.reason;
}

// Table 7-2. Only a record with one presentation and one asset matches
// the implied counts. A later declaration of several assets replaces the
// record, so an older single-asset layout is never revived.
void restore_static(const dts::ExssStatics::Layer& layer, DtsHdFrame& frame) {
    if (!layer.declared) throw Failure{"dts_exss_chain_missing_static_fields"};
    if (!layer.inheritable) throw Failure{"unsupported_dts_exss_inherited_layout"};
    frame.static_fields = frame.inherited_static = true;
    frame.reference_clock = layer.reference_clock;
    frame.duration_samples = layer.duration_samples;
    frame.presentation_count = frame.asset_count = 1;
    frame.presentations[0].substream_mask = layer.substream_mask;
    frame.presentations[0].asset_masks = layer.asset_masks;
    frame.mix_count = layer.mix_count;
    frame.mix_groups = layer.mix_groups;
}

// Static per-asset values are keyed by the asset ID of the same substream.
void restore_mapping(const dts::ExssStatics::Layer& layer, DtsHdAsset& asset, bool& stereo, bool& six) {
    if (asset.index != layer.asset_index) throw Failure{"dts_exss_inherited_asset_mismatch"};
    asset.sample_rate = layer.sample_rate;
    asset.channels = layer.channels;
    asset.pcm_bits = layer.pcm_bits;
    asset.one_to_one = layer.one_to_one;
    asset.channel_mask = layer.channel_mask;
    asset.representation_type = layer.representation_type;
    stereo = layer.embedded_stereo;
    six = layer.embedded_six;
}

void record_static(const DtsHdFrame& frame, bool stereo, bool six, dts::ExssStatics::Layer& layer) {
    const auto& p = frame.presentations[0];
    const auto& asset = frame.assets[0];
    layer = {.declared = true, .inheritable = frame.presentation_count == 1 && frame.asset_count == 1,
             .reference_clock = frame.reference_clock, .duration_samples = frame.duration_samples,
             .substream_mask = p.substream_mask, .asset_masks = p.asset_masks,
             .mix_count = frame.mix_count, .mix_groups = frame.mix_groups,
             .asset_index = asset.index, .sample_rate = asset.sample_rate, .channels = asset.channels,
             .pcm_bits = asset.pcm_bits, .channel_mask = asset.channel_mask,
             .representation_type = asset.representation_type, .one_to_one = asset.one_to_one,
             .embedded_stereo = stereo, .embedded_six = six};
}

void inspect(const DtsFrame& source, DtsHdFrame& frame, const dts::ExssStatics::Layer* inherited,
             dts::ExssStatics::Layer* declared) {
    frame.byte_count = source.frame_bytes;
    frame.header_bytes = source.header_bytes;
    frame.index = source.exss_index;
    const auto header = source.bytes.first(source.header_bytes);
    if (!dts::valid_crc(header.subspan(5))) throw Failure{"exss_header_crc"};
    const unsigned size_bits = source.large_header ? 20 : 16;
    Fields fields{BitReader(header.first(header.size() - 2))};
    fields.skip(32 + 8 + 2 + 1 + (source.large_header ? 12 : 8) + size_bits);
    frame.static_fields = fields.read(1);
    if (frame.static_fields) read_static(fields, frame);
    else if (inherited) restore_static(*inherited, frame);
    else frame.presentation_count = frame.asset_count = 1;

    auto assets = std::span(frame.assets).first(frame.asset_count);
    auto offset = frame.header_bytes;
    for (auto& asset : assets) {
        asset.byte_offset = offset;
        asset.byte_count = fields.read(size_bits) + 1;
        offset += asset.byte_count;
        if (offset > frame.byte_count) throw Failure{"exss_asset_size"};
    }
    unsigned used{};
    bool first_stereo{}, first_six{};
    for (auto& asset : assets) {
        auto descriptor = fields.descriptor();
        asset.index = descriptor.read(3);
        // §7.5.3.2. With one implicit asset, a nonzero ID identifies a
        // supplemental mix. Without its layout even navigation is ambiguous.
        if (!frame.static_fields && asset.index) throw Failure{"dts_exss_missing_mix_layout"};
        if (used & (1U << asset.index)) throw Failure{"exss_duplicate_asset"};
        used |= 1U << asset.index;
        bool stereo{}, six{};
        if (frame.inherited_static) restore_mapping(*inherited, asset, stereo, six);
        else if (frame.static_fields) read_mapping(descriptor, asset, stereo, six);
        if (&asset == &assets.front()) first_stereo = stereo, first_six = six;
        // §7.5.3.2. The embedded downmix flags and the mixing layout select
        // the dynamic fields that follow, also when they were inherited.
        read_dynamic(descriptor, frame, asset, stereo, six);
        read_navigation(descriptor, size_bits, asset);
        if (frame.static_fields) read_asset_tail(descriptor, frame, asset);
    }
    // §§7.5.2–7.5.3.2. ExSS 0 can mix a supplemental asset with primary
    // audio carried outside ExSS. A continuation omits the mixing flag.
    const bool external_primary = frame.index == 0 && !(used & 1U) && frame.mix_count;
    if (!external_primary && (used >> frame.asset_count)) throw Failure{"exss_asset_index"};
    const auto available = used | (external_primary ? 1U : 0U);
    auto presentations = std::span(frame.presentations).first(frame.presentation_count);
    for (auto& p : presentations) {
        // Lower substreams have their own asset namespaces.
        if (p.asset_masks[frame.index] & ~available) throw Failure{"exss_missing_asset"};
        p.core_present = fields.read(1);
    }
    for (auto& p : presentations) {
        if (!p.core_present) continue;
        p.core_substream = fields.read(2);
        p.core_asset = fields.read(3);
        if (p.core_substream == frame.index && !(available & (1U << p.core_asset)))
            throw Failure{"exss_missing_core_asset"};
    }
    if (declared && frame.static_fields && !frame.inherited_static)
        record_static(frame, first_stereo, first_six, *declared);
}
} // namespace

// Tables 7-7 and 9-1. A raw continuation starts with an audio chunk.
// An undeclared initialization could silently change its clock.
std::string_view dts::inspect_lbr_header(DtsHdComponent& component, Bytes data) noexcept try {
    Fields fields{BitReader(data)};
    if (!component.sync_present && data.size() < 4) return {};
    if ((fields.read(32) == lbr_sync) != component.sync_present) return "exss_component_sync";
    if (!component.sync_present) return {};
    const auto format = fields.read(8);
    if (format == 2) fields.skip(11 * 8);
    else if (format != 1) return "exss_lbr_header_type";
    component.header_bytes = fields.bits.position() / 8;
    return {};
} catch (const Failure& failure) {
    return failure.reason;
}

std::string_view dts::inspect_components(DtsHdAsset& asset, Bytes exss) noexcept try {
    if (!asset.mix.tail_error.empty()) return asset.mix.tail_error;
    // Components follow the mask order used by read_navigation.
    unsigned index{};
    for (const auto& nav : navigation) {
        if (!(asset.component_mask & static_cast<unsigned>(nav.kind))) continue;
        auto& component = asset.components[index++];
        const auto data = exss.subspan(component.byte_offset, component.byte_count);
        if (component.kind == Kind::lbr) {
            if (auto error = inspect_lbr_header(component, data); !error.empty()) return error;
        } else if (component.sync_present) {
            check_sync(component, data, nav.sync, asset.xll, !asset.channels || asset.one_to_one);
        }
    }
    return {};
} catch (const Failure& failure) {
    return failure.reason;
}

DtsHdResult dts::parse_exss_directory(const DtsFrame& frame, const ExssStatics::Layer* inherited,
                                      ExssStatics::Layer* declared) noexcept {
    if (frame.kind != DtsFrameKind::exss)
        return {DtsHdStatus::error, 0, "expected_exss"};
    DtsHdResult result;
    try {
        inspect(frame, result.frame, inherited, declared);
        result.status = DtsHdStatus::frame_ready;
        return result;
    } catch (const Failure& failure) {
        return {DtsHdStatus::error, 0, failure.reason};
    }
}

DtsHdResult parse_dts_hd(Bytes bytes) noexcept {
    const auto probe = probe_dts_frame(bytes);
    if (probe.status == DtsProbeStatus::need_more)
        return {DtsHdStatus::need_input, probe.required_bytes};
    if (probe.status != DtsProbeStatus::frame_ready)
        return {DtsHdStatus::error, 0, probe.error};
    auto result = dts::parse_exss_directory(probe.frame);
    if (result.status == DtsHdStatus::frame_ready)
        for (auto& asset : std::span(result.frame.assets).first(result.frame.asset_count))
            if (auto error = dts::inspect_components(asset, bytes); !error.empty())
                return {DtsHdStatus::error, 0, error};
    return result;
}

// Reuse the ExSS parser after a split common header, set or NAVI has
// become contiguous. The saved offsets now start at the XLL sync word.
DtsXllFrame dts::xll::inspect_buffered(Bytes data, DtsHdComponent& component, bool speaker_feeds) try {
    component = {.kind = DtsHdComponentKind::xll, .byte_count = data.size(), .sync_present = true};
    DtsXllFrame frame;
    check_sync(component, data, 0x41a29547, frame, speaker_feeds);
    if (frame.version > 1) throw std::string_view("unsupported_dts_xll_version");
    return frame;
} catch (const Failure& error) {
    throw error.reason;
}

} // namespace ooa
