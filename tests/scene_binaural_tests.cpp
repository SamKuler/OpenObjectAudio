// SPDX-License-Identifier: Apache-2.0
// Headphone rendering of scene frames: each virtual loudspeaker against the
// same direction in the IAMF/OAR binaural path, interaural differences, delay,
// tail, frame division, seek, refusals, and beds, LFE, HOA and diffuse objects.
#include "../src/renderers/scene_binaural.hpp"
#include "ooa/oar_renderer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr std::uint64_t epoch = 7;
constexpr std::uint32_t rate = 48000, filter_tail = 8191;
constexpr SignalId voice{81};
constexpr ElementId singer{19};

using Ears = std::vector<std::vector<float>>;
// The scene carrying samples [start, start + count) of a signal.
using Scene = std::function<SceneFrameData(std::int64_t start, std::uint32_t count)>;

std::unique_ptr<SceneBinauralRenderer> binaural(std::uint32_t block = 256, EarRendererOptions options = {},
                                                std::string_view filters = default_binaural_filter_set) {
    auto setup = SceneBinauralRenderer::create({rate, block, epoch, options, std::string(filters)});
    CHECK(setup.error == RenderError::none && setup.renderer);
    return std::move(setup.renderer);
}

std::vector<float> noise(std::size_t count, std::uint32_t seed) {
    std::vector<float> out(count);
    for (auto& x : out) {
        seed = seed * 1664525u + 1013904223u;
        x = static_cast<float>(double(seed >> 8) / double(1u << 24) - 0.5);
    }
    return out;
}

std::vector<float> impulse(std::size_t count, std::size_t at) {
    std::vector<float> out(count);
    out[at] = 1.0f;
    return out;
}

std::vector<float> slice(const std::vector<float>& signal, std::int64_t start, std::uint32_t count) {
    return {signal.begin() + start, signal.begin() + start + count};
}

SceneFrameData scene(const std::vector<float>& signal, std::int64_t start, std::uint32_t count, SceneElement element) {
    return {{epoch, rate, start, count, {}}, {{voice, slice(signal, start, count)}}, {std::move(element)}, {}};
}

// A still point object.
Scene object(std::vector<float> signal, double azimuth, double elevation = 0, double diffuse = 0) {
    AdmPolarState state{azimuth, elevation};
    state.diffuse = diffuse;
    return [=, signal = std::move(signal)](std::int64_t start, std::uint32_t count) {
        return scene(signal, start, count, {singer, MonoObject{voice, AdmPolarRamp{0, 0, state, state}, {}, {}}});
    };
}

// A bed of one channel.
Scene bed(std::vector<float> signal, SpeakerRole role) {
    return [=, signal = std::move(signal)](std::int64_t start, std::uint32_t count) {
        return scene(signal, start, count, {singer, DirectSpeakers{{{role, {}, 0}}, {voice}}});
    };
}

// A first-order SN3D plane wave in the horizontal plane.
Scene plane_wave(std::vector<float> signal, double azimuth) {
    return [=, signal = std::move(signal)](std::int64_t start, std::uint32_t count) {
        const double a = azimuth * std::numbers::pi / 180;
        const std::array<double, 4> harmonics{1, std::sin(a), 0, std::cos(a)};
        SceneFrameData data{{epoch, rate, start, count, {}}, {}, {}, {}};
        HoaScene hoa;
        for (std::uint32_t k = 0; k < 4; ++k) {
            auto samples = slice(signal, start, count);
            for (auto& x : samples) x = static_cast<float>(x * harmonics[k]);
            data.planes.push_back({SignalId{1001 + k}, std::move(samples)});
            hoa.components.push_back(hoa_acn_component(SignalId{1001 + k}, k));
        }
        data.elements.push_back({ElementId{900}, std::move(hoa)});
        return data;
    };
}

std::shared_ptr<const SceneFrame> frame(const SceneFrameData& data) {
    auto result = SceneFrame::create(data);
    CHECK(result);
    return result.frame;
}

void append(Ears& ears, const RenderResult& result) {
    CHECK(result.error == RenderError::none && result.audio);
    CHECK(result.audio->planes.size() == 2 && result.audio->layout.empty());
    ears.resize(2);
    for (std::size_t e = 0; e < 2; ++e) {
        CHECK(result.audio->planes[e].size() == result.audio->info.sample_count);
        ears[e].insert(ears[e].end(), result.audio->planes[e].begin(), result.audio->planes[e].end());
    }
}

// The output of frames of the given lengths, taken in turn, over
// [start, start + total), followed by the tail.
Ears render(SceneBinauralRenderer& r, const Scene& source, std::uint32_t total,
            const std::vector<std::uint32_t>& lengths = {1024}, std::int64_t start = 0) {
    Ears ears;
    std::size_t next = 0;
    for (std::uint32_t at = 0; at < total;) {
        const auto count = std::min(lengths[next++ % lengths.size()], total - at);
        append(ears, r.process(*frame(source(start + at, count))));
        at += count;
    }
    CHECK(r.pending_tail_samples() == r.tail_samples());
    const auto end = r.flush();
    append(ears, end);
    CHECK(end.audio->info.start_sample == start + total && end.audio->info.sample_count == r.tail_samples());
    CHECK(r.pending_tail_samples() == 0 && r.flush().error == RenderError::drained);
    return ears;
}

// The same without the renderer's delay: sample t answers the input up to t.
Ears response(SceneBinauralRenderer& r, const Scene& source, std::uint32_t total) {
    auto ears = render(r, source, total);
    for (auto& ear : ears) ear.erase(ear.begin(), ear.begin() + r.delay_samples());
    return ears;
}

double energy(std::span<const float> x) {
    double sum = 0;
    for (const float v : x) sum += double(v) * v;
    return sum;
}

double peak(std::span<const float> x) {
    double largest = 0;
    for (const float v : x) largest = std::max(largest, std::abs(double(v)));
    return largest;
}

double largest_difference(std::span<const float> a, std::span<const float> b) {
    CHECK(a.size() == b.size());
    double largest = 0;
    for (std::size_t i = 0; i < a.size(); ++i) largest = std::max(largest, std::abs(double(a[i]) - b[i]));
    return largest;
}

double level_difference(const Ears& ears) { return 10 * std::log10(energy(ears[0]) / energy(ears[1])); }

// Second-order Butterworth low-pass at 48 kHz (bilinear transform).
std::vector<float> low_pass(const std::vector<float>& x, double cutoff) {
    const double k = std::tan(std::numbers::pi * cutoff / rate), q = std::sqrt(0.5);
    const double norm = 1 / (1 + k / q + k * k);
    const double b0 = k * k * norm, a1 = 2 * (k * k - 1) * norm, a2 = (1 - k / q + k * k) * norm;
    std::vector<float> y(x.size());
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double v = b0 * x[i] + 2 * b0 * x1 + b0 * x2 - a1 * y1 - a2 * y2;
        x2 = x1, x1 = x[i], y2 = y1, y1 = v;
        y[i] = static_cast<float>(v);
    }
    return y;
}

// The lag of the right ear behind the left with the largest correlation below
// 1 kHz, where time differences carry the direction, within one millisecond.
int time_difference(const Ears& ears) {
    const auto left = low_pass(ears[0], 1000), right = low_pass(ears[1], 1000);
    int best = 0;
    double largest = -1;
    for (int lag = -48; lag <= 48; ++lag) {
        double sum = 0;
        for (std::size_t i = 48; i + 48 < left.size(); ++i) sum += double(left[i]) * right[i + std::size_t(lag + 48) - 48];
        if (sum > largest) largest = sum, best = lag;
    }
    return best;
}

void setup() {
    using Error = RenderError;
    CHECK(SceneBinauralRenderer::create({44100, 256, epoch, {}}).error == Error::invalid_sample_rate);
    for (const std::uint32_t block : {0u, 31u, 16385u})
        CHECK(SceneBinauralRenderer::create({rate, block, epoch, {}}).error == Error::invalid_block_length);
    for (const std::uint32_t block : {32u, 441u, 16384u}) {
        const auto r = binaural(block);
        CHECK(r->delay_samples() == block - 1 && r->tail_samples() == filter_tail + block - 1);
        CHECK(r->pending_tail_samples() == 0);
    }
    SceneBinauralConfig unknown;
    unknown.filters = "oar-Ambient";
    CHECK(SceneBinauralRenderer::create(unknown).error == Error::unknown_binaural_filters);
    CHECK(binaural(256, {}, "oar-direct")->tail_samples() == 255 + 255);
    CHECK(binaural(256, {}, "oar-reverberant")->tail_samples() == 8191 + 255);
    const auto diffuse = binaural(256, {.decorrelate = true});
    CHECK(diffuse->delay_samples() == 255 + 255 && diffuse->tail_samples() == filter_tail + 511 + 255);
}

