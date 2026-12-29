// SPDX-License-Identifier: Apache-2.0
#include "xll_bed.hpp"
#include "hd_gain.hpp"
#include "height.hpp"
#include "speaker_masks.hpp"
#include "xll.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <utility>

namespace ooa::dts {
namespace {
using Failure = DtsDecodeFailure;
using enum SpeakerRole;

// Only the side + rear 7.1 presentation uses Core surrounds for Lss/Rss.
// In layouts with dedicated Ls/Rs, those references belong to Ls/Rs.
SpeakerRole core_role(SpeakerRole role, unsigned bed_mask) {
    if (bed_mask == 0x7a7) {
        if (role == side_left) return surround_left;
        if (role == side_right) return surround_right;
    }
    return role;
}

using Wide = std::int64_t;

Wide rounded(Wide value, unsigned shift) {
    return (value + ((Wide{1} << shift) / 2)) >> shift;
}

// TS 102 114 C.9. A zero magnitude code means silence.
double magnitude(unsigned code) {
    const unsigned level = code & 255;
    return level ? downmix_magnitude(level - 1) : 0;
}

struct Downmix {
    static constexpr unsigned max_channels = 8;
    std::array<Wide, max_channels> inverse{};
    std::array<unsigned, max_channels> precision{};
    Wide removal[max_channels][max_channels]{};
    bool parallel;

    Downmix(std::span<const xll::ChannelSet> sets, const xll::MappingPrefix& mapping, bool upper = false)
        : parallel(!mapping.embedded_hierarchy.value_or(false)) {
        inverse.fill(65536);
        std::array<Wide, max_channels> forward;
        forward.fill(32768);
        // Accumulate in encoder order. At most two factors (100x each)
        // enter a Core reference, bounding a Q15 tap times int32 in int64.
        for (std::size_t i = 0; i < sets.size(); ++i) {
            const auto& set = sets[parallel ? i : sets.size() - i - 1];
            const auto& map = set.map;
            std::fill_n(precision.begin() + map.first, set.channels, set.bits);
            if (map.primary || !map.embedded || (upper && !set.upper_downmix)) continue;
            auto matrix = *map.matrix;
            auto targets = map.target_mask;
            matrix.read_selected(set.channels + 1, [&](xll::Fields& fields) {
                const auto dest = std::countr_zero(targets);
                targets &= targets - 1;
                const auto code = fields.read(9);
                const auto gain = magnitude(code);
                const Wide inv = std::lround(65536 / gain);
                const Wide sign = code & 256 ? 1 : -1;
                for (unsigned ch = 0; ch < set.channels; ++ch) {
                    const auto source = map.first + ch;
                    const auto coeff = fields.read(9);
                    const Wide weight = std::lround(32768 * magnitude(coeff));
                    // Round the local magnitude before applying the row sign.
                    const auto local = rounded(inv * weight, 16) * (coeff & 256 ? 1 : -1);
                    const auto scaled = rounded(local * inverse[dest], 16);
                    removal[source][dest] = rounded(scaled * forward[source], 15);
                }
                inverse[dest] = rounded(inverse[dest] * sign * inv, 16);
                forward[dest] = rounded(forward[dest] * sign * std::lround(32768 * gain), 15);
            });
        }
    }

