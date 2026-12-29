// SPDX-License-Identifier: Apache-2.0
// Authored IAMF stream -> IamfReader -> OarRenderer, and the same scenes
// rendered by OAR and, when built, by the library's libear renderer. Also
// element and parameter ID 0, a position step on a 32 kHz parameter clock,
// and Bezier gains and Cartesian paths across units.
#include "fixtures/iamf_scalable.hpp"
#include "fixtures/iamf_stream.hpp"
#include "ooa/iamf_playback.hpp"
#include "ooa/oar_renderer.hpp"
#ifdef OOA_TEST_EAR_RENDERER
#include "ooa/renderer.hpp"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace iamf_fixture;
using namespace ooa;

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr unsigned frame = 480;

struct Ids {
    unsigned object = 10, position = 40, bed = 20;
};

// One mono object at the given azimuths, one STEP position per unit, and a
// stereo bed; signals 0 (object), 1 and 2 (bed left and right).
Bytes stream(const std::vector<int>& azimuths, Ids ids = {}) {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(ids.object, 1, {0}));
    append(out, channel_element(ids.bed, 1, {1}, 1, 1));
    append(out, mix_presentation_obu(100, 48000, {{ids.object, 30, 0, ids.position, {{0, 0, 127}}}, {ids.bed, 31, 0, {}, {}}},
                                     32));
    for (std::size_t u = 0; u < azimuths.size(); ++u) {
        append(out, polar_block(ids.position, {{frame, 0, {{azimuths[u], 0, 127}}}}));
        std::vector<std::int16_t> object(frame), bed(2 * frame);
        for (unsigned n = 0; n < frame; ++n) {
            const auto t = std::int64_t(u) * frame + n;
            object[n] = tone(0, t);
            bed[2 * n] = tone(1, t);
            bed[2 * n + 1] = tone(2, t);
        }
        append(out, lpcm_frame(0, object));
        append(out, lpcm_frame(1, bed));
    }
    return out;
}

std::vector<IamfFrame> decode(const Bytes& bytes, std::vector<IamfElementInfo>& elements) {
    IamfReader reader;
    CHECK(reader.push(bytes) == IamfStatus::ok);
    const auto status = reader.finish();
    CHECK(status == IamfStatus::ok || status == IamfStatus::end_of_stream);
    std::vector<IamfFrame> frames;
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    elements = reader.elements();
    return frames;
}

double correlation(const std::vector<float>& a, const std::vector<float>& b) {
    double ab = 0, aa = 0, bb = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        ab += double(a[i]) * b[i];
        aa += double(a[i]) * a[i];
        bb += double(b[i]) * b[i];
    }
    return ab / std::sqrt(aa * bb + 1e-30);
}

std::vector<std::vector<float>> render_all(OarRenderer& r, const std::vector<IamfFrame>& frames) {
    std::vector<std::vector<float>> all(r.channels().size());
    for (const auto& f : frames) {
        std::vector<std::vector<float>> out;
        CHECK(r.render(f, out) == OarStatus::ok);
        for (std::size_t c = 0; c < out.size(); ++c) all[c].insert(all[c].end(), out[c].begin(), out[c].end());
    }
    return all;
}

std::vector<float> object_signal(const std::vector<IamfFrame>& frames, unsigned id) {
    std::vector<float> x;
    for (const auto& f : frames)
        for (const auto& e : f.elements)
            if (e.element_id == id) x.insert(x.end(), e.planes[0].samples.begin(), e.planes[0].samples.end());
    return x;
}

// Object element 0 with position parameter 0 next to bed element 1: the
// object's PCM, positions and rendering arrive like those of any other ID.
void test_zero_ids_render() {
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(stream({110, 110, 110}, {.object = 0, .position = 0, .bed = 1}), elements);
    CHECK(frames.size() == 3 && elements.size() == 2 && elements[0].id == 0 && elements[0].position_parameter_id == 0u);
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, elements, d);
    CHECK(r);
    const auto out = render_all(*r, frames);
    const auto x = object_signal(frames, 0);
    CHECK(x.size() == 3 * frame && x[5] == tone(0, 5) / 32768.0f);
    // At +110 degrees the object reaches the left surround alone.
    for (std::size_t n = 1; n < x.size(); ++n) CHECK(std::abs(out[4][n] - x[n]) < 1e-5);
    for (const auto& f : frames) CHECK(f.scene && f.scene->data().planes.size() == 3);
}

// Positions on a 32 kHz clock: a STEP from +30 to -30 degrees at tick 1 of
// each unit takes effect at sample 1 (floor(1 * 48000 / 32000)); the renderer
// shows it one sample later, as it does for every position change.
void test_position_clock_steps_at_the_converted_sample() {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(10, 1, {0}));
    MixElement object{10, 30, 0, 40, {{0, 0, 127}}};
    object.position_rate = 32000;
    append(out, mix_presentation_obu(100, 48000, {object}, 32));
    for (unsigned u = 0; u < 3; ++u) {
        append(out, polar_block(40, {{1, 0, {{30, 0, 127}}}, {319, 0, {{-30, 0, 127}}}}));
        std::vector<std::int16_t> pcm(frame);
        for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(0, std::int64_t(u) * frame + n);
        append(out, lpcm_frame(0, pcm));
    }
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(out, elements);
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, elements, d);
    CHECK(r && frames.size() == 3);
    const auto rendered = render_all(*r, frames);
    const auto x = object_signal(frames, 10);
    for (std::size_t u = 1; u < 3; ++u) {
        const auto n = u * frame;
        CHECK(std::abs(rendered[0][n + 1] - x[n + 1]) < 1e-5 && std::abs(rendered[1][n + 1]) < 1e-5);
        CHECK(std::abs(rendered[1][n + 2] - x[n + 2]) < 1e-5 && std::abs(rendered[0][n + 2]) < 1e-5);
    }
}

// The full mix shares one gain across its two objects, the bed and the
// output. Both objects follow one position. The second mix uses only the
// bed and its gain. Each parameter clock advances once per temporal unit.
Bytes shared_parameter_stream(unsigned bed_headphone_mode = 0) {
    Bytes bytes = ia_sequence_header();
    append(bytes, lpcm_codec_config(1, frame));
    append(bytes, channel_element(10, 1, {0, 1, 2, 3}, 2, 2));
    append(bytes, object_element(20, 1, {4}));
    append(bytes, object_element(30, 1, {5}));
    append(bytes, mix_presentation_obu(100, 32000,
                                     {{10, 40, 0}, {20, 40, 0, 0, {{110, 0, 127}}}, {30, 40, 0, 0, {{110, 0, 127}}}}, 40));
    MixElement bed{10, 40};
    bed.headphones_rendering_mode = bed_headphone_mode;
    append(bytes, mix_presentation_obu(200, 32000, {bed}, 41));
    // One two-frame ramp, a new block, then a return to the default.
    for (unsigned u = 0; u < 4; ++u) {
        auto delimiter = obu(temporal_delimiter, {});
        if (u == 1) delimiter[0] |= 2; // is_not_key_frame
        append(bytes, delimiter);
        if (u == 0) append(bytes, gain_block(40, {{640, 1, 0, -12 * 256}}));
        if (u == 2) append(bytes, gain_block(40, {{320, 0, -3 * 256}}));
        append(bytes, polar_block(0, {{320, 0, {{u % 2 ? -110 : 110, 0, 127}}}}));
        for (unsigned stream = 0; stream < 6; ++stream) {
            const unsigned width = stream < 2 ? 2 : 1;
            std::vector<std::int16_t> pcm(frame * width);
            for (unsigned n = 0; n < frame; ++n)
                for (unsigned k = 0; k < width; ++k)
                    pcm[width * n + k] = tone(stream < 2 ? 2 * stream + k : stream + 2, u * frame + n);
            append(bytes, lpcm_frame(stream, pcm));
        }
    }
    return bytes;
}

void test_shared_parameter_clocks() {
    const auto bytes = shared_parameter_stream();
    for (const auto id : {100u, 200u}) {
        IamfReader reader({.mix_presentation_id = id, .start_sample = -137});
        CHECK(reader.push(bytes) == IamfStatus::ok && reader.finish() == IamfStatus::ok);
        OarDiagnostic d;
        auto r = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, reader.elements(), d);
        const OarRendererConfig config{OarTarget::binaural, 48000, frame};
        auto ears = OarRenderer::create(config, reader.elements(), d, "oar-direct");
        auto neutral = OarRenderer::create(config, reader.elements(), d, "oar-direct");
        CHECK(r && ears && neutral);
        for (unsigned u = 0; u < 4; ++u) {
            const auto f = reader.pop();
            CHECK(f && f->unit == u && f->info.start_sample == std::int64_t(u * frame) - 137 && f->scene);
            for (const auto& e : f->elements) {
                CHECK(e.mix_gain.subblocks.size() == 1 && e.mix_gain.defaulted == (u == 3));
                CHECK(e.mix_gain.subblocks[0].block_start_sample == (u == 1 ? -137 : f->info.start_sample));
            }
            std::vector<std::vector<float>> out;
            CHECK(r->render(*f, out) == OarStatus::ok && out.size() == 6);
            // Compare with the same object movement and bed rendered at
            // unity. Both stages must scale the sample leaving the filter.
            auto unity = *f;
            for (auto& e : unity.elements) e.mix_gain.subblocks[0].values[0][0] = {};
            unity.output_mix_gains.clear();
            std::vector<std::vector<float>> actual, reference;
            if (id == 100 && u == 1) {
                auto conflict = *f;
                conflict.elements.back().mix_gain.subblocks[0].values[0][0].end = -9;
                CHECK(ears->render(conflict, actual) == OarStatus::invalid_argument);
            }
            CHECK(ears->render(*f, actual) == OarStatus::ok);
            CHECK(neutral->render(unity, reference) == OarStatus::ok);
            constexpr unsigned signal[]{0, 1, 4, 5, 2, 3}; // L, R, C, LFE, Ls, Rs.
            for (unsigned n = 0; n < frame; ++n) {
                const auto t = u * frame + n;
                const double db = u < 2 ? -12.0 * t / (2 * frame) : u == 2 ? -3.0 : 0.0;
                const double gain = std::pow(10.0, db * (id == 100 ? 2 : 1) / 20);
                for (unsigned c = 0; c < 2; ++c)
                    CHECK(std::abs(actual[c][n] - gain * reference[c][n]) < 2e-6);
                for (unsigned c = 0; c < 6; ++c) {
                    double sample = tone(signal[c], t);
                    // The previous position lasts through the first sample of each unit.
                    if (id == 100 && t && c == 4 + (t - 1) / frame % 2) sample += tone(6, t) + tone(7, t);
                    CHECK(std::abs(out[c][n] - gain * sample / 32768.0) < 2e-6);
                }
            }
        }
        CHECK(!reader.pop());
    }
}

