// SPDX-License-Identifier: Apache-2.0
// Behaviour of the OAR renderer: speaker identity and routing for 2, 6, 8 and
// 10 outputs, moving sources along the great circle and across frames, gains
// applied once and per sub-mix, refused frames, reset and drain, and binaural
// responses with interaural time, level and spectral differences, block and
// rate limits and per-block positions.
#include "fixtures/iamf_stream.hpp"
#include "ooa/oar_renderer.hpp"
#include "../src/iamf_curve.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <iostream>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <span>
#include <string>

using namespace ooa;

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

constexpr std::uint32_t block = 480, rate = 48000;
using Planes = std::vector<std::vector<float>>;

IamfElementInfo object_info(std::uint32_t binaural_profile = 0) {
    IamfElementInfo e;
    e.id = 10;
    e.type = IamfElementType::object_based;
    e.channels = 1;
    e.sample_rate = rate;
    e.samples_per_frame = block;
    e.mix_gain_parameter_id = 30;
    e.position_parameter_id = 40;
    e.binaural_filter_profile = binaural_profile;
    return e;
}

// A subblock over [begin, begin + duration) samples, on a 48 kHz parameter clock.
IamfSubblock subblock(std::int64_t begin, std::int64_t duration, IamfAnimation animation,
                      std::array<double, 3> start, std::array<double, 3> end = {}) {
    IamfSubblock s;
    s.begin_sample = s.block_start_sample = begin;
    s.end_sample = begin + duration;
    s.duration_ticks = static_cast<std::uint64_t>(duration);
    s.animation = animation;
    s.count = 1;
    for (int c = 0; c < 3; ++c) s.values[0][c] = {start[c], animation == IamfAnimation::linear ? end[c] : start[c], 0, 0};
    return s;
}

struct Source {
    std::vector<float> samples;
    std::vector<IamfSubblock> positions;
    double gain_db{};
};

IamfFrame frame(std::uint64_t unit, const Source& source) {
    IamfFrame f;
    f.unit = unit;
    f.info.sample_rate = rate;
    f.info.sample_count = block;
    f.info.start_sample = static_cast<std::int64_t>(unit * block);
    IamfElementFrame e;
    e.element_id = 10;
    e.planes.push_back({iamf_signal_id(10, 0), source.samples});
    e.mix_gain.id = 30;
    e.mix_gain.rate = rate;
    e.mix_gain.subblocks.push_back(subblock(std::int64_t(unit * block), block, IamfAnimation::step, {source.gain_db, 0, 0}));
    IamfParameter position;
    position.id = 40;
    position.rate = rate;
    position.type = IamfParameterType::polar;
    position.subblocks = source.positions;
    e.position = position;
    f.elements.push_back(std::move(e));
    return f;
}

std::unique_ptr<OarRenderer> renderer(OarTarget target, IamfElementInfo info = object_info()) {
    OarDiagnostic d;
    auto r = OarRenderer::create({target, rate, block}, std::span(&info, 1), d);
    CHECK(r && d.status == OarStatus::ok);
    return r;
}

std::vector<float> impulse(std::uint32_t at = 100) {
    std::vector<float> x(block);
    x[at] = 1;
    return x;
}

Planes render(OarRenderer& r, const std::vector<IamfFrame>& frames) {
    Planes all(r.channels().size());
    for (const auto& f : frames) {
        Planes out;
        CHECK(r.render(f, out) == OarStatus::ok);
        CHECK(out.size() == all.size());
        for (std::size_t c = 0; c < out.size(); ++c) {
            CHECK(out[c].size() == block);
            for (float v : out[c]) CHECK(std::isfinite(v));
            all[c].insert(all[c].end(), out[c].begin(), out[c].end());
        }
    }
    return all;
}

double energy(const std::vector<float>& x, std::size_t from = 0, std::size_t to = SIZE_MAX) {
    // Bounded by the vector before the loop, so GCC sees no index past its end.
    const std::size_t end = std::min(to, x.size()), begin = std::min(from, end);
    double e = 0;
    for (const float v : std::span(x).subspan(begin, end - begin)) e += double(v) * v;
    return e;
}

// A static source at a direction for `count` frames, carrying x in the first.
std::vector<IamfFrame> still(double azimuth, double elevation, std::vector<float> x, unsigned count = 1, double gain = 0) {
    std::vector<IamfFrame> frames;
    for (unsigned u = 0; u < count; ++u)
        frames.push_back(frame(u, {u ? std::vector<float>(block) : x,
                                   {subblock(std::int64_t(u * block), block, IamfAnimation::step, {azimuth, elevation, 1})},
                                   gain}));
    return frames;
}

