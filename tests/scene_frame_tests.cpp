// SPDX-License-Identifier: Apache-2.0
#include "ooa/scene_frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {
using namespace ooa;
constexpr SignalId vocal{91}, strings{28};
constexpr ElementId lead{19}, rear{44};

void check(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}

MonoObject& object(SceneFrameData& data, std::size_t index = 0) {
    return std::get<MonoObject>(data.elements.at(index).content);
}

SceneFrameData example() {
    PhysicalRamp initial{-8, 0, {{-4, 0, 2}, 0.0}, {{4, 8, -6}, 2.0}};
    PhysicalRamp update{1, 3, {{4, 8, -6}, 2.0}, {{8, 0, -2}, 0.0}};
    AdmPolarRamp adm{-6, 2, {30, 0, 1, 1}, {-30, 0, 1, 0.5}};
    return {{9, 48000, -4, 8, {2, {}}},
            {{vocal, {2,-2,3,-3,4,-4,5,-5}}, {strings, {1,1,1,1,1,1,1,1}}},
            {{lead, MonoObject{vocal, initial, {update}}}, {rear, MonoObject{strings, adm, {}}}},
            {{"etsi.emdf", 0, 14, 37, 4096, true, 13, 10, {0x8d, 0x80}}}};
}

auto build(const SceneFrameData& data) {
    auto r = SceneFrame::create(data);
    check(static_cast<bool>(r), "valid frame construction");
    return r.frame;
}

void ownership() {
    auto frame = [] {
        auto data = example();
        auto result = build(data);
        data.planes[0].samples[0] = 0;
        data.elements[0].id = ElementId{32};
        object(data).updates.clear();
        data.blobs[0].bytes.clear();
        return result;
    }();
    auto reader = [frame] {
        const auto& data = frame->data();
        const auto& blob = data.blobs.at(0);
        const auto& lead_object = std::get<MonoObject>(data.elements.at(0).content);
        return data.info.epoch == 9 && data.info.start_sample == -4 &&
               data.info.codec_valid.begin == 2 && !data.info.codec_valid.end &&
               data.elements[0].id == lead && lead_object.updates.size() == 1 &&
               frame->plane(lead_object.signal)->samples[0] == 2 &&
               blob.source_bit_offset == 13 && blob.bit_count == 10 && blob.word_swapped &&
               blob.source_byte_offset == 4096 && blob.access_unit == 37 &&
               blob.bytes == std::vector<std::uint8_t>{0x8d, 0x80};
    };
    auto reading = std::async(std::launch::async, reader);
    check(reader() && reading.get(), "readers retain frame and nested storage after upstream teardown");
}

void retained_writable_aliases() {
    auto input = example();
    float& sample = input.planes.front().samples.front();
    ElementId& id = input.elements.front().id;
    auto& ramp = std::get<PhysicalRamp>(object(input).updates.front());
    auto& byte = input.blobs.front().bytes.front();
    auto result = SceneFrame::create(std::move(input));
    check(static_cast<bool>(result), "frame created from an rvalue");
    sample = 42;
    id = ElementId{77};
    ramp.end_sample = 99;
    byte = 0;
    const auto& snapshot = result.frame->data();
    const auto& stored = std::get<MonoObject>(snapshot.elements.front().content);
    check(result.frame->plane(stored.signal)->samples.front() == 2 &&
          snapshot.elements.front().id == lead &&
          std::get<PhysicalRamp>(stored.updates.front()).end_sample == 3 &&
          snapshot.blobs.front().bytes.front() == 0x8d, "frame owns independent nested storage");
}

void role_only_bed() {
    SceneFrameData input;
    input.info = {1, 48000, 0, 2, {}};
    input.planes = {{strings, {5,6}}, {vocal, {1,2}}};
    SpeakerLayout roles{{SpeakerRole::front_left, {}, 0}, {SpeakerRole::front_right, {}, 0}};
    input.elements.push_back({lead, DirectSpeakers{roles, {vocal, strings}}});
    auto frame = build(input);
    const auto& bed = std::get<DirectSpeakers>(frame->data().elements.front().content);
    check(bed.layout[0].role == SpeakerRole::front_left && !bed.layout[0].position &&
          frame->plane(bed.signals[0])->samples[1] == 2, "FL label binds left PCM");
    check(bed.layout[1].role == SpeakerRole::front_right && !bed.layout[1].position &&
          frame->plane(bed.signals[1])->samples[1] == 6, "FR label binds right PCM");
}

