// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/dts_uhd_xll.hpp>

#include "uhd_fields.hpp"
#include "uhd_layout.hpp"
#include "uhd_rem_mix.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <numbers>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace ooa {

namespace {
// TS 103 491 §7.8.3. Each participating presentation has its own
// reference. A dependent presentation can use the implicit studio.
PointScreen reference_screen(const DtsUhdObjectFrame& frame, unsigned presentation) {
    const auto it = std::ranges::find(frame.studios, presentation, &DtsUhdStudio::presentation_index);
    const auto studio = it == frame.studios.end() ? DtsUhdStudio{} : *it;
    constexpr double aspects[]{1.85, 2.39, 1.78, 1.90}; // Table 7-17, reserved codes rejected by the parser.
    return {double(studio.horizontal_angle_deg), aspects[studio.aspect_ratio]};
}

// TS 103 491 §7.5.1. A missing entry inherits the next larger one.
// The bitstream orders the four layout classes from largest to smallest.
std::vector<OutputGain> presentation_gains(const DtsUhdScaleCodes& codes, DtsUhdScale scale) {
    const double origin = scale == DtsUhdScale::table_25 ? -25.0 : -19.0;
    std::vector<OutputGain> gains{{2, 1}, {5, 1}, {7, 1}, {11, 1}};
    double gain = 1;
    for (std::size_t i = 0; i < codes.size(); ++i) {
        if (codes[i]) gain = std::pow(10.0, (origin + *codes[i]) / 20.0);
        gains[codes.size() - 1 - i].gain = gain;
    }
    return gains;
}

// §7.8.11.12 constrains the centroid. OOA applies a common rotation
// to the occupied directions at each tick, preserving their separation.
struct Rotation {
    double cx, sx, cy, sy, cp, sp;

    CartesianPosition apply(CartesianPosition v) const {
        const double right = cx * v.x + sx * v.y;
        const double front = cx * v.y - sx * v.x;
        const double pitched = cp * front - sp * v.z;
        return {cy * right - sy * pitched, sy * right + cy * pitched, sp * front + cp * v.z};
    }
};

CartesianPosition direction(const DtsUhdPoint& point) {
    // TS 103 584 §§5.2.1, 5.2.4: azimuth increases to the right.
    return *to_cartesian({-point.azimuth_degrees, point.elevation_degrees, 1.0});
}

Rotation rotation(std::span<const DtsUhdSource> sources, unsigned tick, const DtsUhdAdjustment& a) {
    constexpr double rad = std::numbers::pi / 180.0;
    double axis = 0;
    double pitch = a.elevation_delta * rad;
    if (pitch != 0) {
        CartesianPosition sum;
        const DtsUhdPoint* first = nullptr;
        for (const auto& source : sources) {
            const auto& point = source.points[tick];
            if (!point.active) continue;
            if (!first) first = &point;
            const auto v = direction(point);
            sum.x += v.x;
            sum.y += v.y;
            sum.z += v.z;
        }
        // Poles and cancelling horizontal projections use the first
        // occupied slot's authored azimuth as a stable pitch reference.
        const auto horizontal = std::hypot(sum.x, sum.y);
        if (horizontal > 1e-12) axis = std::atan2(-sum.x, sum.y);
        else if (first) axis = -first->azimuth_degrees * rad;
        // Crossing a pole would introduce an unrequested 180° azimuth shift.
        const double elevation = horizontal <= 1e-12 && std::abs(sum.z) <= 1e-12
            ? 0.0 : std::atan2(sum.z, horizontal);
        constexpr double pole = std::numbers::pi / 2;
        pitch = std::clamp(pitch, -pole - elevation, pole - elevation);
    }
    const double yaw = axis + a.azimuth_delta * rad;
    return {std::cos(axis), std::sin(axis), std::cos(yaw), std::sin(yaw), std::cos(pitch), std::sin(pitch)};
}

// Interactivity belongs to the current metadata, including during PBR
// acquisition. Only the actual gain and rotation require bound audio.
std::string_view check_adjustments(const DtsUhdObjectFrame& objects, std::span<const DtsUhdAdjustment> requests) {
    if (requests.empty()) return {};
    std::bitset<256> active;
    const auto collect = [&](const auto& entries) {
        for (const auto& item : entries)
            if (item.active) active.set(item.object_id);
    };
    collect(objects.sources);
    collect(objects.hoa);
    collect(objects.beds);
    for (const auto& a : requests) {
        if (!active[a.object_id]) continue;
        const auto properties = std::ranges::find(objects.properties, a.object_id, &DtsUhdObjectProperties::object_id);
        if (!properties->interaction) return "dts_uhd_adjustment_not_interactive";
        const auto& limits = *properties->interaction;
        if (a.gain_db > limits.max_boost_db || -a.gain_db > limits.max_attenuation_db ||
            std::abs(a.azimuth_delta) > limits.max_azimuth_delta ||
            std::abs(a.elevation_delta) > limits.max_elevation_delta)
            return "dts_uhd_adjustment_out_of_range";
    }
    return {};
}

struct ObjectAdjustment {
    double gain{1};
    std::vector<Rotation> rotations;