// The IAMF/OAR binaural path's response to an object in the direction.
Ears oar_object(const std::vector<float>& signal, double azimuth, double elevation) {
    constexpr std::uint32_t block = 480;
    IamfElementInfo info;
    info.id = 10;
    info.type = IamfElementType::object_based;
    info.channels = 1;
    info.sample_rate = rate;
    info.samples_per_frame = block;
    info.mix_gain_parameter_id = 30;
    info.position_parameter_id = 40;
    OarDiagnostic diagnostic;
    auto renderer = OarRenderer::create({OarTarget::binaural, rate, block}, std::span(&info, 1), diagnostic);
    CHECK(renderer);
    Ears ears(2), out;
    for (std::uint32_t at = 0; at < signal.size(); at += block) {
        const auto parameter = [&](std::uint32_t id, IamfParameterType type, std::array<double, 3> value) {
            IamfSubblock s;
            s.begin_sample = s.block_start_sample = at;
            s.end_sample = at + block;
            s.duration_ticks = block;
            s.count = 1;
            for (std::size_t c = 0; c < 3; ++c) s.values[0][c] = {value[c], value[c], 0, 0};
            IamfParameter p;
            p.id = id;
            p.rate = rate;
            p.type = type;
            p.subblocks.push_back(s);
            return p;
        };
        IamfFrame f;
        f.unit = at / block;
        f.info = {0, rate, at, block, {}};
        IamfElementFrame e;
        e.element_id = 10;
        e.planes.push_back({iamf_signal_id(10, 0), slice(signal, at, block)});
        e.mix_gain = parameter(30, IamfParameterType::mix_gain, {0, 0, 0});
        e.position = parameter(40, IamfParameterType::polar, {azimuth, elevation, 1});
        f.elements.push_back(std::move(e));
        CHECK(renderer->render(f, out) == OarStatus::ok);
        for (std::size_t c = 0; c < 2; ++c) ears[c].insert(ears[c].end(), out[c].begin(), out[c].end());
    }
    CHECK(renderer->drain(out) == OarStatus::ok);
    for (std::size_t c = 0; c < 2; ++c) ears[c].insert(ears[c].end(), out[c].begin(), out[c].end());
    return ears;
}

// A bed channel of each virtual loudspeaker, and an object in its direction,
// reach the ears as the same direction does in the IAMF/OAR path.
void virtual_loudspeakers() {
    const auto signal = noise(1920, 29);
    const auto layout = SceneBinauralRenderer::virtual_layout();
    CHECK(layout.size() == 16 && validate_layout(layout));
    double worst_bed = 0, worst_object = 0;
    for (const auto& speaker : layout) {
        const bool lfe = speaker.role == SpeakerRole::lfe;
        const double azimuth = lfe ? 0 : speaker.position->azimuth, elevation = lfe ? -30 : speaker.position->elevation;
        const auto expected = oar_object(signal, azimuth, elevation);
        const auto channel = response(*binaural(480), bed(signal, speaker.role), 1920);
        const double loudest = std::max(peak(expected[0]), peak(expected[1]));
        CHECK(loudest > 0.01);
        for (std::size_t e = 0; e < 2; ++e)
            worst_bed = std::max(worst_bed, largest_difference(channel[e], expected[e]) / loudest);
        if (lfe) continue;
        const auto point = response(*binaural(480), object(signal, azimuth, elevation), 1920);
        for (std::size_t e = 0; e < 2; ++e)
            worst_object = std::max(worst_object, largest_difference(point[e], expected[e]) / loudest);
    }
    std::cout << "virtual loudspeakers against the IAMF/OAR path, relative to the peak: beds " << worst_bed
              << ", objects " << worst_object << '\n';
    CHECK(worst_bed <= 1e-5 && worst_object <= 1e-5);
}

// Bed channels without a virtual loudspeaker of their role: objects at their
// own or nominal direction, with the bed's gains and beside its other channels.
void bed_channels_without_loudspeakers() {
    using R = SpeakerRole;
    const auto signal = noise(1920, 31);
    const auto expect = [&](const Scene& source, const Scene& reference) {
        CHECK(render(*binaural(), source, 1920) == render(*binaural(), reference, 1920));
    };
    expect(bed(signal, R::surround_left), object(signal, 110));
    expect(bed(signal, R::surround_right), object(signal, -110));
    expect(bed(signal, R::back_centre), object(signal, 180));
    expect(bed(signal, R::front_left_of_centre), object(signal, 15));
    expect(bed(signal, R::front_right_of_centre), object(signal, -15));
    expect(bed(signal, R::top_front_centre), object(signal, 0, 45));
    expect(bed(signal, R::top_rear_centre), object(signal, 180, 45));
    expect(bed(signal, R::top_centre), object(signal, 0, 90));
    expect(bed(signal, R::top_middle_left), object(signal, 90, 45));
    expect(bed(signal, R::top_middle_right), object(signal, -90, 45));
    expect(bed(signal, R::lfe2), bed(signal, R::lfe));
    const auto with_element = [&](SceneElement element) {
        return Scene([=](std::int64_t start, std::uint32_t count) { return scene(signal, start, count, element); });
    };
    expect(with_element({singer, DirectSpeakers{{{R::custom, PolarPosition{-75, 20, 2}, 4}}, {voice}}}),
           object(signal, -75, 20));
    expect(with_element({singer, DirectSpeakers{{{R::surround_direct_left, PolarPosition{100, 0, 1}, 0}}, {voice}}}),
           object(signal, 100));
    // surround_left of a side pair is the side loudspeaker.
    expect(with_element({singer, DirectSpeakers{{{R::surround_left, {}, 0}}, {voice}, SurroundReference::side_pair}}),
           bed(signal, R::side_left));

    // A 5.1 bed under a gain: the sum of its channels rendered alone.
    const IamfGainTrack gain{{0, 100000, {IamfCurveShape::step, -6, -6, 0, 0}}};
    const std::array<R, 6> roles{R::front_left, R::front_right, R::centre, R::lfe, R::surround_left, R::surround_right};
    Ears sum;
    for (std::size_t c = 0; c <= roles.size(); ++c) {
        const Scene source = [&](std::int64_t start, std::uint32_t count) {
            SceneFrameData data{{epoch, rate, start, count, {}}, {}, {}, {}};
            DirectSpeakers channels;
            for (std::size_t k = 0; k < roles.size(); ++k) {
                if (c < roles.size() && k != c) continue;
                data.planes.push_back({SignalId{k + 1}, slice(noise(1920, static_cast<std::uint32_t>(40 + k)), start, count)});
                channels.layout.push_back({roles[k], {}, 0});
                channels.signals.push_back(SignalId{k + 1});
            }
            channels.iamf_gains = {gain};
            data.elements.push_back({ElementId{UINT64_MAX}, std::move(channels)});
            return data;
        };
        const auto ears = render(*binaural(), source, 1920);
        if (c == 0) {
            sum = ears;
        } else if (c < roles.size()) {
            for (std::size_t e = 0; e < 2; ++e)
                for (std::size_t n = 0; n < sum[e].size(); ++n) sum[e][n] += ears[e][n];
        } else {
            for (std::size_t e = 0; e < 2; ++e) CHECK(largest_difference(ears[e], sum[e]) <= 2e-6 * peak(sum[e]));
        }
    }

    // A role without a nominal direction, and no position: refused by element.
    auto r = binaural();
    const auto missing = r->process(*frame(bed(signal, R::surround_direct_right)(0, 480)));
    CHECK(missing.error == RenderError::missing_speaker && missing.element == singer && !missing.audio);
    CHECK(render(*r, object(signal, 10), 1920) == render(*binaural(), object(signal, 10), 1920));
}

// Monitor a rendered custom bus as a positioned bed. At the sides each
// sample reaches exactly one feed, at the front both receive equal power.
void custom_bus_monitor() {
    const SpeakerLayout target{{SpeakerRole::custom, PolarPosition{-90, 0, 2}, 7},
                               {SpeakerRole::custom, PolarPosition{90, 0, 3}, 13}};
    auto speakers = EarRenderer::create(target, rate, epoch, {.adapt_bed = true}).renderer;
    auto monitor = SceneBinauralRenderer::create({.epoch = epoch, .retain_bed_history = true}).renderer;
    CHECK(speakers && monitor);
    auto reference = binaural();
    const auto signal = noise(1027, 19);
    const SignalId right{12}, left{14};
    Ears actual, expected;
    std::uint32_t start = 0;
    struct Step { std::uint32_t end; double azimuth; float right, left; };
    const auto half = std::sqrt(.5f);
    for (const auto& step : {Step{517, 90, 0, 1}, Step{731, 0, half, half}, Step{1027, -90, 1, 0}}) {
        const auto source = object(signal, step.azimuth)(start, step.end - start);
        auto result = speakers->process(*frame(source));
        CHECK(result.audio);
        const auto& bus = *result.audio;
        auto input = SceneFrameData{bus.info, {{right, bus.planes[0]}, {left, bus.planes[1]}},
                                    {{singer, DirectSpeakers{bus.layout, {right, left}}}}};
        append(actual, monitor->process(*frame(input)));
        if (!start) {
            monitor = monitor->clone(epoch);
            CHECK(monitor);
        }
        input.elements[0].content = DirectSpeakers{{{SpeakerRole::side_right}, {SpeakerRole::side_left}}, {right, left}};
        for (auto& plane : input.planes) {
            plane.samples = source.planes[0].samples;
            for (auto& v : plane.samples) v *= plane.id == left ? step.left : step.right;
        }
        append(expected, reference->process(*frame(input)));
        start = step.end;
    }
    append(actual, monitor->flush());
    append(expected, reference->flush());
    for (unsigned ear = 0; ear < 2; ++ear)
        CHECK(peak(expected[ear]) > 0 && largest_difference(actual[ear], expected[ear]) <= 1e-5 * peak(expected[ear]));
}