void test_speaker_identity_and_routing() {
    struct Case {
        OarTarget target;
        std::vector<SpeakerRole> roles;
    };
    using R = SpeakerRole;
    const std::vector<Case> cases{
        {OarTarget::mono, {R::centre}},
        {OarTarget::stereo, {R::front_left, R::front_right}},
        {OarTarget::surround_3_1_2, {R::front_left, R::front_right, R::centre, R::lfe, R::top_front_left, R::top_front_right}},
        {OarTarget::surround_5_1_2,
         {R::front_left, R::front_right, R::centre, R::lfe, R::surround_left, R::surround_right,
          R::top_front_left, R::top_front_right}},
        {OarTarget::surround_7_1_2,
         {R::front_left, R::front_right, R::centre, R::lfe, R::side_left, R::side_right,
          R::rear_left, R::rear_right, R::top_front_left, R::top_front_right}},
        {OarTarget::surround_7_1_5_4,
         {R::front_left, R::front_right, R::centre, R::lfe, R::side_left, R::side_right, R::rear_left, R::rear_right,
          R::top_front_left, R::top_front_right, R::top_centre, R::top_rear_left, R::top_rear_right,
          R::bottom_front_left, R::bottom_front_right, R::custom, R::custom}},
        {OarTarget::surround_10_2_9_3,
         {R::wide_left, R::wide_right, R::centre, R::lfe, R::rear_left, R::rear_right, R::front_left, R::front_right,
          R::back_centre, R::lfe2, R::side_left, R::side_right, R::top_front_left, R::top_front_right, R::top_front_centre,
          R::top_centre, R::top_rear_left, R::top_rear_right, R::top_side_left, R::top_side_right, R::top_rear_centre,
          R::bottom_front_centre, R::bottom_front_left, R::bottom_front_right}},
        {OarTarget::system_e, {R::front_left, R::front_right, R::centre, R::lfe, R::surround_left, R::surround_right,
                               R::top_front_left, R::top_front_right, R::top_rear_left, R::top_rear_right,
                               R::bottom_front_centre}},
        {OarTarget::system_f, {R::centre, R::front_left, R::front_right, R::top_front_left, R::top_front_right, R::side_left,
                               R::side_right, R::rear_left, R::rear_right, R::top_rear_centre, R::lfe, R::lfe2}},
        {OarTarget::system_g, {R::front_left, R::front_right, R::centre, R::lfe, R::side_left, R::side_right,
                               R::rear_left, R::rear_right, R::top_front_left, R::top_front_right, R::top_rear_left,
                               R::top_rear_right, R::front_left_of_centre, R::front_right_of_centre}},
        {OarTarget::surround_5_1, {R::front_left, R::front_right, R::centre, R::lfe, R::surround_left, R::surround_right}},
        {OarTarget::surround_7_1,
         {R::front_left, R::front_right, R::centre, R::lfe, R::side_left, R::side_right, R::rear_left, R::rear_right}},
        {OarTarget::surround_5_1_4,
         {R::front_left, R::front_right, R::centre, R::lfe, R::surround_left, R::surround_right, R::top_front_left,
          R::top_front_right, R::top_rear_left, R::top_rear_right}},
    };
    for (const auto& c : cases) {
        auto r = renderer(c.target);
        const auto& channels = r->channels();
        CHECK(channels.size() == c.roles.size() && r->delay_samples() == 0 && r->tail_samples() == 0);
        for (std::size_t i = 0; i < channels.size(); ++i) CHECK(channels[i].speaker && channels[i].speaker->role == c.roles[i]);
        // An impulse placed at each loudspeaker's direction arrives undelayed,
        // mainly at that loudspeaker; the LFE output stays silent.
        for (std::size_t i = 0; i < channels.size(); ++i) {
            const auto& sp = *channels[i].speaker;
            if (sp.role == R::lfe || sp.role == R::lfe2) continue;
            CHECK(sp.position.has_value());
            auto fresh = renderer(c.target);
            const auto out = render(*fresh, still(sp.position->azimuth, sp.position->elevation, impulse()));
            double total = 0;
            for (std::size_t k = 0; k < out.size(); ++k) {
                total += energy(out[k]);
                for (std::size_t n = 0; n < 100; ++n) CHECK(out[k][n] == 0);
                if (channels[k].speaker->role == R::lfe || channels[k].speaker->role == R::lfe2)
                    CHECK(energy(out[k]) == 0);
            }
            CHECK(std::abs(energy(out[i]) - 1.) < 1e-5 && total - energy(out[i]) < 1e-9);
        }
    }
}

// 9.1.6: sixteen named outputs in liboar's order. A source at each
// loudspeaker's direction reaches that output alone, with positive polarity
// and unit gain; mirrored directions give mirrored outputs; elevated sources
// stay on the upper layer.
void test_9_1_6_identity_symmetry_and_height() {
    using R = SpeakerRole;
    auto r = renderer(OarTarget::surround_9_1_6);
    const auto& channels = r->channels();
    const std::vector<std::string> names{"M+060", "M-060", "M+000", "LFE1",  "M+135", "M-135", "M+030", "M-030",
                                         "M+090", "M-090", "U+045", "U-045", "U+135", "U-135", "U+090", "U-090"};
    const std::vector<R> roles{R::wide_left,      R::wide_right,      R::centre,         R::lfe,
                               R::rear_left,      R::rear_right,      R::front_left,     R::front_right,
                               R::side_left,      R::side_right,      R::top_front_left, R::top_front_right,
                               R::top_rear_left,  R::top_rear_right,  R::top_side_left,  R::top_side_right};
    CHECK(channels.size() == 16 && r->delay_samples() == 0 && r->tail_samples() == 0);
    for (std::size_t i = 0; i < 16; ++i) CHECK(channels[i].name == names[i] && channels[i].speaker->role == roles[i]);
    // The mirror of each output: left and right pairs swap, centre and LFE stay.
    auto mirror = [](std::size_t c) { return c < 4 && c >= 2 ? c : (c % 2 ? c - 1 : c + 1); };
    for (std::size_t i = 0; i < 16; ++i) {
        if (roles[i] == R::lfe) continue;
        const auto& p = *channels[i].speaker->position;
        const auto out = render(*renderer(OarTarget::surround_9_1_6), still(p.azimuth, p.elevation, impulse()));
        for (std::size_t c = 0; c < 16; ++c) {
            if (c == i)
                CHECK(std::abs(out[c][100] - 1.0) < 1e-5);
            else
                CHECK(std::abs(out[c][100]) < 1e-5);
            for (std::size_t n = 0; n < block; ++n)
                if (n != 100) CHECK(out[c][n] == 0);
        }
        const auto mirrored = render(*renderer(OarTarget::surround_9_1_6), still(-p.azimuth, p.elevation, impulse()));
        for (std::size_t c = 0; c < 16; ++c) CHECK(std::abs(mirrored[mirror(c)][100] - out[c][100]) < 1e-6);
    }
    // Between two loudspeakers of a pair's side, a source pans across them and
    // mirrors exactly; above the listener it stays on the six upper outputs.
    for (const auto& [azimuth, elevation] : {std::pair{75.0, 0.0}, std::pair{20.0, 10.0}, std::pair{112.5, 30.0},
                                             std::pair{0.0, 60.0}, std::pair{160.0, 45.0}}) {
        const auto out = render(*renderer(OarTarget::surround_9_1_6), still(azimuth, elevation, impulse()));
        const auto mirrored = render(*renderer(OarTarget::surround_9_1_6), still(-azimuth, elevation, impulse()));
        double total = 0, upper = 0;
        for (std::size_t c = 0; c < 16; ++c) {
            CHECK(std::abs(mirrored[mirror(c)][100] - out[c][100]) < 1e-6);
            total += out[c][100] * out[c][100];
            if (c >= 10) upper += out[c][100] * out[c][100];
        }
        CHECK(std::abs(total - 1.0) < 1e-4); // power-preserving pan
        if (elevation >= 30) CHECK(upper > 0.999 * total);
        if (elevation == 0) CHECK(upper < 1e-9);
    }
}

