// SPDX-License-Identifier: Apache-2.0
#include "fd.hpp"
#include "fields.hpp"

#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
#include <ooa_mpegh_hoa_nodes.hpp>
#endif

#include <algorithm>
#include <bitset>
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

void apply_mae(std::span<float> pcm, std::span<const float> gains) noexcept {
    for (std::size_t channel = 0; channel < gains.size(); ++channel) {
        const auto gain = gains[channel];
        if (gain == 1.f) continue;
        for (auto i = channel; i < pcm.size(); i += gains.size())
            pcm[i] = gain == 0.f ? 0.f : pcm[i] * gain;
    }
}
} // namespace

std::string_view FdDecoder::set_config(Bytes bytes, const MpeghEvent& event) {
    const auto& c = *event.config;
    if (!config_.empty())
        return std::ranges::equal(bytes, config_) ? "" : "unsupported MPEG-H configuration change";

    const bool hoa = accepts_hoa();
    const bool spread = accepts_spread();
    const bool objects = mode_ == Mode::objects || spread;
    const auto limits = fd_limits(c);
    // Object and mixed HOA outputs share the core clock, ahead of
    // receiver format conversion and its delay compensation.
    const bool mixed_field = hoa && mode_ == Mode::bed;
    if (!limits.signals || (c.receiver_delay_compensation && !objects && !mixed_field))
        return "unsupported MPEG-H frame profile";
    const bool matrix = mode_ == Mode::bed && downmix_layout_;
    // read_groups() enforces nondecreasing types. Remove the sole terminal
    // HOA group before matching channels and objects in their coded order.
    const auto prefix = std::span(c.groups).first(c.groups.size() - unsigned(hoa));
    const bool valid_prefix = mode_ == Mode::hoa_only ? prefix.empty()
        : !prefix.empty() && prefix.back().type == (objects ? 1u : 0u) &&
          (mode_ != Mode::stereo || prefix.size() == 1);
    if (c.reference_layout.speaker_count > limits.reference || !valid_prefix || (hoa && c.groups.back().type != 3))
        return "unsupported MPEG-H signal groups";
    unsigned signal_count{};
    for (const auto& group : c.groups) signal_count += group.signals;
    if (signal_count > limits.signals) return "unsupported MPEG-H signal count";

    const bool allow_22_2 = matrix || (allow_22_2_ && mode_ == Mode::bed && !mae_);
    std::vector<BedSpeaker> bed;
    std::size_t bed_groups{};
    std::uint32_t group_starts{};
    for (const auto& group : prefix) {
        if (group.type != 0) break;
        ++bed_groups;
        const auto& layout = group.layout ? *group.layout : c.reference_layout;
        auto speakers = resolve_bed(layout, allow_22_2);
        if (speakers.size() != group.signals ||
            (c.groups.size() == 1 && group.layout && resolve_bed(c.reference_layout, allow_22_2) != speakers))
            return "unsupported MPEG-H speaker layout";
        // Matrices address source slots within one group. Direct output
        // needs a group boundary to disambiguate repeated speaker roles.
        const auto start = bed.size();
        if (separate_beds_) group_starts |= std::uint32_t{1} << start;
        if (matrix) {
            for (auto i = speakers.begin(); i != speakers.end(); ++i)
                if (std::find(speakers.begin(), i, *i) != i) return "unsupported MPEG-H repeated source speaker";
        }
        if (bed.empty()) bed = std::move(speakers);
        else bed.insert(bed.end(), speakers.begin(), speakers.end());
        if (!matrix) {
            const auto first = separate_beds_ ? bed.begin() + start : bed.begin();
            for (auto i = bed.begin() + start; i != bed.end(); ++i)
                if (!i->index || std::ranges::find(first, i, i->role, &BedSpeaker::role) != i)
                    return "unsupported MPEG-H loudspeaker assignment";
        }
    }
    const auto bed_count = static_cast<unsigned>(bed.size());
    const auto object_groups = prefix.subspan(bed_groups);
    // A bed may carry downmix instructions that the decoder only needs
    // when a target layout was requested. Repeats were rejected on parsing.
    const auto known_extension = [&](unsigned id) {
        return id == 7 || (id == 3 && mae_ && event.scene) || (id == 1 && mode_ == Mode::bed && !hoa);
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
        extensions.push_back({e.preceding_elements, e.default_bytes, static_cast<FdExtension::Type>(id), e.fragmented});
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
    auto group = c.groups.begin();
    auto group_end = group->signals;
    for (const auto& e : c.channel_elements) {
        if (!e.plain) return "unsupported MPEG-H core tools";
        FdElement binding{e.type, free.front()};
        const bool in_bed = binding.first < bed_count;
        free.erase(free.begin());
        if (e.type == Kind::pair) {
            binding.second = free[e.shift];
            free.erase(free.begin() + e.shift);
            while (binding.first >= group_end) group_end += (++group)->signals;
            if (binding.second >= group_end) return "unsupported MPEG-H pair across groups";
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
            // A group's OAM precedes its first audio element.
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
        // A single HOA extension binds the sole sound field. It may
        // appear anywhere up to the first HOA transport element.
        const auto at = metadata.preceding_elements;
        if (at >= plan.size() || plan[at].first > bed_count + object_count())
            return "unsupported MPEG-H HOA extension layout";
        HoaAmbience::Grid grid;
        if (hoa_options_->directions) {
#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
            grid = hoa_nodes;
#else
            return "unsupported MPEG-H HOA directions in this build";
#endif
        }
        const auto config = *BitReader::from_range({bytes, metadata.bit_offset, metadata.bytes * 8});
        const auto transports = c.groups.back().signals;
        if (auto error = hoa_.emplace().configure(config, c.profile_level, transports, grid, hoa_options_->vectors);
            !error.empty()) return error;
        if (!hoa_options_->higher && hoa_->order() != 1)
            return "unsupported MPEG-H HOA order for first-order reader";
    }
    if (downmix_layout_) {
        if (auto error = set_downmix(bytes, c, bed); !error.empty()) return error;
    }
    core_.emplace(std::move(plan), c.element_lengths, std::move(extensions), metadata_at_end_, limits.tools);
    indices_.resize(bed.size());
    std::ranges::transform(bed, indices_.begin(), [](const auto& s) { return *s.index; });
    speakers_.resize(bed.size());
    std::ranges::transform(bed, speakers_.begin(), &BedSpeaker::role);
    const auto& group_layout = c.groups.front().layout;
    const auto& layout = (objects || hoa) && group_layout ? *group_layout : c.reference_layout;
    // A concatenated bed is an explicit list, even if its size matches
    // the reference layout or its first group inherits a CICP preset.
    layout_ = downmix_layout_.value_or(bed_groups == 1 ? layout.cicp.value_or(0) : 0);
    bed_group_start_mask_ = group_starts;
    level_ = limits.level;
    if (mae_ && event.scene) {
        if (auto error = set_scene(*event.scene); !error.empty()) return error;
    }
    samples_.resize(1024 * (hoa ? channels() : signal_count));
    mixed_.resize(downmix_layout_ ? 1024 * channels() : 0);
    if (active_ || !responses_.empty()) {
        stft_.emplace(sources_.size(), active_ ? channels() : 0, responses_);
        partial_mix_.resize(mixed_.size());
        if (mae_) pending_mae_gains_.resize(signal_count);
    }
    config_.assign(bytes.begin(), bytes.end());
    return {};
}

std::string_view FdDecoder::set_scene(const MpeghScene& scene) {
    // MAE IDs address restored input slots even when the target bed is smaller.
    const auto bed = static_cast<unsigned>(downmix_id_ ? sources_.size() : speakers_.size());
    const auto components = hoa_ ? hoa_->channels() : 0;
    return interaction_.emplace().configure(level_, bed, object_count(), components, scene, *interaction_options());
}

std::string_view FdDecoder::set_downmix(Bytes bytes, const MpeghConfig& c, std::vector<BedSpeaker>& bed) {
    if (mode_ != Mode::bed)
        return "unsupported MPEG-H downmix for this programme";
    auto output = resolve_bed(cicp_indices(*downmix_layout_));
    if (output.empty() || output.size() >= bed.size())
        return "unsupported MPEG-H downmix layout pair";
    if (!c.downmix) return "unsupported MPEG-H downmix without downmix configuration";
    const auto& config = *c.downmix;
    if (config.type == 0) return "unsupported MPEG-H rule-based downmix";
    // Fraunhofer's decoder ignores coded matrices in immersive mode.
    // A missing passive flag (type 1) defaults to active equalization.
    if (config.type == 2 && config.immersive) return "unsupported MPEG-H immersive downmix";
    if (!config.passive && !allow_active_) return "unsupported MPEG-H active downmix";
    if (config.phase_align) return "unsupported MPEG-H downmix phase alignment";
    const MpeghDownmixTarget* target = nullptr;
    std::bitset<128> ids;
    for (const auto& t : config.targets) {
        if (!t.id || t.id == 127 || ids.test(t.id)) return "invalid MPEG-H downmix ID";
        ids.set(t.id);
        if (t.cicp != *downmix_layout_ || (mae_ && mae_->downmix_id && t.id != *mae_->downmix_id)) continue;
        if (target) return "unsupported ambiguous MPEG-H downmix target layout";
        target = &t;
    }
    if (!target) return "unsupported MPEG-H downmix target layout";
    if (target->type == 0) return "unsupported MPEG-H rule-based downmix";
    // Signal_groupID indexes Signals3d(), independently of matrix order.
    // The parser checked every index. Decode a shared payload against
    // each assigned group's geometry and join the rows in PCM order.
    std::vector<const MpeghDownmixMatrix*> assigned(c.groups.size());
    for (const auto& matrix : target->matrices) {
        for (const auto id : matrix.groups) {
            if (assigned[id] && assigned[id] != &matrix) return "unsupported ambiguous MPEG-H downmix matrix";
            assigned[id] = &matrix;
        }
    }
    std::size_t first{};
    gains_.reserve(bed.size() * output.size());
    for (std::size_t i = 0; i < c.groups.size(); ++i) {
        const auto* matrix = assigned[i];
        if (!matrix) return "unsupported missing MPEG-H downmix matrix for channel group";
        const auto& group = c.groups[i];
        const auto& source = group.layout ? *group.layout : c.reference_layout;
        const DownmixLayout input{source.cicp.value_or(0), std::span(bed).subspan(first, group.signals)};
        const auto range = BitReader::from_range({bytes, matrix->bit_offset, matrix->bits});
        if (!range) return "truncated MPEG-H downmix matrix";
        if (auto error = append_downmix_matrix(*range, input, {target->cicp, output},
                                               gains_, allow_eq_ ? &responses_ : nullptr);
            !error.empty()) return error;
        first += group.signals;
    }
    downmix_id_ = target->id;
    active_ = !config.passive;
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
            if (const auto error = set_scene(*event.scene); !error.empty()) return {error};
            scene_bytes_.assign(packet.payload.begin(), packet.payload.end());
        }
        awaiting_scene_ = false;
        return {};
    case 12: case 13:
        if (!mae_) return {"unsupported MPEG-H user interaction without MAE"};
        if (packet.label != label_) return {"invalid MPEG-H user interaction label"};
        if (!interaction()) return {"MPEG-H user interaction before scene"};
        return {interaction_->receive(packet)};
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
    std::optional<FdPreRoll> prior;
    if (const auto error = fd_entry(bytes, event, config_, started_, prior); !error.empty()) return {error};
    auto* metadata = oam_ ? &*oam_ : nullptr;
    auto* hoa = hoa_ ? &*hoa_ : nullptr;
    const auto decode_au = [&](BitReader bits, bool independent, const FdPreRoll* entry) {
        const auto error = core_->decode(bits, samples_, independent, metadata, hoa, entry);
        if (error.empty() && interaction_ && !interaction_->offsets().empty())
            metadata->position(interaction_->offsets());
        return error;
    };
    if (prior && prior->cold) {
        if (auto err = decode_au(prior->audio, true, nullptr); !err.empty()) return {err};
        if (stft_) {
            if (interaction_) apply_mae(samples_, interaction_->gains());
            filter_hops(samples_); // Prime the overlap and energy histories.
        }
    }
    BitReader current(bytes);
    (void)current.skip(event.audio_bit_offset);
    if (auto err = decode_au(current, event.independent, prior ? &*prior : nullptr); !err.empty()) return {err};
    // User gains affect the next complete outer AU, never the spectral
    // overlap or object history carried into subsequent selections.
    if (interaction_) apply_mae(samples_, interaction_->gains());
    started_ = true;
    const auto& t = *event.timing;
    FdResult result{.ready = true,
                    .independent = event.independent,
                    .preroll_count = event.preroll ? static_cast<unsigned>(event.preroll->frames.size()) : 0u,
                    .trim_start = t.first_sample,
                    .trim_end = t.frame_samples - t.first_sample - t.samples};
    if (stft_) {
        // A later selection without another AU must not alter the final overlap.
        if (interaction_) pending_mae_gains_ = interaction_->gains();
        auto previous = filter_hops(samples_);
        pending_ = result;
        result = previous;
    } else {
        std::span<float> pcm = samples_;
        if (!gains_.empty()) {
            mix_pcm(samples_, sources_.size(), gains_, mixed_);
            pcm = mixed_;
        }
        result.pcm = pcm.subspan(t.first_sample * channels(), t.samples * channels());
    }
    result.input_frames = t.samples;
    result.has_preroll_extension = event.preroll.has_value();
    return result;
}

FdResult FdDecoder::filter_hops(std::span<float> input) {
    // The first hop completes the preceding AU, including at EOF.
    // Remaining hops start the new AU. Apply trims only to a complete block.
    const auto src = DownmixStft::hop * sources_.size();
    const auto dst = DownmixStft::hop * channels();
    stft_->process(input.first(src), gains_, std::span(partial_mix_).last(dst));
    auto out = std::exchange(pending_, {});
    if (out.ready) {
        mixed_.swap(partial_mix_);
        out.pcm = std::span(mixed_).subspan(out.trim_start * channels(),
                                            mixed_.size() - (out.trim_start + out.trim_end) * channels());
    }
    for (std::size_t i = 1; i * src < input.size(); ++i)
        stft_->process(input.subspan(i * src, src), gains_, std::span(partial_mix_).subspan((i - 1) * dst, dst));
    return out;
}

FdResult FdDecoder::drain() {
    if (!pending_.ready) return {};
    // One hop of the core's synthesis tail completes the last window.
    // It contributes to the final AU without extending the source clock.
    auto tail = std::span(samples_).first(DownmixStft::hop * sources_.size());
    core_->copy_overlap(tail);
    apply_mae(tail, pending_mae_gains_);
    return filter_hops(tail);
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
    pending_mae_gains_.clear();
    if (raw_) {
        if (stft_) stft_->reset();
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
        bed_group_start_mask_ = 0;
        downmix_id_.reset();
        active_ = false;
        sources_.clear();
        gains_.clear();
        mixed_.clear();
        stft_.reset();
        responses_.clear();
        partial_mix_.clear();
    }
    label_ = 0;
    started_ = false;
}

} // namespace ooa::mpegh