    // Undo parallel sets last to first, hierarchical sets first to last.
    // A folded plane can exceed full scale until the last subtraction.
    void restore(std::span<std::int32_t> pcm, unsigned frames) const {
        const auto channels = static_cast<unsigned>(pcm.size() / frames);
        for (unsigned n = 1; n < channels; ++n) {
            const auto source = parallel ? channels - n : n;
            for (unsigned dest = 0; dest < source; ++dest) {
                const auto gain = removal[source][dest];
                if (!gain) continue;
                // Convert the Q15 contribution directly to the destination
                // grid. Rounding on the source grid first would lose low bits.
                const auto shift = 15 + precision[source] - precision[dest];
                for (unsigned i = 0; i < frames; ++i) {
                    auto& sample = pcm[dest * frames + i];
                    const auto value = sample - rounded(gain * pcm[source * frames + i], shift);
                    if (!std::in_range<std::int32_t>(value)) throw std::string_view("dts_xll_overflow");
                    sample = static_cast<std::int32_t>(value);
                }
            }
        }
    }
};

void stereo_layout(DtsPcmResult& result) {
    result.channels = 2;
    result.speakers = {front_left, front_right};
}

// TS 102 114 §8.3.2, Table 8-8 and C.9. One row per output, with
// inputs in channel-set order. The primary matrix has no scale column.
void reduce_loro(DtsPcmResult& result, xll::Matrix matrix, unsigned precision) {
    std::array<std::array<Wide, 2>, Downmix::max_channels> gains;
    auto inputs = std::span(gains).first(result.channels);
    for (unsigned side = 0; side < 2; ++side) {
        unsigned input{};
        matrix.read_selected(1, [&](xll::Fields& fields) {
            const auto code = fields.read(9);
            const auto weight = std::lround(32768 * magnitude(code));
            inputs[input++][side] = code & 256 ? weight : -weight;
        });
    }

    // Normalized PCM up to 24 bits is exact in float. Align every
    // input to the widest primary grid before rounding each product.
    // Both output samples are ready before reusing the input row.
    const float scale = static_cast<float>(1u << (precision - 1));
    for (unsigned i = 0; i < result.frames; ++i) {
        Wide left{}, right{};
        for (unsigned ch = 0; ch < result.channels; ++ch) {
            const auto sample = static_cast<Wide>(result.pcm[i * result.channels + ch] * scale);
            left += rounded(sample * inputs[ch][0], 15);
            right += rounded(sample * inputs[ch][1], 15);
        }
        result.pcm[2 * i] = static_cast<float>(left) / scale;
        result.pcm[2 * i + 1] = static_cast<float>(right) / scale;
    }
    stereo_layout(result);
    result.pcm.resize(2 * result.frames);
}

// §8.5.5 restores the original channel order before the lossy signals are combined.
void add_core(std::span<const CorePlane> core, SpeakerRole role, const xll::ChannelSet& set, unsigned ch,
              Wide inverse) {
    const auto reference = std::ranges::find(core, role, &CorePlane::role);
    auto samples = set.pcm[ch];
    if (reference == core.end() || reference->samples.size() != samples.size())
        throw std::string_view("unsupported_dts_xll_core_binding");

    // Scale before quantizing the reference. Saturation applies to the
    // high word only, so the assembled low bits remain unchanged.
    const unsigned shift = set.split[ch].shift;
    const unsigned drop = 24 - set.bits + shift;
    for (unsigned i = 0; i < samples.size(); ++i) {
        const auto scaled = rounded(reference->samples[i] * inverse, 16);
        const auto high = std::clamp<Wide>(rounded(scaled, drop), -8388608, 8388607);
        const auto combined = samples[i] + high * (Wide{1} << shift);
        if (!std::in_range<std::int32_t>(combined)) throw std::string_view("dts_xll_overflow");
        samples[i] = static_cast<std::int32_t>(combined);
    }
}

} // namespace

void order_compatibility_bed(DtsPcmResult& result) {
    auto& roles = result.speakers;
    const auto back = std::ranges::find(roles, back_centre);
    if (back == roles.end()) return;
    const auto end = std::find_if(back + 1, roles.end(), [](SpeakerRole role) {
        return role != side_left && role != side_right && role != rear_left && role != rear_right;
    });
    if (end == back + 1) return;
    const auto first = back - roles.begin(), last = end - roles.begin();
    std::rotate(back, back + 1, end);
    auto row = result.pcm.begin();
    for (unsigned i = 0; i < result.frames; ++i, row += result.channels)
        std::rotate(row + first, row + first + 1, row + last);
}

// TS 102 114 §7.5. A waiting AU still occupies one ExSS interval.
// A matrix input has a channel count but no loudspeaker assignment.
DtsPcmResult xll_interval(const HdLayout& layout, bool matrix) {
    const auto frames = exss_samples(layout.duration, layout.clock, layout.rate);
    if (!frames) return {.error = "fractional XLL sample count", .failure = Failure::corrupt};
    // Table 8-4: up to 16 coded inputs per primary set. External
    // matrix rows do not consume the direct bed's speaker slots.
    constexpr unsigned matrix_inputs = 16 * xll::max_primary;
    if (*frames > 8192 || layout.rate > 192000 || layout.channels > (matrix ? matrix_inputs : Downmix::max_channels))
        return {.error = "unsupported XLL interval", .failure = Failure::unsupported};
    DtsPcmResult result;
    if (!matrix) {
        unsigned groups{};
        for (const auto& channel : hd_speakers) {
            if (!(channel.group & layout.groups)) continue;
            groups |= channel.group;
            result.speakers.push_back(channel.role);
        }
        if (groups != layout.groups || result.speakers.size() != layout.channels)
            return {.error = "XLL mute requires a complete ExSS speaker map", .failure = Failure::unsupported};
    }
    result.profile = DtsPcmProfile::hd_ma;
    result.sample_rate = layout.rate;
    result.channels = layout.channels;
    result.frames = *frames;
    return result;
}

namespace {
// TS 102 114 Tables 8-3 and 8-4. With no internal speaker coefficients,
// the ExSS matrix receives the original channels in channel-set order.
DtsPcmResult decode_matrix_input(xll::Bytes data, const DtsXllFrame& frame, const HdLayout& layout,
                                 bool headers_only) {
    const auto active_sets = frame.channel_sets - std::popcount(frame.inactive_sets);
    if (!frame.navi_bytes || !frame.bands || frame.bands > 2 || active_sets > xll::max_primary)
        throw std::string_view("unsupported_dts_xll_matrix_sets");
    auto result = xll_interval(layout, true);
    if (!result) return result;
    const auto samples = frame.segments * frame.samples_per_segment;
    if (samples * frame.bands != result.frames)
        throw std::string_view("invalid_dts_xll_matrix_duration");
    std::array<xll::ChannelSet, xll::max_primary> sets;
    auto used = std::span(sets).first(active_sets);
    // Table 8-4 selects versions within this XLL frame. OOA assigns ExSS
    // rows in active wire order, advancing by each selected set's width.
    unsigned groups{}, selected{}, channels{};
    for (unsigned wire = 0, index = 0; wire < frame.channel_sets; ++wire) {
        auto set = xll::read_set(data, frame, layout.rate, xll::Carrier::matrix);
        if (set.bits > layout.bits) throw std::string_view("invalid_dts_xll_matrix_layout");
        const auto group = 1u << set.replacement;
        groups |= group;
        if (frame.inactive_sets & (1u << wire)) continue;
        // Header inspection excludes duplicate selections. Fixed sets
        // (bit zero) are always active and contribute to both masks.
        selected |= group;
        channels += set.channels;
        used[index++] = std::move(set);
    }
    if (groups != selected || channels != layout.channels) throw std::string_view("invalid_dts_xll_matrix_layout");
    if (headers_only) return result;
    std::vector<std::int32_t> signals(result.frames * result.channels);
    const auto plane_size = result.channels * samples;
    auto planes = std::span(signals).first(plane_size);
    auto upper = std::span(signals).subspan(plane_size);
    for (auto& set : used) set.bind_planes(planes, upper, samples);
    xll::decode_segments(data, frame, used, xll::Carrier::matrix);
    std::vector<std::int32_t> joined(frame.bands == 2 ? result.frames : 0);
    result.pcm.resize(signals.size());
    unsigned input{};
    for (const auto& set : used)
        for (unsigned ch = 0; ch < set.channels; ++ch)
            set.write_pcm(ch, joined, std::span(result.pcm).subspan(input++), result.channels);
    return result;
}

DtsPcmResult decode_bed(const DtsAccessUnitResult& unit, xll::Bytes exss, const HdLayout& layout,
                        std::span<const CorePlane> core, XllBedDecoder::Output output, bool headers_only = false) try {
    const auto& asset = unit.asset();
    const auto& component = asset.components[asset.first_extension_index()];
    const auto& frame = asset.xll;
    auto data = exss.subspan(component.byte_offset, component.byte_count).subspan(component.header_bytes);
    if (output == XllBedDecoder::Output::matrix) return decode_matrix_input(data, frame, layout, headers_only);
    const auto active_sets = frame.channel_sets - std::popcount(frame.inactive_sets);
    if (!frame.navi_bytes ||
        active_sets > xll::max_sets || !frame.direct_speaker_mask || !frame.bands || frame.bands > 2)
        return {.error = "expected one complete one- or two-band XLL frame with direct speaker masks",
                .failure = Failure::unsupported};
    if (frame.has_core_residual && core.empty())
        return {.error = "XLL residual requires decoded Core PCM", .failure = Failure::unsupported};

    const auto samples = frame.samples_per_segment * frame.segments;
    const auto frames = samples * frame.bands;
    if (layout.rate != frame.band_rate * frame.bands || !layout.matches(unit, frames, layout.rate))
        return {.error = "DTS access unit duration mismatch", .failure = Failure::corrupt};

    // A direct mask has one unique bit per selected channel. Bound
    // the allocation before constructing plane views.
    if (frames > 8192 || layout.channels > Downmix::max_channels ||
        static_cast<unsigned>(std::popcount(frame.direct_speaker_mask)) != layout.channels)
        return {.error = "unsupported DTS-HD XLL bed size", .failure = Failure::unsupported};
    const unsigned groups = xll_speaker_groups(frame.direct_speaker_mask);
    if (!groups || (layout.groups && groups != layout.groups))
        return {.error = "unsupported or inconsistent XLL speaker assignment", .failure = Failure::unsupported};

    std::array<xll::ChannelSet, xll::max_sets> sets;
    auto used = std::span(sets).first(active_sets);
    xll::MappingPrefix previous;
    for (unsigned wire = 0, index = 0; wire < frame.channel_sets; ++wire) {
        auto set = xll::read_set(data, frame, layout.rate, xll::Carrier::bed, previous);
        // ExSS reports the asset ceiling. The set carries its effective
        // precision independently of its storage width.
        if (set.bits > layout.bits)
            return {.error = "XLL precision exceeds ExSS maximum", .failure = Failure::corrupt};
        // Validate every subheader, but only selected versions contribute
        // matrix inputs, decoder state and output planes.
        const bool active = !(frame.inactive_sets & (1u << wire));
        previous.add(set.map, set.channels, active);
        if (!active) continue;
        used[index++] = std::move(set);
    }
    if (previous.primary_sets > xll::max_primary || used.size() - previous.primary_sets > xll::max_supplementary)
        throw std::string_view("unsupported_dts_xll_groups");

    if (headers_only) return xll_interval(layout, false);
    std::vector<std::int32_t> pcm(layout.channels * frames);
    const auto plane_size = layout.channels * samples;
    auto planes = std::span(pcm).first(plane_size);
    auto upper = std::span(pcm).subspan(plane_size);
    for (auto& set : used) set.bind_planes(planes, upper, samples);
    std::optional<xll::Matrix> loro;
    if (output == XllBedDecoder::Output::loro) {
        // Only a complete primary group can be reduced directly.
        // Supplementary sets require a separate intermediate mix.
        if (previous.primary != previous.total || previous.primary <= 2)
            throw std::string_view("unsupported_dts_xll_loro_layout");
        for (const auto& set : used)
            if (set.map.loro) loro = set.map.matrix;
        if (!loro) throw std::string_view("unsupported_dts_xll_missing_loro_matrix");
    }

    // The following height/object extension, if any, is outside the coded bed.
    xll::decode_segments(data, frame, used, xll::Carrier::bed);

    const Downmix mix(used, previous);
    DtsPcmResult result;
    result.profile = DtsPcmProfile::hd_ma;
    result.frames = frames;
    result.channels = layout.channels;
    result.sample_rate = layout.rate;
    for (const auto& set : used) {
        for (const auto& channel : hd_speakers) {
            if (!(channel.bit & set.map.speakers)) continue;
            const auto ch = static_cast<unsigned>(std::popcount(set.map.speakers & (channel.bit - 1)));
            if (set.residual_mask & (1u << ch))
                add_core(core, core_role(channel.role, frame.direct_speaker_mask), set, ch, mix.inverse[set.map.first + ch]);
        }
    }
    mix.restore(std::span(pcm).first(plane_size), samples);
    std::vector<std::int32_t> joined;
    if (frame.bands == 2) {
        const Downmix upper_mix(used, previous, true);
        upper_mix.restore(std::span(pcm).subspan(plane_size), samples);
        // Decimator states use the original channel order and the upper
        // band's embedded mix. Reverse that mix before the first rotation.
        std::array<std::int32_t, 7 * Downmix::max_channels> history{};
        auto cursor = history.begin();
        for (const auto& set : used)
            for (const auto& row : std::span(set.history).first(set.channels))
                cursor = std::copy(row.begin(), row.end(), cursor);
        upper_mix.restore(std::span(history).first(7 * layout.channels), 7);
        cursor = history.begin();
        for (auto& set : used)
            for (auto& row : std::span(set.history).first(set.channels)) {
                std::copy_n(cursor, row.size(), row.begin());
                cursor += row.size();
            }
        joined.resize(frames);
    }
    result.pcm.resize(pcm.size());
    for (const auto& channel : hd_speakers) {
        for (const auto& set : used) {
            if (!(channel.bit & set.map.speakers)) continue;
            const auto ch = static_cast<unsigned>(std::popcount(set.map.speakers & (channel.bit - 1)));
            const auto dest = loro ? set.map.first + ch : result.speakers.size();
            set.write_pcm(ch, joined, std::span(result.pcm).subspan(dest), layout.channels);
            if (!loro) result.speakers.push_back(channel.role);
        }
    }
    if (loro) reduce_loro(result, *loro, std::ranges::max_element(used, {}, &xll::ChannelSet::bits)->bits);
    return result;
} catch (std::string_view error) {
    return {.error = error, .failure = error.starts_with("unsupported_") ? Failure::unsupported : Failure::corrupt};
}
} // namespace

DtsPcmResult XllBedDecoder::decode(xll::Bytes bytes) {
    return consume(bytes, false, false);
}

std::string_view XllBedDecoder::preroll(xll::Bytes bytes) {
    return consume(bytes, true, false).error;
}

DtsPcmResult XllBedDecoder::standalone(xll::Bytes bytes, bool preroll) {
    return consume(bytes, preroll, true);
}

DtsPcmResult XllBedDecoder::consume(xll::Bytes bytes, bool preroll, bool standalone_only) {
    auto unit = selection_.read(bytes);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = Failure::framing, .error_offset = unit.byte_offset};
    if (const auto error = selection_.apply(unit, bytes); !error.empty()) return packet_failure(error);
    if (standalone_only && unit.has_core())
        return {.error = "standalone XLL expects ExSS without Core", .failure = Failure::unsupported};
    return decode_asset(unit, bytes, preroll);
}