// Loudspeaker gains for a static source, from an impulse.
std::vector<double> gains(OarTarget target, double azimuth, double elevation = 0) {
    const auto out = render(*renderer(target), still(azimuth, elevation, impulse()));
    std::vector<double> g;
    for (const auto& c : out) g.push_back(c[100]);
    return g;
}

// The reference trajectory from IAMF section 7.5.2, computed here: unit
// vectors of both endpoints, the angle between them and spherical
// interpolation; returns azimuth and elevation in degrees.
std::array<double, 2> great_circle(double az0, double el0, double az1, double el1, double a) {
    const double r = std::numbers::pi / 180;
    auto v = [&](double az, double el) {
        return std::array{std::cos(el * r) * std::sin(-az * r), std::cos(el * r) * std::cos(-az * r), std::sin(el * r)};
    };
    const auto p = v(az0, el0), q = v(az1, el1);
    const double omega = std::acos(p[0] * q[0] + p[1] * q[1] + p[2] * q[2]);
    const double wa = std::sin((1 - a) * omega) / std::sin(omega), wb = std::sin(a * omega) / std::sin(omega);
    const double x = wa * p[0] + wb * q[0], y = wa * p[1] + wb * q[1], z = wa * p[2] + wb * q[2];
    return {-std::atan2(x, y) / r, std::asin(z) / r};
}

void test_switch_speaker_target() {
    // The first sample in a new position unit still depends on the last
    // source direction. A cold renderer would pan the first unit differently.
    for (auto step : {1u, 37u, block}) {
        const auto info = object_info();
        OarDiagnostic d;
        const auto create = [&](OarTarget target) {
            auto r = OarRenderer::create({target, rate, block, step}, std::span(&info, 1), d);
            CHECK(r);
            return r;
        };
        auto changing = create(OarTarget::stereo);
        auto fixed = create(OarTarget::surround_7_1_5_4);
        Planes actual, expected;
        const auto source = [&](unsigned u, double az, double el) {
            return frame(u, {std::vector<float>(block, .5f),
                             {subblock(u * block, block, IamfAnimation::step, {az, el, 1})}});
        };
        auto a = source(0, 135, -30), b = source(1, 30, 0), c = source(2, -45, 30);
        CHECK(changing->set_speaker_target(OarTarget::mono, a) == OarStatus::invalid_state);
        CHECK(changing->render(a, actual) == OarStatus::ok);
        CHECK(changing->set_speaker_target(OarTarget::binaural, a) == OarStatus::unsupported);
        CHECK(changing->render(b, actual) == OarStatus::ok);
        CHECK(changing->set_speaker_target(OarTarget::mono, a) == OarStatus::invalid_argument);
        auto bad = b;
        bad.elements[0].position.reset();
        CHECK(changing->set_speaker_target(OarTarget::mono, bad) == OarStatus::invalid_argument);
        CHECK(changing->channels().size() == 2);
        CHECK(changing->set_speaker_target(OarTarget::surround_7_1_5_4, b) == OarStatus::ok);
        CHECK(changing->channels().size() == 17 && changing->position_update_samples() == step);
        CHECK(changing->render(c, actual) == OarStatus::ok);
        for (const auto* f : {&a, &b, &c}) CHECK(fixed->render(*f, expected) == OarStatus::ok);
        CHECK(actual == expected);
        CHECK(create(OarTarget::surround_7_1_5_4)->render(c, expected) == OarStatus::ok);
        CHECK(actual != expected);
        CHECK(changing->reset() == OarStatus::ok);
        CHECK(changing->set_speaker_target(OarTarget::stereo, c) == OarStatus::invalid_state);
    }
}

void test_moving_source_follows_its_position() {
    // A DC source moves linearly from +30 to -30 degrees over four frames.
    auto r = renderer(OarTarget::stereo);
    std::vector<IamfFrame> frames;
    for (unsigned u = 0; u < 4; ++u)
        frames.push_back(frame(u, {std::vector<float>(block, 0.5f),
                                   {subblock(0, 4 * block, IamfAnimation::linear, {30, 0, 1}, {-30, 0, 1})}}));
    const auto out = render(*r, frames);
    double largest = 0;
    for (std::size_t n = 1; n < out[0].size(); ++n) {
        // Left falls and right rises monotonically, also across frame boundaries.
        CHECK(out[0][n] <= out[0][n - 1] + 1e-6 && out[1][n] >= out[1][n - 1] - 1e-6);
        largest = std::max(largest, double(std::abs(out[0][n] - out[0][n - 1])));
    }
    CHECK(largest < 0.01);
    // Each sample carries the gains of the position one update unit (one
    // sample) earlier: liboar evaluates a unit's position at its start.
    for (std::size_t n : {1u, 240u, 480u, 960u, 1500u, 1919u}) {
        const auto g = gains(OarTarget::stereo, 30 - 60.0 * double(n - 1) / (4 * block));
        for (std::size_t c = 0; c < 2; ++c) CHECK(std::abs(out[c][n] - 0.5 * g[c]) < 1e-5);
    }
    // liboar's own per-block positions reach the same gains only one block later.
    OarDiagnostic d;
    auto info = object_info();
    auto blockwise = OarRenderer::create({OarTarget::stereo, rate, block, block}, std::span(&info, 1), d);
    const auto late = render(*blockwise, frames);
    const auto g = gains(OarTarget::stereo, 30 - 60.0 * 480 / (4 * block));
    CHECK(std::abs(late[0][959] - 0.5 * g[0]) < 1e-3 && std::abs(out[0][959] - 0.5 * g[0]) > 0.01);
}

