// SPDX-License-Identifier: Apache-2.0
#include "exss_mix.hpp"

#include "native_auto.hpp"
#include "hd_gain.hpp"
#include "../mix_resampler.hpp"
#include "speaker_masks.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
#include <optional>
#include <queue>
#include <utility>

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

struct Voice {
    Source kind;
    Decoder decoder;
    std::vector<SpeakerRole> roles;
    Gains gains;
    unsigned rate{}, channels{};
    // A switch can change the number of matrix inputs while earlier
    // intervals still await delivery. Drain each width in decode order.
    std::queue<MixResampler> resamplers;
    explicit Voice(Source k) : kind(k), decoder(make_decoder(k)) {}
};

// The sample operations of one supplementary stage. Controls, DRC and
// reports are resolved when the AU is decoded, in stage order. Only the
// arithmetic waits for the lookahead of a resampled voice.
struct Stage {
    unsigned voice{};
    DtsPcmResult pcm; // Empty when the voice is resampled.
    Gains previous, current;
    StageLevels level;
    bool last{}, muted{};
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
    unsigned aus{}, bytes{}, samples{};
};

struct ExssMixDecoder::State {
    unsigned mask{}, rate{}, lookahead{};
    std::vector<Voice> voices;
    std::optional<Channels> outputs;
    bool failed{};
    Group held;
    std::uint64_t preroll_frames{};
    unsigned delivered{}, fallbacks{};
    CoreGroup group;

    void select(const DtsHdFrame& hd, unsigned selected) {
        if (selected >= hd.presentation_count) throw "unsupported_dts_exss_presentation"sv;
        const auto active = hd.presentations[selected].asset_masks[0];
        if (std::popcount(active) < 2 || !hd.mix_count) throw "unsupported_dts_mix_directory"sv;
        if (mask && active != mask) throw "unsupported_dts_mix_asset_change"sv;
        if (!mask) {
            mask = active;
            voices.reserve(std::popcount(active));
        }
    }

    // Every voice covers the same interval. Report the longest FIR support
    // on the primary clock, independent of descriptor order.
    void check_clock(Voice& voice, const DtsPcmResult& pcm, const DtsPcmResult& primary, bool convert) {
        if (!voice.rate) voice.rate = pcm.sample_rate;
        if (pcm.sample_rate != voice.rate) throw "unsupported_dts_mix_clock"sv;
        if (voice.rate == rate) {
            if (pcm.frames != primary.frames) throw "unsupported_dts_mix_clock"sv;
            return;
        }
        if (!convert || std::uint64_t{pcm.frames} * rate != std::uint64_t{primary.frames} * voice.rate)
            throw "unsupported_dts_mix_clock"sv;
        auto& filters = voice.resamplers;
        if (filters.empty() || filters.back().channels() != pcm.channels) {
            if (!filters.empty()) filters.back().end();
            const auto& filter = filters.emplace(voice.rate, rate, pcm.channels);
            lookahead = std::max(lookahead, filter.output_lookahead());
        }
    }

