// SPDX-License-Identifier: Apache-2.0
#include "hd_unfold.hpp"
#include "spatial_codes.hpp"

#include <algorithm>
#include <cmath>

namespace ooa::dts {
using Failure = DtsDecodeFailure;

std::optional<DtsPcmResult> HdUnfold::prepare(const DtsAccessUnitResult& unit,
    std::span<const std::uint8_t> exss, const HdLayout& hd, DtsPresentation presentation,
    HdExtension& extension) {
    const auto& asset = unit.asset();
    auto& [height, mode] = extension;
    if (presentation == DtsPresentation::automatic)
        height = dts::decode_height(asset, exss);
    else if (presentation != DtsPresentation::compatibility_bed)
        mode = dts::decode_hd_objects(asset.xll, exss);
    const auto offset = unit.exss_offset + asset.xll.aligned_tail_offset;
    if (const auto error = mode ? mode->error : height.error; !error.empty())
        return DtsPcmResult{.error = error, .failure = error.starts_with("unsupported_")
                    ? Failure::unsupported_heights : Failure::heights, .error_offset = offset};
    if (mode && mode->expanded() && presentation != DtsPresentation::hd_expanded_sources)
        return DtsPcmResult{.error = "DTS-HD extension requires expanded sources", .failure = Failure::unsupported_heights,
                .error_offset = offset};
    if (presentation == DtsPresentation::hd_mode1_v1 && !mode->mode1_v1())
        return DtsPcmResult{.error = "DTS-HD extension requires hd_objects_v1", .failure = Failure::unsupported_heights,
                .error_offset = offset};
    const auto channels = mode ? mode->bed_channels : height.present ? 8u : 0u;
    if (started && (reference_channels != channels || (channels && stream_id != asset.xll_stream_id)))
        return DtsPcmResult{.error = "DTS:X presentation changed, reset or select compatibility_bed",
                            .failure = Failure::unsupported_heights, .error_offset = offset};
    started = true;
    if (!channels) return {};
    // The native path resolves the frame due on this AU before unfolding.
    // DCA object extraction requires a complete, co-located frame.
    if (unit.core.sample_rate != 48000 || asset.component_mask != (unit.core.in_exss ? 0x210u : 0x201u) ||
        asset.components[asset.first_extension_index()].byte_count != asset.xll.byte_count || asset.xll_delay_frames ||
        hd.rate != 48000 || hd.bits != 24 || hd.channels != channels ||
        hd.groups != (channels == 6 ? 0x00fu : 0x84bu) || hd.clock != 48000 || hd.duration != 512)
        return DtsPcmResult{.error = "unsupported DTS:X bed or timing, select compatibility_bed",
                            .failure = Failure::unsupported_heights, .error_offset = offset};
    // DCA maps both Ls/Rs and Lss/Rss to AV_CHAN_SIDE_*. Verify
    // the coded speaker identities before subtracting any waveform.
    if (asset.xll.direct_speaker_mask != (channels == 6 ? 0x03fu : 0x7a7u))
        return DtsPcmResult{.error = "DTS:X reference bed disagrees with XLL speaker assignments",
                            .failure = Failure::unsupported_heights, .error_offset = offset};
    reference_channels = channels;
    stream_id = asset.xll_stream_id;
    return {};
}

// Decode the point fold in reference order, independent of the native
// DCA channel ordering. Each Mode 0 point interpolates its preceding target
// gains. Coded rows and the height map use per-waveform Q15 rounding.
bool HdUnfold::separate_channel(DtsPcmResult& output, unsigned dest, std::optional<unsigned> top, const HdExtension& extension) const {
    const auto& fixed = extension.fixed;
    const auto* mode = extension.points ? &*extension.points : nullptr;
    const auto& overhead = mode ? mode->heights.pcm : fixed.pcm;
    const auto height_gain = !top ? 0 : mode ? dts::gain_q15(mode->height_codes[*top] - 1) : 23170;
    constexpr unsigned five_one[]{1, 2, 0, 5, 3, 4};
    constexpr unsigned seven_one[]{1, 2, 0, 3, 6, 7, 4, 5};
    const auto column = output.standard_heights ? seven_one[dest] : five_one[dest];
    std::array<double, dts::HdObjects::max_points> begin{}, step{};
    if (mode) {
        for (unsigned j = 0; j < mode->count; ++j) {
            const auto gain = mode->points[j].gains[column];
            begin[j] = mode->positional(j) && previous_position[j] ? (*previous_position[j])[column] : gain;
            step[j] = (gain - begin[j]) / output.frames;
        }
    }
    const auto contribution = [](std::int32_t sample, int gain) {
        return (std::int64_t{sample} * gain + 16384) >> 15;
    };
    for (unsigned i = 0; i < output.frames; ++i) {
        const auto base = i * output.channels;
        double separated = static_cast<double>(output.pcm[base + dest]) * 0x1p23;
        if (mode) {
            for (unsigned j = 0; j < mode->count; ++j) {
                const auto value = mode->objects.pcm[j][i] * (begin[j] + i * step[j]);
                separated -= mode->positional(j) ? value : std::floor(value + 0.5);
            }
        }
        if (top) {
            const auto sample = overhead[*top][i];
            separated -= static_cast<double>(contribution(sample, height_gain));
            output.pcm[base + 8 + *top] = static_cast<float>(sample) * 0x1p-23f;
        }
        if (separated < -8388608 || separated > 8388607) return false;
        output.pcm[base + dest] = static_cast<float>(separated) * 0x1p-23f;
    }
    return true;
}

DtsPcmResult HdUnfold::apply(DtsPcmResult output, const DtsAccessUnitResult& unit,
                             const HdExtension& extension, bool recovering) {
    if (!output || !has_reference()) return output;
    const auto* mode = extension.points ? &*extension.points : nullptr;
    if (mode && mode->independent_modes() != independent_modes) {
        previous_position = {};
        independent_modes = mode->independent_modes();
    }
    if (!recovering) {
        output.standard_heights = extension.fixed.present || (mode && mode->has_heights());
        if (output.standard_heights) {
            // Expand in reverse order so the source and destination can share storage.
            output.channels += 4;
            output.pcm.resize(output.frames * output.channels);
            for (std::size_t i = output.frames; i-- > 1;)
                std::copy_backward(output.pcm.data() + i * reference_channels,
                                   output.pcm.data() + (i + 1) * reference_channels,
                                   output.pcm.data() + i * output.channels + reference_channels);
        }
        // The reference order after interleaving is FL FR C LFE sides rears.
        constexpr std::optional<unsigned> overhead[]{0, 1, {}, {}, {}, {}, 2, 3};
        for (unsigned dest = 0; dest < reference_channels; ++dest) {
            const auto top = output.standard_heights ? overhead[dest] : std::nullopt;
            if ((mode || top) && !separate_channel(output, dest, top, extension))
                return {.error = "DTS:X unfolded bed exceeds signed 24-bit PCM", .failure = Failure::heights};
        }
        if (mode) {
            output.hd_fold = mode->fold;
            output.hd_declarations = mode->declarations;
            output.hd_position_mask = mode->position_mask;
            output.hd_static_fields = unit.hd.static_fields && !unit.hd.inherited_static;
            output.hd_core_residual = unit.asset().xll.has_core_residual;
            output.objects.reserve(mode->count);
            for (unsigned j = 0; j < mode->count; ++j) {
                const auto& point = mode->points[j];
                auto& object = output.objects.emplace_back();
                object.index = j;
                object.azimuth_degrees = dts::azimuth_degrees(point.azimuth);
                object.elevation_degrees = dts::elevation_degrees(point.elevation);
                object.pcm.reserve(output.frames);
                for (auto sample : mode->objects.pcm[j])
                    object.pcm.push_back(static_cast<float>(sample) * 0x1p-23f);
            }
        }
        if (output.standard_heights)
            output.speakers.insert(output.speakers.end(), {SpeakerRole::top_front_left,
                SpeakerRole::top_front_right, SpeakerRole::top_rear_left, SpeakerRole::top_rear_right});
    }
    // D4 updates the last positional target of each index independently,
    // even during preroll. Intervening coded rows carry no new target.
    // The paired D1 profile ends the interval on a change to coded rows.
    if (mode) {
        if (!independent_modes && !mode->position_mask) previous_position = {};
        for (unsigned i = 0; i < mode->count; ++i)
            if (mode->positional(i)) previous_position[i] = mode->points[i].gains;
    }
    return output;
}

} // namespace ooa::dts