// Linear polar motion follows the shortest great circle, also where a frame
// boundary cuts it: +170 to -170 passes behind the listener, +30 to -30 through
// the centre, and a path that also rises keeps to the arc. A DC source shows
// each sample's gains, compared with static renderings at the reference
// positions one sample earlier.
void test_moving_source_takes_the_great_circle() {
    struct Path {
        OarTarget target;
        double az0, el0, az1, el1;
        unsigned frames;
    };
    for (const auto& path : {Path{OarTarget::surround_5_1, 170, 0, -170, 0, 2}, Path{OarTarget::surround_5_1, 30, 0, -30, 0, 2},
                             Path{OarTarget::surround_5_1_4, 110, 0, -30, 40, 3}}) {
        const std::int64_t length = std::int64_t(path.frames) * block;
        std::vector<IamfFrame> frames;
        for (unsigned u = 0; u < path.frames; ++u)
            frames.push_back(frame(u, {std::vector<float>(block, 1.0f),
                                       {subblock(0, length, IamfAnimation::linear, {path.az0, path.el0, 1},
                                                 {path.az1, path.el1, 1})}}));
        const auto out = render(*renderer(path.target), frames);
        for (std::int64_t n = 1; n < length; n += 53) {
            const auto [az, el] = great_circle(path.az0, path.el0, path.az1, path.el1, double(n - 1) / double(length));
            const auto g = gains(path.target, az, el);
            for (std::size_t c = 0; c < g.size(); ++c) CHECK(std::abs(out[c][std::size_t(n)] - g[c]) < 5e-4);
        }
        // Halfway: behind the listener on both surrounds, or on the centre.
        const auto mid = [&](std::size_t c) { return out[c][block + 1]; };
        if (path.az0 == 170) CHECK(std::abs(mid(4) - mid(5)) < 1e-3 && mid(4) > 0.6 && std::abs(mid(2)) < 1e-3);
        if (path.az0 == 30) CHECK(mid(2) > 0.99 && std::abs(mid(0)) < 1e-3 && std::abs(mid(1)) < 1e-3);
    }
}

void test_gains_apply_once() {
    const auto reference = render(*renderer(OarTarget::surround_5_1), still(30, 0, impulse()));
    const auto quieter = render(*renderer(OarTarget::surround_5_1), still(30, 0, impulse(), 1, -6));
    auto info = object_info();
    info.gain_offset_db = -6;
    const auto both = render(*renderer(OarTarget::surround_5_1, info), still(30, 0, impulse(), 1, -6));
    for (std::size_t c = 0; c < reference.size(); ++c)
        for (std::size_t n = 0; n < block; ++n) {
            CHECK(std::abs(quieter[c][n] - reference[c][n] * std::pow(10.0, -6.0 / 20)) < 1e-6);
            CHECK(std::abs(both[c][n] - reference[c][n] * std::pow(10.0, -12.0 / 20)) < 1e-6);
        }
}

void test_curve_sample_distances() {
    using detail::iamf_bezier_fraction;
    using detail::iamf_linear_fraction;
    constexpr auto first = std::numeric_limits<std::int64_t>::min();
    constexpr auto last = std::numeric_limits<std::int64_t>::max();
    CHECK(iamf_linear_fraction(first, last, 0) == 0.5);
    CHECK(iamf_bezier_fraction(first, 0, last, 0) == 0.5);
    // The final sample still has a measurable phase difference when the time
    // curve flattens at its end: a = 1 - sqrt((end - n) / (end - begin)).
    CHECK(iamf_bezier_fraction(first, last, last, last - 1) == 1.0 - 0x1p-32);

    for (const auto begin : {first, std::int64_t{-4}, last - 8}) {
        const auto end = begin + 8;
        CHECK(iamf_linear_fraction(begin, end, begin + 2) == 0.25);
        // At parameter 1/2, the quadratic time curve travels exactly 3 samples.
        CHECK(iamf_bezier_fraction(begin, begin + 2, end, begin + 3) == 0.5);
        CHECK(iamf_linear_fraction(begin, end, begin) == 0.0);
        CHECK(iamf_bezier_fraction(begin, begin + 2, end, end) == 1.0);
    }
}

void test_gain_interpolation_on_full_sample_clock() {
    constexpr auto first = std::numeric_limits<std::int64_t>::min();
    constexpr auto last = std::numeric_limits<std::int64_t>::max();
    auto frames = still(30, 0, std::vector<float>(block, 0.5f), 1, -6);
    const auto reference = render(*renderer(OarTarget::surround_5_1), frames);
    auto& gain = frames.front().elements.front().mix_gain.subblocks.front();
    gain.begin_sample = gain.block_start_sample = first;
    gain.end_sample = last;
    gain.duration_ticks = std::numeric_limits<std::uint64_t>::max();
    for (const auto animation : {IamfAnimation::step, IamfAnimation::linear, IamfAnimation::bezier}) {
        gain.animation = animation;
        gain.values[0][0] = {animation == IamfAnimation::step ? -6.0 : -12.0, 0, -6, 0.5, 0};
        const auto actual = render(*renderer(OarTarget::surround_5_1), frames);
        for (std::size_t c = 0; c < reference.size(); ++c)
            for (std::size_t n = 0; n < block; ++n)
                CHECK(std::abs(actual[c][n] - reference[c][n]) < 1e-6);
    }
}

