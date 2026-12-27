// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include "dts_ace.hpp"
#include "../dts/ace_layout.hpp"
#include "../dts/uhd_rem_mix.hpp"

#include <array>
#include <limits>

namespace host {
using namespace ooa;

namespace {
SignalId bed_signal(SpeakerRole role) { return SignalId{uint64_t(role) + 1}; }

// Table 7-36 uses one unsigned output mask per full-band input.
// Every row permutation gives the same mix exactly when each column is constant.
// An omitted coefficient and a transmitted zero both mean silence.
bool interchangeable_rows(const DtsUhdRem& rem, unsigned inputs) {
    struct Column { double gain{}; unsigned nonzero{}; };
    for (const auto& matrix : rem.matrices) {
        std::array<Column, std::numeric_limits<unsigned>::digits> columns{};
        for (const auto& term : matrix.terms) {
            if (term.coefficient == 0) continue;
            auto& column = columns[term.output];
            if (column.nonzero && column.gain != term.coefficient) return false;
            column.gain = term.coefficient;
            ++column.nonzero;
        }
        for (const auto& column : columns)
            if (column.nonzero && column.nonzero != inputs) return false;
    }
    return true;
}

dts::ace::DecodeOptions decode_options(uint32_t prediction, uint32_t flags) {
    dts::ace::DecodeOptions options;
    if (prediction == OOA_DTS_ACE_UNARY21) options.prediction = dts::ace::Prediction::unary21;
    if (flags & OOA_DTS_ACE_ENVELOPE_V1) {
        options.refinement = dts::ace::Refinement::per_bin_tail;
        options.partition = dts::ace::Partition::centered;
        options.masking = dts::ace::Masking::envelope;
    }
    return options;
}
} // namespace

AceStream::AceStream(const ooa_dts_ace_options& config, uint32_t required, uint32_t mask)
    : options(config), flags(required), channel_mask(mask), decoder(decode_options(config.prediction, required)) {
    info.spectral_profile = flags & OOA_DTS_ACE_ENVELOPE_V1;
    for (unsigned i = 0; i < options.source_count; ++i)
        roles[i] = options.source_roles[i] == OOA_DTS_ACE_UNKNOWN_ROLE ? SpeakerRole::custom
                                                                       : static_cast<SpeakerRole>(options.source_roles[i]);
}

void AceStream::bind(const dts::ace::Packet& packet) {
    const auto& layout = packet.layout;
    auto order = dts::ace::channel_order(packet, source());
    source_for_output = std::move(order.source_for_output);
    info.prediction = options.prediction;
    info.lookahead_samples = std::tuple_size_v<dts::ace::Plane>;
    info.channel_count = static_cast<uint32_t>(layout.size());
    info.binding = source().empty() ? OOA_DTS_ACE_UNIQUE : OOA_DTS_ACE_EXTERNAL;
    for (unsigned i = 0; i < layout.size(); ++i) {
        info.declared[i] = speaker(layout[i]);
        if (const auto role = order.coded_roles[i]) {
            info.coded_known_mask |= 1u << i;
            info.coded_roles[i] = static_cast<uint32_t>(*role);
        } else {
            info.binding = OOA_DTS_ACE_PARTIAL;
        }
    }
    if (info.binding == OOA_DTS_ACE_EXTERNAL) output_layout = layout;
    if (info.binding == OOA_DTS_ACE_UNIQUE) {
        for (auto role : order.coded_roles)
            output_layout.push_back(*std::ranges::find(layout, *role, &Speaker::role));
    }
}

bool AceStream::bind_rem(const dts::ace::Packet& sync) {
    const auto& format = sync.format;
    if (!format.rem) return true;
    if (!(flags & OOA_DTS_UHD_BED_MASK_ORDER) && !interchangeable_rows(*format.rem, format.full_band_channels()))
        return false;
    // The matrix can change on every sync. Keep the same input identities
    // across updates, including the AU still pending for lookahead.
    if (rem_inputs.empty() && !output_layout.empty()) {
        for (const auto& speaker : sync.layout)
            if (speaker.role != SpeakerRole::lfe && speaker.role != SpeakerRole::lfe2)
                rem_inputs.push_back(bed_signal(speaker.role));
    }
    return true;
}

void AceStream::remember(const DtsUhdFrame& header, bool layout_change) {
    pending_bytes = static_cast<uint32_t>(header.frame_bytes);
    pending_time_code = header.time_code;
    pending_gain = decoder.format().object_gain;
    pending_rem = decoder.format().rem;
    pending_smoothing = decoder.format().smoothing_code.value_or(0);
    pending_layout_change = layout_change;
    pending_static = decoder.format().static_metadata;
    info.sync_frame = header.sync_frame;
    const auto& stats = decoder.allocation_stats();
    for (unsigned i = 0; i < stats.models.size(); ++i)
        info.allocation_models[i] = static_cast<uint32_t>(stats.models[i]);
    info.streams_with_spare_bytes = static_cast<uint32_t>(stats.streams_with_spare_bytes);
    info.nonzero_spare_streams = static_cast<uint32_t>(stats.nonzero_spare_streams);
    info.max_spare_bits = stats.max_spare_bits;
    info.over_budget_streams = static_cast<uint32_t>(stats.over_budget_streams);
    info.max_deficit_bits = static_cast<uint32_t>(stats.max_deficit_bits);
}

SceneFrameResult AceStream::scene(std::span<const dts::ace::Plane> pcm, uint64_t epoch, int64_t sample) const {
    SceneFrameData data;
    data.info = {epoch, decoder.format().rate, sample, info.lookahead_samples, {}};
    data.planes.reserve(pcm.size());
    DirectSpeakers bed;
    bed.layout = output_layout;
    for (std::size_t c = 0; c < pcm.size(); ++c) {
        const auto& plane = pcm[source_for_output.empty() ? c : source_for_output[c]];
        const auto id = bed.layout.empty() ? SignalId{c + 1} : bed_signal(bed.layout[c].role);
        data.planes.push_back({id, {plane.begin(), plane.end()}});
        if (!bed.layout.empty()) bed.signals.push_back(id);
    }
    ObjectSmoothing smoothing;
    GainHistoryResets resets;
    if (!bed.layout.empty()) {
        auto& element = data.elements.emplace_back(SceneElement{ElementId{1}, std::move(bed)});
        if (pending_rem) {
            // §7.8.11.22.2: object 256 has one target for the entire AU.
            dts::append_rem(element, *pending_rem, rem_inputs, 0, data.info.sample_count, 1.0);
            if (pending_smoothing) {
                smoothing.emplace(element.id, dts::smoothing_factor(pending_smoothing));
                // A new bed can reuse the same roles at different elevations.
                if (pending_layout_change) resets.insert(element.id);
            }
        }
    }
    // Smooth the matrix coefficients, then apply the complete mix's
    // playback gain once to the entire bus, including its separate LFE.
    std::vector<OutputGain> levels;
    if (pending_gain != 1.0) levels.push_back({UINT32_MAX, pending_gain});
    return SceneFrame::create(data, std::move(smoothing), std::move(levels), std::move(resets));
}
} // namespace host
