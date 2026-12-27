// SPDX-License-Identifier: Apache-2.0
#include "exss_mix.hpp"

#include "clock_resampler.hpp"
#include "native_auto.hpp"
#include "hd_gain.hpp"
#include "../mix_resampler.hpp"
#include "speaker_masks.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <utility>
#include <variant>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using Bytes = std::span<const std::uint8_t>;
using channel::Decoder;
using channel::Source;
using channel::make_decoder;
using channel::source;

// Table 7-10 uses increasing group bits, left then right within each pair.
// Decoded planes use the library's playback order (for example FL, FR, C).
struct Channels {
    unsigned groups{};
    std::vector<unsigned> order;

    explicit Channels(const DtsPcmResult& pcm) : order(pcm.channels) {
        std::iota(order.begin(), order.end(), 0u);
        const auto& roles = pcm.speakers;
        if (roles.empty()) return; // Table 7-11 type 000 retains signal order.
        unsigned mask{};
        for (const auto role : roles) mask |= hd_speaker(role).bit;
        groups = xll_speaker_groups(mask);
        if (!groups || std::popcount(mask) != static_cast<int>(roles.size()))
            throw "unsupported_dts_mix_speakers"sv;
        std::ranges::stable_sort(order, {}, [&](unsigned ch) { return hd_speaker(roles[ch]).group; });
    }
};

unsigned field(BitReader& reader, unsigned width) {
    std::uint64_t value{};
    if (!reader.read(width, value)) throw "short_dts_mix_field"sv;
    return static_cast<unsigned>(value);
}

// TS 102 114 C.5 and C.6. Coefficients use Q15, final gain uses Q20.
int q15(unsigned index) { return static_cast<int>(std::lround(32768 * downmix_magnitude(index))); }

int gain(BitReader& reader) {
    const auto code = field(reader, 6);
    if (code > 61) throw "invalid_dts_mix_scale"sv;
    return code ? q15(4 * (code - 1)) : 0;
}

constexpr int unity = 1 << 15;
constexpr int post_unity = 1 << 20;
struct Gains {
    std::vector<int> main, send;
    int post{post_unity};
};

unsigned configuration(const DtsHdFrame& hd, unsigned groups) {
    const auto layouts = std::span(hd.mix_groups).first(hd.mix_count);
    const auto config = std::ranges::find(layouts, groups);
    if (config == layouts.end()) throw "unsupported_dts_mix_output_layout"sv;
    return static_cast<unsigned>(config - layouts.begin());
}

std::vector<int> scales(const DtsHdMix& mix, Bytes header, unsigned index, const Channels& out) {
    BitReader bits(header);
    if (!bits.skip(mix.scale_bits[index])) throw "short_dts_mix_scales"sv;
    std::vector<int> result(out.order.size());
    if (mix.per_channel) {
        for (auto ch : out.order) result[ch] = gain(bits);
    } else std::ranges::fill(result, gain(bits));
    return result;
}

// Controls for the full decoded bed (first map for each configuration).
// Every row and column is kept in PCM order, including zero sends, so
// changing a sparse map ramps a disappearing route down to zero.
Gains read_gains(const DtsHdMix& mix, Bytes header, unsigned index, const Channels& out,
                 const std::vector<SpeakerRole>& dest, const DtsPcmResult& src) {
    if (mix.external) throw "unsupported_dts_mix_external"sv;
    Gains gains;
    gains.main = scales(mix, header, index, out);
    gains.send.resize(dest.size() * src.channels);
    if (mix.direct) {
        for (unsigned i = 0; i < src.speakers.size(); ++i) {
            const auto it = std::ranges::find(dest, src.speakers[i]);
            if (it == dest.end()) throw "unsupported_dts_mix_direct_speaker"sv;
            const auto ch = it - dest.begin();
            gains.send[i * dest.size() + ch] = mix.secondary ? unity : gains.main[ch];
        }
        if (!mix.secondary) std::ranges::fill(gains.main, unity);
        return gains;
    }
    if (!mix.post_gain || mix.post_gain > 60) throw "invalid_dts_mix_post_gain"sv;
    if (mix.post_gain != 30)
        gains.post = static_cast<int>((q15(mix.post_gain) * 5827066LL + 512) >> 10);
    BitReader maps(header);
    if (!maps.skip(mix.map_bits[index])) throw "short_dts_mix_map"sv;
    const Channels in(src);
    for (const auto i : in.order) {
        auto mask = field(maps, static_cast<unsigned>(dest.size()));
        for (auto ch : out.order) {
            if (mask & 1) gains.send[i * dest.size() + ch] = gain(maps);
            mask >>= 1;
        }
    }
    return gains;
}