void bindings() {
    auto data = example();
    std::reverse(data.planes.begin(), data.planes.end());
    data.elements.push_back({ElementId{70}, MonoObject{strings, object(data, 1).initial, {}}});
    auto frame = build(data);
    for (const auto& element : frame->data().elements) {
        const auto signal = std::get<MonoObject>(element.content).signal;
        const auto plane = frame->plane(signal);
        check(plane && plane->samples[1] == (element.id == lead ? -2 : 1),
              "stable binding across plane permutation and intentional reuse");
    }
    check(!frame->plane(SignalId{5}), "unbound signal lookup");
}

void beds() {
    constexpr std::array presets{LayoutPreset::stereo, LayoutPreset::surround_5_1,
                                  LayoutPreset::itu_2_5_0, LayoutPreset::surround_7_1_2_top_side};
    constexpr std::array<std::size_t, 4> counts{2, 6, 8, 10};
    for (std::size_t p = 0; p < presets.size(); ++p) {
        SceneFrameData data;
        data.info = {1, 48000, 0, 1, {}};
        DirectSpeakers bed{make_layout(presets[p]), {}};
        check(bed.layout.size() == counts[p], "bed channel count");
        for (std::size_t i = 0; i < counts[p]; ++i) {
            const SignalId id{100 + i};
            bed.signals.push_back(id);
            data.planes.push_back({id, {static_cast<float>(i + 1)}});
        }
        std::reverse(data.planes.begin(), data.planes.end());
        data.elements.push_back({ElementId{45}, bed});
        auto result = SceneFrame::create(data);
        check(static_cast<bool>(result), "owned bed frame");
        const auto& output = std::get<DirectSpeakers>(result.frame->data().elements[0].content);
        for (std::size_t i = 0; i < counts[p]; ++i) {
            check(output.layout[i].role == bed.layout[i].role &&
                  result.frame->plane(output.signals[i])->samples.at(0) == static_cast<float>(i + 1),
                  "speaker identity addresses original signal");
        }
        if (counts[p] >= 6) check(output.layout[3].role == SpeakerRole::lfe, "LFE role preserved");
    }
}

