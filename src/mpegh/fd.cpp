// SPDX-License-Identifier: Apache-2.0
#include "fd.hpp"
#include "fields.hpp"

#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
#include <ooa_mpegh_hoa_nodes.hpp>
#endif

#include <algorithm>
#include <iterator>
#include <numeric>
#include <utility>

namespace ooa::mpegh {
namespace {
// ISO/IEC 23008-3 Table 183. Distinct CICP angles can share a role.
// Only indexed descriptions identify LFE1, which has no nominal elevation.
using enum SpeakerRole;
constexpr BedSpeaker bed_speakers[]{
    {0, 30, 0, front_left},        {1, -30, 0, front_right},
    {2, 0, 0, centre},             {3, 0, 0, lfe},
    {4, 110, 0, surround_left},    {5, -110, 0, surround_right},
    {8, 135, 0, rear_left},        {9, -135, 0, rear_right},
    {10, 180, 0, back_centre},
    {13, 90, 0, side_left},        {14, -90, 0, side_right},
    {15, 60, 0, wide_left},        {16, -60, 0, wide_right},
    {17, 30, 35, top_front_left},  {18, -30, 35, top_front_right},
    {19, 0, 35, top_front_centre},
    {20, 135, 35, top_rear_left},  {21, -135, 35, top_rear_right},
    {22, 180, 35, top_rear_centre},
    {23, 90, 35, top_side_left},   {24, -90, 35, top_side_right},
    {25, 0, 90, top_centre},
    {30, 110, 35, top_rear_left},  {31, -110, 35, top_rear_right},
    {41, 150, 0, rear_left},       {42, -150, 0, rear_right},
};

// CICP 13 labels its first and second low-frequency feeds LFE2 and LFE3.
// They share directions with the independent lower front pair.
constexpr BedSpeaker speakers_22_2[]{
    {26, 45, -15, lfe},               {36, -45, -15, lfe2},
    {27, 45, -15, bottom_front_left}, {28, -45, -15, bottom_front_right},
    {29, 0, -15, bottom_front_centre},
    {32, 45, 35, top_front_left},     {33, -45, 35, top_front_right},
};

// Table 184 expands a layout number into the same PCM order as a speaker list.
std::vector<std::uint32_t> cicp_indices(unsigned cicp) {
    switch (cicp) {
    case 1: return {2};
    case 2: return {0, 1};
    case 3: return {0, 1, 2};
    case 4: return {0, 1, 2, 10};
    case 5: return {0, 1, 2, 4, 5};
    case 6: return {0, 1, 2, 3, 4, 5};
    case 7: return {0, 1, 2, 3, 4, 5, 15, 16};
    case 9: return {0, 1, 10};
    case 10: return {0, 1, 4, 5};
    case 11: return {0, 1, 2, 3, 4, 5, 10};
    case 12: return {0, 1, 2, 3, 4, 5, 8, 9};
    case 13: return {15, 16, 2, 26, 8, 9, 0, 1, 10, 36, 13, 14,
                     32, 33, 19, 25, 20, 21, 23, 24, 22, 29, 27, 28};
    case 14: return {0, 1, 2, 3, 4, 5, 17, 18};
    case 16: return {0, 1, 2, 3, 4, 5, 17, 18, 30, 31};
    case 17: return {0, 1, 2, 3, 4, 5, 17, 18, 19, 30, 31, 25};
    case 18: return {0, 1, 2, 3, 4, 5, 41, 42, 17, 18, 19, 30, 31, 25};
    case 19: return {0, 1, 2, 3, 8, 9, 13, 14, 17, 18, 20, 21};
    default: return {};
    }
}

std::vector<BedSpeaker> resolve_bed(std::span<const std::uint32_t> indices,
                                    std::span<const BedSpeaker> extra = {}) {
    std::vector<BedSpeaker> bed;
    bed.reserve(indices.size());
    for (auto id : indices) {
        const auto speaker = std::ranges::find(bed_speakers, id, &BedSpeaker::index);
        if (speaker != std::end(bed_speakers)) {
            bed.push_back(*speaker);
        } else {
            const auto source = std::ranges::find(extra, id, &BedSpeaker::index);
            if (source == extra.end()) return {};
            bed.push_back(*source);
        }
    }
    return bed;
}

BedSpeaker angular_speaker(int azimuth, int elevation, bool low_frequency) {
    if (!low_frequency) {
        for (const auto& s : bed_speakers)
            if (!s.low_frequency() && s.azimuth == azimuth && s.elevation == elevation) return s;
    }
    return {std::nullopt, azimuth, elevation, low_frequency ? lfe : custom};
}

// An explicit 22.2 bed may permute Table 184, but every slot must be
// identified by index. Mirroring an index preserves its frequency band.
std::vector<BedSpeaker> explicit_22_2(const MpeghLayout& layout) {
    const auto ids = cicp_indices(13);
    if (layout.type == 1) {
        if (!std::ranges::is_permutation(layout.speakers, ids)) return {};
        return resolve_bed(layout.speakers, speakers_22_2);
    }
    const auto reference = resolve_bed(ids, speakers_22_2);
    std::vector<BedSpeaker> bed;
    bed.reserve(ids.size());
    for (const auto& p : layout.positions) {
        const auto s = std::ranges::find(reference, p.cicp, &BedSpeaker::index);
        if (s == reference.end()) return {};
        bed.push_back(*s);
        if (p.symmetric) {
            const auto mirror = std::ranges::find_if(reference, [&](const auto& other) { return s->mirrors(other); });
            if (mirror == reference.end()) return {};
            bed.push_back(*mirror);
        }
    }
    if (!std::ranges::is_permutation(bed, reference)) return {};
    return bed;
}

std::vector<BedSpeaker> resolve_bed(const MpeghLayout& layout, bool allow_22_2) {
    if (allow_22_2 && layout.cicp == 13) return resolve_bed(cicp_indices(13), speakers_22_2);
    if (allow_22_2 && !layout.cicp && layout.speaker_count == 24) {
        auto bed = explicit_22_2(layout);
        if (!bed.empty()) return bed;
    }
    if (layout.type == 1) return resolve_bed(layout.speakers);
    if (layout.type != 2) return resolve_bed(cicp_indices(layout.cicp.value_or(0)));
    std::vector<BedSpeaker> bed;
    bed.reserve(layout.speaker_count);
    for (const auto& p : layout.positions) {
        if (p.cicp) {
            const auto s = std::ranges::find(bed_speakers, p.cicp, &BedSpeaker::index);
            if (s == std::end(bed_speakers)) return {};
            bed.push_back(*s);
        } else {
            bed.push_back(angular_speaker(p.azimuth, p.elevation, p.lfe));
        }
        if (p.symmetric) {
            const auto& s = bed.back();
            bed.push_back(angular_speaker(-s.azimuth, s.elevation, s.low_frequency()));
        }
    }
    return bed;
}
} // namespace

std::string_view FdDecoder::set_config(Bytes bytes, const MpeghEvent& event) {
    const auto& c = *event.config;
    if (!config_.empty())
        return std::ranges::equal(bytes, config_) ? "" : "unsupported MPEG-H configuration change";

    // The object path exposes synchronous dry stems and OAM on the
    // core clock. It has no STFT format-converter delay to compensate.
    const bool hoa = accepts_hoa();
    const bool spread = accepts_spread();
    const bool objects = mode_ == Mode::objects || spread;
    const auto signal_limit = fd_signal_limit(c);
    if (!signal_limit || (!objects && c.receiver_delay_compensation))
        return "unsupported MPEG-H frame profile";
    const auto level = c.profile_level - 11;
    constexpr unsigned reference_limit[]{5, 9, 16, 24};
    const bool has_bed = c.groups.front().type == 0;
    const auto object_groups = objects ? std::span(c.groups).subspan(has_bed) : std::span<const MpeghSignalGroup>{};
    const bool valid_groups = objects
        ? !object_groups.empty() && std::ranges::all_of(object_groups, [](const auto& g) { return g.type == 1; })
        : c.groups.size() == 1 && c.groups.front().type == (hoa ? 3u : 0u);
    if (c.reference_layout.speaker_count > reference_limit[level] || !valid_groups)
        return "unsupported MPEG-H signal groups";
    const auto bed_count = has_bed ? c.groups.front().signals : 0u;
    unsigned signal_count{};
    for (const auto& group : c.groups) signal_count += group.signals;
    if (signal_count > signal_limit) return "unsupported MPEG-H signal count";

    const auto& group_layout = c.groups.front().layout;
    const auto& source = group_layout ? *group_layout : c.reference_layout;
    const bool allow_22_2 = downmix_layout_ || (allow_22_2_ && mode_ == Mode::bed && !mae_);
    auto bed = has_bed ? resolve_bed(source, allow_22_2) : std::vector<BedSpeaker>{};
    if (bed.size() != bed_count ||
        (!objects && group_layout && resolve_bed(c.reference_layout, allow_22_2) != bed))
        return "unsupported MPEG-H speaker layout";
    // A coded matrix addresses source slots by geometry. Only a bed
    // delivered directly needs a unique named role for every channel.
    for (auto i = bed.begin(); i != bed.end(); ++i) {
        if (downmix_layout_) {
            if (std::find(bed.begin(), i, *i) != i) return "unsupported MPEG-H repeated source speaker";
        } else if (!i->index || std::ranges::find(bed.begin(), i, i->role, &BedSpeaker::role) != i)
            return "unsupported MPEG-H loudspeaker assignment";
    }
    // A bed may carry downmix instructions that the decoder only needs
    // when a target layout was requested. Repeats were rejected on parsing.
    const auto known_extension = [&](unsigned id) {
        return (id == 3 && mae_ && event.scene) || (id == 1 && mode_ == Mode::bed);
    };
    if ((mode_ == Mode::stereo && (c.reference_layout.cicp != 2 || !c.plain_channel_pair)) ||
        !std::ranges::all_of(c.config_extensions, known_extension) ||
        c.object_metadata.size() != object_groups.size() ||
        c.hoa_metadata.size() != unsigned(hoa))
        return "unsupported MPEG-H elements or coding tools";
    // The frame repeats the configuration order. AudioPreRoll is always
    // first and the frame inspector consumes it before the core decoder.
    std::vector<FdExtension> extensions;
    auto fill = c.fill_elements.begin();
    auto object = c.object_metadata.begin();
    for (const auto id : c.element_extensions) {
        if (id == 3) continue;
        if (id != 0 && id != 5 && id != 7) return "unsupported MPEG-H elements or coding tools";
        const auto& e = id == 0 ? *fill++ : id == 5 ? *object++ : c.hoa_metadata.front();
        extensions.push_back({e.preceding_elements, e.default_bytes, id == 0, e.fragmented});
    }
    const auto pad = bytes.size() * 8 - c.syntax_bits;
    if (bytes.back() & ((1u << pad) - 1)) return "invalid MPEG-H configuration padding";
    // Each element takes the first free slot. A shifted pair counts
    // only unassigned slots after placing its first channel. The config
    // reader has checked its distance and the total number of signals.
    using Kind = MpeghChannelElement::Type;
    std::vector<unsigned> free(signal_count);
    std::iota(free.begin(), free.end(), 0u);
    std::vector<FdElement> plan;
    for (const auto& e : c.channel_elements) {
        if (!e.plain) return "unsupported MPEG-H core tools";
        FdElement binding{e.type, free.front()};
        const bool in_bed = binding.first < bed_count;
        free.erase(free.begin());
        if (e.type == Kind::pair) {
            binding.second = free[e.shift];
            free.erase(free.begin() + e.shift);
            if (in_bed && binding.second >= bed_count) return "unsupported MPEG-H pair across groups";
            if (in_bed && (bed[binding.first].low_frequency() || bed[binding.second].low_frequency()))
                return "unsupported MPEG-H LFE in channel pair";
        } else if (e.type == Kind::lfe && (!in_bed || !bed[binding.first].low_frequency())) {
            return "unsupported MPEG-H LFE assignment";
        }
        plan.push_back(binding);
    }
    if (objects) {
        auto& oam = oam_.emplace(bed_count, spread);
        for (std::size_t i = 0; i < object_groups.size(); ++i) {
            const auto& metadata = c.object_metadata[i];
            // A group's OAM precedes its first audio element. A CPE straddling
            // two groups would consume the next first slot without such an element.
            const auto at = metadata.preceding_elements;
            if (at >= plan.size() || plan[at].first != bed_count + oam.count())
                return "unsupported MPEG-H object metadata position";
            if (auto error = oam.add_group(bytes, metadata, object_groups[i].signals); !error.empty())
                return error;
        }
        // A legacy host has only one width interpretation for the whole block.
        if (mode_ == Mode::spread && oam.uniform_spread_mask() && !oam.uniform_spread())
            return "unsupported mixed MPEG-H spread modes";
    }
    if (hoa) {
        const auto& metadata = c.hoa_metadata.front();
        if (metadata.preceding_elements)
            return "unsupported MPEG-H HOA extension layout";
        HoaAmbience::Grid grid;
        if (mode_ == Mode::hoa_directions || mode_ == Mode::hoa_directions_vectors) {
#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
            grid = hoa_nodes;
#else
            return "unsupported MPEG-H HOA directions in this build";
#endif
        }
        const auto config = *BitReader::from_range({bytes, metadata.bit_offset, metadata.bytes * 8});
        const bool vectors = mode_ == Mode::hoa_vectors || mode_ == Mode::hoa_directions_vectors;
        if (auto error = hoa_.emplace().configure(config, c.profile_level, signal_count, grid, vectors);
            !error.empty())
            return error;
        if (mode_ == Mode::hoa_first_order && hoa_->order() != 1)
            return "unsupported MPEG-H HOA order for first-order reader";
    }
    if (downmix_layout_) {
        if (auto error = set_downmix(bytes, c, bed); !error.empty()) return error;
    }
    core_.emplace(std::move(plan), c.element_lengths, std::move(extensions), metadata_at_end_);
    indices_.resize(bed.size());
    std::ranges::transform(bed, indices_.begin(), [](const auto& s) { return *s.index; });
    speakers_.resize(bed.size());
    std::ranges::transform(bed, speakers_.begin(), &BedSpeaker::role);
    const auto& layout = objects ? source : c.reference_layout;
    layout_ = downmix_layout_ ? *downmix_layout_ : has_bed ? layout.cicp.value_or(0) : 0;
    profile_level_ = c.profile_level;
    if (mae_ && event.scene) {
        if (auto error = interaction_.emplace().configure(profile_level_, channels(),
                static_cast<unsigned>(speakers_.size()), *event.scene, *mae_); !error.empty())
            return error;
    }
    samples_.resize(1024 * (hoa ? channels() : signal_count));
    mixed_.resize(downmix_layout_ ? 1024 * channels() : 0);
    if (!responses_.empty()) {
        equalizer_.emplace(responses_);
        partial_mix_.resize(mixed_.size());
    }
    config_.assign(bytes.begin(), bytes.end());
    return {};
}

std::string_view FdDecoder::set_downmix(Bytes bytes, const MpeghConfig& c, std::vector<BedSpeaker>& bed) {
    if (mode_ != Mode::bed)
        return "unsupported MPEG-H downmix for this programme";
    if (mae_) return "unsupported MPEG-H downmix with interaction";
    auto output = resolve_bed(cicp_indices(*downmix_layout_));
    if (output.empty() || output.size() >= bed.size())
        return "unsupported MPEG-H downmix layout pair";
    if (!c.downmix) return "unsupported MPEG-H downmix without downmix configuration";
    const auto& config = *c.downmix;
    if (config.type == 0) return "unsupported MPEG-H rule-based downmix";
    // Fraunhofer's decoder ignores coded matrices in immersive mode. A
    // missing passive flag (type 1) or a clear one selects its adaptive
    // equalization, which a static gain matrix does not reproduce.
    if (config.type == 2 && config.immersive) return "unsupported MPEG-H immersive downmix";
    if (config.type == 1 || !config.passive) return "unsupported MPEG-H active downmix";
    const MpeghDownmixTarget* target = nullptr;
    for (const auto& t : config.targets) {
        if (t.cicp != *downmix_layout_) continue;
        if (target) return "unsupported ambiguous MPEG-H downmix target layout";
        target = &t;
    }
    if (!target) return "unsupported MPEG-H downmix target layout";
    if (target->type == 0) return "unsupported MPEG-H rule-based downmix";
    // Bed mode has a single channel group. The parser has already checked
    // each matrix's nonempty group list against that group.
    if (target->matrices.size() != 1) return "unsupported ambiguous MPEG-H downmix matrix";
    const auto& matrix = target->matrices.front();
    const auto& group = c.groups.front();
    const auto& source = group.layout ? *group.layout : c.reference_layout;
    const auto range = BitReader::from_range({bytes, matrix.bit_offset, matrix.bits});
    if (!range) return "truncated MPEG-H downmix matrix";
    if (auto error = decode_downmix_matrix(*range, {source.cicp.value_or(0), bed}, {target->cicp, output},
                                           gains_, allow_eq_ ? &responses_ : nullptr);
        !error.empty()) return error;
    downmix_id_ = target->id;
    sources_ = std::move(bed);
    bed = std::move(output);
    return {};
}

std::string_view FdDecoder::configure(Bytes bytes) {
    auto event = inspect_mpegh_config(bytes);
    if (!event.error.empty()) return event.error;
    if (const auto err = set_config(bytes, event); !err.empty()) return err;
    if (mae_ && !interaction_) return "unsupported MPEG-H raw configuration without interaction scene";
    raw_ = std::move(event.config);
    return {};
}

FdResult FdDecoder::decode(Bytes bytes) {
    return frame(bytes, inspect_mpegh_frame(bytes, *raw_));
}

FdResult FdDecoder::push(const MhasPacket& packet, std::uint64_t offset) {
    const auto event = stream_.push(packet, offset);
    if (event.error.empty()) {
        // ATSC A/342-3 A.6. The main frame delimits earcon packets but
        // only programme audio advances the dry output sample clock.
        if (const auto error = earcons_.validate(packet, offset); !error.empty()) return {error};
    }
    return accept(packet, event);
}

FdResult FdDecoder::accept(const MhasPacket& packet, const MpeghEvent& event) {
    if (!event.error.empty()) return {event.error};
    // Checked in packet order by push() for raw MHAS or SampleReader for mhm1.
    if (MpeghEarcons::handles(packet)) return {};
    if (application_packet(packet.type)) return {};
    if (packet.label > 16) return {"unsupported MPEG-H auxiliary stream"};
    switch (packet.type) {
    case 0: case 6: case 7: case 14: case 17: // Fill, sync, sync gap, buffer info and truncation.
        return {};
    case 1:
        if (label_ && label_ != packet.label) return {"unsupported MPEG-H main stream change"};
        label_ = packet.label;
        // A configuration starts a fresh ASI lifetime, even if the same
        // core config recurs. Keep the choice private until reannounced.
        awaiting_scene_ = mae_ && !event.scene;
        return {set_config(packet.payload, event)};
    case 3:
        if (!mae_) return {"unsupported MHAS packet in MPEG-H FD stream"};
        if (interaction_) {
            if (!std::ranges::equal(packet.payload, scene_bytes_))
                return {"unsupported MPEG-H interaction scene change"};
        } else {
            if (const auto error = interaction_.emplace().configure(profile_level_, channels(),
                    static_cast<unsigned>(speakers_.size()), *event.scene, *mae_); !error.empty()) return {error};
            scene_bytes_.assign(packet.payload.begin(), packet.payload.end());
        }
        awaiting_scene_ = false;
        return {};
    case 2:
        return frame(packet.payload, event);
    default:
        return {"unsupported MHAS packet in MPEG-H FD stream"};
    }
}

FdResult FdDecoder::frame(Bytes bytes, const MpeghEvent& event) {
    if (!event.error.empty()) return {event.error};
    if (mae_ && !interaction()) return {"unsupported MPEG-H audio before interaction scene"};
    // Independent entry initializes every spectral context. A repeated
    // configuration alone neither primes the decoder nor clears its overlap.
    if (event.independent && event.preroll && event.preroll->apply_crossfade)
        return {"unsupported MPEG-H AudioPreRoll crossfade"};
    std::optional<BitReader> prior;
    if (const auto error = fd_entry(bytes, event, config_, started_, prior); !error.empty()) return {error};
    auto* metadata = oam_ ? &*oam_ : nullptr;
    auto* hoa = hoa_ ? &*hoa_ : nullptr;
    const auto decode_au = [&](BitReader bits, bool independent) {
        const auto error = core_->decode(bits, samples_, independent, metadata, hoa);
        if (error.empty() && interaction_ && !interaction_->offsets().empty())
            metadata->position(interaction_->offsets());
        return error;
    };
    if (prior) {
        if (auto err = decode_au(*prior, true); !err.empty()) return {err};
        if (equalizer_) filter_hops(); // Prime analysis and synthesis without delivering pre-roll PCM.
    }
    BitReader current(bytes);
    (void)current.skip(event.audio_bit_offset);
    if (auto err = decode_au(current, event.independent); !err.empty()) return {err};
    // User gains affect the next complete outer AU, never the spectral
    // overlap or object history carried into subsequent selections.
    if (interaction_) interaction_->apply(samples_);
    started_ = true;
    const auto& t = *event.timing;
    FdResult result{.ready = true,
                    .independent = event.independent,
                    .preroll_count = event.preroll ? static_cast<unsigned>(event.preroll->frames.size()) : 0u,
                    .trim_start = t.first_sample,
                    .trim_end = t.frame_samples - t.first_sample - t.samples};
    if (equalizer_) {
        // Four hops return the last hop of the previous AU followed by
        // the first three of this AU. Trim only after the fourth is ready.
        filter_hops();
        auto previous = complete_downmix();
        mix(std::span(samples_).subspan(DownmixEqualizer::hop * sources_.size()), partial_mix_);
        pending_ = result;
        result = previous;
    } else {
        std::span<float> pcm = samples_;
        if (!gains_.empty()) {
            mix(samples_, mixed_);
            pcm = mixed_;
        }
        result.pcm = pcm.subspan(t.first_sample * channels(), t.samples * channels());
    }
    result.input_frames = t.samples;
    result.has_preroll_extension = event.preroll.has_value();
    return result;
}

void FdDecoder::mix(std::span<const float> source, std::span<float> target) const noexcept {
    const auto inputs = sources_.size(), outputs = std::size_t{channels()};
    for (std::size_t n = 0; n < source.size() / inputs; ++n) {
        const auto* x = &source[n * inputs];
        auto* y = &target[n * outputs];
        for (std::size_t o = 0; o < outputs; ++o) {
            float sum = 0;
            for (std::size_t i = 0; i < inputs; ++i) sum += x[i] * gains_[i * outputs + o];
            y[o] = sum;
        }
    }
}

void FdDecoder::filter_hops() {
    const auto step = DownmixEqualizer::hop * sources_.size();
    for (std::size_t offset = 0; offset < samples_.size(); offset += step) {
        auto hop = std::span(samples_).subspan(offset, step);
        equalizer_->process(hop, hop);
    }
}

FdResult FdDecoder::complete_downmix() {
    if (!pending_.ready) return {};
    const auto tail = DownmixEqualizer::hop;
    mix(std::span(samples_).first(tail * sources_.size()), std::span(partial_mix_).last(tail * channels()));
    mixed_.swap(partial_mix_);
    auto out = std::exchange(pending_, {});
    out.pcm = std::span(mixed_).subspan(out.trim_start * channels(),
                                        mixed_.size() - (out.trim_start + out.trim_end) * channels());
    return out;
}

FdResult FdDecoder::drain() {
    if (!pending_.ready) return {};
    // One hop of the core's synthesis tail completes the last window.
    // It contributes to the final AU without extending the source clock.
    auto tail = std::span(samples_).first(DownmixEqualizer::hop * sources_.size());
    core_->copy_overlap(tail);
    equalizer_->process(tail, tail);
    return complete_downmix();
}

std::string_view FdDecoder::finish() const noexcept {
    if (const auto error = stream_.finish(); !error.empty()) return error;
    if (core_ && core_->assembling_metadata()) return "unfinished MPEG-H metadata segments";
    return earcons_.finish();
}

void FdDecoder::reset() noexcept {
    stream_ = {};
    earcons_ = {};
    pending_ = {};
    if (raw_) {
        if (equalizer_) equalizer_->reset();
        core_->reset();
        if (oam_) oam_->reset();
        if (hoa_) hoa_->reset();
    } else {
        config_.clear();
        interaction_.reset();
        awaiting_scene_ = false;
        scene_bytes_.clear();
        core_.reset();
        oam_.reset();
        hoa_.reset();
        indices_.clear();
        speakers_.clear();
        layout_ = 0;
        downmix_id_.reset();
        sources_.clear();
        gains_.clear();
        mixed_.clear();
        equalizer_.reset();
        responses_.clear();
        partial_mix_.clear();
    }
    label_ = 0;
    started_ = false;
}

} // namespace ooa::mpegh
