// SPDX-License-Identifier: Apache-2.0
// Experimental IAMF v2 adapter: pre-render audio element PCM, element and
// signal identity, parameter subblocks at exact times, and the binding of the
// selected mix presentation to owning scene frames. See docs/formats/iamf-oar.md.
#pragma once

#include "ooa/cpp_export.hpp"
#include "ooa/scene_frame.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ooa {

// Each stage reports separately; an earlier stage failing stops the later ones.
enum class IamfStage : std::uint8_t { obu, codec, element, binding };

enum class IamfStatus : std::uint8_t {
    ok,
    need_input,     // No complete temporal unit buffered.
    end_of_stream,  // finish() was called and every frame was delivered.
    invalid_data,   // Malformed or inconsistent input.
    unsupported,    // Valid IAMF outside the implemented subset.
    resource_limit, // Exceeds a declared limit.
    invalid_state,  // Call order violation, or a previous failure.
    not_found,      // The selected mix presentation is not in the stream.
};

struct IamfDiagnostic {
    IamfStage stage{};
    IamfStatus status{};
    std::uint64_t byte_offset{}; // Stream offset of the OBU or unit involved.
    std::optional<std::uint32_t> element_id;
    int decoder_error{};         // libiamf error code, 0 when not involved.
    std::string message;
};

enum class IamfElementType : std::uint8_t { channel_based, scene_based, object_based };

struct IamfElementInfo {
    std::uint32_t id{};
    IamfElementType type{};
    std::uint32_t channels{};       // Objects for an object element.
    std::uint32_t sample_rate{};
    std::uint32_t samples_per_frame{};
    std::optional<std::uint32_t> loudspeaker_layout; // IAMF code, channel elements.
    std::uint32_t sub_mix{};
    std::uint32_t headphones_rendering_mode{};
    std::uint32_t binaural_filter_profile{};
    std::uint32_t mix_gain_parameter_id{};
    std::optional<std::uint32_t> position_parameter_id;
    std::optional<double> gain_offset_db;
    std::optional<std::uint32_t> expanded_loudspeaker_layout; // With loudspeaker_layout 15.
};

enum class IamfAnimation : std::uint8_t { step, linear, bezier };

struct IamfAnimatedValue {
    double start{}, end{}, control{}, control_relative_time{};
    // Bezier: N_ctrl, the sample of the control point on the element's clock
    // (IAMF section 7.5.3); begin_sample of the subblock otherwise. A control
    // point at relative time 0 makes the curve linear (section 3.9.1).
    std::int64_t control_sample{};
};

// One subblock. Values are the decoded IAMF quantities: gains in dB; polar
// azimuth and elevation in degrees (left and up positive) and the normalized
// distance; Cartesian x, y, z in the unit cube.
struct IamfSubblock {
    // Where the subblock applies, in samples of the element's clock from the
    // start of the stream: its parameter block's first sample plus
    // floor(ticks * sample_rate / parameter_rate) (IAMF section 7.5). A linear
    // value moves from start at begin_sample to end at end_sample, the next
    // subblock's begin_sample.
    std::int64_t begin_sample{};
    std::int64_t end_sample{};
    // On the parameter's own clock: the first sample of the parameter block,
    // and ticks of parameter_rate counted from that sample.
    std::int64_t block_start_sample{};
    std::uint64_t begin_tick{};
    std::uint64_t duration_ticks{};
    IamfAnimation animation{};
    std::uint32_t count{}; // Objects for positions, 1 for a gain.
    std::array<std::array<IamfAnimatedValue, 3>, 2> values{};
};

enum class IamfParameterType : std::uint8_t { mix_gain, polar, cartesian };

struct IamfParameter {
    std::uint32_t id{};
    std::uint32_t rate{};
    IamfParameterType type{};
    bool defaulted{}; // No parameter block covered this frame; the definition's default holds.
    std::vector<IamfSubblock> subblocks; // Every subblock overlapping the frame.
};

struct IamfElementFrame {
    std::uint32_t element_id{};
    // One plane per channel or object, pre-render, in the element's channel order.
    std::vector<SignalPlane> planes;
    IamfParameter mix_gain;
    std::optional<IamfParameter> position;
};

