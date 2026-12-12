// SPDX-License-Identifier: Apache-2.0
#include "ooa/scene_frame.hpp"
#include "adm_screen.hpp"
#include "iamf_curve.hpp"
#include "sample_interpolation.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <set>
#include <unordered_set>
#include <utility>

namespace ooa {

bool is_valid(const AdmScreen& screen) noexcept { return detail::adm_screen_valid(screen); }

namespace {

auto begin_sample(const ObjectMotion& motion) noexcept {
    return std::visit([](const auto& ramp) { return ramp.begin_sample; }, motion);
}

auto end_sample(const ObjectMotion& motion) noexcept {
    return std::visit([](const auto& ramp) { return ramp.end_sample; }, motion);
}

bool finite_nonnegative(double value) noexcept {
    return std::isfinite(value) && value >= 0.0;
}

bool valid(const ObjectState& state) noexcept {
    return is_valid(state.position) && finite_nonnegative(state.gain);
}

bool valid(const AdmExtent& extent) noexcept {
    return finite_nonnegative(extent.width) && finite_nonnegative(extent.height) &&
           finite_nonnegative(extent.depth);
}

bool valid(const AdmScreenEdgeLock& lock) noexcept {
    using enum AdmScreenEdge;
    return (lock.horizontal == none || lock.horizontal == left || lock.horizontal == right) &&
           (lock.vertical == none || lock.vertical == top || lock.vertical == bottom);
}

bool valid(const AdmPolarState& state) noexcept {
    return (!state.screen_ref || is_valid(*state.screen_ref)) && valid(state.screen_edge_lock) &&
           finite_nonnegative(state.diffuse) && state.diffuse <= 1.0 &&
           is_valid(PolarPosition{state.azimuth, state.elevation, state.distance}) &&
           finite_nonnegative(state.gain) && valid(state.extent) && state.extent.width <= 360.0 &&
           state.extent.height <= 360.0 &&
           (!state.channel_lock || finite_nonnegative(state.channel_lock->max_distance.value_or(0.0))) &&
           finite_nonnegative(state.divergence.value) && state.divergence.value <= 1.0 &&
           finite_nonnegative(state.divergence.azimuth_range) && state.divergence.azimuth_range <= 180.0 &&
           std::all_of(state.zone_exclusion.begin(), state.zone_exclusion.end(), [](const AdmZone& zone) {
               return std::visit([](const auto& z) {
                   if constexpr (std::is_same_v<std::decay_t<decltype(z)>, AdmPolarZone>)
                       return std::isfinite(z.min_elevation) && std::isfinite(z.max_elevation) &&
                              std::isfinite(z.min_azimuth) && std::isfinite(z.max_azimuth);
                   else
                       return std::isfinite(z.min_x) && std::isfinite(z.max_x) && std::isfinite(z.min_y) &&
                              std::isfinite(z.max_y) && std::isfinite(z.min_z) && std::isfinite(z.max_z);
               }, zone);
           });
}

bool valid(const AdmCartesianState& state) noexcept {
    return std::isfinite(state.x) && std::isfinite(state.y) && std::isfinite(state.z) &&
           finite_nonnegative(state.diffuse) && state.diffuse <= 1.0 &&
           finite_nonnegative(state.gain) && valid(state.extent) && state.extent.width <= 1.0 &&
           state.extent.height <= 1.0 && state.extent.depth <= 1.0;
}

bool valid(SampleFraction value) noexcept {
    return value.numerator < value.denominator;
}

bool fraction_less(SampleFraction a, SampleFraction b) noexcept {
    // Equal integer parts leave two remainders to compare. Taking reciprocals
    // reverses their order and avoids a potentially overflowing cross product.
    bool reversed = false;
    for (;;) {
        const auto a_integer = a.numerator / a.denominator;
        const auto b_integer = b.numerator / b.denominator;
        if (a_integer != b_integer)
            return reversed ? a_integer > b_integer : a_integer < b_integer;
        a.numerator %= a.denominator;
        b.numerator %= b.denominator;
        if (a.numerator == 0 || b.numerator == 0)
            return reversed ? a.numerator > b.numerator : a.numerator < b.numerator;
        std::swap(a.numerator, a.denominator);
        std::swap(b.numerator, b.denominator);
        reversed = !reversed;
    }
}

bool ordered_endpoints(const PhysicalRamp& ramp) noexcept {
    return ramp.begin_sample <= ramp.end_sample;
}

template <class State>
bool ordered_endpoints(const AdmRamp<State>& ramp) noexcept {
    return valid(ramp.begin_fraction) && valid(ramp.end_fraction) &&
           (ramp.begin_sample < ramp.end_sample ||
            (ramp.begin_sample == ramp.end_sample &&
             !fraction_less(ramp.begin_fraction, ramp.end_fraction)));
}

bool valid(const IamfCurve& curve, std::int64_t begin, std::int64_t end) noexcept {
    using enum IamfCurveShape;
    return (curve.shape == step || curve.shape == linear || curve.shape == bezier) && std::isfinite(curve.start) &&
           std::isfinite(curve.end) && std::isfinite(curve.control) &&
           (curve.shape != bezier || (begin <= curve.control_sample && curve.control_sample <= end));
}

// IAMF ranges (sections 3.7.2 and 3.7.3): a Bezier stays within the hull of
// its start, control and end values. One animation type covers a subblock:
// all three values step or none does, and polar positions are never Bezier.
bool valid(const IamfPositionRamp& ramp) noexcept {
    if (ramp.begin_sample > ramp.end_sample) return false;
    const bool steps = ramp.values[0].shape == IamfCurveShape::step;
    for (const auto& v : ramp.values)
        if (!valid(v, ramp.begin_sample, ramp.end_sample) || (v.shape == IamfCurveShape::step) != steps) return false;
    const auto within = [](const IamfCurve& v, double low, double high) {
        return v.start >= low && v.start <= high && v.end >= low && v.end <= high &&
               (v.shape != IamfCurveShape::bezier || (v.control >= low && v.control <= high));
    };
    if (ramp.coordinates == IamfCoordinates::cartesian)
        return std::all_of(ramp.values.begin(), ramp.values.end(), [&](const IamfCurve& v) { return within(v, -1, 1); });
    return ramp.coordinates == IamfCoordinates::polar &&
           std::none_of(ramp.values.begin(), ramp.values.end(),
                        [](const IamfCurve& v) { return v.shape == IamfCurveShape::bezier; }) &&
           ramp.values[1].shape == ramp.values[0].shape && ramp.values[2].shape == ramp.values[0].shape &&
           within(ramp.values[0], -180, 180) && within(ramp.values[1], -90, 90) && within(ramp.values[2], 0, 1);
}

bool valid(const IamfGainTrack& track, std::int64_t start, std::int64_t end) noexcept {
    if (track.empty() || track.front().begin_sample > start || track.back().end_sample < end) return false;
    for (std::size_t i = 0; i < track.size(); ++i) {
        const auto& s = track[i];
        if (s.begin_sample >= s.end_sample || !valid(s.gain_db, s.begin_sample, s.end_sample) ||
            (i && s.begin_sample != track[i - 1].end_sample))
            return false;
    }
    return true;
}

bool valid_motion(const ObjectMotion& motion) noexcept {
    return std::visit([](const auto& ramp) {
        if constexpr (std::is_same_v<std::decay_t<decltype(ramp)>, IamfPositionRamp>)
            return valid(ramp);
        else
            return ordered_endpoints(ramp) && valid(ramp.first) && valid(ramp.last);
    }, motion);
}

FrameError validate_object(const MonoObject& object, std::int64_t start, std::int64_t end) {
    if (!valid_motion(object.initial) || begin_sample(object.initial) > start)
        return FrameError::invalid_motion;
    for (const auto& track : object.iamf_gains)
        if (!valid(track, start, end)) return FrameError::invalid_motion;
    auto active_end = end_sample(object.initial);
    auto previous_start = start;
    for (const auto& update : object.updates) {
        if (!valid_motion(update)) return FrameError::invalid_motion;
        const auto at = begin_sample(update);
        if (at <= previous_start || at < active_end || at >= end)
            return FrameError::conflicting_update;
        previous_start = at;
        active_end = end_sample(update);
    }
    return FrameError::none;
}

bool valid_blob(const NativeBlob& blob) noexcept {
    if (blob.format_namespace.empty() ||
        blob.bit_count > std::numeric_limits<std::uint64_t>::max() - blob.source_bit_offset)
        return false;
    const auto remaining = blob.bit_count % 8;
    const auto bytes = blob.bit_count / 8 + (remaining != 0);
    if (blob.bytes.size() != bytes) return false;
    return remaining == 0 || (blob.bytes.back() & ((1U << (8 - remaining)) - 1U)) == 0;
}

bool valid_bed_layout(const DirectSpeakers& bed) {
    switch (bed.surround_reference) {
    case SurroundReference::as_labelled:
        return static_cast<bool>(validate_layout(bed.layout, LayoutPurpose::source_description));
    case SurroundReference::side_pair: {
        // Validate identities after resolving the reference, including collisions
        // between a native surround channel and a separately authored side channel.
        auto speakers = bed.layout;
        for (std::size_t i = 0; i < speakers.size(); ++i)
            speakers[i].role = bed.playback_role(i);
        return static_cast<bool>(validate_layout(speakers, LayoutPurpose::source_description));
    }
    }
    return false;
}

bool valid(const AdmDirectSpeaker& speaker) noexcept {
    const auto p = speaker.position;
    const PolarPosition min{speaker.azimuth_min.value_or(p.azimuth),
                            speaker.elevation_min.value_or(p.elevation),
                            speaker.distance_min.value_or(p.distance)};
    const PolarPosition max{speaker.azimuth_max.value_or(p.azimuth),
                            speaker.elevation_max.value_or(p.elevation),
                            speaker.distance_max.value_or(p.distance)};
    if (!valid(speaker.screen_edge_lock)) return false;
    if (speaker.gain_ramp &&
        (!ordered_endpoints(*speaker.gain_ramp) || !finite_nonnegative(speaker.gain_ramp->first) ||
         speaker.gain_ramp->last != speaker.gain))
        return false;
    const bool bounded = speaker.azimuth_min || speaker.azimuth_max || speaker.elevation_min ||
                         speaker.elevation_max || speaker.distance_min || speaker.distance_max;
    // Polar bounds do not apply to a Cartesian position.
    if (speaker.cartesian && (!is_valid(*speaker.cartesian) || bounded)) return false;
    // Only elevation and distance have linearly ordered bounds.
    return is_valid(p) && is_valid(min) && is_valid(max) &&
           min.elevation <= max.elevation && min.distance <= max.distance &&
           finite_nonnegative(speaker.low_pass.value_or(0.0)) &&
           finite_nonnegative(speaker.high_pass.value_or(0.0)) &&
           finite_nonnegative(speaker.gain);
}

FrameError validate_frame(const SceneFrameData& data) {
    const auto& info = data.info;
    if (info.sample_rate == 0) return FrameError::invalid_sample_rate;
    if (info.sample_count == 0 ||
        info.start_sample > std::numeric_limits<std::int64_t>::max() - info.sample_count)
        return FrameError::invalid_interval;
    const auto valid_end = info.codec_valid.end.value_or(info.sample_count);
    if (info.codec_valid.begin.value_or(0) > valid_end || valid_end > info.sample_count)
        return FrameError::invalid_codec_range;

    std::unordered_set<SignalId> signals;
    for (const auto& plane : data.planes) {
        if (plane.id == SignalId{}) return FrameError::invalid_signal_id;
        if (!signals.insert(plane.id).second) return FrameError::duplicate_signal_id;
        if (plane.samples.size() != info.sample_count) return FrameError::invalid_pcm_length;
        if (!std::all_of(plane.samples.begin(), plane.samples.end(),
                         [](float sample) { return std::isfinite(sample); }))
            return FrameError::nonfinite_pcm;
    }

    std::unordered_set<ElementId> elements;
    for (const auto& element : data.elements) {
        if (element.id == ElementId{}) return FrameError::invalid_element_id;
        if (!elements.insert(element.id).second) return FrameError::duplicate_element_id;
        if (const auto* object = std::get_if<MonoObject>(&element.content)) {
            if (!signals.contains(object->signal)) return FrameError::unknown_signal;
            const auto error = validate_object(*object, info.start_sample, info.start_sample + info.sample_count);
            if (error != FrameError::none) return error;
        } else if (const auto* bed = std::get_if<DirectSpeakers>(&element.content)) {
            if (bed->signals.size() != bed->layout.size() || !valid_bed_layout(*bed))
                return FrameError::invalid_bed;
            for (const auto& track : bed->iamf_gains)
                if (!valid(track, info.start_sample, info.start_sample + info.sample_count))
                    return FrameError::invalid_bed;
            for (auto id : bed->signals)
                if (!signals.contains(id)) return FrameError::unknown_signal;
        } else if (const auto* hoa = std::get_if<HoaScene>(&element.content)) {
            if (hoa->components.empty() || hoa->normalization > HoaNormalization::fuma) return FrameError::invalid_hoa;
            std::set<std::pair<std::uint32_t, std::int32_t>> harmonics;
            for (const auto& c : hoa->components) {
                const auto magnitude = static_cast<std::uint32_t>(c.degree < 0 ? -std::int64_t{c.degree} : c.degree);
                if (c.order > 31 || magnitude > c.order || !harmonics.insert({c.order, c.degree}).second ||
                    (hoa->normalization == HoaNormalization::fuma && c.order > 3))
                    return FrameError::invalid_hoa;
            }
            for (const auto& track : hoa->iamf_gains)
                if (!valid(track, info.start_sample, info.start_sample + info.sample_count))
                    return FrameError::invalid_hoa;
            for (const auto& c : hoa->components)
                if (!signals.contains(c.signal)) return FrameError::unknown_signal;
        } else {
            const auto& speaker = std::get<AdmDirectSpeaker>(element.content);
            if (!signals.contains(speaker.signal)) return FrameError::unknown_signal;
            if (!valid(speaker)) return FrameError::invalid_adm_direct_speaker;
        }
    }
    for (const auto& blob : data.blobs)
        if (!valid_blob(blob)) return FrameError::invalid_blob;
    return FrameError::none;
}

// Subtraction in the unsigned domain preserves the full signed timestamp span.
double fraction(std::int64_t begin, std::int64_t end, std::int64_t sample) noexcept {
    if (sample >= end) return 1.0;
    if (sample <= begin) return 0.0;
    return static_cast<double>(detail::sample_distance(begin, sample)) /
           static_cast<double>(detail::sample_distance(begin, end));
}

} // namespace

SpeakerRole DirectSpeakers::playback_role(std::size_t channel) const noexcept {
    const auto role = layout[channel].role;
    if (surround_reference == SurroundReference::side_pair) {
        if (role == SpeakerRole::surround_left) return SpeakerRole::side_left;
        if (role == SpeakerRole::surround_right) return SpeakerRole::side_right;
    }
    return role;
}

SceneFrameResult SceneFrame::create(const SceneFrameData& input) {
    const auto error = validate_frame(input);
    if (error != FrameError::none) return {error, {}};
    return {FrameError::none, std::shared_ptr<const SceneFrame>(new const SceneFrame(input))};
}

const SignalPlane* SceneFrame::plane(SignalId id) const noexcept {
    auto found = std::find_if(data_.planes.begin(), data_.planes.end(),
                              [id](const SignalPlane& p) { return p.id == id; });
    return found == data_.planes.end() ? nullptr : &*found;
}

const ObjectMotion& motion_at(const MonoObject& object, std::int64_t sample) noexcept {
    auto next = std::upper_bound(object.updates.begin(), object.updates.end(), sample,
                                 [](auto t, const auto& update) { return t < begin_sample(update); });
    return next == object.updates.begin() ? object.initial : *std::prev(next);
}

ObjectState sample_physical(const PhysicalRamp& ramp, std::int64_t sample) noexcept {
    if (sample >= ramp.end_sample) return ramp.last;
    if (sample <= ramp.begin_sample) return ramp.first;
    return detail::interpolate_physical(ramp.first, ramp.last,
                                        detail::sample_distance(sample, ramp.end_sample),
                                        detail::sample_distance(ramp.begin_sample, sample));
}

namespace {
template <class State>
double adm_gain_fraction(const AdmRamp<State>& ramp, std::int64_t sample) noexcept {
    if (!detail::has_fractional_endpoints(ramp))
        return fraction(ramp.begin_sample, ramp.end_sample, sample);
    if (sample >= ramp.end_sample) return 1.0;
    if (sample < ramp.begin_sample) return 0.0;
    const auto [from_begin, to_end] = detail::adm_ramp_distances(ramp, sample);
    return from_begin / (from_begin + to_end);
}
} // namespace

double gain_ramp_fraction(const AdmPolarRamp& ramp, std::int64_t sample) noexcept {
    return adm_gain_fraction(ramp, sample);
}

double gain_ramp_fraction(const AdmCartesianRamp& ramp, std::int64_t sample) noexcept {
    return adm_gain_fraction(ramp, sample);
}

double gain_ramp_fraction(const AdmGainRamp& ramp, std::int64_t sample) noexcept {
    return adm_gain_fraction(ramp, sample);
}

double iamf_curve_value(const IamfCurve& curve, std::int64_t begin_sample, std::int64_t end_sample,
                        std::int64_t sample) noexcept {
    switch (curve.shape) {
    case IamfCurveShape::step:
        return curve.start;
    case IamfCurveShape::linear:
        return curve.start + (curve.end - curve.start) * detail::iamf_linear_fraction(begin_sample, end_sample, sample);
    case IamfCurveShape::bezier:
        return detail::iamf_bezier_value(
            curve.start, curve.control, curve.end,
            detail::iamf_bezier_fraction(begin_sample, curve.control_sample, end_sample, sample));
    }
    return curve.start;
}

std::array<double, 3> iamf_position_at(const IamfPositionRamp& ramp, std::int64_t sample) noexcept {
    const auto& v = ramp.values;
    const auto value = [&](const IamfCurve& c) { return iamf_curve_value(c, ramp.begin_sample, ramp.end_sample, sample); };
    if (ramp.coordinates == IamfCoordinates::cartesian || v[0].shape == IamfCurveShape::step)
        return {value(v[0]), value(v[1]), value(v[2])};
    const auto a = detail::iamf_linear_fraction(ramp.begin_sample, ramp.end_sample, sample);
    const auto [azimuth, elevation] = detail::iamf_great_circle(v[0].start, v[1].start, v[0].end, v[1].end, a);
    return {azimuth, elevation, value(v[2])};
}

double iamf_gain_db_at(const IamfGainTrack& track, std::int64_t sample) noexcept {
    if (track.empty()) return 0.0;
    auto s = std::upper_bound(track.begin(), track.end(), sample,
                              [](std::int64_t t, const IamfGainSubblock& b) { return t < b.begin_sample; });
    const auto& b = s == track.begin() ? *s : *std::prev(s);
    return iamf_curve_value(b.gain_db, b.begin_sample, b.end_sample, sample);
}

} // namespace ooa