// C.7. Sample zero retains the previous value. Round signed changes
// toward the higher integer on a tie, including descending envelopes.
int ramp(int from, int to, unsigned sample, unsigned count) {
    if (from == to) return to;
    return static_cast<int>(((count - sample) * std::int64_t{from} +
                             sample * std::int64_t{to} + count / 2) / count);
}

// Table 7-12 applies DRC to the two inputs before the matrix. Its
// timebase is independent of the C.7 ramps for the matrix coefficients.
struct Compression {
    std::array<double, 16> gains{1.0};
    unsigned count{1};

    double at(unsigned i, unsigned frames) const {
        return count == 1 ? gains[0] : gains[i * count / frames];
    }
};

double drc_gain(unsigned code, unsigned percent) {
    // D.4: code 127 is unity. Scale the requested change in dB.
    return std::pow(10.0, (static_cast<int>(code) - 127) * static_cast<int>(percent) / 8000.0);
}

struct DrcCurve {
    DtsDrc drc{};
    unsigned assets{}, rev2{};

    unsigned code(unsigned i, unsigned ticks) const {
        return drc.count ? drc.codes[i * drc.count / ticks] : 127;
    }

    bool matches(const DrcCurve& other) const {
        const auto ticks = std::lcm(std::max(1u, drc.count), std::max(1u, other.drc.count));
        for (unsigned i = 0; i < ticks; ++i)
            if (code(i, ticks) != other.code(i, ticks)) return false;
        return true;
    }

    Compression scale(unsigned percent, MixDrcReport& report) const {
        Compression result;
        if (!percent || !assets) return result;
        report.asset_mask |= assets;
        report.rev2_mask |= rev2;
        result.count = std::max(1u, drc.count);
        for (unsigned i = 0; i < result.count; ++i)
            result.gains[i] = drc_gain(code(i, result.count), percent);
        return result;
    }
};

struct StageLevels {
    Compression main, extra;
    double common{1.0}, secondary_scale{1.0};
};

unsigned embedded_percent(const DtsHdMix& mix, unsigned requested) {
    constexpr unsigned limits[]{0, 15, 30, 45, 60, 75, 90, 100}; // Table 7-13.
    return mix.drc_mode == 3 ? 0 : std::min(requested, limits[mix.drc_code]);
}

// Table 7-12 supplies one embedded curve per asset. Keep the original
// stage rounding while lower assets share a curve. For differing curves
// OOA distributes downstream DRC over the inputs before they are summed.
// A scalar per sample commutes with the linear routing matrix. Successive
// percentages for the same code add in dB, each capped at its own stage.
struct MixCompression {
    unsigned remaining{};
    std::optional<DrcCurve> shared;

    MixCompression(const DtsHdFrame& hd, unsigned active, unsigned requested) {
        const auto stages = active & (active - 1);
        for (const auto& asset : std::span(hd.assets).first(hd.asset_count)) {
            if ((stages & (1u << asset.index)) && asset.mix.drc_mode != 1)
                remaining += embedded_percent(asset.mix, requested);
        }
    }

    StageLevels levels(const DtsHdMix& mix, const DrcCurve& current, unsigned bit,
                       double secondary_scale, MixDrcReport& report) {
        StageLevels result{.secondary_scale = secondary_scale};
        if (!report.requested_percent) return result;
        if (mix.drc_mode == 3) {
            if (!mix.frame_drc_present) throw "unsupported_dts_mix_custom_drc_without_frame_code"sv;
            result.common = drc_gain(mix.drc_code, report.requested_percent);
            report.custom_mask |= bit;
        }
        const auto percent = embedded_percent(mix, report.requested_percent);
        const auto lower = mix.drc_mode == 1 ? 0 : percent;
        remaining -= lower;
        if (shared) {
            const bool split = remaining && !shared->matches(current);
            result.main = shared->scale(lower + (split ? remaining : 0), report);
            if (split) shared.reset();
            else {
                shared->assets |= current.assets;
                shared->rev2 |= current.rev2;
            }
        }
        const auto extra = mix.drc_mode == 0 ? 0 : percent;
        result.extra = current.scale(extra + (shared ? 0 : remaining), report);
        return result;
    }
};