struct IamfFrame {
    std::uint64_t unit{};          // Temporal unit index from stream start.
    std::uint64_t source_byte_offset{}; // First byte of the unit's OBUs.
    FrameInfo info;                // start_sample counts all decoded samples.
    std::vector<IamfElementFrame> elements;
    std::vector<IamfParameter> output_mix_gains;
    // Object, channel and scene-based elements bound to the scene model when
    // every element of the presentation is representable; otherwise null with
    // binding_error set, and the parameters above stay as delivered. Moving
    // polar positions use IamfPositionRamp, following the great-circle path of
    // IAMF section 7.5.2; scene-based elements become an HoaScene of ACN/SN3D
    // components.
    std::shared_ptr<const SceneFrame> scene;
    std::optional<IamfDiagnostic> binding_error;
};

struct IamfReaderConfig {
    std::optional<std::uint32_t> mix_presentation_id; // Default: the first mix presentation in the stream.
    std::uint64_t epoch{};
    // Media time of the first pushed temporal unit, in samples: the decode
    // time of a container sample when decoding starts after a seek.
    std::int64_t start_sample{};
    // The playback layout, as an IAMF sound_system (section 3.7.5: 0 to 9 for
    // BS.2051 systems A to J, 10 7.1.2, 11 3.1.2, 12 mono, 13 9.1.6, 14
    // 7.1.5.4), that picks the layer of a scalable channel element (section
    // 7.2): the matching layer, else the first layer covering the playback
    // layout's horizontal, LFE and height channels. OOA also requires bottom
    // channel coverage. The highest layer is used if none covers the layout
    // or if this setting is omitted.
    std::optional<std::uint32_t> playback_sound_system;
    std::uint32_t max_elements{28};  // IAMF Advanced-2 limits.
    std::uint32_t max_channels{28};
    std::uint32_t max_buffered_bytes{2u << 20}; // One maximal OBU.
};

// On headphones, each scalable channel element selects its own layer:
// stereo playback for headphones_rendering_mode 0, highest layer for 1/2.
// playback_sound_system applies only to speakers.
enum class IamfPlayback : std::uint8_t { speakers, headphones };

// The descriptor OBUs of an IA sequence as written, whatever their codecs:
// what a stream offers before anything is decoded.
struct IamfCodecDescriptor {
    std::uint32_t id{};
    std::string codec; // Four-character code: ipcm, Opus, mp4a, fLaC.
    std::uint32_t samples_per_frame{};
    std::int16_t roll_distance{};
    // LPCM and FLAC: from the decoder config; Opus: 48 kHz; AAC-LC: from a
    // decoder config IAMF allows (section 3.13.2), else none.
    std::optional<std::uint32_t> sample_rate;
    std::optional<std::uint32_t> sample_size; // LPCM bits per sample.
};

struct IamfElementDescriptor {
    std::uint32_t id{};
    IamfElementType type{};
    std::uint32_t codec_config_id{};
    std::vector<std::uint32_t> substreams;
    std::uint32_t channels{};                        // Of the highest layer, the objects, or the ambisonics output.
    std::uint32_t layers{};                          // Channel elements: scalable layers.
    std::optional<std::uint32_t> loudspeaker_layout; // Channel elements: the highest layer's IAMF code.
    std::vector<std::uint32_t> layer_layouts;        // Channel elements: each layer's IAMF code, the first first.
    std::optional<std::uint32_t> expanded_loudspeaker_layout; // A first layer of layout 15: its expanded code.
};

struct IamfLabel {
    std::string language;
    std::string text;
};

struct IamfMixElement {
    std::uint32_t element_id{};
    std::vector<std::string> annotations; // One per presentation label language.
    std::uint32_t headphones_rendering_mode{};
    std::uint32_t binaural_filter_profile{};
    std::uint32_t mix_gain_parameter_id{};
    double default_mix_gain_db{};
};

struct IamfLayoutDescriptor {
    std::uint32_t layout_type{};                // 2: loudspeakers (sound system convention), 3: binaural.
    std::optional<std::uint32_t> sound_system;  // IAMF sound system code for layout type 2.
};

struct IamfSubMixDescriptor {
    std::vector<IamfMixElement> elements;
    std::uint32_t output_mix_gain_parameter_id{};
    double default_output_mix_gain_db{};
    std::vector<IamfLayoutDescriptor> layouts;
};

struct IamfPresentationDescriptor {
    std::uint32_t id{};
    std::vector<IamfLabel> annotations;
    std::vector<IamfSubMixDescriptor> sub_mixes;
};

struct IamfDescriptors {
    std::uint32_t primary_profile{}, additional_profile{};
    std::vector<IamfCodecDescriptor> codecs;
    std::vector<IamfElementDescriptor> elements;
    std::vector<IamfPresentationDescriptor> presentations;
    std::uint64_t descriptor_bytes{}; // Where the first data OBU begins.
};