// Interaural level and low-frequency time differences of noise.
void directions() {
    const auto signal = noise(9600, 11);
    std::cout << "azimuth | elevation | left over right (dB) | right ear lag (samples)\n";
    struct Case {
        double azimuth, elevation;
    };
    double previous_level = 0;
    int previous_time = 0;
    for (const Case c : {Case{90, 0}, Case{-90, 0}, Case{45, 0}, Case{-45, 0}, Case{20, 0}, Case{-20, 0}, Case{120, 20},
                         Case{-120, 20}, Case{0, 0}, Case{180, 0}, Case{0, 45}}) {
        const auto ears = response(*binaural(), object(signal, c.azimuth, c.elevation), 9600);
        const double level = level_difference(ears);
        const int time = time_difference(ears);
        std::cout << c.azimuth << " | " << c.elevation << " | " << level << " | " << time << '\n';
        if (c.azimuth == 0 || c.azimuth == 180) {
            CHECK(std::abs(level) < 1 && std::abs(time) <= 1);
            continue;
        }
        // Louder and earlier at the nearer ear; the mirrored source swaps the ears.
        const int side = c.azimuth > 0 ? 1 : -1;
        CHECK(side * level > 3 && side * time >= 6 && side * time <= 45);
        if (side < 0) CHECK(std::abs(level + previous_level) < 0.5 && std::abs(time + previous_time) <= 1);
        previous_level = level;
        previous_time = time;
    }
}

// Nothing precedes the input by more than the declared delay, whatever the
// block length, and the response ends with the declared tail.
void delay_and_tail() {
    constexpr std::uint32_t total = 4096;
    const auto first = response(*binaural(32), object(impulse(total, 1500), 45), total);
    for (const std::uint32_t block : {32u, 441u, 2048u}) {
        const auto ears = response(*binaural(block), object(impulse(total, 1500), 45), total);
        const double loudest = std::max(peak(ears[0]), peak(ears[1]));
        for (std::size_t e = 0; e < 2; ++e) {
            CHECK(ears[e].size() == total + filter_tail);
            CHECK(largest_difference(ears[e], first[e]) <= 1e-6 * loudest);
            // Rounding of the FFT convolution only, 120 dB down.
            CHECK(peak(std::span(ears[e]).first(1500)) <= 1e-6 * loudest);
            CHECK(peak(std::span(ears[e]).subspan(1500, 480)) > 0.05 * loudest);
        }
    }
    // An impulse in the last sample: the tail is the output for silence, and
    // the silence after it stays silent.
    const auto signal = impulse(1000 + 12000, 999);
    auto ended = binaural(), continued = binaural();
    const auto flushed = render(*ended, object(signal, 110), 1000);
    const auto silent = render(*continued, object(signal, 110), 13000);
    const std::size_t end = 1000 + ended->tail_samples();
    for (std::size_t e = 0; e < 2; ++e) {
        const auto all = std::span(silent[e]);
        CHECK(flushed[e].size() == end && std::ranges::equal(flushed[e], all.first(end)));
        std::cout << "ear " << e << ": peak " << peak(all) << ", last 256 samples of the tail " << peak(all.subspan(end - 256, 256))
                  << ", after it " << peak(all.subspan(end)) << '\n';
        CHECK(peak(all.subspan(end - 256, 256)) > 0 && peak(all.subspan(end)) <= 1e-6 * peak(all));
    }
}

void output_gain_history() {
    struct Block { std::uint32_t end; float gain; SpeakerRole role; };
    constexpr std::array blocks{Block{517, .25f, SpeakerRole::front_right},
                                Block{780, 2.f, SpeakerRole::front_right},
                                Block{937, .5f, SpeakerRole::surround_left}};
    const auto signal = noise(blocks.back().end, 73);
    auto live = SceneBinauralRenderer::create({.epoch = epoch, .retain_bed_history = true}).renderer;
    CHECK(live);
    auto control = binaural();
    std::unique_ptr<SceneBinauralRenderer> resumed;
    // A checkpoint with a partly filled 256-sample block retains the gain
    // of the old samples. Only the new samples use the next two-ear gain.
    std::uint32_t start = 0;
    for (const auto& [end, gain, role] : blocks) {
        const std::vector<OutputGain> levels{{1, .125}, {2, gain}, {15, .75}};
        // Cover both the direct virtual feed and a bed channel that needs
        // conversion to a positioned object. The first frame also has trim.
        auto source = bed(signal, role)(start, end - start);
        if (!start) source.info.codec_valid.begin = 17;
        const auto input = SceneFrame::create(source, {}, levels);
        CHECK(input);
        const auto got = live->process(*input.frame);
        CHECK(got.audio);
        if (!start) {
            resumed = live->clone(epoch + 1);
            CHECK(resumed);
        } else {
            source.info.epoch = epoch + 1;
            const auto replay = SceneFrame::create(source, {}, levels);
            CHECK(replay);
            const auto copy = resumed->process(*replay.frame);
            CHECK(copy.audio && copy.audio->planes == got.audio->planes);
            source.info.epoch = epoch;
        }
        for (auto& x : source.planes[0].samples) x *= gain;
        const auto expected = control->process(*frame(source));
        CHECK(expected.audio && got.audio->planes == expected.audio->planes);
        start = end;
    }
    const auto tail = live->flush(), copy = resumed->flush(), expected = control->flush();
    CHECK(tail.audio && copy.audio && expected.audio && copy.audio->info.epoch == epoch + 1);
    CHECK(tail.audio->info.start_sample == start && tail.audio->info.sample_count == live->tail_samples());
    CHECK(tail.audio->planes == expected.audio->planes && copy.audio->planes == expected.audio->planes);
    CHECK(peak(expected.audio->planes[0]) > 0 && peak(expected.audio->planes[1]) > 0);
}

// The division into frames changes no sample.
void frame_division() {
    const auto signal = noise(5000, 5);
    const auto source = object(signal, -60, 10, 0.5);
    const EarRendererOptions options{.decorrelate = true};
    const auto whole = render(*binaural(256, options), source, 5000, {5000});
    for (const auto& lengths : {std::vector<std::uint32_t>{256}, {1024}, {1}, {1000, 37, 1, 255, 257, 700}})
        CHECK(render(*binaural(256, options), source, 5000, lengths) == whole);
}

void lifecycle() {
    const auto signal = noise(9600, 21);
    const auto source = object(signal, -30);
    // Keep the complete response on the signed sample clock. A rejection
    // leaves the first sample and the filter state available for retry.
    auto edge = binaural();
    auto at_end = source(0, 1);
    at_end.info.start_sample = INT64_MAX - edge->tail_samples();
    CHECK(edge->process(*frame(at_end)).error == RenderError::invalid_block_length);
    CHECK(edge->pending_tail_samples() == 0);
    --at_end.info.start_sample;
    CHECK(edge->process(*frame(at_end)).audio);
    const auto tail = edge->flush();
    CHECK(tail.audio && tail.audio->info.start_sample + tail.audio->info.sample_count == INT64_MAX);
    // A reset in mid-block and a seek: as a new instance from there.
    auto r = binaural();
    CHECK(r->process(*frame(source(0, 1000))).audio);
    r->reset(epoch);
    CHECK(r->pending_tail_samples() == 0);
    const auto expected = render(*binaural(), source, 3000, {700}, 5760);
    CHECK(render(*r, source, 3000, {700}, 5760) == expected);
    // Drained until reset.
    CHECK(r->process(*frame(source(8760, 100))).error == RenderError::drained);
    r->reset(epoch);
    CHECK(render(*r, source, 3000, {700}, 5760) == expected);

    // Refused frames leave the renderer as it was.
    auto refused = binaural();
    Ears ears;
    append(ears, refused->process(*frame(source(0, 700))));
    auto stale = source(700, 700);
    stale.info.epoch = epoch + 1;
    CHECK(refused->process(*frame(stale)).error == RenderError::epoch_mismatch);
    auto slow = source(700, 700);
    slow.info.sample_rate = 44100;
    CHECK(refused->process(*frame(slow)).error == RenderError::sample_rate_mismatch);
    CHECK(refused->process(*frame(source(1400, 700))).error == RenderError::discontinuity);
    const auto diffuse = refused->process(*frame(object(signal, 0, 0, 1)(700, 700)));
    CHECK(diffuse.error == RenderError::diffuse_without_decorrelation && diffuse.element == singer && !diffuse.audio);
    append(ears, refused->process(*frame(source(700, 700))));
    append(ears, refused->flush());
    CHECK(ears == render(*binaural(), source, 1400, {700}));

    // Without a frame there is no tail; drain discards it.
    auto empty = binaural();
    const auto none = empty->flush();
    CHECK(none.error == RenderError::none && !none.audio && empty->flush().error == RenderError::drained);
    auto discarded = binaural();
    CHECK(discarded->process(*frame(source(0, 100))).audio);
    discarded->drain();
    CHECK(discarded->pending_tail_samples() == 0 && discarded->flush().error == RenderError::drained);

    // An overflow inside the filters is an error until reset.
    auto loud = binaural();
    const auto huge = object(std::vector<float>(512, std::numeric_limits<float>::max()), 30);
    const auto overflow = loud->process(*frame(huge(0, 512)));
    CHECK(overflow.error == RenderError::numeric_overflow && !overflow.audio);
    CHECK(loud->process(*frame(source(512, 512))).error == RenderError::backend_failure);
    CHECK(loud->pending_tail_samples() == 0 && loud->flush().error == RenderError::backend_failure);
    loud->reset(epoch);
    CHECK(render(*loud, source, 3000, {700}, 5760) == expected);
}