    void prepare(const DtsUhdObjectFrame& objects, unsigned id,
                 std::span<const DtsUhdAdjustment> requests,
                 std::span<const DtsUhdSource> sources = {}) {
        const auto a = std::ranges::find(requests, id, &DtsUhdAdjustment::object_id);
        if (a == requests.end()) return;
        gain = a->gain_db == -200 ? 0 : std::pow(10.0, a->gain_db / 20.0);
        if (a->azimuth_delta != 0 || a->elevation_delta != 0) {
            const auto end = std::ranges::find_if(sources, [id](const auto& s) { return s.object_id != id; });
            sources = sources.first(static_cast<std::size_t>(end - sources.begin()));
            for (unsigned tick = 0; tick < objects.duration_ticks / 512; ++tick)
                rotations.push_back(rotation(sources, tick, *a));
        }
    }
};

// Type 0 and 4 elements can coexist with point objects that reuse their
// original waveforms. Only the derived planes include the object gain.
template <class Sample>
void gain_plane(SignalPlane& plane, std::span<const Sample> input, std::span<const double> gains, unsigned period) {
    plane.samples.resize(input.size());
    std::size_t i = 0;
    for (double gain : gains) {
        const auto end = i + period;
        for (; i < end; ++i) plane.samples[i] = static_cast<float>(input[i] * gain);
    }
}

SceneElement adapt_bed(const DtsUhdBed& bed, std::span<const std::span<const float>> inputs,
                       std::span<const double> gains, unsigned period, std::vector<SignalPlane>& planes) {
    DirectSpeakers speakers;
    speakers.layout = bed.layout;
    for (unsigned ch = 0; ch < inputs.size(); ++ch) {
        const SignalId id{65537u + 256u * bed.object_id + ch};
        speakers.signals.push_back(id);
        gain_plane(planes.emplace_back(SignalPlane{id, {}}), inputs[ch], gains, period);
    }
    return {ElementId{1u + 256u * bed.object_id}, std::move(speakers)};
}

// The HOA decoder normalizes over the entire basis. Even an empty
// matrix row is part of that basis, as defined by §7.8.11.18.
SceneElement adapt_hoa(const DtsUhdHoa& field, std::span<const std::span<const float>> waveforms,
                       std::span<const double> gains, unsigned period, std::vector<SignalPlane>& planes) {
    HoaScene scene;
    const unsigned rows = (field.order + 1) * (field.order + 1);
    scene.components.reserve(rows);
    std::vector<double> sum(waveforms.front().size());
    for (unsigned acn = 0; acn < rows; ++acn) {
        const SignalId id{65537u + 256u * field.object_id + acn};
        scene.components.push_back(hoa_acn_component(id, acn));
        std::fill(sum.begin(), sum.end(), 0.0);
        for (auto& term : field.terms) {
            if (term.acn != acn) continue;
            const auto samples = waveforms[term.input];
            for (std::size_t i = 0; i < samples.size(); ++i)
                sum[i] += term.coefficient * samples[i];
        }
        gain_plane(planes.emplace_back(SignalPlane{id, {}}), std::span<const double>(sum), gains, period);
    }
    return {ElementId{1u + 256u * field.object_id}, std::move(scene)};
}

// §7.8.11.30.2. Sharing is local to one AP, full-band mask and tick.
// A conflicting pair cancels all sharing declarations for that key.
using ShareKey = std::tuple<unsigned, unsigned, unsigned>;
using SharedRem = std::map<ShareKey, const DtsUhdRem*>;

ShareKey share_key(const DtsUhdBed& bed, unsigned tick) {
    return {bed.presentation_index, bed.channel_mask & ~dts::uhd_lfe_bits, tick};
}

SharedRem shared_matrices(std::span<const DtsUhdBed> beds) {
    SharedRem result;
    for (const auto& bed : beds) {
        if (!bed.active) continue;
        for (unsigned tick = 0; tick < bed.rem.periods.size(); ++tick) {
            const auto* rem = bed.rem.periods[tick].get();
            if (!rem->share) continue;
            auto [it, inserted] = result.emplace(share_key(bed, tick), rem);
            if (!inserted) it->second = nullptr;
        }
    }
    return result;
}

// Table 7-36 indexes the inputs by waveform. For type 6 each point
// takes its own row. Type 7 has only row zero, so all other positions
// carry the matching bus with no sends. This also holds when position
// zero is dormant: its ordinary point gain and its matrix are separate.
void bind_point_mixes(SceneElement& element, const DtsUhdSource& source, SignalId signal,
                      unsigned period, double gain) {
    for (unsigned t = 0; t < source.points.size(); ++t) {
        for (const auto& matrix : source.rem->periods[t]->matrices) {
            auto& mix = dts::add_mix(element, matrix, t, period);
            for (const auto& term : matrix.terms) {
                if (term.input == source.source_index)
                    mix.terms.push_back({signal, term.output, term.coefficient * source.points[t].gain * gain});
            }
        }
    }
}

// Expand from raw XLL columns. In particular, the REM includes the
// Ambisonics adapter already (§7.8.11.19.1), so it bypasses the ACN planes.
void bind_mixes(SceneElement& element, const DtsUhdRemTrack& track, std::span<const SignalId> full_band,
                std::span<const double> gains, unsigned period, const SharedRem& shared,
                const DtsUhdBed* bed) {
    for (unsigned t = 0; t < gains.size(); ++t) {
        const auto* own = track.periods.empty() ? nullptr : track.periods[t].get();
        const DtsUhdRem* other = nullptr;
        if (bed && !shared.empty()) {
            auto it = shared.find(share_key(*bed, t));
            if (it != shared.end()) {
                if (own && own->share) own = it->second;
                else other = it->second;
            }
        }
        if (own) dts::append_rem(element, *own, full_band, t, period, gains[t]);
        if (other) dts::append_rem(element, *other, full_band, t, period, gains[t], true);
    }
}
} // namespace

