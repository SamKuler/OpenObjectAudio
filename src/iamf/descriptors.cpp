// SPDX-License-Identifier: Apache-2.0
// IAMF descriptor OBUs (IAMF v2.0.0 sections 3.2 to 3.7), parsed without
// decoding: what a stream offers, including codecs this library does not decode.
#include "obu.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <string>
#include <string_view>

namespace ooa {
namespace iamf_detail {
namespace {

// Bounded big-endian reader over one OBU payload.
class Cursor {
public:
    explicit Cursor(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}
    bool u8(std::uint32_t& v) {
        if (at_ >= bytes_.size()) return false;
        v = bytes_[at_++];
        return true;
    }
    bool be(unsigned count, std::uint32_t& v) {
        if (bytes_.size() - at_ < count) return false;
        v = 0;
        for (unsigned k = 0; k < count; ++k) v = v << 8 | bytes_[at_++];
        return true;
    }
    bool s16(std::int16_t& v) {
        std::uint32_t raw{};
        if (!be(2, raw)) return false;
        v = static_cast<std::int16_t>(raw);
        return true;
    }
    bool leb(std::uint64_t& v) {
        const auto value = read_leb128(bytes_, at_);
        if (!value) return false;
        v = *value;
        return true;
    }
    bool leb32(std::uint32_t& v) {
        std::uint64_t wide{};
        if (!leb(wide) || wide > std::numeric_limits<std::uint32_t>::max()) return false;
        v = static_cast<std::uint32_t>(wide);
        return true;
    }
    bool skip(std::uint64_t count) {
        if (count > bytes_.size() - at_) return false;
        at_ += static_cast<std::size_t>(count);
        return true;
    }
    // A null-terminated UTF-8 string of at most 128 bytes with its terminator.
    bool string(std::string& v) {
        const auto rest = bytes_.subspan(at_, std::min<std::size_t>(128, bytes_.size() - at_));
        const auto end = std::ranges::find(rest, std::uint8_t{0});
        if (end == rest.end()) return false;
        v.assign(rest.begin(), end);
        at_ += v.size() + 1;
        return true;
    }
    std::span<const std::uint8_t> rest() const { return bytes_.subspan(at_); }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t at_{};
};

// A parameter block identifies its syntax by ID alone. Shared references
// can supply their own defaults, but must agree on how to read the block.
bool param_definition(Cursor& c, DescriptorContext* context, std::uint32_t type, std::uint32_t* id = nullptr) {
    std::uint32_t parameter_id{}, rate{}, mode{};
    if (!c.leb32(parameter_id) || !c.leb32(rate) || !c.u8(mode)) return false;
    if (context) {
        const DescriptorContext::Parameter definition{type, rate, (mode & 0x80) != 0};
        const auto [it, inserted] = context->parameters.emplace(parameter_id, definition);
        if (!inserted && it->second != definition) {
            context->conflict = parameter_id;
            return false;
        }
    }
    if (id) *id = parameter_id;
    if (mode & 0x80) return true;
    std::uint64_t duration{}, constant{}, count{}, ignored{};
    if (!c.leb(duration) || !c.leb(constant)) return false;
    if (constant) return true;
    if (!c.leb(count)) return false;
    for (std::uint64_t k = 0; k < count; ++k)
        if (!c.leb(ignored)) return false;
    return true;
}

// RenderingConfig (§3.7.1). Each position has three bytes except the
// six-byte Cartesian16 representation. Dual positions carry two defaults.
bool rendering_parameters(Cursor ext, DescriptorContext* context) {
    std::uint32_t count{};
    if (!ext.leb32(count)) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t type{};
        if (!ext.leb32(type)) return false;
        if (type >= 3 && type <= 8) {
            const unsigned bytes = (type == 5 || type == 8) ? 6 : 3;
            if (!param_definition(ext, context, type) || !ext.skip(type >= 6 ? 2 * bytes : bytes))
                return false;
        } else {
            std::uint64_t size{};
            if (!ext.leb(size) || !ext.skip(size)) return false;
        }
    }
    return true;
}

// A mix gain definition: ParamDefinition() and default_mix_gain in Q7.8 dB.
bool mix_gain_definition(Cursor& c, DescriptorContext* context, std::uint32_t& id, double& default_db) {
    std::int16_t q78{};
    if (!param_definition(c, context, 0, &id) || !c.s16(q78)) return false;
    default_db = q78 / 256.0;
    return true;
}

// The sample rate of an AAC-LC decoder config as IAMF section 3.13.2 allows
// it: a DecoderConfigDescriptor (ISO/IEC 14496-1 section 7.2.6.6, tag 4) of
// objectTypeIndication 0x40, streamType 5 and upstream 0 whose
// DecoderSpecificInfo (tag 5) is an AudioSpecificConfig (ISO/IEC 14496-3
// section 1.6.2.1) of audioObjectType 2, samplingFrequencyIndex 0 to 12 and
// channelConfiguration 2, then a GASpecificConfig of 1024-sample frames
// without core coder or extension. Nothing when any of it differs or a
// descriptor runs past its bytes.
std::optional<std::uint32_t> aac_lc_sample_rate(std::span<const std::uint8_t> bytes) {
    static constexpr std::uint32_t rates[]{96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                           22050, 16000, 12000, 11025, 8000,  7350};
    std::size_t at = 0;
    // A descriptor's tag and size (7.2.2.3: one to four bytes of seven bits),
    // which must fit before `limit`; gives where it ends.
    auto descriptor = [&](std::uint8_t tag, std::size_t limit) -> std::optional<std::size_t> {
        if (at >= limit || bytes[at++] != tag) return std::nullopt;
        std::size_t size = 0;
        for (int k = 0;; ++k) {
            if (k == 4 || at >= limit) return std::nullopt;
            const auto b = bytes[at++];
            size = size << 7 | (b & 0x7fu);
            if (!(b & 0x80)) break;
        }
        if (size > limit - at) return std::nullopt;
        return at + size;
    };
    const auto end = descriptor(0x04, bytes.size());
    // objectTypeIndication, streamType and upstream, bufferSizeDB, maxBitrate, avgBitrate.
    if (!end || *end - at < 13 || bytes[at] != 0x40 || bytes[at + 1] >> 2 != 5 || (bytes[at + 1] & 0x02)) return std::nullopt;
    at += 13;
    const auto info_end = descriptor(0x05, *end);
    if (!info_end || *info_end - at < 2) return std::nullopt;
    const unsigned bits = unsigned(bytes[at]) << 8 | bytes[at + 1];
    const unsigned object = bits >> 11, index = bits >> 7 & 0xf, channels = bits >> 3 & 0xf, ga = bits & 0x7;
    if (object != 2 || index > 12 || channels != 2 || ga != 0) return std::nullopt;
    // An AAC-LC header may signal SBR through a backward-compatible sync
    // extension. Accept the encoder's explicit SBR-absent flag.
    const auto ext = bytes.subspan(at + 2, *info_end - at - 2);
    if (ext.size() >= 2 && ext[0] == 0x56 && ext[1] == 0xe5 &&
        (ext.size() < 3 || (ext[2] & 0x80))) return std::nullopt;
    return rates[index];
}

// IAMF v2.0.0 section 3.6.2 assigns each speaker pair to a coupled
// substream. The centres and LFEs, including both of LFE-Pair, are mono.
struct ExpandedLayout {
    unsigned substreams, coupled;
};
constexpr ExpandedLayout expanded_layouts[]{
    {1, 0}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, // LFE, Stereo-S/SS/RS/TF/TB
    {2, 2}, {2, 1}, {9, 7}, {1, 1}, {1, 1}, {1, 1}, // Top-4, 3.0, 9.1.6, Stereo-F/Si/TpSi
    {3, 3}, {16, 8}, {2, 0}, {2, 1},                 // Top-6, 10.2.9.3, LFE-Pair, Bottom-3
    {10, 7}, {2, 2}, {1, 0}, {3, 2}};                // 7.1.5.4, Bottom-4, Top-1, Top-5

} // namespace

std::optional<IamfCodecDescriptor> parse_codec_config(std::span<const std::uint8_t> payload) {
    Cursor c(payload);
    IamfCodecDescriptor codec;
    std::uint32_t fourcc{};
    if (!c.leb32(codec.id) || !c.be(4, fourcc) || !c.leb32(codec.samples_per_frame) || !c.s16(codec.roll_distance))
        return std::nullopt;
    for (int shift = 24; shift >= 0; shift -= 8) codec.codec.push_back(static_cast<char>(fourcc >> shift & 0xff));
    if (codec.codec == "ipcm") {
        std::uint32_t flags{}, size{}, rate{};
        if (!c.u8(flags) || !c.u8(size) || !c.be(4, rate)) return std::nullopt;
        codec.sample_size = size;
        codec.sample_rate = rate;
    } else if (codec.codec == "Opus") {
        codec.sample_rate = 48000; // IAMF decodes Opus at 48 kHz (section 3.13.1).
    } else if (codec.codec == "fLaC") {
        // The first METADATA_BLOCK is STREAMINFO: sample rate in 20 bits after 10 bytes.
        std::uint32_t header{}, length{};
        if (!c.u8(header) || !c.be(3, length) || (header & 0x7f) != 0 || length < 34) return std::nullopt;
        const auto info = c.rest();
        if (info.size() < 14) return std::nullopt;
        codec.sample_rate = std::uint32_t(info[10]) << 12 | std::uint32_t(info[11]) << 4 | info[12] >> 4;
        codec.sample_size = ((info[12] & 1u) << 4 | info[13] >> 4) + 1;
    } else if (codec.codec == "mp4a") {
        codec.sample_rate = aac_lc_sample_rate(c.rest());
    }
    return codec;
}

std::optional<IamfElementDescriptor> parse_audio_element(std::span<const std::uint8_t> payload, DescriptorStep* detail,
                                                         DescriptorContext* context) {
    Cursor c(payload);
    IamfElementDescriptor e;
    std::uint32_t type{}, count{};
    if (!c.leb32(e.id)) return std::nullopt;
    if (detail) detail->element = e.id;
    auto invalid = [&](std::string message) {
        if (detail) detail->error = std::move(message);
        return std::nullopt;
    };
    if (!c.u8(type) || !c.leb32(e.codec_config_id) || !c.leb32(count) || count > payload.size())
        return std::nullopt;
    type >>= 5;
    e.type = type == 0 ? IamfElementType::channel_based
             : type == 1 ? IamfElementType::scene_based
                         : IamfElementType::object_based;
    for (std::uint32_t k = 0; k < count; ++k) {
        std::uint32_t s{};
        if (!c.leb32(s)) return std::nullopt;
        e.substreams.push_back(s);
    }
    std::uint64_t parameters{};
    if (!c.leb(parameters) || parameters > payload.size()) return std::nullopt;
    for (std::uint64_t k = 0; k < parameters; ++k) {
        std::uint64_t kind{};
        if (!c.leb(kind)) return std::nullopt;
        if (kind == 1) { // DEMIXING: definition, then dmixp_mode and default_w bytes.
            if (!param_definition(c, context, static_cast<std::uint32_t>(kind)) || !c.skip(2)) return std::nullopt;
        } else if (kind == 2) { // RECON_GAIN
            if (!param_definition(c, context, static_cast<std::uint32_t>(kind))) return std::nullopt;
        } else {
            std::uint64_t size{};
            if (!c.leb(size) || !c.skip(size)) return std::nullopt;
        }
    }
    if (type == 0) { // scalable_channel_layout_config
        std::uint32_t layers{};
        if (!c.u8(layers)) return std::nullopt;
        e.layers = layers >> 5;
        for (std::uint32_t k = 0; k < e.layers; ++k) {
            std::uint32_t head{}, substreams{}, coupled{}, ignored{}, expanded{};
            if (!c.u8(head) || !c.u8(substreams) || !c.u8(coupled)) return std::nullopt;
            e.loudspeaker_layout = head >> 4;
            e.layer_layouts.push_back(head >> 4);
            e.channels += substreams + coupled;
            // IAMF §3.6.1. Binaural L/R share a single coupled substream.
            if (e.loudspeaker_layout == binaural_layout &&
                (e.layers != 1 || count != 1 || substreams != 1 || coupled != 1))
                return invalid("binaural layout requires one layer with one coupled substream");
            if (head & 0x08 && (!c.u8(ignored) || !c.skip(2))) return std::nullopt; // output_gain_flags, output_gain
            // expanded_loudspeaker_layout follows layout 15 in the first layer only.
            if (k > 0 || head >> 4 != 15) continue;
            if (!c.u8(expanded)) return std::nullopt;
            e.expanded_loudspeaker_layout = expanded;
            // libiamf sizes buffers by layout, but opens the codec using the
            // two signalled counts. Validate both before handing it the OBU.
            if (e.layers != 1 || expanded >= std::size(expanded_layouts)) continue;
            const auto expected = expanded_layouts[expanded];
            if (substreams != count || substreams != expected.substreams || coupled != expected.coupled)
                return invalid("expanded loudspeaker layout " + std::to_string(expanded) + " requires " +
                               std::to_string(expected.substreams) + " substreams (" + std::to_string(expected.coupled) +
                               " coupled), layer declares " + std::to_string(substreams) + " (" +
                               std::to_string(coupled) + " coupled), element lists " + std::to_string(count));
        }
    } else if (type == 1) { // ambisonics_config: mono or projection, output_channel_count first
        std::uint64_t mode{};
        std::uint32_t channels{};
        std::uint32_t streams{};
        if (!c.leb(mode)) return std::nullopt;
        if (mode > 1) return invalid("unknown ambisonics mode " + std::to_string(mode));
        if (!c.u8(channels) || !c.u8(streams)) return std::nullopt;
        if (!streams || streams != count || streams > channels)
            return invalid("invalid ambisonics substream count " + std::to_string(streams));
        if (mode == 0) {
            for (std::uint32_t k = 0; k < channels; ++k) {
                std::uint32_t source{};
                if (!c.u8(source)) return invalid("truncated ambisonics channel mapping");
                if (source != 255 && source >= streams)
                    return invalid("ambisonics channel mapping for ACN " + std::to_string(k) +
                                   " references out-of-range substream index " + std::to_string(source));
            }
        } else {
            std::uint32_t coupled{};
            if (!c.u8(coupled)) return std::nullopt;
            if (coupled > streams || streams + coupled > channels)
                return invalid("invalid ambisonics coupled substream count " + std::to_string(coupled));
            if (!c.skip(2 * channels * (streams + coupled))) return invalid("truncated ambisonics projection matrix");
        }
        e.channels = channels;
    } else { // objects_config
        std::uint64_t size{};
        std::uint32_t objects{};
        if (!c.leb(size) || size == 0 || !c.u8(objects)) return std::nullopt;
        e.channels = objects;
    }
    return e;
}

std::optional<IamfPresentationDescriptor> parse_mix_presentation(std::span<const std::uint8_t> payload,
                                                                 DescriptorContext* context) {
    Cursor c(payload);
    IamfPresentationDescriptor p;
    std::uint32_t labels{}, sub_mixes{};
    if (!c.leb32(p.id) || !c.leb32(labels) || labels > payload.size()) return std::nullopt;
    p.annotations.resize(labels);
    for (auto& label : p.annotations)
        if (!c.string(label.language)) return std::nullopt;
    for (auto& label : p.annotations)
        if (!c.string(label.text)) return std::nullopt;
    if (!c.leb32(sub_mixes) || sub_mixes > payload.size()) return std::nullopt;
    for (std::uint32_t s = 0; s < sub_mixes; ++s) {
        IamfSubMixDescriptor sub;
        std::uint32_t elements{}, layouts{};
        if (!c.leb32(elements) || elements > payload.size()) return std::nullopt;
        for (std::uint32_t k = 0; k < elements; ++k) {
            IamfMixElement e;
            std::uint32_t rendering{};
            std::uint64_t extension{};
            if (!c.leb32(e.element_id)) return std::nullopt;
            e.annotations.resize(labels);
            for (auto& text : e.annotations)
                if (!c.string(text)) return std::nullopt;
            if (!c.u8(rendering) || !c.leb(extension)) return std::nullopt;
            const auto bytes = c.rest();
            if (!c.skip(extension)) return std::nullopt;
            if (extension && !rendering_parameters(Cursor(bytes.first(extension)), context)) return std::nullopt;
            e.headphones_rendering_mode = rendering >> 6 & 3;
            e.binaural_filter_profile = rendering >> 3 & 3;
            if (!mix_gain_definition(c, context, e.mix_gain_parameter_id, e.default_mix_gain_db)) return std::nullopt;
            sub.elements.push_back(std::move(e));
        }
        if (!mix_gain_definition(c, context, sub.output_mix_gain_parameter_id, sub.default_output_mix_gain_db) ||
            !c.leb32(layouts) || layouts > payload.size())
            return std::nullopt;
        for (std::uint32_t k = 0; k < layouts; ++k) {
            IamfLayoutDescriptor layout;
            std::uint32_t head{}, info{}, ignored{};
            if (!c.u8(head)) return std::nullopt;
            layout.layout_type = head >> 6;
            if (layout.layout_type == 2) layout.sound_system = head >> 2 & 0x0f;
            // loudness_info(): integrated loudness and digital peak, then the parts info_type flags.
            if (!c.u8(info) || !c.skip(4)) return std::nullopt;
            if (info & 1 && !c.skip(2)) return std::nullopt;
            if (info & 2) {
                if (!c.u8(ignored) || !c.skip(3ull * ignored)) return std::nullopt;
            }
            if (info & 0xfc) {
                std::uint64_t size{};
                if (!c.leb(size)) return std::nullopt;
                const auto bytes = c.rest();
                if (!c.skip(size)) return std::nullopt;
                if (info & 8) { // Momentary loudness (§3.7.6).
                    Cursor ext(bytes.first(size));
                    if (!param_definition(ext, context, 9)) return std::nullopt;
                }
            }
            sub.layouts.push_back(layout);
        }
        p.sub_mixes.push_back(std::move(sub));
    }
    return p;
}

DescriptorStep record_descriptor(IamfDescriptors& out, DescriptorContext& context, const Obu& obu,
                                 std::span<const std::uint8_t> payload) {
    auto& header = context.header_seen;
    const bool redundant = obu.flags & 0x04;
    auto invalid = [](std::string message, std::optional<std::uint32_t> element = {}) {
        return DescriptorStep{false, std::move(message), element};
    };
    const auto parameter_error = [&] {
        return invalid("incompatible definitions of IAMF parameter ID " + std::to_string(*context.conflict));
    };
    if (!header && obu.type != obu_sequence_header) return invalid("stream does not start with an IA sequence header");
    if (obu.type == obu_sequence_header) {
        if (!ia_code(payload)) return invalid("IA sequence header without iamf code");
        if (!header) out.primary_profile = payload[4], out.additional_profile = payload[5];
        header = true;
    } else if (obu.type == obu_codec_config) {
        auto codec = parse_codec_config(payload);
        if (!codec) return invalid("truncated codec config");
        if (std::ranges::none_of(out.codecs, [&](const auto& c) { return c.id == codec->id; }))
            out.codecs.push_back(std::move(*codec));
        else if (!redundant)
            return invalid("codec config ID " + std::to_string(codec->id) + " repeated");
    } else if (obu.type == obu_audio_element) {
        DescriptorStep detail;
        auto element = parse_audio_element(payload, &detail, &context);
        if (context.conflict) return parameter_error();
        if (!element) return detail.error ? detail : invalid("truncated audio element", detail.element);
        if (std::ranges::none_of(out.elements, [&](const auto& e) { return e.id == element->id; }))
            out.elements.push_back(std::move(*element));
        else if (!redundant)
            return invalid("audio element ID repeated", element->id);
    } else if (obu.type == obu_mix_presentation) {
        auto presentation = parse_mix_presentation(payload, &context);
        if (context.conflict) return parameter_error();
        if (!presentation) return invalid("truncated mix presentation");
        if (std::ranges::none_of(out.presentations, [&](const auto& p) { return p.id == presentation->id; }))
            out.presentations.push_back(std::move(*presentation));
        else if (!redundant)
            return invalid("mix presentation ID " + std::to_string(presentation->id) + " repeated");
    } else if (obu.type < obu_metadata || !out.presentations.empty()) {
        // IAMF §4 and §5.1: only before the first mix presentation can
        // metadata or reserved OBUs be part of the descriptors.
        return {true, std::nullopt, std::nullopt};
    }
    return {};
}

} // namespace iamf_detail

