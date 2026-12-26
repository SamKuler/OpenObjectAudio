// SPDX-License-Identifier: Apache-2.0
#include "native_auto.hpp"
#include "height.hpp"

namespace ooa::dts {
using namespace std::string_view_literals;

namespace channel {
using Output = CoreDecoder::Output;

Source source(const DtsAccessUnitResult& unit) {
    using enum DtsHdComponentKind;
    const auto mask = unit.asset().component_mask;
    if (unit.has_hd() && !unit.asset().one_to_one) {
        if (!unit.asset().representation_type && mask == static_cast<unsigned>(core)) return Source::matrix_input;
        if (xll_matrix_input(unit.asset())) return Source::matrix_xll;
        throw "unsupported_dts_channel_representation"sv;
    }
    const bool has_core = unit.has_hd() ? (mask & (0x001u | static_cast<unsigned>(core))) != 0
                                        : unit.has_core();
    if (mask & static_cast<unsigned>(xll)) return has_core ? Source::ma : Source::xll;
    if (mask == static_cast<unsigned>(lbr)) return Source::express;
    if (!has_core) throw "unsupported_dts_channel_source"sv;
    if (mask & (static_cast<unsigned>(xxch) | static_cast<unsigned>(x96) | static_cast<unsigned>(xbr)))
        return Source::hra;
    // A separate Core can be selected directly by the directory. Neither
    // auxiliary payloads nor other component masks are plain Core assets.
    if (unit.has_hd() && mask != static_cast<unsigned>(core) && !matches_components(unit, 0))
        throw "unsupported_dts_channel_components"sv;
    if (!unit.core.extension_present) return Source::core;
    if (unit.core.extension_id == 0) return Source::es;
    if (unit.core.extension_id == 2) return Source::x96;
    if (unit.core.extension_id == 6) return Source::hra;
    throw "unsupported_dts_core_extension"sv;
}

Decoder make_decoder(Source kind, [[maybe_unused]] core::JointCoding coding) {
    switch (kind) {
    case Source::core: return CoreDecoder{Output::core};
    case Source::matrix_input: return CoreDecoder{Output::matrix_input};
    case Source::matrix_xll: return XllBedDecoder{{}, XllBedDecoder::Output::matrix};
    case Source::es: return CoreDecoder{Output::es};
    case Source::ma: return CoreDecoder{Output::xll};
    case Source::xll: return XllBedDecoder{};
#ifdef OOA_HAVE_DTS_HRA
    case Source::hra: return CoreDecoder{Output::hra, coding};
#endif
#ifdef OOA_HAVE_DTS_X96
    case Source::x96: return CoreDecoder{Output::x96};
#endif
#ifdef OOA_HAVE_DTS_LBR
    case Source::express: return LbrDecoder{};
#endif
    default: throw "unsupported_dts_channel_decoder"sv;
    }
}

} // namespace channel

DtsPcmResult NativeAutoDecoder::decode(std::span<const std::uint8_t> packet, bool preroll) try {
    auto unit = selection_.read(packet);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != packet.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = DtsDecodeFailure::framing,
                .error_offset = unit.status == DtsProbeStatus::frame_ready ? unit.consumed_bytes : unit.byte_offset};
    if (const auto error = selection_.apply(unit, packet); !error.empty()) return packet_failure(error);

    // A Core-only decoder also accepts richer AUs when explicitly requested.
    // Re-evaluate every directory before advancing its prediction state.
    const auto kind = channel::source(unit);
    if (channel::requires_matrix(kind)) return packet_failure("unsupported_dts_matrix_requires_mix");
    if (decoder_ && kind != source_) return packet_failure("unsupported_dts_channel_codec_change");
    if (!decoder_) {
        using enum DtsPresentation;
        const auto mode = presentation_.value_or(automatic);
        const bool objects = mode != automatic && mode != compatibility_bed;
        if (kind == channel::Source::ma) {
            // A mix voice consumes the encoded bed. Only a single programme
            // can unfold the extension on each complete, scheduled XLL frame.
            using Output = CoreDecoder::Output;
            const auto output = objects ? Output::objects : mode == automatic ? Output::auto_heights : Output::xll;
            decoder_.emplace(std::in_place_type<CoreDecoder>, output, core::JointCoding::automatic,
                             std::nullopt, presentation_);
        } else {
            if (objects)
                return {.error = "DTS-HD objects require an XLL bed with Core",
                        .failure = DtsDecodeFailure::unsupported_heights};
            // Compatibility readers use the preceding full-band channel
            // for XXCH source 1. Native auto keeps ambiguous joins explicit.
            const auto coding = presentation_ ? core::JointCoding::dca : core::JointCoding::automatic;
            decoder_.emplace(channel::make_decoder(kind, coding));
        }
        source_ = kind;
    }
    auto result = std::visit([&](auto& decoder) {
        using T = std::decay_t<decltype(decoder)>;
        if constexpr (std::is_same_v<T, CoreDecoder>)
            return decoder.decode_selected(unit, packet, preroll);
        else if constexpr (std::is_same_v<T, XllBedDecoder>) {
            auto pcm = decoder.decode_asset(unit, packet, preroll, presentation_);
            // Only the frame due after buffering can identify the extension.
            if (pcm && !decoder.waiting() && presentation_ != DtsPresentation::compatibility_bed &&
                height_prefix(unit.asset().xll))
                return DtsPcmResult{.error = "DTS:X fixed heights require a Core reference",
                                    .failure = DtsDecodeFailure::unsupported_heights};
            return pcm;
        } else return decoder.decode_asset(unit, packet, preroll);
    }, *decoder_);
    if (result && presentation_) {
        // Embedded XXCH without ExSS is an ES carrier in the legacy API.
        if (kind == channel::Source::hra && !unit.has_hd()) result.profile = DtsPcmProfile::es;
        order_compatibility_bed(result);
    }
    return result;
} catch (std::string_view error) {
    return packet_failure(error);
}

const char* NativeAutoDecoder::backend_profile() const noexcept {
    using enum channel::Source;
    // Compatibility selectors report the coded profile of the output.
    if (!decoder_ || presentation_) return nullptr;
    switch (source_) {
    case core: return "native_core";
    case es: return "native_es";
    case x96: return "native_96_24";
    case hra: return "native_hra";
    case ma: return this->core()->fixed_heights() ? "native_fixed_heights" : "native_xll_core";
    case xll: return "native_xll_bed";
    case express: return "native_express";
    default: return nullptr;
    }
}

} // namespace ooa::dts