void adm_direct_speaker_metadata() {
    auto data = example();
    AdmDirectSpeaker speaker;
    speaker.signal = strings;
    speaker.position = {155, 0, 1};
    speaker.speaker_labels = {"private:unmapped", "M-110"};
    speaker.azimuth_min = 100;
    speaker.azimuth_max = -100;
    speaker.elevation_min = -10;
    speaker.distance_max = 1.25;
    speaker.low_pass = 200;
    speaker.high_pass = 60;
    speaker.gain = .625;
    data.elements.front().content = speaker;
    auto result = build(data);
    auto& writable = std::get<AdmDirectSpeaker>(data.elements.front().content);
    writable.speaker_labels.clear();
    writable.azimuth_max.reset();
    writable.gain = 0;
    const auto& stored = std::get<AdmDirectSpeaker>(result->data().elements.front().content);
    check(stored.speaker_labels == speaker.speaker_labels &&
          stored.azimuth_min == 100 && stored.azimuth_max == -100 &&
          stored.elevation_min == -10 && !stored.elevation_max &&
          !stored.distance_min && stored.distance_max == 1.25 &&
          stored.low_pass == 200 && stored.high_pass == 60 && stored.gain == .625 &&
          result->plane(stored.signal)->samples[0] == 1,
          "frame preserves authored metadata and shares the bound signal");

    const auto reject = [&](auto edit, FrameError error = FrameError::invalid_adm_direct_speaker) {
        writable = speaker;
        edit(writable);
        const auto invalid = SceneFrame::create(data);
        check(invalid.error == error && !invalid.frame, "invalid direct speaker scene");
    };
    constexpr auto nan = std::numeric_limits<double>::quiet_NaN();
    constexpr auto inf = std::numeric_limits<double>::infinity();
    reject([](auto& s) { s.signal = SignalId{700}; }, FrameError::unknown_signal);
    reject([](auto& s) { s.position.azimuth = 181; });
    reject([=](auto& s) { s.azimuth_max = nan; });
    reject([](auto& s) { s.elevation_min = -91; });
    reject([](auto& s) { s.elevation_min = 1; }); // Omitted maximum is nominal.
    reject([](auto& s) { s.distance_max = .5; }); // Omitted minimum is nominal.
    reject([](auto& s) { s.distance_min = -.1; });
    reject([=](auto& s) { s.low_pass = inf; });
    reject([](auto& s) { s.high_pass = -1; });
    reject([=](auto& s) { s.gain = nan; });
    reject([](auto& s) { s.gain = -.5; });
    reject([](auto& s) { s.x_min = -1; });

    speaker = {};
    speaker.signal = strings;
    speaker.cartesian = CartesianPosition{-.25, .75, 0};
    speaker.x_min = -1;
    speaker.y_max = 1;
    speaker.z_min = speaker.z_max = 0;
    writable = speaker;
    result = build(data);
    const auto& cube = std::get<AdmDirectSpeaker>(result->data().elements.front().content);
    check(cube.x_min == -1 && !cube.x_max && !cube.y_min && cube.y_max == 1 &&
          cube.z_min == 0 && cube.z_max == 0, "Cartesian bounds retain absent and explicit zero endpoints");
    reject([](auto& s) { s.elevation_max = 1; });
    reject([](auto& s) { s.x_min = 0; }); // Maximum defaults to X.
    reject([](auto& s) { s.y_max = .5; }); // Minimum defaults to Y.
    reject([](auto& s) { s.z_max = -.25; });
    reject([=](auto& s) { s.x_min = -inf; });
    reject([=](auto& s) { s.y_max = nan; });
    reject([=](auto& s) { s.cartesian->z = inf; }); // Explicit bounds on both sides.
}

struct Sample {
    ObjectState physical;
    double fraction;
};

Sample read(const SceneFrame& frame, std::int64_t t) {
    auto& elements = frame.data().elements;
    const auto& motion = motion_at(std::get<MonoObject>(elements[0].content), t);
    const auto& adm = motion_at(std::get<MonoObject>(elements[1].content), t);
    return {sample_physical(std::get<PhysicalRamp>(motion), t),
            gain_ramp_fraction(std::get<AdmPolarRamp>(adm), t)};
}