bool XllBedDecoder::prefetch(DtsAccessUnitResult& unit, xll::Bytes exss) {
    const auto previous = layout_.groups;
    if (!select(unit, exss).empty()) return false;
    if (waiting()) {
        if (!layout_.groups) layout_.groups = previous;
        return true;
    }
    fade_pending_ = false;
    // The local sync may describe a future bed. Validate the due
    // frame's clock, selected sets and mapping without decoding samples.
    if (previous && previous != layout_.groups) return false;
    return static_cast<bool>(decode_bed(unit, exss, layout_, {}, output_, true));
}

DtsPcmResult XllBedDecoder::decode_asset(DtsAccessUnitResult& unit, xll::Bytes bytes, bool preroll,
                                         std::optional<DtsPresentation> presentation) try {
    auto exss = bytes.subspan(unit.exss_offset);
    if (const auto error = select(unit, exss); !error.empty())
        return {.error = error, .failure = Failure::unsupported};
    if (waiting()) {
        // There is no Core fallback for a spatial XLL-only programme.
        // Never manufacture object identities or fade a new reference
        // into an existing position history.
        if (has_reference() || ((output_ == Output::objects || output_ == Output::fixed_heights) &&
                                (!preroll || switched())))
            return {.error = "DTS:X requires its matching XLL stream or preroll",
                    .failure = Failure::unsupported_heights};
        if (preroll) return {};
        if (!unit.has_core()) {
            auto interval = xll_interval(layout_, output_ == Output::matrix);
            if (!interval) return interval;
            if (output_ == Output::loro) stereo_layout(interval);
            interval.pcm.resize(interval.frames * interval.channels);
            interval.xll_muted = true;
            if (delivery_ == Delivery::none) delivery_ = Delivery::muted_only;
            return interval;
        }
        return {.error = "initial XLL delay requires Core playback or preroll", .failure = Failure::unsupported};
    }
    auto result = decode_selected(unit, exss, {}, presentation);
    if (!result) return result;
    if (!preroll) delivery_ = Delivery::decoded;
    // The first due AU after a standalone stream change ramps from
    // zero to unity. A cold start has no transition to fade.
    if (fade_pending_) {
        fade_pending_ = false;
        fade_in_ = true;
        result.xll_fade_in = true;
        for (unsigned i = 0; i < result.frames; ++i) {
            const float gain = static_cast<float>(i) / static_cast<float>(result.frames - 1);
            for (unsigned c = 0; c < result.channels; ++c)
                result.pcm[i * result.channels + c] *= gain;
        }
    }
    return result;
} catch (std::string_view error) {
    return packet_failure(error);
}

