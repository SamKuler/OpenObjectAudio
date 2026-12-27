// SPDX-License-Identifier: Apache-2.0
#include "core.hpp"
#include "speaker_masks.hpp"

#include <algorithm>
#include <utility>

namespace ooa::dts {
namespace {
using enum SpeakerRole;
using Failure = DtsDecodeFailure;

// C.3.5 precedes synthesis. Keep the carry from XBR or X96 and the
// butterfly until the filter bank selects its own headroom.
template<class Block>
void restore_pair(std::vector<std::vector<Block>>& signals, std::size_t left) {
    auto& a = signals[left];
    auto& b = signals[left + 1];
    for (std::size_t i = 0; i < a.size(); ++i) {
        for (std::size_t band = 0; band < a[i].size(); ++band) {
            const auto sum = a[i][band], difference = b[i][band];
            a[i][band] = sum + difference;
            b[i][band] = sum - difference;
        }
    }
}

// Preserve the established Q23 predictor for XLL residuals, including
// preroll and independent AUs that prime a later residual.
void restore_xll_pair(std::span<CorePlane> planes, std::size_t left) {
    auto& a = planes[left].samples;
    auto& b = planes[left + 1].samples;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto sum = a[i], difference = b[i];
        a[i] = std::clamp(sum + difference, -8388608, 8388607);
        b[i] = std::clamp(sum - difference, -8388608, 8388607);
    }
}

void remove_back_centre(std::span<CorePlane, 3> surrounds) {
    // ES carries Cs at equal power in both compatible surrounds.
    const auto& centre_feed = surrounds.back().samples;
    for (auto& plane : surrounds.first<2>()) {
        auto& samples = plane.samples;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const auto fold = (std::int64_t{centre_feed[i]} * 23170 + 16384) >> 15;
            samples[i] = static_cast<std::int32_t>(std::clamp<std::int64_t>(samples[i] - fold, -8388608, 8388607));
        }
    }
}

// ExSS navigation has already bounded each component. Select the whole
// declared channel presentation before advancing any prediction state.
CoreExtensions read_extensions(const DtsAccessUnitResult& unit, std::span<const std::uint8_t> exss,
                               bool x96_only) {
    const auto& asset = unit.asset();
    CoreExtensions streams;
    unsigned mask{};
    const auto parts = std::span(asset.components).first(asset.component_count);
    for (const auto& component : parts.subspan(asset.first_extension_index())) {
        const auto bytes = exss.subspan(component.byte_offset, component.byte_count);
        switch (component.kind) {
        case DtsHdComponentKind::x96: streams.x96 = bytes; break;
        case DtsHdComponentKind::xbr: streams.xbr = bytes; break;
        case DtsHdComponentKind::xxch: streams.xxch = bytes; break;
        default: throw std::string_view("unsupported_dts_hra_component");
        }
        mask |= static_cast<unsigned>(component.kind);
    }
    const bool embedded_xxch = unit.core.extension_present && unit.core.extension_id == 6;
    if ((!mask && !embedded_xxch) || !matches_components(unit, mask) ||
        (x96_only && mask != static_cast<unsigned>(DtsHdComponentKind::x96)) ||
        (unit.core.extension_present && (!streams.xxch.empty() ||
                                         (unit.core.extension_id == 2 && !streams.x96.empty()) ||
                                         (x96_only && unit.core.extension_id != 0))))
        throw std::string_view("unsupported_dts_hra_combination");
    return streams;
}

DtsPcmResult interleave(unsigned rate, unsigned frames, unsigned padding,
                        std::span<const CorePlane> planes, DtsPcmProfile profile) {
    DtsPcmResult result;
    result.profile = profile;
    result.sample_rate = rate;
    // §5.4.2. Alignment follows synthesis. Keep the zero tail out of
    // predictor and filter history for a possible second termination AU.
    result.core_padding_samples = padding;
    result.frames = frames + padding;
    result.channels = static_cast<unsigned>(planes.size());
    result.pcm.resize(result.frames * planes.size());
    for (const auto& speaker : hd_speakers) {
        const auto plane = std::ranges::find(planes, speaker.role, &CorePlane::role);
        if (plane == planes.end()) continue;
        const auto dest = result.speakers.size();
        for (unsigned i = 0; i < frames; ++i)
            result.pcm[i * planes.size() + dest] = static_cast<float>(plane->samples[i]) * 0x1p-23f;
        result.speakers.push_back(speaker.role);
    }
    return result;
}
} // namespace