// After select_filters() the frames that follow pass the new set and the sound
// before rings out through the old one: the sum of two renderers, each with
// its part of the signal.
void filter_switching() {
    const auto signal = noise(24000, 23);
    const std::vector<std::uint32_t> lengths{700, 37, 1000};
    // Renders frames of those lengths, taking each listed set at its frame.
    struct Selection {
        std::uint32_t sample;
        const char* filters;
    };
    const auto switched = [&](const char* first, const std::vector<Selection>& selections, EarRendererOptions options = {}) {
        auto r = binaural(256, options, first);
        Ears ears;
        std::size_t next = 0, selection = 0;
        for (std::uint32_t at = 0; at < signal.size();) {
            if (selection < selections.size() && selections[selection].sample == at) {
                CHECK(r->select_filters(selections[selection].filters) == RenderError::none);
                CHECK(r->filters().name == selections[selection++].filters);
            }
            auto count = std::min<std::uint32_t>(lengths[next++ % lengths.size()], std::uint32_t(signal.size()) - at);
            if (selection < selections.size()) count = std::min(count, selections[selection].sample - at);
            append(ears, r->process(*frame(object(signal, 50)(at, count))));
            at += count;
        }
        const auto pending = r->pending_tail_samples();
        append(ears, r->flush());
        CHECK(ears[0].size() == signal.size() + pending);
        return ears;
    };
    const auto part = [&](const char* filters, std::uint32_t begin, std::uint32_t end) {
        auto masked = signal;
        std::fill(masked.begin(), masked.begin() + begin, 0.0f);
        std::fill(masked.begin() + end, masked.end(), 0.0f);
        return render(*binaural(256, {}, filters), object(masked, 50), std::uint32_t(masked.size()));
    };
    const auto add = [](Ears a, const Ears& b) {
        for (std::size_t e = 0; e < 2; ++e) {
            a[e].resize(std::max(a[e].size(), b[e].size()));
            for (std::size_t n = 0; n < b[e].size(); ++n) a[e][n] += b[e][n];
        }
        return a;
    };
    // Room to anechoic and back while the room still rings, and long after.
    for (const std::uint32_t back : {2000u, 20000u}) {
        const auto ears = switched("oar-ambient", {{1000, "oar-direct"}, {back, "oar-ambient"}});
        const auto room = add(part("oar-ambient", 0, 1000), part("oar-ambient", back, 24000));
        const auto expected = add(room, part("oar-direct", 1000, back));
        for (std::size_t e = 0; e < 2; ++e)
            CHECK(largest_difference(ears[e], expected[e]) <= 1e-6 * peak(expected[e]));
    }
    // The longer set still rings after the last frame; all three at once.
    auto ears = switched("oar-reverberant", {{20000, "oar-ambient"}, {23000, "oar-direct"}});
    const auto expected = add(add(part("oar-reverberant", 0, 20000), part("oar-ambient", 20000, 23000)),
                              part("oar-direct", 23000, 24000));
    CHECK(ears[0].size() == 23000 + 8191 + 255);
    for (std::size_t e = 0; e < 2; ++e) {
        for (std::size_t n = ears[e].size(); n < expected[e].size(); ++n)
            CHECK(std::abs(expected[e][n]) <= 1e-6 * peak(expected[e]));
        CHECK(largest_difference(ears[e], std::span(expected[e]).first(ears[e].size())) <= 1e-6 * peak(expected[e]));
    }
    // The old direct delay and diffuse FIR keep feeding their own set
    // across a mid-block change, including the complete tail.
    const EarRendererOptions decorrelated{.decorrelate = true};
    for (double diffuse : {0.0, 0.6}) {
        const auto pulse = impulse(1024, 799);
        const auto before = object(pulse, 50, 0, diffuse);
        auto switched = binaural(256, decorrelated);
        Ears got;
        append(got, switched->process(*frame(before(0, 800))));
        CHECK(switched->select_filters("oar-direct") == RenderError::none);
        append(got, switched->process(*frame(before(800, 224))));
        append(got, switched->flush());
        const auto expected = render(*binaural(256, decorrelated), before, 800);
        CHECK(got[0].size() == expected[0].size());
        for (unsigned e = 0; e < 2; ++e)
            CHECK(largest_difference(got[e], expected[e]) <= 1e-6 * peak(expected[e]));
    }
    // A short filter may have received enough silence to ring out before
    // even its first block has been rendered. Keep the partial block.
    auto short_input = object(impulse(256, 0), 0);
    auto partial = binaural(1024, {}, "oar-direct");
    Ears first;
    append(first, partial->process(*frame(short_input(0, 1))));
    CHECK(partial->select_filters("oar-ambient") == RenderError::none);
    append(first, partial->process(*frame(short_input(1, 255))));
    append(first, partial->flush());
    auto fixed = render(*binaural(1024, {}, "oar-direct"), short_input, 256);
    for (unsigned ear = 0; ear < 2; ++ear)
        CHECK(peak(fixed[ear]) > 0 && largest_difference(std::span(first[ear]).first(fixed[ear].size()),
                                                        fixed[ear]) < 1e-6);
    // Selecting filters at EOF affects only the next accepted input.
    auto at_end = binaural(256, {}, "oar-direct");
    CHECK(at_end->process(*frame(object(signal, 50)(0, 500))).audio);
    CHECK(at_end->select_filters("oar-ambient") == RenderError::none);
    CHECK(at_end->pending_tail_samples() == 510);
    CHECK(at_end->flush().audio->info.sample_count == 510);
    // The sets differ by far more than that.
    CHECK(largest_difference(part("oar-ambient", 0, 24000)[0], part("oar-reverberant", 0, 24000)[0]) > 1e-3);

    // The selection holds across reset and before the first frame; an unknown
    // name changes nothing.
    const auto source = object(signal, 50);
    const auto direct = render(*binaural(256, {}, "oar-direct"), source, 3000);
    auto r = binaural();
    CHECK(r->select_filters("oar-direct") == RenderError::none);
    CHECK(render(*r, source, 3000) == direct);
    r->reset(epoch);
    CHECK(r->select_filters("none") == RenderError::unknown_binaural_filters && r->filters().name == "oar-direct");
    CHECK(render(*r, source, 3000) == direct);
    CHECK(r->select_filters("oar-reverberant") == RenderError::none);
    r->reset(epoch);
    CHECK(render(*r, source, 3000) == render(*binaural(256, {}, "oar-reverberant"), source, 3000));
}

// Two physical objects exchange front speakers as the ear filters change.
// The original filter is reselected while both responses are still ringing.
void smoothed_objects_across_filters() {
    constexpr std::uint32_t change = 1023, back = change + 311, total = 3072, trim = 59;
    constexpr std::array<double, 2> lambda{.9999, .999};
    constexpr std::array ids{singer, ElementId{71}};
    constexpr std::array signals{voice, SignalId{82}};
    const std::array pcm{noise(total, 37), noise(total, 43)};
    const std::array positions{ObjectState{*to_cartesian({30, 0, 1})}, ObjectState{*to_cartesian({-30, 0, 1})}};
    const DirectSpeakers stereo{make_layout(LayoutPreset::stereo), {signals[0], signals[1]},
                                SurroundReference::as_labelled, {}};

    // Closed-form unit-step responses. The gains advance over the trimmed
    // prefix even though its waveform is silent at the filter input.
    std::array feeds{std::vector<float>(total), std::vector<float>(total)};
    for (std::size_t i = 0; i < 2; ++i) {
        for (std::uint32_t n = trim; n < total; ++n) {
            const auto first = std::min(n + 1, change);
            const double decay = std::pow(lambda[i], n + 1 - first);
            const double original = (1 - std::pow(lambda[i], first)) * decay;
            feeds[i][n] += static_cast<float>(pcm[i][n] * original);
            feeds[1 - i][n] += static_cast<float>(pcm[i][n] * (1 - decay));
        }
    }

    for (const bool decorrelate : {false, true}) {
        auto objects = SceneBinauralRenderer::create({.epoch = epoch, .options = {.decorrelate = decorrelate},
                                                      .retain_bed_history = true}).renderer;
        CHECK(objects);
        auto speakers = binaural(256, {.decorrelate = decorrelate});
        std::unique_ptr<SceneBinauralRenderer> resumed;
        Ears actual, expected;
        std::uint32_t start = 0;
        for (const auto end : {change, back, total}) {
            const auto* filters = start == change ? "oar-direct" : "oar-ambient";
            CHECK(objects->select_filters(filters) == RenderError::none);
            CHECK(speakers->select_filters(filters) == RenderError::none);
            if (start) {
                // A partially filled block, with the previous frame panned
                // by a different set. Drop the seek point before resuming.
                auto checkpoint = objects->clone(epoch + 1);
                CHECK(checkpoint);
                resumed = checkpoint->clone(epoch + 2);
                CHECK(resumed && resumed->pending_tail_samples() == objects->pending_tail_samples());
                CHECK(resumed->delay_samples() == objects->delay_samples() && resumed->filters().name == filters);
            }
            const FrameInfo info{epoch, rate, start, end - start, {}};
            SceneFrameData source{info, {}, {}, {}}, reference{info, {}, {{singer, stereo}}, {}};
            if (start == 0) source.info.codec_valid.begin = trim;
            // Signal IDs follow the target speakers. Only the element IDs
            // follow the objects through the change in direction and order.
            for (std::size_t c = 0; c < 2; ++c) {
                const auto i = start < change ? c : 1 - c;
                source.planes.push_back({signals[c], slice(pcm[i], start, info.sample_count)});
                const PhysicalRamp step{start, start, positions[c], positions[c]};
                source.elements.push_back({ids[i], MonoObject{signals[c], step, {}, {}}});
                reference.planes.push_back({signals[c], slice(feeds[c], start, info.sample_count)});
            }
            const auto input = SceneFrame::create(source, ObjectSmoothing{{ids[0], lambda[0]}, {ids[1], lambda[1]}});
            CHECK(input);
            const auto block = objects->process(*input.frame);
            append(actual, block);
            if (resumed) {
                source.info.epoch = epoch + 2;
                const auto replay = SceneFrame::create(source, input.frame->smoothing());
                CHECK(replay);
                const auto result = resumed->process(*replay.frame);
                CHECK(result.audio && result.audio->planes == block.audio->planes);
            }
            append(expected, speakers->process(*frame(reference)));
            start = end;
        }
        const auto tail = objects->flush();
        append(actual, tail);
        // Resume a second time after advancing the restored filter ring.
        auto from_replay = resumed->clone(epoch + 3);
        CHECK(from_replay);
        const auto rest = resumed->flush();
        CHECK(rest.audio && rest.audio->info.epoch == epoch + 2 && rest.audio->planes == tail.audio->planes);
        const auto second_tail = from_replay->flush();
        CHECK(second_tail.audio && second_tail.audio->planes == tail.audio->planes);
        CHECK(!resumed->clone(epoch));
        resumed->reset(epoch);
        CHECK(resumed->add_head_pose(0, {}) == RenderError::none && !resumed->clone(epoch + 1));
        CHECK(!speakers->clone(epoch + 1));
        append(expected, speakers->flush());
        for (std::size_t e = 0; e < 2; ++e) {
            CHECK(expected[e].size() == total + speakers->tail_samples() && peak(expected[e]) > 0);
            CHECK(largest_difference(actual[e], expected[e]) <= 2e-6 * peak(expected[e]));
        }
    }
}