void combine(DtsPcmResult& main, const DtsPcmResult& extra, const Gains& previous, const Gains& current,
             bool last, const StageLevels& level) {
    for (unsigned i = 0; i < main.frames; ++i) {
        const auto interpolate = [&](int a, int b) { return ramp(a, b, i, main.frames); };
        const auto post = last ? interpolate(previous.post, current.post) : post_unity;
        const auto base_gain = level.main.at(i, main.frames) * level.common;
        const auto extra_gain = level.extra.at(i, main.frames) * level.common * level.secondary_scale;
        for (unsigned c = 0; c < main.channels; ++c) {
            auto& value = main.pcm[i * main.channels + c];
            double sum = value * base_gain * interpolate(previous.main[c], current.main[c]);
            for (unsigned s = 0; s < extra.channels; ++s) {
                const auto at = s * main.channels + c;
                const auto weight = interpolate(previous.send[at], current.send[at]);
                sum += extra.pcm[i * extra.channels + s] * extra_gain * weight;
            }
            value = static_cast<float>(sum * post * 0x1p-35);
        }
    }
}

// Each decoder owns the inactive track's synthesis, packet and predictor
// history. Switching a track back in starts a fresh mixing interval.
struct MixTrack {
    HdLayout layout;
    bool priming{}, needs_start{};
    unsigned reentry_aus{};

    static HdLayout identity(const DtsHdFrame& hd, const DtsHdAsset& asset) {
        // Separate Core has an optional descriptor. Its own header binds
        // the clock and channel arrangement in CoreDecoder. Embedded
        // Core and LBR carry their channel count in the ExSS descriptor.
        if (!asset.component_mask || asset.component_mask == 1)
            return {hd.reference_clock, hd.duration_samples};
        return {hd.reference_clock, hd.duration_samples, asset.channels, asset.channel_mask,
                asset.sample_rate, asset.pcm_bits};
    }

    bool activate(const DtsHdFrame& hd, const DtsHdAsset& asset, bool continuous, Decoder& decoder) {
        const auto current = identity(hd, asset);
        const bool returning = std::exchange(priming, false);
        if (returning) {
            if (auto* bed = std::get_if<XllBedDecoder>(&decoder)) {
                // A complete local frame starts a new interval, even if the
                // previous segment sent a different prefix for this AU.
                if (independent_xll_start(asset)) {
                    bed->reset();
                    layout = current;
                    return true;
                }
                if (!bed->prefetched()) throw "unsupported_dts_mix_asset_history"sv;
            }
            const auto* core = std::get_if<CoreDecoder>(&decoder);
            if ((core && core->pending_core_aus()) || layout != current)
                throw "unsupported_dts_mix_asset_history"sv;
            // CoreSpan checked the layout of every fragment. Follow the
            // clock through this asset's first coding window, which can
            // close before the group's other assets. Separate Core and Express use one AU.
            reentry_aus = std::max(1u, asset.components[0].sync_distance);
        }
        if (reentry_aus) {
            if (!continuous) throw "unsupported_dts_mix_asset_history"sv;
            --reentry_aus;
        }
        layout = current;
        return returning;
    }
};

struct Voice {
    Source kind;
    Decoder decoder;
    Gains gains;
    unsigned rate{}, channels{};
    bool primary{};
    std::optional<MixTrack> track;
    // A switch can change the number of matrix inputs while earlier
    // intervals still await delivery. Drain each width in decode order.
    std::queue<std::variant<MixResampler, ClockResampler>> resamplers;
    explicit Voice(Source k) : kind(k), decoder(make_decoder(k)) {}

    void end_filter() {
        if (!resamplers.empty()) std::visit([](auto& filter) { filter.end(); }, resamplers.back());
    }

    bool missing_xll() const noexcept {
        return std::visit([](const auto& input) {
            if constexpr (requires { input.missing_xll(); }) return input.missing_xll();
            else return false;
        }, decoder);
    }
};

// A complete, independent XLL frame can start a new mix interval unless a stream-ID
// transition in the gap leaves the mute/fade state unresolved (§7.5.3.4).
struct AssetHistory {
    struct XllIdentity {
        unsigned stream, rate, channels, groups;
        bool mapped;
        explicit XllIdentity(const DtsHdAsset& asset)
            : stream(asset.xll_stream_id), rate(asset.sample_rate), channels(asset.channels),
              groups(asset.channel_mask), mapped(asset.one_to_one) {}
        bool operator==(const XllIdentity&) const = default;
    };
    bool declared{};
    std::optional<XllIdentity> xll;
    // The XLL sets can supply speaker positions omitted from the ExSS
    // descriptor. Their decoded order survives retirement of the voice.
    std::vector<SpeakerRole> roles;

    bool same_xll(const DtsHdAsset& asset) const {
        return !declared || xll == XllIdentity(asset);
    }