void CoreDecoder::reset() noexcept {
    *this = CoreDecoder(output_, subbands_.joint_coding(), selection_.presentation, presentation_);
}

DtsPcmResult CoreDecoder::decode(std::span<const std::uint8_t> bytes, bool preroll) {
    if (failed_) return {.error = "DTS Core decoder requires reset", .failure = Failure::backend};
    failed_ = true;
    auto unit = selection_.read(bytes);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    if (const auto error = selection_.apply(unit, bytes); !error.empty()) return packet_failure(error);
    return decode_selected(unit, bytes, preroll);
}

DtsPcmResult CoreDecoder::decode_selected(DtsAccessUnitResult& unit, std::span<const std::uint8_t> bytes,
                                          bool preroll) try {
    if (uses_xll() || output_ == Output::hra) {
        auto result = group_.decode(unit, bytes, 0, preroll, [&](auto& part, auto packet, bool prime) {
            return decode_asset(part, packet, prime, &group_);
        });
        failed_ = !result && !result.error.empty();
        return result;
    }
    const auto previous = span_.count();
    if (previous && preroll != priming_span_) return packet_failure("incomplete_dts_core_preroll");
    if (output_ == Output::core || output_ == Output::mono_a || output_ == Output::mono_b) {
        if (const auto error = span_.push(unit, bytes); !error.empty()) return packet_failure(error);
        if (span_.pending()) {
            priming_span_ = preroll;
            failed_ = false;
            return {};
        }
    }
    core_aus_ = unit.core.in_exss ? previous + 1 : 0;
    return decode_asset(unit, bytes, preroll);
} catch (std::string_view error) {
    failed_ = true;
    return packet_failure(error);
}

bool CoreDecoder::prime_asset(DtsAccessUnitResult& unit, std::span<const std::uint8_t> bytes, bool fresh) {
    if (output_ == Output::hra || uses_xll()) {
        if (!unit.has_core()) {
            // Only inactive split tracks need their own packet storage.
            // Keep the selected payload and its extension offsets together.
            auto& asset = unit.asset();
            const auto base = asset.byte_offset;
            bytes = bytes.subspan(unit.exss_offset + base, asset.byte_count);
            unit.exss_offset = 0;
            asset.byte_offset = 0;
            for (auto& component : std::span(asset.components).first(asset.component_count))
                component.byte_offset -= base;
            auto& xll = asset.xll;
            for (auto* pos : {&xll.navi_offset, &xll.tail_offset, &xll.aligned_tail_offset})
                if (*pos) *pos -= base;
        }
        // A single Core can predict several different extension intervals.
        // This group advances independently of the active mix.
        auto result = group_.replay(unit, bytes, 0, true, [&](auto& part, auto packet, bool, auto& pcm) {
            if (fresh && !group_.independent_start(part)) return false;
            fresh = false;
            pcm = decode_asset(part, packet, true, &group_);
            return static_cast<bool>(pcm);
        });
        return group_.pending() || result;
    }
    // For an unextended Core the entire window can be synthesized once.
    const auto count = span_.count() + 1;
    if (!span_.push(unit, bytes).empty()) return false;
    if (span_.pending()) return true;
    if (fresh && (unit.core.bytes[10] & 1)) return false;
    unit.hd.duration_samples *= count;
    const auto pcm = decode_asset(unit, bytes, true);
    if (count > 1) span_.reset();
    return static_cast<bool>(pcm);
}