using namespace iamf_detail;

IamfStatus describe_iamf(std::span<const std::uint8_t> bytes, bool at_end, IamfDescriptors& out, IamfDiagnostic& d) {
    out = {};
    d = {};
    auto fail = [&](IamfStatus status, std::uint64_t offset, std::string message, std::optional<std::uint32_t> id = {}) {
        d = {IamfStage::obu, status, offset, id, 0, std::move(message)};
        return status;
    };
    std::size_t at = 0;
    DescriptorContext context;
    while (true) {
        Obu obu;
        const auto rest = bytes.subspan(at);
        switch (frame_obu(rest, obu)) {
        case Framing::need_more:
            if (!at_end) return IamfStatus::need_input;
            if (!rest.empty()) return fail(IamfStatus::invalid_data, at, "truncated OBU in the descriptors");
            if (!context.header_seen) return fail(IamfStatus::invalid_data, at, "no IA sequence header");
            out.descriptor_bytes = at;
            return IamfStatus::ok;
        case Framing::invalid_size:
            return fail(IamfStatus::invalid_data, at, "obu_size longer than 8 bytes");
        case Framing::invalid_header:
            return fail(IamfStatus::invalid_data, at, "OBU trimming or extension fields run past obu_size");
        case Framing::too_large:
            return fail(IamfStatus::resource_limit, at, "OBU larger than 2 MB");
        case Framing::complete:
            break;
        }
        const auto step = record_descriptor(out, context, obu, rest.subspan(obu.body, obu.size() - obu.body));
        if (step.error) return fail(IamfStatus::invalid_data, at, *step.error, step.element);
        if (step.ends) {
            out.descriptor_bytes = at;
            return IamfStatus::ok;
        }
        at += obu.size();
    }
}