    void observe(const DtsHdAsset& asset, bool active) {
        if (asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::xll) &&
            (active || same_xll(asset)))
            xll.emplace(asset);
        else xll.reset();
        declared = true;
    }

    void observe_core() {
        declared = true;
        xll.reset();
    }

    bool can_start(const DtsAccessUnitResult& part, const CoreGroup& group) const {
        const auto& asset = part.asset();
        if (independent_xll_start(asset)) return same_xll(asset);
        // The first LBR frame must initialize its decoder. An init on a
        // previously interrupted ID cannot restore the lost filter state.
        if (asset.component_mask == static_cast<unsigned>(DtsHdComponentKind::lbr)) return !declared;
        return !declared && group.independent_start(part);
    }
};

// The sample operations of one supplementary stage. Controls, DRC and
// reports are resolved when the AU is decoded, in stage order. Only the
// arithmetic waits for the lookahead of a resampled voice.
struct Stage {
    unsigned voice{};
    DtsPcmResult pcm;
    Gains previous, current;
    StageLevels level;
    bool last{};
};

struct Pending {
    DtsPcmResult output; // The primary at the output rate.
    std::vector<int> prior, next;
    bool scaled{}, preroll{};
    std::vector<Stage> stages;
    MixDrcReport drc;
    MixXllReport xll;
};
} // namespace

struct ExssMixDecoder::Group {
    std::vector<Pending> intervals;
    unsigned aus{}, bytes{}, samples{}, mask{}, lookahead{};
};

struct ExssMixDecoder::State {
    unsigned mask{}, rate{}, clock{}, duration{};
    unsigned delivered_mask{}, delivered_lookahead{};
    std::map<unsigned, Voice> voices;
    std::array<AssetHistory, 32> history{}; // Four substreams of eight logical IDs.
    std::optional<Channels> outputs;
    std::vector<SpeakerRole> output_roles;
    bool failed{};
    Group held;
    std::uint64_t preroll_frames{};
    unsigned delivered{}, fallbacks{};
    CoreGroup group;
    std::optional<std::uint64_t> next_time;

    // §7.5.2. An optional decoder timestamp counts reference ticks
    // since midnight. Carry the expectation across omitted timestamps.
    bool advance_time(const DtsHdFrame& hd) {
        const bool continuous = !hd.timecode || !next_time || hd.timecode == next_time;
        if (hd.timecode) next_time = hd.timecode;
        if (next_time)
            *next_time = (*next_time + hd.duration_samples) % (86400ULL * hd.reference_clock);
        return continuous;
    }

    // Invalid or missing inactive data disqualifies just this ID. Only a
    // later attempt to select it can fail the requested presentation.
    bool prime_track(const DtsAccessUnitResult& au, Bytes bytes, unsigned id, bool first, bool continuous) try {
        auto entry = voices.find(id);
        // A new track starts on its own first declaration. A timestamp
        // break invalidates only history inherited from an earlier AU.
        if (history[id].declared && (!continuous || entry == voices.end())) return false;
        auto part = au;
        if (!ExssSelection::select_asset(part, bytes, id).empty() || part.core.termination) return false;
        const auto kind = source(part);
        const auto layout = MixTrack::identity(au.hd, part.asset());
        if (entry == voices.end()) {
            entry = voices.try_emplace(id, kind).first;
            entry->second.track = MixTrack{.layout = layout, .needs_start = !first};
        }
        auto& voice = entry->second;
        if (!voice.track || voice.kind != kind || voice.track->layout != layout) return false;
        auto& track = *voice.track;
        track.priming = true;
        if (auto* bed = std::get_if<XllBedDecoder>(&voice.decoder)) {
            if (!history[id].same_xll(part.asset())) return false;
            return bed->prefetch(part, bytes.subspan(part.exss_offset));
        }
#ifdef OOA_HAVE_DTS_LBR
        if (kind == Source::express)
            return static_cast<bool>(std::get<LbrDecoder>(voice.decoder).decode_asset(part, bytes, true));
#endif
        auto& decoder = std::get<CoreDecoder>(voice.decoder);
        if (!decoder.prime_asset(part, bytes, track.needs_start)) return false;
        if (!decoder.pending_core_aus()) track.needs_start = false;
        return true;
    } catch (std::string_view) {
        // Unsupported inactive codecs and broken fragments affect only
        // the corresponding voice. Its history is retired after delivery.
        return false;
    }