void timing() {
    auto data = example();
    auto whole = build(data);
    auto left = data;
    auto right = data;
    // Split exactly at a property update. The second frame starts with its snapshot.
    left.info.sample_count = 5;
    right.info.start_sample = 1;
    right.info.sample_count = 3;
    right.info.codec_valid = {0, {}};
    object(left).updates.clear();
    object(right).initial = object(right).updates.front();
    object(right).updates.clear();
    for (auto& p : left.planes) p.samples.resize(5);
    for (auto& p : right.planes) p.samples.erase(p.samples.begin(), p.samples.begin() + 5);
    const auto a = build(left), b = build(right);
    constexpr std::array<double, 8> x{0,1,2,3,4,4,6,8};
    constexpr std::array<double, 8> gain{1,1.25,1.5,1.75,2,2,1,0};
    constexpr std::array<double, 8> t_adm{0.25,0.375,0.5,0.625,0.75,0.875,1,1};
    for (std::size_t i = 0; i < 8; ++i) {
        const auto t = -4 + static_cast<std::int64_t>(i);
        auto full = read(*whole, t);
        auto split = read(t < 1 ? *a : *b, t);
        check(full.physical.position.x == x[i] && full.physical.gain == gain[i] &&
              full.fraction == t_adm[i], "physical state and ADM speaker-gain fraction");
        check(split.physical.position.x == x[i] && split.physical.gain == gain[i] &&
              split.fraction == t_adm[i], "split preserves original ramp phase");
    }
    const auto lo = std::numeric_limits<std::int64_t>::min();
    const auto hi = std::numeric_limits<std::int64_t>::max();
    check(gain_ramp_fraction(AdmPolarRamp{lo,hi,{},{}}, 0) == 0.5, "ramp across full signed domain");
    check(gain_ramp_fraction(AdmPolarRamp{hi-4,hi,{},{}}, hi-3) == 0.25, "single sample at extreme PTS");
    check(sample_physical({1,1,{{},0},{{},3}}, 1).gain == 3, "instantaneous gain update");
    PhysicalRamp crossing{0,48000,{{1e-220,1,0},1},{{1e-220,-2,0},1}};
    const auto miss = sample_physical(crossing, 16000);
    check(miss.position.y == 0 && miss.position.x == 1e-220, "exact crossing with a tiny lateral offset");
    constexpr std::int64_t span = std::int64_t{1} << 54;
    check(sample_physical({0,span,{{0,1,0},1},{{},0}}, span-1).position.y == std::ldexp(1.,-54),
          "last positive sample before origin");
    check(sample_physical({lo,hi,{{-1,0,0},1},{{1,0,0},1}}, 0).position.x == std::ldexp(1.,-64),
          "odd full-width interval preserves one-sample numerator at its midpoint");
    // A crossing and a gain fade use the same weights, even when
    // multiplying the endpoints directly would overflow.
    for (double v : {2 * std::numeric_limits<double>::denorm_min(), 0x1p-126, 1.0,
                     double(std::numeric_limits<float>::max()), std::numeric_limits<double>::max()}) {
        const auto mid = sample_physical({0,8,{{v,-v,0},0},{{-v,v,v},v}}, 4);
        check(mid.position.x == 0 && mid.position.y == 0 && mid.position.z == v * .5 && mid.gain == v * .5,
              "physical midpoint preserves cancellation and amplitude across exponents");
    }
}

void fractional_timing() {
    constexpr auto lo = std::numeric_limits<std::int64_t>::min();
    constexpr auto hi = std::numeric_limits<std::int64_t>::max();
    for (const auto origin : std::array<std::int64_t, 3>{lo, 0, hi - 3}) {
        const AdmPolarRamp ramp{origin + 1, origin + 3, {}, {}, {1, 2}, {1, 2}};
        check(gain_ramp_fraction(ramp, origin) == 0 &&
              gain_ramp_fraction(ramp, origin + 1) == .25 &&
              gain_ramp_fraction(ramp, origin + 2) == .75 &&
              gain_ramp_fraction(ramp, origin + 3) == 1,
              "half-sample endpoints maintain phase at any clock position");
    }
    const AdmPolarRamp thirds{1, 4, {}, {}, {1, 3}, {2, 3}};
    check(std::abs(gain_ramp_fraction(thirds, 1) - .125) < 1e-15 &&
          std::abs(gain_ramp_fraction(thirds, 2) - .5) < 1e-15 &&
          std::abs(gain_ramp_fraction(thirds, 3) - .875) < 1e-15,
          "different fractional residues affect duration and starting phase");
    const AdmPolarRamp span{lo, hi, {}, {}, {1, 2}, {1, 3}};
    check(gain_ramp_fraction(span, lo) == std::ldexp(1., -65) &&
          gain_ramp_fraction(span, 0) == .5 && gain_ramp_fraction(span, hi) == 1,
          "fractional ramp spans the full signed clock");

    auto data = example();
    auto& adm = object(data, 1);
    std::get<AdmPolarRamp>(adm.initial).end_sample = 0;
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const SampleFraction one_third{max / 3, max};
    const SampleFraction near_one{max - 1, max}, below_near_one{max - 2, max - 1};
    const AdmPolarRamp instant{1, 1, {}, {}, {1, 3}, one_third};
    const AdmPolarRamp short_ramp{2, 2, {}, {}, near_one, below_near_one};
    adm.updates = {instant, short_ramp};
    const auto scene = build(data);
    const auto& object = std::get<MonoObject>(scene->data().elements[1].content);
    check(&motion_at(object, 0) == &object.initial &&
          &motion_at(object, 1) == &object.updates[0] &&
          &motion_at(object, 2) == &object.updates[1],
          "fractional motion updates activate at their integer ceilings");
    for (const auto& update : object.updates) {
        const auto& ramp = std::get<AdmPolarRamp>(update);
        check(gain_ramp_fraction(ramp, ramp.begin_sample - 1) == 0 &&
              gain_ramp_fraction(ramp, ramp.begin_sample) == 1,
              "same-ceiling endpoints hold the final value at the first covered sample");
    }

    adm.updates[1] = AdmPolarRamp{2, 2, {}, {}, below_near_one, near_one};
    check(SceneFrame::create(data).error == FrameError::invalid_motion,
          "same-ceiling endpoint order is exact even when both fractions round to one");
    adm.updates = {instant, AdmPolarRamp{1, 1, {}, {}, {1, 4}, {1, 4}}};
    check(SceneFrame::create(data).error == FrameError::conflicting_update,
          "distinct real updates still require distinct integer activation samples");
}