DtsPcmResult CoreDecoder::decode_asset(DtsAccessUnitResult& unit, std::span<const std::uint8_t> bytes,
                                       bool preroll, CoreGroup* group) try {
    const bool split = group && !unit.has_core() && unit.asset().components[0].kind == DtsHdComponentKind::core;
    CoreBands bands;
    if (split) bands = group->slice(unit, subbands_);
    const auto& frame = unit.core;
    if (!unit.has_core() || frame.encoder_version > 7)
        return {.error = "expected a supported DTS Core frame", .failure = Failure::unsupported};
    // Table 5-4: AMODE 3 signals the same L/R pair as AMODE 2 with
    // SUMF set. Matrixed Lt/Rt (4) remains a distinct presentation.
    const unsigned arrangement = frame.audio_mode == 3 ? 2u : frame.audio_mode;
    const bool dual = output_ == Output::mono_a || output_ == Output::mono_b;
    if (dual != (frame.audio_mode == 1))
        throw dual ? std::string_view("unsupported_dts_core_missing_dual_mono")
                   : std::string_view("unsupported_dts_core_select_dual_mono");
    if (frame.termination && unit.has_hd()) throw std::string_view("unsupported_dts_hd_termination");
    if (frame.in_exss && frame.extension_present)
        throw std::string_view("unsupported_dts_nested_core_extension");
    const bool bed = uses_xll();
    const auto& asset = unit.asset();
    auto exss = bytes.subspan(unit.exss_offset);
    if (bed) {
        if (const auto error = bed_.select(unit, exss); !error.empty())
            return {.error = error, .failure = Failure::unsupported};
    }
    // §8.2.5. A split header can declare the clock before the channel
    // sets reveal whether the low band needs a Core reference.
    const auto xll_rate = bed_.layout().rate;
    const bool doubled_low_band = bed && frame.sample_rate >= 32000 &&
        (xll_rate == 2 * frame.sample_rate || xll_rate == 4 * frame.sample_rate);
    const bool waiting = bed_.waiting();
    if (waiting) {
        if (output_ == Output::fixed_heights && !preroll)
            throw std::string_view("unsupported_dts_fixed_heights_require_xll_preroll");
        if (output_ == Output::xll_loro && !preroll)
            throw std::string_view("unsupported_dts_xll_loro_requires_preroll");
        // On a stream switch the XLL buffer schedules a Core interval.
        // Once bound, spatial presentations require their original reference.
        const bool lost_heights = output_ == Output::auto_heights && unfold_.has_reference();
        const bool needs_objects = output_ == Output::objects && presentation_ &&
                                   (unfold_.has_reference() || !preroll);
        if (lost_heights || needs_objects)
            return {.error = "DTS:X requires its matching XLL stream or preroll",
                    .failure = Failure::unsupported_heights};
        const bool channels = xll_channels() || output_ == Output::auto_heights;
        if (xll_rate != frame.sample_rate && !(preroll && channels && doubled_low_band))
            throw std::string_view("unsupported_dts_xll_delay_rate_change");
        unfold_ = {};
    }
    const bool hra = output_ == Output::hra;
#ifndef OOA_HAVE_DTS_HRA
    if (hra) throw std::string_view("unsupported_dts_hra");
#endif
    const bool embedded_xxch = hra && frame.extension_present && frame.extension_id == 6;
    const bool use_external = (hra && unit.has_hd()) || (output_ == Output::x96 &&
        (asset.component_mask & static_cast<unsigned>(DtsHdComponentKind::x96)));
    // A descriptor can carry the Core bytes here or refer to the
    // preceding Core alone. For a richer asset its channel count and
    // rate describe the full presentation, not this compatible bed.
    const bool core_asset = (frame.in_exss && asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::core)) ||
                            (asset.component_mask == 1 && !frame.extension_present);
    CoreExtensions external;
    if (use_external) {
        if (const auto error = configure_hd(unit, extension_layout_); !error.empty())
            return {.error = error, .failure = Failure::unsupported};
        external = read_extensions(unit, exss, !hra);
    } else if (output_ == Output::matrix_input) {
        // Table 7-11 type 000. The matrix takes decoded mono or L/R
        // after C.3.5 has restored any sum/difference pair.
        if ((arrangement != 0 && arrangement != 2) || frame.lfe)
            throw std::string_view("unsupported_dts_mix_input_order");
        extension_layout_ = {unit.hd.reference_clock, unit.hd.duration_samples, asset.channels, 0,
                             asset.sample_rate, asset.pcm_bits};
    } else if (core_asset && core_aus_ > 1) {
        // A continuation may omit the mapping from the sync AU. CoreSpan
        // already checked the duration against the whole coding window.
        if (!span_.mapped()) throw std::string_view("unsupported_dts_exss_core_mapping");
        extension_layout_ = span_.layout();
    } else if (core_asset) {
        if (const auto error = extension_layout_.configure(unit.hd, asset); !error.empty())
            return {.error = error, .failure = Failure::unsupported};
    } else {
        if (hra && !embedded_xxch) throw std::string_view("unsupported_dts_hra_carrier");
        extension_layout_ = {};
    }
    if (hra) {
        // Table 7-15. StreamConstruction 3 carries both components in
        // Core, so there is no ExSS asset to signal the component mask.
        const unsigned components = unit.has_hd() ? asset.component_mask : 0x003;
        if (rate_ && (hra_components_ != components || (!frame.termination && hra_blocks_ && hra_blocks_ != frame.blocks)))
            throw std::string_view("unsupported_dts_hra_programme_change");
        hra_components_ = components;
        if (!frame.termination) hra_blocks_ = frame.blocks;
    }
    CoreExtension extension = CoreExtension::none;
    // XBR and XXCH share the Core filter bank (§§6.3, 6.5). Only
    // X96 needs a supported doubled output clock, in either carrier.
    if (output_ == Output::x96 || (hra && hra_uses_x96(asset))) {
        if (frame.sample_rate != 44100 && frame.sample_rate != 48000)
            throw std::string_view("unsupported_dts_extension_clock");
        extension = CoreExtension::x96;
    } else if (embedded_xxch) extension = CoreExtension::xxch;
    else if (output_ == Output::es || ((bed || hra) && (asset.component_mask & 0x008)))
        extension = CoreExtension::xch;
    // The XLL difference uses the interpolated Core before the lossy
    // X96 correction. Apply that correction in 96/24 and HRA playback.
    bool double_rate = extension == CoreExtension::x96;