void test_bezier_position_clips_the_final_update_unit() {
    const auto render_at = [](std::int64_t first) {
        auto frames = still(30, 0, std::vector<float>(block, 0.5f));
        auto& f = frames.front();
        f.info.start_sample = first;
        auto& element = f.elements.front();
        element.mix_gain.subblocks.front() = subblock(first, block, IamfAnimation::step, {0, 0, 0});
        element.position->type = IamfParameterType::cartesian;
        auto position = subblock(first, block, IamfAnimation::bezier, {0, 1, 0});
        position.values[0][0] = {0, 0.5, 0.125, 0.5, first + block / 2};
        element.position->subblocks.front() = position;
        OarDiagnostic d;
        auto info = object_info();
        auto r = OarRenderer::create({OarTarget::stereo, rate, block, 7}, std::span(&info, 1), d);
        CHECK(r && d.status == OarStatus::ok);
        return render(*r, frames);
    };

    // 480 samples leave a partial position update when the unit is 7 samples.
    const auto reference = render_at(0);
    CHECK(energy(reference.front()) + energy(reference.back()) > 0.1);
    CHECK(render_at(std::numeric_limits<std::int64_t>::max() - block) == reference);
}

// An element's gain offset gets a gain ID of its own, also when the element's
// mix gain uses the ID an offset would otherwise take.
void test_gain_offset_takes_a_free_parameter_id() {
    const auto reference = render(*renderer(OarTarget::surround_5_1), still(30, 0, impulse()));
    for (std::uint32_t id : {0x8000000au, 0xffffffffu}) {
        auto info = object_info();
        info.mix_gain_parameter_id = id;
        info.gain_offset_db = 3;
        auto frames = still(30, 0, impulse(), 1, -6);
        frames[0].elements[0].mix_gain.id = id;
        const auto out = render(*renderer(OarTarget::surround_5_1, info), frames);
        for (std::size_t c = 0; c < reference.size(); ++c)
            for (std::size_t n = 0; n < block; ++n)
                CHECK(std::abs(out[c][n] - reference[c][n] * std::pow(10.0, -3.0 / 20)) < 1e-6);
    }
}

// Each sub-mix's output mix gain applies to its own elements.
void test_output_gains_follow_their_sub_mix() {
    auto a = object_info(), b = object_info();
    b.id = 11;
    b.sub_mix = 1;
    b.mix_gain_parameter_id = 31;
    b.position_parameter_id = 41;
    auto second = [&](std::uint32_t at) {
        auto f = still(-30, 0, impulse(at))[0];
        auto& e = f.elements[0];
        e.element_id = 11;
        e.planes[0].id = iamf_signal_id(11, 0);
        e.mix_gain.id = 31;
        e.position->id = 41;
        return f;
    };
    auto both = [&](std::vector<double> output_db) {
        auto f = still(30, 0, impulse(100))[0];
        f.elements.push_back(second(200).elements[0]);
        for (std::size_t g = 0; g < output_db.size(); ++g) {
            IamfParameter p;
            p.id = static_cast<std::uint32_t>(32 + g);
            p.rate = rate;
            p.subblocks.push_back(subblock(0, block, IamfAnimation::step, {output_db[g], 0, 0}));
            f.output_mix_gains.push_back(p);
        }
        return f;
    };
    const std::vector infos{a, b};
    OarDiagnostic d;
    auto r = OarRenderer::create({OarTarget::stereo, rate, block}, infos, d);
    CHECK(r);
    const auto out = render(*r, {both({0, -24})});
    const auto first_alone = render(*renderer(OarTarget::stereo), still(30, 0, impulse(100)));
    const auto second_alone = render(*renderer(OarTarget::stereo, b), {second(200)});
    for (std::size_t c = 0; c < 2; ++c)
        for (std::size_t n = 0; n < block; ++n)
            CHECK(std::abs(out[c][n] - first_alone[c][n] - second_alone[c][n] * std::pow(10.0, -24.0 / 20)) < 1e-6);
    // A gain for a sub-mix without elements is refused.
    Planes refused;
    auto fresh = OarRenderer::create({OarTarget::stereo, rate, block}, infos, d);
    CHECK(fresh->render(both({0, 0, 0}), refused) == OarStatus::invalid_argument);
}

// A refused frame leaves no trace: the frames after it render as on a clean instance.
void test_refused_frame_leaves_no_trace() {
    std::vector<IamfFrame> frames;
    for (unsigned u = 0; u < 3; ++u) {
        std::vector<float> x(block);
        for (unsigned n = 0; n < block; ++n) x[n] = iamf_fixture::tone(u, u * block + n) / 32768.0f;
        frames.push_back(frame(u, {x, {subblock(0, 3 * block, IamfAnimation::linear, {110, 0, 1}, {-30, 40, 1})}, -6.0 * u}));
    }
    const auto clean = render(*renderer(OarTarget::surround_5_1_4), frames);
    auto r = renderer(OarTarget::surround_5_1_4);
    auto uncovered = frames[0], short_plane = frames[0];
    for (auto* f : {&uncovered, &short_plane}) f->elements[0].mix_gain.subblocks[0].values[0][0].start = 12;
    uncovered.elements[0].position->subblocks[0].end_sample = block / 2;
    short_plane.elements[0].planes[0].samples.resize(block - 1);
    Planes out;
    CHECK(r->render(uncovered, out) == OarStatus::unsupported);
    CHECK(r->render(short_plane, out) == OarStatus::invalid_argument);
    CHECK(render(*r, frames) == clean);
    CHECK(r->diagnostic().status == OarStatus::ok && !r->diagnostic().element_id && r->diagnostic().message.empty());
    CHECK(r->render(uncovered, out) == OarStatus::unsupported);
    CHECK(r->reset() == OarStatus::ok);
    CHECK(r->diagnostic().status == OarStatus::ok && !r->diagnostic().element_id && r->diagnostic().message.empty());
}

