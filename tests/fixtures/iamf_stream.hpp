// SPDX-License-Identifier: Apache-2.0
// Authored IAMF v2 OBU sequences with LPCM substreams for the IAMF adapter tests.
// Field order follows IAMF v2.0.0 (sections 3.2 to 3.13); every OBU is written
// with an explicit obu_size, and with an extension header where asked.
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace iamf_fixture {

using Bytes = std::vector<std::uint8_t>;

enum ObuType : unsigned {
    codec_config = 0,
    audio_element = 1,
    mix_presentation = 2,
    parameter_block = 3,
    temporal_delimiter = 4,
    audio_frame = 5, // explicit substream ID; 6 + id carries IDs 0..17 implicitly
    sequence_header = 31,
};

inline void leb128(Bytes& out, std::uint64_t value) {
    do {
        std::uint8_t byte = value & 0x7f;
        value >>= 7;
        if (value) byte |= 0x80;
        out.push_back(byte);
    } while (value);
}
inline void be16(Bytes& out, unsigned value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
inline void be32(Bytes& out, std::uint32_t value) {
    be16(out, value >> 16);
    be16(out, value & 0xffff);
}
inline void append(Bytes& out, const Bytes& more) { out.insert(out.end(), more.begin(), more.end()); }
inline void tag(Bytes& out, std::string_view four) { out.insert(out.end(), four.begin(), four.end()); }

// MSB-first bit fields, padded with zero bits to a whole byte.
struct Bits {
    Bytes bytes;
    unsigned used{};
    void put(unsigned width, std::uint32_t value) {
        for (unsigned i = 0; i < width; ++i, ++used) {
            if (used % 8 == 0) bytes.push_back(0);
            if (value >> (width - 1 - i) & 1) bytes.back() |= 0x80 >> (used % 8);
        }
    }
};

inline std::uint8_t obu_type_byte(unsigned type) { return static_cast<std::uint8_t>(type << 3); }

inline Bytes obu(unsigned type, const Bytes& payload) {
    Bytes out{obu_type_byte(type)};
    leb128(out, payload.size());
    append(out, payload);
    return out;
}

// The same OBU with obu_extension_flag set: extension_header_size and its
// bytes precede the payload inside obu_size (IAMF section 3.2).
inline Bytes obu_with_extension(unsigned type, const Bytes& payload, const Bytes& extension) {
    Bytes inner;
    leb128(inner, extension.size());
    append(inner, extension);
    append(inner, payload);
    Bytes out{static_cast<std::uint8_t>(obu_type_byte(type) | 1)};
    leb128(out, inner.size());
    append(out, inner);
    return out;
}

// Rewrites a single OBU with an extension header.
inline Bytes with_extension(const Bytes& plain, const Bytes& extension) {
    std::size_t i = 1;
    while (plain[i] & 0x80) ++i;
    return obu_with_extension(plain[0] >> 3, Bytes(plain.begin() + std::ptrdiff_t(i + 1), plain.end()), extension);
}

// Advanced-1 (4) admits object and channel elements in one mix presentation.
inline Bytes ia_sequence_header(unsigned primary = 4, unsigned additional = 4) {
    Bytes p;
    tag(p, "iamf");
    p.push_back(static_cast<std::uint8_t>(primary));
    p.push_back(static_cast<std::uint8_t>(additional));
    return obu(sequence_header, p);
}

inline Bytes lpcm_codec_config(unsigned id, unsigned samples_per_frame, unsigned sample_size = 16,
                               std::uint32_t sample_rate = 48000, std::string_view codec = "ipcm") {
    Bytes p;
    leb128(p, id);
    tag(p, codec);
    leb128(p, samples_per_frame);
    be16(p, 0);  // audio_roll_distance
    p.push_back(0x01); // sample_format_flags: little-endian
    p.push_back(static_cast<std::uint8_t>(sample_size));
    be32(p, sample_rate);
    return obu(codec_config, p);
}

// One layer of a scalable channel layout (IAMF section 3.6.1):
// loudspeaker_layout code, the substreams this layer adds and how many of
// them are coupled pairs; output_gain_flags (b5 L, b4 R, b3 Ls, b2 Rs, b1 Ltf,
// b0 Rtf) with output_gain in Q7.8 dB when any flag is set; and
// recon_gain_is_present_flag. Layout 15 (expanded) in the first layer is
// followed by the expanded_loudspeaker_layout byte, after any output gain.
struct ChannelLayer {
    unsigned layout{};
    unsigned substreams{};
    unsigned coupled{};
    unsigned output_gain_flags{};
    std::int16_t output_gain_q78{};
    bool recon_gain{};
    unsigned expanded{};
};

// The DEMIXING parameter definition of a scalable channel element, and the
// RECON_GAIN one when recon_gain_id is set (IAMF section 3.6): parameter
// rate, and one subblock of `duration` ticks per block (param_definition_mode 0).
struct ScalableParameters {
    unsigned demixing_id{};
    unsigned rate{}, duration{};
    unsigned default_mode{}, default_w{};
    std::optional<unsigned> recon_gain_id;
};

// A ParamDefinition with param_definition_mode 0: the blocks carry no durations.
inline void fixed_parameter_definition(Bytes& p, unsigned id, unsigned rate, unsigned duration) {
    leb128(p, id);
    leb128(p, rate);
    p.push_back(0); // param_definition_mode 0, reserved
    leb128(p, duration);
    leb128(p, duration); // constant_subblock_duration
}

inline Bytes layered_channel_element(unsigned id, unsigned codec, const std::vector<unsigned>& substreams,
                                     const std::vector<ChannelLayer>& layers,
                                     const std::optional<ScalableParameters>& parameters = {}) {
    Bytes p;
    leb128(p, id);
    p.push_back(0 << 5); // audio_element_type CHANNEL_BASED
    leb128(p, codec);
    leb128(p, substreams.size());
    for (auto s : substreams) leb128(p, s);
    leb128(p, parameters ? (parameters->recon_gain_id ? 2 : 1) : 0); // num_parameters
    if (parameters) {
        leb128(p, 1); // DEMIXING: ParamDefinition, then dmixp_mode and default_w
        fixed_parameter_definition(p, parameters->demixing_id, parameters->rate, parameters->duration);
        p.push_back(static_cast<std::uint8_t>(parameters->default_mode << 5));
        p.push_back(static_cast<std::uint8_t>(parameters->default_w << 4));
        if (parameters->recon_gain_id) {
            leb128(p, 2); // RECON_GAIN
            fixed_parameter_definition(p, *parameters->recon_gain_id, parameters->rate, parameters->duration);
        }
    }
    p.push_back(static_cast<std::uint8_t>(layers.size() << 5));
    for (const auto& layer : layers) {
        const bool first = &layer == &layers.front();
        p.push_back(static_cast<std::uint8_t>(layer.layout << 4 | (layer.output_gain_flags ? 0x08 : 0) |
                                              (layer.recon_gain ? 0x04 : 0)));
        p.push_back(static_cast<std::uint8_t>(layer.substreams));
        p.push_back(static_cast<std::uint8_t>(layer.coupled));
        if (layer.output_gain_flags) {
            p.push_back(static_cast<std::uint8_t>(layer.output_gain_flags << 2));
            be16(p, static_cast<std::uint16_t>(layer.output_gain_q78));
        }
        if (first && layer.layout == 15) p.push_back(static_cast<std::uint8_t>(layer.expanded));
    }
    return obu(audio_element, p);
}

// A demixing_info parameter block of one subblock (section 3.9.3): dmixp_mode.
inline Bytes demixing_block(unsigned id, unsigned mode) {
    Bytes p;
    leb128(p, id);
    p.push_back(static_cast<std::uint8_t>(mode << 5));
    return obu(parameter_block, p);
}

// A recon_gain_info parameter block of one subblock (section 3.9.4): for each
// layer with recon_gain_is_present_flag, recon_gain_flags (b0 L, b1 C, b2 R,
// b3 Ls, b4 Rs, b5 Ltf, b6 Rtf, b7 Lrs, b8 Rrs, b9 Ltb, b10 Rtb, b11 LFE) and
// one recon_gain byte per flag, in bit order.
inline Bytes recon_gain_block(unsigned id, const std::vector<std::pair<unsigned, std::vector<std::uint8_t>>>& layers) {
    Bytes p;
    leb128(p, id);
    for (const auto& [flags, gains] : layers) {
        leb128(p, flags);
        append(p, gains);
    }
    return obu(parameter_block, p);
}

// One single-layer channel element. Layout codes: 0 mono, 1 stereo, 2 5.1, ...
inline Bytes channel_element(unsigned id, unsigned codec, const std::vector<unsigned>& substreams,
                             unsigned layout, unsigned coupled) {
    return layered_channel_element(id, codec, substreams,
                                   {{layout, static_cast<unsigned>(substreams.size()), coupled}});
}

// Scene-based element in mono mode (IAMF section 3.6.3): mono substreams and
// output_channel_count ACN channels, channel_mapping[k] the substream of
// ACN k or 255 for a silent channel.
inline Bytes ambisonics_element(unsigned id, unsigned codec, const std::vector<unsigned>& substreams,
                                const std::vector<std::uint8_t>& channel_mapping) {
    Bytes p;
    leb128(p, id);
    p.push_back(1 << 5); // audio_element_type SCENE_BASED
    leb128(p, codec);
    leb128(p, substreams.size());
    for (auto s : substreams) leb128(p, s);
    leb128(p, 0); // num_parameters
    leb128(p, 0); // ambisonics_mode MONO
    p.push_back(static_cast<std::uint8_t>(channel_mapping.size())); // output_channel_count
    p.push_back(static_cast<std::uint8_t>(substreams.size()));      // substream_count
    append(p, channel_mapping);
    return obu(audio_element, p);
}

// Object element with one mono substream per object.
inline Bytes object_element(unsigned id, unsigned codec, const std::vector<unsigned>& substreams) {
    Bytes p;
    leb128(p, id);
    p.push_back(2 << 5); // audio_element_type OBJECT_BASED
    leb128(p, codec);
    leb128(p, substreams.size());
    for (auto s : substreams) leb128(p, s);
    leb128(p, 0); // num_parameters
    leb128(p, 1); // objects_config_size
    p.push_back(static_cast<std::uint8_t>(substreams.size()));
    return obu(audio_element, p);
}

struct Polar {
    int azimuth{};   // degrees, left positive
    int elevation{}; // degrees, up positive
    unsigned distance{127}; // normalized distance * 127
};

// param_definition with mode 1: parameter blocks carry their own durations.
inline void parameter_definition(Bytes& p, unsigned id, unsigned rate) {
    leb128(p, id);
    leb128(p, rate);
    p.push_back(0x80); // param_definition_mode 1
}

inline void polar_bits(Bits& bits, const Polar& value) {
    bits.put(9, static_cast<std::uint32_t>(value.azimuth) & 0x1ff);
    bits.put(8, static_cast<std::uint32_t>(value.elevation) & 0xff);
    bits.put(7, value.distance);
}

// Cartesian coordinates as coded: x right, y front, z up, normalized by 127
// (8 bits) or 32767 (16 bits) (IAMF sections 3.7.3 and 3.9.6).
struct Cartesian {
    int x{}, y{}, z{};
};

inline void cartesian_bits(Bits& bits, unsigned width, const Cartesian& value) {
    const auto mask = (1u << width) - 1;
    bits.put(width, static_cast<std::uint32_t>(value.x) & mask);
    bits.put(width, static_cast<std::uint32_t>(value.y) & mask);
    bits.put(width, static_cast<std::uint32_t>(value.z) & mask);
}

struct MixElement {
    unsigned element_id{};
    unsigned mix_gain_id{};
    std::int16_t default_gain_q78{};
    // Object elements: a polar position definition (polar or dual polar).
    std::optional<unsigned> position_id;
    std::vector<Polar> default_positions;
    unsigned position_rate{}; // 0: the presentation's parameter rate
    std::optional<std::int16_t> gain_offset_q78;
    // 8 or 16: a Cartesian position definition of that width with these
    // defaults instead of the polar one.
    unsigned cartesian_width{};
    std::vector<Cartesian> default_cartesians;
    unsigned headphones_rendering_mode{}, binaural_filter_profile{};
};

inline void string(Bytes& out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
    out.push_back(0);
}

// Optional labels: (language, presentation annotation) pairs; each element is
// annotated "element <id>" in every language.
// One mix presentation with one sub-mix per entry of sub_mixes, each with its
// elements, its own output mix gain parameter and the given sound systems.
// Loudness and peak are fixture values.
inline Bytes mix_presentation_obu(unsigned id, unsigned rate, const std::vector<std::vector<MixElement>>& sub_mixes,
                                  const std::vector<unsigned>& output_gain_ids,
                                  const std::vector<std::pair<std::string_view, std::string_view>>& labels = {},
                                  const std::vector<unsigned>& sound_systems = {0}) {
    Bytes p;
    leb128(p, id);
    leb128(p, labels.size()); // count_label
    for (const auto& label : labels) string(p, label.first);
    for (const auto& label : labels) string(p, label.second);
    leb128(p, sub_mixes.size()); // num_sub_mixes
    for (std::size_t s = 0; s < sub_mixes.size(); ++s) {
        const auto& elements = sub_mixes[s];
        leb128(p, elements.size());
        for (const auto& e : elements) {
            leb128(p, e.element_id);
            for (std::size_t k = 0; k < labels.size(); ++k) string(p, "element " + std::to_string(e.element_id));
            p.push_back(static_cast<std::uint8_t>((e.headphones_rendering_mode << 6) |
                                                   (e.gain_offset_q78 ? 0x20 : 0) | (e.binaural_filter_profile << 3)));
            Bytes extension;
            if (e.position_id || e.gain_offset_q78) {
                leb128(extension, e.position_id ? 1 : 0); // num_parameters
                if (e.position_id && e.cartesian_width) {
                    // CART8 4, CART16 5, DUAL_CART8 7, DUAL_CART16 8.
                    const unsigned single = e.cartesian_width == 8 ? 4 : 5;
                    leb128(extension, e.default_cartesians.size() == 1 ? single : single + 3);
                    parameter_definition(extension, *e.position_id, e.position_rate ? e.position_rate : rate);
                    Bits bits;
                    for (const auto& value : e.default_cartesians) cartesian_bits(bits, e.cartesian_width, value);
                    append(extension, bits.bytes);
                } else if (e.position_id) {
                    leb128(extension, e.default_positions.size() == 1 ? 3 : 6); // POLAR or DUAL_POLAR
                    parameter_definition(extension, *e.position_id, e.position_rate ? e.position_rate : rate);
                    Bits bits;
                    for (const auto& value : e.default_positions) polar_bits(bits, value);
                    append(extension, bits.bytes);
                }
                if (e.gain_offset_q78) {
                    extension.push_back(0); // element_gain_offset_type: value
                    be16(extension, static_cast<std::uint16_t>(*e.gain_offset_q78));
                }
            }
            leb128(p, extension.size());
            append(p, extension);
            parameter_definition(p, e.mix_gain_id, rate);
            be16(p, static_cast<std::uint16_t>(e.default_gain_q78));
        }
        parameter_definition(p, output_gain_ids.at(s), rate);
        be16(p, 0);
        leb128(p, sound_systems.size()); // num_layouts
        for (const auto system : sound_systems) {
            p.push_back(static_cast<std::uint8_t>(0x80 | (system << 2))); // loudspeaker convention
            p.push_back(0);  // info_type
            be16(p, 0xe800); // integrated loudness -24 LKFS (Q7.8)
            be16(p, 0xff00); // digital peak -1 dBFS
        }
    }
    return obu(mix_presentation, p);
}

inline Bytes mix_presentation_obu(unsigned id, unsigned rate, const std::vector<MixElement>& elements,
                                  unsigned output_gain_id,
                                  const std::vector<std::pair<std::string_view, std::string_view>>& labels = {},
                                  const std::vector<unsigned>& sound_systems = {0}) {
    return mix_presentation_obu(id, rate, std::vector<std::vector<MixElement>>{elements}, {output_gain_id}, labels,
                                sound_systems);
}

struct PolarSubblock {
    unsigned duration{};
    unsigned animation{}; // 0 STEP, 3 INTER_LINEAR
    std::vector<Polar> values; // start (STEP) or end (INTER_LINEAR) per object
};

inline Bytes polar_block(unsigned id, const std::vector<PolarSubblock>& subblocks) {
    Bytes p;
    leb128(p, id);
    unsigned duration = 0;
    for (const auto& s : subblocks) duration += s.duration;
    leb128(p, duration);
    leb128(p, 0); // constant_subblock_duration
    leb128(p, subblocks.size());
    for (const auto& s : subblocks) {
        leb128(p, s.duration);
        leb128(p, s.animation);
        Bits bits;
        for (const auto& value : s.values) polar_bits(bits, value);
        append(p, bits.bytes);
    }
    return obu(parameter_block, p);
}

// Animation types (IAMF section 3.9.1): 0 STEP, 1 LINEAR, 2 BEZIER,
// 3 INTER_LINEAR, 4 INTER_BEZIER. The INTER types start where the previous
// subblock ended. control_time is control_point_relative_time in 1/256.
struct GainSubblock {
    unsigned duration{};
    unsigned animation{};
    std::int16_t start_q78{}, end_q78{}, control_q78{};
    unsigned control_time{};
};

// AnimatedParameterData of one value of the given width (section 3.9.1).
inline void animated_bits(Bits& bits, unsigned animation, unsigned width, std::uint32_t start, std::uint32_t end,
                          std::uint32_t control, unsigned control_time) {
    if (animation <= 2) bits.put(width, start);
    if (animation != 0) bits.put(width, end);
    if (animation == 2 || animation == 4) {
        bits.put(width, control);
        bits.put(8, control_time);
    }
}

inline Bytes gain_block(unsigned id, const std::vector<GainSubblock>& subblocks) {
    Bytes p;
    leb128(p, id);
    unsigned duration = 0;
    for (const auto& s : subblocks) duration += s.duration;
    leb128(p, duration);
    leb128(p, 0);
    leb128(p, subblocks.size());
    for (const auto& s : subblocks) {
        leb128(p, s.duration);
        leb128(p, s.animation);
        Bits bits;
        animated_bits(bits, s.animation, 16, static_cast<std::uint16_t>(s.start_q78), static_cast<std::uint16_t>(s.end_q78),
                      static_cast<std::uint16_t>(s.control_q78), s.control_time);
        append(p, bits.bytes);
    }
    return obu(parameter_block, p);
}

// One subblock of a Cartesian position parameter: STEP (values are the
// starts), INTER_LINEAR or INTER_BEZIER (values are the ends; Bezier adds
// a control point and relative time per coordinate).
struct CartesianSubblock {
    unsigned duration{};
    unsigned animation{};
    std::vector<Cartesian> values;
    std::vector<Cartesian> controls;
    std::vector<std::array<unsigned, 3>> control_times;
};

inline Bytes cartesian_block(unsigned id, unsigned width, const std::vector<CartesianSubblock>& subblocks) {
    Bytes p;
    leb128(p, id);
    unsigned duration = 0;
    for (const auto& s : subblocks) duration += s.duration;
    leb128(p, duration);
    leb128(p, 0);
    leb128(p, subblocks.size());
    const auto mask = (1u << width) - 1;
    for (const auto& s : subblocks) {
        leb128(p, s.duration);
        leb128(p, s.animation);
        Bits bits;
        for (std::size_t k = 0; k < s.values.size(); ++k) {
            const auto& v = s.values[k];
            const Cartesian c = s.animation == 4 ? s.controls.at(k) : Cartesian{};
            const std::array<unsigned, 3> t = s.animation == 4 ? s.control_times.at(k) : std::array<unsigned, 3>{};
            const int values[3]{v.x, v.y, v.z}, controls[3]{c.x, c.y, c.z};
            for (int axis = 0; axis < 3; ++axis) {
                const auto value = static_cast<std::uint32_t>(values[axis]) & mask;
                animated_bits(bits, s.animation, width, value, value, static_cast<std::uint32_t>(controls[axis]) & mask,
                              t[axis]);
            }
        }
        append(p, bits.bytes);
    }
    return obu(parameter_block, p);
}

// One audio frame OBU of a substream carrying a codec's frame. Nonzero trims
// set obu_trimming_status_flag and precede the payload inside obu_size (IAMF
// section 3.2).
inline Bytes audio_frame_obu(unsigned substream, const Bytes& frame, unsigned trim_end = 0, unsigned trim_start = 0) {
    Bytes p;
    if (substream > 17) leb128(p, substream);
    append(p, frame);
    const unsigned type = substream <= 17 ? 6 + substream : audio_frame;
    if (!trim_end && !trim_start) return obu(type, p);
    Bytes inner;
    leb128(inner, trim_end);
    leb128(inner, trim_start);
    append(inner, p);
    Bytes out{static_cast<std::uint8_t>(obu_type_byte(type) | 0x02)};
    leb128(out, inner.size());
    append(out, inner);
    return out;
}

// 16-bit little-endian LPCM; one or two interleaved channels per substream.
inline Bytes lpcm_frame(unsigned substream, const std::vector<std::int16_t>& interleaved, unsigned trim_end = 0,
                        unsigned trim_start = 0) {
    Bytes p;
    for (auto v : interleaved) {
        p.push_back(static_cast<std::uint8_t>(v));
        p.push_back(static_cast<std::uint8_t>(static_cast<std::uint16_t>(v) >> 8));
    }
    return audio_frame_obu(substream, p, trim_end, trim_start);
}

// A codec config OBU (IAMF section 3.11) with its decoder_config as given.
inline Bytes codec_config_obu(unsigned id, std::string_view codec, unsigned samples_per_frame,
                              const Bytes& decoder_config, std::int16_t roll_distance = 0) {
    Bytes p;
    leb128(p, id);
    tag(p, codec);
    leb128(p, samples_per_frame);
    be16(p, static_cast<std::uint16_t>(roll_distance));
    append(p, decoder_config);
    return obu(codec_config, p);
}

// A tone with its own frequency, polarity and onset for each signal.
inline std::int16_t tone(unsigned signal, std::int64_t sample) {
    const double frequency = 250.0 * (signal + 1);
    const double sign = signal % 2 ? -1.0 : 1.0;
    const double value = sign * 0.5 * std::sin(2 * 3.141592653589793 * frequency * double(sample) / 48000.0);
    return static_cast<std::int16_t>(std::lround(value * 32767));
}

// One stream, five mix presentations of one element each, 480-sample units:
// presentation 1 holds stereo 48 kHz LPCM element 10 (substream 0, tones 0
// and 1); presentations 2 to 5 hold element 20 in a codec IAMF does not
// define (codec_id zzzz), element 30 in 44.1 kHz
// LPCM, element 40 with a stereo base layer and a 5.1 layer, and element 50 in
// 48 kHz LPCM whose codec config has 960-sample frames. The profile's codec
// config limits rule out the 44.1 kHz and the 960-sample configs beside the
// first. Substream 0 and the substreams of element 40 carry audio frames: its
// stereo layer (substream 3, tones 2 and 3) and the L5/R5 pair, centre and
// LFE its 5.1 layer adds (substreams 4 to 6, tones 4 to 7).
struct MixedPresentations {
    Bytes bytes;
    std::size_t descriptor_bytes{};
    static constexpr unsigned frame = 480, units = 3;
};
inline MixedPresentations mixed_presentations() {
    constexpr unsigned frame = MixedPresentations::frame;
    MixedPresentations m;
    auto& s = m.bytes;
    append(s, ia_sequence_header());
    append(s, lpcm_codec_config(1, frame));
    // A codec_id outside the four IAMF defines, which parsers ignore (section
    // 3.5), with 1024-sample frames and an opaque decoder_config.
    append(s, codec_config_obu(2, "zzzz", 1024, {0x01, 0x02, 0x03}));
    append(s, lpcm_codec_config(3, frame, 16, 44100));
    append(s, lpcm_codec_config(5, 2 * frame));
    append(s, channel_element(10, 1, {0}, 1, 1));
    append(s, channel_element(20, 2, {1}, 1, 1));
    append(s, channel_element(30, 3, {2}, 1, 1));
    append(s, layered_channel_element(40, 1, {3, 4, 5, 6}, {{1, 1, 1}, {2, 3, 1}}));
    append(s, channel_element(50, 5, {7}, 1, 1));
    for (unsigned p = 1; p <= 5; ++p)
        append(s, mix_presentation_obu(p, 48000, {{10 * p, 40 + p, 0, {}, {}}}, 50 + p, {{"en-us", "p"}}));
    m.descriptor_bytes = s.size();
    for (unsigned u = 0; u < MixedPresentations::units; ++u) {
        append(s, obu(temporal_delimiter, {}));
        std::vector<std::int16_t> stereo(2 * frame);
        for (unsigned n = 0; n < frame; ++n) {
            stereo[2 * n] = tone(0, std::int64_t(u) * frame + n);
            stereo[2 * n + 1] = tone(1, std::int64_t(u) * frame + n);
        }
        append(s, lpcm_frame(0, stereo));
        std::vector<std::int16_t> base(2 * frame), pair(2 * frame), centre(frame), lfe(frame);
        for (unsigned n = 0; n < frame; ++n) {
            const auto at = std::int64_t(u) * frame + n;
            base[2 * n] = tone(2, at);
            base[2 * n + 1] = tone(3, at);
            pair[2 * n] = tone(4, at);
            pair[2 * n + 1] = tone(5, at);
            centre[n] = tone(6, at);
            lfe[n] = tone(7, at);
        }
        append(s, lpcm_frame(3, base));
        append(s, lpcm_frame(4, pair));
        append(s, lpcm_frame(5, centre));
        append(s, lpcm_frame(6, lfe));
    }
    return m;
}

// An IA sequence at one sample rate in units of 10 ms (rate / 100 samples):
// mono LPCM object element 10 (substream 0, tone 0) and stereo LPCM bed
// element 20 (substream 1, tones 1 and 2) with a -6 dB default mix gain. The
// position (parameter 40) and the output mix gain (parameter 32) run on a
// 1 kHz clock, ten ticks per unit: for three ticks the object stands at
// azimuth 30 and the gain at 0 dB, then the object moves linearly to azimuth
// -60 - u and the gain falls linearly to -12 dB. Without the object the bed
// stands alone.
struct RateStream {
    Bytes bytes;
    unsigned frame{};
    static constexpr unsigned parameter_rate = 1000, ticks = 10, step_ticks = 3;
};
inline RateStream rate_stream(std::uint32_t rate, unsigned units, unsigned sample_size = 16, bool object = true) {
    RateStream r;
    r.frame = rate / 100;
    auto& s = r.bytes;
    append(s, ia_sequence_header());
    append(s, lpcm_codec_config(1, r.frame, sample_size, rate));
    if (object) append(s, object_element(10, 1, {0}));
    append(s, channel_element(20, 1, {1}, 1, 1));
    std::vector<MixElement> elements{{20, 31, -6 * 256, {}, {}}};
    if (object) elements.insert(elements.begin(), {10, 30, 0, 40, {{30, 0, 127}}});
    append(s, mix_presentation_obu(100, RateStream::parameter_rate, elements, 32));
    for (unsigned u = 0; u < units; ++u) {
        append(s, obu(temporal_delimiter, {}));
        if (object)
            append(s, polar_block(40, {{RateStream::step_ticks, 0, {{30, 0, 127}}},
                                       {RateStream::ticks - RateStream::step_ticks, 3, {{-60 - int(u), 0, 127}}}}));
        append(s, gain_block(32, {{RateStream::step_ticks, 0, 0},
                                  {RateStream::ticks - RateStream::step_ticks, 1, 0, -12 * 256}}));
        auto sample = [&](unsigned signal, unsigned n) {
            const std::int32_t v = tone(signal, std::int64_t(u) * r.frame + n);
            return sample_size == 16 ? v : v * (std::int32_t{1} << (sample_size - 16));
        };
        auto frame = [&](std::initializer_list<unsigned> signals) {
            Bytes p;
            for (unsigned n = 0; n < r.frame; ++n)
                for (const auto signal : signals) {
                    const auto v = static_cast<std::uint32_t>(sample(signal, n));
                    for (unsigned b = 0; b < sample_size / 8; ++b) p.push_back(static_cast<std::uint8_t>(v >> (8 * b)));
                }
            return p;
        };
        if (object) append(s, audio_frame_obu(0, frame({0})));
        append(s, audio_frame_obu(1, frame({1, 2})));
    }
    return r;
}

// A channel element of loudspeaker_layout 15 with expanded_loudspeaker_layout
// `expanded` (IAMF section 3.6.2), ID 20, in mix presentation 100 at -6 dB
// (mix gain parameter 31, output mix gain 32), two units of `frame` samples:
// `substreams` LPCM substreams, the first `coupled` of them pairs, listed
// `listed` times in the element (the layer's count by default). Coded channel
// c carries one impulse per unit u, at sample expanded_impulse_at(c, u), of
// expanded_impulse(c): every channel at its own time, with its own magnitude
// and the opposite polarity of its neighbours. 9.1.6 (expanded code 8) codes
// its sixteen channels in nine substreams, seven of them pairs (FLc/FRc,
// FL/FR, SiL/SiR, BL/BR, TpFL/TpFR, TpSiL/TpSiR, TpBL/TpBR, FC, LFE1).
inline unsigned expanded_impulse_at(unsigned c, unsigned u) { return 3 + 7 * c + u; }
inline std::int16_t expanded_impulse_lpcm(unsigned c) {
    const int magnitude = 4096 + 1024 * int(c);
    return static_cast<std::int16_t>(c % 2 ? -magnitude : magnitude);
}
inline float expanded_impulse(unsigned c) { return float(expanded_impulse_lpcm(c)) / 32768.0f; }

inline Bytes expanded_layout_stream(unsigned expanded, unsigned substreams, unsigned coupled,
                                    std::optional<unsigned> listed = {}, unsigned frame = 480) {
    std::vector<unsigned> ids(listed.value_or(substreams));
    for (unsigned i = 0; i < ids.size(); ++i) ids[i] = i;
    Bytes bytes;
    const unsigned profile = substreams + coupled > 18 ? 5 : 4; // Advanced-2 for the 24-channel system H.
    append(bytes, ia_sequence_header(profile, profile));
    append(bytes, lpcm_codec_config(1, frame));
    ChannelLayer layer;
    layer.layout = 15;
    layer.substreams = substreams;
    layer.coupled = coupled;
    layer.expanded = expanded;
    append(bytes, layered_channel_element(20, 1, ids, {layer}));
    append(bytes, mix_presentation_obu(100, 48000, {{20, 31, -6 * 256, {}, {}}}, 32));
    for (unsigned u = 0; u < 2; ++u) {
        append(bytes, obu(temporal_delimiter, {}));
        unsigned channel = 0;
        for (unsigned i = 0; i < ids.size(); ++i) {
            const unsigned width = i < coupled ? 2 : 1;
            std::vector<std::int16_t> pcm(width * frame);
            for (unsigned w = 0; w < width; ++w)
                if (expanded_impulse_at(channel + w, u) < frame)
                    pcm[width * expanded_impulse_at(channel + w, u) + w] = expanded_impulse_lpcm(channel + w);
            append(bytes, lpcm_frame(i, pcm));
            channel += width;
        }
    }
    return bytes;
}

} // namespace iamf_fixture