#ifdef OOA_HAVE_DTS_D9
    // Keep the D.9 bank warm during preroll and independent AUs. With
    // older tables add_core rejects only channels that need this bank.
    double_rate |= doubled_low_band;
#endif
    const auto rate = frame.sample_rate * (double_rate ? 2 : 1);
    const auto frames = frame.samples * (double_rate ? 2 : 1);
    if (rate_ && (arrangement_ != arrangement || rate_ != rate || lff_ != frame.lfe || extension_ != extension))
        return {.error = "DTS Core configuration changed, reset required", .failure = Failure::unsupported};
    if (!split) bands = subbands_.decode(frame, extension, external);
    drc_ = bands.drc;
    es_downmix_index_ = bands.es_downmix_index;
    const auto roles = bands.roles();
    if ((use_external || core_asset) &&
        (extension_layout_.rate != rate || (core_aus_ <= 1 && !extension_layout_.matches(unit, frames, rate)) ||
         !matches_core(extension_layout_.channels, extension_layout_.groups, roles, frame.lfe != 0)))
        throw std::string_view("invalid_dts_extension_layout");
    if (rate_ && (double_rate ? filters96_.size() : filters_.size()) != roles.size())
        throw std::string_view("unsupported_dts_core_channel_change");
    if (!rate_) {
        rate_ = rate;
        extension_ = extension;
        arrangement_ = arrangement;
        lff_ = frame.lfe;
        if (double_rate) filters96_.resize(roles.size());
        else filters_.resize(roles.size());
    }
    // Prediction and joint coding keep their coded histories. The lossy
    // QMF history stays in speaker order across SUMF/SUMS changes.
    const unsigned front = roles.front() == centre ? 1 : 0;
    const unsigned surround = frame.audio_mode == 9 ? 3 : 2;
    const auto prepare_pair = [&](unsigned left, std::vector<CoreSynthesis>& compatible) {
        if (!bed) {
            if (bands.x96.empty()) restore_pair(bands.channels, left);
            else restore_pair(bands.x96, left);
        } else if (!double_rate && compatible.empty()) {
            // Only same-rate XLL can switch to audible Core. The histories
            // agree until this pair's first matrix-coded AU.
            compatible = {filters_[left], filters_[left + 1]};
        }
    };
    if (bands.sum_front) prepare_pair(front, compatible_front_);
    if (bands.sum_surround) prepare_pair(surround, compatible_surround_);
    std::vector<CorePlane> planes;
    planes.reserve(roles.size() + (lff_ != 0));
    for (std::size_t ch = 0; ch < roles.size(); ++ch) {
        // Both programmes participate in joint coding. Select only after
        // the subband decoder has reconstructed the shared bands.
        if (dual && ch != (output_ == Output::mono_b ? 1u : 0u)) continue;
        auto& plane = planes.emplace_back(roles[ch], std::vector<std::int32_t>(frames));
        auto pcm = std::span(plane.samples);
        if (double_rate) {
#ifdef OOA_HAVE_DTS_D9
            CoreBlock96 expanded{};
            for (unsigned i = 0; i < frame.blocks; ++i) {
                if (bands.x96.empty()) std::ranges::copy(bands.channels[ch][i], expanded.begin());
                const auto& block = bands.x96.empty() ? expanded : bands.x96[ch][i];
                filters96_[ch].synthesize(block, pcm.first<64>());
                pcm = pcm.subspan(64);
            }
            continue;
#else
            throw std::string_view("unsupported_dts_double_rate_reference");
#endif
        }
        for (const auto& block : bands.channels[ch]) {
            filters_[ch].synthesize(block, bands.perfect, pcm.first<32>());
            pcm = pcm.subspan(32);
        }
    }
    if (bed) {
        const auto finish_pair = [&](unsigned left, bool paired, std::vector<CoreSynthesis>& compatible) {
            if (paired && (!waiting || double_rate)) restore_xll_pair(planes, left);
            if (compatible.empty()) return;
            // Keep the speaker pair warm during XLL delivery too. A later
            // gap can start on a direct-coded AU with a matrix-coded tail.
            if (paired) restore_pair(bands.channels, left);
            CoreBlock scratch{};
            for (unsigned side : {0u, 1u}) {
                auto pcm = std::span(planes[left + side].samples);
                for (const auto& block : bands.channels[left + side]) {
                    compatible[side].synthesize(block, bands.perfect,
                        waiting ? pcm.first<32>() : std::span(scratch));
                    pcm = pcm.subspan(32);
                }
            }
        };
        finish_pair(front, bands.sum_front, compatible_front_);
        finish_pair(surround, bands.sum_surround, compatible_surround_);
    }
    // A Cs carried by XXCH has its own matrix. Only XCh uses the
    // default ES fold into both compatible surrounds.
    const bool xch = extension == CoreExtension::xch ||
        (extension == CoreExtension::x96 && frame.extension_present && frame.extension_id == 0);
    if ((!bed || waiting) && xch && bands.es) remove_back_centre(std::span(planes).last<3>());
    // XLL needs a matching fixed reference. Lossy HRA can also use
    // the 128x Core FIR, with a further 2x stage for X96.
    const bool core_lfe = !double_rate && (!bed || waiting) && (!hra || lff_ == 1);
    if (lff_ && core_lfe) {
        planes.push_back({lfe, std::vector<std::int32_t>(frame.samples)});
        lfe_.synthesize(bands.lfe, lff_, planes.back().samples);
    }