void test_reset_and_drain() {
    auto r = renderer(OarTarget::surround_5_1_4);
    std::vector<IamfFrame> frames;
    for (unsigned u = 0; u < 3; ++u) {
        std::vector<float> x(block);
        for (unsigned n = 0; n < block; ++n) x[n] = iamf_fixture::tone(u, u * block + n) / 32768.0f;
        frames.push_back(frame(u, {x, {subblock(0, 3 * block, IamfAnimation::linear, {110, 0, 1}, {-30, 40, 1})}}));
    }
    const auto first = render(*r, frames);
    Planes tail;
    CHECK(r->drain(tail) == OarStatus::ok && tail.size() == 10 && tail[0].empty());
    Planes refused;
    CHECK(r->render(frames[0], refused) == OarStatus::invalid_state);
    CHECK(r->reset() == OarStatus::ok);
    CHECK(render(*r, frames) == first);
}

std::size_t peak(const std::vector<float>& x) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < x.size(); ++i)
        if (std::abs(x[i]) > std::abs(x[best])) best = i;
    return best;
}

std::complex<double> spectrum(const std::vector<float>& x, double hz) {
    std::complex<double> sum;
    for (std::size_t i = 0; i < x.size(); ++i) sum += double(x[i]) * std::polar(1.0, -2 * std::numbers::pi * hz * double(i) / rate);
    return sum;
}

double band_level(const std::vector<float>& x, double low, double high) {
    // Energy of the response between two frequencies, by direct DFT.
    double e = 0;
    const std::size_t n = 2048;
    for (double f = low; f < high; f += rate / double(n)) {
        std::complex<double> sum;
        for (std::size_t i = 0; i < std::min(n, x.size()); ++i)
            sum += double(x[i]) * std::polar(1.0, -2 * std::numbers::pi * f * double(i) / rate);
        e += std::norm(sum);
    }
    return 10 * std::log10(e + 1e-30);
}

// Only the object's Direct filter contributes a tail. Changing the order
// of the passthrough feeds must preserve the object's complete response.
void test_binaural_mixed_tail() {
    const auto object = object_info(1);
    const auto reference = still(60, 0, impulse(block - 1));
    auto source = renderer(OarTarget::binaural, object);
    auto expected = render(*source, reference);
    Planes reference_tail;
    CHECK(source->drain(reference_tail) == OarStatus::ok && energy(reference_tail[0]) > 1e-6);
    auto mixed = reference;
    std::vector<IamfElementInfo> elements{object};
    for (const bool mono : {true, false}) {
        auto& info = elements.emplace_back();
        info.id = mono ? 20 : 30;
        info.type = mono ? IamfElementType::scene_based : IamfElementType::channel_based;
        info.channels = mono ? 1 : 2;
        if (!mono) info.loudspeaker_layout = 9;
        info.sample_rate = rate;
        info.samples_per_frame = block;
        info.mix_gain_parameter_id = info.id + 40;
        info.headphones_rendering_mode = 1;
        auto& element = mixed.front().elements.emplace_back();
        element.element_id = info.id;
        element.mix_gain = reference.front().elements.front().mix_gain;
        element.mix_gain.id = info.mix_gain_parameter_id;
        for (unsigned c = 0; c < info.channels; ++c)
            element.planes.push_back({iamf_signal_id(info.id, c), impulse(info.id + c)});
    }
    expected[0][20] += 1;
    expected[1][20] += 1;
    expected[0][30] += 1;
    expected[1][31] += 1;
    for (unsigned i = 0; i < elements.size(); ++i) {
        OarDiagnostic d;
        auto ears = OarRenderer::create({OarTarget::binaural, rate, block}, elements, d);
        CHECK(ears && !ears->delay_samples() && ears->tail_samples() == 255);
        const auto actual = render(*ears, mixed);
        Planes tail;
        CHECK(ears->drain(tail) == OarStatus::ok);
        for (unsigned ear = 0; ear < 2; ++ear) {
            for (unsigned n = 0; n < block; ++n) CHECK(std::abs(actual[ear][n] - expected[ear][n]) < 1e-6f);
            CHECK(tail[ear].size() == 255);
            for (unsigned n = 0; n < 255; ++n) CHECK(std::abs(tail[ear][n] - reference_tail[ear][n]) < 1e-6f);
        }
        std::rotate(elements.begin(), elements.begin() + 1, elements.end());
    }
}