    // Decode every active asset of one AU and resolve its controls. The
    // returned PCM is an error when an asset could not be decoded.
    DtsPcmResult prepare(const DtsAccessUnitResult& au, Bytes bytes, bool preroll, bool convert,
                         unsigned percent, Pending& result) {
        const auto& hd = au.hd;
        const auto active = mask;
        auto& output = result.output;
        auto& xll = result.xll;
        result.preroll = preroll;
        result.drc = {percent};
        auto& drc_report = result.drc;
        MixCompression drc(hd, active, percent);
        double secondary_scale = 1.0;
        const auto header = bytes.subspan(au.exss_offset, hd.header_bytes);
        unsigned stage{}, config{}, secondary{};
        for (auto pending = active; pending; pending &= pending - 1, ++stage) {
            const auto id = std::countr_zero(pending);
            auto part = au;
            if (const auto error = ExssSelection::select_asset(part, bytes, id); !error.empty()) throw error;
            const auto& asset = part.asset();
            const auto& mix = asset.mix;
            if (mix.secondary && ++secondary > 1) throw "unsupported_dts_mix_multiple_secondary"sv;
            const auto kind = source(part);
            if (stage == voices.size()) voices.emplace_back(kind);
            auto& voice = voices[stage];
            if (voice.kind != kind) throw "unsupported_dts_mix_codec_change"sv;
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
            const auto* bed = std::get_if<XllBedDecoder>(&voice.decoder);
            if (bed) {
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
            if (!voice.channels) voice.roles = pcm.speakers;
            // §7.5.3.4. A standalone XLL stream is silent on its transition
            // interval. Only an explicit matrix can bind a new row count.
            const bool resize = voice.channels && voice.channels != pcm.channels;
            const bool new_matrix = bed && bed->switched() && kind == Source::matrix_xll && mix.matrix;
            if (pcm.speakers != voice.roles || (resize && !new_matrix))
                throw "unsupported_dts_mix_layout_change"sv;
            voice.channels = pcm.channels;
            if (!stage) {
                if (!rate) rate = pcm.sample_rate;
                if (pcm.sample_rate != rate) throw "unsupported_dts_mix_clock"sv;
            } else check_clock(voice, pcm, output, convert);
            // Asset metadata describes the decoded presentation. Only use
            // Core coefficients when the asset has no DRC of its own.
            auto codes = asset.drc;
            if (core) {
                if (!codes.revision && !codes.count) codes = core->drc();
                // The ES downmix scale follows the audible Core, including
                // recovery AUs of a mixed MA asset. Its XLL bed has its own level.
                if (!stage && pcm.profile == DtsPcmProfile::core) {
                    if (const auto index = core->es_downmix_index())
                        secondary_scale = q15(*index) * 0x1p-15;
                }
            }
            const DrcCurve curve{codes, codes.count ? bit : 0, codes.revision == 1 ? bit : 0};
            if (!stage) {
                drc.shared = curve;
                if (mix.secondary || mix.matrix || channel::requires_matrix(kind))
                    throw "unsupported_dts_mix_primary_control"sv;
                output = std::move(pcm);
                const bool first = !outputs;
                if (first) outputs.emplace(output);
                config = configuration(hd, outputs->groups);
                auto& prev = voice.gains.main;
                if (mix.direct || !prev.empty()) {
                    // A control arriving after unscaled AUs starts at unity.
                    if (prev.empty() && !first) prev.assign(output.channels, unity);
                    auto update = mix.direct ? scales(mix, header, config, *outputs) : std::vector<int>{};
                    const auto& next = mix.direct ? update : prev;
                    result.prior = first ? next : prev;
                    result.next = next;
                    result.scaled = true;
                    if (mix.direct) prev = std::move(update);
                }
                continue;
            }
            // The previous matrix follows the logical asset. DRC uses
            // the current descriptor's explicit or default controls.
            const bool update = mix.direct || mix.matrix;
            auto next = update ? read_gains(mix, header, config, *outputs, output.speakers, pcm) : Gains{};
            const auto& current = update ? next : voice.gains;
            if (current.main.empty()) throw "unsupported_dts_mix_missing_controls"sv;
            auto& step = result.stages.emplace_back();
            step.voice = stage;
            step.last = std::has_single_bit(pending);
            if (!preroll) {
                step.level = drc.levels(mix, curve, bit, secondary_scale, drc_report);
                step.previous = voice.gains.main.empty() ? current : voice.gains;
                // Keep the main and post ramps across the mute. The new
                // input rows have no correspondence to the old sends.
                if (resize) step.previous.send = current.send;
                step.current = current;
            }
            if (!voice.resamplers.empty()) {
                // A layout-only XLL preroll still spans a full interval on
                // this voice's input clock. Its FIR history starts silent.
                if (waiting_layout) pcm.pcm.resize(pcm.frames * pcm.channels);
                voice.resamplers.back().push(pcm.pcm);
                step.muted = xll.muted_mask & bit;
            } else step.pcm = std::move(pcm);
            if (update) voice.gains = std::move(next);
        }
        output.profile = DtsPcmProfile::exss_mix;
        output.compatibility_fallback = xll.core_mask != 0;
        return {.profile = DtsPcmProfile::exss_mix};
    }

    // Apply the primary scale and add each stage at the output rate. A
    // resampled voice is read even in preroll to keep its position.
    DtsPcmResult mix(Pending& pending) {
        auto& output = pending.output;
        if (pending.scaled && !pending.preroll) {
            for (unsigned i = 0; i < output.frames; ++i)
                for (unsigned c = 0; c < output.channels; ++c)
                    output.pcm[i * output.channels + c] *=
                        ramp(pending.prior[c], pending.next[c], i, output.frames) * 0x1p-15f;
        }
        for (auto& step : pending.stages) {
            auto& filters = voices[step.voice].resamplers;
            if (!filters.empty()) {
                auto& filter = filters.front();
                step.pcm.channels = filter.channels();
                step.pcm.pcm = filter.read(output.frames);
                if (filter.ended() && !filter.available()) filters.pop();
                // FIR support straddles AU boundaries. Keep an explicit XLL
                // mute silent while applying the stage's main and post gains.
                if (step.muted) std::ranges::fill(step.pcm.pcm, 0.0f);
            }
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

unsigned ExssMixDecoder::asset_mask() const noexcept { return state_ ? state_->mask : 0; }

unsigned ExssMixDecoder::pending_core_aus(bool include_preroll) const noexcept {
    return state_ ? state_->group.pending(include_preroll) : 0;
}
unsigned ExssMixDecoder::exss_core_aus() const noexcept { return state_ ? state_->delivered : 0; }

unsigned ExssMixDecoder::grouped_fallback_aus() const noexcept {
    return state_ ? state_->fallbacks : 0;
}

bool ExssMixDecoder::missing_xll() const noexcept {
    if (!state_) return false;
    return std::ranges::any_of(state_->voices, [](const Voice& voice) {
        return std::visit([](const auto& decoder) {
            if constexpr (requires { decoder.missing_xll(); }) return decoder.missing_xll();
            else return false;
        }, voice.decoder);
    });
}

DtsPcmResult ExssMixDecoder::deliver(Group& ready) {
    DtsPcmResult output;
    for (auto& interval : ready.intervals) {
        auto pcm = state_->mix(interval);
        if (interval.preroll) continue;
        if (!output) output = std::move(pcm);
        else CoreGroup::append(output, pcm);
    }
    if (!output) return {};

    // Publish only the delivered intervals. The incoming group may have
    // a different size, DRC curve or XLL recovery state.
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
        all_muted_ &= xll.muted_mask == state_->mask;
        all_faded_ &= xll.fade_in_mask == state_->mask;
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
    Group next;
    auto result = state.group.replay(unit, bytes, state.mask, preroll,
        [&](auto& part, Bytes packet, bool prime, DtsPcmResult& status) {
            auto& interval = next.intervals.emplace_back();
            status = state.prepare(part, packet, prime, resample_, report_.requested_percent, interval);
            if (!status) return false;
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
        // All voices have advanced by a complete group. A resampled
        // voice now has the future samples needed by the preceding one.
        if (state.lookahead) std::swap(next, state.held);
        result = deliver(next);
    }
    selection_.asset_id = std::countr_zero(state.mask);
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
    for (auto& voice : state.voices)
        if (!voice.resamplers.empty()) voice.resamplers.back().end();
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

bool ExssMixDecoder::resampling() const noexcept { return lookahead_samples() != 0; }

unsigned ExssMixDecoder::lookahead_samples() const noexcept {
    return state_ ? state_->lookahead : 0;
}

} // namespace ooa::dts
