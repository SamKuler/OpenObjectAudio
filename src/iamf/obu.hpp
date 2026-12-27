// SPDX-License-Identifier: Apache-2.0
// IAMF OBU framing and descriptor payload parsing shared by describe_iamf()
// and IamfReader. Every reader is bounded by its span; a malformed or
// truncated payload yields nothing.
#pragma once

#include "ooa/iamf_reader.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ooa::iamf_detail {

constexpr unsigned obu_codec_config = 0;
constexpr unsigned obu_audio_element = 1;
constexpr unsigned obu_mix_presentation = 2;
constexpr unsigned obu_parameter_block = 3;
constexpr unsigned obu_temporal_delimiter = 4;
constexpr unsigned obu_audio_frame = 5;     // Explicit substream ID.
constexpr unsigned obu_audio_frame_id0 = 6; // 6..23 carry substream IDs 0..17.
constexpr unsigned obu_audio_frame_id17 = 23;
constexpr unsigned obu_metadata = 24;
constexpr unsigned obu_sequence_header = 31;
constexpr std::size_t obu_max_size = 2u << 20; // IAMF section 3.2: an OBU is at most 2 MB.
constexpr unsigned binaural_layout = 9; // IAMF §3.6.1, already rendered left/right ears.
constexpr std::uint32_t profile_base_advanced = 3;
constexpr std::uint32_t profile_advanced_2 = 5; // IAMF section 4: Simple 0 ... Advanced-2 5.

inline bool audio_frame(unsigned type) { return type >= obu_audio_frame && type <= obu_audio_frame_id17; }

// The libiamf prefix selects LPCM, libopus, libFLAC and optional native AAC-LC.
inline const std::vector<std::string>& decoded_codecs() {
    static const std::vector<std::string> codecs{
        "ipcm",
#ifdef OOA_IAMF_OPUS
        "Opus",
#endif
#ifdef OOA_IAMF_FLAC
        "fLaC",
#endif
#ifdef OOA_IAMF_AAC
        "mp4a",
#endif
    };
    return codecs;
}
// The sample rates IAMF allows a codec (sections 3.13.1 to 3.13.4): Opus is
// timed at 48 kHz, LPCM takes five rates, FLAC the common rates of RFC 9639
// section 9.1.2 (STREAMINFO sample rate codes 1 to 11, 8 to 192 kHz), AAC-LC
// the rates of samplingFrequencyIndex 0 to 12 (7.35 to 96 kHz).
inline std::span<const std::uint32_t> codec_sample_rates(std::string_view codec) {
    static constexpr std::uint32_t opus[]{48000};
    static constexpr std::uint32_t lpcm[]{16000, 32000, 44100, 48000, 96000};
    static constexpr std::uint32_t flac[]{8000, 16000, 22050, 24000, 32000, 44100, 48000, 88200, 96000, 176400, 192000};
    static constexpr std::uint32_t aac[]{7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 64000,
                                         88200, 96000};
    if (codec == "Opus") return opus;
    if (codec == "ipcm") return lpcm;
    if (codec == "fLaC") return flac;
    if (codec == "mp4a") return aac;
    return {};
}
// Why a codec configuration is not decoded, or nothing when it is: a decoded
// codec at a rate IAMF allows it. An AAC-LC config also needs the decoder
// config, frame length and roll distance of section 3.13.2 and 3.5: the
// catalogue knows its sample rate only from a decoder config IAMF allows.
inline std::optional<std::string> codec_refusal(const IamfCodecDescriptor& c) {
    const auto& codecs = decoded_codecs();
    if (std::ranges::find(codecs, c.codec) == codecs.end()) return "codec " + c.codec + " is not decoded by this build";
    if (c.codec == "mp4a") {
        if (!c.sample_rate)
            return std::string("the mp4a decoder config is not the AAC-LC configuration IAMF allows (section 3.13.2)");
        if (c.samples_per_frame != 1024)
            return "mp4a frames are 1024 samples, the codec config gives " + std::to_string(c.samples_per_frame);
        if (c.roll_distance != -1)
            return "mp4a needs audio_roll_distance -1, the codec config gives " + std::to_string(c.roll_distance);
    }
    const auto rate = c.sample_rate;
    if (!rate || std::ranges::find(codec_sample_rates(c.codec), *rate) == codec_sample_rates(c.codec).end())
        return "sample rate " + (rate ? std::to_string(*rate) + " Hz" : std::string("unknown")) +
               " is not one IAMF allows for " + c.codec;
    return {};
}