std::string_view XllBedDecoder::select(DtsAccessUnitResult& unit, xll::Bytes& exss) {
    if (!unit.has_hd()) return "expected an XLL extension substream";
    auto& asset = unit.asset();
    if (layout_.clock && with_core_ != unit.has_core()) return "unsupported_dts_channel_codec_change";
    with_core_ = unit.has_core();
    if (buffer_.changes_asset(asset.index)) {
        // Close each audible segment as at EOF. Preroll alone has no
        // delivered interval to account for.
        if (delivery_ == Delivery::muted_only) throw std::string_view("truncated_dts_xll_initial_delay");
        if (unit.hd.reference_clock != layout_.clock || unit.hd.duration_samples != layout_.duration ||
            asset.sample_rate != layout_.rate)
            return "unsupported_dts_exss_asset_clock";
        if (!layout_.groups || (asset.channel_mask && layout_.groups != asset.channel_mask) ||
            layout_.groups != xll_speaker_groups(asset.xll.direct_speaker_mask))
            return "unsupported_dts_exss_asset_layout";
        delivery_ = Delivery::none;
    }
    if (const auto error = configure_hd(unit, layout_, output_ == Output::matrix); !error.empty()) return error;
    const auto selection = buffer_.select(asset, exss);
    exss = selection.frame;
    if (!matches_components(unit, static_cast<unsigned>(DtsHdComponentKind::xll)))
        return "unsupported_dts_xll_components";
    interval_ = selection.switched ? Interval::transition : exss.empty() ? Interval::waiting : Interval::due;
    // For an independent bed with no declared groups, remember the
    // speaker positions of the due frame for the next activation.
    if (!layout_.groups && !waiting() && !unit.has_core() && asset.one_to_one)
        layout_.groups = xll_speaker_groups(asset.xll.direct_speaker_mask);
    fade_in_ = false;
    fade_pending_ = !unit.has_core() && (selection.switched || fade_pending_);
    return {};
}