#ifdef OOA_HAVE_DTS_VQ
    else if (lff_ == 1 && !bed) {
        planes.push_back({lfe, std::vector<std::int32_t>(frames)});
        lfe_.synthesize96(bands.lfe, planes.back().samples);
    }
    // Keep the XLL reference warm even when this AU codes LFE independently.
    else if (lff_ == 2) {
        planes.push_back({lfe, std::vector<std::int32_t>(frames)});
        if (double_rate) lfe_.reference96(bands.lfe, planes.back().samples);
        else lfe_.reference(bands.lfe, planes.back().samples);
    }
#endif
    else if (lff_) {
        // Without a matching residual filter, retain the samples needed
        // if a future stream switch exposes the compatible Core again.
        lfe_.advance(bands.lfe);
    }
#ifdef OOA_HAVE_DTS_HRA
    for (const auto& mix : bands.xxch) restore_xxch(planes, mix);
#endif
    if (!bed || waiting) {
        const auto profile = hra ? DtsPcmProfile::hd_hra :
                             output_ == Output::x96 ? DtsPcmProfile::core_96_24 :
                             xch ? DtsPcmProfile::es : DtsPcmProfile::core;
        auto result = interleave(rate_, frames, frame.padding_samples() * (double_rate ? 2 : 1), planes, profile);
        result.compatibility_fallback = waiting;
        failed_ = false;
        return result;
    }
    // Every Core frame advances the filter bank, including AUs whose
    // XLL channels are all independent. A later residual uses that history.
    DtsPcmResult result;
    if (xll_channels()) {
        result = bed_.decode_selected(unit, exss, planes, presentation_);
    } else {
        HdExtension hd;
        const auto presentation = output_ == Output::objects
            ? presentation_.value_or(DtsPresentation::hd_expanded_sources)
            : DtsPresentation::automatic;
        if (auto error = unfold_.prepare(unit, exss, bed_.layout(), presentation, hd)) {
            // A buffered tail need not lie in this packet. Attribute it
            // to the delivery AU without inventing a physical tail offset.
            if (exss.data() != bytes.data() + unit.exss_offset) error->error_offset = 0;
            return *error;
        }
        if (output_ == Output::fixed_heights && !hd.fixed.present)
            return {.error = "expected a fixed four-channel DTS height extension",
                    .failure = Failure::unsupported_heights, .error_offset = unit.exss_offset};
        result = unfold_.apply(bed_.decode_selected(unit, exss, planes, presentation_), unit, hd);
    }
    failed_ = !result;
    if (result && !preroll) delivered_xll_ = true;
    return result;
} catch (std::string_view error) {
    return packet_failure(error);
}

} // namespace ooa::dts