HeadPose times(const HeadPose& p, const HeadPose& q) {
    return {p.w * q.w - p.x * q.x - p.y * q.y - p.z * q.z, p.w * q.x + p.x * q.w + p.y * q.z - p.z * q.y,
            p.w * q.y - p.x * q.z + p.y * q.w + p.z * q.x, p.w * q.z + p.x * q.y - p.y * q.x + p.z * q.w};
}
// Degrees to the left, then up, then towards the right shoulder.
HeadPose pose(double yaw, double pitch = 0, double roll = 0) {
    const auto half = [](double degrees) { return degrees * std::numbers::pi / 360; };
    return times(times({std::cos(half(yaw)), 0, 0, std::sin(half(yaw))}, {std::cos(half(pitch)), std::sin(half(pitch)), 0, 0}),
                 {std::cos(half(roll)), 0, std::sin(half(roll)), 0});
}

// A rendered 7.1.4 bed enters the same virtual loudspeakers as the
// corresponding scene channels, including LFE and both surround pairs.
void rendered_beds() {
    using R = SpeakerRole;
    SpeakerLayout layout;
    for (const auto role : {R::front_left, R::front_right, R::centre, R::lfe, R::side_left, R::side_right,
                            R::rear_left, R::rear_right, R::top_front_left, R::top_front_right,
                            R::top_rear_left, R::top_rear_right})
        layout.push_back({role, {}, 0});
    SceneBinauralConfig config;
    config.epoch = epoch;
    config.rendered_bed = true;
    auto r = SceneBinauralRenderer::create(config).renderer;
    CHECK(r && r->delay_samples() == 255);
    const auto signal = noise(513, 11);
    for (std::size_t i = 0; i < layout.size(); ++i) {
        RenderedAudio input{{epoch, rate, 0, 513, {}}, layout, {}};
        input.planes.resize(layout.size(), std::vector<float>(513));
        input.planes[i] = signal;
        if (i % 2) {
            std::ranges::reverse(input.layout);
            std::ranges::reverse(input.planes);
        }
        Ears ears;
        append(ears, r->process_bed(std::move(input)));
        append(ears, r->flush());
        CHECK(peak(ears[0]) > 0 && peak(ears[1]) > 0);
        CHECK(ears == render(*binaural(), bed(signal, layout[i].role), 513));
        r->reset(epoch);
    }

    // One 1536-sample JOC interval and its 1152-sample reconstruction
    // tail. The reference contains only the valid media samples, [0,1536).
    // The head turns across the origin and the filter changes mid-block.
    auto reference = binaural();
    for (auto* renderer : {r.get(), reference.get()}) {
        CHECK(renderer->add_head_pose(-577, pose(-40)) == RenderError::none);
        CHECK(renderer->add_head_pose(1536, pose(70, 20)) == RenderError::none);
    }
    Ears actual, expected;
    for (const FrameInfo info : {FrameInfo{epoch, rate, -577, 601, {577, 601}},
                                 {epoch, rate, 24, 935, {0, 935}},
                                 {epoch, rate, 959, 1, {0, 1}},
                                 {epoch, rate, 960, 640, {0, 576}},
                                 {epoch, rate, 1600, 511, {0, 0}}}) {
        if (info.start_sample == 960) {
            CHECK(r->select_filters("oar-direct") == RenderError::none);
            CHECK(reference->select_filters("oar-direct") == RenderError::none);
        }
        RenderedAudio input{info, layout, {}};
        SceneFrameData data{info, {}, {}, {}};
        data.info.codec_valid = {};
        DirectSpeakers channels;
        channels.layout = layout;
        for (std::size_t i = 0; i < layout.size(); ++i) {
            const auto id = SignalId{i + 1};
            auto samples = noise(info.sample_count, static_cast<std::uint32_t>(i + 50));
            input.planes.push_back(samples);
            for (std::uint32_t n = 0; n < info.sample_count; ++n)
                if (info.start_sample + n < 0 || info.start_sample + n >= 1536) samples[n] = 0;
            data.planes.push_back({id, std::move(samples)});
            channels.signals.push_back(id);
        }
        data.elements.push_back({singer, std::move(channels)});
        CHECK(r->check_frame(info) == RenderError::none);
        const auto result = r->process_bed(std::move(input));
        append(actual, result);
        CHECK(result.audio->info.start_sample == info.start_sample && result.audio->info.sample_count == info.sample_count);
        CHECK(result.audio->info.codec_valid.begin == info.codec_valid.begin &&
              result.audio->info.codec_valid.end == info.codec_valid.end);
        append(expected, reference->process(*frame(data)));
    }
    CHECK(r->pending_tail_samples() == filter_tail + r->delay_samples() - 1151);
    const auto tail = r->flush();
    append(actual, tail);
    append(expected, reference->flush());
    CHECK(tail.audio->info.start_sample == 2111 && peak(tail.audio->planes[0]) > 0);
    CHECK(actual == expected && r->pending_tail_samples() == 0);
    CHECK(r->flush().error == RenderError::drained);
}

// With the head turned, a loudspeaker sounds as the one in its direction from
// the head does with the head straight.
void still_head() {
    using R = SpeakerRole;
    const auto signal = noise(1920, 37);
    const auto turned = [&](R role, const HeadPose& p, std::string_view filters = default_binaural_filter_set) {
        auto r = binaural(256, {}, filters);
        CHECK(r->add_head_pose(0, p) == RenderError::none);
        return render(*r, bed(signal, role), 1920, {700, 37, 1000});
    };
    const auto expect = [&](const Ears& ears, R role, std::string_view filters = default_binaural_filter_set) {
        const auto straight = render(*binaural(256, {}, filters), bed(signal, role), 1920);
        for (std::size_t e = 0; e < 2; ++e) CHECK(largest_difference(ears[e], straight[e]) <= 2e-6 * peak(straight[0]));
    };
    // A turn to the left moves the front to the right.
    expect(turned(R::centre, pose(90)), R::side_right);
    expect(turned(R::centre, pose(-30)), R::front_left);
    expect(turned(R::front_left, pose(30)), R::centre);
    expect(turned(R::rear_right, pose(-135), "oar-direct"), R::centre, "oar-direct");
    // Looking up at a top loudspeaker; a tilt to the right points the left ear
    // at the upper left.
    expect(turned(R::top_front_left, pose(45, 45)), R::centre);
    expect(turned(R::top_side_left, pose(0, 0, 45)), R::side_left);
    expect(turned(R::top_side_right, pose(0, 0, -45)), R::side_right);
    // The LFE is world-locked too: at its side it is louder there.
    CHECK(level_difference(turned(R::lfe, pose(90))) < -1);

    auto r = binaural();
    const double infinite = std::numeric_limits<double>::infinity(), undefined = std::numeric_limits<double>::quiet_NaN();
    for (const auto& bad : {HeadPose{0, 0, 0, 0}, {1, 0.1, 0, 0}, {infinite, 0, 0, 0}, {undefined, 0, 0, 0}, {1e200, 1e200, 0, 0}})
        CHECK(r->add_head_pose(0, bad) == RenderError::invalid_head_pose);
    CHECK(r->add_head_pose(10, pose(20)) == RenderError::none);
    CHECK(r->add_head_pose(9, pose(20)) == RenderError::invalid_head_pose);
    CHECK(r->add_head_pose(10, pose(90)) == RenderError::none); // In place of the first.
    CHECK(render(*r, bed(signal, R::centre), 1920, {700, 37, 1000}) == turned(R::centre, pose(90)));
    r->reset(epoch); // Discards the poses.
    CHECK(render(*r, bed(signal, R::centre), 1920) == render(*binaural(), bed(signal, R::centre), 1920));
}