void invalid_inputs() {
    auto reject = [](auto mutate, FrameError expected) {
        auto data = example();
        mutate(data);
        auto r = SceneFrame::create(data);
        check(r.error == expected && !r.frame, "invalid frame rejected atomically");
    };
    reject([](auto& d){ d.planes[0].samples.pop_back(); }, FrameError::invalid_pcm_length);
    reject([](auto& d){ d.planes[0].samples[0] = std::numeric_limits<float>::quiet_NaN(); }, FrameError::nonfinite_pcm);
    reject([](auto& d){ d.planes[0].id = strings; }, FrameError::duplicate_signal_id);
    reject([](auto& d){ d.elements[0].id = rear; }, FrameError::duplicate_element_id);
    reject([](auto& d){ d.planes[0].id = {}; }, FrameError::invalid_signal_id);
    reject([](auto& d){ d.elements[1].id = {}; }, FrameError::invalid_element_id);
    reject([](auto& d){ object(d).signal = SignalId{82}; }, FrameError::unknown_signal);
    reject([](auto& d){ d.info.sample_rate = 0; }, FrameError::invalid_sample_rate);
    reject([](auto& d){ d.info.start_sample = std::numeric_limits<std::int64_t>::max()-7; }, FrameError::invalid_interval);
    reject([](auto& d){ d.info.codec_valid.end = 1; }, FrameError::invalid_codec_range);
    reject([](auto& d){ d.info.codec_valid.end = 9; }, FrameError::invalid_codec_range);
    reject([](auto& d){ d.info.sample_count = UINT32_MAX; }, FrameError::invalid_pcm_length);
    reject([](auto& d){ std::get<PhysicalRamp>(object(d).updates[0]).begin_sample = -1; }, FrameError::conflicting_update);
    reject([](auto& d){ object(d).updates.push_back(PhysicalRamp{4,5,{},{}}); }, FrameError::conflicting_update);
    reject([](auto& d){ object(d).updates.push_back(PhysicalRamp{1,1,{},{}}); }, FrameError::conflicting_update);
    reject([](auto& d){ std::get<PhysicalRamp>(object(d).initial).first.gain = -1; }, FrameError::invalid_motion);
    reject([](auto& d){ std::get<AdmPolarRamp>(object(d,1).initial).last.azimuth = 190; }, FrameError::invalid_motion);
    reject([](auto& d){ std::get<AdmPolarRamp>(object(d,1).initial).begin_fraction = {0, 0}; },
           FrameError::invalid_motion);
    reject([](auto& d){ std::get<AdmPolarRamp>(object(d,1).initial).end_fraction = {3, 3}; },
           FrameError::invalid_motion);
    reject([](auto& d){ d.blobs[0].bytes.back() |= 1; }, FrameError::invalid_blob);
    reject([](auto& d){ d.blobs[0].bit_count = 17; }, FrameError::invalid_blob);
    reject([](auto& d){ d.blobs[0].source_bit_offset = UINT64_MAX-4; }, FrameError::invalid_blob);
    auto stereo = make_layout(LayoutPreset::stereo);
    reject([&](auto& d){ d.elements[0].content = DirectSpeakers{stereo, {vocal}}; }, FrameError::invalid_bed);
    reject([&](auto& d){ d.elements[0].content = DirectSpeakers{stereo, {vocal,SignalId{42}}}; }, FrameError::unknown_signal);
    for (const auto pair : {std::pair{SpeakerRole::surround_left, SpeakerRole::side_left},
                            std::pair{SpeakerRole::side_right, SpeakerRole::surround_right}}) {
        DirectSpeakers bed{{{pair.first, {}, 0}, {pair.second, {}, 0}}, {vocal, strings}};
        auto data = example();
        data.elements[0].content = bed;
        check(static_cast<bool>(SceneFrame::create(data)), "distinct as-labelled source identities");
        bed.surround_reference = SurroundReference::side_pair;
        reject([&](auto& d){ d.elements[0].content = bed; }, FrameError::invalid_bed);
    }
    reject([&](auto& d){ d.elements[0].content = DirectSpeakers{
        stereo, {vocal, strings}, static_cast<SurroundReference>(2)}; }, FrameError::invalid_bed);
}