void test_binaural_cues_tail_and_reset() {
    for (std::uint32_t profile : {1u, 0u, 2u}) {
        auto r = renderer(OarTarget::binaural, object_info(profile));
        const auto tail = r->tail_samples();
        CHECK(r->channels().size() == 2 && r->channels()[0].name == "left_ear" && !r->channels()[0].speaker);
        CHECK(tail == (profile == 1 ? 255u : 8191u) && r->delay_samples() == 0);
        const unsigned frames = 2 + tail / block;
        const auto left_source = render(*r, still(90, 0, impulse(), frames));
        const auto right_source = render(*renderer(OarTarget::binaural, object_info(profile)),
                                         still(-90, 0, impulse(), frames));
        for (const auto* out : {&left_source, &right_source}) {
            const auto near = out == &left_source ? 0 : 1, far = 1 - near;
            const auto& n = (*out)[near];
            const auto& f = (*out)[far];
            // Interaural level difference.
            CHECK(10 * std::log10(energy(n) / energy(f)) > 6);
            // Interaural time difference: at low frequencies the far ear's phase
            // lags by a fraction of a millisecond.
            for (double hz : {250.0, 500.0}) {
                const double lag = -std::arg(spectrum(f, hz) / spectrum(n, hz)) / (2 * std::numbers::pi * hz) * rate;
                CHECK(lag > 20 && lag < 60);
            }
            // Not a level-only pan: the interaural difference depends on frequency.
            const std::vector<float> nr(n.begin() + 100, n.end()), fr(f.begin() + 100, f.end());
            const double low = band_level(nr, 200, 800) - band_level(fr, 200, 800);
            const double high = band_level(nr, 6000, 12000) - band_level(fr, 6000, 12000);
            CHECK(std::abs(high - low) > 3);
            // The response ends within the declared tail.
            const double total = energy(n) + energy(f);
            CHECK(energy(n, 100 + tail + 1) + energy(f, 100 + tail + 1) < 1e-8 * total);
            CHECK(energy(n, 0, 100) + energy(f, 0, 100) < 1e-8 * total);
        }
        // drain() returns the tail of the last frame's input.
        auto tailed = renderer(OarTarget::binaural, object_info(profile));
        Planes body = render(*tailed, still(90, 0, impulse(block - 1), 1)), rest;
        CHECK(tailed->drain(rest) == OarStatus::ok && rest[0].size() == tail);
        double drained = energy(rest[0]) + energy(rest[1]);
        CHECK(drained > 0.5 * (energy(body[0]) + energy(body[1]) + drained));
        // reset reproduces the response of a fresh instance.
        CHECK(r->reset() == OarStatus::ok);
        CHECK(render(*r, still(90, 0, impulse(), frames)) == left_source);
    }
}

void test_binaural_moving_source_is_continuous() {
    auto r = renderer(OarTarget::binaural, object_info(1));
    std::vector<IamfFrame> frames;
    for (unsigned u = 0; u < 6; ++u) {
        std::vector<float> x(block);
        for (unsigned n = 0; n < block; ++n) x[n] = float(0.25 * std::sin(2 * std::numbers::pi * 300 * double(u * block + n) / rate));
        frames.push_back(frame(u, {x, {subblock(0, 6 * block, IamfAnimation::linear, {90, 0, 1}, {-90, 0, 1})}}));
    }
    const auto out = render(*r, frames);
    for (const auto& ear : out) {
        double interior = 0, boundary = 0;
        for (std::size_t n = 1; n < ear.size(); ++n) {
            const double step = std::abs(ear[n] - ear[n - 1]);
            (n % block == 0 ? boundary : interior) = std::max(n % block == 0 ? boundary : interior, step);
        }
        CHECK(boundary <= interior * 1.05);
    }
    // The source crosses from the left ear to the right ear.
    CHECK(energy(out[0], 0, block) > energy(out[1], 0, block));
    CHECK(energy(out[1], 5 * block, 6 * block) > energy(out[0], 5 * block, 6 * block));
}

// liboar's binaural renderer takes 32 to 16384 samples per block and its
// filters are 48 kHz; other configurations are refused before it is created.
void test_binaural_limits() {
    OarDiagnostic d;
    auto info = object_info();
    for (std::uint32_t length : {16u, 31u, 16385u, 20000u}) {
        CHECK(!OarRenderer::create({OarTarget::binaural, rate, length}, std::span(&info, 1), d));
        CHECK(d.status == OarStatus::invalid_argument && d.message.find("32 to 16384") != std::string::npos);
    }
    auto fast = info;
    fast.sample_rate = 96000;
    CHECK(!OarRenderer::create({OarTarget::binaural, 96000, block}, std::span(&fast, 1), d) &&
          d.status == OarStatus::unsupported);
    CHECK(OarRenderer::create({OarTarget::stereo, 96000, block}, std::span(&fast, 1), d));
    for (std::uint32_t length : {32u, 16384u}) {
        auto r = OarRenderer::create({OarTarget::binaural, rate, length}, std::span(&info, 1), d);
        CHECK(r);
        IamfFrame f;
        f.info.sample_rate = rate;
        f.info.sample_count = length;
        IamfElementFrame e;
        e.element_id = 10;
        std::vector<float> x(length);
        x[0] = 1;
        e.planes.push_back({iamf_signal_id(10, 0), x});
        e.mix_gain.id = 30;
        e.mix_gain.subblocks.push_back(subblock(0, length, IamfAnimation::step, {0, 0, 0}));
        e.position = IamfParameter{40, rate, IamfParameterType::polar, false, {subblock(0, length, IamfAnimation::step, {90, 0, 1})}};
        f.elements.push_back(e);
        Planes out;
        CHECK(r->render(f, out) == OarStatus::ok && out[0].size() == length && energy(out[0]) > energy(out[1]));
    }
}

// The binaural renderer takes one position per block. Motion inside a block
// (left, right, left) renders like a left position held for the block, while
// a position held to the right for a block does change the output.
void test_binaural_positions_change_per_block() {
    auto info = object_info(1);
    OarDiagnostic d;
    CHECK(!OarRenderer::create({OarTarget::binaural, rate, block, 1}, std::span(&info, 1), d) &&
          d.status == OarStatus::unsupported);
    CHECK(renderer(OarTarget::binaural, info)->position_update_samples() == block);
    CHECK(renderer(OarTarget::stereo)->position_update_samples() == 1);
    auto source = [&](unsigned u, std::vector<IamfSubblock> positions) {
        std::vector<float> x(block);
        for (unsigned n = 0; n < block; ++n) x[n] = iamf_fixture::tone(4, u * block + n) / 32768.0f;
        return frame(u, {x, std::move(positions)});
    };
    const auto step = IamfAnimation::step;
    const std::vector<IamfFrame> held{source(0, {subblock(0, block, step, {90, 0, 1})}),
                                      source(1, {subblock(block, block, step, {90, 0, 1})})};
    const std::vector<IamfFrame> inside{source(0, {subblock(0, 160, step, {90, 0, 1}), subblock(160, 160, step, {-90, 0, 1}),
                                                   subblock(320, 160, step, {90, 0, 1})}),
                                        source(1, {subblock(block, block, step, {90, 0, 1})})};
    const std::vector<IamfFrame> right{source(0, {subblock(0, block, step, {-90, 0, 1})}),
                                       source(1, {subblock(block, block, step, {90, 0, 1})})};
    const auto reference = render(*renderer(OarTarget::binaural, info), held);
    CHECK(render(*renderer(OarTarget::binaural, info), inside) == reference);
    CHECK(render(*renderer(OarTarget::binaural, info), right) != reference);
}