    void select(const DtsHdFrame& hd, unsigned selected) {
        if (selected >= hd.presentation_count) throw "unsupported_dts_exss_presentation"sv;
        const auto active = hd.presentations[selected].asset_masks[0];
        if (std::popcount(active) < 2 || !hd.mix_count) throw "unsupported_dts_mix_directory"sv;
        // The mask is static within an encoded stream (§7.5.2). OOA
        // joins fully declared segments at a common Core group boundary.
        if (mask && active != mask) {
            if (group.pending() || hd.inherited_static) throw "unsupported_dts_mix_asset_change"sv;
            if (clock != hd.reference_clock || duration != hd.duration_samples)
                throw "unsupported_dts_mix_clock"sv;
            // Preroll precedes all regular input. At this boundary any
            // regular intervals have either been delivered or are held.
            const bool started = delivered_mask || held.aus;
            for (auto& [id, voice] : voices) {
                if (active & (1u << id)) continue;
                if (started && (mask & (1u << id)) && voice.missing_xll()) throw "truncated_dts_xll_initial_delay"sv;
                // The old mix may still need this voice's last FIR window.
                voice.end_filter();
            }
        }
        mask = active;
        clock = hd.reference_clock;
        duration = hd.duration_samples;
    }

    // Every voice, including a replacement primary, spans one interval on
    // the original output clock. Its filter follows the voice across roles.
    unsigned align(Voice& voice, DtsPcmResult& pcm, unsigned frames, bool convert, bool waiting) {
        if (voice.rate == rate) {
            if (pcm.frames != frames) throw "unsupported_dts_mix_clock"sv;
            return 0;
        }
        if (!convert || std::uint64_t{pcm.frames} * rate != std::uint64_t{frames} * voice.rate)
            throw "unsupported_dts_mix_clock"sv;
        auto& filters = voice.resamplers;
        if (filters.empty() || voice.channels != pcm.channels) {
            voice.end_filter();
            if (MixResampler::supported(voice.rate, rate))
                filters.emplace(std::in_place_type<MixResampler>, voice.rate, rate, pcm.channels);
            // An extended LBR frame (§E.2.2.3.2) and an ordinary 32 kHz
            // family frame can both span 4096 reference ticks (128 ms).
            else if (clock == 32000 && duration == 4096)
                filters.emplace(ClockResampler::extended(voice.rate, rate, pcm.channels));
            else throw "unsupported_dts_mix_clock"sv;
        }
        // Layout-only XLL preroll advances the input clock in silence.
        auto input = std::move(pcm.pcm);
        if (waiting) input.resize(pcm.frames * pcm.channels);
        pcm.sample_rate = rate;
        pcm.frames = frames;
        return std::visit([&](auto& filter) {
            filter.push(input);
            return filter.output_lookahead();
        }, filters.back());
    }