DtsPcmResult XllBedDecoder::decode_selected(const DtsAccessUnitResult& unit, xll::Bytes exss,
                                            std::span<const CorePlane> core,
                                            std::optional<DtsPresentation> presentation) {
    DtsPcmResult result;
    if (output_ == Output::objects || output_ == Output::auto_heights || output_ == Output::fixed_heights) {
        HdExtension extension;
        const auto mode = output_ == Output::objects ? presentation.value_or(DtsPresentation::hd_expanded_sources)
                                                     : DtsPresentation::automatic;
        if (auto error = unfold_.prepare(unit, exss, layout_, mode, extension)) {
            // A reassembled frame has no byte offset in the delivery packet.
            if (buffer_.reassembled()) error->error_offset = 0;
            return *error;
        }
        if (output_ == Output::fixed_heights && !extension.fixed.present)
            return {.error = "expected a fixed four-channel DTS height extension",
                    .failure = Failure::unsupported_heights, .error_offset = unit.exss_offset};
        result = unfold_.apply(decode_bed(unit, exss, layout_, core, output_), unit, extension);
    } else result = decode_bed(unit, exss, layout_, core, output_);
    // The original host profiles describe the carrier signature, including
    // when callers request only the encoded bed. A decoded extension is
    // reported separately via standard_heights and the bound object planes.
    if (result && presentation) {
        const auto& frame = unit.asset().xll;
        if (height_prefix(frame)) result.profile = DtsPcmProfile::hd_ma_x;
        // Only D0 and D1 carry the signature used by the original IMAX profile.
        else if ((frame.aligned_tail_word & 0xfffffffeu) == 0xf14000d0u)
            result.profile = DtsPcmProfile::hd_ma_x_imax;
    }
    return result;
}

} // namespace ooa::dts