// Separate element renderings at unity keep liboar's original convolution.
// Evaluate the two gain stages at the output sample, including old response
// under a new level and late peaks from the last valid input samples.
void test_independent_binaural_gains() {
    constexpr unsigned units = 21; // Wrap the 18 partitions of an 8192-tap filter at 480 samples.
    Bytes bytes = ia_sequence_header();
    append(bytes, lpcm_codec_config(1, frame));
    append(bytes, object_element(10, 1, {0, 1}));
    append(bytes, object_element(20, 1, {2}));
    append(bytes, channel_element(30, 1, {3}, 1, 1));
    MixElement pair{10, 40, 0, 50, {{30, 0, 127}, {-30, 0, 127}}};
    MixElement locked{20, 41, 0, 51};
    locked.cartesian_width = 8;
    locked.default_cartesians = {{0, 127, 0}};
    locked.headphones_rendering_mode = 2;
    MixElement bed{30, 40};
    bed.headphones_rendering_mode = 1;
    bed.binaural_filter_profile = 2;
    bed.gain_offset_q78 = -3 * 256;
    append(bytes, mix_presentation_obu(100, 32000, {pair, locked, bed}, 42));
    for (unsigned u = 0; u < units; ++u) {
        append(bytes, obu(temporal_delimiter, {}));
        // Two common blocks, then distinct ramps with a return to unity.
        if (u >= 2 && u != 7) {
            append(bytes, gain_block(40, {{320, 1, 0, -12 * 256}}));
            append(bytes, gain_block(41, {{320, 1, -18 * 256, -3 * 256}}));
        }
        append(bytes, gain_block(42, {{320, 1, -3 * 256, -6 * 256}}));
        const int direction = u % 2 ? 1 : -1;
        append(bytes, polar_block(50, {{320, 0, {{85 * direction, 20, 127}, {-55 * direction, -15, 6}}}}));
        append(bytes, cartesian_block(51, 8, {{320, 0, {{80 * direction, 30, 12}}}}));
        for (unsigned stream = 0; stream < 4; ++stream) {
            const unsigned width = stream == 3 ? 2 : 1;
            std::vector<std::int16_t> pcm(frame * width);
            for (unsigned n = 0; n < frame; ++n)
                for (unsigned c = 0; c < width; ++c) pcm[width * n + c] = tone(stream + c, u * frame + n) / 8;
            append(bytes, lpcm_frame(stream, pcm));
        }
    }
    std::vector<IamfElementInfo> elements;
    auto frames = decode(bytes, elements);
    CHECK(frames.size() == units && elements.size() == 3);
    CHECK(elements[1].headphones_rendering_mode == 2 && elements[2].binaural_filter_profile == 2);
    // Exercise the renderer's valid intervals independently of decoder trimming.
    frames[4].info.codec_valid = {frame / 2, frame / 2};
    frames.back().info.codec_valid = {27, frame - 11};
    using Planes = std::vector<std::vector<float>>;
    auto run = [](const std::vector<IamfElementInfo>& inputs, const std::vector<IamfFrame>& blocks) {
        OarDiagnostic d;
        auto r = OarRenderer::create({OarTarget::binaural, 48000, frame}, inputs, d);
        CHECK(r && !r->delay_samples() && r->tail_samples() == 8191);
        Planes all(2), out;
        auto collect = [&] {
            for (unsigned ear = 0; ear < 2; ++ear) all[ear].insert(all[ear].end(), out[ear].begin(), out[ear].end());
        };
        if (inputs.size() > 1) {
            CHECK(r->add_head_pose(units * frame, {0, 1, 0, 0}) == OarStatus::ok);
            CHECK(r->render(blocks.back(), out) == OarStatus::ok);
            CHECK(r->reset() == OarStatus::ok); // Seek back before the response has decayed.
        }
        for (unsigned u = 0; u < units; ++u) {
            if (u) {
                const double z = .52 * std::sin(.27 * u), x = .17 * std::cos(.48 * u);
                const HeadPose pose{std::sqrt(1 - z * z - x * x), x, 0, z};
                CHECK(r->add_head_pose((u + 1) * frame, pose) == OarStatus::ok);
            }
            if (inputs.size() > 1 && u == 9) {
                auto conflict = blocks[u];
                conflict.elements.back().mix_gain.subblocks.front().values[0][0].start = -8;
                CHECK(r->render(conflict, out) == OarStatus::invalid_argument);
            }
            CHECK(r->render(blocks[u], out) == OarStatus::ok);
            collect();
        }
        CHECK(r->drain(out) == OarStatus::ok);
        collect();
        return all;
    };

    const auto actual = run(elements, frames);
    std::vector<Planes> neutral;
    for (std::size_t i = 0; i < elements.size(); ++i) {
        auto single = frames;
        for (auto& f : single) {
            f.elements = {f.elements[i]};
            f.elements.front().mix_gain.subblocks.front().values[0][0] = {};
            f.output_mix_gains.clear();
        }
        auto info = elements[i];
        info.gain_offset_db.reset();
        neutral.push_back(run({info}, single));
    }
    unsigned held = 0;
    for (unsigned n = 0; n < units * frame + 8191; ++n) {
        if (n < units * frame) {
            const auto& valid = frames[n / frame].info.codec_valid;
            if (n % frame >= valid.begin.value_or(0) && n % frame < valid.end.value_or(frame)) held = n;
        }
        const double t = double(held % frame) / frame;
        const bool separate = held / frame >= 2 && held / frame != 7;
        const double a = separate ? -12 * t : 0, b = separate ? -18 + 15 * t : 0;
        const double db[]{a, b, a - 3};
        for (unsigned ear = 0; ear < 2; ++ear) {
            double expected = 0;
            for (unsigned i = 0; i < 3; ++i)
                expected += neutral[i][ear].at(n) * std::pow(10., (db[i] - 3 - 3 * t) / 20.);
            CHECK(std::abs(actual[ear].at(n) - expected) < 2e-6);
        }
    }
}

// IAMF section 7.5.3 evaluated independently of the library: the sample time
// of the curve is a quadratic Bezier through n0, nc and n2, inverted here by
// bisection, and the value follows the same parameter.
double bezier_at(double n0, double nc, double n2, double start, double control, double end, double n) {
    double lo = 0, hi = 1;
    for (int i = 0; i < 200; ++i) {
        const double a = (lo + hi) / 2;
        ((1 - a) * (1 - a) * n0 + 2 * a * (1 - a) * nc + a * a * n2 < n ? lo : hi) = a;
    }
    const double a = (lo + hi) / 2;
    return (1 - a) * (1 - a) * start + 2 * a * (1 - a) * control + a * a * end;
}

// One mono object with a 16-bit Cartesian position on a 48 kHz parameter
// clock and an element mix gain on the presentation's 32 kHz clock, over
// four units of 480 samples. Each parameter is one block of four units sent
// with the first, so its subblocks run across unit boundaries.
// A polar path instead replaces the Cartesian position definition.
Bytes curve_stream(const std::vector<GainSubblock>& gains, const std::vector<CartesianSubblock>& path,
                   const std::vector<PolarSubblock>& polar = {}) {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(10, 1, {0}));
    MixElement object{10, 30, 0, 40, {{0, 0, 127}}};
    object.position_rate = 48000;
    if (polar.empty()) {
        object.cartesian_width = 16;
        object.default_cartesians = {{0, 32767, 0}};
    }
    append(out, mix_presentation_obu(100, 32000, {object}, 32));
    for (unsigned u = 0; u < 4; ++u) {
        if (u == 0) {
            if (!gains.empty()) append(out, gain_block(30, gains));
            append(out, polar.empty() ? cartesian_block(40, 16, path) : polar_block(40, polar));
        }
        std::vector<std::int16_t> pcm(frame);
        for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(0, std::int64_t(u) * frame + n);
        append(out, lpcm_frame(0, pcm));
    }
    return out;
}

// A Bezier mix gain and a Bezier Cartesian path cut by every unit boundary.
// The reader places each control point at floor((t_start + round(t_duration
// * k / 256)) * 48000 / rate) (IAMF section 7.5.3); the renderer applies the
// gain of the curve at every sample and moves the object to the curve's
// position at every position update, as a per-sample step path computed here
// would. A control point at relative time 0 makes the curve linear.
void test_bezier_gain_and_cartesian_path() {
    const std::vector<CartesianSubblock> still{{1920, 0, {{0, 32767, 0}}}};
    // Gain ticks [0, 150), [150, 850), [850, 1280) at 32 kHz: samples [0, 225), [225, 1275), [1275, 1920).
    const std::vector<GainSubblock> gains{
        {150, 0, 0}, {700, 2, -18 * 256, 0, 6 * 256, 64}, {430, 4, 0, -6 * 256, -30 * 256, 0}};
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(curve_stream(gains, still), elements);
    const auto flat = decode(curve_stream({}, still), elements);
    CHECK(frames.size() == 4 && flat.size() == 4 && !frames[0].elements[0].position->subblocks.empty());
    // Each frame carries the subblocks overlapping it.
    const std::size_t overlapping[]{2, 1, 2, 1};
    for (std::size_t u = 0; u < 4; ++u) CHECK(frames[u].elements[0].mix_gain.subblocks.size() == overlapping[u]);
    const auto& bezier = frames[1].elements[0].mix_gain.subblocks[0];
    CHECK(bezier.animation == IamfAnimation::bezier && bezier.begin_sample == 225 && bezier.end_sample == 1275 &&
          bezier.values[0][0].control_sample == 487 && bezier.values[0][0].control == 6);
    // INTER_BEZIER starts where the Bezier ended; relative time 0 ignores the control point.
    const auto& last = frames[3].elements[0].mix_gain.subblocks[0];
    CHECK(last.animation == IamfAnimation::bezier && last.begin_sample == 1275 && last.end_sample == 1920 &&
          last.values[0][0].start == 0 && last.values[0][0].end == -6 && last.values[0][0].control_relative_time == 0 &&
          last.values[0][0].control_sample == 1275);
    auto gain_db = [](double n) {
        if (n < 225) return 0.0;
        if (n < 1275) return bezier_at(225, 487, 1275, -18, 6, 0, n);
        return -6.0 * (n - 1275) / (1920 - 1275);
    };
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::stereo, 48000, frame}, elements, d);
    auto reference = OarRenderer::create({OarTarget::stereo, 48000, frame}, elements, d);
    CHECK(r && reference);
    const auto out = render_all(*r, frames), base = render_all(*reference, flat);
    double largest = 0;
    for (std::size_t c = 0; c < 2; ++c)
        for (std::size_t n = 0; n < out[c].size(); ++n) {
            const double expected = base[c][n] * std::pow(10.0, gain_db(double(n)) / 20);
            largest = std::max(largest, std::abs(out[c][n] - expected));
        }
    CHECK(largest < 2e-6);

    // Position ticks at 48 kHz: STEP to 300, INTER_BEZIER to 1500 with a
    // control point and relative time per coordinate, INTER_LINEAR to 1920.
    const std::vector<CartesianSubblock> path{
        {300, 0, {{0, 32767, 0}}},
        {1200, 4, {{32767, 0, 16000}}, {{32767, 32767, 0}}, {{128, 200, 1}}},
        {420, 3, {{-20000, 20000, 0}}}};
    const auto moving = decode(curve_stream({}, path), elements);
    std::vector<IamfSubblock> p;
    for (const auto& f : moving)
        for (const auto& b : f.elements[0].position->subblocks)
            if (p.empty() || b.begin_sample != p.back().begin_sample) p.push_back(b);
    CHECK(moving[0].elements[0].position->type == IamfParameterType::cartesian && p.size() == 3);
    CHECK(p[1].animation == IamfAnimation::bezier && p[1].begin_sample == 300 && p[1].end_sample == 1500);
    // round(1200 * 128 / 256) = 600, round(1200 * 200 / 256) = 938, round(1200 / 256) = 5.
    CHECK(p[1].values[0][0].control_sample == 900 && p[1].values[0][1].control_sample == 1238 &&
          p[1].values[0][2].control_sample == 305);
    CHECK(p[1].values[0][0].start == 0 && p[1].values[0][1].start == 1 && p[1].values[0][0].end == 1 &&
          std::abs(p[1].values[0][2].end - 16000 / 32767.0) < 1e-7 && p[1].values[0][1].control == 1);
    auto position = [&](double n) {
        std::array<double, 3> xyz{};
        for (int c = 0; c < 3; ++c) {
            const auto& v = p[1].values[0][c];
            const auto& w = p[2].values[0][c];
            const double nc[]{900, 1238, 305};
            xyz[c] = n < 300    ? p[0].values[0][c].start
                     : n < 1500 ? bezier_at(300, nc[c], 1500, v.start, v.control, v.end, n)
                                : w.start + (w.end - w.start) * (n - 1500) / 420;
        }
        return xyz;
    };
    for (std::uint32_t unit : {1u, 32u, 480u}) {
        // The same frames with the path replaced by steps at each update's first sample.
        auto stepped = moving;
        for (auto& f : stepped) {
            auto& subblocks = f.elements[0].position->subblocks;
            subblocks.clear();
            for (std::int64_t n = f.info.start_sample; n < f.info.start_sample + frame; n += unit) {
                IamfSubblock s;
                s.begin_sample = s.block_start_sample = n;
                s.end_sample = n + unit;
                s.duration_ticks = unit;
                s.count = 1;
                const auto xyz = position(double(n));
                for (int c = 0; c < 3; ++c) s.values[0][c] = {xyz[c], xyz[c], 0, 0, n};
                subblocks.push_back(s);
            }
        }
        auto curved = OarRenderer::create({OarTarget::surround_5_1_4, 48000, frame, unit}, elements, d);
        auto steps = OarRenderer::create({OarTarget::surround_5_1_4, 48000, frame, unit}, elements, d);
        CHECK(curved && steps);
        const auto a = render_all(*curved, moving), b = render_all(*steps, stepped);
        double difference = 0, energy = 0;
        for (std::size_t c = 0; c < a.size(); ++c)
            for (std::size_t n = 0; n < a[c].size(); ++n) {
                difference = std::max(difference, double(std::abs(a[c][n] - b[c][n])));
                energy += double(a[c][n]) * a[c][n];
            }
        CHECK(difference < 1e-6 && energy > 1);
    }
}

// The bed alone at rates other than 48 kHz, rendered by liboar at the
// stream's rate to stereo: each channel stays on its loudspeaker, scaled by
// the -6 dB mix gain and the output mix gain of the 1 kHz clock, which holds
// 0 dB up to floor(3 * rate / 1000) and then falls linearly to -12 dB at the
// end of each 10 ms unit.
void test_rates_render() {
    for (const std::uint32_t rate : {16000u, 44100u, 96000u}) {
        const auto r = rate_stream(rate, 3, 16, false);
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(r.bytes, elements);
        CHECK(frames.size() == 3 && elements.size() == 1);
        OarDiagnostic d;
        auto oar = OarRenderer::create({OarTarget::stereo, rate, r.frame}, elements, d);
        CHECK(oar);
        const auto out = render_all(*oar, frames);
        const std::int64_t step = std::int64_t(RateStream::step_ticks) * rate / RateStream::parameter_rate;
        double largest = 0;
        for (std::size_t c = 0; c < 2; ++c) {
            CHECK(out[c].size() == 3 * r.frame);
            for (std::int64_t n = 0; n < std::int64_t(out[c].size()); ++n) {
                const auto k = n % r.frame;
                const double db = -6.0 - (k < step ? 0.0 : 12.0 * double(k - step) / double(r.frame - step));
                const double expected = tone(unsigned(1 + c), n) / 32768.0 * std::pow(10.0, db / 20);
                largest = std::max(largest, std::abs(out[c][std::size_t(n)] - expected));
            }
        }
        CHECK(largest < 2e-6);
        // Binaural filters are 48 kHz only.
        CHECK(!OarRenderer::create({OarTarget::binaural, rate, r.frame}, elements, d) &&
              d.status == OarStatus::unsupported);
    }
}