// HOA components keep their signals, orders, degrees and normalisation; the
// ACN helper gives the order and degree of a channel number.
void hoa() {
    const auto high = hoa_acn_component(vocal, 1u << 31);
    const auto last = hoa_acn_component(vocal, UINT32_MAX);
    check(high.order == 46340 && high.degree == 41708, "ACN above signed range");
    check(last.order == 65535 && last.degree == 65535, "last ACN");
    check(hoa_acn_component(vocal, 0).order == 0 && hoa_acn_component(vocal, 0).degree == 0, "ACN 0 is W");
    check(hoa_acn_component(vocal, 1).order == 1 && hoa_acn_component(vocal, 1).degree == -1, "ACN 1 is Y");
    check(hoa_acn_component(vocal, 3).order == 1 && hoa_acn_component(vocal, 3).degree == 1, "ACN 3 is X");
    check(hoa_acn_component(vocal, 15).order == 3 && hoa_acn_component(vocal, 15).degree == 3, "ACN 15");
    check(hoa_acn_component(vocal, 224).order == 14 && hoa_acn_component(vocal, 224).degree == 14, "ACN 224");
    auto data = example();
    data.elements[0].content = HoaScene{{{vocal, 0, 0}, {strings, 1, -1}}, HoaNormalization::n3d, {}};
    auto made = SceneFrame::create(data);
    check(static_cast<bool>(made), "HOA element accepted");
    const auto& kept = std::get<HoaScene>(made.frame->data().elements[0].content);
    check(kept.components.size() == 2 && kept.components[1].signal == strings && kept.components[1].order == 1 &&
              kept.components[1].degree == -1 && kept.normalization == HoaNormalization::n3d,
          "HOA components kept");
    auto reject = [&](HoaScene scene, FrameError expected = FrameError::invalid_hoa) {
        auto d = example();
        d.elements[0].content = std::move(scene);
        check(SceneFrame::create(d).error == expected, "invalid HOA element rejected");
    };
    reject({});
    reject({{{vocal, 1, 2}}});
    reject({{{vocal, 1, -2}}});
    reject({{{vocal, 32, 0}}});
    reject({{{vocal, 1, 0}, {strings, 1, 0}}});
    reject({{{vocal, 4, 0}}, HoaNormalization::fuma});
    reject({{{vocal, 0, 0}}, static_cast<HoaNormalization>(3)});
    reject({{{SignalId{42}, 0, 0}}}, FrameError::unknown_signal);
    reject({{{vocal, 0, 0}}, HoaNormalization::sn3d, {{{0, 1, {IamfCurveShape::step, 0, 0, 0, 0}}}}});
    reject({{{vocal, 31, -31}, {strings, 3, 3}}, HoaNormalization::sn3d}, FrameError::none);
}
} // namespace

int main() {
    try {
        ownership();
        retained_writable_aliases();
        role_only_bed();
        bindings();
        beds();
        adm_direct_speaker_metadata();
        timing();
        fractional_timing();
        invalid_inputs();
        hoa();
        std::cout << "Scene frame tests passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