std::optional<std::uint64_t> read_leb128(std::span<const std::uint8_t> bytes, std::size_t& i);

struct AudioTrim {
    std::uint64_t start{}, end{};
    bool operator==(const AudioTrim&) const = default;
};

struct Obu {
    unsigned type{};
    std::uint8_t flags{};  // obu_redundant_copy, the trimming / optional-fields flag, obu_extension_flag.
    std::size_t header{};  // Header byte and obu_size.
    std::size_t payload{}; // obu_size: optional header fields and the payload.
    std::size_t body{};    // Offset of the payload proper from the start of the OBU.
    AudioTrim trim;        // Original LEB128 counts, before the codec backend narrows them.
    std::size_t size() const { return header + payload; }
};

enum class Framing { complete, need_more, invalid_size, invalid_header, too_large };

// One OBU header (IAMF section 3.2): obu_type, obu_redundant_copy, a flag that
// is obu_trimming_status_flag on audio frames, obu_extension_flag and
// obu_size; then the trim counts and the extension header when flagged. The
// optional fields lie inside obu_size. leb128 values longer than 8 bytes are invalid.
Framing frame_obu(std::span<const std::uint8_t> bytes, Obu& obu);

// An IA sequence header payload opens with ia_code "iamf" and the two profile
// bytes (section 3.4).
inline bool ia_code(std::span<const std::uint8_t> payload) {
    return payload.size() >= 6 && std::equal(payload.begin(), payload.begin() + 4, "iamf");
}

enum class SequenceStart { iamf, other, need_more };

// Whether bytes begin an IA sequence as IamfReader and describe_iamf() read
// one: the first OBU frames within its bounds, is an IA sequence header and
// carries ia_code. need_more while the bytes are a consistent prefix of one;
// an invalid size or extension, a size beyond 2 MB, another OBU type or other
// code bytes give other as soon as they are seen.
SequenceStart sequence_start(std::span<const std::uint8_t> bytes);

// One OBU of the descriptor section, read the same way by describe_iamf()
// and IamfReader: the IA sequence header first, then codec configs, audio
// elements and mix presentations, each recorded once by ID (a redundant copy
// of a known ID is skipped, a repeat without obu_redundant_copy is invalid).
// The last mix presentation closes the section, even before a reserved OBU.
// Nothing here decides what this library decodes: presentation_precheck()
// and libiamf do, for the presentation that is selected.
struct DescriptorStep {
    bool ends{};
    std::optional<std::string> error; // Invalid data, described.
    std::optional<std::uint32_t> element;
};
// The catalogue and streaming reader see the same parameter namespace
// until the end of an IA sequence's descriptor section (IAMF §§3.8–3.9).
struct DescriptorContext {
    struct Parameter {
        std::uint32_t type, rate;
        bool timing_in_block;
        bool operator==(const Parameter&) const = default;
    };
    bool header_seen{};
    std::map<std::uint32_t, Parameter> parameters;
    std::optional<std::uint32_t> conflict;
};
DescriptorStep record_descriptor(IamfDescriptors& out, DescriptorContext& context, const Obu& obu,
                                 std::span<const std::uint8_t> payload);

// What the descriptors alone show about decoding a mix presentation: why this
// library cannot (an unknown ID, a codec it does not decode, a sample rate
// IAMF does not allow the codec, more than two sub-mixes, a missing
// reference, or a codec config or presentation the IA profile rules drop),
// or nothing. IamfReader asks it before libiamf configures, which can still
// drop the presentation; iamf_presentation_support() gives both answers.
std::optional<IamfDiagnostic> presentation_precheck(const IamfDescriptors& descriptors, std::uint32_t id);

// After reader configuration, is there an OAR target for this channel element?
std::optional<std::string> oar_channel_refusal(const IamfElementDescriptor& element, const IamfCodecDescriptor& codec);

std::optional<IamfCodecDescriptor> parse_codec_config(std::span<const std::uint8_t> payload);
std::optional<IamfElementDescriptor> parse_audio_element(std::span<const std::uint8_t> payload,
                                                        DescriptorStep* detail = nullptr,
                                                        DescriptorContext* context = nullptr);
std::optional<IamfPresentationDescriptor> parse_mix_presentation(std::span<const std::uint8_t> payload,
                                                                 DescriptorContext* context = nullptr);

} // namespace ooa::iamf_detail