// Two stereo/5.1 elements. A presentation can carry one or both, with
// different headphone policies even for the same element ID.
Bytes headphone_layers(unsigned block = frame, unsigned units = 3, bool trimmed = false, unsigned padding = 23) {
    auto bytes = ia_sequence_header();
    append(bytes, lpcm_codec_config(1, block));
    for (unsigned i : {0u, 1u}) {
        const auto s = i * 4;
        append(bytes, layered_channel_element(10 + i, 1, {s, s + 1, s + 2, s + 3},
                                             {{1, 1, 1, 0x30, 3 * 256}, {2, 3, 1}},
                                             ScalableParameters{50 + i, 48000, block, 0, 0, 52 + i}));
    }
    MixElement direct{10, 30, -6 * 256}, locked{11, 31}, world{10, 32};
    locked.headphones_rendering_mode = 2;
    world.headphones_rendering_mode = 1;
    world.binaural_filter_profile = 1; // Direct, with a shorter tail than the locked bed.
    append(bytes, mix_presentation_obu(100, 48000, {direct}, 40, {}, {0, 1}));
    append(bytes, mix_presentation_obu(200, 48000, {locked, direct}, 41, {}, {0, 1}));
    append(bytes, mix_presentation_obu(300, 48000, {locked}, 42, {}, {0, 1}));
    append(bytes, mix_presentation_obu(400, 48000, {world}, 43, {}, {0, 1}));
    for (unsigned u = 0; u < units; ++u) {
        const auto start = trimmed && u == 0 ? block : trimmed && u == 1 ? 17u : 0u;
        const auto end = trimmed && u + 1 == units ? padding : 0u;
        append(bytes, obu(temporal_delimiter, {}));
        for (unsigned i : {0u, 1u}) append(bytes, demixing_block(50 + i, 0));
        for (unsigned i : {0u, 1u}) {
            std::vector<std::int16_t> stereo(2 * block), fronts(2 * block), zero(block);
            for (unsigned n = 0; n < block; ++n)
                for (unsigned c : {0u, 1u}) {
                    const auto t = u * block + n;
                    stereo[2 * n + c] = tone(4 * i + c, t) / 4;
                    fronts[2 * n + c] = tone(4 * i + c + 2, t) / 4;
                }
            append(bytes, lpcm_frame(4 * i, stereo, end, start));
            append(bytes, lpcm_frame(4 * i + 1, fronts, end, start));
            append(bytes, lpcm_frame(4 * i + 2, zero, end, start));
            append(bytes, lpcm_frame(4 * i + 3, zero, end, start));
        }
    }
    return bytes;
}

// Decode the complete stream with the destination selected from the start.
// The reference bypasses the playback cursor, including its seek and trim code.
using PlaybackPlanes = std::vector<std::vector<float>>;
PlaybackPlanes continuous(const Bytes& bytes, OarTarget target, unsigned system, unsigned id = 100) {
    IamfReader reader({.mix_presentation_id = id, .playback_sound_system = system},
                      target == OarTarget::binaural ? IamfPlayback::headphones : IamfPlayback::speakers);
    CHECK(reader.push(bytes) == IamfStatus::ok && reader.finish() == IamfStatus::ok);
    OarDiagnostic d;
    auto renderer = OarRenderer::create({target, 48000, frame}, reader.elements(), d);
    CHECK(renderer && !renderer->delay_samples());
    std::vector<IamfFrame> frames;
    while (auto f = reader.pop()) frames.push_back(std::move(*f));
    auto result = render_all(*renderer, frames);
    PlaybackPlanes tail;
    CHECK(renderer->drain(tail) == OarStatus::ok);
    for (std::size_t c = 0; c < result.size(); ++c)
        result[c].insert(result[c].end(), tail[c].begin(), tail[c].end());
    return result;
}

void read_matching(IamfPlaybackCursor& cursor, const PlaybackPlanes& expected, unsigned count, unsigned skip = 0) {
    CHECK(cursor.info().sample_rate == 48000 && !cursor.info().delay_samples);
    CHECK(cursor.info().channels.size() == expected.size());
    while (count) {
        PlaybackPlanes actual;
        const auto at = cursor.position();
        CHECK(cursor.read(count, actual).status == IamfPlaybackStatus::ok);
        CHECK(actual.size() == expected.size() && !actual.front().empty());
        const auto size = actual.front().size();
        CHECK(size <= count && cursor.position() == at + size);
        for (std::size_t c = 0; c < expected.size(); ++c) {
            CHECK(actual[c].size() == size && at + skip + size <= expected[c].size());
            CHECK(std::equal(actual[c].begin(), actual[c].end(), expected[c].begin() + skip + at));
        }
        count -= static_cast<unsigned>(size);
    }
}

std::unique_ptr<IamfPlaybackCursor> playback(const Bytes& bytes, IamfPlaybackSelection selection) {
    auto read = [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        CHECK(offset + out.size() <= bytes.size());
        std::copy_n(bytes.begin() + offset, out.size(), out.begin());
        return true;
    };
    IamfPlaybackResult result;
    return IamfPlaybackCursor::open(bytes.size(), read, selection, result);
}

void test_playback_layer_changes() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    const auto source = iamf_scalable::chain({.stereo_gain_q78 = 3 * 256, .top_gain_q78 = 2 * 256,
        .recon_gains = {{255, 255, 255, 255}, {128, 200, 64, 255}, {0, 255, 128, 30},
                        {255, 100, 200, 90}, {60, 60, 60, 60}, {255, 255, 255, 255}}});
    const auto& bytes = source.bytes;
    const auto base = continuous(bytes, stereo, 0);
    const auto second = continuous(bytes, surround_3_1_2, 11);
    const auto third = continuous(bytes, surround_5_1_2, 2);
    const auto highest = continuous(bytes, surround_7_1_4, 9);
    const auto seven = continuous(bytes, surround_7_1, 8);
    for (std::size_t u = 0; u < source.units.size(); ++u)
        for (unsigned n = 0; n < frame; ++n) {
            CHECK(base[0][u * frame + n] == source.units[u].l2[n]);
            CHECK(base[1][u * frame + n] == source.units[u].r2[n]);
        }

    bool refuse_late_reads = false;
    auto read = [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        if (refuse_late_reads && offset) return false;
        CHECK(offset + out.size() <= bytes.size());
        std::copy_n(bytes.begin() + offset, out.size(), out.begin());
        return true;
    };
    IamfPlaybackResult result;
    auto player = IamfPlaybackCursor::open(bytes.size(), read, {stereo}, result);
    CHECK(player && result.status == Status::ok);
    CHECK(player->info().mix_presentation_id == 100 && player->info().elements.at(0).loudspeaker_layout == 1);
    read_matching(*player, base, 113);
    CHECK(player->select({surround_3_1_2}).status == Status::ok);
    CHECK(player->position() == 113 && player->info().elements.at(0).loudspeaker_layout == 8);
    read_matching(*player, second, frame - 113);
    CHECK(player->select({surround_5_1_2}).status == Status::ok);
    CHECK(player->position() == frame && player->info().elements.at(0).loudspeaker_layout == 3);
    read_matching(*player, third, frame);
    CHECK(player->select({surround_7_1_4}).status == Status::ok);
    CHECK(player->position() == 2 * frame && player->info().elements.at(0).loudspeaker_layout == 7);
    read_matching(*player, highest, 2 * frame + 9);

    // The active decoder has reached a later input page. The 7.1 target
    // keeps its 7.1.4 layer. A stereo switch must replay the missing page.
    refuse_late_reads = true;
    CHECK(player->select({surround_7_1}).status == Status::ok);
    CHECK(player->info().elements.at(0).loudspeaker_layout == 7 && player->info().channels.size() == 8);
    read_matching(*player, seven, 15);
    CHECK(player->select({stereo}).status == Status::read_error);
    CHECK(player->position() == 4 * frame + 24 && player->info().target == surround_7_1);
    read_matching(*player, seven, frame);
    refuse_late_reads = false;
    CHECK(player->select({stereo}).status == Status::ok);
    read_matching(*player, base, frame - 24);

    PlaybackPlanes out;
    CHECK(player->read(1, out).status == Status::end_of_stream && out.empty());
    CHECK(player->drain(out).status == Status::end_of_stream && out.empty());
    CHECK(player->seek(2 * frame + 4, IamfPlaybackSelection{surround_7_1_4}).status == Status::ok);
    read_matching(*player, highest, 21);
    CHECK(player->seek(2 * frame + 3).status == Status::ok);
    read_matching(*player, highest, 2 * frame);

    // Re-enter the enhancement layer on a unit boundary. Its saved page
    // covers the rest of the stream, including the final recon gain change.
    CHECK(player->select({stereo}).status == Status::ok);
    read_matching(*player, base, frame - 3);
    refuse_late_reads = true;
    CHECK(player->select({surround_7_1_4}).status == Status::ok);
    read_matching(*player, highest, frame);
    // A point before the saved stereo unit still needs the stream prefix.
    CHECK(player->seek(2 * frame, IamfPlaybackSelection{stereo}).status == Status::ok);
    read_matching(*player, base, frame);

    // A late first switch on a one-pass source needs the accumulated
    // downmix weights and the preceding reconstruction gains.
    std::size_t offset = 0;
    auto next = [&](std::span<std::uint8_t> chunk) {
        const auto count = std::min(chunk.size(), bytes.size() - offset);
        std::copy_n(bytes.begin() + offset, count, chunk.begin());
        offset += count;
        return count;
    };
    player = IamfPlaybackCursor::open_stream(next, {stereo}, surround_7_1_4, result);
    CHECK(player && result.status == Status::ok);
    read_matching(*player, base, 3 * frame + 7);
    CHECK(player->select({surround_7_1_4}).status == Status::ok);
    CHECK(player->info().elements.at(0).channels == 12);
    read_matching(*player, highest, 2 * frame - 7);
    CHECK(player->select({stereo}).status == Status::ok);
    read_matching(*player, base, frame);
    CHECK(player->read(1, out).status == Status::end_of_stream && offset == bytes.size());
}

// The reader delivers short chunks crossing OBU, frame and page boundaries.
// A direct and a filtered element use different layers on headphones. The
// filtered path must include audio played while the speakers were active.
void test_stream_headphone_switch(unsigned speaker_mix) {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    constexpr unsigned units = 28, skip = frame + 17, valid = units * frame - skip - 23;
    const auto bytes = headphone_layers(frame, units, true);
    const auto speakers = continuous(bytes, surround_5_1, 1, speaker_mix);
    const auto ears = continuous(bytes, binaural, 0, 200);
    std::size_t offset = 0, calls = 0;
    auto next = [&](std::span<std::uint8_t> chunk) {
        constexpr std::array<std::size_t, 5> sizes{1, 2, 79, 523, 16931};
        const auto count = std::min({chunk.size(), bytes.size() - offset, sizes[calls++ % sizes.size()]});
        std::copy_n(bytes.begin() + offset, count, chunk.begin());
        offset += count;
        return count;
    };
    IamfPlaybackResult result;
    auto player = IamfPlaybackCursor::open_stream(next, {surround_5_1, speaker_mix}, {binaural, 200}, result);
    CHECK(player && player->info().mix_presentation_id == speaker_mix && player->info().elements.at(0).channels == 6);
    read_matching(*player, speakers, 20 * frame - skip, skip);
    const auto before = calls;
    CHECK(player->select({binaural, 200}).status == Status::ok && calls == before);
    CHECK(player->info().elements.at(0).channels == 2 && player->info().elements.at(1).channels == 6);
    read_matching(*player, ears, 107, skip);
    CHECK(player->select({surround_5_1, 300}).status == Status::unsupported);
    CHECK(player->select({stereo}).status == Status::unsupported);
    CHECK(player->seek(0).status == Status::unsupported);
    CHECK(player->position() == 20 * frame - skip + 107 && player->info().target == binaural);
    read_matching(*player, ears, 63, skip);
    CHECK(player->select({surround_5_1, speaker_mix}).status == Status::ok);
    read_matching(*player, speakers, 7 * frame - 170 + 41, skip);
    CHECK(player->select({binaural, 200}).status == Status::ok);
    read_matching(*player, ears, frame - 23 - 41, skip);
    PlaybackPlanes out;
    CHECK(player->position() == valid && player->read(1, out).status == Status::end_of_stream);
    CHECK(offset == bytes.size() && player->select({surround_5_1}).status == Status::invalid_state);
    CHECK(player->drain(out).status == Status::ok && out.size() == 2);
    for (unsigned c : {0u, 1u}) {
        CHECK(out[c].size() == 8191);
        CHECK(std::equal(out[c].begin(), out[c].end(), ears[c].begin() + skip + valid));
    }
    CHECK(player->drain(out).status == Status::end_of_stream && out.empty());
}