    // Decode every active asset of one AU and resolve its controls. The
    // returned PCM is an error when an asset could not be decoded.
    DtsPcmResult prepare(const DtsAccessUnitResult& au, Bytes bytes, bool preroll, bool convert,
                         unsigned percent, Group& batch) {
        const auto& hd = au.hd;
        const auto active = mask;
        const bool first = !outputs;
        const bool continuous = advance_time(hd);
        auto& result = batch.intervals.emplace_back();
        auto& output = result.output;
        auto& xll = result.xll;
        result.preroll = preroll;
        result.drc = {percent};
        auto& drc_report = result.drc;
        MixCompression drc(hd, active, percent);
        double secondary_scale = 1.0;
        const auto header = bytes.subspan(au.exss_offset, hd.header_bytes);
        unsigned config{}, secondary{};
        for (auto pending = active; pending; pending &= pending - 1) {
            const bool primary = pending == active;
            const auto id = static_cast<unsigned>(std::countr_zero(pending));
            auto part = au;
            if (const auto error = ExssSelection::select_asset(part, bytes, id); !error.empty()) throw error;
            const auto& asset = part.asset();
            const auto& mix = asset.mix;
            if (mix.secondary && ++secondary > 1) throw "unsupported_dts_mix_multiple_secondary"sv;
            const auto kind = source(part);
            auto [entry, inserted] = voices.try_emplace(id, kind);
            if (inserted && !first && !history[id].can_start(part, group))
                throw "unsupported_dts_mix_asset_history"sv;
            auto& voice = entry->second;
            if (voice.kind != kind) throw "unsupported_dts_mix_codec_change"sv;
            if (!voice.track) voice.track.emplace();
            const auto* bed = std::get_if<XllBedDecoder>(&voice.decoder);
            if (bed && voice.track->priming && !history[id].same_xll(asset))
                throw "unsupported_dts_mix_asset_history"sv;
            const bool returning = voice.track->activate(hd, asset, continuous, voice.decoder);
            const auto prior_groups = bed && returning ? bed->layout().groups : 0;
            // A retained voice keeps its synthesis history when the lowest
            // active ID changes. A send matrix and a bed scale have different
            // domains, so crossing between them needs fresh controls.
            const bool new_role = inserted || returning || voice.primary != primary;
            if (!inserted && new_role) {
                if (!returning && !mix.direct && !mix.matrix) throw "unsupported_dts_mix_missing_controls"sv;
                voice.gains = {};
            }
            voice.primary = primary;
            auto pcm = std::visit([&](auto& decoder) {
                if constexpr (std::is_same_v<std::decay_t<decltype(decoder)>, CoreDecoder>)
                    return decoder.decode_asset(part, bytes, preroll, &group);
                else return decoder.decode_asset(part, bytes, preroll);
            }, voice.decoder);
            // Each XLL asset has its own receive buffer and due time. A
            // preloaded AU still defines the next matrix and scale ramp.
            const auto bit = 1u << id;
            if (kind == Source::ma || kind == Source::xll || kind == Source::matrix_xll) xll.asset_mask |= bit;
            const auto* core = std::get_if<CoreDecoder>(&voice.decoder);
            const HdLayout* waiting_layout{};
            if (bed) {
                if (prior_groups && prior_groups != bed->layout().groups) throw "unsupported_dts_mix_layout_change"sv;
                if (bed->muted()) {
                    xll.muted_mask |= bit;
                    if (preroll && pcm.error.empty()) waiting_layout = &bed->layout();
                }
                if (bed->fade_in()) xll.fade_in_mask |= bit;
            } else if (pcm.compatibility_fallback) {
                xll.core_mask |= bit;
                if (xll_requires_preroll(part)) {
                    if (!preroll) throw "unsupported_dts_mix_xll_requires_preroll"sv;
                    waiting_layout = &core->xll_layout();
                }
            }
            if (waiting_layout) pcm = xll_interval(*waiting_layout, kind == Source::matrix_xll);
            if (!pcm) return pcm;
            auto& roles = history[id].roles;
            if (roles.empty()) roles = pcm.speakers;
            // §7.5.3.4. A standalone XLL stream is silent on its transition
            // interval. Only an explicit matrix can bind a new row count.
            const bool resize = voice.channels && voice.channels != pcm.channels;
            const bool new_matrix = bed && bed->switched() && kind == Source::matrix_xll && mix.matrix;
            if (pcm.speakers != roles || (resize && !new_matrix))
                throw "unsupported_dts_mix_layout_change"sv;
            if (!voice.rate) voice.rate = pcm.sample_rate;
            if (voice.rate != pcm.sample_rate) throw "unsupported_dts_mix_clock"sv;
            if (!rate) rate = pcm.sample_rate; // First primary, including preroll.
            const auto frames = primary ? exss_samples(duration, clock, rate).value_or(0) : output.frames;
            batch.lookahead = std::max(batch.lookahead, align(voice, pcm, frames, convert, waiting_layout != nullptr));
            voice.channels = pcm.channels;
            // Asset metadata describes the decoded presentation. Only use
            // Core coefficients when the asset has no DRC of its own.
            auto codes = asset.drc;
            if (core) {
                if (!codes.revision && !codes.count) codes = core->drc();
                // The ES downmix scale follows the audible Core, including
                // recovery AUs of a mixed MA asset. Its XLL bed has its own level.
                if (primary && pcm.profile == DtsPcmProfile::core) {
                    if (const auto index = core->es_downmix_index())
                        secondary_scale = q15(*index) * 0x1p-15;
                }
            }
            const DrcCurve curve{codes, codes.count ? bit : 0, codes.revision == 1 ? bit : 0};
            if (primary) {
                drc.shared = curve;
                if (mix.secondary || mix.matrix || channel::requires_matrix(kind))
                    throw "unsupported_dts_mix_primary_control"sv;
                output = std::move(pcm);
                if (first) {
                    outputs.emplace(output);
                    output_roles = output.speakers;
                } else if (new_role && output.speakers != output_roles) {
                    throw "unsupported_dts_mix_layout_change"sv;
                }
                config = configuration(hd, outputs->groups);
                auto& prev = voice.gains.main;
                if (mix.direct || !prev.empty()) {
                    // A control arriving after unscaled AUs starts at unity.
                    if (prev.empty() && !new_role) prev.assign(output.channels, unity);
                    auto update = mix.direct ? scales(mix, header, config, *outputs) : std::vector<int>{};
                    const auto& next = mix.direct ? update : prev;
                    result.prior = new_role ? next : prev;
                    result.next = next;
                    result.scaled = true;
                    if (mix.direct) prev = std::move(update);
                }
                continue;
            }
            // The previous matrix follows the logical asset. DRC uses
            // the current descriptor's explicit or default controls.
            const bool update = mix.direct || mix.matrix;
            auto next = update ? read_gains(mix, header, config, *outputs, output_roles, pcm) : Gains{};
            const auto& current = update ? next : voice.gains;
            if (current.main.empty()) throw "unsupported_dts_mix_missing_controls"sv;
            auto& step = result.stages.emplace_back();
            step.voice = id;
            step.last = std::has_single_bit(pending);
            if (!preroll) {
                step.level = drc.levels(mix, curve, bit, secondary_scale, drc_report);
                step.previous = voice.gains.main.empty() ? current : voice.gains;
                // Keep the main and post ramps across the mute. The new
                // input rows have no correspondence to the old sends.
                if (resize) step.previous.send = current.send;
                step.current = current;
            }
            step.pcm = std::move(pcm);
            if (update) voice.gains = std::move(next);
        }
        // The preceding Core can be an implicit ID 0 in another programme.
        // Absence of its descriptor does not make a later ID 0 a new voice.
        bool implicit_core = au.has_core() && au.exss_offset;
        unsigned retained = active;
        for (const auto& asset : std::span(hd.assets).first(hd.asset_count)) {
            if (!asset.index) implicit_core = false;
            const auto bit = 1u << asset.index;
            if (!(active & bit) && prime_track(au, bytes, asset.index, first, continuous)) retained |= bit;
            history[asset.index].observe(asset, active & bit);
        }
        if (implicit_core) {
            if (!(active & 1) && prime_track(au, bytes, 0, first, continuous)) retained |= 1;
            history[0].observe_core();
        }
        // The prior group's FIR may still need to drain this voice. Drop
        // continuity now, and erase the voice only after delivery.
        for (auto& [id, voice] : voices)
            if (!(retained & (1u << id))) voice.track.reset();
        output.profile = DtsPcmProfile::exss_mix;
        output.xll_muted = output.xll_fade_in = false; // Report whole-mix flags at delivery.
        output.compatibility_fallback = xll.core_mask != 0;
        return {.profile = DtsPcmProfile::exss_mix};
    }