// Reads the descriptor OBUs at the start of an IAMF stream. Returns ok once a
// data OBU follows them (or at_end after complete descriptors), need_input when
// the bytes stop inside them, or a diagnostic for malformed input. Codecs and
// layouts outside what this library decodes are listed, not refused.
[[nodiscard]] OOA_CPP_PUBLIC IamfStatus describe_iamf(std::span<const std::uint8_t> bytes, bool at_end,
                                                      IamfDescriptors& descriptors, IamfDiagnostic& diagnostic);

// The codecs IamfReader decodes, as IAMF codec_id four-character codes.
[[nodiscard]] OOA_CPP_PUBLIC std::vector<std::string> iamf_decoded_codecs();
// The sample rates IamfReader decodes a codec at, the ones IAMF allows it:
// 48 kHz for Opus, 16, 32, 44.1, 48 and 96 kHz for LPCM, the common FLAC
// rates from 8 to 192 kHz, and the AAC-LC rates from 7.35 to 96 kHz. Empty for
// a codec it does not decode.
[[nodiscard]] OOA_CPP_PUBLIC std::vector<std::uint32_t> iamf_decoded_sample_rates(std::string_view codec);

// What IamfReader(config) makes of a stream's descriptor OBUs: nothing when
// it configures the selected mix presentation (config.mix_presentation_id, or
// the first in the stream), otherwise the diagnostic it reports. That covers
// a presentation this library cannot decode, one libiamf's IA
// profile checks drop (IAMF section 6.2), an ID the stream does not carry
// (not_found), the reader's limits and malformed descriptors. bytes begins the
// stream; nothing after the descriptor OBUs is read, so data OBUs can still be
// invalid. Scene binding and OAR input support are separate from decoding.
[[nodiscard]] OOA_CPP_PUBLIC std::optional<IamfDiagnostic> iamf_presentation_support(std::span<const std::uint8_t> bytes,
                                                                                    const IamfReaderConfig& config = {});
[[nodiscard]] OOA_CPP_PUBLIC std::optional<IamfDiagnostic> iamf_presentation_support(std::span<const std::uint8_t> bytes,
                                                                                    const IamfReaderConfig& config,
                                                                                    IamfPlayback playback);

// Serial worker. push() buffers bytes and decodes every complete temporal unit;
// pop() returns them in order. reset() discards all state; the next push starts
// with the descriptor OBUs again.
class IamfReader final {
public:
    OOA_CPP_PUBLIC explicit IamfReader(IamfReaderConfig config = {});
    OOA_CPP_PUBLIC IamfReader(IamfReaderConfig config, IamfPlayback playback);
    OOA_CPP_PUBLIC ~IamfReader();
    IamfReader(const IamfReader&) = delete;
    IamfReader& operator=(const IamfReader&) = delete;

    [[nodiscard]] OOA_CPP_PUBLIC IamfStatus push(std::span<const std::uint8_t> bytes);
    // Accept a prefix of bytes up to one ready frame; pop it before retrying
    // the remainder. An already queued frame returns ok with consumed = 0.
    [[nodiscard]] OOA_CPP_PUBLIC IamfStatus push_until_frame(std::span<const std::uint8_t> bytes, std::size_t& consumed);
    [[nodiscard]] OOA_CPP_PUBLIC IamfStatus finish();
    [[nodiscard]] OOA_CPP_PUBLIC std::optional<IamfFrame> pop();
    OOA_CPP_PUBLIC void reset();

    [[nodiscard]] OOA_CPP_PUBLIC const std::vector<IamfElementInfo>& elements() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC std::optional<std::uint32_t> mix_presentation_id() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC const IamfDiagnostic& diagnostic() const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Scene-model identities: bit 40 set, the IAMF audio_element_id in bits 8 to
// 39 and the channel or object index below. The marker keeps element 0,
// channel 0 apart from the null identity; the IAMF ID itself stays in
// IamfElementFrame::element_id.
inline constexpr std::uint64_t iamf_identity_marker = std::uint64_t{1} << 40;
[[nodiscard]] constexpr ElementId iamf_element_id(std::uint32_t element, std::uint32_t index) noexcept {
    return ElementId{iamf_identity_marker | (std::uint64_t{element} << 8) | (index & 0xff)};
}
[[nodiscard]] constexpr SignalId iamf_signal_id(std::uint32_t element, std::uint32_t index) noexcept {
    return SignalId{iamf_identity_marker | (std::uint64_t{element} << 8) | (index & 0xff)};
}

} // namespace ooa