auto sequential(const Bytes& bytes) {
    return [input = std::span(bytes)](std::span<std::uint8_t> chunk) mutable {
        const auto count = std::min(input.size(), chunk.size());
        std::copy_n(input.begin(), count, chunk.begin());
        input = input.subspan(count);
        return count;
    };
}

// Every output must be the same length and start at the same valid sample,
// regardless of which substreams completed first or which output is selected.
void test_stream_outputs() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    // The shorter filter response fits entirely inside the last padded block.
    constexpr unsigned units = 14, skip = frame + 17, padding = 301, valid = units * frame - skip - padding;
    const auto bytes = headphone_layers(frame, units, true, padding);
    const std::array<IamfPlaybackSelection, 5> choices{{
        {binaural}, {surround_5_1, 300}, {binaural, 400}, {binaural, 200}, {surround_5_1}}};
    const std::array expected{
        continuous(bytes, binaural, 0, 100), continuous(bytes, surround_5_1, 1, 300), continuous(bytes, binaural, 0, 400),
        continuous(bytes, binaural, 0, 200), continuous(bytes, surround_5_1, 1, 100)};
    constexpr std::array tails{0u, 0u, 255u, 8191u, 0u};
    std::size_t at = 0, calls = 0;
    auto next = [&](std::span<std::uint8_t> chunk) {
        constexpr std::array<std::size_t, 4> sizes{1, 89, 2, 4051};
        const auto count = std::min({chunk.size(), bytes.size() - at, sizes[calls++ % sizes.size()]});
        std::copy_n(bytes.begin() + at, count, chunk.begin());
        at += count;
        return count;
    };
    IamfPlaybackResult result;
    auto player = IamfPlaybackCursor::open_stream(next, choices, result);
    CHECK(player && player->outputs().size() == choices.size() && at < bytes.size());
    const auto info = player->outputs();
    for (std::size_t i = 0; i < info.size(); ++i) {
        CHECK(info[i].target == choices[i].target);
        CHECK(info[i].mix_presentation_id == choices[i].mix_presentation_id.value_or(100));
        CHECK(info[i].channels.size() == expected[i].size() && info[i].tail_samples == tails[i]);
    }
    std::vector<PlaybackPlanes> out;
    CHECK(player->drain_all(out).status == Status::invalid_state);
    CHECK(player->read_all(0, out).status == Status::invalid_argument && player->position() == 0);
    for (unsigned n = 0, block = 0; n < valid; ++block) {
        const auto selection = block % choices.size();
        const auto before = calls;
        CHECK(player->select({info[selection].target, info[selection].mix_presentation_id}).status == Status::ok);
        CHECK(calls == before && player->position() == n);
        constexpr unsigned limit = 137;
        const auto length = std::min({limit, frame - (skip + n) % frame, valid - n});
        CHECK(player->read_all(limit, out).status == Status::ok && out.size() == expected.size());
        CHECK(player->info().target == info[selection].target &&
              player->info().mix_presentation_id == info[selection].mix_presentation_id);
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK(out[i].size() == expected[i].size());
            for (std::size_t c = 0; c < out[i].size(); ++c) {
                CHECK(out[i][c].size() == length);
                CHECK(std::equal(out[i][c].begin(), out[i][c].end(), expected[i][c].begin() + skip + n));
            }
        }
        n += length;
        CHECK(player->position() == n);
    }
    CHECK(player->read_all(1, out).status == Status::end_of_stream && out.empty() && at == bytes.size());
    CHECK(player->drain_all(out).status == Status::ok && out.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(out[i].size() == (tails[i] ? 2 : 0));
        for (std::size_t c = 0; c < out[i].size(); ++c) {
            CHECK(out[i][c].size() == tails[i]);
            CHECK(std::equal(out[i][c].begin(), out[i][c].end(), expected[i][c].begin() + skip + valid));
        }
    }
    CHECK(player->drain_all(out).status == Status::end_of_stream && out.empty() && player->position() == valid);
}

// The bed is ready before the two objects. Both presentations render to
// headphones, with different gain stages on a shared 32 kHz parameter clock.
void test_stream_mix_clocks() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    const auto bytes = shared_parameter_stream(1);
    const auto full = continuous(bytes, binaural, 0, 100);
    const auto bed = continuous(bytes, binaural, 0, 200);
    const auto speakers = continuous(bytes, surround_5_1, 1, 200);
    CHECK(full != bed && bed.at(0).size() == 4 * frame + 8191);
    IamfPlaybackResult result;
    const std::array<IamfPlaybackSelection, 3> choices{{{binaural}, {binaural, 200}, {surround_5_1, 200}}};
    auto player = IamfPlaybackCursor::open_stream(sequential(bytes), choices, result);
    CHECK(player && player->info().mix_presentation_id == 100);
    read_matching(*player, full, 113);
    CHECK(player->select({binaural, 200}).status == Status::ok && player->info().elements.size() == 1);
    read_matching(*player, bed, 73);
    CHECK(player->select({surround_5_1}).status == Status::ok);
    read_matching(*player, speakers, frame - 73 - 13);
    std::vector<PlaybackPlanes> outputs;
    CHECK(player->read_all(13, outputs).status == Status::ok && outputs.size() == 3 && player->position() == frame + 113);
    const std::array references{&full, &bed, &speakers};
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        const auto& channel = outputs[i].at(0);
        CHECK(channel.size() == 13 && std::equal(channel.begin(), channel.end(), (*references[i])[0].begin() + frame + 100));
    }
    CHECK(player->select({binaural}).status == Status::ok && player->info().mix_presentation_id == 200);
    CHECK(player->select({binaural, 100}).status == Status::ok && player->info().elements.size() == 3);
    read_matching(*player, full, 2 * frame - 113);
    CHECK(player->select({binaural, 200}).status == Status::ok);
    read_matching(*player, bed, frame);
    PlaybackPlanes tail;
    CHECK(player->read(1, tail).status == Status::end_of_stream && player->drain(tail).status == Status::ok);
    for (unsigned c : {0u, 1u}) {
        CHECK(tail.at(c).size() == 8191);
        CHECK(std::equal(tail[c].begin(), tail[c].end(), bed[c].begin() + 4 * frame));
    }
    CHECK(player->drain_all(outputs).status == Status::end_of_stream && outputs.empty());
}

void test_stream_mix_errors() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    IamfPlaybackResult result;
    const auto descriptors = [](unsigned count = frame, unsigned rate = 48000) {
        // libiamf can admit mismatched codec clocks in a Base stream.
        const unsigned codec = count == frame && rate == 48000 ? 1 : 2;
        auto bytes = ia_sequence_header(1, 1);
        append(bytes, lpcm_codec_config(1, frame));
        if (codec == 2) append(bytes, lpcm_codec_config(2, count, 16, rate));
        append(bytes, channel_element(10, 1, {0}, 1, 1));
        append(bytes, channel_element(20, codec, {1}, 1, 1));
        append(bytes, mix_presentation_obu(100, 48000, {{10, 30}}, 32));
        append(bytes, mix_presentation_obu(200, rate, {{20, 31}}, 33));
        return bytes;
    };
    auto bytes = descriptors();
    const auto first = bytes.size();
    const std::vector<std::int16_t> pcm(2 * frame, 2000);
    append(bytes, lpcm_frame(0, pcm, 0, 7));
    append(bytes, lpcm_frame(1, pcm, 0, 7));
    const auto last = bytes.size();
    append(bytes, lpcm_frame(0, pcm, 13));
    append(bytes, lpcm_frame(1, pcm, 15));
    // Reject an empty list or a known duplicate before taking any bytes
    // from the one-pass input. The third entry inherits mix 100.
    const std::array<IamfPlaybackSelection, 3> repeated{{{stereo, 100}, {stereo, 200}, {stereo}}};
    auto unavailable = [](std::span<std::uint8_t>) { return std::nullopt; };
    CHECK(!IamfPlaybackCursor::open_stream(unavailable, {}, result) && result.status == Status::invalid_argument);
    CHECK(!IamfPlaybackCursor::open_stream(unavailable, repeated, result) && result.status == Status::invalid_argument);
    CHECK(!IamfPlaybackCursor::open_stream(sequential(bytes), {stereo}, {stereo, 100}, result));
    CHECK(result.status == Status::invalid_argument);
    CHECK(!IamfPlaybackCursor::open_stream(sequential(bytes), {stereo}, {stereo, 999}, result));
    CHECK(result.status == Status::not_found);
    const std::array<IamfPlaybackSelection, 3> duplicates{{{stereo}, {surround_5_1}, {surround_5_1, 100}}};
    CHECK(!IamfPlaybackCursor::open_stream(sequential(bytes), duplicates, result));
    CHECK(result.status == Status::invalid_argument);
    // The conflicting end trim is irrelevant when only the first mix runs.
    const std::array<IamfPlaybackSelection, 3> choices{{{stereo}, {surround_5_1}, {stereo, 200}}};
    auto single = IamfPlaybackCursor::open_stream(sequential(bytes), std::span(choices).first(1), result);
    std::vector<PlaybackPlanes> out;
    CHECK(single && single->read_all(frame, out).status == Status::ok && out.size() == 1);
    CHECK(single->read_all(frame, out).status == Status::ok && out[0].at(0).size() == frame - 13);
    CHECK(single->read_all(1, out).status == Status::end_of_stream);
    // With both mixes selected, none may deliver samples from the last unit.
    auto player = IamfPlaybackCursor::open_stream(sequential(bytes), choices, result);
    CHECK(player && player->select({stereo, 200}).status == Status::ok);
    CHECK(player->read_all(frame, out).status == Status::ok && out.at(0).at(0).size() == frame - 7);
    const auto error = player->read_all(frame, out);
    CHECK(error.status == Status::unsupported && error.byte_offset == last && out.empty());
    CHECK(player->position() == frame - 7 && player->select({stereo, 100}).status == Status::invalid_state);
    bytes.resize(first);
    append(bytes, lpcm_frame(0, pcm, 0, 7));
    append(bytes, lpcm_frame(1, pcm, 0, 5));
    CHECK(!IamfPlaybackCursor::open_stream(sequential(bytes), {stereo}, {stereo, 200}, result));
    CHECK(result.status == Status::unsupported && result.byte_offset == first);
    for (const auto [count, rate] : {std::array{frame, 44100u}, std::array{2 * frame, 48000u}}) {
        bytes = descriptors(count, rate);
        const auto offset = bytes.size();
        append(bytes, lpcm_frame(0, pcm));
        append(bytes, lpcm_frame(1, std::vector<std::int16_t>(2 * count, 1000)));
        CHECK(!IamfPlaybackCursor::open_stream(sequential(bytes), {stereo}, {stereo, 200}, result));
        CHECK(result.status == Status::unsupported && result.byte_offset == offset);
    }
}

void test_stream_input_errors() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    // The alternate's mixed headphone modes require complete OBR blocks.
    const auto small = headphone_layers(16);
    IamfPlaybackResult result;
    CHECK(!IamfPlaybackCursor::open_stream(sequential(small), {stereo, 200}, binaural, result));
    CHECK(result.status == Status::unsupported);

    const auto bytes = headphone_layers();
    const auto reference = continuous(bytes, surround_5_1, 1, 300);
    for (const bool failed : {false, true}) {
        std::size_t offset = 0;
        auto next = [&](std::span<std::uint8_t> chunk) -> std::optional<std::size_t> {
            const auto count = std::min(chunk.size(), bytes.size() - 1 - offset);
            if (!count && failed) return std::nullopt;
            std::copy_n(bytes.begin() + offset, count, chunk.begin());
            offset += count;
            return count;
        };
        auto player = IamfPlaybackCursor::open_stream(next, {stereo, 300}, surround_5_1, result);
        CHECK(player && player->select({surround_5_1}).status == Status::ok);
        read_matching(*player, reference, 2 * frame);
        PlaybackPlanes out;
        const auto error = player->read(1, out);
        CHECK(error.status == (failed ? Status::read_error : Status::decode_error));
        if (failed) CHECK(error.byte_offset == bytes.size() - 1);
        CHECK(player->position() == 2 * frame && out.empty());
        CHECK(player->read(1, out).status == error.status);
    }
}