// A moving head: each 32 samples as with a still head in the pose the path
// has at their end.
void moving_head() {
    constexpr std::uint32_t total = 3072, step = 32;
    const auto signal = noise(total, 41);
    const auto last = times(pose(110), pose(0, 40));
    const auto move = [&](SceneBinauralRenderer& r, std::int64_t offset = 0) {
        CHECK(r.add_head_pose(offset, pose(20)) == RenderError::none);
        CHECK(r.add_head_pose(offset + 1024, pose(110)) == RenderError::none);
        CHECK(r.add_head_pose(offset + 2048, last) == RenderError::none);
    };
    const auto path = [&](double sample) {
        if (sample <= 1024) return pose(20 + 90 * sample / 1024);
        return times(pose(110), pose(0, 40 * std::min(1.0, (sample - 1024) / 1024)));
    };
    const auto masked = [&](std::uint32_t begin, std::uint32_t end) {
        std::vector<float> out(total);
        std::copy(signal.begin() + begin, signal.begin() + end, out.begin() + begin);
        return object(std::move(out), -35, 15);
    };
    auto r = binaural(256, {}, "oar-direct");
    move(*r);
    const auto source = object(signal, -35, 15);
    const auto ears = render(*r, source, total, {700, 37, 1000});
    Ears expected(2, std::vector<float>(ears[0].size()));
    for (std::uint32_t at = 0; at < total; at += step) {
        auto still = binaural(256, {}, "oar-direct");
        CHECK(still->add_head_pose(0, path(at + step)) == RenderError::none);
        const auto part = render(*still, masked(at, at + step), total);
        for (std::size_t e = 0; e < 2; ++e)
            for (std::size_t n = 0; n < part[e].size(); ++n) expected[e][n] += part[e][n];
    }
    double worst = 0;
    for (std::size_t e = 0; e < 2; ++e) worst = std::max(worst, largest_difference(ears[e], expected[e]) / peak(expected[e]));
    std::cout << "moving head against still heads for every 32 samples: " << worst << " of the peak\n";
    CHECK(worst <= 1e-5);
    CHECK(largest_difference(ears[0], render(*binaural(256, {}, "oar-direct"), source, total)[0]) > 0.1 * peak(ears[0]));

    // Poses follow the frames' clock: the same from another start, under any
    // division into frames, and with the decorrelators' delay.
    for (const auto& lengths : {std::vector<std::uint32_t>{3072}, {1}, {255, 1, 600}}) {
        auto again = binaural(256, {}, "oar-direct");
        move(*again);
        CHECK(render(*again, source, total, lengths) == ears);
    }
    {
        const Scene later = [&](std::int64_t start, std::uint32_t count) {
            auto data = source(start - 100000, count);
            data.info.start_sample = start;
            return data;
        };
        auto again = binaural(256, {}, "oar-direct");
        move(*again, 100000);
        CHECK(render(*again, later, total, {1024}, 100000) == ears);
    }
    {
        auto delayed = std::vector<float>(255);
        delayed.insert(delayed.end(), signal.begin(), signal.end());
        auto plain = binaural(256, {}, "oar-direct"), decorrelating = binaural(256, {.decorrelate = true}, "oar-direct");
        move(*plain, 255);
        move(*decorrelating);
        const auto a = render(*plain, object(delayed, -35, 15), total + 255);
        const auto b = render(*decorrelating, source, total);
        for (std::size_t e = 0; e < 2; ++e) {
            const auto shared = std::min(a[e].size(), b[e].size());
            CHECK(largest_difference(std::span(a[e]).first(shared), std::span(b[e]).first(shared)) <= 1e-6 * peak(a[e]));
        }
    }
    // Compare a deferred small turn and a large turn ending less than
    // one degree from the initial orientation, including a new instance.
    for (const auto& [middle, last] : {std::pair{30.75, 31.5}, {0.75, 2.25}, {0.75, -0.75},
                                       {31.0000005, 31.0000005}, {31.001, 31.001}}) {
        auto switched = binaural(256, {}, "oar-ambient"), fixed = binaural(256, {}, "oar-direct");
        for (auto* r : {switched.get(), fixed.get()}) {
            CHECK(r->add_head_pose(0, pose(30)) == RenderError::none);
            CHECK(r->add_head_pose(256, pose(middle)) == RenderError::none);
            CHECK(r->add_head_pose(512, pose(last)) == RenderError::none);
        }
        const auto later = masked(256, total);
        Ears got;
        append(got, switched->process(*frame(later(0, 256))));
        CHECK(switched->select_filters("oar-direct") == RenderError::none);
        append(got, switched->process(*frame(later(256, total - 256))));
        append(got, switched->flush());
        const auto expected = render(*fixed, later, total);
        for (unsigned e = 0; e < 2; ++e)
            CHECK(largest_difference(std::span(got[e]).first(expected[e].size()), expected[e]) < 1e-6);
    }
    {
        auto early = binaural(256, {.decorrelate = true}, "oar-direct");
        auto ordinary = binaural(256, {.decorrelate = true}, "oar-direct");
        move(*early, INT64_MIN);
        move(*ordinary);
        const auto centre = bed(signal, SpeakerRole::centre);
        const Scene shifted = [&](std::int64_t start, std::uint32_t count) {
            auto data = centre(start - INT64_MIN, count);
            data.info.start_sample = start;
            return data;
        };
        CHECK(render(*early, shifted, total, {1024}, INT64_MIN) == render(*ordinary, centre, total));
    }
    // A filter set selected on the way starts in the pose of the moment.
    {
        auto switched = binaural(256, {}, "oar-direct"), before = binaural(256, {}, "oar-direct"),
             after = binaural(256, {}, "oar-reverberant");
        for (auto* each : {&switched, &before, &after}) move(**each);
        Ears all;
        append(all, switched->process(*frame(source(0, 1300))));
        CHECK(switched->select_filters("oar-reverberant") == RenderError::none);
        append(all, switched->process(*frame(source(1300, total - 1300))));
        append(all, switched->flush());
        const auto a = render(*before, masked(0, 1300), total), b = render(*after, masked(1300, total), total);
        for (std::size_t e = 0; e < 2; ++e) {
            CHECK(all[e].size() == b[e].size());
            auto sum = b[e];
            for (std::size_t n = 0; n < a[e].size(); ++n) sum[n] += a[e][n];
            CHECK(largest_difference(all[e], sum) <= 1e-5 * peak(sum));
        }
    }
}

// A rotating bed outlives the longest filter. Resume both a ringing
// instance and a newly selected one in the middle of a 441-sample block.
void moving_bed_snapshots() {
    constexpr std::int64_t origin = -577;
    constexpr std::uint32_t block = 441, cut = 25 * block + 37, total = 31 * block + 113;
    const auto upper = noise(total, 29), bass = low_pass(noise(total, 91), 200);
    const SpeakerLayout layout{{SpeakerRole::top_front_left, {}, 0}, {SpeakerRole::lfe, {}, 0}};
    const auto run = [&](bool resume) {
        auto r = SceneBinauralRenderer::create({.block_samples = block, .epoch = epoch, .rendered_bed = true,
                                               .retain_head_poses = resume}).renderer;
        CHECK(r);
        Ears ears;
        auto current = epoch;
        std::uint32_t start = 0;
        const auto send = [&](std::uint32_t end) {
            const auto count = end - start;
            const FrameInfo info{current, rate, origin + start, count, {}};
            const auto result = r->process_bed({info, layout, {slice(upper, start, count), slice(bass, start, count)}});
            append(ears, result);
            CHECK(result.audio->info.epoch == current && result.audio->info.start_sample == origin + start);
            start = end;
        };
        const auto checkpoint = [&] {
            if (!resume) return;
            auto next = r->clone(++current);
            CHECK(next && next->filters().name == r->filters().name);
            CHECK(next->pending_tail_samples() == r->pending_tail_samples());
            r = std::move(next);
        };
        send(2 * block + 7);
        CHECK(r->add_head_pose(origin + 2 * block, pose(-55)) == RenderError::none);
        CHECK(r->add_head_pose(origin + 4 * block, pose(70, 15)) == RenderError::none);
        CHECK(r->add_head_pose(origin + 16 * block, pose(-30, -20, 25)) == RenderError::none);
        send(3 * block + 17);
        checkpoint(); // Two untracked blocks followed by the first tracked block.
        send(24 * block - 71);

        // Earlier blocks held the last pose. Queue the rest of the path
        // only now, so replaying the earlier blocks needs their actual turns.
        CHECK(r->add_head_pose(origin + 29 * block, pose(95, 30)) == RenderError::none);
        CHECK(r->add_head_pose(origin + 32 * block, pose(-45, 0, -15)) == RenderError::none);
        CHECK(r->select_filters("oar-direct") == RenderError::none);
        send(cut);
        CHECK(r->pending_tail_samples() > r->tail_samples());
        checkpoint();
        send(cut + 73);
        checkpoint(); // Copy a dormant snapshot after extending the partial block.
        send(27 * block + 71);
        CHECK(r->select_filters("oar-ambient") == RenderError::none);
        send(29 * block + 23);
        checkpoint(); // Copy the restored history after advancing it.
        send(total);
        checkpoint(); // Rebuild on flush alone.
        const auto tail = r->flush();
        append(ears, tail);
        CHECK(tail.audio->info.epoch == current && tail.audio->info.start_sample == origin + total);
        CHECK(tail.audio->info.sample_count == filter_tail + block - 1 && !r->pending_tail_samples());
        return ears;
    };
    const auto continuous = run(false);
    for (const auto& ear : continuous) {
        CHECK(peak(std::span(ear).subspan(cut, total - cut)) > 0);
        CHECK(peak(std::span(ear).subspan(total)) > 0);
    }
    CHECK(run(true) == continuous);
}