namespace {

// libiamf applies the IA profile rules from Base-Advanced up (the stream's
// additional profile, capped at Advanced-2, IAMF section 6.2) and drops what
// breaks them.
bool profile_rules(const IamfDescriptors& descriptors) {
    return descriptors.additional_profile >= profile_base_advanced;
}

// The codec configs libiamf keeps: in stream order, at most two, the second
// only beside an LPCM config, with the same frame size and sample rate. It
// drops the others, and with them every element and presentation that uses
// one.
std::vector<std::uint32_t> kept_codec_configs(const IamfDescriptors& descriptors) {
    std::vector<const IamfCodecDescriptor*> kept;
    for (const auto& c : descriptors.codecs) {
        const bool lpcm_kept = std::ranges::any_of(kept, [](const auto* k) { return k->codec == "ipcm"; });
        const bool fits = kept.size() < 2 && (kept.empty() || lpcm_kept || c.codec == "ipcm") &&
                          std::ranges::all_of(kept, [&](const auto* k) {
                              return k->samples_per_frame == c.samples_per_frame && k->sample_rate == c.sample_rate;
                          });
        if (fits || !profile_rules(descriptors)) kept.push_back(&c);
    }
    std::vector<std::uint32_t> ids;
    for (const auto* c : kept) ids.push_back(c->id);
    return ids;
}

} // namespace