// With the head turned by a to the left, a world-locked source sounds a
// further to the right and a head-locked one stays.
void test_head_pose() {
    const auto turn = [](double degrees) {
        const double half = degrees * std::numbers::pi / 360;
        return HeadPose{std::cos(half), 0, 0, std::sin(half)};
    };
    const auto near = [](const Planes& a, const Planes& b) {
        CHECK(a.size() == b.size());
        double largest = 0, peak = 0;
        for (std::size_t c = 0; c < a.size(); ++c) {
            CHECK(a[c].size() == b[c].size());
            for (std::size_t n = 0; n < a[c].size(); ++n) {
                largest = std::max(largest, double(std::abs(a[c][n] - b[c][n])));
                peak = std::max(peak, double(std::abs(b[c][n])));
            }
        }
        return peak > 0 && largest <= 2e-6 * peak;
    };
    auto info = object_info(1);
    const auto straight = render(*renderer(OarTarget::binaural, info), still(-50, 10, impulse(), 4));
    auto r = renderer(OarTarget::binaural, info);
    CHECK(r->add_head_pose(0, turn(90)) == OarStatus::ok);
    CHECK(near(render(*r, still(40, 10, impulse(), 4)), straight));
    info.headphones_rendering_mode = 2; // Head-locked.
    r = renderer(OarTarget::binaural, info);
    CHECK(r->add_head_pose(0, turn(90)) == OarStatus::ok);
    CHECK(near(render(*r, still(-50, 10, impulse(), 4)), straight));

    // The pose at the end of a block holds from there: after a turn within the
    // second, the third and later blocks render as with the head turned
    // before, and poses before the frames or without them change nothing.
    info = object_info(1);
    std::vector<IamfFrame> frames;
    for (unsigned u = 0; u < 6; ++u) {
        std::vector<float> x(block);
        for (unsigned n = 0; n < block; ++n) x[n] = u < 3 ? 0.0f : iamf_fixture::tone(4, u * block + n) / 32768.0f;
        frames.push_back(frame(u, {x, {subblock(u * block, block, IamfAnimation::step, {40, 10, 1})}}));
    }
    auto turned = renderer(OarTarget::binaural, info), moved = renderer(OarTarget::binaural, info);
    CHECK(turned->add_head_pose(-1000, turn(90)) == OarStatus::ok);
    CHECK(moved->add_head_pose(block, turn(0)) == OarStatus::ok);
    CHECK(moved->add_head_pose(2 * block, turn(90)) == OarStatus::ok);
    const auto reference = render(*turned, frames);
    CHECK(near(render(*moved, frames), reference));
    CHECK(!near(render(*renderer(OarTarget::binaural, info), frames), reference));
    // reset() looks ahead again.
    CHECK(moved->reset() == OarStatus::ok);
    CHECK(render(*moved, frames) == render(*renderer(OarTarget::binaural, info), frames));

    CHECK(moved->reset() == OarStatus::ok && moved->add_head_pose(5, turn(10)) == OarStatus::ok);
    CHECK(moved->add_head_pose(4, turn(10)) == OarStatus::invalid_argument);
    CHECK(moved->add_head_pose(6, {0.5, 0, 0, 0}) == OarStatus::invalid_argument && !moved->diagnostic().message.empty());
    CHECK(renderer(OarTarget::stereo)->add_head_pose(0, turn(10)) == OarStatus::unsupported);
}

void test_rejected_configurations() {
    OarDiagnostic d;
    auto info = object_info();
    info.position_parameter_id.reset();
    CHECK(!OarRenderer::create({OarTarget::stereo, rate, block}, std::span(&info, 1), d) && d.status == OarStatus::unsupported);
    info = object_info();
    info.sample_rate = 44100;
    CHECK(!OarRenderer::create({OarTarget::stereo, rate, block}, std::span(&info, 1), d) && d.element_id == 10u);
    auto r = renderer(OarTarget::stereo);
    auto f = still(30, 0, impulse())[0];
    f.info.sample_count = block / 2;
    Planes out;
    CHECK(r->render(f, out) == OarStatus::invalid_argument);
    // A position that leaves part of the frame uncovered is refused.
    auto gap = still(30, 0, impulse())[0];
    gap.elements[0].position->subblocks[0].end_sample = block / 2;
    CHECK(r->render(gap, out) == OarStatus::unsupported);
}

} // namespace

int main() {
    try {
        test_speaker_identity_and_routing();
        test_switch_speaker_target();
        test_moving_source_follows_its_position();
        test_moving_source_takes_the_great_circle();
        test_9_1_6_identity_symmetry_and_height();
        test_gains_apply_once();
        test_curve_sample_distances();
        test_gain_interpolation_on_full_sample_clock();
        test_bezier_position_clips_the_final_update_unit();
        test_gain_offset_takes_a_free_parameter_id();
        test_output_gains_follow_their_sub_mix();
        test_refused_frame_leaves_no_trace();
        test_reset_and_drain();
        test_binaural_mixed_tail();
        test_binaural_cues_tail_and_reset();
        test_binaural_moving_source_is_continuous();
        test_binaural_limits();
        test_binaural_positions_change_per_block();
        test_head_pose();
        test_rejected_configurations();
    } catch (const std::exception& error) {
        std::cerr << "oar renderer test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