    // Apply the primary scale and add each stage at the output rate. A
    // resampled voice is read even in preroll to keep its position.
    DtsPcmResult mix(Pending& pending, unsigned primary) {
        const auto receive = [&](unsigned id, DtsPcmResult& pcm) {
            auto& filters = voices.at(id).resamplers;
            if (filters.empty()) return;
            const bool drained = std::visit([&](auto& filter) {
                pcm.pcm = filter.read(pcm.frames);
                return filter.ended() && !filter.available();
            }, filters.front());
            if (drained) filters.pop();
            // FIR support straddles AU boundaries. Preserve an explicit XLL
            // mute even when the neighbouring intervals are audible.
            if (pending.xll.muted_mask & (1u << id)) std::ranges::fill(pcm.pcm, 0.0f);
        };
        auto& output = pending.output;
        receive(primary, output);
        if (pending.scaled && !pending.preroll) {
            for (unsigned i = 0; i < output.frames; ++i)
                for (unsigned c = 0; c < output.channels; ++c)
                    output.pcm[i * output.channels + c] *=
                        ramp(pending.prior[c], pending.next[c], i, output.frames) * 0x1p-15f;
        }
        for (auto& step : pending.stages) {
            receive(step.voice, step.pcm);
            if (!pending.preroll) combine(output, step.pcm, step.previous, step.current, step.last, step.level);
        }
        return std::move(output);
    }
};

ExssMixDecoder::ExssMixDecoder(unsigned presentation, unsigned drc_percent, bool resample)
    : selection_{presentation}, report_{drc_percent}, resample_(resample) {}
ExssMixDecoder::~ExssMixDecoder() = default;
ExssMixDecoder::ExssMixDecoder(const ExssMixDecoder& other)
    : selection_(other.selection_), report_(other.report_), xll_(other.xll_),
      all_muted_(other.all_muted_), all_faded_(other.all_faded_),
      resample_(other.resample_), state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr) {}

void ExssMixDecoder::reset() noexcept {
    state_.reset();
    selection_ = {selection_.presentation};
    clear_reports();
}

void ExssMixDecoder::clear_reports() noexcept {
    report_ = {report_.requested_percent};
    xll_ = {};
    all_muted_ = all_faded_ = false;
    if (state_) state_->delivered = state_->fallbacks = 0;
}

unsigned ExssMixDecoder::asset_mask() const noexcept { return state_ ? state_->delivered_mask : 0; }

unsigned ExssMixDecoder::pending_core_aus(bool include_preroll) const noexcept {
    return state_ ? state_->group.pending(include_preroll) : 0;
}
unsigned ExssMixDecoder::exss_core_aus() const noexcept { return state_ ? state_->delivered : 0; }

unsigned ExssMixDecoder::grouped_fallback_aus() const noexcept {
    return state_ ? state_->fallbacks : 0;
}