std::vector<std::string> iamf_decoded_codecs() { return decoded_codecs(); }
std::vector<std::uint32_t> iamf_decoded_sample_rates(std::string_view codec) {
    if (std::ranges::find(decoded_codecs(), codec) == decoded_codecs().end()) return {};
    const auto rates = codec_sample_rates(codec);
    return {rates.begin(), rates.end()};
}

std::optional<IamfDiagnostic> iamf_detail::presentation_precheck(const IamfDescriptors& descriptors, std::uint32_t id) {
    auto refuse = [&](IamfStage stage, IamfStatus status, std::string message, std::optional<std::uint32_t> element = {}) {
        return IamfDiagnostic{stage, status, 0, element, 0, std::move(message)};
    };
    if (descriptors.primary_profile > profile_advanced_2 && descriptors.additional_profile > profile_advanced_2)
        return refuse(IamfStage::obu, IamfStatus::unsupported, "IA profile beyond Advanced-2");
    const auto p = std::ranges::find(descriptors.presentations, id, &IamfPresentationDescriptor::id);
    if (p == descriptors.presentations.end())
        return refuse(IamfStage::obu, IamfStatus::not_found, "mix presentation " + std::to_string(id) + " is not in the stream");
    if (p->sub_mixes.empty()) return refuse(IamfStage::obu, IamfStatus::invalid_data, "mix presentation without elements");
    if (p->sub_mixes.size() > 2) return refuse(IamfStage::element, IamfStatus::unsupported, "OAR accepts at most two sub-mixes");
    const auto kept = kept_codec_configs(descriptors);
    for (const auto& sub : p->sub_mixes) {
        if (sub.elements.empty()) return refuse(IamfStage::obu, IamfStatus::invalid_data, "mix presentation without elements");
        for (const auto& m : sub.elements) {
            const auto e = std::ranges::find(descriptors.elements, m.element_id, &IamfElementDescriptor::id);
            if (e == descriptors.elements.end())
                return refuse(IamfStage::obu, IamfStatus::invalid_data,
                              "mix presentation references an unknown audio element", m.element_id);
            const auto c = std::ranges::find(descriptors.codecs, e->codec_config_id, &IamfCodecDescriptor::id);
            if (c == descriptors.codecs.end())
                return refuse(IamfStage::obu, IamfStatus::invalid_data, "audio element references an unknown codec config",
                              e->id);
            if (const auto refusal = codec_refusal(*c))
                return refuse(IamfStage::codec, IamfStatus::unsupported, *refusal, e->id);
            if (std::ranges::find(kept, c->id) == kept.end())
                return refuse(IamfStage::codec, IamfStatus::unsupported,
                              "codec config " + std::to_string(c->id) +
                                  " breaks the profile's limits (at most two codec configs, one of them LPCM, with one "
                                  "frame size and sample rate)",
                              e->id);
            if (e->type == IamfElementType::channel_based && e->layers == 0)
                return refuse(IamfStage::obu, IamfStatus::invalid_data, "channel element without layers", e->id);
            if (e->type == IamfElementType::channel_based && e->layers > 1 &&
                std::ranges::find(e->layer_layouts, 15u) != e->layer_layouts.end())
                return refuse(IamfStage::element, IamfStatus::unsupported,
                              "an expanded loudspeaker layout in a scalable channel element: IAMF allows it only "
                              "as the single layer",
                              e->id);
            if (e->expanded_loudspeaker_layout >= std::size(expanded_layouts))
                return refuse(IamfStage::element, IamfStatus::unsupported,
                              "expanded loudspeaker layout " + std::to_string(*e->expanded_loudspeaker_layout) +
                                  " is reserved in IAMF v2.0.0",
                              e->id);
        }
    }
    // The profile's rules for the presentation itself: with two codec configs
    // in the stream it needs two sub-mixes, and its first sub-mix uses one
    // codec config.
    if (profile_rules(descriptors)) {
        if (p->sub_mixes.size() == 1 && kept.size() > 1)
            return refuse(IamfStage::obu, IamfStatus::unsupported,
                          "a mix presentation of one sub-mix beside two codec configs breaks the profile's limits");
        std::set<std::uint32_t> first;
        for (const auto& m : p->sub_mixes.front().elements)
            if (const auto e = std::ranges::find(descriptors.elements, m.element_id, &IamfElementDescriptor::id);
                e != descriptors.elements.end())
                first.insert(e->codec_config_id);
        if (first.size() > 1)
            return refuse(IamfStage::obu, IamfStatus::unsupported,
                          "the first sub-mix uses two codec configs, which breaks the profile's limits");
    }
    return std::nullopt;
}

} // namespace ooa