// The head enters the one-degree identity threshold from 30 degrees
// during silence. The direct filter's entire retained PCM history is zero
// when the first audible block is partially filled.
void silent_turn_snapshot() {
    constexpr std::uint32_t block = 256, onset = 4 * block, cut = onset + 17, total = 8 * block;
    auto signal = noise(total, 63);
    std::fill_n(signal.begin(), onset, 0.f);
    const auto source = bed(std::move(signal), SpeakerRole::centre);
    const auto run = [&](bool turn, bool resume) {
        auto r = SceneBinauralRenderer::create({.block_samples = block, .epoch = epoch, .filters = "oar-direct",
                                               .retain_bed_history = !resume, .retain_head_poses = resume}).renderer;
        CHECK(r);
        if (turn) {
            CHECK(r->add_head_pose(0, pose(30)) == RenderError::none);
            CHECK(r->add_head_pose(block, pose(.75)) == RenderError::none);
            CHECK(r->add_head_pose(2 * block, pose(-.75)) == RenderError::none);
        }
        CHECK(r->add_head_pose(onset, pose(.75)) == RenderError::none);
        // From .75 degrees the first increment is deferred, the second
        // clears the turn threshold. From rest the first already clears it.
        CHECK(r->add_head_pose(5 * block, pose(1.7500005)) == RenderError::none);
        CHECK(r->add_head_pose(6 * block, pose(1.751)) == RenderError::none);
        CHECK(r->add_head_pose(7 * block, pose(-40, 25)) == RenderError::none);
        const auto before = r->process(*frame(source(0, cut)));
        CHECK(before.audio && peak(before.audio->planes[0]) == 0 && peak(before.audio->planes[1]) == 0);
        if (resume) {
            r = r->clone(epoch + 1);
            CHECK(r);
        } else {
            CHECK(!r->clone(epoch + 1)); // Bed-only history retains its stationary-listener contract.
        }
        auto data = source(cut, total - cut);
        if (resume) data.info.epoch = epoch + 1;
        Ears ears;
        append(ears, r->process(*frame(data)));
        append(ears, r->flush());
        return ears;
    };
    const auto continuous = run(true, false);
    const auto from_rest = run(false, false);
    for (unsigned ear = 0; ear < 2; ++ear) {
        CHECK(peak(continuous[ear]) > 0);
        CHECK(largest_difference(continuous[ear], from_rest[ear]) > 1e-6);
    }
    CHECK(run(true, true) == continuous);
}

// The strongest component above 3 kHz of 4096 samples, Hann-windowed, in dB
// below a full tone of the given amplitude.
double spurious(std::span<const float> x, double amplitude) {
    constexpr std::size_t n = 4096;
    CHECK(x.size() >= n);
    std::vector<double> windowed(n);
    for (std::size_t i = 0; i < n; ++i) windowed[i] = x[i] * (0.5 - 0.5 * std::cos(2 * std::numbers::pi * double(i) / n));
    double largest = 0;
    for (std::size_t bin = 3000 * n / rate; bin < n / 2; ++bin) {
        const double step = 2 * std::numbers::pi * double(bin) / n, turn = 2 * std::cos(step);
        double s1 = 0, s2 = 0; // Goertzel.
        for (const double v : windowed) {
            const double s0 = v + turn * s1 - s2;
            s2 = s1, s1 = s0;
        }
        largest = std::max(largest, std::sqrt(std::max(0.0, s1 * s1 + s2 * s2 - turn * s1 * s2)));
    }
    return 20 * std::log10(largest / (amplitude * n / 4));
}

// A 500 Hz tone stays a tone while the head turns: steady, at 180 degrees in a
// second, and when a late pose moves the image by 60 degrees within a block.
void turning_is_smooth() {
    std::vector<float> tone(48000);
    for (std::size_t n = 0; n < tone.size(); ++n)
        tone[n] = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * 500 * double(n) / rate));
    enum Motion { still, turning, late };
    std::array<double, 3> worst{-300, -300, -300};
    for (const auto motion : {still, turning, late}) {
        auto r = binaural();
        if (motion == turning)
            for (const int quarter : {-1, 0, 1}) CHECK(r->add_head_pose(24000 * (quarter + 1), pose(90 * quarter)) == RenderError::none);
        Ears out;
        for (std::uint32_t at = 0; at < tone.size(); at += 480) {
            if (motion == late && at == 24000) CHECK(r->add_head_pose(at, pose(60)) == RenderError::none);
            append(out, r->process(*frame(object(tone, 0)(at, 480))));
        }
        for (const auto& ear : out)
            for (std::size_t at = 12000; at + 4096 <= ear.size(); at += 2048)
                worst[motion] = std::max(worst[motion], spurious(std::span(ear).subspan(at), peak(std::span(ear).subspan(at, 4096))));
    }
    std::cout << "strongest component above 3 kHz of a 500 Hz tone (dB): head still " << worst[still] << ", turning "
              << worst[turning] << ", late pose " << worst[late] << '\n';
    CHECK(worst[still] < -100 && worst[turning] < -55 && worst[late] < -45);
}

// A new lifetime for the same ID must sound like a distinct object,
// including the old HRTF tail and the codec-valid input window.
void reused_element_id() {
    const auto signal = noise(1024, 12);
    const auto listen = [&](ElementId second, bool reset) {
        auto renderer = binaural();
        Ears ears;
        for (int start : {0, 512}) {
            const auto id = start == 0 ? singer : second;
            const ObjectState position{*to_cartesian({start == 0 ? 30.0 : -30.0, 0, 1}), 1};
            const PhysicalRamp step{start, start, position, position};
            auto data = scene(signal, start, 512, {id, MonoObject{voice, step, {}, {}}});
            GainHistoryResets resets;
            if (start) {
                data.info.codec_valid = {17, 490};
                if (reset) resets.insert(id);
            }
            const auto input = SceneFrame::create(data, {{id, .9978}}, {}, resets);
            CHECK(input);
            append(ears, renderer->process(*input.frame));
        }
        append(ears, renderer->flush());
        return ears;
    };
    const auto fresh = listen(ElementId{20}, false);
    CHECK(listen(singer, true) == fresh);
    CHECK(listen(singer, false) != fresh);
}

// Codec-invalid samples are silent before the filters spread them.
void codec_trim() {
    const auto signal = noise(1024, 9);
    auto trimmed = object(signal, 60)(0, 1024);
    trimmed.info.codec_valid = {100, 900};
    auto silenced = signal;
    std::fill(silenced.begin(), silenced.begin() + 100, 0.0f);
    std::fill(silenced.begin() + 900, silenced.end(), 0.0f);
    auto r = binaural();
    const auto first = r->process(*frame(trimmed));
    CHECK(first.audio && first.audio->info.codec_valid.begin == 100u && first.audio->info.codec_valid.end == 900u);
    Ears ears;
    append(ears, first);
    append(ears, r->flush());
    CHECK(ears == render(*binaural(), object(silenced, 60), 1024));
}

void virtual_layout_mixes() {
    using R = SpeakerRole;
    constexpr std::uint32_t total = 801;
    const auto signal = noise(total, 891);
    const SpeakerLayout right{{R::top_side_right, {}, 0}};
    const auto stereo = make_layout(LayoutPreset::stereo);
    auto full = SceneBinauralRenderer::virtual_layout();
    std::erase_if(full, [](const Speaker& s) { return s.role == R::lfe; });
    std::reverse(full.begin(), full.end()); // First output is top_side_right.

    // The two-channel destination uses a 9.1.6 virtual layout. The original
    // surround role needs adaptation only where the matrix leaves gaps.
    const Scene source = [&](std::int64_t start, std::uint32_t count) {
        auto data = bed(signal, R::surround_left)(start, count);
        const auto offset = [&](std::int64_t t) {
            return static_cast<std::uint32_t>(std::clamp<std::int64_t>(t - start, 0, count));
        };
        data.info.codec_valid = {offset(7), offset(788)};
        auto& mixes = data.elements[0].layout_mixes;
        for (const auto& [begin, end] : {std::pair{0, 349}, std::pair{426, 801}}) {
            const auto a = offset(begin), b = offset(end);
            if (a == b) continue;
            mixes.push_back({a, b, false, false, stereo, {{voice, 0, 3}}});
            mixes.push_back({a, b, true, false, right, {{voice, 0, .25}}});
            if (!begin) mixes.push_back({a, b, false, false, full, {{voice, 0, -.5}}});
        }
        return data;
    };
    auto original = signal;
    std::vector<float> remixed(total);
    for (unsigned n = 0; n < total; ++n) {
        if (n >= 349 && n < 426) continue;
        original[n] = 0;
        if (n >= 7 && n < 788) remixed[n] = signal[n] * (n < 349 ? -.5f : .25f);
    }
    const Scene control = [&](std::int64_t start, std::uint32_t count) {
        auto data = bed(original, R::surround_left)(start, count);
        data.planes.push_back({SignalId{82}, slice(remixed, start, count)});
        data.elements.push_back({ElementId{20}, DirectSpeakers{right, {SignalId{82}}}});
        return data;
    };
    const EarRendererOptions options{.decorrelate = true};
    const auto expected = render(*binaural(128, options), control, total);
    CHECK(render(*binaural(128, options), source, total) == expected);
    CHECK(render(*binaural(128, options), source, total, {97, 257, 1, 71, 3}) == expected);

    // Complete coverage bypasses a source role with no known direction.
    const Scene replaced = [&](std::int64_t start, std::uint32_t count) {
        auto data = bed(signal, R::surround_direct_right)(start, count);
        data.elements[0].layout_mixes = {{0, count, true, false, right, {{voice, 0, 1}}}};
        return data;
    };
    CHECK(render(*binaural(), replaced, total) == render(*binaural(), bed(signal, R::top_side_right), total));
}