DtsUhdSceneDecoder::DtsUhdSceneDecoder(std::bitset<256> selected, DtsUhdIndexWidth width, DtsUhdScale scale,
                                       std::optional<std::uint32_t> presentation, DtsUhdNewPoints new_points,
                                       DtsUhdBedOrder bed_order, std::span<const DtsUhdAdjustment> adjustments)
    : selected_(selected), width_(width), scale_(scale), ordinal_(presentation), new_points_(new_points),
      bed_order_(bed_order) {
    std::bitset<224> ids;
    for (const auto& a : adjustments) {
        if (a.object_id >= ids.size() || ids[a.object_id] ||
            !(a.gain_db >= -200 && a.gain_db <= 12 && std::abs(a.azimuth_delta) <= 180 &&
              std::abs(a.elevation_delta) <= 180))
            throw std::invalid_argument("invalid DTS-UHD object adjustment");
        ids.set(a.object_id);
    }
    adjustments_.assign(adjustments.begin(), adjustments.end());
}

DtsUhdSceneDecoder DtsUhdSceneDecoder::clone(std::uint64_t epoch) const {
    auto copy = *this;
    copy.epoch_ = epoch;
    return copy;
}

void DtsUhdSceneDecoder::reset() noexcept {
    readers_.clear();
    mix_bindings_.clear();
    participating_ = 0;
    next_sample_.reset();
}