// Mixed headphone modes, presentation-specific substreams and a whole
// pre-skip frame. A padded last frame already contains part of the tail.
void test_playback_presentations() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    const auto bytes = headphone_layers(frame, 5, true);
    constexpr auto skip = frame + 17, valid = 5 * frame - skip - 23;
    const auto direct = continuous(bytes, binaural, 0, 100), mixed = continuous(bytes, binaural, 0, 200);
    const auto world = continuous(bytes, binaural, 0, 400), speakers = continuous(bytes, surround_5_1, 1, 300);
    auto player = playback(bytes, {binaural});
    CHECK(player && player->info().elements[0].channels == 2 && !player->info().tail_samples);
    read_matching(*player, direct, 500, skip);
    CHECK(player->select({binaural, 200}).status == Status::ok);
    CHECK(player->position() == 500 && player->info().mix_presentation_id == 200);
    CHECK(player->info().elements.size() == 2 && player->info().elements[0].channels == 2 &&
          player->info().elements[1].channels == 6);
    read_matching(*player, mixed, 143, skip);
    CHECK(player->select({surround_5_1, 300}).status == Status::ok);
    CHECK(player->position() == 643 && player->info().elements[0].id == 11);
    read_matching(*player, speakers, 301, skip);
    CHECK(player->seek(123, IamfPlaybackSelection{binaural, 400}).status == Status::ok);
    CHECK(player->position() == 123 && player->info().elements[0].channels == 6);
    read_matching(*player, world, 1011, skip);
    CHECK(player->select({binaural, 200}).status == Status::ok);
    CHECK(player->seek(valid + 1).status == Status::not_found);
    CHECK(player->select({stereo, 999}).status == Status::not_found);
    CHECK(player->position() == 1134 && player->info().mix_presentation_id == 200);
    PlaybackPlanes tail;
    CHECK(player->drain(tail).status == Status::invalid_state);
    read_matching(*player, mixed, valid - 1134, skip);
    CHECK(player->read(1, tail).status == Status::end_of_stream);
    CHECK(player->drain(tail).status == Status::ok && player->position() == valid);
    CHECK(player->info().tail_samples == 8191 && tail.size() == 2);
    for (unsigned c : {0u, 1u}) {
        CHECK(tail[c].size() == 8191 && std::any_of(tail[c].begin(), tail[c].end(), [](float x) { return x != 0; }));
        CHECK(std::equal(tail[c].begin(), tail[c].end(), mixed[c].begin() + skip + valid));
    }
    CHECK(player->drain(tail).status == Status::end_of_stream && tail.empty());
    CHECK(player->seek(0).status == Status::ok);
    read_matching(*player, mixed, valid, skip);
}

// The two presentations share a seekable source but have independent reads,
// selected layers and convolution history. Once both have reached the middle,
// make the prefix unavailable and compare against uninterrupted playback.
void test_playback_checkpoints() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    constexpr unsigned units = 96, skip = frame + 17, valid = units * frame - skip - 23;
    const auto bytes = headphone_layers(frame, units, true);
    const auto direct = continuous(bytes, binaural, 0, 100);
    const auto mixed = continuous(bytes, binaural, 0, 200);
    std::uint64_t floor = 0, last_end = 0;
    auto read = [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        if (offset < floor) return false;
        CHECK(offset + out.size() <= bytes.size());
        std::copy_n(bytes.begin() + offset, out.size(), out.begin());
        last_end = offset + out.size();
        return true;
    };
    IamfPlaybackResult result;
    auto player = IamfPlaybackCursor::open(bytes.size(), read, {binaural, 200}, result);
    CHECK(player);
    read_matching(*player, mixed, 39 * frame + 97 - skip, skip);
    const auto saved = last_end;
    CHECK(player->select({binaural, 100}).status == Status::ok);
    floor = std::min(saved, last_end);
    read_matching(*player, direct, 13 * frame - 97, skip);
    CHECK(player->select({binaural, 200}).status == Status::ok);
    read_matching(*player, mixed, 24, skip);

    // The saved unit ends at the switch point. A seek can also reuse the
    // beginning of its PCM, without feeding that unit to the renderer twice.
    CHECK(player->seek(52 * frame - skip - 113, IamfPlaybackSelection{binaural, 100}).status == Status::ok);
    read_matching(*player, direct, 113 + 9 * frame + 51, skip);
    CHECK(player->select({binaural, 200}).status == Status::ok);
    read_matching(*player, mixed, 12 * frame, skip);

    // An I/O error while advancing the saved mix must leave the current
    // mix's unread PCM, next source offset and complete filter tail intact.
    floor = bytes.size();
    const auto at = player->position();
    const auto failure = player->select({binaural, 100});
    CHECK(failure.status == Status::read_error && failure.byte_offset >= saved);
    CHECK(player->position() == at && player->info().mix_presentation_id == 200);
    floor = saved;
    read_matching(*player, mixed, valid - static_cast<unsigned>(at), skip);
    PlaybackPlanes tail;
    CHECK(player->read(1, tail).status == Status::end_of_stream);
    CHECK(player->drain(tail).status == Status::ok);
    for (unsigned c : {0u, 1u}) {
        CHECK(tail.at(c).size() == 8191);
        CHECK(std::equal(tail[c].begin(), tail[c].end(), mixed[c].begin() + skip + valid));
    }
}

// Position interpolation at an intra-frame switch needs the panning gains
// at the end of the preceding block, including on the very first sample.
void test_playback_speaker_history() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    const auto bytes = stream({110, -30, -110, 30});
    const auto reference = continuous(bytes, surround_5_1, 1);
    for (const auto initial : {stereo, surround_5_1}) {
        auto player = playback(bytes, {initial});
        CHECK(player);
        // A previously selected speaker renderer can itself be a checkpoint.
        if (initial == surround_5_1) read_matching(*player, reference, frame + 23);
        CHECK(player->seek(2 * frame + 37, IamfPlaybackSelection{stereo}).status == Status::ok);
        CHECK(player->select({surround_5_1}).status == Status::ok);
        CHECK(player->seek(2 * frame).status == Status::ok);
        read_matching(*player, reference, 2 * frame);
    }
}

// The last unit still has presentation 100's audio. Presentation 300 needs
// another substream. A switch on that exact boundary must fail before commit.
void test_playback_incomplete_destination() {
    using enum OarTarget;
    using Status = IamfPlaybackStatus;
    auto bytes = headphone_layers();
    const auto surround = continuous(bytes, surround_5_1, 1, 300);
    bytes.resize(bytes.size() - lpcm_frame(7, std::vector<std::int16_t>(frame)).size());
    const auto reference = continuous(bytes, stereo, 0);
    auto player = playback(bytes, {surround_5_1, 300});
    CHECK(player);
    read_matching(*player, surround, frame + 1);
    CHECK(player->select({stereo, 100}).status == Status::ok);
    read_matching(*player, reference, frame - 1);
    CHECK(player->select({surround_5_1, 300}).status == Status::decode_error);
    CHECK(player->info().mix_presentation_id == 100 && player->position() == 2 * frame);
    read_matching(*player, reference, frame);

    // On a stream both selections are required, even before the first switch.
    IamfPlaybackResult result;
    player = IamfPlaybackCursor::open_stream(sequential(bytes), {stereo}, {surround_5_1, 300}, result);
    CHECK(player);
    read_matching(*player, reference, 2 * frame);
    PlaybackPlanes out;
    CHECK(player->read(frame, out).status == Status::decode_error && out.empty());
    CHECK(player->position() == 2 * frame);
}

// A fully trimmed sequence has no response of its own. One valid impulse
// still has a response even when seeking directly to the valid endpoint.
void test_playback_priming_tail() {
    using Status = IamfPlaybackStatus;
    for (const unsigned valid : {0u, 1u}) {
        auto bytes = ia_sequence_header();
        append(bytes, lpcm_codec_config(1, frame));
        append(bytes, object_element(10, 1, {0}));
        append(bytes, mix_presentation_obu(100, 48000, {{10, 30, 0, 40, {{110, 0, 127}}}}, 32));
        append(bytes, lpcm_frame(0, std::vector<std::int16_t>(frame, 8192), 0, frame - valid));
        auto player = playback(bytes, {OarTarget::binaural});
        CHECK(player && player->info().tail_samples == 8191);
        CHECK(player->seek(valid).status == Status::ok && player->position() == valid);
        PlaybackPlanes out;
        CHECK(player->read(1, out).status == Status::end_of_stream);
        if (valid) {
            CHECK(player->drain(out).status == Status::ok && out.size() == 2);
            for (const auto& ear : out)
                CHECK(ear.size() == 8191 && std::any_of(ear.begin(), ear.end(), [](float x) { return x != 0; }));
        }
        CHECK(player->drain(out).status == Status::end_of_stream && out.empty());
    }
}

void test_headphone_layer_selection() {
    const auto bytes = headphone_layers();
    const IamfReaderConfig limited{.mix_presentation_id = 100, .max_channels = 2};
    const auto full = iamf_presentation_support(bytes, limited);
    CHECK(full && full->status == IamfStatus::resource_limit);
    CHECK(!iamf_presentation_support(bytes, limited, IamfPlayback::headphones));
    // Mixed policies select the backend's binaural layout, which needs
    // complete OBR blocks even though the reader exposes pre-render PCM.
    const auto small = iamf_presentation_support(headphone_layers(16), {.mix_presentation_id = 200},
                                                 IamfPlayback::headphones);
    CHECK(small && small->status == IamfStatus::unsupported);

    auto play = [&](unsigned id) {
        IamfReader reader({.mix_presentation_id = id, .epoch = 9, .start_sample = -17}, IamfPlayback::headphones);
        CHECK(reader.push(bytes) == IamfStatus::ok);
        reader.reset();
        for (auto rest = std::span(bytes); !rest.empty();) {
            const auto part = rest.first(std::min<std::size_t>(337, rest.size()));
            const auto status = reader.push(part);
            CHECK(status == IamfStatus::ok || status == IamfStatus::need_input);
            rest = rest.subspan(part.size());
        }
        CHECK(reader.finish() == IamfStatus::ok && reader.mix_presentation_id() == id);
        const auto& elements = reader.elements();
        CHECK(elements.size() == (id == 200 ? 2u : 1u));
        CHECK(elements.front().id == (id == 300 ? 11u : 10u));
        CHECK(elements.back().id == (id == 200 || id == 300 ? 11u : 10u));
        OarDiagnostic d;
        auto ears = OarRenderer::create({OarTarget::binaural, 48000, frame}, elements, d, "oar-direct");
        CHECK(ears && !ears->delay_samples() && ears->tail_samples() == (id == 100 ? 0u : 255u));
        std::vector<IamfFrame> frames;
        while (auto f = reader.pop()) {
            CHECK(f->unit == frames.size() && f->info.epoch == 9 && f->scene);
            CHECK(f->info.start_sample == std::int64_t(frame * f->unit) - 17);
            for (const auto& e : f->elements) {
                const bool direct = e.element_id == 10 && id != 400;
                CHECK(e.planes.size() == (direct ? 2u : 6u));
                const unsigned signal = 4 * (e.element_id - 10);
                for (unsigned c : {0u, 1u}) {
                    for (unsigned n = 0; n < frame; ++n) {
                        const auto t = std::int64_t(frame * f->unit + n);
                        const double base = (tone(signal + c, t) / 4) / 32768.0;
                        const double front = (tone(signal + c + 2, t) / 4) / 32768.0;
                        CHECK(e.planes[c].samples[n] == (direct ? base : front));
                        if (!direct) {
                            const double surround = (base * std::pow(10.0, 3.0 / 20) - front) / 0.707;
                            CHECK(std::abs(e.planes[c + 4].samples[n] - surround) < 1e-6);
                        }
                    }
                }
            }
            frames.push_back(std::move(*f));
        }
        CHECK(frames.size() == 3);
        auto out = render_all(*ears, frames);
        std::vector<std::vector<float>> tail;
        CHECK(ears->drain(tail) == OarStatus::ok);
        for (unsigned c : {0u, 1u}) out[c].insert(out[c].end(), tail[c].begin(), tail[c].end());
        return out;
    };
    const auto stereo = play(100), mix = play(200), locked = play(300), world = play(400);
    for (unsigned c : {0u, 1u}) {
        CHECK(stereo[c].size() == 3 * frame && mix[c].size() == 3 * frame + 255);
        for (const auto* filtered : {&locked[c], &world[c]}) {
            CHECK(filtered->size() == mix[c].size());
            CHECK(std::any_of(filtered->begin() + 3 * frame, filtered->end(), [](float x) { return std::abs(x) > 1e-5; }));
        }
        for (unsigned n = 0; n < mix[c].size(); ++n) {
            const double base = n < 3 * frame ? (tone(c, n) / 4) / 32768.0 * std::pow(10.0, -6.0 / 20) : 0;
            if (n < 3 * frame) CHECK(std::abs(stereo[c][n] - base) < 1e-6);
            CHECK(std::abs(mix[c][n] - locked[c][n] - base) < 2e-6);
        }
    }
}