void smoothed_virtual_layout_mix() {
    constexpr double lambda = 127. / 128;
    constexpr std::uint32_t total = 801;
    constexpr auto role = SpeakerRole::top_side_right;
    const auto stereo = make_layout(LayoutPreset::stereo);
    const auto signal = noise(total, 91);
    const auto source = bed(signal, SpeakerRole::surround_direct_right);
    auto live = SceneBinauralRenderer::create({.epoch = epoch, .retain_bed_history = true}).renderer;
    CHECK(live);
    Ears actual;
    std::vector<float> feed(total);
    // Closed-form step response on the selected virtual feed. Both trimmed
    // ends advance the coefficient, while only valid samples enter the HRTF.
    struct Block { std::uint32_t end, skip, trim; double target; };
    constexpr Block blocks[]{{317, 13, 0, 1}, {426, 0, 35, -.5}, {total, 17, 9, 0}};
    double prior = 0;
    std::uint32_t start = 0;
    for (const auto& [end, skip, trim, target] : blocks) {
        const auto count = end - start;
        auto data = source(start, count);
        if (start) data.info.epoch = epoch + 1;
        data.info.codec_valid = {skip, count - trim};
        auto& mixes = data.elements[0].layout_mixes;
        mixes.push_back({0, count, false, false, stereo, {{voice, 0, 3}}});
        mixes.push_back({0, count, true, false, {{role, {}, 0}}, {}});
        if (target) mixes.back().terms.push_back({voice, 0, target});
        const auto input = SceneFrame::create(data, {{singer, lambda}}, {{2, .5}, {15, 2}});
        CHECK(input);
        append(actual, live->process(*input.frame));
        if (!start) {
            // Clone in the middle of a filter block and discard the original.
            live = live->clone(epoch + 1);
            CHECK(live);
        }
        const auto coefficient = [&](unsigned age) { return target + (prior - target) * std::pow(lambda, age); };
        for (auto i = skip; i < count - trim; ++i)
            feed[start + i] = static_cast<float>(.5 * signal[start + i] * coefficient(i + 1));
        prior = coefficient(count);
        start = end;
    }
    append(actual, live->flush());
    const auto expected = render(*binaural(), bed(feed, role), total);
    for (std::size_t e = 0; e < 2; ++e) {
        CHECK(peak(std::span(expected[e]).subspan(total)) > 0);
        CHECK(largest_difference(actual[e], expected[e]) <= 2e-6 * peak(expected[e]));
    }
}

void physical_mix_across_filters() {
    constexpr double lambda = 255. / 256;
    const auto stereo = make_layout(LayoutPreset::stereo);
    const SpeakerLayout high{{SpeakerRole::top_side_right, {}, 0}};
    const DirectSpeakers feeds{{stereo[0], stereo[1], high[0]}, {SignalId{1}, SignalId{2}, SignalId{3}}};
    const ObjectState left{*to_cartesian({16, 0, 1}), 1}, right{*to_cartesian({-20, 0, 1}), 1.25};
    // The wider playback screen maps 16 to 24 degrees before the snap.
    // Radius 2 halves that gain, while the signed matrix bypasses both
    // spread and radius. After cloning, -20 maps to front right at -30.
    struct Block { std::uint32_t end; const char* filters; std::array<double, 3> target; };
    constexpr std::array blocks{Block{317, "oar-ambient", {.5, 0, 0}},
                                Block{596, "oar-direct", {0, 0, -.75}},
                                Block{1107, "oar-ambient", {0, 1.25, 0}}};
    const auto signal = noise(blocks.back().end, 73);
    auto live = SceneBinauralRenderer::create({.epoch = epoch, .options = {AdmPolarScreen{1, 0, 0, 1, 90}},
                                              .retain_bed_history = true}).renderer;
    CHECK(live);
    auto control = binaural();
    Ears actual, expected;
    std::array<double, 3> prior{};
    std::uint32_t start = 0;
    std::uint64_t current = epoch;
    for (const auto& [end, filters, target] : blocks) {
        CHECK(live->select_filters(filters) == RenderError::none);
        CHECK(control->select_filters(filters) == RenderError::none);
        const auto count = end - start;
        const auto position = start ? right : left;
        const PhysicalRamp step{start, start, position, position};
        auto data = scene(signal, start, count, {singer, MonoObject{voice, step, {}, {}}});
        data.info.epoch = current;
        data.elements[0].point_geometry = PointGeometry{PointScreen{60, 1}, {}};
        if (start < blocks[1].end) data.elements[0].point_geometry->radii = {{0, count, 2, 2}};
        if (!start) data.elements[0].point_controls = PointControls{16, false, {}, {}};
        const bool mixed = start == blocks[0].end;
        if (mixed) {
            data.elements[0].point_controls = PointControls{30, true, {stereo[0]}, {{0, count, 80, 20}}};
            data.elements[0].layout_mixes = {{0, count, false, false, stereo, {{voice, 1, 3}}},
                                             {0, count, true, false, {high[0], stereo[0]},
                                              {{voice, 0, -.75}, {voice, 1, 1}}}};
            data.info.codec_valid = {19, count - 23};
            prior[0] = 0;
        }
        const auto input = SceneFrame::create(data, {{singer, lambda}});
        CHECK(input);
        append(actual, live->process(*input.frame));
        if (mixed) {
            live = live->clone(++current);
            CHECK(live);
        }

        // The three step responses share one timeline across filter changes.
        // Trim the waveforms only after advancing through the entire interval.
        SceneFrameData reference{{epoch, rate, start, count, {}}, {}, {{singer, feeds}}, {}};
        for (std::size_t ch = 0; ch < prior.size(); ++ch) {
            const auto gain = [&](unsigned age) {
                return target[ch] + (prior[ch] - target[ch]) * std::pow(lambda, age);
            };
            std::vector<float> samples(count);
            for (unsigned n = 0; n < count; ++n)
                if (!mixed || (n >= 19 && n < count - 23))
                    samples[n] = static_cast<float>(signal[start + n] * gain(n + 1));
            prior[ch] = gain(count);
            reference.planes.push_back({feeds.signals[ch], std::move(samples)});
        }
        append(expected, control->process(*frame(reference)));
        start = end;
    }
    append(actual, live->flush());
    append(expected, control->flush());
    for (std::size_t e = 0; e < 2; ++e) {
        CHECK(peak(std::span(expected[e]).subspan(start)) > 0);
        CHECK(largest_difference(actual[e], expected[e]) <= 2e-6 * peak(expected[e]));
    }
}

// HOA elements and diffuse objects reach both ears through the scene renderer.
void other_elements() {
    const auto signal = noise(9600, 17);
    for (const double azimuth : {90.0, -90.0, 0.0}) {
        const double level = level_difference(response(*binaural(), plane_wave(signal, azimuth), 9600));
        std::cout << "first-order plane wave from " << azimuth << ": " << level << " dB\n";
        CHECK(azimuth == 0 ? std::abs(level) < 1 : level * azimuth > 3 * 90);
    }
    // Decorrelated over the loudspeakers, a fully diffuse side source loses
    // most of its interaural coherence but keeps its side.
    const auto coherence = [](const Ears& ears) {
        double largest = 0;
        for (int lag = -48; lag <= 48; ++lag) {
            double sum = 0;
            for (std::size_t i = 48; i + 48 < ears[0].size(); ++i)
                sum += double(ears[0][i]) * ears[1][i + std::size_t(lag + 48) - 48];
            largest = std::max(largest, std::abs(sum));
        }
        return largest / std::sqrt(energy(ears[0]) * energy(ears[1]));
    };
    const EarRendererOptions options{.decorrelate = true};
    const double direct = coherence(response(*binaural(256, options), object(signal, 0), 9600));
    const double diffuse = coherence(response(*binaural(256, options), object(signal, 15, 0, 1), 9600));
    std::cout << "interaural coherence: direct centre " << direct << ", diffuse at 15 degrees " << diffuse << '\n';
    CHECK(direct > 0.9 && diffuse < 0.8 * direct);
}

} // namespace

int main() {
    try {
        setup();
        virtual_loudspeakers();
        bed_channels_without_loudspeakers();
        custom_bus_monitor();
        directions();
        delay_and_tail();
        output_gain_history();
        frame_division();
        lifecycle();
        filter_switching();
        smoothed_objects_across_filters();
        rendered_beds();
        still_head();
        moving_head();
        moving_bed_snapshots();
        silent_turn_snapshot();
        turning_is_smooth();
        codec_trim();
        virtual_layout_mixes();
        smoothed_virtual_layout_mix();
        physical_mix_across_filters();
        reused_element_id();
        other_elements();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