DtsUhdSceneResult DtsUhdSceneDecoder::decode(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                              std::int64_t start_sample) {
    return read(frame, epoch, start_sample, Mode::decode);
}

DtsUhdSceneResult DtsUhdSceneDecoder::preroll(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                               std::int64_t first_sample) {
    return read(frame, epoch, first_sample, Mode::preroll);
}

DtsUhdSceneResult DtsUhdSceneDecoder::inspect_unscaled(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                                        std::int64_t start_sample) {
    return read(frame, epoch, start_sample, Mode::inspect_unscaled);
}

std::string_view DtsUhdSceneDecoder::read_metadata(const DtsUhdDirectory& frame, DtsUhdSceneResult& result) {
    const auto count = frame.presentations.size();
    if (!count || count > 32 || (!frame.sync_frame && readers_.size() != count))
        return "invalid_dts_uhd_presentation_count";

    // §6.4.9: number only the selectable presentations. The wire mask
    // already enumerates all dependencies needed for the selected mix.
    for (unsigned i = 0; i < count; ++i)
        if (frame.presentations[i].selectable) result.selectable_mask |= 1u << i;
    const auto all = UINT32_MAX >> (32 - count);
    auto read_mask = all;
    if (selected_.none()) {
        auto candidates = count == 1 ? 1u : result.selectable_mask;
        for (auto ordinal = ordinal_.value_or(0); candidates && ordinal; --ordinal)
            candidates &= candidates - 1;
        if (!candidates) return "unsupported_dts_uhd_presentation";
        const auto index = static_cast<unsigned>(std::countr_zero(candidates));
        result.presentation_index = index;
        read_mask = result.presentation_mask = (1u << index) | frame.presentations[index].dependencies;
    } else if (ordinal_) {
        return "unsupported_dts_uhd_presentation";
    }

    if (frame.sync_frame) {
        participating_ = 0;
        // §4.3.2 retains complete static parameters across consecutive
        // sync frames. Each reader owns the history of just one wire AP.
        if (readers_.size() > count) readers_.resize(count);
        readers_.reserve(count);
        while (readers_.size() < count) readers_.emplace_back(selected_, width_, new_points_);
    }

    // Table 6-2: the directory already verified chunk extents and CRCs.
    // Null, export and reserved chunks do not carry object definitions.
    std::array<std::vector<dts::ObjectChunk>, 32> chunks;
    const bool filter = selected_.any() && count > 1;
    for (const auto& chunk : frame.metadata) {
        if (!chunk.bytes.empty() && chunk.bytes.front() != 1) continue;
        BitReader bits(chunk.bytes);
        unsigned index;
        if (auto error = dts::object_header(bits, index); !error.empty()) return error;
        if (index >= count) return "invalid_dts_uhd_presentation_index";
        const auto bit = 1u << index;
        if (!(read_mask & bit)) continue;
        auto& object = chunks[index].emplace_back();
        if (auto error = object.unpack(bits); !error.empty()) return error;
        if (filter) {
            for (auto id : object.packed())
                if (selected_[id]) participating_ |= bit;
        }
    }

    auto& objects = result.metadata;
    std::bitset<256> registered;
    for (unsigned i = 0; i < count; ++i) {
        if (!(read_mask & (1u << i))) {
            if (frame.sync_frame) readers_[i].reset();
            continue;
        }
        // An ID can first appear in a predictive AU. Keep the predictor
        // and scale table ready for that AP, but publish only the directory
        // until it participates. Errors in unrelated payloads stay local.
        const bool waiting = filter && !(participating_ & (1u << i));
        if (!frame.sync_frame && !readers_[i].state_ && !waiting)
            return "unsupported_dts_uhd_late_presentation";
        std::optional<std::uint32_t> mask;
        if (result.presentation_index) {
            const auto& top = frame.presentations[*result.presentation_index];
            if (top.explicit_lists & (1u << i)) mask = top.object_masks[i];
        }
        DtsUhdObjectFrame part;
        if (frame.sync_frame || readers_[i].state_)
            part = readers_[i].parse_chunks(chunks[i], frame.sync_frame, frame.frame_duration,
                                             frame.presentations[i].selectable, mask, !waiting, frame.interactive_limits);
        for (const auto& chunk : chunks[i]) {
            if (waiting || chunk.directory_only)
                for (auto id : chunk.packed()) result.catalogue_ids.set(id);
        }
        if (waiting) continue;
        if (!part) return part.error;

        // IDs are stream-wide. Multiple point sources of one object and
        // several different objects using the same waveform are both valid.
        std::bitset<256> ids;
        for (auto& object : part.properties) {
            ids.set(object.object_id);
            object.presentation_index = i;
        }
        for (auto& source : part.sources) source.presentation_index = i;
        for (auto& field : part.hoa) field.presentation_index = i;
        for (auto& bed : part.beds) bed.presentation_index = i;
        for (auto& group : part.groups) {
            ids.set(group.id);
            group.presentation_index = i;
        }
        for (const auto& input : readers_[i].basic_waveforms())
            if (!ids[input.id]) result.catalogue_ids.set(input.id);
        if ((registered & ids).any()) return "duplicate_dts_uhd_object";
        registered |= ids;
        if ((selected_ & ids).any()) result.presentation_mask |= 1u << i;
        // §7.5.1: visit in increasing wire order. A participating AP
        // with explicit scaling supersedes the preceding table.
        if (!(result.presentation_mask & (1u << i))) {
            part.presentation_scale.reset();
            part.studios.clear();
            part.static_metadata.clear();
        } else {
            if (!part.studios.empty()) part.studios.front().presentation_index = i;
            if (!part.static_metadata.empty()) part.static_metadata.front().presentation_index = i;
        }
        if (!objects) {
            objects = std::move(part);
        } else {
            if (part.presentation_scale) objects.presentation_scale = part.presentation_scale;
            objects.studios.insert(objects.studios.end(), part.studios.begin(), part.studios.end());
            if (objects.index_width != part.index_width) objects.index_width = DtsUhdIndexWidth::automatic;
            std::move(part.static_metadata.begin(), part.static_metadata.end(),
                      std::back_inserter(objects.static_metadata));
            std::move(part.properties.begin(), part.properties.end(), std::back_inserter(objects.properties));
            std::move(part.sources.begin(), part.sources.end(), std::back_inserter(objects.sources));
            std::move(part.hoa.begin(), part.hoa.end(), std::back_inserter(objects.hoa));
            std::move(part.beds.begin(), part.beds.end(), std::back_inserter(objects.beds));
            std::move(part.groups.begin(), part.groups.end(), std::back_inserter(objects.groups));
        }
    }
    if ((registered & result.catalogue_ids).any()) return "duplicate_dts_uhd_object";
    objects.duration_ticks = frame.frame_duration;
    return {};
}