bool ExssMixDecoder::missing_xll() const noexcept {
    if (!state_) return false;
    return std::ranges::any_of(state_->voices, [this](const auto& entry) {
        return (state_->mask & (1u << entry.first)) && entry.second.missing_xll();
    });
}

DtsPcmResult ExssMixDecoder::deliver(Group& ready) {
    DtsPcmResult output;
    const unsigned primary = std::countr_zero(ready.mask);
    for (auto& interval : ready.intervals) {
        auto pcm = state_->mix(interval, primary);
        if (interval.preroll) continue;
        if (!output) output = std::move(pcm);
        else CoreGroup::append(output, pcm);
    }
    if (!output) return {};

    // Publish only the delivered intervals. The incoming group may have
    // a different size, DRC curve or XLL recovery state.
    selection_.asset_id = primary;
    state_->delivered_mask = ready.mask;
    state_->delivered_lookahead = ready.lookahead;
    if (ready.intervals.size() > 1) state_->delivered = ready.aus;
    all_muted_ = all_faded_ = true;
    for (const auto& interval : ready.intervals) {
        if (interval.preroll) continue;
        const auto& drc = interval.drc;
        const auto& xll = interval.xll;
        report_.asset_mask |= drc.asset_mask;
        report_.rev2_mask |= drc.rev2_mask;
        report_.custom_mask |= drc.custom_mask;
        xll_.asset_mask |= xll.asset_mask;
        xll_.core_mask |= xll.core_mask;
        xll_.muted_mask |= xll.muted_mask;
        xll_.fade_in_mask |= xll.fade_in_mask;
        state_->fallbacks += xll.core_mask != 0;
        // Whole-frame mute and fade require every interval of every voice.
        all_muted_ &= xll.muted_mask == ready.mask;
        all_faded_ &= xll.fade_in_mask == ready.mask;
    }
    return output;
}

DtsPcmResult ExssMixDecoder::decode(Bytes bytes, bool preroll) try {
    clear_reports();
    if (!state_) state_ = std::make_unique<State>();
    if (state_->failed) return {.error = "DTS mix decoder requires reset", .failure = DtsDecodeFailure::backend};
    state_->failed = true;
    auto unit = selection_.read(bytes);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != bytes.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = DtsDecodeFailure::framing, .error_offset = unit.byte_offset};
    state_->select(unit.hd, *selection_.presentation);
    auto& state = *state_;
    Group next{.mask = state.mask};
    auto result = state.group.replay(unit, bytes, state.mask, preroll,
        [&](auto& part, Bytes packet, bool prime, DtsPcmResult& status) {
            status = state.prepare(part, packet, prime, resample_, report_.requested_percent, next);
            if (!status) return false;
            const auto& interval = next.intervals.back();
            if (prime) state.preroll_frames += interval.output.frames;
            else {
                ++next.aus;
                next.bytes += static_cast<unsigned>(packet.size());
                next.samples += interval.output.frames;
            }
            return true;
        });
    if (!state.group.pending()) {
        if (!result) return result;
        // Once conversion begins, keep one group in flight even when
        // returning to native rate. Each push delivers at most one group.
        if (next.lookahead || holding()) std::swap(next, state.held);
        result = deliver(next);
        std::erase_if(state.voices, [&](const auto& entry) {
            return !(state.mask & (1u << entry.first)) && !entry.second.track;
        });
    }
    state.failed = false;
    return result;
} catch (std::string_view error) {
    return packet_failure(error);
}

DtsPcmResult ExssMixDecoder::finish() try {
    clear_reports();
    if (!state_ || state_->failed) return {};
    auto& state = *state_;
    if (state.group.pending()) {
        state.failed = true;
        return packet_failure("truncated_dts_exss_core");
    }
    if (!holding()) return {};
    state.failed = true;
    for (auto& [id, voice] : state.voices) voice.end_filter();
    auto ready = std::exchange(state.held, {});
    auto pcm = deliver(ready);
    state.failed = false;
    return pcm;
} catch (std::string_view error) {
    return packet_failure(error);
}

bool ExssMixDecoder::holding() const noexcept { return state_ && !state_->held.intervals.empty(); }

unsigned ExssMixDecoder::held_aus() const noexcept { return state_ ? state_->held.aus : 0; }

unsigned ExssMixDecoder::held_bytes() const noexcept { return state_ ? state_->held.bytes : 0; }

unsigned ExssMixDecoder::held_samples() const noexcept { return state_ ? state_->held.samples : 0; }

std::uint64_t ExssMixDecoder::preroll_frames() const noexcept { return state_ ? state_->preroll_frames : 0; }

unsigned ExssMixDecoder::lookahead_samples() const noexcept {
    return state_ ? state_->delivered_lookahead : 0;
}

} // namespace ooa::dts