// IAMF layout 9 carries left and right ear signals. A zero-order scene
// carries a single omnidirectional signal for both ears (OAR §4.2.2).
void test_binaural_passthrough() {
    for (const bool mono : {true, false}) {
        auto bytes = ia_sequence_header();
        append(bytes, lpcm_codec_config(1, frame));
        append(bytes, mono ? ambisonics_element(20, 1, {0}, {0}) : channel_element(20, 1, {0}, 9, 1));
        append(bytes, mix_presentation_obu(100, 48000, {{20, 31, -6 * 256, {}, {}}}, 32));
        append(bytes, obu(temporal_delimiter, {}));
        append(bytes, gain_block(32, {{frame, 1, 0, -12 * 256}}));
        std::vector<std::int16_t> samples((mono ? 1 : 2) * frame);
        samples.front() = samples.back() = 12345;
        samples[mono ? 7 : 14] = 8192;
        if (!mono) samples[201] = -16384;
        append(bytes, lpcm_frame(0, samples, 3, 2));

        std::vector<IamfElementInfo> elements;
        const auto frames = decode(bytes, elements);
        CHECK(frames.size() == 1 && elements.size() == 1);
        CHECK(bool(frames.front().scene) == mono);
        OarDiagnostic d;
        for (unsigned mode : {0u, 1u, 2u}) {
            elements.front().headphones_rendering_mode = mode;
            auto ears = OarRenderer::create({OarTarget::binaural, 48000, frame}, elements, d, "oar-reverberant");
            CHECK(ears && !ears->delay_samples() && !ears->tail_samples());
            CHECK(ears->add_head_pose(0, {0, 0, 0, 1}) == OarStatus::ok);
            const auto out = render_all(*ears, frames);
            for (unsigned ear = 0; ear < 2; ++ear)
                for (unsigned n = 0; n < frame; ++n) {
                    const double gain = std::pow(10.0, (-6.0 - 12.0 * n / frame) / 20);
                    const double source = n == 7 && (mono || !ear) ? 0.25 : n == 100 && !mono && ear ? -0.5 : 0;
                    CHECK(std::abs(out[ear][n] - source * gain) < 1e-6);
                }
            std::vector<std::vector<float>> tail;
            CHECK(ears->drain(tail) == OarStatus::ok && tail.size() == 2 && tail[0].empty() && tail[1].empty());
        }
    }
}

void test_stream_to_loudspeakers_and_ears() {
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(stream({30, 30, -110, -110}), elements);
    CHECK(frames.size() == 4 && elements.size() == 2);
    for (auto target : {OarTarget::surround_5_1, OarTarget::binaural}) {
        OarDiagnostic d;
        auto r = OarRenderer::create({target, 48000, frame}, elements, d);
        CHECK(r);
        std::vector<std::vector<float>> all(r->channels().size());
        for (const auto& f : frames) {
            std::vector<std::vector<float>> out;
            CHECK(r->render(f, out) == OarStatus::ok);
            for (std::size_t c = 0; c < out.size(); ++c) {
                for (float v : out[c]) CHECK(std::isfinite(v));
                all[c].insert(all[c].end(), out[c].begin(), out[c].end());
            }
        }
        // The bed's left signal leads the first output, its right signal the second.
        std::vector<float> left, right;
        for (const auto& f : frames) {
            for (const auto& e : f.elements)
                if (e.element_id == 20) {
                    left.insert(left.end(), e.planes[0].samples.begin(), e.planes[0].samples.end());
                    right.insert(right.end(), e.planes[1].samples.begin(), e.planes[1].samples.end());
                }
        }
        if (target == OarTarget::surround_5_1) {
            CHECK(correlation(all[0], left) > correlation(all[0], right) + 0.2);
            CHECK(correlation(all[1], right) > correlation(all[1], left) + 0.2);
        }
        // Headphones rendering mode 0 renders a channel element as stereo: the
        // bed reaches the ears directly, so their correlation with it stays high.
        if (target == OarTarget::binaural) CHECK(correlation(all[0], left) > 0.3 && correlation(all[1], right) > 0.3);
    }
}


// A 9.1.6 element (expanded_layout_stream() of fixtures/iamf_stream.hpp)
// rendered to OAR's 9.1.6 target: each coded channel's impulse reaches the
// output of its loudspeaker alone, at its own time and sign, scaled by the
// element's -6 dB mix gain: OAR takes the element as its 9.1.6 input, whose
// channel order is the order libiamf delivers. Rendered to 7.1.4, liboar's
// own conversion keeps the channels 7.1.4 has and folds FL/FR (+-60 degrees)
// into the front and side pairs and TpSiL/TpSiR into the top front and top
// rear pairs, each at -3 dB; every output is that sum, sample by sample.
// The binaural target takes the element too.
void test_expanded_916_renders_to_its_loudspeakers() {
    using R = SpeakerRole;
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(expanded_layout_stream(8, 9, 7), elements);
    CHECK(frames.size() == 2 && elements.size() == 1 && elements[0].loudspeaker_layout == 15u &&
          elements[0].expanded_loudspeaker_layout == 8u);
    struct Feed {
        unsigned coded;
        double weight;
    };
    const double half = std::sqrt(0.5);
    // Coded channels feeding each output role.
    const std::vector<std::pair<R, std::vector<Feed>>> full{
        {R::front_left, {{0, 1}}},       {R::front_right, {{1, 1}}},      {R::wide_left, {{2, 1}}},
        {R::wide_right, {{3, 1}}},       {R::side_left, {{4, 1}}},        {R::side_right, {{5, 1}}},
        {R::rear_left, {{6, 1}}},        {R::rear_right, {{7, 1}}},       {R::top_front_left, {{8, 1}}},
        {R::top_front_right, {{9, 1}}},  {R::top_side_left, {{10, 1}}},   {R::top_side_right, {{11, 1}}},
        {R::top_rear_left, {{12, 1}}},   {R::top_rear_right, {{13, 1}}},  {R::centre, {{14, 1}}},
        {R::lfe, {{15, 1}}}};
    const std::vector<std::pair<R, std::vector<Feed>>> folded{
        {R::front_left, {{0, 1}, {2, half}}},       {R::front_right, {{1, 1}, {3, half}}},
        {R::centre, {{14, 1}}},                      {R::lfe, {{15, 1}}},
        {R::side_left, {{4, 1}, {2, half}}},        {R::side_right, {{5, 1}, {3, half}}},
        {R::rear_left, {{6, 1}}},                    {R::rear_right, {{7, 1}}},
        {R::top_front_left, {{8, 1}, {10, half}}},  {R::top_front_right, {{9, 1}, {11, half}}},
        {R::top_rear_left, {{12, 1}, {10, half}}},  {R::top_rear_right, {{13, 1}, {11, half}}}};
    const double gain = std::pow(10.0, -6.0 / 20);
    for (const auto& [target, feeds] :
         {std::pair{OarTarget::surround_9_1_6, full}, std::pair{OarTarget::surround_7_1_4, folded}}) {
        OarDiagnostic d;
        auto r = OarRenderer::create({target, 48000, frame}, elements, d);
        CHECK(r && r->delay_samples() == 0 && r->channels().size() == feeds.size());
        const auto all = render_all(*r, frames);
        for (std::size_t k = 0; k < feeds.size(); ++k) {
            const auto& channel = r->channels()[k];
            CHECK(channel.speaker && all[k].size() == 2 * frame);
            const auto feed = std::ranges::find(feeds, channel.speaker->role, [](const auto& f) { return f.first; });
            CHECK(feed != feeds.end());
            const auto& inputs = feed->second;
            for (unsigned u = 0; u < 2; ++u)
                for (unsigned n = 0; n < frame; ++n) {
                    double expected = 0;
                    for (const auto& f : inputs)
                        if (n == expanded_impulse_at(f.coded, u)) expected += f.weight * expanded_impulse(f.coded) * gain;
                    CHECK(std::abs(all[k][u * frame + n] - expected) < 1e-6);
                }
        }
    }
    // liboar's binaural renderer takes the same 9.1.6 input.
    OarDiagnostic d;
    auto ears = OarRenderer::create({OarTarget::binaural, 48000, frame}, elements, d);
    CHECK(ears);
    for (const auto& ear : render_all(*ears, frames)) {
        double energy = 0;
        for (float v : ear) {
            CHECK(std::isfinite(v));
            energy += double(v) * v;
        }
        CHECK(energy > 1e-4);
    }
    // Ordinary layout 9 is binaural, distinct from expanded code 9 (Stereo-F).
    elements[0].channels = 2;
    elements[0].loudspeaker_layout = 9;
    elements[0].expanded_loudspeaker_layout.reset();
    CHECK(!OarRenderer::create({OarTarget::surround_7_1_4, 48000, frame}, elements, d) &&
          d.status == OarStatus::unsupported && d.element_id == 20u);
}

// OAR section 3.1.1.2. Each subset must render like its complete parent
// layout with impulses at the signalled positions. The indices here map
// encoded channels, independent of libiamf's permutation of delivered PCM.
void test_expanded_auxiliary_beds() {
    struct Parent {
        unsigned code, channels;
        std::optional<unsigned> expanded;
        std::optional<OarTarget> target;
    };
    const Parent five{4, 10, {}, OarTarget::surround_5_1_4};
    const Parent seven{7, 12, {}, OarTarget::surround_7_1_4};
    const Parent nine{15, 16, 8, OarTarget::surround_9_1_6};
    const Parent system_h{15, 24, 13, {}};
    const Parent with_bottom{15, 17, 16, {}};
    struct Subset {
        unsigned code, substreams, coupled;
        const Parent& parent;
        std::vector<unsigned> positions;
    };
    const Subset subsets[]{
        {0, 1, 0, seven, {3}},                  {1, 1, 1, five, {4, 5}},
        {2, 1, 1, seven, {4, 5}},               {3, 1, 1, seven, {6, 7}},
        {4, 1, 1, seven, {8, 9}},               {5, 1, 1, seven, {10, 11}},
        {6, 2, 2, seven, {8, 9, 10, 11}},       {7, 2, 1, seven, {0, 1, 2}},
        {9, 1, 1, nine, {0, 1}},               {10, 1, 1, nine, {8, 9}},
        {11, 1, 1, nine, {14, 15}},            {12, 3, 3, nine, {10, 11, 14, 15, 12, 13}},
        {14, 2, 0, system_h, {3, 9}},          {15, 2, 1, system_h, {22, 23, 21}},
        {17, 2, 2, with_bottom, {13, 14, 15, 16}},
        {18, 1, 0, with_bottom, {10}},         {19, 3, 2, with_bottom, {8, 9, 11, 12, 10}}};
    // A short block places the Direct filter's main arrival in the tail.
    constexpr unsigned block = 64;
    const auto gain = std::pow(10.0, -6.0 / 20);
    for (const auto& s : subsets) {
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(expanded_layout_stream(s.code, s.substreams, s.coupled, {}, block), elements);
        CHECK(frames.size() == 2 && elements.size() == 1 && elements[0].channels == s.positions.size());
        const auto channels = s.parent.channels;
        auto reference = frames;
        auto full = elements;
        full[0].loudspeaker_layout = s.parent.code;
        full[0].expanded_loudspeaker_layout = s.parent.expanded;
        full[0].channels = channels;
        for (unsigned u = 0; u < frames.size(); ++u) {
            auto& planes = reference[u].elements[0].planes;
            planes.clear();
            for (unsigned c = 0; c < channels; ++c)
                planes.push_back({iamf_signal_id(20, c), std::vector<float>(block)});
            for (unsigned i = 0; i < s.positions.size(); ++i)
                planes[s.positions[i]].samples[expanded_impulse_at(i, u)] = expanded_impulse(i);
        }
        OarDiagnostic d;
        if (s.parent.target) {
            auto native = OarRenderer::create({*s.parent.target, 48000, block}, elements, d);
            CHECK(native && native->delay_samples() == 0 && native->tail_samples() == 0);
            const auto direct = render_all(*native, frames);
            CHECK(direct.size() == channels);
            for (unsigned u = 0; u < frames.size(); ++u)
                for (unsigned c = 0; c < channels; ++c) {
                    const auto& samples = reference[u].elements[0].planes[c].samples;
                    for (unsigned n = 0; n < block; ++n)
                        CHECK(std::abs(direct[c][u * block + n] - gain * samples[n]) < 1e-6);
                }
#ifdef OOA_TEST_EAR_RENDERER
            SpeakerLayout speakers;
            for (const auto& channel : native->channels()) speakers.push_back(channel.speaker.value());
            auto ear = EarRenderer::create(speakers, 48000, 0);
            CHECK(ear.renderer);
            for (unsigned u = 0; u < frames.size(); ++u) {
                CHECK(frames[u].scene);
                const auto rendered = ear.renderer->process(*frames[u].scene);
                CHECK(rendered.audio && rendered.audio->planes.size() == channels);
                for (unsigned c = 0; c < channels; ++c)
                    for (unsigned n = 0; n < block; ++n)
                        CHECK(std::abs(direct[c][u * block + n] - rendered.audio->planes[c][n]) < 1e-6);
            }
#endif
        }
        // Neither stereo nor headphones mode 0 carries an LFE feed. Mode 1
        // below checks the filtered response of the same input separately.
        if (s.code == 0 || s.code == 14) {
            for (const auto output : {OarTarget::stereo, OarTarget::binaural}) {
                auto stereo = OarRenderer::create({output, 48000, block}, elements, d);
                CHECK(stereo && stereo->tail_samples() == 0);
                for (const auto& pcm : render_all(*stereo, frames))
                    CHECK(pcm == std::vector<float>(2 * block));
            }
        }
        for (const auto output : {OarTarget::stereo, OarTarget::surround_5_1, OarTarget::surround_7_1,
                                  OarTarget::surround_5_1_4, OarTarget::surround_7_1_4, OarTarget::surround_9_1_6,
                                  OarTarget::binaural}) {
            if (output == s.parent.target) continue;
            const bool binaural = output == OarTarget::binaural;
            elements[0].headphones_rendering_mode = full[0].headphones_rendering_mode = binaural ? 1 : 0;
            auto render = [&](const auto& info, const auto& input) {
                auto renderer = OarRenderer::create({output, 48000, block}, info, d,
                                                    binaural ? "oar-direct" : "");
                CHECK(renderer);
                auto pcm = render_all(*renderer, input);
                std::vector<std::vector<float>> tail;
                CHECK(renderer->drain(tail) == OarStatus::ok);
                for (unsigned c = 0; c < pcm.size(); ++c)
                    pcm[c].insert(pcm[c].end(), tail[c].begin(), tail[c].end());
                return pcm;
            };
            const auto actual = render(elements, frames);
            const auto expected = render(full, reference);
            CHECK(actual.size() == expected.size());
            for (unsigned c = 0; c < actual.size(); ++c) {
                CHECK(actual[c].size() == expected[c].size());
                if (binaural) {
                    CHECK(actual[c].size() == 2 * block + 255);
                    CHECK(std::any_of(actual[c].begin() + 2 * block, actual[c].end(),
                                      [](float x) { return std::abs(x) > 1e-4; }));
                }
                for (std::size_t n = 0; n < actual[c].size(); ++n)
                    CHECK(std::abs(actual[c][n] - expected[c][n]) < 1e-6);
            }
        }
    }
}