DtsUhdSceneResult DtsUhdSceneDecoder::read(const DtsUhdDirectory& frame, std::uint64_t epoch,
                                            std::int64_t clock, Mode mode) {
    // Only a completely bound frame can supply predictive state.
    const auto expected = std::exchange(next_sample_, std::nullopt);
    if (epoch != epoch_ || expected != clock) {
        if (!frame.sync_frame) return {"dts_uhd_scene_sync_required", {}, DtsUhdSceneStage::timeline};
        // Discard uncommitted predictors. Rebinding still compares against
        // the last successful scene, which is what the renderer consumed.
        readers_.clear();
    }
    // TS 103 491 §§6.4.6.9, 7.8.11.21. Metadata is sampled on the FTOC
    // clock. Only the bound scene is expressed in decoded PCM samples.
    if (!frame.clock_rate ||
        (frame.sample_rate != frame.clock_rate && frame.sample_rate != 2ull * frame.clock_rate &&
         frame.sample_rate != 4ull * frame.clock_rate))
        return {"unsupported_dts_uhd_object_clock", {}, DtsUhdSceneStage::timeline};
    const auto samples_per_tick = frame.sample_rate / frame.clock_rate;
    // A preroll AU has no position on the output timeline. Its updates
    // are AU-relative even when the caller's first sample is INT64_MIN.
    const auto start_sample = mode == Mode::preroll ? 0 : clock;
    if (std::uint64_t{frame.frame_duration} * samples_per_tick != frame.samples ||
        start_sample > std::numeric_limits<std::int64_t>::max() - frame.samples)
        return {"invalid_dts_uhd_scene_interval", {}, DtsUhdSceneStage::timeline};
    const auto next = mode == Mode::preroll ? clock : start_sample + frame.samples;
    DtsUhdSceneResult result;
    if (const auto error = read_metadata(frame, result); !error.empty())
        return {error, {}, DtsUhdSceneStage::metadata};
    const auto& objects = result.metadata;
    if (const auto error = check_adjustments(objects, adjustments_); !error.empty()) return {error};
    std::vector<OutputGain> levels;
    if (objects.presentation_scale && mode != Mode::inspect_unscaled) {
        if (scale_ == DtsUhdScale::strict)
            return {"unsupported_dts_uhd_presentation_scale", {}, DtsUhdSceneStage::metadata};
        levels = presentation_gains(*objects.presentation_scale, scale_);
    }
    auto audio = decode_dts_uhd_xll(frame);
    if (!audio) return {audio.error, {}, DtsUhdSceneStage::audio};
    SceneFrameData data;
    data.info = {epoch, audio.sample_rate, start_sample, audio.frames, {}};
    if (audio.muted) {
        // The metadata clock runs through acquisition. Advance predictors
        // but do not bind future audio to the objects described here.
        auto silent = SceneFrame::create(data, {}, std::move(levels));
        if (!silent) return {"invalid_dts_uhd_scene"};
        mix_bindings_.clear();
        epoch_ = epoch;
        next_sample_ = next;
        result.frame = std::move(silent.frame);
        return result;
    }

    // TS 103 491 Table 4-2: a navigation index identifies an XLL channel
    // within the logical audio chunk, independently of chunk packing order.
    result.waveform_count = static_cast<unsigned>(audio.signals.size());
    struct Waveform {
        SignalId signal;
        std::span<const float> pcm;
        bool referenced{};
    };
    std::map<std::pair<unsigned, unsigned>, Waveform> signals;
    for (const auto& signal : audio.signals) {
        const SignalId id{1u + 256u * signal.chunk_index + signal.channel_index};
        signals[{signal.chunk_index, signal.channel_index}] = {id, signal.pcm};
    }

    const unsigned period = 512 * samples_per_tick;
    data.elements.reserve(objects.sources.size() + objects.hoa.size() + objects.beds.size());
    ObjectSmoothing smoothing;
    GainHistoryResets resets;
    std::map<ElementId, MixBinding> bindings;
    // Both positional and matrix gains depend on the original input.
    // Remember even instantaneous sends: the next AU can enable smoothing.
    const auto bind_history = [&](ElementId id, const MixBinding& binding, unsigned code, bool newly_registered) {
        bindings.emplace(id, binding);
        if (!code) return;
        smoothing.emplace(id, dts::smoothing_factor(code));
        const auto prior = mix_bindings_.find(id);
        if (newly_registered || (prior != mix_bindings_.end() && prior->second != binding))
            resets.insert(id);
    };
    auto unbound = signals.size();
    // A point and a sound field may both reference the same raw XLL
    // waveform. Count it only once, even when one object is inactive.
    const auto bind = [&](unsigned chunk, unsigned index) -> const Waveform* {
        const auto it = signals.find({chunk, index});
        if (it == signals.end()) return nullptr;
        if (!std::exchange(it->second.referenced, true)) --unbound;
        return &it->second;
    };
    // The parser emits contiguous source indices, starting at zero for each object.
    ObjectAdjustment adjustment;
    for (std::size_t i = 0; i < objects.sources.size(); ++i) {
        const auto& source = objects.sources[i];
        const auto* waveform = bind(source.audio_chunk_index, source.waveform_index);
        if (!waveform) return {"missing_dts_uhd_object_waveform"};
        if (!source.active) continue;
        if (!source.smoothing_code) return {"unsupported_dts_uhd_object_smoothing"};

        if (source.source_index == 0 && !adjustments_.empty()) {
            adjustment = {};
            adjustment.prepare(objects, source.object_id, adjustments_, std::span(objects.sources).subspan(i));
        }
        std::optional<PointControls> controls;
        PointGeometry geometry;
        if (source.controls) {
            const auto& config = *source.controls;
            if (config.screen_linked)
                geometry.screen = reference_screen(objects, source.presentation_index);
            auto& spatial = controls.emplace();
            spatial.snap_angle = config.snap_angle;
            spatial.arc_cap = config.arc_cap;
            spatial.excluded = dts::uhd_exclusions(config.excluded_mask);
        }
        MonoObject object;
        object.signal = waveform->signal;
        for (const auto& point : source.points) {
            // The target changes at the tick. Smoothing applies after
            // panning, independently on each speaker of the chosen layout.
            const auto begin = point.tick_offset * samples_per_tick;
            if (point.radius != 1.0 || point.radius_aux != 1.0)
                geometry.radii.push_back({begin, begin + period, point.radius, point.radius_aux});
            if (controls && (point.spread_one || point.spread_two))
                controls->spreads.push_back({begin, begin + period, double(point.spread_one), double(point.spread_two)});
            // Preserve the authored direction at the listener and across a
            // spread that reaches beyond the unit sphere.
            auto position = direction(point);
            if (!adjustment.rotations.empty())
                position = adjustment.rotations[point.tick_offset / 512].apply(position);
            // All positions of a mono object share the same EMA coefficient.
            // A missing point contributes zero target gain while its previous
            // contribution decays. Dropping the element would cut off the decay.
            const ObjectState state{position, point.active ? point.gain * adjustment.gain : 0.0};
            const auto at = start_sample + begin;
            const PhysicalRamp step{at, at, state, state};
            if (point.tick_offset == 0) object.initial = step;
            else object.updates.emplace_back(step);
        }
        const ElementId element{1u + 256u * source.object_id + source.source_index};
        bind_history(element, {source.presentation_index, source.audio_chunk_index, source.waveform_index, 1, 0},
                     *source.smoothing_code, source.registration_offset != 0);
        auto& point = data.elements.emplace_back(SceneElement{element, std::move(object)});
        point.point_controls = std::move(controls);
        if (geometry.screen || !geometry.radii.empty()) point.point_geometry = std::move(geometry);
        if (source.rem) bind_point_mixes(point, source, waveform->signal, period, adjustment.gain);
    }
    std::vector<SignalPlane> derived;
    const auto shared = shared_matrices(objects.beds);
    const auto bind_multichannel = [&](const auto& object, unsigned count, const DtsUhdBed* bed,
                                       auto adapt) -> std::string_view {
        std::array<std::span<const float>, 32> inputs;
        std::array<SignalId, 32> full_band;
        unsigned columns = 0;
        for (unsigned ch = 0; ch < count; ++ch) {
            const auto* waveform = bind(object.audio_chunk_index, object.first_waveform + ch);
            if (!waveform) return "missing_dts_uhd_object_waveform";
            inputs[ch] = waveform->pcm;
            if (bed && (bed->layout[ch].role == SpeakerRole::lfe || bed->layout[ch].role == SpeakerRole::lfe2))
                continue;
            full_band[columns++] = waveform->signal;
        }
        if (!object.active) return {};
        if (bed && count > 1 && bed_order_ != DtsUhdBedOrder::mask)
            return "unsupported_dts_uhd_bed_order";
        ObjectAdjustment level;
        level.prepare(objects, object.object_id, adjustments_);
        std::span<const double> gains = object.gains;
        std::vector<double> adjusted;
        if (level.gain != 1) {
            adjusted = object.gains;
            for (auto& g : adjusted) g *= level.gain;
            gains = adjusted;
        }
        auto element = adapt(object, std::span(inputs).first(count), gains, period, derived);
        if (!object.rem.periods.empty() || (bed && !shared.empty()))
            bind_mixes(element, object.rem, std::span(full_band).first(columns), gains, period, shared, bed);
        // The sharing flag transfers coefficients, not the donor's per-object lambda.
        if (!element.layout_mixes.empty()) {
            if (!object.rem.periods.empty() && !object.rem.smoothing_code)
                return "unsupported_dts_uhd_rem_smoothing";
            bind_history(element.id, {object.presentation_index, object.audio_chunk_index, object.first_waveform,
                                      count, bed ? bed->channel_mask : 0u},
                         object.rem.smoothing_code.value_or(0), false);
        }
        data.elements.push_back(std::move(element));
        return {};
    };
    for (const auto& field : objects.hoa)
        if (auto error = bind_multichannel(field, field.waveform_count, nullptr, adapt_hoa); !error.empty())
            return {error};
    for (const auto& bed : objects.beds)
        if (auto error = bind_multichannel(bed, static_cast<unsigned>(bed.layout.size()), &bed, adapt_bed);
            !error.empty()) return {error};
    // An alternative renderer may use its own raw inputs. Count only a
    // complete range within the declared logical XLL chunk (Table 4-2).
    // Its planes remain available for inspection, with no render element.
    if (unbound) {
        for (unsigned i = 0; i < readers_.size(); ++i) {
            if (!(result.presentation_mask & (1u << i))) continue;
            for (const auto& input : readers_[i].basic_waveforms()) {
                if (!input.count || !signals.contains({input.chunk, input.first + input.count - 1})) continue;
                for (unsigned ch = 0; ch < input.count; ++ch) bind(input.chunk, input.first + ch);
            }
        }
    }
    // Other presentations may own the remaining waveforms in this XLL
    // frame. Keep the selected planes in stream order with their wire IDs.
    const auto all = UINT32_MAX >> (32 - frame.presentations.size());
    if (unbound && (result.presentation_mask == all || frame.presentations.size() == 1) &&
        std::ranges::none_of(readers_, [](const auto& reader) { return reader.skipped_.any(); }))
        return {"unbound_dts_uhd_waveform"};
    data.planes.reserve(audio.signals.size() + derived.size());
    for (auto& signal : audio.signals) {
        const auto& wave = signals.at({signal.chunk_index, signal.channel_index});
        if (wave.referenced || selected_.any()) data.planes.push_back({wave.signal, std::move(signal.pcm)});
    }

    std::move(derived.begin(), derived.end(), std::back_inserter(data.planes));
    auto scene = SceneFrame::create(data, std::move(smoothing), std::move(levels), std::move(resets));
    if (!scene) return {"invalid_dts_uhd_scene"};
    mix_bindings_ = std::move(bindings);
    epoch_ = epoch;
    next_sample_ = next;
    result.frame = std::move(scene.frame);
    return result;
}

} // namespace ooa
