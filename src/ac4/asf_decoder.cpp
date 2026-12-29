// SPDX-License-Identifier: Apache-2.0
#include "asf_decoder.hpp"
#include "asf.hpp"
#include "direct_slots.hpp"
#include "pcm.hpp"
#include "presentation.hpp"
#include "../oamd_slots.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>

namespace ooa::ac4 {

unsigned LfeOrder::output(unsigned source) const noexcept {
    if (source == first) return 0;
    if (source == second) return 1;
    return source + (source < first) + (source < second);
}

void LfeOrder::reorder(std::vector<OamdSlot>& slots) const {
    if (first) std::rotate(slots.begin(), slots.begin() + *first, slots.begin() + *first + 1);
    if (second) std::rotate(slots.begin() + 1, slots.begin() + *second, slots.begin() + *second + 1);
}

namespace {
using namespace std::string_view_literals;
constexpr unsigned object_tracks[]{0, 6, 8, 10}; // Part 2 Table 55.

// In Part 2 a channel bed, direct objects and A-JOC use the same
// presentation directory, fragmentation and pair of independence flags.
AsfDecoder::Result check_grouped(const AsfDecoder::Input& input, bool allow_hfr, bool lanes = false,
                                 std::optional<unsigned> position = std::nullopt) {
    const auto& program = input.program();
    if (program.version != 1 || program.alternative || program.rate_factor != 1 ||
        (position ? *position >= program.groups.size() : program.groups.size() != 1))
        return {"unsupported AC-4 presentation (requires one full-rate group)"};
    if (program.rate_fraction > 1 && !allow_hfr)
        return {"unsupported AC-4 fragmented audio without HFR opt-in"};
    const auto& group = input.info.groups[program.groups[position.value_or(0)]];
    if (group.audio.empty() || (group.audio.size() > 1 && !lanes) ||
        std::any_of(group.audio.begin(), group.audio.end(), [](const auto& a) { return !a.substream_index; }))
        return {"unsupported AC-4 group (requires one local audio substream)"};
    return {};
}

// Part 2 §6.2.1.6. Every audio substream in the group has its own
// physical index and, for fragmented transmission, its own cuts.
AsfDecoder::Result check_lanes(const AsfDecoder::Input& input, const Ac4Group& group, bool bind_slots,
                               bool dual_lfe, bool ajoc) {
    if (group.audio.size() == 1) return {};
    const auto& first = group.audio.front();
    // Sharing across presentations is valid. Within this group each
    // declaration needs its own signal source and fragment assembler.
    std::vector<bool> seen(input.info.substreams.size());
    bool low{};
    for (const auto& a : group.audio) {
        if (!ajoc) {
            if (a.ajoc || a.channel_mode || (!a.dynamic_objects && !bind_slots))
                return {"unsupported AC-4 group (requires direct dynamic objects in every substream)"};
            if (!a.object_count) return {"unsupported AC-4 direct object count"};
        }
        // Only a continuation inherits a named LFE2. Independent b_lfe
        // flags do not identify a pair (§6.3.2.10.4–6).
        if (a.lfe) {
            if (low && !(dual_lfe && a.direct_assignment.kind == Ac4DirectAssignment::Kind::bed_continuation))
                return {ajoc ? "unsupported AC-4 A-JOC group with several LFE signals"sv
                             : "unsupported AC-4 direct object group with several LFE signals"sv};
            low = true;
        }
        const auto slot = *a.substream_index;
        if (seen[slot]) return {"unsupported repeated AC-4 audio substream in object group"};
        seen[slot] = true;
        if (a.hsf_substream || a.sample_rate != first.sample_rate)
            return {"unsupported AC-4 sampling frequency difference between object substreams"};
    }
    return {};
}

// n_substream_groups of ac4_presentation_v1_info (§6.2.1.2), which sizes
// the sg_gain loop of the presentation substream.
unsigned substream_groups(const Ac4Presentation& program) {
    if (!program.config) return 1;
    switch (*program.config) {
    case 1: return 1; // Main and dialogue enhancement form one group.
    case 3: return 3;
    case 5: return static_cast<unsigned>(program.groups.size());
    default: return 2;
    }
}

// Signals of all substreams, including an explicit LFE.
unsigned total_objects(const Ac4Group& group) {
    unsigned total = 0;
    for (const auto& a : group.audio) total += a.object_count;
    return total;
}

// §6.2.3.2 codes the mono LFE before the full-band element. ASF stores it
// after that element's planes. OAMD follows table order for a bed and
// puts an explicit dynamic LFE first (§§6.2.1.11, 6.3.9.5).
// In a group with A-JOC each lane has its own QMF bank. Its LFE
// comes out first, even for a direct bed with an LFE later in table order.
struct ObjectLfe {
    LfeOrder spectrum, bank, metadata;
};

ObjectLfe object_lfe(const Ac4Group& group, bool core) {
    ObjectLfe lfe;
    unsigned base = 0;
    for (const auto& a : group.audio) {
        const auto width = core && a.ajoc ? a.ajoc_downmix_count : a.object_count;
        if (a.lfe) {
            if (lfe.bank.first) {
                // Table 64/65 puts LFE2 last in the continuation.
                // Its separate QMF bank puts it ahead of that lane's rows.
                lfe.spectrum.second = lfe.metadata.second = base + width - 1;
                lfe.bank.second = base;
            } else {
                if (!a.ajoc) lfe.spectrum.first = base + width - 1;
                lfe.bank.first = base;
                lfe.metadata.first = base + a.direct_assignment.lfe_index().value_or(0);
            }
        }
        base += width;
    }
    return lfe;
}

// An embedded and a legacy presentation can share the same TOC.
// A global restart applies to both, regardless of which one is selected.
AsfDecoder::Result check_independence(const AsfDecoder::Input& input) {
    // Part 2 §§4.5.2 and 6.3.2.1.3. The reverse implication holds
    // when these flags account for every substream at a group start.
    const auto& program = input.program();
    const auto& frame = input.info.frame;
    if (frame.iframe_global) {
        for (const auto& p : input.info.programs)
            if (p.presentation_substream && !p.independent) return {"conflicting AC-4 I-frame flags"};
        for (const auto& g : input.info.groups) {
            // Only the first audio frame in a multiplied group starts here.
            for (const auto& a : g.audio)
                if (a.substream_index && !(a.independent_mask & 1)) return {"conflicting AC-4 I-frame flags"};
            if (g.oamd_substream && !g.oamd_independent)
                return {.error = "conflicting AC-4 OAMD I-frame flags", .oamd_error = true};
        }
    } else if (frame.sequence_counter % program.rate_fraction == 0 && input.info.programs.size() == 1) {
        // A decoder may handle just one of the presentation's groups.
        // The global flag covers the presentation and every local group.
        if (program.version && !program.independent) return {};
        // Several groups may reference the same OAMD substream (§6.3.3.2.1).
        std::vector<bool> accounted(input.info.substreams.size());
        if (program.presentation_substream) accounted[*program.presentation_substream] = true;
        for (const auto index : program.groups) {
            const auto& g = input.info.groups[index];
            if (g.oamd_substream && !g.oamd_independent) return {};
            if (g.oamd_substream) accounted[*g.oamd_substream] = true;
            for (const auto& a : g.audio) {
                if (!a.independent_mask) return {};
                if (a.substream_index) accounted[*a.substream_index] = true;
            }
        }
        if (!program.version || std::ranges::find(accounted, false) == accounted.end())
            return {"conflicting AC-4 I-frame flags"};
    }
    return {};
}

bool has_object_bed(const Ac4Group& group, bool full) {
    return std::ranges::any_of(group.audio, [full](const auto& a) {
        if (!a.ajoc) return a.direct_assignment.is_bed();
        return (full ? a.ajoc_upmix_assignment : a.ajoc_downmix_assignment).is_bed();
    });
}

// Part 2 Table 7 and §6.3.9.2.1. All objects in a group share these
// properties, even when one audio descriptor is their only source.
// A missing declaration leaves an explicit value from another source intact.
std::string_view merge_common(OamdGroup& group, const Ac4OamdControl& control,
                              std::optional<bool> distribution, bool continuation = false) {
    if (control.mode != Ac4OamdControl::none) {
        if (group.control.mode != Ac4OamdControl::none && group.control != control)
            return continuation ? "AC-4 A-JOC trim control changed during assembly"sv
                                : "unsupported conflicting AC-4 A-JOC trim control"sv;
        group.control = control;
    }
    if (distribution) {
        if (group.distribute_bed_channels && group.distribute_bed_channels != distribution)
            return continuation ? "AC-4 A-JOC bed distribution changed during assembly"sv
                                : "unsupported conflicting AC-4 A-JOC bed distribution"sv;
        group.distribute_bed_channels = distribution;
    }
    return {};
}

// A core-only decode skips the upmix using audio_size. Check that the
// mandatory control header and shortest remaining fields fit before
// the audio metadata. The Huffman data belongs to full decoding.
void check_ajoc_header(BitReader tail, unsigned objects) {
    std::uint64_t decorrelators, points;
    if (!tail.read(3, decorrelators) || !tail.skip(decorrelators + objects) || !tail.read(2, points))
        throw "truncated AC-4 A-JOC control header"sv;
    if (points > 2) throw "invalid AC-4 A-JOC point count"sv;
    // Data point positions and ramps, b_nodt, two DE flags, and at
    // least b_umx_timing with b_derive_timing_from_dmx.
    if (tail.remaining_bits() < points * 11 + 5) throw "truncated AC-4 A-JOC control data"sv;
}

#ifdef OOA_HAVE_AC4_AJOC
// Part 2 Tables 61, 63–66. Core uses the selected Qin order, Full
// follows the reconstruction rows (§5.7.3.6). Both OAMD portions
// put a separate LFE first (§6.2.3.4).
void append_ajoc_slots(std::vector<OamdSlot>& slots, const Ac4AjocAssignment& assignment,
                       unsigned count, bool lfe, unsigned bed, unsigned& dynamic) {
    using Kind = Ac4AjocAssignment::Kind;
    const auto end = slots.size() + count;
    if (lfe) slots.emplace_back(OamdBedSlot{0, OamdSpeaker::lfe});
    switch (assignment.kind) {
    case Kind::standard_bed: detail::append_standard_bed(slots, bed, assignment.value); break;
    case Kind::individual_bed:
        // Table 64 channel order and Table 66 indices match OamdSpeaker.
        for (unsigned i = 0; i < 16; ++i)
            if (assignment.value & (1u << i))
                slots.emplace_back(OamdBedSlot{bed, static_cast<OamdSpeaker>(i)});
        break;
    case Kind::isf: detail::append_isf(slots, assignment.value); break;
    case Kind::none: break;
    }
    while (slots.size() < end) slots.emplace_back(OamdDynamicSlot{dynamic++});
}

// Part 2 §§6.2.3.5, 6.3.6.6. Even before gain processing the number of
// main dialogue objects determines the size of a dependent frame.
unsigned dialogue_data(BitReader& bits, bool independent, unsigned objects, unsigned inputs, unsigned previous) {
    const auto read = [&](unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 A-JOC dialogue data"sv;
        return static_cast<unsigned>(value);
    };
    const bool configured = read();
    const bool keep = read();
    unsigned count = independent ? 0 : previous;
    if (configured) {
        (void)read(2); // de_max_gain
        count = 0;
        for (unsigned i = 0; i < objects; ++i) count += read();
    }
    if (independent || configured || !keep) {
        // Table 82. Each downmix coefficient is coded as
        // 0, 1111 or a five-bit word starting with 100..1110.
        for (unsigned i = 0; i < count * inputs; ++i)
            if (read() && read(3) != 7) (void)read();
    }
    return count;
}
#endif
} // namespace

AsfDecoder::Result AsfDecoder::decode(const Input& input, bool multichannel, bool seven_channel) {
    return decode_channels(input, Output::channels, multichannel, seven_channel);
}

AsfDecoder::Result AsfDecoder::decode_channels(const Input& input, Output output,
                                               bool multichannel, bool seven_channel) {
    const auto& info = input.info;
    const auto& program = input.program();
    // Table 5 also allows a v1 presentation embedded in a version-1 TOC.
    const bool grouped = program.version != 0;
    if (grouped) {
        if (auto result = check_grouped(input, allow_hfr_, false, group_); !result.error.empty()) return result;
    } else if (program.groups.size() != 1 || program.rate_factor != 1 || group_) {
        return {"unsupported AC-4 substream layout (requires one full-rate Part 1 substream)"};
    }
    if (program.md_compat == 5 || program.md_compat == 6 || (grouped && program.md_compat == 4))
        return {"reserved AC-4 channel compatibility level"};
    // Part 1 presentations create one inline audio descriptor per group.
    const auto& group = info.groups[program.groups[group_.value_or(0)]];
    substream_groups_ = substream_groups(program);
    const auto& audio = group.audio.front();
    if (!audio.channel_mode) return {"unsupported AC-4 object substream for channel output"};
    if (*audio.channel_mode > 10) return {"unsupported AC-4 immersive channel element"};
    const unsigned count = audio.channel_count;
    if (*audio.channel_mode == 2) {
        // Part 1 §4.3.3.7.1 allows a 3.0 dialogue element alongside M&E.
        if (output == Output::channels) return {"unsupported standalone AC-4 3.0 presentation"};
        const bool dialogue = program.config == 0 ? group_ == 1 : group.content_classifier == 4;
        if (!dialogue) return {"unsupported AC-4 3.0 outside a dialogue group"};
    }
    if (count > 2 && program.md_compat == 0) return {"AC-4 channel count exceeds md_compat level 0"};
    // Part 1 Table 86 limits a single main substream to 5.1 at levels
    // 2 and 3. Part 2 Table 55 allows 9 and 11 tracks without objects.
    if (count > 6 && program.md_compat < (grouped ? 2u : 4u))
        return {"AC-4 main configuration exceeds md_compat level"};
    if (count > 2 && !multichannel) return {"unsupported AC-4 multichannel output without opt-in"};
    if (count > 6 && !seven_channel) return {"unsupported AC-4 7.X output without opt-in"};
    auto result = submit(input, group, output);
    if (output == Output::channels_qmf && result.error.empty() && !assembling()) {
        // ChannelLabel order. These are fixed speaker routes, so each
        // block starts at unity. Only the presentation applies sg_gain.
        using enum OamdSpeaker;
        constexpr OamdSpeaker roles[]{left, right, centre, left_surround, right_surround, lfe,
                                      left_back, right_back, left_wide, right_wide, top_front_left, top_front_right};
        for (auto label : channel_labels(mode_)) {
            const auto index = static_cast<unsigned>(result.slots.size());
            result.slots.emplace_back(OamdBedSlot{0, roles[static_cast<unsigned>(label)]});
            result.updates.push_back({.signal_index = index, .active = true, .gain = 1, .priority = 1});
        }
    }
    return result;
}

AsfDecoder::Result AsfDecoder::decode_objects(const Input& input, bool bind_oamd, bool direct_qmf, bool bind_slots) {
    if (bind_slots && !bind_oamd) return {"unsupported AC-4 direct assignments without OAMD binding"};
#ifndef OOA_HAVE_AC4_AJOC
    if (direct_qmf) return {"unsupported AC-4 direct object QMF output"};
#endif
    const auto output = direct_qmf ? (bind_oamd ? Output::bound_qmf : Output::signals_qmf)
                                   : (bind_oamd ? Output::bound : Output::signals);
    return decode_part2(input, output, bind_slots);
}

AsfDecoder::Result AsfDecoder::decode_ajoc_core(const Input& input) {
    return decode_part2(input, Output::ajoc_core);
}

#ifdef OOA_HAVE_AC4_AJOC
// Part 2 §§6.3.2.2.2–3. The order of the presentation's references
// determines both sg_gain and output order, independently of group IDs.
AsfDecoder::Result AsfDecoder::decode_main(const Input& input, bool grouped_channels) {
    const auto& p = input.program();
    if (p.version != 1 || (p.config && p.config != 0 && p.config != 5) || p.multi_pid)
        return {"unsupported AC-4 main object presentation configuration"};
    const auto limit = allow_wide_objects_ && p.md_compat == 7 ? max_wide_fullband_objects : max_fullband_objects;
    // Every supported group delivers at least one full-band signal.
    if (p.groups.size() > limit) return {"unsupported AC-4 main object group count"};
    std::vector<Coding> coding;
    std::vector<bool> seen(input.info.substreams.size());
    bool main = !p.config || p.config == 0;
    bool has_lfe2{};
    ObjectPresentation signals;
    for (const auto index : p.groups) {
        const auto& group = input.info.groups[index];
        if (p.config == 5) {
            const auto role = group.content_classifier;
            if (!role || role == 2 || role == 3 || role == 5)
                return {"unsupported AC-4 main object group role"};
            if (role != 4) main = true;
        }
        const auto& first = group.audio.front();
        if (first.channel_mode && !grouped_channels)
            return {"unsupported AC-4 channel group without grouped main output"};
        const bool ajoc = std::ranges::any_of(group.audio, &Ac4Audio::ajoc);
        coding.push_back(first.channel_mode ? Coding::channels : ajoc ? Coding::ajoc : Coding::direct);
        for (const auto& a : group.audio) {
            if (!a.substream_index || a.hsf_substream)
                return {"unsupported AC-4 main group (requires local audio substreams)"};
            if (seen[*a.substream_index]) return {"unsupported repeated AC-4 main audio substream"};
            seen[*a.substream_index] = true;
            signals.add(a);
            // The TOC infers this mono element only from the preceding
            // direct bed mask. Each lane's table coverage is checked at binding.
            if (a.lfe && a.direct_assignment.kind == Ac4DirectAssignment::Kind::bed_continuation)
                has_lfe2 = true;
        }
    }
    if (!main || (!signals.rows && !signals.direct))
        return {"unsupported AC-4 main presentation without required object content"};
    if (!grouped_channels && !signals.rows) return {"unsupported AC-4 main presentation without A-JOC"};
    const auto lows = signals.lfe + signals.channel_lfe;
    if (lows > (allow_direct_dual_lfe_ && has_lfe2 ? 2u : 1u))
        return {"unsupported AC-4 main presentation with several LFE signals"};
    // Table 55 counts channels and direct signals against tracks,
    // separately from the A-JOC rows. Bound the final host stride too.
    const auto level = *p.md_compat;
    const auto pass_through = signals.direct + signals.channels;
    if (level < std::size(object_tracks) &&
        (signals.downmix + pass_through > object_tracks[level] || signals.rows > (level == 3 ? 17u : 15u)))
        return {"AC-4 main object presentation exceeds md_compat level"};
    if (signals.downmix > 16 || signals.rows + pass_through > limit)
        return {"unsupported AC-4 main object presentation width"};

    const auto& frame = input.info.frame;
    if (main_groups_.empty() || (!frame.sequence_counter && !assembling())) {
        // Part 1 §6.2.19. A splice can repartition the same host bus.
        // Complete the previous groups with their own gains and LFE order
        // before replacing them. Only the transmission phase carries over.
        FrameClock phase;
        if (!main_groups_.empty()) {
            const auto& previous = main_groups_.front();
            if (input.selected && previous.source_.id != p.id)
                return {"unsupported AC-4 presentation identity change"};
            if (rate_ != frame.sample_rate || transmission_index_ != frame.frame_rate_index ||
                fraction_ != p.rate_fraction)
                return {"unsupported AC-4 main programme clock change"};
            if (signals.rows + pass_through != channels_ - lfe_.count() || lows != lfe_.count())
                return {"unsupported AC-4 output layout change"};
            phase = previous.clock_;
            close_main_segment();
        }
        main_coding_ = std::move(coding);
        main_groups_ = std::vector<AsfDecoder>(p.groups.size());
        // Pseudocodes 25–26. Any direct or adaptive substream suppresses
        // pres_ch_mode_core, including after a static 5.1 substream.
        for (unsigned i = 0; i < main_groups_.size(); ++i) {
            auto& decoder = main_groups_[i];
            decoder.group_ = i;
            decoder.clock_ = phase;
            decoder.shape_ = Ac4Audio{.lfe = signals.lfe != 0, .ajoc_static_downmix = signals.fixed};
            decoder.allow_hfr_ = allow_hfr_;
            decoder.allow_direct_lfe_ = true;
            decoder.allow_direct_dual_lfe_ = allow_direct_dual_lfe_;
            decoder.allow_wide_objects_ = allow_wide_objects_;
            decoder.allow_distributed_beds_ = allow_distributed_beds_;
            decoder.oamd_ = oamd_;
            decoder.downmix_oamd_ = downmix_oamd_;
        }
    } else if (main_coding_ != coding) {
        return {"unsupported AC-4 main object group coding change"};
    }

    Result result;
    std::vector<std::vector<float>> pcm;
    unsigned bed{}, dynamic{};
    LfeOrder lfe;
    std::optional<bool> distribution;
    for (unsigned i = 0; i < main_groups_.size(); ++i) {
        auto& decoder = main_groups_[i];
        const auto kind = main_coding_[i];
        auto group = kind == Coding::channels ? decoder.decode_channels(input, Output::channels_qmf, true, true)
                   : kind == Coding::direct   ? decoder.decode_objects(input, true, true, true)
                                              : decoder.decode_part2(input, Output::ajoc_wet, true, Downmix::signalled);
        if (!group.error.empty()) return group;
        if (decoder.assembling()) continue;
        if (!i) {
            if (group.input.associated) return {"unsupported AC-4 associated audio in main object presentation"};
            result.input = std::move(group.input);
        } else {
            result.input.dialogue |= group.input.dialogue;
            result.input.emdf_payloads += group.input.emdf_payloads;
        }
        result.decorrelators = std::max(result.decorrelators, group.decorrelators);
        pcm.push_back(std::move(group.pcm));
        const auto base = static_cast<unsigned>(result.slots.size());
        for (auto& update : group.updates) {
            update.signal_index += base;
            result.updates.push_back(update);
        }
        // A channel or named direct bed LFE keeps its bed instance.
        // A dedicated object LFE consumes no instance number.
        const auto& audio = input.info.groups[p.groups[i]].audio;
        const bool bed_lfe = kind == Coding::channels || std::ranges::any_of(audio, [](const auto& a) {
            return a.lfe && a.direct_assignment.is_bed();
        });
        unsigned next = bed;
        for (auto& slot : group.slots) {
            if (auto* point = std::get_if<OamdDynamicSlot>(&slot)) point->ordinal = dynamic++;
            if (auto* speaker = std::get_if<OamdBedSlot>(&slot)) {
                // ASF channels put LFE last. Object groups put it first.
                const auto position = static_cast<unsigned>(result.slots.size());
                if (speaker->speaker == OamdSpeaker::lfe) lfe.first = position;
                if (speaker->speaker == OamdSpeaker::lfe2) lfe.second = position;
                if (speaker->speaker != OamdSpeaker::lfe || bed_lfe) {
                    speaker->instance += bed;
                    next = std::max(next, speaker->instance + 1);
                }
            }
            result.slots.push_back(slot);
        }
        // The current host block has one distribution flag.
        if (next != bed) {
            if (distribution && *distribution != group.distribute_bed_channels)
                return {.error = "unsupported differing AC-4 bed distribution across groups", .oamd_error = true};
            distribution = group.distribute_bed_channels;
            bed = next;
        }
    }
    if (assembling()) return {};
    const auto& first = main_groups_.front();
    rate_ = first.rate_;
    index_ = first.index_;
    transmission_index_ = first.transmission_index_;
    fraction_ = first.fraction_;
    lookahead_ = first.lookahead_;
    objects_ = channels_ = static_cast<unsigned>(result.slots.size());
    mode_ = lfe.second ? object_dual_lfe_first : lfe.first ? object_lfe_first : UINT32_MAX;
    lfe_ = lfe;
    lfe.reorder(result.slots);
    for (auto& u : result.updates) u.signal_index = lfe.output(u.signal_index);
    std::sort(result.updates.begin(), result.updates.end(), [](const auto& a, const auto& b) {
        return std::tie(a.sample_offset, a.signal_index) < std::tie(b.sample_offset, b.signal_index);
    });
    result.distribute_bed_channels = distribution.value_or(false);
    main_gains_.push_back(result.input.group_gains_db);
    result.pcm = join_main(pcm);
    if (result.pcm.empty()) result.pcm = take_closing();
    return result;
}

void AsfDecoder::close_main_segment() {
    try {
        while (!main_gains_.empty()) {
            std::vector<std::vector<float>> pcm;
            for (auto& group : main_groups_) pcm.push_back(group.finish());
            closing_.push_back(join_main(pcm));
        }
    } catch (const PcmOverflow& error) {
        // Earlier short segments can still be waiting for delivery.
        throw PcmOverflow{PcmOverflow::filter, static_cast<unsigned>(closing_.size()) + error.preceding};
    }
}

// §4.8.4. A group gain scales its whole output interval. Each group
// uses the same QMF lookahead, splice boundaries and output clock.
std::vector<float> AsfDecoder::join_main(std::span<std::vector<float>> groups) {
    if (groups.front().empty()) return {};
    // §6.2.2.3 omits sg_gain for a single group. Object groups already
    // deliver their separate LFE first, so their interleaving is final.
    if (groups.size() == 1) {
        main_gains_.pop_front();
        return std::move(groups.front());
    }
    const auto samples = groups.front().size() / main_groups_.front().channels();
    std::vector<float> output(samples * channels_);
    unsigned base{};
    for (unsigned i = 0; i < groups.size(); ++i) {
        const auto width = main_groups_[i].channels();
        const auto gain = std::pow(10., main_gains_.front()[i] / 20.);
        if (gain) {
            for (unsigned ch = 0; ch < width; ++ch) {
                const auto target = lfe_.output(base + ch);
                for (std::size_t n = 0; n < samples; ++n)
                    output[n * channels_ + target] = static_cast<float>(groups[i][n * width + ch] * gain);
            }
        }
        base += width;
    }
    main_gains_.pop_front();
    return output;
}

AsfDecoder::Result AsfDecoder::decode_ajoc_adaptive_core(const Input& input, bool qin_order, bool bind_slots) {
    return decode_part2(input, Output::ajoc_core, bind_slots, Downmix::adaptive, qin_order);
}

AsfDecoder::Result AsfDecoder::decode_ajoc_objects(const Input& input, bool allow_wet, bool adaptive,
                                                   bool bind_slots) {
    return decode_part2(input, allow_wet ? Output::ajoc_wet : Output::ajoc_objects, bind_slots,
                        adaptive ? Downmix::adaptive : Downmix::fixed);
}
#endif

AsfDecoder::Result AsfDecoder::decode_part2(const Input& input, Output output, bool bind_slots, Downmix downmix,
                                             bool qin_order) {
    const auto& info = input.info;
    const auto& program = input.program();
    const bool direct = output == Output::signals || output == Output::signals_qmf || binds_direct(output);
    const bool full = reconstructs(output);
    const bool binds_ajoc = downmix == Downmix::adaptive || full;
    if (auto result = check_grouped(input, allow_hfr_, direct || binds_ajoc, group_); !result.error.empty()) return result;
    const auto& group = info.groups[program.groups[group_.value_or(0)]];
    if (auto result = check_lanes(input, group, bind_slots, allow_direct_dual_lfe_, !direct); !result.error.empty())
        return result;
    substream_groups_ = substream_groups(program);
    const auto& audio = group.audio.front();
    if (direct && group.audio.size() == 1 && (audio.ajoc || audio.channel_mode || (!audio.dynamic_objects && !bind_slots)))
        return {"unsupported AC-4 object coding (requires direct dynamic objects)"};
    const auto lfe = object_lfe(group, output == Output::ajoc_core);
    if (direct && lfe.metadata.first && !allow_direct_lfe_)
        return {"unsupported AC-4 direct object LFE without opt-in"};
    // Part 2 table 55 excludes the separately coded LFE from both limits.
    if (program.md_compat == 0 || (program.md_compat >= 4 && program.md_compat < 7))
        return {"invalid AC-4 object presentation compatibility level"};
    const auto limit = allow_wide_objects_ && bind_slots ? max_wide_fullband_objects : max_fullband_objects;
    if (direct) {
        const auto fullband = total_objects(group) - lfe.metadata.count();
        if (!fullband) return {"unsupported AC-4 direct object group without full-band objects"};
        if (program.md_compat != 7 && fullband > object_tracks[*program.md_compat])
            return {"AC-4 object substreams exceed md_compat level"};
        // Level 7 has no syntax limit. Bound the output profile before
        // retaining fragments or allocating per-signal transform banks.
        if (fullband > limit) return {"unsupported AC-4 direct object count"};
    } else {
        // Table 55 applies to the entire presentation, not each element.
        // Upmix counts are extensible even when Core skips the matrix.
        ObjectPresentation signals;
        for (const auto& a : group.audio) {
            // §6.2.1.6 signals b_static_dmx separately for each A-JOC
            // substream. Only the explicitly typed profiles constrain it.
            if (!a.ajoc) {
                if (downmix != Downmix::signalled) return {"unsupported AC-4 coding (requires A-JOC substreams)"};
                if (!a.object_count) return {"unsupported AC-4 direct object count"};
                if (!group.oamd_substream)
                    return {.error = "unsupported AC-4 object binding without an OAMD substream", .oamd_error = true};
                continue; // The presentation already counts direct tracks against Table 55.
            }
            if (downmix == Downmix::fixed && !a.ajoc_static_downmix)
                return {"unsupported AC-4 coding (requires static A-JOC downmix)"};
            if (downmix == Downmix::adaptive && a.ajoc_static_downmix)
                return {"unsupported AC-4 coding (requires adaptive A-JOC downmix)"};
            if (!a.ajoc_static_downmix) {
                if (!a.ajoc_downmix_dynamic_only &&
                    (!a.ajoc_downmix_static_count || (!full && !bind_slots)))
                    return {"unsupported AC-4 A-JOC downmix assignment"};
                // Part 2 §5.7.2.1 rotates the inputs within each substream.
                if (!full && !qin_order && a.ajoc_downmix_count - a.lfe > 3)
                    return {"unsupported AC-4 adaptive Core signal order without Qin opt-in"};
            }
            if (full && ((a.ajoc_static_downmix && a.lfe && output != Output::ajoc_wet) ||
                         (!a.ajoc_dynamic_only && !bind_slots)))
                return {"unsupported AC-4 A-JOC reconstruction profile"};
            signals.add(a);
        }
        if (program.md_compat != 7) {
            if (signals.downmix > object_tracks[*program.md_compat]) return {"AC-4 A-JOC downmix exceeds md_compat level"};
            if (signals.rows > (program.md_compat == 3 ? 17u : 15u))
                return {"AC-4 A-JOC reconstructed objects exceed md_compat level"};
        }
        // Keep the adaptive Core profile's 16-track bound on total
        // analysis work, including for unrestricted level 7 Full.
        if ((full && signals.rows > limit) || signals.downmix > 16 || signals.rows + signals.lfe > UINT32_MAX)
            return {"unsupported AC-4 A-JOC reconstruction profile"};
    }
    // OAMD signals its own random-access points.
    if (binds_direct(output) && !group.oamd_substream)
        return {.error = "unsupported AC-4 object binding without an OAMD substream", .oamd_error = true};
    if (!bind_slots) return submit(input, group, output);

    std::vector<OamdSlot> slots;
    unsigned bed{}, dynamic{};
    auto lanes = std::span(group.audio);
    while (!lanes.empty()) {
        const auto& a = lanes.front();
        if (!a.ajoc) {
            // A direct bed or ISF declaration spans consecutive direct
            // elements. An A-JOC assignment starts its own static prefix.
            const auto n = std::ranges::find_if(lanes, &Ac4Audio::ajoc) - lanes.begin();
            if (const auto error = append_direct_slots(lanes.first(n), slots, bed, dynamic); !error.empty())
                return {error};
            lanes = lanes.subspan(n);
            continue;
        }
#ifdef OOA_HAVE_AC4_AJOC
        const auto& assignment = full ? a.ajoc_upmix_assignment : a.ajoc_downmix_assignment;
        const bool dynamic_only = full ? a.ajoc_dynamic_only : a.ajoc_downmix_dynamic_only;
        if (!dynamic_only && assignment.kind == Ac4AjocAssignment::Kind::none)
            return {"unsupported AC-4 A-JOC object assignment"};
        append_ajoc_slots(slots, assignment, full ? a.object_count : a.ajoc_downmix_count, a.lfe, bed, dynamic);
        if (assignment.is_bed()) ++bed;
#endif
        lanes = lanes.subspan(1);
    }
    auto result = submit(input, group, output, slots);
    if (result.error.empty() && !fragments_) {
        lfe.metadata.reorder(slots);
        result.slots = std::move(slots);
    }
    return result;
}

AsfDecoder::Result AsfDecoder::submit(const Input& input, const Ac4Group& group, Output output,
                                      const std::vector<OamdSlot>& slots) {
    const auto& info = input.info;
    const bool secondary = output != Output::channels && group_.value_or(0) != 0;
    if (!secondary) {
        if (auto result = check_independence(input); !result.error.empty()) return result;
    }
    const auto bytes = input.bytes;
    const auto& program = input.program();
    const auto& audio = group.audio.front();
    const bool binds = binds_direct(output) || reconstructs(output) || (audio.ajoc && !audio.ajoc_static_downmix);
    const bool changed_id = source_.id != program.id;
    if (input.selected && (rate_ || fragments_) && changed_id)
        return {"unsupported AC-4 presentation identity change"};

    OamdGroup common;
    if (binds && (audio.ajoc || reconstructs(output))) {
        const bool bed = has_object_bed(group, reconstructs(output));
        for (const auto& a : group.audio) {
            if (!a.ajoc_oamd_common_present) continue;
            if (bed && a.ajoc_distribute_bed && !allow_distributed_beds_)
                return {.error = "unsupported AC-4 A-JOC bed distribution", .oamd_error = true};
            if (a.ajoc_oamd_control.mode == Ac4OamdControl::unsupported)
                return {.error = "unsupported AC-4 A-JOC common OAMD extension", .oamd_error = true};
            const auto flag = bed ? std::optional{a.ajoc_distribute_bed} : std::nullopt;
            if (const auto error = merge_common(common, a.ajoc_oamd_control, flag); !error.empty())
                return {.error = error, .oamd_error = true};
        }
    }

    // Compare coded slots before moving the LFE, and only for the same
    // presentation. A TOC index can refer to another ID on the next fragment.
    if (!slots.empty() && slots != bound_slots_) {
        if (fragments_) return {audio.ajoc ? "AC-4 A-JOC assignment changed during assembly"sv
                                           : "AC-4 direct assignment changed during assembly"sv};
        if (rate_ && info.frame.sequence_counter)
            return {audio.ajoc ? "unsupported AC-4 A-JOC assignment change"sv : "unsupported AC-4 direct assignment change"sv};
        bound_slots_ = slots;
    }
    std::vector<Lane> lanes;
    lanes.reserve(group.audio.size());
    for (const auto& a : group.audio)
        lanes.push_back({a.substream_index, a.substream_version, a.ajoc_downmix_static_count,
                         a.ajoc ? std::optional{a.ajoc_static_downmix} : std::nullopt});
    const bool all_independent =
        std::all_of(group.audio.begin(), group.audio.end(), [](const auto& a) { return a.independent_mask != 0; });
    if (!fragments_) {
        // A sole presentation needs the same predictor identity as an
        // explicitly selected one. Its ID can change at an independent
        // restart, but no dependent payload can borrow the old state.
        // Each substream keeps its declared position, so a dependent one
        // must stay in the same physical slot with the same syntax.
        if (rate_ && info.frame.sequence_counter) {
            bool changed_audio = false;
            for (std::size_t k = 0; k < lanes.size(); ++k) {
                if (k < source_.audio.size() && lanes[k].static_downmix != source_.audio[k].static_downmix)
                    return {"unsupported AC-4 object substream coding change"};
                if (!group.audio[k].independent_mask &&
                    (changed_id || k >= source_.audio.size() || source_.audio[k] != lanes[k]))
                    changed_audio = true;
            }
            if (changed_audio || (program.presentation_substream && !program.independent &&
                                  (changed_id || source_.presentation != program.presentation_substream)))
                return {"unsupported AC-4 dependent substream change"};
            if (binds && (changed_id || group.oamd_substream != source_.oamd)) {
                if (group.oamd_substream && !group.oamd_independent)
                    return {.error = "unsupported AC-4 dependent OAMD change", .oamd_error = true};
                oamd_.reset_history();
            }
        }
        // b_keep refers to the previous frame of this presentation. A splice
        // or a new identity starts at 0 dB even when both have two groups.
        if (!info.frame.sequence_counter || changed_id) config_.group_gains_db.clear();
        source_ = {program.id, program.presentation_substream, group.oamd_substream, std::move(lanes)};
    }

    // Global random access covers all presentations. For an explicit
    // selection only the payloads consumed by this path must restart.
    if (!fragments_ && (!rate_ || !info.frame.sequence_counter) && !info.frame.iframe_global) {
        if (!input.selected || !all_independent || (program.presentation_substream && !program.independent))
            return {"expected an independent AC-4 start frame"};
        if (binds && group.oamd_substream && !group.oamd_independent)
            return {.error = "expected independent AC-4 OAMD start", .oamd_error = true};
    }
    const auto data = [&](std::optional<unsigned> index) {
        if (!index) return std::span<const std::uint8_t>{};
        const auto& entry = info.substreams[*index];
        return bytes.subspan(entry.byte_offset, entry.byte_count);
    };
    const auto presentation = secondary ? std::span<const std::uint8_t>{} : data(program.presentation_substream);
    const auto oamd = data(group.oamd_substream);
    if ((rate_ || fragments_) && (fraction_ != program.rate_fraction ||
                                  transmission_index_ != info.frame.frame_rate_index))
        return {"unsupported AC-4 frame rate or fraction change"};
    fraction_ = program.rate_fraction;
    transmission_index_ = info.frame.frame_rate_index;
    if (fraction_ == 1) {
        Payload payload{{}, presentation, oamd, true, 0, info.frame.sequence_counter, common};
        for (const auto& a : group.audio) {
            const auto& sub = info.substreams[*a.substream_index];
            const auto end = *sub.audio_offset + *sub.audio_bytes;
            payload.lanes.push_back({bytes.subspan(*sub.audio_offset, *sub.audio_bytes),
                                     bytes.subspan(end, sub.byte_offset + sub.byte_count - end)});
            payload.size_present = payload.size_present && sub.size_present;
        }
        return decode_audio(info.frame, program, group, output, std::move(payload), slots);
    }

    // Part 2 §5.1.3 and Table 50. The presentation belongs to the
    // first transmission. Audio and group OAMD have separate cuts.
    if (std::any_of(group.audio.begin(), group.audio.end(), [](const auto& a) { return a.hsf_substream.has_value(); }) ||
        program.multi_pid || !program.emdf_substreams.empty())
        return {"unsupported AC-4 fragmented auxiliary substreams"};
    if (!fragments_) {
        auto& first = fragments_.emplace();
        first.frame = info.frame;
        first.program = program;
        first.group = group;
        first.common = common;
        first.presentation.assign(presentation.begin(), presentation.end());
        first.audio.resize(group.audio.size());
    } else {
        const auto& first = fragments_->program;
        if (first.id != program.id || first.md_compat != program.md_compat ||
            first.presentation_substream != program.presentation_substream ||
            first.pre_virtualized != program.pre_virtualized ||
            fragments_->group.oamd_substream != group.oamd_substream ||
            fragments_->audio.size() != group.audio.size())
            return {"AC-4 presentation changed during assembly"};
        const auto error = merge_common(fragments_->common, common.control, common.distribute_bed_channels, true);
        if (!error.empty()) return {.error = error, .oamd_error = true};
    }
    auto& first = *fragments_;
    // All substreams of the group share the presentation's fraction, so
    // their units start and complete in the same transmission frames.
    std::vector<Ac4Assembled> packets;
    for (std::size_t k = 0; k < group.audio.size(); ++k) {
        auto assembled = first.audio[k].push(info, bytes, 0, group.audio[k].substream_index);
        if (!assembled.error.empty()) {
            for (auto& lane : first.audio) lane.reset();
            return {assembled.error};
        }
        if (!assembled.completed.empty()) packets.push_back(std::move(assembled.completed.front()));
    }
    if (!packets.empty() && packets.size() != group.audio.size()) {
        for (auto& lane : first.audio) lane.reset();
        return {"missing AC-4 audio fragment"};
    }
    if (info.frame.sequence_counter % fraction_ && !presentation.empty())
        return {"unsupported AC-4 presentation data in continuation"};
    first.oamd.insert(first.oamd.end(), oamd.begin(), oamd.end());
    if (packets.empty()) return {};

    Payload payload{{}, first.presentation, first.oamd, true,
                    packets.front().fragments[1].sequence, info.frame.sequence_counter, first.common};
    for (const auto& packet : packets) {
        const std::span<const std::uint8_t> body(packet.bytes);
        payload.lanes.push_back({body.subspan(packet.audio_offset, packet.audio_bytes),
                                 body.subspan(packet.audio_offset + packet.audio_bytes)});
    }
    auto result = decode_audio(first.frame, first.program, first.group, output, std::move(payload), slots);
    fragments_.reset();
    return result;
}

AsfDecoder::Result AsfDecoder::decode_audio(const Ac4Frame& transport, const Ac4Presentation& program,
                                            const Ac4Group& group, Output output, Payload data,
                                            std::span<const OamdSlot> slots) {
    // Use the codec index for ASF and QMF. SNF uses the first TOC's
    // counter, while §5.11 clocks each transmission independently.
    auto frame = transport;
    frame.frame_rate_index = FrameClock::audio_rate_index(transmission_index_, fraction_);
    frame.frame_rate_num /= fraction_;
    const auto& audio = group.audio.front();
    // The substream QMF bank places its LFE before the local rows.
    // Host order moves this signal before all the other substreams.
    std::vector<unsigned> widths;
    unsigned count{}, objects{};
    const auto* presentation = shape_ ? &*shape_ : &audio;
    for (const auto& a : group.audio) {
        // Part 2 pseudocode 26: a static 5.1 core subsumes 5.0.
        if (a.ajoc && a.lfe && !shape_) presentation = &a;
        widths.push_back(a.ajoc ? a.ajoc_downmix_count : a.channel_mode ? a.channel_count : a.object_count);
        count += widths.back();
        objects += a.object_count;
    }
    const bool adaptive_core = output == Output::ajoc_core && !audio.ajoc_static_downmix;
    const bool qmf_output = adaptive_core || reconstructs(output) ||
                            output == Output::channels_qmf || output == Output::signals_qmf || output == Output::bound_qmf;
    const bool direct = output == Output::signals || output == Output::signals_qmf || binds_direct(output);
    const auto lfe = object_lfe(group, output == Output::ajoc_core);
    const auto low = direct ? lfe.spectrum : lfe.bank;
    const auto mode = output == Output::ajoc_core && !adaptive_core ? (audio.lfe ? 4u : 3u) :
                      low.second ? object_dual_lfe_first :
                      low.first ? object_lfe_first : audio.channel_mode.value_or(UINT32_MAX);
    if (rate_ && rate_ != frame.sample_rate)
        return {"unsupported AC-4 sample rate change"};
    const auto sequence = frame.sequence_counter;
    const bool start = !rate_ || !sequence;
    // Part 1 §§4.3.3.2.2, 6.2.19. A splice starts a new coding
    // configuration. The signals delivered to the host keep their
    // width and LFE convention, including all pending pre-splice PCM.
    const auto channels = reconstructs(output) ? objects : count;
    if (rate_ && (mode != mode_ || objects != objects_ || channels != channels_ ||
                  (!start && (widths != widths_ || low != lfe_))))
        return {"unsupported AC-4 output layout change"};
    if (!start && sequence_ && sequence != sequence_ % 1020 + 1) return {"missing AC-4 transmission frame"};
    // Each substream is a separate element with its own transform tracks.
    std::vector<AsfSpectrum> spectra;
    spectra.reserve(widths.size());
    for (std::size_t k = 0; k < widths.size(); ++k) {
        spectra.push_back(decode_asf(frame, group.audio[k], data.lanes[k].audio));
        if (!spectra.back().error.empty()) return {spectra.back().error};
    }
    const auto& spectrum = spectra.front();
    const auto payload = data.lanes.front().audio;
    const auto metadata = data.lanes.front().metadata;
    const auto n = spectrum.lines[0].size();
    Result result;
    const auto interval = clock_.advance(transport, fraction_, data.second_sequence);
    if (!sequence) oamd_.reset_history();
#ifdef OOA_HAVE_AC4_AJOC
    std::vector<AjocFrame> controls;
    if (adaptive_core || reconstructs(output)) {
        if (start) ajoc_.assign(widths.size(), {downmix_oamd_, oamd_, {}});
        if (reconstructs(output)) controls.resize(widths.size());
        auto& common = data.common;
        if (group.oamd_substream) {
            const bool bed = has_object_bed(group, reconstructs(output));
            try {
                BitReader bits(data.oamd);
                const auto external = read_ajoc_group(bits, interval.samples, frame.iframe_global,
                                                      bed && !allow_distributed_beds_);
                common.timing = external.timing;
                const auto flag = bed ? external.distribute_bed_channels : std::nullopt;
                if (const auto error = merge_common(common, external.control, flag); !error.empty())
                    return {.error = error, .oamd_error = true};

                result.updates = oamd_.decode_group_objects(bits, common, group, slots);
            } catch (std::string_view error) {
                return {.error = error, .oamd_error = true};
            }
        }
        result.distribute_bed_channels = common.distribute_bed_channels.value_or(false);
        unsigned base{};
        for (std::size_t k = 0; k < widths.size(); ++k) {
            const auto& a = group.audio[k];
            if (!a.ajoc) {
                base += a.object_count;
                continue;
            }
            auto& lane = ajoc_[k];
            const bool adaptive = !a.ajoc_static_downmix;
            const auto inputs = widths[k] - a.lfe;
            const auto rows = a.object_count - a.lfe;
            const bool independent = a.independent_mask != 0;
            BitReader tail(data.lanes[k].audio);
            (void)tail.skip(spectra[k].consumed_bits);
            OamdSchedule downmix;
            std::vector<ObjectUpdate> updates;
            bool metadata_error = true;
            try {
                if (adaptive) {
                    const auto trim = reconstructs(output) ? Ac4OamdControl{} : common.control;
                    updates = lane.downmix.decode_downmix(tail, widths[k], independent, interval.samples,
                                                          frame.iframe_global, a.lfe + a.ajoc_downmix_static_count,
                                                          downmix, common.timing, trim);
                }
                metadata_error = false;
                if (reconstructs(output)) {
                    if (!start && qmf_[k].outputs() != a.object_count)
                        return {"unsupported AC-4 output layout change"};
                    if (independent) lane.matrix = {};
                    controls[k] = read_ajoc_matrix(tail, rows, lane.matrix, output == Output::ajoc_wet,
                                                   static_cast<unsigned>(n / 64), inputs);
                    result.decorrelators = std::max(result.decorrelators, controls[k].decorrelators);
                    lane.dialogue_objects = dialogue_data(tail, independent, rows, inputs, lane.dialogue_objects);
                    metadata_error = true;
                    updates = lane.upmix.decode_upmix(tail, a.object_count, independent, interval.samples,
                                                      frame.iframe_global, a.lfe + a.ajoc_upmix_static_count,
                                                      adaptive ? &downmix : nullptr, common.timing, common.control);
                } else {
                    check_ajoc_header(tail, rows);
                }
            } catch (std::string_view error) {
                return {.error = error, .oamd_error = metadata_error};
            }
            if (widths.size() == 1) result.updates = std::move(updates);
            else {
                for (auto& u : updates) u.signal_index += base;
                result.updates.insert(result.updates.end(), updates.begin(), updates.end());
            }
            base += reconstructs(output) ? a.object_count : widths[k];
        }
        if (widths.size() > 1) {
            for (auto& u : result.updates) u.signal_index = lfe.metadata.output(u.signal_index);
            std::sort(result.updates.begin(), result.updates.end(), [](const auto& a, const auto& b) {
                return std::tie(a.sample_offset, a.signal_index) < std::tie(b.sample_offset, b.signal_index);
            });
        }
    }
#endif
    try {
        if (output == Output::ajoc_core && !adaptive_core) {
            BitReader tail(payload);
            (void)tail.skip(spectrum.consumed_bits);
            check_ajoc_header(tail, audio.object_count - audio.lfe);
        }
        if (program.version == 0) {
            result.input = read_metadata(metadata, audio, group.content_classifier, static_cast<unsigned>(n),
                                         data.size_present, config_);
        } else {
            if (output != Output::channels && group_.value_or(0)) {
                result.input = read_audio_metadata(metadata, audio, group.content_classifier, static_cast<unsigned>(n),
                                                   config_);
            } else {
                result.input = read_grouped_metadata(data.presentation, metadata, program.independent, audio,
                                                     group.content_classifier, static_cast<unsigned>(n), config_,
                                                     presentation, substream_groups_);
            }
            // Every audio substream carries its own dialogue and EMDF
            // tools, clocked by its own b_audio_ndot (Part 2 §6.2.2.3).
            if (lane_configs_.size() + 1 != widths.size()) lane_configs_.assign(widths.size() - 1, {});
            for (std::size_t k = 1; k < widths.size(); ++k) {
                const auto lane = read_audio_metadata(data.lanes[k].metadata, group.audio[k], group.content_classifier,
                                                      static_cast<unsigned>(n), lane_configs_[k - 1]);
                result.input.dialogue = result.input.dialogue || lane.dialogue;
                result.input.emdf_payloads += lane.emdf_payloads;
            }
        }
    } catch (std::string_view error) {
        return {error};
    }
    if (binds_direct(output)) {
        try {
            // oamd_dyndata_multi lists the LFE at its coded position as a
            // non-dynamic object. Gain prediction follows that order, so
            // relabel only after decoding (§§6.2.8.4, 6.3.9.5).
            const auto bed = std::ranges::any_of(group.audio, [](const Ac4Audio& lane) {
                return lane.direct_assignment.is_bed();
            });
            result.updates = oamd_.decode(data.oamd, count, group.oamd_independent,
                                          interval.samples, frame.iframe_global, lfe.metadata.first, slots, bed,
                                          allow_distributed_beds_ ? &result.distribute_bed_channels : nullptr);
        } catch (std::string_view error) {
            return {.error = error, .oamd_error = true};
        }
        if (lfe.metadata.first && (*lfe.metadata.first || lfe.metadata.second)) {
            for (auto& u : result.updates) u.signal_index = lfe.metadata.output(u.signal_index);
            for (auto it = result.updates.begin(); it != result.updates.end(); it += count)
                std::sort(it, it + count,
                          [](const auto& a, const auto& b) { return a.signal_index < b.signal_index; });
        }
    }
#ifdef OOA_HAVE_AC4_AJOC
    if (qmf_output && start) {
        if (!qmf_.empty()) close_segment();
        if (direct || output == Output::channels_qmf) {
            qmf_.emplace_back(std::nullopt, false, frame.frame_rate_index, count);
        } else {
            for (const auto& a : group.audio) {
                const auto upmix = reconstructs(output) && a.ajoc ? std::optional{a.object_count - a.lfe} : std::nullopt;
                const auto inputs = a.ajoc ? a.ajoc_downmix_count : a.object_count;
                qmf_.emplace_back(upmix, a.lfe, frame.frame_rate_index, inputs - a.lfe);
            }
        }
        lookahead_ = qmf_.front().lookahead();
    }
#endif
    if (!rate_) {
        rate_ = frame.sample_rate;
        index_ = frame.frame_rate_index;
        mode_ = mode;
        objects_ = objects;
        channels_ = channels;
        if (!qmf_output && index_ != 13) {
            resampler_.emplace(index_, count);
            lookahead_ = 1;
        }
    }
    if (start) {
        // close_segment() needs every old transform to synthesize its
        // right window. Resize only after the old QMF bank has drained.
        // Full A-JOC uses one transform per downmix input.
        if (count < transforms_.size()) transforms_.erase(transforms_.begin() + count, transforms_.end());
        transforms_.reserve(count);
        while (transforms_.size() < count) transforms_.emplace_back(n);
        lfe_ = low;
        widths_ = std::move(widths);
    }

    // The right half of the previous block belongs to this output.
    // A splice starts a new overlap history, unlike a normal I-frame.
    // Interleave the substreams' signals in declaration order. Overlap
    // history follows the declared position, not the physical slot.
    std::vector<float> block(n * count), plane(count > 1 ? n : 0);
    for (unsigned ch = 0, lane = 0, local = 0; ch < count; ++ch, ++local) {
        if (local == widths_[lane]) {
            ++lane;
            local = 0;
        }
        const auto& coded = spectra[lane];
        const auto out = direct ? lfe.spectrum.output(ch) : ch;
        auto& transform = transforms_[out];
        if (!sequence) transform.reset();
        auto lines = std::span(coded.lines[local]);
        auto samples = std::span(count == 1 ? block : plane);
        for (const auto length : coded.block_lengths[local]) {
            if (!transform.process(lines.first(length), samples.first(length)))
                return {"unexpected AC-4 transform length"};
            lines = lines.subspan(length);
            samples = samples.subspan(length);
        }
        if (count > 1)
            for (std::size_t i = 0; i < n; ++i) block[i * count + out] = plane[i];
    }
    sequence_ = data.last_sequence;
#ifdef OOA_HAVE_AC4_AJOC
    if (qmf_output) {
        result.pcm = filter(block, controls, &interval);
        if (result.pcm.empty()) result.pcm = take_closing();
        return result;
    }
#endif
    result.pcm = resampler_ ? resampler_->push(block, interval, sequence == 0) : std::move(block);
    return result;
}

#ifdef OOA_HAVE_AC4_AJOC
// Each A-JOC bank owns its analysis, matrix, wet filters, synthesis
// and SRC. All use the same AU clock, including the closing overlap.
std::vector<float> AsfDecoder::filter(std::span<const float> input, std::span<AjocFrame> controls,
                                      const FrameClock::Interval* interval) {
    const auto run = [&](std::size_t k, std::span<const float> samples) {
        if (!interval) return qmf_[k].finish(samples);
        return qmf_[k].push(samples, controls.empty() ? AjocFrame{} : std::move(controls[k]), *interval);
    };
    if (qmf_.size() == 1) return run(0, input);

    const auto stride = transforms_.size();
    std::vector<float> part, output;
    unsigned first_in{}, first_out{};
    for (std::size_t k = 0; k < qmf_.size(); ++k) {
        const auto width = widths_[k];
        part.resize(input.size() / stride * width);
        for (std::size_t i = 0; i < input.size() / stride; ++i)
            std::copy_n(input.begin() + i * stride + first_in, width, part.begin() + i * width);
        const auto pcm = run(k, part);
        const auto signals = qmf_[k].outputs();
        if (!k) output.resize(pcm.size() / signals * channels_);
        for (unsigned ch = 0; ch < signals; ++ch) {
            const auto dest = lfe_.output(first_out + ch);
            for (std::size_t i = 0; i < pcm.size() / signals; ++i)
                output[i * channels_ + dest] = pcm[i * signals + ch];
        }
        first_in += width;
        first_out += signals;
    }
    return output;
}

void AsfDecoder::close_segment() {
    // Complete the final IMDCT right window once. Further QMF hops
    // see silence, with the old matrix, filter and SRC histories.
    const auto n = internal_samples(index_);
    const auto count = transforms_.size();
    std::vector<double> silence(n);
    std::vector<float> plane(n), tail(n * count);
    try {
        for (std::size_t ch = 0; ch < count; ++ch) {
            (void)transforms_[ch].process(silence, plane);
            for (unsigned i = 0; i < n; ++i) tail[i * count + ch] = plane[i];
        }
        for (auto pcm = filter(tail); !pcm.empty(); pcm = filter({}))
            closing_.push_back(std::move(pcm));
    } catch (const PcmOverflow& error) {
        // The closing transform belongs to the last input. A QMF or
        // SRC failure instead belongs to the interval being delivered.
        auto preceding = static_cast<unsigned>(closing_.size());
        if (error.origin == PcmOverflow::synthesis) preceding += qmf_.front().pending_count() - 1;
        throw PcmOverflow{PcmOverflow::filter, preceding};
    }
    qmf_.clear();
}

std::vector<float> AsfDecoder::take_closing() {
    if (closing_.empty()) return {};
    auto pcm = std::move(closing_.front());
    closing_.erase(closing_.begin());
    return pcm;
}
#endif

// Codec and width are fixed within a segment. Apply the same permutation
// as join_main so a bed in OAMD never counts as a channel-coded signal.
std::uint64_t AsfDecoder::channel_signal_mask() const noexcept {
    std::uint64_t mask{};
#ifdef OOA_HAVE_AC4_AJOC
    unsigned base{};
    for (unsigned i = 0; i < main_groups_.size(); ++i) {
        const auto width = main_groups_[i].channels();
        if (main_coding_[i] == Coding::channels)
            for (unsigned ch = 0; ch < width; ++ch)
                mask |= std::uint64_t{1} << lfe_.output(base + ch);
        base += width;
    }
#endif
    return mask;
}

std::vector<float> AsfDecoder::finish() {
#ifdef OOA_HAVE_AC4_AJOC
    if (!main_groups_.empty()) close_main_segment();
    if (!qmf_.empty()) close_segment();
    if (!closing_.empty()) return take_closing();
#endif
    return resampler_ ? resampler_->finish() : std::vector<float>{};
}

} // namespace ooa::ac4