// The two large inputs have no matching OOA target. Exercise every coded
// channel against the pinned OAR's downmix, including its distinct LFE
// coefficients and the bottom rear pair of 7.1.5.4.
void test_large_expanded_beds() {
    struct Route {
        std::vector<unsigned> outputs;
        double weight = 1.0;
    };
    struct Layout {
        unsigned code, substreams, coupled;
        OarTarget target;
        std::vector<Route> routes;
    };
    const double p = std::sqrt(0.5);
    const Layout cases[]{
        {13, 16, 8, OarTarget::surround_9_1_6,
         {{{6}}, {{7}}, {{0}}, {{1}}, {{8}}, {{9}}, {{4}}, {{5}},             // FLc/FRc, FL/FR, SiL/SiR, BL/BR
          {{10}}, {{11}}, {{14}}, {{15}}, {{12}}, {{13}}, {{6}}, {{7}},      // upper pairs, bottom front
          {{2}}, {{4, 5}, p}, {{10, 11}, p}, {{10, 11, 12, 13}, 0.5},       // FC, BC, TpFC, TpC
          {{12, 13}, p}, {{2}}, {{3}}, {{3}, p}}},                          // TpBC, BtFC, LFE1, LFE2
        {16, 10, 7, OarTarget::surround_7_1_4,
         {{{0}}, {{1}}, {{4}}, {{5}}, {{6}}, {{7}}, {{8}}, {{9}}, {{10}}, {{11}},
          {{0}}, {{1}}, {{6}}, {{7}}, {{2}}, {{8, 9, 10, 11}, 0.5}, {{3}}}}};
    const double gain = std::pow(10.0, -6.0 / 20);
    for (const auto& l : cases) {
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(expanded_layout_stream(l.code, l.substreams, l.coupled), elements);
        CHECK(elements.size() == 1 && elements[0].channels == l.routes.size() && frames.size() == 2);
        OarDiagnostic d;
        for (const auto target : {OarTarget::stereo, OarTarget::surround_5_1, OarTarget::surround_7_1,
                                  OarTarget::surround_5_1_4, OarTarget::surround_7_1_4, OarTarget::surround_9_1_6}) {
            auto renderer = OarRenderer::create({target, 48000, frame}, elements, d);
            CHECK(renderer && renderer->delay_samples() == 0 && renderer->tail_samples() == 0);
            const auto pcm = render_all(*renderer, frames);
            std::vector<std::vector<float>> expected(pcm.size(), std::vector<float>(2 * frame));
            for (unsigned k = 0; k < l.routes.size(); ++k) {
                // LFEs are the final mono substreams in each fixture.
                const bool low = k >= l.routes.size() - (l.code == 13 ? 2 : 1);
                for (unsigned u = 0; u < frames.size(); ++u) {
                    const unsigned n = u * frame + expanded_impulse_at(k, u);
                    const bool heard = std::ranges::any_of(pcm, [n](const auto& x) { return std::abs(x[n]) > 1e-6; });
                    CHECK(heard == (target != OarTarget::stereo || !low));
                    if (target == l.target)
                        for (auto c : l.routes[k].outputs)
                            expected[c][n] = static_cast<float>(expanded_impulse(k) * gain * l.routes[k].weight);
                }
            }
            if (target == l.target)
                for (unsigned c = 0; c < pcm.size(); ++c)
                    for (unsigned n = 0; n < 2 * frame; ++n) CHECK(std::abs(pcm[c][n] - expected[c][n]) < 1e-6);
        }

        // Isolate each source so a neighbouring impulse cannot mask a
        // missing binaural response, including one of a pair of LFEs.
        elements[0].headphones_rendering_mode = 1;
        auto ears = OarRenderer::create({OarTarget::binaural, 48000, frame}, elements, d, "oar-direct");
        CHECK(ears && ears->tail_samples() == 255);
        auto single = frames.front();
        auto& planes = single.elements[0].planes;
        for (auto& plane : planes) std::ranges::fill(plane.samples, 0.0f);
        for (unsigned i = 0; i < planes.size(); ++i) {
            planes[i].samples = frames.front().elements[0].planes[i].samples;
            std::vector<std::vector<float>> pcm;
            CHECK(ears->render(single, pcm) == OarStatus::ok);
            for (const auto& ear : pcm)
                CHECK(std::ranges::any_of(ear, [](float x) { return std::abs(x) > 1e-4; }));
            std::ranges::fill(planes[i].samples, 0.0f);
            CHECK(ears->reset() == OarStatus::ok);
        }
    }
}

// A stereo main bed and a 3.0 auxiliary share L/R. The auxiliary alone
// feeds C. Apply its -6 dB once and a linear output gain to their sum.
void test_expanded_auxiliary_mix() {
    Bytes bytes;
    append(bytes, ia_sequence_header());
    append(bytes, lpcm_codec_config(1, frame));
    append(bytes, channel_element(10, 1, {0}, 1, 1));
    append(bytes, layered_channel_element(20, 1, {1, 2}, {{.layout = 15, .substreams = 2, .coupled = 1, .expanded = 7}}));
    append(bytes, mix_presentation_obu(100, 48000, {{10, 30, 0}, {20, 31, -6 * 256}}, 32));
    append(bytes, gain_block(32, {{frame, 1, 0, -12 * 256}}));
    constexpr unsigned start = 7, end = frame - 13;
    for (unsigned stream = 0; stream < 3; ++stream) {
        const unsigned width = stream == 2 ? 1 : 2;
        std::vector<std::int16_t> samples(frame * width);
        for (unsigned n = 0; n < frame; ++n)
            for (unsigned k = 0; k < width; ++k) samples[n * width + k] = tone(2 * stream + k, n);
        append(bytes, lpcm_frame(stream, samples, frame - end, start));
    }
    std::vector<IamfElementInfo> elements;
    const auto frames = decode(bytes, elements);
    CHECK(elements.size() == 2 && elements[1].id == 20);
    CHECK(frames.size() == 1 && frames[0].scene && frames[0].scene->data().planes.size() == 5);
    OarDiagnostic d;
    auto renderer = OarRenderer::create({OarTarget::surround_7_1_4, 48000, frame}, elements, d);
    CHECK(renderer);
    const auto out = render_all(*renderer, frames);
    const auto auxiliary = std::pow(10.0, -6.0 / 20);
    for (unsigned c = 0; c < out.size(); ++c)
        for (unsigned n = 0; n < frame; ++n) {
            double expected = 0;
            if (n >= start && n < end && c < 3) {
                const double sum = (c < 2 ? tone(c, n) : 0) + tone(c + 2, n) * auxiliary;
                expected = sum / 32768.0 * std::pow(10.0, -12.0 * n / frame / 20);
            }
            CHECK(std::abs(out[c][n] - expected) < 2e-6);
        }

    // A C++ host can also supply the element descriptions directly.
    elements[1].channels = 2;
    CHECK(!OarRenderer::create({OarTarget::surround_7_1_4, 48000, frame}, elements, d));
    CHECK(d.status == OarStatus::invalid_argument && d.element_id == 20u);
}

#ifdef OOA_TEST_EAR_RENDERER
// The two bottom rear identities can be routed directly, in either order,
// or adapted by position on a system J target without bottom speakers.
void test_bottom_rear_scene() {
    using enum SpeakerRole;
    const double gain = std::pow(10.0, -6.0 / 20);
    for (const bool full : {false, true}) {
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(full ? expanded_layout_stream(16, 10, 7) : expanded_layout_stream(17, 2, 2), elements);
        CHECK(frames.size() == 2 && frames[0].scene && frames[1].scene);
        OarDiagnostic d;
        auto native = OarRenderer::create({OarTarget::surround_7_1_4, 48000, frame}, elements, d);
        CHECK(native);
        SpeakerLayout system_j;
        for (const auto& channel : native->channels()) system_j.push_back(channel.speaker.value());
        auto strict = EarRenderer::create(system_j, 48000, 0);
        CHECK(strict.renderer && strict.renderer->process(*frames[0].scene).error == RenderError::missing_speaker);
        auto adapted = EarRenderer::create(system_j, 48000, 0, {.adapt_bed = true});
        CHECK(adapted.renderer);
        SpeakerLayout target{{custom, PolarPosition{-135, -30, 1}, 0x42744252u},
                             {custom, PolarPosition{135, -30, 1}, 0x4274424Cu},
                             {bottom_front_left, PolarPosition{45, -30, 1}},
                             {bottom_front_right, PolarPosition{-45, -30, 1}}};
        if (full) {
            target.insert(target.end(), system_j.begin(), system_j.end());
            target.push_back({top_centre, PolarPosition{0, 90, 1}});
        }
        auto direct = EarRenderer::create(target, 48000, 0);
        CHECK(direct.renderer);
        for (unsigned u = 0; u < frames.size(); ++u) {
            const auto exact = direct.renderer->process(*frames[u].scene);
            const auto mixed = adapted.renderer->process(*frames[u].scene);
            CHECK(exact.audio && mixed.audio);
            for (unsigned side = 0; side < 2; ++side) {
                const auto coded = (full ? 12 : 2) + side;
                const auto sample = expanded_impulse_at(coded, u);
                const auto level = gain * expanded_impulse(coded);
                for (unsigned n = 0; n < frame; ++n)
                    CHECK(std::abs(exact.audio->planes[1 - side][n] - (n == sample ? level : 0.0)) < 1e-6);
                for (unsigned c = 0; c < mixed.audio->planes.size(); ++c) {
                    const auto actual = mixed.audio->planes[c][sample];
                    CHECK(std::abs(actual - (c == 6 + side ? level : 0.0)) < 1e-6);
                }
            }
        }
    }
}

// The same IAMF scenes, bound to scene frames and rendered by libear, against
// OAR. Speaker energies per direction are printed for the validation record;
// both renderers must put a source at a loudspeaker direction mainly on it.
void test_oar_against_libear() {
    const std::vector<int> azimuths{0, 30, -30, 110, -110, 60, -60, 180};
    std::vector<IamfElementInfo> elements;
    auto frames = decode(stream(azimuths), elements);
    // Object only: drop the bed from both paths.
    std::vector<IamfElementInfo> object{elements[0]};
    OarDiagnostic d;
    auto oar = OarRenderer::create({OarTarget::surround_5_1, 48000, frame}, object, d);
    CHECK(oar);
    auto ear = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 0);
    CHECK(ear.renderer);
    std::cout << "azimuth | renderer | L R C LFE Ls Rs (energy share)\n";
    for (std::size_t u = 0; u < frames.size(); ++u) {
        auto& f = frames[u];
        f.elements.erase(f.elements.begin() + 1);
        std::vector<std::vector<float>> oar_out;
        CHECK(oar->render(f, oar_out) == OarStatus::ok);
        // Scene frame for libear: the object's PCM and its bound position.
        SceneFrameData data = f.scene->data();
        data.planes.resize(1);
        data.elements.resize(1);
        auto scene = SceneFrame::create(data);
        CHECK(scene);
        const auto rendered = ear.renderer->process(*scene.frame);
        CHECK(rendered.error == RenderError::none && rendered.audio);
        const std::vector<std::vector<float>>* outputs[]{&oar_out, &rendered.audio->planes};
        for (const auto* out : outputs) {
            std::vector<double> e;
            double total = 0;
            for (const auto& c : *out) {
                double s = 0;
                for (std::size_t n = 100; n < c.size(); ++n) s += double(c[n]) * c[n];
                e.push_back(s);
                total += s;
            }
            std::cout << std::setw(4) << azimuths[u] << " | " << (out == &oar_out ? "OAR   " : "libear") << " |";
            for (double s : e) std::cout << ' ' << std::fixed << std::setprecision(3) << s / total;
            std::cout << '\n';
            if (azimuths[u] == 0 || std::abs(azimuths[u]) == 30 || std::abs(azimuths[u]) == 110) {
                const std::size_t expected = azimuths[u] == 0 ? 2 : azimuths[u] == 30 ? 0 : azimuths[u] == -30 ? 1
                                           : azimuths[u] == 110 ? 4 : 5;
                CHECK(e[expected] > 0.9 * total);
            }
        }
    }
}
#endif

#ifdef OOA_TEST_EAR_RENDERER
// The great circle from (az0, el0) to (az1, el1) at fraction a, written out
// here: rotate the start direction about the normal of the plane through both.
std::array<double, 2> arc(double az0, double el0, double az1, double el1, double a) {
    const double r = 3.141592653589793 / 180;
    auto v = [&](double az, double el) {
        return std::array{-std::sin(az * r) * std::cos(el * r), std::cos(az * r) * std::cos(el * r), std::sin(el * r)};
    };
    const auto p = v(az0, el0), q = v(az1, el1);
    std::array<double, 3> n{p[1] * q[2] - p[2] * q[1], p[2] * q[0] - p[0] * q[2], p[0] * q[1] - p[1] * q[0]};
    const double length = std::hypot(n[0], n[1], n[2]);
    for (auto& c : n) c /= length;
    const double angle = a * std::atan2(length, p[0] * q[0] + p[1] * q[1] + p[2] * q[2]);
    const std::array<double, 3> cross{n[1] * p[2] - n[2] * p[1], n[2] * p[0] - n[0] * p[2], n[0] * p[1] - n[1] * p[0]};
    std::array<double, 3> w{};
    for (int c = 0; c < 3; ++c) w[c] = p[c] * std::cos(angle) + cross[c] * std::sin(angle);
    return {std::atan2(-w[0], w[1]) / r, std::asin(w[2]) / r};
}

// The bound scene of each unit rendered by libear against the same unit with
// the object stepping, at every sample, to an ADM position and linear gain
// computed here from the authored subblocks: a polar move from +110 to -110
// degrees and up to 20 degrees, which passes behind the listener, and a
// Cartesian Bezier path, each under a Bezier mix gain on a 32 kHz clock.
// Every subblock runs across unit boundaries.
void test_scene_paths_render_like_stepped_positions() {
    const std::vector<GainSubblock> gains{
        {150, 0, 0}, {700, 2, -18 * 256, 0, 6 * 256, 64}, {430, 4, 0, -6 * 256, -30 * 256, 0}};
    auto gain_db = [](double n) {
        if (n < 225) return 0.0;
        if (n < 1275) return bezier_at(225, 487, 1275, -18, 6, 0, n);
        return -6.0 * (n - 1275) / (1920 - 1275);
    };
    const std::vector<PolarSubblock> polar{{100, 0, {{110, 0, 127}}}, {1500, 3, {{-110, 20, 64}}}, {320, 0, {{-110, 20, 64}}}};
    const std::vector<CartesianSubblock> cartesian{
        {300, 0, {{0, 32767, 0}}},
        {1200, 4, {{32767, 0, 16000}}, {{32767, 32767, 0}}, {{128, 200, 1}}},
        {420, 3, {{-20000, 20000, 0}}}};
    for (const bool is_polar : {true, false}) {
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(is_polar ? curve_stream(gains, {}, polar) : curve_stream(gains, cartesian), elements);
        CHECK(frames.size() == 4);
        auto ear = EarRenderer::create(make_layout(LayoutPreset::itu_2_5_0), 48000, 0);
        auto reference = EarRenderer::create(make_layout(LayoutPreset::itu_2_5_0), 48000, 0);
        CHECK(ear.renderer && reference.renderer);
        double largest = 0, energy = 0;
        for (const auto& f : frames) {
            CHECK(f.scene && !f.binding_error);
            const auto& object = std::get<MonoObject>(f.scene->data().elements[0].content);
            CHECK(std::holds_alternative<IamfPositionRamp>(object.initial) && object.iamf_gains.size() == 1);
            SceneFrameData data = f.scene->data();
            MonoObject stepped{object.signal, {}, {}};
            for (std::int64_t n = f.info.start_sample; n < f.info.start_sample + frame; ++n) {
                const double t = double(n), gain = std::pow(10.0, gain_db(t) / 20);
                ObjectMotion step;
                if (is_polar) {
                    const double a = std::clamp((t - 100) / 1500, 0.0, 1.0);
                    const auto [azimuth, elevation] = arc(110, 0, -110, 20, a);
                    const double distance = 1 + (64 / 127.0 - 1) * a;
                    step = AdmPolarRamp{n, n, {azimuth, elevation, distance, gain}, {azimuth, elevation, distance, gain}};
                } else {
                    const double controls[]{900, 1238, 305}, ends[]{1, 0, 16000 / 32767.0}, handles[]{1, 1, 0},
                                 starts[]{0, 1, 0}, last[]{-20000 / 32767.0, 20000 / 32767.0, 0};
                    std::array<double, 3> xyz{};
                    for (int c = 0; c < 3; ++c)
                        xyz[c] = t < 300    ? starts[c]
                                 : t < 1500 ? bezier_at(300, controls[c], 1500, starts[c], handles[c], ends[c], t)
                                            : ends[c] + (last[c] - ends[c]) * (t - 1500) / 420;
                    const AdmCartesianState state{xyz[0], xyz[1], xyz[2], gain};
                    step = AdmCartesianRamp{n, n, state, state};
                }
                if (n == f.info.start_sample)
                    stepped.initial = step;
                else
                    stepped.updates.push_back(step);
            }
            data.elements[0].content = stepped;
            const auto expected = SceneFrame::create(data);
            CHECK(expected);
            const auto a = ear.renderer->process(*f.scene), b = reference.renderer->process(*expected.frame);
            CHECK(a.error == RenderError::none && b.error == RenderError::none);
            for (std::size_t c = 0; c < a.audio->planes.size(); ++c)
                for (std::size_t n = 0; n < frame; ++n) {
                    largest = std::max(largest, double(std::abs(a.audio->planes[c][n] - b.audio->planes[c][n])));
                    energy += double(a.audio->planes[c][n]) * a.audio->planes[c][n];
                }
        }
        CHECK(largest < 1e-6 && energy > 1);
    }
}

// The object and bed of rate_stream() at rates other than 48 kHz, bound and
// rendered by libear at the stream's rate, against the same units with the
// object stepping at every sample to the ADM position and linear gain
// computed here on that clock: azimuth 30 up to floor(3 * rate / 1000), then
// linearly to -60 - u along the horizon at the end of the unit, under the
// output mix gain of test_rates_render().
void test_scene_rates_render_like_stepped_positions() {
    for (const std::uint32_t rate : {16000u, 44100u, 96000u}) {
        const auto r = rate_stream(rate, 3);
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(r.bytes, elements);
        CHECK(frames.size() == 3);
        auto ear = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), rate, 0);
        auto reference = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), rate, 0);
        CHECK(ear.renderer && reference.renderer);
        const std::int64_t step = std::int64_t(RateStream::step_ticks) * rate / RateStream::parameter_rate;
        double largest = 0, energy = 0;
        for (std::size_t u = 0; u < frames.size(); ++u) {
            const auto& f = frames[u];
            CHECK(f.scene && f.info.sample_rate == rate);
            SceneFrameData data = f.scene->data();
            const auto& object = std::get<MonoObject>(data.elements[0].content);
            MonoObject stepped{object.signal, {}, {}};
            for (std::int64_t k = 0; k < r.frame; ++k) {
                const auto n = f.info.start_sample + k;
                const double a = k < step ? 0.0 : double(k - step) / double(r.frame - step);
                const double azimuth = 30 + (-60.0 - double(u) - 30) * a;
                const double gain = std::pow(10.0, -12.0 * a / 20);
                const AdmPolarState state{azimuth, 0, 1, gain};
                const ObjectMotion motion = AdmPolarRamp{n, n, state, state};
                if (k == 0)
                    stepped.initial = motion;
                else
                    stepped.updates.push_back(motion);
            }
            data.elements[0].content = stepped;
            const auto expected = SceneFrame::create(data);
            CHECK(expected);
            const auto a = ear.renderer->process(*f.scene), b = reference.renderer->process(*expected.frame);
            CHECK(a.error == RenderError::none && b.error == RenderError::none);
            for (std::size_t c = 0; c < a.audio->planes.size(); ++c)
                for (std::size_t n = 0; n < r.frame; ++n) {
                    largest = std::max(largest, double(std::abs(a.audio->planes[c][n] - b.audio->planes[c][n])));
                    energy += double(a.audio->planes[c][n]) * a.audio->planes[c][n];
                }
        }
        CHECK(largest < 1e-6 && energy > 1);
    }
}

// Bound named beds rendered by libear: each channel reaches the loudspeaker
// of its role, scaled by the element's -6 dB mix gain and an output mix gain
// falling linearly from 0 to -12 dB over each unit (IAMF section 7.5.2).
void test_named_beds_route_with_gains() {
    struct Case {
        unsigned code;
        std::vector<unsigned> coded; // Output position of each coded channel.
        unsigned coupled;
        LayoutPreset target;
    };
    for (const auto& c : {Case{2, {0, 1, 4, 5, 2, 3}, 2, LayoutPreset::surround_5_1},
                          Case{3, {0, 1, 4, 5, 6, 7, 2, 3}, 3, LayoutPreset::itu_2_5_0}}) {
        const unsigned substreams = unsigned(c.coded.size()) - c.coupled;
        std::vector<unsigned> ids(substreams);
        for (unsigned i = 0; i < substreams; ++i) ids[i] = i;
        Bytes bytes;
        append(bytes, ia_sequence_header());
        append(bytes, lpcm_codec_config(1, frame));
        append(bytes, channel_element(20, 1, ids, c.code, c.coupled));
        append(bytes, mix_presentation_obu(100, 48000, {{20, 31, -6 * 256, {}, {}}}, 32));
        for (unsigned u = 0; u < 2; ++u) {
            append(bytes, obu(temporal_delimiter, {}));
            append(bytes, gain_block(32, {{frame, 1, 0, -12 * 256}}));
            std::size_t channel = 0;
            for (unsigned i = 0; i < substreams; ++i) {
                const unsigned width = i < c.coupled ? 2 : 1;
                std::vector<std::int16_t> pcm(width * frame);
                for (unsigned n = 0; n < frame; ++n)
                    for (unsigned w = 0; w < width; ++w)
                        pcm[width * n + w] = tone(c.coded[channel + w], std::int64_t(u) * frame + n);
                append(bytes, lpcm_frame(i, pcm));
                channel += width;
            }
        }
        std::vector<IamfElementInfo> elements;
        const auto frames = decode(bytes, elements);
        auto ear = EarRenderer::create(make_layout(c.target), 48000, 0);
        CHECK(frames.size() == 2 && ear.renderer);
        for (const auto& f : frames) {
            CHECK(f.scene);
            const auto& bed = std::get<DirectSpeakers>(f.scene->data().elements[0].content);
            CHECK(bed.iamf_gains.size() == 2);
            const auto rendered = ear.renderer->process(*f.scene);
            CHECK(rendered.error == RenderError::none);
            const auto& layout = rendered.audio->layout;
            for (std::size_t k = 0; k < bed.layout.size(); ++k) {
                const auto at = std::find_if(layout.begin(), layout.end(),
                                             [&](const Speaker& s) { return s.role == bed.layout[k].role; });
                CHECK(at != layout.end());
                const auto& out = rendered.audio->planes[std::size_t(at - layout.begin())];
                const auto& in = f.scene->plane(bed.signals[k])->samples;
                for (unsigned n = 0; n < frame; ++n)
                    CHECK(std::abs(out[n] - in[n] * std::pow(10.0, (-6.0 - 12.0 * n / frame) / 20)) < 1e-6);
            }
        }
    }
}
#endif

} // namespace

int main() {
    try {
        test_playback_layer_changes();
        test_stream_headphone_switch(200);
        test_stream_headphone_switch(100);
        test_stream_outputs();
        test_stream_mix_clocks();
        test_stream_mix_errors();
        test_stream_input_errors();
        test_playback_presentations();
        test_playback_checkpoints();
        test_playback_speaker_history();
        test_playback_incomplete_destination();
        test_playback_priming_tail();
        test_headphone_layer_selection();
        test_binaural_passthrough();
        test_stream_to_loudspeakers_and_ears();
        test_zero_ids_render();
        test_position_clock_steps_at_the_converted_sample();
        test_shared_parameter_clocks();
        test_independent_binaural_gains();
        test_bezier_gain_and_cartesian_path();
        test_rates_render();
        test_expanded_916_renders_to_its_loudspeakers();
        test_expanded_auxiliary_beds();
        test_large_expanded_beds();
        test_expanded_auxiliary_mix();
#ifdef OOA_TEST_EAR_RENDERER
        test_bottom_rear_scene();
        test_oar_against_libear();
        test_scene_paths_render_like_stepped_positions();
        test_named_beds_route_with_gains();
        test_scene_rates_render_like_stepped_positions();
#endif
    } catch (const std::exception& error) {
        std::cerr << "iamf/oar pipeline test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
