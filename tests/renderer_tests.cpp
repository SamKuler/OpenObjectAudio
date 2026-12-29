// SPDX-License-Identifier: Apache-2.0
#include "ooa/renderer.hpp"
#include "fixtures/ear_hoa_reference.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace {
using namespace ooa;
constexpr SignalId voice{81}, drum{17};
constexpr ElementId singer{19}, kit{52};

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void close(double actual, double expected, double tolerance, const char* message) {
    if (!(std::abs(actual - expected) <= tolerance)) throw std::runtime_error(message);
}
std::unique_ptr<EarRenderer> renderer(const SpeakerLayout& layout) {
    auto setup = EarRenderer::create(layout, 48000, 7);
    check(setup.error == RenderError::none && setup.renderer != nullptr, "renderer setup");
    return std::move(setup.renderer);
}
std::unique_ptr<EarRenderer> renderer(const SpeakerLayout& layout, std::optional<AdmScreen> screen) {
    auto setup = EarRenderer::create(layout, 48000, 7, {screen});
    check(setup.error == RenderError::none && setup.renderer != nullptr, "renderer setup with a screen");
    return std::move(setup.renderer);
}
auto frame(const SceneFrameData& data) {
    auto result = SceneFrame::create(data);
    check(static_cast<bool>(result), "validated test scene");
    return result.frame;
}
RenderedAudio render(EarRenderer& renderer, const SceneFrameData& data) {
    auto result = renderer.process(*frame(data));
    if (result.error != RenderError::none || !result.audio)
        throw std::runtime_error("worker render failed with RenderError " + std::to_string(int(result.error)));
    return std::move(*result.audio);
}
void rejects(EarRenderer& renderer, const SceneFrameData& data, RenderError expected) {
    auto result = renderer.process(*frame(data));
    check(result.error == expected && !result.audio, "typed render failure without output");
}

SceneFrameData point(std::int64_t start, std::uint32_t count, ObjectMotion motion) {
    return {{7, 48000, start, count, {}}, {{voice, std::vector<float>(count, 1.0f)}},
            {{singer, MonoObject{voice, std::move(motion), {}}}}, {}};
}

SceneFrameData direct_source(AdmDirectSpeaker speaker) {
    speaker.signal = voice;
    return {{7, 48000, -17, 5, {1, 4}},
            {{voice, {.625f, -.25f, 0, -.875f, .125f}}},
            {{singer, std::move(speaker)}}, {}};
}

void check_direct_pcm(EarRenderer& session, const AdmDirectSpeaker& speaker,
                      const std::vector<double>& gains, const char* message) {
    session.reset(7);
    const auto input = direct_source(speaker);
    const auto output = render(session, input);
    check(output.planes.size() == gains.size(), "ADM DirectSpeakers output channel count");
    for (std::size_t c = 0; c < gains.size(); ++c)
        for (std::size_t i = 0; i < input.info.sample_count; ++i)
            close(output.planes[c][i], input.planes[0].samples[i] * gains[c], 1e-6, message);
}

void adm_direct_ear_reference() {
    using enum SpeakerRole;
    auto itu_4_5_0 = make_layout(LayoutPreset::itu_2_5_0);
    itu_4_5_0.push_back({top_rear_left, PolarPosition{110,30,1}, 0});
    itu_4_5_0.push_back({top_rear_right, PolarPosition{-110,30,1}, 0});
    const auto side_layout = make_layout(LayoutPreset::surround_7_1_2_top_side);
    const std::array layouts{
        make_layout(LayoutPreset::stereo), make_layout(LayoutPreset::surround_5_1),
        make_layout(LayoutPreset::itu_2_5_0), itu_4_5_0, side_layout,
    };
    // Python EAR 5bb17b4 DirectSpeakersPanner with Common Definitions AP_00010003.
    // Rows use [L, R, C, LFE, Ls, Rs] source order. The top-side target has
    // its own 0+7+0 base and U±090 channels, with no standard layout alias.
    constexpr double downmix = .3535533905932738;
    const std::array<std::vector<double>, 6> stereo_gains{
        {{.5,0}, {0,.5}, {downmix,downmix}, {0,0}, {downmix,0}, {0,downmix}}
    };
    constexpr std::array retained{0, 1, 2, 3, 4, 5};
    constexpr std::array retained_side{0, 1, 2, 3, 6, 7};
    const std::array<std::vector<double>, 5> upper_gains{{
        {.7894452337692042,0},
        {.42230984077395856,0,0,0,.9064515422158393,0},
        {.1027703775075952,0,0,0,.9370300414697541,0,.33378578593184166,0},
        {.12426942007786024,0,0,0,.26673356053793035,0,.40361208213833066,0,.8663184207139037,0},
        {.05668057356278213,0,0,0,.04451882903572061,0,0,0,.9973993114304233,0},
    }};
    constexpr std::array labels{"M+030", "M-030", "M+000", "LFE", "M+110", "M-110"};
    constexpr std::array positions{PolarPosition{30,0,1}, PolarPosition{-30,0,1},
                                   PolarPosition{0,0,1}, PolarPosition{0,-30,1},
                                   PolarPosition{110,0,1}, PolarPosition{-110,0,1}};
    for (std::size_t layout = 0; layout < layouts.size(); ++layout) {
        auto target = layouts[layout];
        std::reverse(target.begin(), target.end());
        auto session = renderer(target);
        check(session->supports_adm_direct_speakers(), "qualified ADM DirectSpeakers target");
        for (std::size_t s = 0; s < labels.size(); ++s) {
            AdmDirectSpeaker speaker;
            speaker.position = positions[s];
            speaker.speaker_labels = {std::string("urn:itu:bs:2051:0:speaker:") + labels[s]};
            speaker.common_pack_id = "AP_00010003";
            if (s == 3) speaker.low_pass = 120;
            speaker.gain = .5;
            std::vector<double> expected(target.size());
            if (layout == 0) expected = stereo_gains[s];
            else expected[(layout == layouts.size() - 1 ? retained_side : retained)[s]] = .5;
            std::reverse(expected.begin(), expected.end());
            check_direct_pcm(*session, speaker, expected, "common pack signed PCM in target order");
        }
        AdmDirectSpeaker upper;
        upper.position = {87,28,1};
        auto expected = upper_gains[layout];
        std::reverse(expected.begin(), expected.end());
        check_direct_pcm(*session, upper, expected, "unlabelled upper point uses real target geometry");
    }
    auto sides = renderer(side_layout);
    AdmDirectSpeaker surround;
    surround.position = {110,0,1};
    surround.speaker_labels = {"M+110"};
    check_direct_pcm(*sides, surround, {0,0,0,0,.7773342756337348,0,.6290877712410065,0,0,0},
                     "custom pack geometry uses both installed side and rear");
    surround.common_pack_id = "AP_00010003";
    check_direct_pcm(*sides, surround, {0,0,0,0,0,0,1,0,0,0},
                     "common pack rule takes precedence over geometric fallback");
}

// The 7.1.4 and 9.1.6 targets in their channel order and geometry: 7.1 with top
// front (+-30, 30) and top rear (+-135, 30) pairs; 9.1.6 adds front wides at
// +-60 and top sides at (+-90, 30). The 5.1.4 target has its top rears at +-135.
SpeakerLayout seven_one_four_target() {
    using enum SpeakerRole;
    auto layout = make_layout(LayoutPreset::surround_7_1_2_top_side);
    layout.resize(8);
    for (auto [role, az] : {std::pair{top_front_left, 30.0}, {top_front_right, -30.0}, {top_rear_left, 135.0},
                            {top_rear_right, -135.0}})
        layout.push_back({role, PolarPosition{az, 30, 1}, 0});
    return layout;
}
SpeakerLayout nine_one_six_target() {
    using enum SpeakerRole;
    auto layout = make_layout(LayoutPreset::surround_7_1_2_top_side);
    layout.resize(8);
    for (auto [role, az, el] : {std::tuple{wide_left, 60.0, 0.0}, {wide_right, -60.0, 0.0}, {top_front_left, 30.0, 30.0},
                                {top_front_right, -30.0, 30.0}, {top_side_left, 90.0, 30.0},
                                {top_side_right, -90.0, 30.0}, {top_rear_left, 135.0, 30.0},
                                {top_rear_right, -135.0, 30.0}})
        layout.push_back({role, PolarPosition{az, el, 1}, 0});
    return layout;
}
SpeakerLayout five_one_four_target() {
    auto layout = make_layout(LayoutPreset::itu_2_5_0);
    layout.push_back({SpeakerRole::top_rear_left, PolarPosition{135, 30, 1}, 0});
    layout.push_back({SpeakerRole::top_rear_right, PolarPosition{-135, 30, 1}, 0});
    return layout;
}
SpeakerLayout five_one_six_target() {
    auto layout = five_one_four_target();
    const auto sides = make_layout(LayoutPreset::surround_5_1_2_top_side);
    layout.insert(layout.end() - 2, sides.end() - 2, sides.end());
    return layout;
}
SpeakerLayout nine_one_target() {
    auto layout = nine_one_six_target();
    layout.resize(10);
    return layout;
}
SpeakerLayout nine_one_two_target() {
    auto layout = nine_one_target();
    const auto sides = make_layout(LayoutPreset::surround_5_1_2_top_side);
    layout.insert(layout.end(), sides.end() - 2, sides.end());
    return layout;
}

void wide_and_height_targets_ear_reference() {
    // 7.1.4: Python EAR 5bb17b4 object gains, in the target's channel order.
    const std::vector<std::pair<PolarPosition, std::vector<double>>> seven_one_four_objects{
        {{45, 0, 1}, {0.939070801588, 0, 0, 0, 0.343723769333, 0, 0, 0, 0, 0, 0, 0}},
        {{75, 0, 1}, {0.343723769333, 0, 0, 0, 0.939070801588, 0, 0, 0, 0, 0, 0, 0}},
        {{160, 0, 1}, {0, 0, 0, 0, 0, 0, 0.906307787037, 0.422618261741, 0, 0, 0, 0}},
        {{-120, 0, 1}, {0, 0, 0, 0, 0, 0.459700843381, 0, 0.888073833977, 0, 0, 0, 0}},
        {{20, 15, 1}, {0.325638634837, 0, 0.51420293783, 0, 0, 0, 0, 0, 0.793444905604, 0, 0, 0}},
        {{110, 20, 1}, {0, 0, 0, 0, 0.611826210476, 0, 0, 0, 0.091794624504, 0, 0.785647780552, 0}},
        {{-160, 45, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0.088103763649, 0.088103763649, 0.457560202473, 0.880405653534}},
        {{90, 60, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0.628320279771, 0.200406209611, 0.724491772436, 0.200406209611}},
        {{30, -20, 1}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
    };
    // 9.1.6: Python EAR 5bb17b4 object gains, in the target's channel order.
    const std::vector<std::pair<PolarPosition, std::vector<double>>> nine_one_six_objects{
        {{45, 0, 1}, {0.707106781187, 0, 0, 0, 0, 0, 0, 0, 0.707106781187, 0, 0, 0, 0, 0, 0, 0}},
        {{75, 0, 1}, {0, 0, 0, 0, 0.707106781187, 0, 0, 0, 0.707106781187, 0, 0, 0, 0, 0, 0, 0}},
        {{160, 0, 1}, {0, 0, 0, 0, 0, 0, 0.906307787037, 0.422618261741, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{-120, 0, 1}, {0, 0, 0, 0, 0, 0.459700843381, 0, 0.888073833977, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{20, 15, 1}, {0.325638634837, 0, 0.51420293783, 0, 0, 0, 0, 0, 0, 0, 0.793444905604, 0, 0, 0, 0, 0}},
        {{110, 20, 1}, {0, 0, 0, 0, 0.409361668648, 0, 0.3312917336, 0, 0, 0, 0, 0, 0.660811319755, 0, 0.534787070874, 0}},
        {{-160, 45, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.073326870022, 0.073326870022, 0.073326870022, 0.073326870022, 0.449924476571, 0.880943043513}},
        {{90, 60, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.243259472485, 0.243259472485, 0.839121055171, 0.243259472485, 0.243259472485, 0.243259472485}},
        {{30, -20, 1}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
    };
    // 9.1.6 bed channels on 7.1.4: Python EAR 5bb17b4 DirectSpeakersPanner.
    const std::vector<std::pair<const char*, std::vector<double>>> to_seven_one_four{
        {"M+060", {0.707106781187, 0, 0, 0, 0.707106781187, 0, 0, 0, 0, 0, 0, 0}},
        {"U+090", {0, 0, 0, 0, 0.425613141159, 0, 0, 0, 0.572312311268, 0, 0.70093656806, 0}},
        {"U-135", {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0}},
        {"LFE1", {0, 0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0}},
    };
    // 9.1.6 bed channels on 5.1.4: Python EAR 5bb17b4 DirectSpeakersPanner.
    const std::vector<std::pair<const char*, std::vector<double>>> to_five_one_four{
        {"M+060", {0.837407564963, 0, 0, 0, 0.546578969722, 0, 0, 0, 0, 0}},
        {"U+090", {0.220527497638, 0, 0, 0, 0.325691984327, 0, 0.515478232834, 0, 0.761297934849, 0}},
        {"M+135", {0, 0, 0, 0, 0.906307787037, 0.422618261741, 0, 0, 0, 0}},
        {"M-090", {0, 0.367322643855, 0, 0, 0, 0.930093584169, 0, 0, 0, 0}},
        {"LFE1", {0, 0, 0, 1.0, 0, 0, 0, 0, 0, 0}},
    };
    auto seven_one_six = nine_one_six_target(), nine_one_four = nine_one_six_target();
    seven_one_six.erase(seven_one_six.begin() + 8, seven_one_six.begin() + 10); // omit M±060
    nine_one_four.erase(nine_one_four.begin() + 12, nine_one_four.begin() + 14); // omit U±090
    const auto check_points = [](const SpeakerLayout& layout,
                                 std::span<const std::pair<PolarPosition, std::vector<double>>> table = {}) {
        auto target = layout;
        std::reverse(target.begin(), target.end()); // Any channel order of the same speakers.
        auto session = renderer(target);
        check(session->supports_objects() && session->supports_adm_direct_speakers(), "extended room panners");
        // Each speaker direction plays on its own channel alone.
        for (std::size_t s = 0; s < target.size(); ++s) {
            if (!target[s].position) continue;
            const auto p = *target[s].position;
            session->reset(7);
            const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, {}, {p.azimuth, p.elevation, 1, 1}}));
            for (std::size_t c = 0; c < target.size(); ++c)
                close(out.planes[c][0], c == s ? 1 : 0, 1e-6, "point object at a speaker plays there alone");
        }
        for (const auto& [position, gains] : table) {
            session->reset(7);
            const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, {},
                                                                       {position.azimuth, position.elevation, 1, 1}}));
            for (std::size_t c = 0; c < target.size(); ++c)
                close(out.planes[c][0], gains[target.size() - 1 - c], 1e-6, "point object reference gains");
        }
    };
    check_points(seven_one_four_target(), seven_one_four_objects);
    check_points(nine_one_six_target(), nine_one_six_objects);
    check_points(seven_one_six);
    check_points(nine_one_four);
    // The bisector of two adjacent unit vectors feeds each at equal power.
    // At elevation 30 degrees and azimuths 30 and 90, the bisector rises
    // above the horizontal arc, to atan(tan(30 degrees) / cos(30 degrees)).
    const auto half = std::sqrt(.5);
    const auto elevation = std::atan(2. / 3.) * 180 / std::numbers::pi;
    using References = std::vector<std::pair<PolarPosition, std::vector<double>>>;
    check_points(nine_one_target(), References{{{45, 0, 1}, {half, 0, 0, 0, 0, 0, 0, 0, half, 0}}});
    check_points(nine_one_two_target(), References{{{90, 15, 1}, {0, 0, 0, 0, half, 0, 0, 0, 0, 0, half, 0}}});
    check_points(five_one_six_target(), References{{{60, elevation, 1}, {0, 0, 0, 0, 0, 0, half, 0, half, 0, 0, 0}}});
    // Deliberately place each direct source away from its labelled speaker.
    const auto labelled_channels = [](const SpeakerLayout& layout, const std::vector<const char*>& labels) {
        auto session = renderer(layout);
        for (std::size_t i = 0; i < labels.size(); ++i) {
            AdmDirectSpeaker speaker;
            speaker.position = {180, 0, 1};
            speaker.speaker_labels = {labels[i]};
            if (layout[i].role == SpeakerRole::lfe) speaker.low_pass = 120;
            std::vector<double> expected(layout.size());
            expected[i] = 1;
            check_direct_pcm(*session, speaker, expected, "extended room DirectSpeakers identity");
        }
    };
    std::vector<const char*> wide_labels{"M+030", "M-030", "M+000", "LFE1", "M+090", "M-090",
                                         "M+135", "M-135", "M+060", "M-060"};
    labelled_channels(nine_one_target(), wide_labels);
    wide_labels.insert(wide_labels.end(), {"U+090", "U-090"});
    labelled_channels(nine_one_two_target(), wide_labels);
    labelled_channels(five_one_six_target(), {"M+030", "M-030", "M+000", "LFE1", "M+110", "M-110",
                                              "U+030", "U-030", "U+090", "U-090", "U+110", "U-110"});
    // A 9.1.6 bed: on 9.1.6 every labelled channel keeps its speaker; on 7.1.4
    // and 5.1.4 the channels those targets lack are panned as Python EAR pans them.
    const std::tuple<const char*, double, double> bed[]{
        {"M+030", 30, 0}, {"M-030", -30, 0}, {"M+000", 0, 0}, {"LFE1", 0, -30}, {"M+090", 90, 0},
        {"M-090", -90, 0}, {"M+135", 135, 0}, {"M-135", -135, 0}, {"M+060", 60, 0}, {"M-060", -60, 0},
        {"U+045", 30, 30}, {"U-045", -30, 30}, {"U+090", 90, 30}, {"U-090", -90, 30}, {"U+135", 135, 30},
        {"U-135", -135, 30}};
    const auto bed_speaker = [&](const char* label) {
        const auto& entry = *std::find_if(std::begin(bed), std::end(bed),
                                          [&](const auto& b) { return std::string_view(std::get<0>(b)) == label; });
        AdmDirectSpeaker speaker;
        speaker.position = {std::get<1>(entry), std::get<2>(entry), 1};
        speaker.speaker_labels = {label};
        if (std::string_view(label) == "LFE1") speaker.low_pass = 120;
        return speaker;
    };
    for (const auto& layout : {nine_one_six_target(), seven_one_six, nine_one_four}) {
        auto session = renderer(layout);
        const auto source = nine_one_six_target();
        for (std::size_t s = 0; s < layout.size(); ++s) {
            const auto slot = std::ranges::find(source, layout[s].role, &Speaker::role) - source.begin();
            std::vector<double> expected(layout.size());
            expected[s] = 1;
            check_direct_pcm(*session, bed_speaker(std::get<0>(bed[slot])), expected, "bed keeps its speakers");
        }
    }
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &to_seven_one_four},
                                        std::pair{five_one_four_target(), &to_five_one_four}}) {
        auto session = renderer(layout);
        for (const auto& [label, gains] : *table)
            check_direct_pcm(*session, bed_speaker(label), gains, "Python EAR DirectSpeakers downmix");

        // The same reference gains must apply to unpositioned, role-only beds.
        // Excite each source in its own time slot and reverse the host order.
        auto reversed = layout;
        std::reverse(reversed.begin(), reversed.end());
        auto adapted = EarRenderer::create(reversed, 48000, 7, {.adapt_bed = true});
        check(bool(adapted.renderer), "speaker bed adaptation setup");
        DirectSpeakers input;
        SceneFrameData data;
        data.info = {7, 48000, 0, std::size(bed), {}};
        for (const auto& speaker : nine_one_six_target()) {
            const auto slot = input.layout.size();
            const SignalId id{slot + 1};
            input.layout.push_back({speaker.role, {}, 0});
            input.signals.push_back(id);
            auto& plane = data.planes.emplace_back(id, std::vector<float>(std::size(bed)));
            plane.samples[slot] = -0.5f;
        }
        data.elements.push_back({kit, std::move(input)});
        const auto output = render(*adapted.renderer, data);
        for (const auto& [label, gains] : *table) {
            const auto it = std::find_if(std::begin(bed), std::end(bed),
                [&](const auto& b) { return std::string_view(std::get<0>(b)) == label; });
            const auto slot = it - std::begin(bed);
            for (std::size_t c = 0; c < gains.size(); ++c)
                close(output.planes[gains.size() - 1 - c][slot], -0.5 * gains[c], 1e-6,
                      "adapted bed matches Python EAR in host order");
        }
    }
}

void cartesian_ear_reference() {
    // ADM Cartesian points on the loudspeaker cube surface take the BS.2127
    // section 10 conversion to polar, then the point source panner.
    // 7.1.4: Python EAR 5bb17b4 to_polar, then GainCalc, in the target's channel order.
    const std::vector<std::pair<AdmCartesianState, std::vector<double>>> seven_one_four{
        {{0, 1, 0, 1}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{-1, 1, 0, 1}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{1, 0.5, 0, 1}, {0, 0.871333610869, 0, 0, 0, 0.490691082628, 0, 0, 0, 0, 0, 0}},
        {{0.3, 1, 0.4, 1}, {0, 0, 0.789042178393, 0, 0, 0, 0, 0, 0.077153135339, 0.609475048237, 0, 0}},
        {{-1, -0.2, 0.7, 1}, {0, 0, 0, 0, 0.654529961605, 0, 0, 0, 0.653822434527, 0, 0.37961395321, 0}},
        {{0.6, -1, -0.3, 1}, {0, 0, 0, 0, 0, 0.27210861468, 0, 0.96226654406, 0, 0, 0, 0}},
        {{0.4, 0.2, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0.242549498039, 0.824242450832, 0.242549498039, 0.450515109901}},
        {{-0.7, -0.6, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0.48261715555, 0.0223347313622, 0.875261675569, 0.0223347313622}},
        {{1, -1, 1, 1}, {0, 0, 0, 0, 0, 0.289954565922, 0, 0, 0, 0.276862645947, 0, 0.91611867407}},
        {{0, 0, 1, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0.5, 0.5, 0.5, 0.5}},
        {{0, 1, -1, 1}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{0.2, -0.5, -1, 1}, {0.183242363678, 0.183242363678, 0.183242363678, 0, 0.183242363678, 0.183242363678, 0.222995389213, 0.884524865201, 0, 0, 0, 0}},
        {{-1, -1, 0, 1}, {0, 0, 0, 0, 0.777334275634, 0, 0.629087771241, 0, 0, 0, 0, 0}},
        {{1, 0.25, -0.5, 1}, {0, 0.695812505367, 0, 0, 0, 0.718223473144, 0, 0, 0, 0, 0, 0}},
    };
    // 5.1.4: Python EAR 5bb17b4 to_polar, then GainCalc, in the target's channel order.
    const std::vector<std::pair<AdmCartesianState, std::vector<double>>> five_one_four{
        {{0, 1, 0, 1}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {{-1, 1, 0, 1}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{1, 0.5, 0, 1}, {0, 0.923879532511, 0, 0, 0, 0.382683432365, 0, 0, 0, 0}},
        {{0.3, 1, 0.4, 1}, {0, 0, 0.789042178393, 0, 0, 0, 0.077153135339, 0.609475048237, 0, 0}},
        {{-1, -0.2, 0.7, 1}, {0.438372972189, 0, 0, 0, 0.467359932034, 0, 0.525221869029, 0, 0.559951622443, 0}},
        {{0.6, -1, -0.3, 1}, {0, 0, 0, 0, 0.309016994375, 0.951056516295, 0, 0, 0, 0}},
        {{0.4, 0.2, 1, 1}, {0, 0, 0, 0, 0, 0, 0.242549498039, 0.824242450832, 0.242549498039, 0.450515109901}},
        {{-0.7, -0.6, 1, 1}, {0, 0, 0, 0, 0, 0, 0.48261715555, 0.0223347313622, 0.875261675569, 0.0223347313622}},
        {{1, -1, 1, 1}, {0, 0.0860668853007, 0, 0, 0, 0.268654266678, 0, 0.292697736742, 0, 0.913644028688}},
        {{0, 0, 1, 1}, {0, 0, 0, 0, 0, 0, 0.5, 0.5, 0.5, 0.5}},
        {{0, 1, -1, 1}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {{0.2, -0.5, -1, 1}, {0.0334243935219, 0.0334243935219, 0.0334243935219, 0, 0.466195482389, 0.882785479011, 0, 0, 0, 0}},
        {{-1, -1, 0, 1}, {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0}},
        {{1, 0.25, -0.5, 1}, {0, 0.831469612303, 0, 0, 0, 0.55557023302, 0, 0, 0, 0}},
    };
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &seven_one_four},
                                        std::pair{five_one_four_target(), &five_one_four}}) {
        auto session = renderer(layout);
        for (const auto& [state, gains] : *table) {
            session->reset(7);
            const auto out = render(*session, point(0, 1, AdmCartesianRamp{0, 0, {}, state}));
            for (std::size_t c = 0; c < gains.size(); ++c)
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR Cartesian object gains");
        }
    }
    // Corner to corner, a Cartesian ramp crossfades the gains of the converted
    // directions as the polar ramp does, fractional endpoints included.
    auto session = renderer(seven_one_four_target());
    const auto cartesian = render(*session, point(0, 8, AdmCartesianRamp{0, 6, {-1, 1, 0, 1}, {1, -1, 1, .5},
                                                                          {1, 3}, {2, 3}}));
    session->reset(7);
    const auto polar = render(*session, point(0, 8, AdmPolarRamp{0, 6, {30, 0, 1, 1}, {-110, 30, 1, .5}, {1, 3}, {2, 3}}));
    for (std::size_t c = 0; c < polar.planes.size(); ++c)
        for (std::size_t n = 0; n < 8; ++n)
            close(cartesian.planes[c][n], polar.planes[c][n], 1e-6, "Cartesian ramp follows the converted ramp");

    // A Cartesian 7.1.4 bed keeps every speaker by label; on 5.1.4 the labels
    // the target lacks fall back to the converted position.
    const std::pair<const char*, CartesianPosition> bed[]{
        {"M+030", {-1, 1, 0}},
        {"M-030", {1, 1, 0}},
        {"M+000", {0, 1, 0}},
        {"LFE1", {-1, 1, -1}},
        {"M+090", {-1, 0, 0}},
        {"M-090", {1, 0, 0}},
        {"M+135", {-1, -1, 0}},
        {"M-135", {1, -1, 0}},
        {"U+045", {-1, 1, 1}},
        {"U-045", {1, 1, 1}},
        {"U+135", {-1, -1, 1}},
        {"U-135", {1, -1, 1}}};
    const auto bed_speaker = [&](const char* label) {
        AdmDirectSpeaker speaker;
        speaker.cartesian = std::find_if(std::begin(bed), std::end(bed), [&](const auto& b) {
                                return std::string_view(b.first) == label;
                            })->second;
        speaker.speaker_labels = {label};
        if (std::string_view(label) == "LFE1") speaker.low_pass = 120;
        return speaker;
    };
    for (std::size_t s = 0; s < std::size(bed); ++s) {
        std::vector<double> expected(12);
        expected[s] = 1;
        check_direct_pcm(*session, bed_speaker(bed[s].first), expected, "Cartesian 7.1.4 bed keeps its speakers");
    }
    // Python EAR 5bb17b4 DirectSpeakersPanner given each label and the converted position.
    const std::vector<std::pair<const char*, std::vector<double>>> to_five_one_four{
        {"M+090", {0.707106781187, 0, 0, 0, 0.707106781187, 0, 0, 0, 0, 0}},
        {"M-090", {0, 0.707106781187, 0, 0, 0, 0.707106781187, 0, 0, 0, 0}},
        {"M+135", {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0}},
        {"U+045", {0, 0, 0, 0, 0, 0, 1.0, 0, 0, 0}},
        {"U-135", {0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0}},
        {"LFE1", {0, 0, 0, 1.0, 0, 0, 0, 0, 0, 0}}};
    auto five = renderer(five_one_four_target());
    for (const auto& [label, gains] : to_five_one_four)
        check_direct_pcm(*five, bed_speaker(label), gains, "Cartesian bed on 5.1.4");
    // Unlabelled channels: the same panner at the converted position.
    const std::vector<std::pair<CartesianPosition, std::vector<double>>> unlabelled{
        {{0.5, 1, 0}, {0, 0.707106781187, 0.707106781187, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{-1, 0.3, 0.2}, {0.518957522586, 0, 0, 0, 0.770991804162, 0, 0, 0, 0.36912698041, 0, 0, 0}},
        {{0.3, -1, 1}, {0, 0, 0, 0, 0, 0, 0.0310349173183, 0.151314773971, 0, 0, 0.198507858073, 0.967850868351}},
        {{0, 0, 1}, {0, 0, 0, 0, 0, 0, 0, 0, 0.5, 0.5, 0.5, 0.5}}};
    for (const auto& [position, gains] : unlabelled) {
        AdmDirectSpeaker speaker;
        speaker.cartesian = position;
        check_direct_pcm(*session, speaker, gains, "unlabelled Cartesian speaker on 7.1.4");
    }
}

void extent_ear_reference() {
    // Python EAR 5bb17b4 GainCalc with width, height and depth (Cartesian blocks
    // through to_polar), in each target's channel order.
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> polar_seven{
        {{0, 0, 1, 1, {30, 0, 0}}, {0.214171425892, 0.214171425892, 0.95010725649, 0, 0, 0, 0, 0, 0.052713384577, 0.052713384577, 0, 0}},
        {{30, 0, 1, 1, {60, 20, 0}}, {0.840860199478, 0.00400112610155, 0.423822742748, 0, 0.260592191057, 0, 0, 0, 0.212778182427, 0.011382165732, 0, 0}},
        {{45, 15, 1, 1, {90, 30, 0}}, {0.40881285432, 0.000589114187869, 0.260494676716, 0, 0.532134285175, 0, 0.0002713237303, 0, 0.682715801647, 0.0662445366383, 0.106571981085, 0.000681035032127}},
        {{-110, 0, 1, 1, {20, 60, 0}}, {0.000807617373233, 0.000807617373233, 0.000807617373233, 0, 0.000807617373233, 0.798564035003, 0.000807617373233, 0.479678637043, 0, 0.0629886179821, 0, 0.358096439441}},
        {{90, 45, 1, 1, {120, 120, 0}}, {0.106627092661, 0, 0.00858454404616, 0, 0.360904886119, 0, 0.151063656376, 0.0143162228487, 0.575954042335, 0.220152286876, 0.624663771484, 0.254724426923}},
        {{0, 0, 1, 1, {0, 0, 0.5}}, {0.0743017806476, 0.0743017806476, 0.991906188849, 0, 0, 0, 0, 0, 0.0504014052804, 0.0504014052804, 0, 0}},
        {{30, 0, 1, 1, {40, 10, 0.3}}, {0.907320529837, 0.000244261671666, 0.334133987319, 0, 0.187558790374, 0, 0, 0, 0.173012593355, 0.00349538045834, 0, 0}},
        {{-135, 30, 1, 1, {10, 10, 0.8}}, {0, 0, 0, 0, 0, 0.0845620433486, 0.0335134542242, 0.219400403231, 0.0293883226088, 0.0808161798177, 0.112229157977, 0.961040717112}},
        {{180, 0, 1, 1, {200, 90, 0.2}}, {0.0335854275822, 0.0335854275822, 0.016610790173, 0, 0.292147346069, 0.292147346069, 0.553706732152, 0.553706732152, 0.0663706648984, 0.0663706648984, 0.319980902046, 0.319980902046}},
        {{0, 90, 1, 1, {45, 45, 0}}, {0, 0, 0, 0, 0, 0, 0, 0, 0.486852775619, 0.486852775619, 0.512810271808, 0.512810271808}},
        {{60, -30, 1, 1, {80, 40, 0}}, {0.686502549439, 0.0402816900902, 0.124130962084, 0, 0.706502469366, 0.0402816900902, 0.0963959074621, 0.0402816900902, 0, 0, 0, 0}},
        {{-20, 10, 1, 1, {360, 360, 0}}, {0.250590547809, 0.250590547809, 0.212846133976, 0, 0.330147525919, 0.330147525919, 0.373604647577, 0.373604647577, 0.273605420736, 0.273605420736, 0.30185243275, 0.30185243275}}};
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> polar_five{
        {{0, 0, 1, 1, {30, 0, 0}}, {0.214171425892, 0.214171425892, 0.95010725649, 0, 0, 0, 0.052713384577, 0.052713384577, 0, 0}},
        {{30, 0, 1, 1, {60, 20, 0}}, {0.876184890174, 0.00387216633704, 0.410162568159, 0, 0.180465924778, 0, 0.175802360927, 0.0110153086585, 0.0213531051963, 0}},
        {{45, 15, 1, 1, {90, 30, 0}}, {0.659920356677, 0.000558203156796, 0.246826428332, 0, 0.367852680432, 0, 0.56987287944, 0.0627686622279, 0.198923379563, 0.000645300881646}},
        {{-110, 0, 1, 1, {20, 60, 0}}, {0.000522197025108, 0.105580940694, 0.000522197025108, 0, 0.0598636040104, 0.93947944428, 0, 0.0734264725512, 0.00244699015101, 0.311848372838}},
        {{90, 45, 1, 1, {120, 120, 0}}, {0.231894704169, 0, 0.00832580122228, 0, 0.414143058989, 0.0526718507184, 0.535441698071, 0.213516777281, 0.612939428707, 0.252754348267}},
        {{0, 0, 1, 1, {0, 0, 0.5}}, {0.0743017806476, 0.0743017806476, 0.991906188849, 0, 0, 0, 0.0504014052804, 0.0504014052804, 0, 0}},
        {{30, 0, 1, 1, {40, 10, 0.3}}, {0.92369765467, 0.00023797636863, 0.327247737363, 0, 0.132760610337, 0, 0.147830481334, 0.00340543787644, 0.0141660382337, 0}},
        {{-135, 30, 1, 1, {10, 10, 0.8}}, {0, 0.0108949155787, 0, 0, 0.106962230143, 0.338476595884, 0.0301721383106, 0.0894563887436, 0.14062117998, 0.919340446462}},
        {{180, 0, 1, 1, {200, 90, 0.2}}, {0.0715897565176, 0.0715897565176, 0.00477443259756, 0, 0.661521800277, 0.661521800277, 0.0496161177489, 0.0496161177489, 0.234074043364, 0.234074043364}},
        {{0, 90, 1, 1, {45, 45, 0}}, {0, 0, 0, 0, 0, 0, 0.486852775619, 0.486852775619, 0.512810271808, 0.512810271808}},
        {{60, -30, 1, 1, {80, 40, 0}}, {0.793904676619, 0.0351190089113, 0.113351266381, 0, 0.595285390432, 0.0356204155482, 0, 0, 0, 0}},
        {{-20, 10, 1, 1, {360, 360, 0}}, {0.274638237271, 0.274638237271, 0.176270371445, 0, 0.53641036457, 0.53641036457, 0.229628267891, 0.229628267891, 0.261864461259, 0.261864461259}}};
    const std::vector<std::pair<AdmCartesianState, std::vector<double>>> cartesian_seven{
        {{0, 1, 0, 1, {0.4, 0, 0}}, {0.350504588615, 0.350504588615, 0.863923386912, 0, 0, 0, 0, 0, 0.0629660554064, 0.0629660554064, 0, 0}},
        {{-1, 1, 0, 1, {0.5, 0.3, 0}}, {0.692353283261, 0.0444667060303, 0.466684998539, 0, 0.345148076627, 0.00176730436717, 0.00176730436717, 0.00176730436717, 0.418710976449, 0.0785313293622, 0.0158270001697, 0.00128258833992}},
        {{1, 0.5, 0, 1, {0.2, 0.6, 0.4}}, {0.0242273662995, 0.617083776944, 0.149269717539, 0, 0.0242273662995, 0.574010751524, 0.0242273662995, 0.0263260370508, 0.0369032541686, 0.494339018673, 0.0182997383651, 0.137535699941}},
        {{0.4, 0.2, 1, 1, {0.6, 0, 0.2}}, {0, 0.0121562821834, 0.00750671693827, 0, 0, 0.0737188398921, 0, 0, 0.34685014291, 0.760045190555, 0.236710225147, 0.490261116792}},
        {{-1, -1, 0, 1, {1, 1, 1}}, {0.250590547809, 0.250590547809, 0.212846133976, 0, 0.330147525919, 0.330147525919, 0.373604647577, 0.373604647577, 0.273605420736, 0.273605420736, 0.30185243275, 0.30185243275}},
        {{0, 1, -1, 1, {0.3, 0.3, 0}}, {0.436204493065, 0.436204493065, 0.777342456672, 0, 0.064303929136, 0.064303929136, 0.0588217430469, 0.0588217430469, 0, 0, 0, 0}}};
    const std::vector<std::pair<AdmCartesianState, std::vector<double>>> cartesian_five{
        {{0, 1, 0, 1, {0.4, 0, 0}}, {0.350504588615, 0.350504588615, 0.863923386912, 0, 0, 0, 0.0629660554064, 0.0629660554064, 0, 0}},
        {{-1, 1, 0, 1, {0.5, 0.3, 0}}, {0.782981062192, 0.0419932337269, 0.440808972498, 0, 0.23282417278, 0.00168537273768, 0.357073904413, 0.074159625993, 0.0604305399918, 0.00121033866963}},
        {{1, 0.5, 0, 1, {0.2, 0.6, 0.4}}, {0.0215967135322, 0.771057668207, 0.137103053684, 0, 0.0215967135322, 0.421170316318, 0.0341850216029, 0.419543721767, 0.0169503117678, 0.175734715714}},
        {{0.4, 0.2, 1, 1, {0.6, 0, 0.2}}, {0, 0.0725843486213, 0.00749169990934, 0, 0, 0.0452336761306, 0.346143539451, 0.74059242124, 0.236227782047, 0.518201941331}},
        {{-1, -1, 0, 1, {1, 1, 1}}, {0.274638237271, 0.274638237271, 0.176270371445, 0, 0.53641036457, 0.53641036457, 0.229628267891, 0.229628267891, 0.261864461259, 0.261864461259}},
        {{0, 1, -1, 1, {0.3, 0.3, 0}}, {0.439943723175, 0.439943723175, 0.776269307477, 0, 0.0717809276467, 0.0717809276467, 0, 0, 0, 0}}};
    const auto verify = [](EarRenderer& session, const auto& table) {
        for (const auto& [state, gains] : table) {
            session.reset(7);
            const auto out = render(session, point(0, 1, AdmRamp<std::decay_t<decltype(state)>>{0, 0, state, state}));
            double power = 0;
            for (std::size_t c = 0; c < gains.size(); ++c) {
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR extended object gains");
                power += double(out.planes[c][0]) * out.planes[c][0];
            }
            close(power, 1, 1e-6, "extended gains keep unit power");
        }
    };
    auto seven = renderer(seven_one_four_target());
    verify(*seven, polar_seven);
    verify(*seven, cartesian_seven);
    auto five = renderer(five_one_four_target());
    verify(*five, polar_five);
    verify(*five, cartesian_five);

    // A point and the same direction with a size: the size spreads the source
    // and leaves its total power alone.
    seven->reset(7);
    const auto point_source = render(*seven, point(0, 1, AdmPolarRamp{0, 0, {}, {30, 0, 1, 1}}));
    seven->reset(7);
    const auto extended = render(*seven, point(0, 1, AdmPolarRamp{0, 0, {}, {30, 0, 1, 1, {60, 20, 0}}}));
    std::size_t point_channels = 0, extended_channels = 0;
    for (std::size_t c = 0; c < 12; ++c) {
        point_channels += point_source.planes[c][0] > 1e-3f;
        extended_channels += extended.planes[c][0] > 1e-3f;
    }
    check(point_channels == 1 && extended_channels >= 4 && extended.planes[0][0] < point_source.planes[0][0],
          "a size spreads the point source");
}

void distance_ear_reference() {
    // Python EAR 5bb17b4 GainCalc at distances other than 1, with and without
    // sizes (Cartesian blocks through to_polar), in each target's channel order.
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> polar_seven{
        {{30, 0, 0.5, 1, {0, 0, 0}}, {0.844434456956, 0, 0.348136128218, 0, 0.201418068724, 0, 0, 0, 0.353573441739, 0.0121662532821, 0.0004993041331, 0}},
        {{30, 0, 0.2, 1, {0, 0, 0}}, {0.421287960168, 0.311319579058, 0.343120886383, 0, 0.51106009042, 0.105342679444, 0.0997975996793, 0.0626191784197, 0.445554554777, 0.278096891424, 0.202745392994, 0.0688620099823}},
        {{30, 0, 0, 1, {0, 0, 0}}, {0.250590547809, 0.250590547809, 0.212846133976, 0, 0.330147525919, 0.330147525919, 0.373604647577, 0.373604647577, 0.273605420736, 0.273605420736, 0.30185243275, 0.30185243275}},
        {{30, 0, 1.5, 1, {0, 0, 0}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{30, 0, 3, 1, {30, 10, 0}}, {0.987913028293, 0, 0.112085004892, 0, 0.0564217164636, 0, 0, 0, 0.0910021434854, 0, 0, 0}},
        {{-110, 20, 0.7, 1, {40, 20, 0}}, {0, 0.00614177063685, 0, 0, 0, 0.567157717543, 0.0137786236076, 0.317454314817, 0.00832866371815, 0.260101732911, 0.0263848507406, 0.713378490824}},
        {{0, 0, 0.1, 1, {0, 0, 0.6}}, {0.325908949814, 0.325908949814, 0.53647173836, 0, 0.23376199032, 0.23376199032, 0.264191405705, 0.264191405705, 0.282629208236, 0.282629208236, 0.213451064852, 0.213451064852}},
        {{90, 45, 0.3, 1, {0, 0, 0.2}}, {0.12564690339, 0.000387381740196, 0.0350066393279, 0, 0.327932950453, 0.000387381740196, 0.175848493919, 0.0374400081929, 0.566975099551, 0.22512407033, 0.638418252818, 0.251799816598}},
        {{180, 0, 2, 1, {0, 0, 0.5}}, {0, 0, 0, 0, 0, 0, 0.707106781187, 0.707106781187, 0, 0, 0, 0}},
        {{0, 90, 0.05, 1, {10, 10, 0}}, {0.234900771541, 0.234900771541, 0.19574142519, 0, 0.31945717071, 0.31945717071, 0.363895822618, 0.363895822618, 0.293655115846, 0.293655115846, 0.323972057532, 0.323972057532}},
        {{-45, -20, 0.9, 1, {0, 0, 0}}, {0, 0.937862467434, 0, 0, 0, 0.347007193265, 0, 0, 0, 0, 0, 0}},
        {{135, 30, 0.4, 1, {60, 0, 0}}, {0.038577358067, 0, 0, 0, 0.363891801603, 3.44528571249e-05, 0.403103714315, 0.261061562079, 0.295989592824, 0.0543136542824, 0.666789269551, 0.316671844664}}};
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> polar_five{
        {{30, 0, 0.5, 1, {0, 0, 0}}, {0.878094450716, 0, 0.336373863197, 0, 0.133559894684, 0, 0.311496129089, 0.0117551994333, 0.0282221749956, 0}},
        {{30, 0, 0.2, 1, {0, 0, 0}}, {0.55296991098, 0.315383436249, 0.331699149578, 0, 0.435366060133, 0.0935269970453, 0.405789980327, 0.260479202384, 0.220679991581, 0.0723031996204}},
        {{30, 0, 0, 1, {0, 0, 0}}, {0.274638237271, 0.274638237271, 0.176270371445, 0, 0.53641036457, 0.53641036457, 0.229628267891, 0.229628267891, 0.261864461259, 0.261864461259}},
        {{30, 0, 1.5, 1, {0, 0, 0}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{30, 0, 3, 1, {30, 10, 0}}, {0.989032149898, 0, 0.111827955407, 0, 0.0441386058604, 0, 0.0857495830027, 0, 0.00295082100429, 0}},
        {{-110, 20, 0.7, 1, {40, 20, 0}}, {0, 0.177085799481, 0, 0, 0.0889010748896, 0.707854237108, 0.00767324407424, 0.223539619625, 0.0411996255407, 0.638712257713}},
        {{0, 0, 0.1, 1, {0, 0, 0.6}}, {0.337275907933, 0.337275907933, 0.529243276873, 0, 0.379424302119, 0.379424302119, 0.2606431392, 0.2606431392, 0.1851974401, 0.1851974401}},
        {{90, 45, 0.3, 1, {0, 0, 0.2}}, {0.223078362998, 0.000150520214553, 0.0328552613896, 0, 0.387120013626, 0.0798254468564, 0.527998529713, 0.214090801927, 0.641748939996, 0.2376205491}},
        {{180, 0, 2, 1, {0, 0, 0.5}}, {0, 0, 0, 0, 0.707106781187, 0.707106781187, 0, 0, 0, 0}},
        {{0, 90, 0.05, 1, {10, 10, 0}}, {0.261354238456, 0.261354238456, 0.158750321134, 0, 0.530342381628, 0.530342381628, 0.244772790986, 0.244772790986, 0.279135036949, 0.279135036949}},
        {{-45, -20, 0.9, 1, {0, 0, 0}}, {0, 0.961255480316, 0, 0, 0, 0.275659031346, 0, 0, 0, 0}},
        {{135, 30, 0.4, 1, {60, 0, 0}}, {0.156356160054, 2.13836861729e-07, 0, 0, 0.642587215447, 0.308235906693, 0.245151940072, 0.0485081447925, 0.582640650527, 0.25632480587}}};
    const std::vector<std::pair<AdmCartesianState, std::vector<double>>> cartesian_seven{
        {{0.5, 0.5, 0, 1, {0, 0, 0}}, {0, 0.844434456956, 0.348136128218, 0, 0, 0.201418068724, 0, 0, 0.0121662532821, 0.353573441739, 0, 0.0004993041331}},
        {{0, 0, 0, 1, {0, 0, 0}}, {0.250590547809, 0.250590547809, 0.212846133976, 0, 0.330147525919, 0.330147525919, 0.373604647577, 0.373604647577, 0.273605420736, 0.273605420736, 0.30185243275, 0.30185243275}},
        {{0.2, -0.3, 0.1, 1, {0, 0, 0}}, {0.00396027964882, 0.0276704890636, 0.00396027964882, 0, 0.00396027964882, 0.490233556834, 0.127435605317, 0.580142658071, 0.0371132158802, 0.21265150891, 0.122414623379, 0.586915343194}},
        {{-0.6, 0.8, 0.4, 1, {0.2, 0.1, 0}}, {0.393731656056, 0.000594818362476, 0.410385195307, 0, 0.0855337264533, 0, 0, 0, 0.799602555491, 0.172360995531, 0.0120957449434, 0.00491281466142}},
        {{1.5, 1, 0, 1, {0, 0, 0}}, {0, 0.946553190159, 0, 0, 0, 0.322547761115, 0, 0, 0, 0, 0, 0}},
        {{0, 0.3, -0.2, 1, {0, 0, 0.3}}, {0.424678003844, 0.424678003844, 0.533892237931, 0, 0.295871461681, 0.295871461681, 0.164287477552, 0.164287477552, 0.236243550741, 0.236243550741, 0.0823821570829, 0.0823821570829}}};
    const std::vector<std::pair<AdmCartesianState, std::vector<double>>> cartesian_five{
        {{0.5, 0.5, 0, 1, {0, 0, 0}}, {0, 0.878094450716, 0.336373863197, 0, 0, 0.133559894684, 0.0117551994333, 0.311496129089, 0, 0.0282221749956}},
        {{0, 0, 0, 1, {0, 0, 0}}, {0.274638237271, 0.274638237271, 0.176270371445, 0, 0.53641036457, 0.53641036457, 0.229628267891, 0.229628267891, 0.261864461259, 0.261864461259}},
        {{0.2, -0.3, 0.1, 1, {0, 0, 0}}, {0.00119113471045, 0.142923558962, 0.00119113471045, 0, 0.238361451079, 0.80169783916, 0.032313562795, 0.174227883852, 0.107320190261, 0.486946883065}},
        {{-0.6, 0.8, 0.4, 1, {0.2, 0.1, 0}}, {0.45535826937, 0.00059361207055, 0.410036769484, 0, 0.0440817038967, 0, 0.768560842391, 0.172185844474, 0.0470886966419, 0.00490574648307}},
        {{1.5, 1, 0, 1, {0, 0, 0}}, {0, 0.965925826289, 0, 0, 0, 0.258819045103, 0, 0, 0, 0}},
        {{0, 0.3, -0.2, 1, {0, 0, 0.3}}, {0.453940502537, 0.453940502537, 0.525367992403, 0, 0.319119876198, 0.319119876198, 0.214113647734, 0.214113647734, 0.0908300991105, 0.0908300991105}}};
    const auto verify = [](EarRenderer& session, const auto& table) {
        for (const auto& [state, gains] : table) {
            session.reset(7);
            const auto out = render(session, point(0, 1, AdmRamp<std::decay_t<decltype(state)>>{0, 0, state, state}));
            double power = 0;
            for (std::size_t c = 0; c < gains.size(); ++c) {
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR gains at a non-unit distance");
                power += double(out.planes[c][0]) * out.planes[c][0];
            }
            close(power, 1, 1e-6, "distance changes no power");
        }
    };
    auto seven = renderer(seven_one_four_target());
    verify(*seven, polar_seven);
    verify(*seven, cartesian_seven);
    auto five = renderer(five_one_four_target());
    verify(*five, polar_five);
    verify(*five, cartesian_five);

    // Beyond 1 a point stays a point; at the origin it fills every direction,
    // as a 360 by 360 degree source does.
    const auto gains_of = [&](const ObjectMotion& motion) {
        seven->reset(7);
        return render(*seven, point(0, 1, motion)).planes;
    };
    const auto far = gains_of(AdmPolarRamp{0, 0, {}, {-45, 0, 4, 1}});
    const auto at_speaker = gains_of(AdmPolarRamp{0, 0, {}, {-45, 0, 1, 1}});
    const auto origin = gains_of(AdmPolarRamp{0, 0, {}, {75, -10, 0, 1}});
    const auto sphere = gains_of(AdmPolarRamp{0, 0, {}, {75, -10, 1, 1, {360, 360, 0}}});
    const auto cube_centre = gains_of(AdmCartesianRamp{0, 0, {}, {0, 0, 0, 1}});
    for (std::size_t c = 0; c < 12; ++c) {
        close(far[c][0], at_speaker[c][0], 1e-6, "a point beyond unit distance");
        close(origin[c][0], sphere[c][0], 1e-6, "a point at the origin");
        close(cube_centre[c][0], sphere[c][0], 1e-6, "the cube centre");
    }
}

void channel_lock_ear_reference() {
    // Python EAR 5bb17b4 GainCalc with channelLock, with and without maxDistance,
    // in each target's channel order. (60, 0) lies equally near the front left
    // and side left loudspeakers; the lower absolute azimuth wins.
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> seven{
        {AdmPolarState{20, 0, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{40, 0, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.1}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{15, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.1}}, {0.707106781187, 0, 0.707106781187, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{15, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.3}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{100, 25, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{-170, 10, 0.5, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0}},
        {AdmPolarState{60, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.2}}, {0.707106781187, 0, 0, 0, 0.707106781187, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{60, 0, 1, 1, {0, 0, 0}, AdmChannelLock{1}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{-30, 60, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0, 0, 0}},
        {AdmPolarState{0, -40, 1, 1, {0, 0, 0}, AdmChannelLock{0.5}}, {0.0774818946835, 0.0774818946835, 0.98182449347, 0, 0.0774818946835, 0.0774818946835, 0.0774818946835, 0.0774818946835, 0, 0, 0, 0}},
        {AdmPolarState{110, 0, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{20, 0, 1, 1, {40, 20, 0}, AdmChannelLock{}}, {0.914961141211, 0, 0.307603227817, 0, 0.16586897908, 0, 0, 0, 0.201774989341, 0.000836520597638, 0, 0}},
        {AdmPolarState{-120, 10, 0.6, 1, {0, 0, 0.2}, AdmChannelLock{0.8}}, {0, 0, 0, 0, 0, 0.0305674304839, 0.0185549334592, 0.998418807444, 0, 0, 0.00127843905399, 0.0433543212772}}};
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> five{
        {AdmPolarState{20, 0, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{40, 0, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.1}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{15, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.1}}, {0.707106781187, 0, 0.707106781187, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{15, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.3}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{100, 25, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0}},
        {AdmPolarState{-170, 10, 0.5, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0}},
        {AdmPolarState{60, 0, 1, 1, {0, 0, 0}, AdmChannelLock{0.2}}, {0.837407564963, 0, 0, 0, 0.546578969722, 0, 0, 0, 0, 0}},
        {AdmPolarState{60, 0, 1, 1, {0, 0, 0}, AdmChannelLock{1}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{-30, 60, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 0, 0, 0, 1.0, 0, 0}},
        {AdmPolarState{0, -40, 1, 1, {0, 0, 0}, AdmChannelLock{0.5}}, {0.0905230470086, 0.0905230470086, 0.983474611691, 0, 0.0905230470086, 0.0905230470086, 0, 0, 0, 0}},
        {AdmPolarState{110, 0, 1, 1, {0, 0, 0}, AdmChannelLock{}}, {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0}},
        {AdmPolarState{20, 0, 1, 1, {40, 20, 0}, AdmChannelLock{}}, {0.929420388325, 0, 0.302118286048, 0, 0.11689461708, 0, 0.176177848162, 0.000821604412268, 0.0140933417419, 0}},
        {AdmPolarState{-120, 10, 0.6, 1, {0, 0, 0.2}, AdmChannelLock{0.8}}, {0, 0.0268421538227, 0, 0, 0.0202256255639, 0.998693041213, 0, 0.00333477494469, 0.000463624230471, 0.0383574844107}}};
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &seven},
                                        std::pair{five_one_four_target(), &five}}) {
        auto session = renderer(layout);
        for (const auto& [state, gains] : *table) {
            session->reset(7);
            const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state}));
            for (std::size_t c = 0; c < gains.size(); ++c)
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR channel lock gains");
        }
    }
    // Locking changes the PCM: a point between two loudspeakers moves onto one.
    auto session = renderer(seven_one_four_target());
    const AdmPolarState free{15, 0, 1, 1}, locked{15, 0, 1, 1, {}, AdmChannelLock{}};
    const auto panned = render(*session, point(0, 1, AdmPolarRamp{0, 0, free, free}));
    session->reset(7);
    const auto snapped = render(*session, point(0, 1, AdmPolarRamp{0, 0, locked, locked}));
    check(panned.planes[0][0] > .5f && panned.planes[2][0] > .5f && snapped.planes[2][0] == 1.0f &&
              snapped.planes[0][0] == 0.0f,
          "channel lock moves the source onto the centre loudspeaker");
}

void divergence_ear_reference() {
    // Python EAR 5bb17b4 GainCalc with objectDivergence, in each target's
    // channel order: elevated, near and extended sources, ranges up to 180.
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> seven{
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.5, 30}}, {0.57735026919, 0.57735026919, 0.57735026919, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{1, 30}}, {0.707106781187, 0.707106781187, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.3, 90}}, {0, 0, 0.733799385705, 0, 0.480384461415, 0.480384461415, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{30, 20, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.5, 45}}, {0.261370650358, 0.121573338546, 0.381566965307, 0, 0.505897221449, 0, 0, 0, 0.580595342795, 0.415884488379, 0.0730006784398, 0}},
        {AdmPolarState{-100, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.8, 60}}, {0, 0.650171526692, 0, 0, 0, 0.351430868297, 0.281745507827, 0.611876457715, 0, 0, 0, 0}},
        {AdmPolarState{0, 70, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.5, 45}}, {0, 0, 0, 0, 0.0195578138934, 0.0195578138934, 0, 0, 0.584663470621, 0.584663470621, 0.397223007941, 0.397223007941}},
        {AdmPolarState{150, -20, 0.5, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.6, 20}}, {0.00990936522283, 0.00990936522283, 0.00990936522283, 0, 0.212543660392, 0.00990936522283, 0.893692145, 0.39406707282, 0, 0, 0.0204408588425, 0.00633038108716}},
        {AdmPolarState{45, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.2, 180}}, {0.766748098746, 0, 0, 0, 0.280649282444, 0, 0, 0.57735026919, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {30, 10, 0}, std::nullopt, AdmDivergence{0.5, 45}}, {0.537594827812, 0.537594827812, 0.551483351086, 0, 0.229547739284, 0.229547739284, 0, 0, 0.0789474080431, 0.0789474080431, 0, 0}},
        {AdmPolarState{-60, 30, 0.7, 1, {20, 20, 0.3}, std::nullopt, AdmDivergence{0.7, 30}}, {0.000779753208895, 0.191236648256, 0.142444095202, 0, 0, 0.420281037919, 3.37750175081e-05, 0.0503381631891, 0.136395891415, 0.739633493415, 0.0346298938119, 0.443967070988}}};
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> five{
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.5, 30}}, {0.57735026919, 0.57735026919, 0.57735026919, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{1, 30}}, {0.707106781187, 0.707106781187, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.3, 90}}, {0.176456090434, 0.176456090434, 0.733799385705, 0, 0.446802505497, 0.446802505497, 0, 0, 0, 0}},
        {AdmPolarState{30, 20, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.5, 45}}, {0.428058761691, 0.121573338546, 0.381566965307, 0, 0.385346788342, 0, 0.54362085687, 0.415884488379, 0.198536092175, 0}},
        {AdmPolarState{-100, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.8, 60}}, {0, 0.658359742913, 0, 0, 0.405413601608, 0.634194182047, 0, 0, 0, 0}},
        {AdmPolarState{0, 70, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.5, 45}}, {0.0153608238474, 0.0153608238474, 0, 0, 0.0113764333236, 0.0113764333236, 0.580129952806, 0.580129952806, 0.403836426927, 0.403836426927}},
        {AdmPolarState{150, -20, 0.5, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.6, 20}}, {0.0107625661082, 0.00188190548083, 0.00188190548083, 0, 0.852759912529, 0.522066735804, 5.80006264481e-05, 0, 0.0102622448169, 0.00431531594697}},
        {AdmPolarState{45, 0, 1, 1, {0, 0, 0}, std::nullopt, AdmDivergence{0.2, 180}}, {0.785109849861, 0, 0, 0, 0.331367754471, 0.523257044814, 0, 0, 0, 0}},
        {AdmPolarState{0, 0, 1, 1, {30, 10, 0}, std::nullopt, AdmDivergence{0.5, 45}}, {0.563677091442, 0.563677091442, 0.551477930218, 0, 0.162359228855, 0.162359228855, 0.060690256262, 0.060690256262, 0.0126631917376, 0.0126631917376}},
        {AdmPolarState{-60, 30, 0.7, 1, {20, 20, 0.3}, std::nullopt, AdmDivergence{0.7, 30}}, {0.000775579053631, 0.330002230207, 0.142197674889, 0, 0.00600604774134, 0.359468287923, 0.135897433718, 0.697762426382, 0.0351953643434, 0.484814392657}}};
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &seven},
                                        std::pair{five_one_four_target(), &five}}) {
        auto session = renderer(layout);
        for (const auto& [state, gains] : *table) {
            session->reset(7);
            const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state}));
            double power = 0;
            for (std::size_t c = 0; c < gains.size(); ++c) {
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR divergence gains");
                power += double(out.planes[c][0]) * out.planes[c][0];
            }
            close(power, 1, 1e-6, "divergence keeps unit power");
        }
    }
    // Full divergence of a centre source over 30 degrees moves it onto the
    // front pair; none leaves it on the centre.
    auto session = renderer(seven_one_four_target());
    const AdmPolarState centre{0, 0, 1, 1}, split{0, 0, 1, 1, {}, std::nullopt, {1, 30}};
    const auto alone = render(*session, point(0, 1, AdmPolarRamp{0, 0, centre, centre}));
    session->reset(7);
    const auto pair = render(*session, point(0, 1, AdmPolarRamp{0, 0, split, split}));
    close(alone.planes[2][0], 1, 1e-6, "undiverged centre");
    close(pair.planes[2][0], 0, 1e-6, "fully diverged centre");
    close(pair.planes[0][0], std::sqrt(.5), 1e-6, "fully diverged left");
    close(pair.planes[1][0], std::sqrt(.5), 1e-6, "fully diverged right");
}

void zone_exclusion_ear_reference() {
    // Python EAR 5bb17b4 GainCalc with zoneExclusion (polar and Cartesian zones,
    // one wrapping past 180 degrees, one excluding everything), and with channel
    // lock, divergence and zones together, in each target's channel order.
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> seven{
        {AdmPolarState{30, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, 10, 50}}}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{110, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, 90, 180}}}}, {0, 0, 0, 0, 0, 0.777334275634, 0, 0.629087771241, 0, 0, 0, 0}},
        {AdmPolarState{-135, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, -180, -90}}}}, {0, 0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 30, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{20, 90, -180, 180}}}}, {0.697775786568, 0.697775786568, 0.161919434775, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{60, 20, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{20, 90, -180, 180}}, AdmZone{AdmPolarZone{-10, 10, 20, 100}}}}, {0, 0, 0.786119424047, 0, 0, 0.616893164469, 0.0381978371962, 0, 0, 0, 0, 0}},
        {AdmPolarState{-30, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmCartesianZone{0, 1, 0, 1, -1, 1}}}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{10, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-90, 90, -180, 180}}}}, {0.452707246028, 0, 0.891659211467, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{120, 40, 0.5, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{20, 90, 90, 180}}}}, {0, 0, 0, 0, 0.146728643685, 0, 0.0668715624488, 0.00401077618279, 0.285597597717, 0.0785573067103, 0, 0.94140616881}},
        {AdmPolarState{0, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmCartesianZone{-1, -0.1, -1, 1, -1, 1}}}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{170, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, 160, -160}}}}, {0, 0, 0, 0, 0, 0, 0.819152044289, 0.573576436351, 0, 0, 0, 0}},
        {AdmPolarState{20, 0, 1, 1, {}, AdmChannelLock{0.5}, AdmDivergence{0.5, 30}, {AdmZone{AdmPolarZone{-10, 10, 20, 40}}}}, {0, 0, 0.912870929175, 0, 0.408248290464, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{-110, 15, 0.8, 1, {}, AdmChannelLock{}, AdmDivergence{0.4, 60}, {AdmZone{AdmPolarZone{20, 90, -180, 0}}}}, {0, 0.534522483825, 0, 0, 0, 0.654653670708, 0.138344598849, 0.516309071859, 0, 0, 0, 0}}};
    const std::vector<std::pair<AdmPolarState, std::vector<double>>> five{
        {AdmPolarState{30, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, 10, 50}}}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{110, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, 90, 180}}}}, {0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0}},
        {AdmPolarState{-135, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, -180, -90}}}}, {0, 0, 0, 0, 1.0, 0, 0, 0, 0, 0}},
        {AdmPolarState{0, 30, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{20, 90, -180, 180}}}}, {0.697775786568, 0.697775786568, 0.161919434775, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{60, 20, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{20, 90, -180, 180}}, AdmZone{AdmPolarZone{-10, 10, 20, 100}}}}, {0, 0, 0.863669453408, 0, 0.504058602991, 0, 0, 0, 0, 0}},
        {AdmPolarState{-30, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmCartesianZone{0, 1, 0, 1, -1, 1}}}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{10, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-90, 90, -180, 180}}}}, {0.452707246028, 0, 0.891659211467, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{120, 40, 0.5, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{20, 90, 90, 180}}}}, {0.0383657203147, 0, 0, 0, 0.218518363027, 0.0223511358539, 0.292781905358, 0.0791976808239, 0, 0.926436563666}},
        {AdmPolarState{0, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmCartesianZone{-1, -0.1, -1, 1, -1, 1}}}}, {0, 0, 1.0, 0, 0, 0, 0, 0, 0, 0}},
        {AdmPolarState{170, 0, 1, 1, {}, std::nullopt, {}, {AdmZone{AdmPolarZone{-10, 10, 160, -160}}}}, {0, 0, 0, 0, 0.750942422697, 0.66036768379, 0, 0, 0, 0}},
        {AdmPolarState{20, 0, 1, 1, {}, AdmChannelLock{0.5}, AdmDivergence{0.5, 30}, {AdmZone{AdmPolarZone{-10, 10, 20, 40}}}}, {0, 0, 0.948903126397, 0, 0.315567515303, 0, 0, 0, 0, 0}},
        {AdmPolarState{-110, 15, 0.8, 1, {}, AdmChannelLock{}, AdmDivergence{0.4, 60}, {AdmZone{AdmPolarZone{20, 90, -180, 0}}}}, {0, 0.497155932799, 0, 0, 0.352981374577, 0.792616002667, 0, 0, 0, 0}}};
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &seven},
                                        std::pair{five_one_four_target(), &five}}) {
        auto session = renderer(layout);
        for (const auto& [state, gains] : *table) {
            session->reset(7);
            const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state}));
            for (std::size_t c = 0; c < gains.size(); ++c)
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR zone exclusion gains");
        }
    }
    // Excluding the front left loudspeaker moves a source there onto the
    // centre, the nearest on the same layer and side.
    auto session = renderer(seven_one_four_target());
    const AdmPolarState left{30, 0, 1, 1, {}, std::nullopt, {}, {AdmPolarZone{-10, 10, 20, 40}}};
    const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, left, left}));
    close(out.planes[0][0], 0, 1e-6, "excluded front left");
    close(out.planes[2][0], 1, 1e-6, "power moved to the centre");
}

void screen_ear_reference() {
    // Python EAR 5bb17b4 GainCalc and DirectSpeakersPanner with a reproduction
    // screen in the layout, in each target's channel order: screenRef scaling
    // between polar and Cartesian reference and reproduction screens (including
    // positions off screen and behind), screenEdgeLock, both with channel lock,
    // and no reproduction screen, which changes nothing.
    struct ScreenCase {
        AdmPolarState state;
        std::optional<AdmScreen> screen;
        std::vector<double> gains;
    };
    const auto on_screen = [](double azimuth, double elevation, double distance, AdmExtent extent,
                              std::optional<AdmScreen> reference, AdmScreenEdgeLock lock = {},
                              std::optional<AdmChannelLock> channel = std::nullopt) {
        AdmPolarState state{azimuth, elevation, distance, 1, extent, channel};
        state.screen_ref = std::move(reference);
        state.screen_edge_lock = lock;
        return state;
    };
    const auto edge_speaker = [](double azimuth, double elevation, std::optional<double> min,
                                 std::optional<double> max, AdmScreenEdgeLock lock) {
        AdmDirectSpeaker speaker;
        speaker.position = {azimuth, elevation, 1};
        speaker.azimuth_min = min;
        speaker.azimuth_max = max;
        speaker.screen_edge_lock = lock;
        return speaker;
    };
    const std::vector<ScreenCase> seven{
        {on_screen(20, 5, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{}}, {0.807574048457, 0, 0.526694158378, 0, 0, 0, 0, 0, 0.265362807848, 0, 0, 0}},
        {on_screen(20, 5, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0.925689679152, 0, 0, 0, 0.026390313097, 0, 0, 0, 0.37736211957, 0, 0, 0}},
        {on_screen(-10, -8, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.730516285861, 0.682895274615, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(60, 20, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0, 0, 0, 0.354548586915, 0, 0, 0, 0.80346568773, 0, 0.478265813285, 0}},
        {on_screen(150, 0, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0, 0, 0, 0, 0, 0.950087510202, 0.311983529948, 0, 0, 0, 0}},
        {on_screen(-120, 40, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}), AdmScreen{AdmPolarScreen{}}, {0, 0, 0, 0, 0, 0, 0, 0, 0.038479122666, 0.176008156784, 0.038479122666, 0.98288343306}},
        {on_screen(5, 2, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.896316869363, 0.311599801818, 0, 0, 0, 0, 0, 0, 0.315470494978, 0, 0}},
        {on_screen(-25, -15, 0.7, {0, 0, 0}, AdmScreen{AdmCartesianScreen{1.78, 0, 1, 0, 0.6}}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {1.353599e-05, 0.765138856901, 1.353599e-05, 0, 1.353599e-05, 0.643864380187, 1.353599e-05, 1.353599e-05, 0, 0.001090261268, 0, 0}},
        {on_screen(30, 10, 1, {20, 10, 0}, AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}), AdmScreen{AdmPolarScreen{1.6, 0, -5, 0.6, 100}}, {0.738189179949, 0, 0, 0, 0.674030547799, 0, 0, 0, 0.02756002976, 0, 0, 0}},
        {on_screen(0, 0, 1, {0, 0, 0}, AdmScreen{AdmCartesianScreen{1.5, -0.3, 0.9, 0.1, 1.2}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.857890789333, 0.513832067487, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(10, 3, 1, {0, 0, 0}, std::nullopt), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0.347574304419, 0, 0.92683478118, 0, 0, 0, 0, 0, 0.142018982191, 0, 0, 0}},
        {on_screen(10, 3, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}), std::nullopt, {0.347574304419, 0, 0.92683478118, 0, 0, 0, 0, 0, 0.142018982191, 0, 0, 0}},
        {on_screen(80, 70, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.6, 0, -5, 0.6, 100}}), AdmScreen{AdmCartesianScreen{1.5, -0.3, 0.9, 0.1, 1.2}}, {0, 0, 0, 0, 0, 0, 0, 0, 0.671216426639, 0.296248402044, 0.611508198786, 0.296248402044}},
        {on_screen(-170, -30, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}), AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}, {0, 0, 0, 0, 0, 0, 0.528242838308, 0.849093342204, 0, 0, 0, 0}},
        {on_screen(10, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {0.99935268401, 0, 0.035975171464, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(10, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {0, 0.99935268401, 0.035975171464, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(10, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{}}, {0, 0, 0.702951777182, 0, 0, 0, 0, 0, 0.69511402934, 0.150583150358, 0, 0}},
        {on_screen(-40, 20, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::bottom}), AdmScreen{AdmPolarScreen{}}, {0, 0.975257290038, 0, 0, 0, 0.2210728799, 0, 0, 0, 0, 0, 0}},
        {on_screen(100, 10, 0.5, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{}}, {0.496029113099, 0, 0.274569203103, 0, 0.165018055185, 0, 0, 0, 0.798608988883, 0.108293891533, 0.040636497515, 0.013442623643}},
        {on_screen(0, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::bottom}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.877201048897, 0, 0, 0, 0.480123233987, 0, 0, 0, 0, 0, 0}},
        {on_screen(0, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::top}), AdmScreen{AdmCartesianScreen{1.5, -0.3, 0.9, 0.1, 1.2}}, {0, 0, 0, 0, 0.234251588324, 0, 0, 0, 0.970330485424, 0, 0.059874388728, 0}},
        {on_screen(20, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), std::nullopt, {0.891659211467, 0, 0.452707246028, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(-30, 10, 1, {30, 0, 0}, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.720143409431, 0.018167167851, 0, 0, 0.450303815045, 0, 0, 0, 0.527531561976, 0, 0.000590880852}},
        {on_screen(40, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{1.6, 0, -5, 0.6, 100}}, {0, 0, 0, 0, 0.077496027738, 0, 0, 0, 0.991550620879, 0, 0.104027553656, 0}},
        {on_screen(15, 5, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}, {AdmScreenEdge::left, AdmScreenEdge::none}, AdmChannelLock{}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(-5, -3, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}, {AdmScreenEdge::none, AdmScreenEdge::top}, AdmChannelLock{0.6}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0, 0, 0}},
        {on_screen(50, 0, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {AdmScreenEdge::none, AdmScreenEdge::none}, AdmChannelLock{}), AdmScreen{AdmPolarScreen{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}};
    const std::vector<ScreenCase> five{
        {on_screen(20, 5, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{}}, {0.807574048457, 0, 0.526694158378, 0, 0, 0, 0.265362807848, 0, 0, 0}},
        {on_screen(20, 5, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0.930613604837, 0, 0, 0, 0.017167059816, 0, 0.365538152905, 0, 0.006743094345, 0}},
        {on_screen(-10, -8, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.730516285861, 0.682895274615, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(60, 20, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0.266379424088, 0, 0, 0, 0.22553177858, 0, 0.715200666989, 0, 0.605529045721, 0}},
        {on_screen(150, 0, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0, 0, 0, 0.823405019742, 0.567454115734, 0, 0, 0, 0}},
        {on_screen(-120, 40, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}), AdmScreen{AdmPolarScreen{}}, {0, 0, 0, 0, 0, 0, 0.038479122666, 0.176008156784, 0.038479122666, 0.98288343306}},
        {on_screen(5, 2, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.896316869363, 0.311599801818, 0, 0, 0, 0, 0.315470494978, 0, 0}},
        {on_screen(-25, -15, 0.7, {0, 0, 0}, AdmScreen{AdmCartesianScreen{1.78, 0, 1, 0, 0.6}}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.868057421555, 0, 0, 0, 0.496463346494, 0, 0.000590666871, 0, 0.000331035943}},
        {on_screen(30, 10, 1, {20, 10, 0}, AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}), AdmScreen{AdmPolarScreen{1.6, 0, -5, 0.6, 100}}, {0.85939486826, 0, 0, 0, 0.511017445325, 0, 0.01509341712, 0, 0.008591841578, 0}},
        {on_screen(0, 0, 1, {0, 0, 0}, AdmScreen{AdmCartesianScreen{1.5, -0.3, 0.9, 0.1, 1.2}}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.857890789333, 0.513832067487, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(10, 3, 1, {0, 0, 0}, std::nullopt), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0.347574304419, 0, 0.92683478118, 0, 0, 0, 0.142018982191, 0, 0, 0}},
        {on_screen(10, 3, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}), std::nullopt, {0.347574304419, 0, 0.92683478118, 0, 0, 0, 0.142018982191, 0, 0, 0}},
        {on_screen(80, 70, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.6, 0, -5, 0.6, 100}}), AdmScreen{AdmCartesianScreen{1.5, -0.3, 0.9, 0.1, 1.2}}, {0, 0, 0, 0, 0, 0, 0.671216426639, 0.296248402044, 0.611508198786, 0.296248402044}},
        {on_screen(-170, -30, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}), AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}, {0, 0, 0, 0, 0.64483973969, 0.764317807013, 0, 0, 0, 0}},
        {on_screen(10, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {0.99935268401, 0, 0.035975171464, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(10, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {0, 0.99935268401, 0.035975171464, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(10, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{}}, {0, 0, 0.702951777182, 0, 0, 0, 0.69511402934, 0.150583150358, 0, 0}},
        {on_screen(-40, 20, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::bottom}), AdmScreen{AdmPolarScreen{}}, {0, 0.983351066473, 0, 0, 0, 0.181715932341, 0, 0, 0, 0}},
        {on_screen(100, 10, 0.5, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{}}, {0.589739681688, 0, 0.270094093164, 0, 0.09463887317, 0, 0.741627589387, 0.106528846274, 0.093621761758, 0.013223526898}},
        {on_screen(0, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::bottom}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.927050648597, 0, 0, 0, 0.374936121141, 0, 0, 0, 0}},
        {on_screen(0, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::top}), AdmScreen{AdmCartesianScreen{1.5, -0.3, 0.9, 0.1, 1.2}}, {0.309368889066, 0, 0, 0, 0.082232929904, 0, 0.91558682659, 0, 0.243370907654, 0}},
        {on_screen(20, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), std::nullopt, {0.891659211467, 0, 0.452707246028, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(-30, 10, 1, {30, 0, 0}, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.882828105485, 0.017010194611, 0, 0, 0.262399087153, 0, 0.376815734385, 0, 0.097374590248}},
        {on_screen(40, 0, 1, {0, 0, 0}, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{1.6, 0, -5, 0.6, 100}}, {0.105610807978, 0, 0, 0, 0.018525533121, 0, 0.979282938429, 0, 0.171779184896, 0}},
        {on_screen(15, 5, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}, {AdmScreenEdge::left, AdmScreenEdge::none}, AdmChannelLock{}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {on_screen(-5, -3, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{}}, {AdmScreenEdge::none, AdmScreenEdge::top}, AdmChannelLock{0.6}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0, 0, 0, 0, 0, 0, 1.0, 0, 0}},
        {on_screen(50, 0, 1, {0, 0, 0}, AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {AdmScreenEdge::none, AdmScreenEdge::none}, AdmChannelLock{}), AdmScreen{AdmPolarScreen{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}};
    const std::vector<std::tuple<AdmDirectSpeaker, std::optional<AdmScreen>, std::vector<double>>> seven_ds{
        {edge_speaker(20, 0, std::nullopt, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {0.99935268401, 0, 0.035975171464, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(20, 0, std::nullopt, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.939070801588, 0, 0, 0, 0.343723769333, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(-20, 10, std::nullopt, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{}}, {0, 0.198813973364, 0.477297812658, 0, 0, 0, 0, 0, 0, 0.855955490681, 0, 0}},
        {edge_speaker(0, 0, -40, 40, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(25, 0, std::nullopt, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), std::nullopt, {0.97939011661, 0, 0.201977720275, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(110, 0, std::nullopt, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::bottom}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.877201048897, 0, 0, 0, 0.480123233987, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(0, 0, std::nullopt, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}, {0.999998994689, 0, 0, 0, 0.001417963686, 0, 0, 0, 0, 0, 0, 0}}};
    const std::vector<std::tuple<AdmDirectSpeaker, std::optional<AdmScreen>, std::vector<double>>> five_ds{
        {edge_speaker(20, 0, std::nullopt, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {0.99935268401, 0, 0.035975171464, 0, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(20, 0, std::nullopt, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{1.78, 0, 0, 1, 90}}, {0, 0.961559262097, 0, 0, 0, 0.274597497214, 0, 0, 0, 0}},
        {edge_speaker(-20, 10, std::nullopt, std::nullopt, {AdmScreenEdge::none, AdmScreenEdge::top}), AdmScreen{AdmPolarScreen{}}, {0, 0.198813973364, 0.477297812658, 0, 0, 0, 0, 0.855955490681, 0, 0}},
        {edge_speaker(0, 0, -40, 40, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{}}, {1.0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(25, 0, std::nullopt, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), std::nullopt, {0.97939011661, 0, 0.201977720275, 0, 0, 0, 0, 0, 0, 0}},
        {edge_speaker(110, 0, std::nullopt, std::nullopt, {AdmScreenEdge::right, AdmScreenEdge::bottom}), AdmScreen{AdmPolarScreen{2.0, -15, 10, 1, 70}}, {0, 0.927050648597, 0, 0, 0, 0.374936121141, 0, 0, 0, 0}},
        {edge_speaker(0, 0, std::nullopt, std::nullopt, {AdmScreenEdge::left, AdmScreenEdge::none}), AdmScreen{AdmPolarScreen{1.33, 10, 5, 1, 40}}, {0.999999223339, 0, 0, 0, 0.001246322867, 0, 0, 0, 0, 0}}};
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &seven},
                                        std::pair{five_one_four_target(), &five}}) {
        for (const auto& [state, screen, gains] : *table) {
            auto session = renderer(layout, screen);
            const auto out = render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state}));
            for (std::size_t c = 0; c < gains.size(); ++c)
                close(out.planes[c][0], gains[c], 1e-6, "Python EAR screen gains");
        }
    }
    for (const auto& [layout, table] : {std::pair{seven_one_four_target(), &seven_ds},
                                        std::pair{five_one_four_target(), &five_ds}}) {
        for (const auto& [speaker, screen, gains] : *table) {
            auto session = renderer(layout, screen);
            check_direct_pcm(*session, speaker, gains, "Python EAR DirectSpeakers screen edge lock");
        }
    }
    // A wider reproduction screen moves a source on the reference screen's
    // left edge (29 degrees) to its own (45 degrees): from the front left
    // loudspeaker towards the side.
    const AdmPolarState edge = on_screen(29, 0, 1, {}, AdmPolarScreen{});
    auto plain = renderer(seven_one_four_target(), AdmPolarScreen{});
    auto wide = renderer(seven_one_four_target(), AdmPolarScreen{1.78, 0, 0, 1, 90});
    const auto near_front = render(*plain, point(0, 1, AdmPolarRamp{0, 0, edge, edge}));
    const auto widened = render(*wide, point(0, 1, AdmPolarRamp{0, 0, edge, edge}));
    check(near_front.planes[4][0] < 1e-6f && widened.planes[4][0] > .3f && widened.planes[0][0] < near_front.planes[0][0],
          "screen scaling moves the source with the screen edge");
    // Screens whose edges are undefined: behind the listener, over a pole.
    check(EarRenderer::create(seven_one_four_target(), 48000, 7, {AdmPolarScreen{1.78, 180, 0, 1, 58}}).error ==
              RenderError::invalid_screen,
          "screen behind the listener");
    for (double side : {1.0, -1.0}) {
        const auto layout = seven_one_four_target();
        const AdmPolarScreen crossing{1.78, 0, side * 85, 1, 58};
        check(!is_valid(crossing), "screen crossing a pole has undefined edges");
        check(EarRenderer::create(layout, 48000, 7, {crossing}).error == RenderError::invalid_screen,
              "reproduction screen crossing a pole");
        auto invalid = on_screen(0, 0, 1, {}, crossing);
        check(!SceneFrame::create(point(0, 1, AdmPolarRamp{0, 0, invalid, invalid})),
              "reference screen crossing a pole");

        // Narrow enough to stay short of the pole. Its outer vertical edge maps to
        // the corresponding vertical edge of the default screen.
        const AdmPolarScreen near_pole{1.78, 0, side * 85, 1, 16};
        const auto half_height_angle = [](const AdmPolarScreen& screen) {
            constexpr double rad = std::numbers::pi / 180.0;
            return std::atan(std::tan(screen.width_azimuth * rad / 2) / screen.aspect_ratio) / rad;
        };
        const auto input = on_screen(0, near_pole.elevation + side * half_height_angle(near_pole), 1, {}, near_pole);
        const auto expected = on_screen(0, side * half_height_angle(AdmPolarScreen{}), 1, {}, std::nullopt);
        auto session = renderer(layout);
        const auto mapped = render(*session, point(0, 1, AdmPolarRamp{0, 0, input, input}));
        session->reset(7);
        const auto direct = render(*session, point(0, 1, AdmPolarRamp{0, 0, expected, expected}));
        for (std::size_t c = 0; c < direct.planes.size(); ++c)
            close(mapped.planes[c][0], direct.planes[c][0], 1e-6, "near-pole screen maps its vertical edge");
    }
    check(!is_valid(AdmPolarScreen{1.78, 0, 0, 0, 58}) && !is_valid(AdmCartesianScreen{1.78, 0, 1, 0, 0}) &&
              !is_valid(AdmPolarScreen{0, 0, 0, 1, 58}) && is_valid(AdmCartesianScreen{1.78, 0, 0, 0, 1}),
          "screen ranges");
    auto bad = edge;
    bad.screen_ref = AdmPolarScreen{1.78, 180, 0, 1, 58};
    check(!SceneFrame::create(point(0, 1, AdmPolarRamp{0, 0, bad, bad})), "reference screen behind the listener");
    bad = edge;
    bad.screen_edge_lock.horizontal = AdmScreenEdge::top;
    check(!SceneFrame::create(point(0, 1, AdmPolarRamp{0, 0, bad, bad})), "vertical edge as a horizontal lock");
}

std::unique_ptr<EarRenderer> decorrelating(const SpeakerLayout& layout) {
    EarRendererOptions options;
    options.decorrelate = true;
    auto setup = EarRenderer::create(layout, 48000, 7, options);
    check(setup.error == RenderError::none && setup.renderer != nullptr, "decorrelating renderer setup");
    return std::move(setup.renderer);
}

// A pseudo-random source that Python computes alike.
float diffuse_source(std::int64_t n) { return float(((n * 7919 + 13) % 1009) / 1009.0 - 0.5); }

struct DiffuseBlock {
    std::int64_t begin, end;
    AdmPolarState state;
};

// The frame [start, start + count) of a mono object made of ADM blocks: a block
// starting where its predecessor ends interpolates from it over its length.
SceneFrameData diffuse_frame(const std::vector<DiffuseBlock>& blocks, std::int64_t start, std::uint32_t count) {
    std::vector<float> samples(count);
    for (std::uint32_t i = 0; i < count; ++i)
        samples[i] = start + i < blocks.back().end ? diffuse_source(start + i) : 0.0f;
    std::vector<ObjectMotion> motions;
    for (std::size_t b = 0; b < blocks.size(); ++b) {
        const bool joined = b && blocks[b].begin == blocks[b - 1].end;
        motions.push_back(AdmPolarRamp{blocks[b].begin, joined ? blocks[b].end : blocks[b].begin,
                                       joined ? blocks[b - 1].state : blocks[b].state, blocks[b].state});
    }
    std::size_t active = 0;
    while (active + 1 < blocks.size() && blocks[active + 1].begin <= start) ++active;
    MonoObject object{voice, motions[active], {}};
    for (std::size_t b = active + 1; b < blocks.size(); ++b)
        if (blocks[b].begin < start + count) object.updates.push_back(motions[b]);
    return {{7, 48000, start, count, {}}, {{voice, std::move(samples)}}, {{singer, std::move(object)}}, {}};
}

// Renders the blocks in frames of the given sizes (cycled) until their end,
// then the tail; returns the output planes.
std::vector<std::vector<float>> render_diffuse(EarRenderer& session, const std::vector<DiffuseBlock>& blocks,
                                               std::vector<std::uint32_t> sizes) {
    std::vector<std::vector<float>> planes;
    std::int64_t at = 0;
    for (std::size_t k = 0; at < blocks.back().end; ++k) {
        const auto count = std::min<std::int64_t>(sizes[k % sizes.size()], blocks.back().end - at);
        const auto out = render(session, diffuse_frame(blocks, at, std::uint32_t(count)));
        planes.resize(out.planes.size());
        for (std::size_t c = 0; c < out.planes.size(); ++c)
            planes[c].insert(planes[c].end(), out.planes[c].begin(), out.planes[c].end());
        at += count;
    }
    auto tail = session.flush();
    check(tail.error == RenderError::none && tail.audio && tail.audio->info.start_sample == at &&
              tail.audio->info.sample_count == session.tail_samples(),
          "tail after the last frame");
    for (std::size_t c = 0; c < planes.size(); ++c)
        planes[c].insert(planes[c].end(), tail.audio->planes[c].begin(), tail.audio->planes[c].end());
    return planes;
}

void diffuse_ear_reference() {
    // Python EAR 5bb17b4 Renderer output for diffuse_source through ADM
    // objects on 5.1 and 7.1.4: a half-diffuse point, a fully diffuse extended
    // source, blocks interpolating from direct to diffuse and back, and a
    // direct source. EAR aligns its output with the input, cut at the input's
    // end; this renderer delays everything by 255 samples and ends with the
    // 511-sample tail, so its sample i + 255 is EAR's sample i.
    const auto diffuse_state = [](double azimuth, double elevation, AdmExtent extent, double diffuse) {
        AdmPolarState state{azimuth, elevation, 1, 1, extent};
        state.diffuse = diffuse;
        return state;
    };
    struct Case {
        SpeakerLayout layout;
        std::vector<DiffuseBlock> blocks;
        std::vector<double> energy; // Over EAR's whole output.
        std::vector<std::pair<std::int64_t, std::vector<double>>> samples;
    };
    const std::vector<Case> cases{
        {make_layout(LayoutPreset::surround_5_1),
         {{0, 4096, diffuse_state(30, 0, {0, 0, 0}, 0.5)}},
         {336.3850614752, 0, 0, 0, 0, 0},
         {{0, {-0.6639570842, 0, 0, 0, 0, 0}},
          {1, {0.1176210428, 0, 0, 0, 0, 0}},
          {100, {0.2048583011, 0, 0, 0, 0, 0}},
          {254, {0.1821505788, 0, 0, 0, 0, 0}},
          {255, {-0.3591012969, 0, 0, 0, 0, 0}},
          {256, {-0.2989793448, 0, 0, 0, 0, 0}},
          {300, {0.1236260131, 0, 0, 0, 0, 0}},
          {511, {0.102948978, 0, 0, 0, 0, 0}},
          {512, {-0.0840042593, 0, 0, 0, 0, 0}},
          {1023, {0.304928494, 0, 0, 0, 0, 0}},
          {1024, {0.2000426462, 0, 0, 0, 0, 0}},
          {1279, {-0.3795554075, 0, 0, 0, 0, 0}},
          {1280, {0.336602966, 0, 0, 0, 0, 0}},
          {2000, {0.1798094475, 0, 0, 0, 0, 0}},
          {3071, {-0.3476982657, 0, 0, 0, 0, 0}},
          {3072, {-0.2534622973, 0, 0, 0, 0, 0}},
          {3327, {0.1236260131, 0, 0, 0, 0, 0}},
          {3328, {-0.0583067478, 0, 0, 0, 0, 0}},
          {3840, {0.2162229492, 0, 0, 0, 0, 0}},
          {4095, {-0.2250380855, 0, 0, 0, 0, 0}},
          {4096, {0.1156122069, 0, 0, 0, 0, 0}},
          {4200, {0.0286338334, 0, 0, 0, 0, 0}},
          {4350, {-0.0078706477, 0, 0, 0, 0, 0}},
          {4351, {0.0141237445, 0, 0, 0, 0, 0}}}},
        {seven_one_four_target(),
         {{0, 4096, diffuse_state(-110, 30, {20, 0, 0}, 1.0)}},
         {0, 0, 0, 0, 0, 26.5322930986, 0, 0.0044460383, 0.0002549348, 43.0048644598, 0.0002908863, 118.2288919379},
         {{0, {0, 0, 0, 0, 0, -0.0164707815, 0, -0.0004333431, -0.000355884, 0.0448910909, -0.0001659706, -0.1043486031}},
          {1, {0, 0, 0, 0, 0, 0.068229824, 0, 0.000870567, -9.8869e-06, 0.0284328614, -0.0001495253, -0.0386724828}},
          {100, {0, 0, 0, 0, 0, 0.0112370155, 0, 0.0005582365, 0.0001550572, 0.0446181422, 6.50028e-05, 0.0005714965}},
          {254, {0, 0, 0, 0, 0, -0.1796458468, 0, -0.0013509658, -0.0002136821, -0.1079791251, -0.0001232831, 0.124744531}},
          {255, {0, 0, 0, 0, 0, -0.026079031, 0, -0.0013679017, -0.0001620686, 0.0245286202, 0.000178545, -0.0846611988}},
          {256, {0, 0, 0, 0, 0, 0.0138494732, 0, -0.0007286594, -0.0003462321, 0.0557415937, -0.000516151, -0.0654080927}},
          {300, {0, 0, 0, 0, 0, -0.1306867875, 0, -0.0003399796, -0.0002260808, -0.0590071366, 6.79405e-05, 0.1607699457}},
          {511, {0, 0, 0, 0, 0, -0.1295750561, 0, -0.0002177514, -0.0002305308, -0.0312343274, 5.01145e-05, 0.142526348}},
          {512, {0, 0, 0, 0, 0, -0.0316739028, 0, -0.0013536951, 4.53976e-05, -0.0738723065, 7.6221e-05, -0.2534774082}},
          {1023, {0, 0, 0, 0, 0, 0.1325358124, 0, 0.0005692946, -3.54477e-05, 0.0610218486, -0.0001324532, -0.0521424115}},
          {1024, {0, 0, 0, 0, 0, -0.0141026678, 0, 0.0005822588, 0.0004206975, -0.1013097667, 0.0003830503, -0.0476203475}},
          {1279, {0, 0, 0, 0, 0, 0.0996391451, 0, -0.0008266548, 7.03754e-05, 0.1311463563, -0.0002120007, 0.4264370245}},
          {1280, {0, 0, 0, 0, 0, 0.1605394495, 0, 0.0007185089, -0.0002967276, 0.0859941579, -0.0001645624, -0.0836470435}},
          {2000, {0, 0, 0, 0, 0, -0.034531356, 0, 0.0007755435, 0.0003495761, -0.0940412831, 0.0003780485, -0.0610559525}},
          {3071, {0, 0, 0, 0, 0, -0.036755661, 0, -0.0011211472, -0.0001756441, 0.0475856959, 0.0001606595, -0.1702706901}},
          {3072, {0, 0, 0, 0, 0, -0.0054277373, 0, -0.0005777739, -0.0003729533, 0.0489426585, -0.0004795687, -0.1067449573}},
          {3327, {0, 0, 0, 0, 0, -0.1306867875, 0, -0.0003399796, -0.0002260808, -0.0590071366, 6.79405e-05, 0.1607699457}},
          {3328, {0, 0, 0, 0, 0, -0.0675341254, 0, -0.0015131712, 2.97995e-05, -0.0352287884, 0.0001185247, -0.2049992153}},
          {3840, {0, 0, 0, 0, 0, -0.0153998858, 0, 0.001122478, 0.0004086555, -0.1281130222, 0.0005627152, 0.0241706867}},
          {4095, {0, 0, 0, 0, 0, 0.073848861, 0, -0.0001751291, 0.0001505484, 0.0857154812, 3.08815e-05, 0.3101739375}},
          {4096, {0, 0, 0, 0, 0, 0.0921848273, 0, 0.000187349, 2.16203e-05, 0.0727661295, 9.40172e-05, 0.0019101469}},
          {4200, {0, 0, 0, 0, 0, 0.0486252348, 0, -4.46898e-05, -0.0001764885, 0.0168560009, -5.68557e-05, 0.1310425221}},
          {4350, {0, 0, 0, 0, 0, 0.0056804904, 0, -0.0001118545, -2.92578e-05, -0.0029054833, -1.12039e-05, -0.0144713947}},
          {4351, {0, 0, 0, 0, 0, 0.0089196225, 0, 1.8119e-05, -8.1783e-06, -0.0063564903, 1.249e-07, -0.0266753017}}}},
        {make_layout(LayoutPreset::surround_5_1),
         {{0, 1024, diffuse_state(0, 0, {0, 0, 0}, 0)}, {1024, 3072, diffuse_state(0, 0, {0, 0, 0}, 1.0)}, {3072, 4096, diffuse_state(-30, 0, {0, 0, 0}, 0.25)}},
         {0, 29.3528289785, 184.2059655395, 0, 0, 0},
         {{0, {0, 0, -0.4871159564, 0, 0, 0}},
          {1, {0, 0, 0.3612487611, 0, 0, 0}},
          {100, {0, 0, 0.3493557978, 0, 0, 0}},
          {254, {0, 0, -0.0024777007, 0, 0, 0}},
          {255, {0, 0, -0.1541129832, 0, 0, 0}},
          {256, {0, 0, -0.3057482656, 0, 0, 0}},
          {300, {0, 0, 0.0222993062, 0, 0, 0}},
          {511, {0, 0, 0.0272547076, 0, 0, 0}},
          {512, {0, 0, -0.1243805748, 0, 0, 0}},
          {1023, {0, 0, 0.3595666429, 0, 0, 0}},
          {1024, {0, 0, 0.232535224, 0, 0, 0}},
          {1279, {0, 0, -0.404773512, 0, 0, 0}},
          {1280, {0, 0, 0.3102069917, 0, 0, 0}},
          {2000, {0, 0, 0.0184038326, 0, 0, 0}},
          {3071, {0, 0.0091938353, -0.4230253102, 0, 0, 0}},
          {3072, {0, -0.0116102598, 0.0505431929, 0, 0, 0}},
          {3327, {0, 0.0119366896, 0.0675553327, 0, 0, 0}},
          {3328, {0, -0.0227439782, -0.2451768765, 0, 0, 0}},
          {3840, {0, 0.2541674764, -0.0335561297, 0, 0, 0}},
          {4095, {0, -0.3544469822, 0.0307143399, 0, 0, 0}},
          {4096, {0, -0.0521023648, -0.0178148166, 0, 0, 0}},
          {4200, {0, 0.0637977624, 0.0123086583, 0, 0, 0}},
          {4350, {0, -0.0148193516, -1.42877e-05, 0, 0, 0}},
          {4351, {0, 0.003190883, 1.1374e-05, 0, 0, 0}}}},
        {seven_one_four_target(),
         {{0, 4096, diffuse_state(45, 10, {0, 0, 0}, 0)}},
         {187.797588279, 0, 0, 0, 64.2136926657, 0, 0, 0, 89.4116235197, 0, 0, 0},
         {{0, {-0.3612692812, 0, 0, 0, -0.2112515247, 0, 0, 0, -0.2492774653, 0, 0, 0}},
          {1, {0.2679199451, 0, 0, 0, 0.1566656781, 0, 0, 0, 0.1848659941, 0, 0, 0}},
          {100, {0.2590995354, 0, 0, 0, 0.1515079603, 0, 0, 0, 0.1787798709, 0, 0, 0}},
          {254, {-0.0018375854, 0, 0, 0, -0.0010745245, 0, 0, 0, -0.0012679423, 0, 0, 0}},
          {255, {-0.1142978092, 0, 0, 0, -0.0668354264, 0, 0, 0, -0.078866014, 0, 0, 0}},
          {256, {-0.2267580331, 0, 0, 0, -0.1325963283, 0, 0, 0, -0.1564640856, 0, 0, 0}},
          {300, {0.0165382682, 0, 0, 0, 0.0096707209, 0, 0, 0, 0.0114114811, 0, 0, 0}},
          {511, {0.0202134389, 0, 0, 0, 0.0118197699, 0, 0, 0, 0.0139473658, 0, 0, 0}},
          {512, {-0.0922467849, 0, 0, 0, -0.053941132, 0, 0, 0, -0.0636507058, 0, 0, 0}},
          {1023, {0.2892359352, 0, 0, 0, 0.1691301627, 0, 0, 0, 0.1995741253, 0, 0, 0}},
          {1024, {0.1767757114, 0, 0, 0, 0.1033692608, 0, 0, 0, 0.1219760537, 0, 0, 0}},
          {1279, {-0.3179022668, 0, 0, 0, -0.1858927456, 0, 0, 0, -0.2193540259, 0, 0, 0}},
          {1280, {0.3112869595, 0, 0, 0, 0.1820244572, 0, 0, 0, 0.2147894335, 0, 0, 0}},
          {2000, {0.1797158479, 0, 0, 0, 0.1050885001, 0, 0, 0, 0.1240047615, 0, 0, 0}},
          {3071, {-0.1179729799, 0, 0, 0, -0.0689844755, 0, 0, 0, -0.0814018986, 0, 0, 0}},
          {3072, {-0.2304332038, 0, 0, 0, -0.1347453774, 0, 0, 0, -0.1589999702, 0, 0, 0}},
          {3327, {0.0165382682, 0, 0, 0, 0.0096707209, 0, 0, 0, 0.0114114811, 0, 0, 0}},
          {3328, {-0.0959219556, 0, 0, 0, -0.056090181, 0, 0, 0, -0.0661865905, 0, 0, 0}},
          {3840, {0.1731005406, 0, 0, 0, 0.1012202118, 0, 0, 0, 0.119440169, 0, 0, 0}},
          {4095, {-0.3215774375, 0, 0, 0, -0.1880417947, 0, 0, 0, -0.2218899106, 0, 0, 0}},
          {4096, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
          {4200, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
          {4350, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
          {4351, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}}}
    };
    for (const auto& c : cases) {
        auto session = decorrelating(c.layout);
        check(session->delay_samples() == 255 && session->tail_samples() == 511, "BS.2127 decorrelator delay and tail");
        const auto planes = render_diffuse(*session, c.blocks, {1000, 1, 511, 2048});
        for (const auto& [index, values] : c.samples)
            for (std::size_t ch = 0; ch < values.size(); ++ch)
                close(planes[ch][std::size_t(index + 255)], values[ch], 1e-5, "Python EAR diffuse samples");
        for (std::size_t ch = 0; ch < planes.size(); ++ch) {
            double energy = 0;
            for (std::size_t i = 255; i < planes[ch].size(); ++i) energy += double(planes[ch][i]) * planes[ch][i];
            close(energy, c.energy[ch], 1e-5 * std::max(1.0, c.energy[ch]), "Python EAR diffuse energy");
        }
        // Any frame split renders alike, and reset restarts the history.
        session->reset(7);
        check(render_diffuse(*session, c.blocks, {4096}) == planes, "diffuse output independent of framing");
    }
}

void diffuse_lifecycle() {
    const auto five = make_layout(LayoutPreset::surround_5_1);
    AdmPolarState centre{0, 0, 1, 1};
    auto spread = centre;
    spread.diffuse = 0.5;
    // Without decorrelation a diffuse object is refused; with it, sound without
    // diffuse is exactly the plain output delayed by 255 samples.
    auto plain = renderer(five);
    rejects(*plain, point(0, 4, AdmPolarRamp{0, 0, spread, spread}), RenderError::diffuse_without_decorrelation);
    const std::vector<DiffuseBlock> direct{{0, 600, centre}};
    const auto reference = render(*plain, diffuse_frame(direct, 0, 600));
    auto session = decorrelating(five);
    const auto delayed = render_diffuse(*session, direct, {600});
    for (std::size_t ch = 0; ch < delayed.size(); ++ch)
        for (std::size_t i = 0; i < delayed[ch].size(); ++i)
            check(delayed[ch][i] == (i >= 255 && i < 855 ? reference.planes[ch][i - 255] : 0.0f),
                  "direct sound delayed by 255 samples");
    // The tail belongs to the last input: none before a frame, one after.
    check(session->flush().error == RenderError::drained, "flush after flush");
    session->reset(7);
    auto none = session->flush();
    check(none.error == RenderError::none && !none.audio, "no tail without input");
    // A fully diffuse impulse spreads over the filter's 512 samples at unit energy.
    session->reset(7);
    auto full = centre;
    full.diffuse = 1;
    const auto diffuse_impulse = point(0, 1, AdmPolarRamp{0, 0, full, full});
    auto head = render(*session, diffuse_impulse);
    auto rest = session->flush();
    check(rest.audio.has_value(), "impulse tail");
    double energy = double(head.planes[2][0]) * head.planes[2][0];
    std::size_t last = 0;
    for (std::size_t i = 0; i < rest.audio->planes[2].size(); ++i) {
        energy += double(rest.audio->planes[2][i]) * rest.audio->planes[2][i];
        if (rest.audio->planes[2][i] != 0.0f) last = i + 1;
    }
    close(energy, 1, 1e-5, "all-pass filter keeps the energy");
    check(last == 511, "impulse response ends with the tail");
    // Targets without BS.2051 loudspeaker names have no decorrelation filters.
    EarRendererOptions options;
    options.decorrelate = true;
    SpeakerLayout custom{{SpeakerRole::custom, PolarPosition{20, 0, 1}, 1}, {SpeakerRole::custom, PolarPosition{-20, 0, 1}, 2}};
    check(EarRenderer::create(custom, 48000, 7, options).error == RenderError::unsupported_object_layout,
          "decorrelation needs a named target");
}

void decorrelation_input_overflow() {
    auto session = decorrelating(make_layout(LayoutPreset::stereo));
    AdmDirectSpeaker left;
    left.position = {30, 0, 1};
    left.gain = 2;
    auto direct = direct_source(left);
    direct.info = {7, 48000, 0, 1, {}};
    direct.planes[0].samples = {.25f};
    check(render(*session, direct).planes[0][0] == 0, "direct input is delayed");
    direct.info.start_sample = 1;
    constexpr auto max_pcm = std::numeric_limits<float>::max();
    direct.planes[0].samples[0] = max_pcm;
    rejects(*session, direct, RenderError::numeric_overflow);
    direct.planes[0].samples[0] = -.5f;
    check(render(*session, direct).planes[0][0] == 0, "failed frame can be retried at the same sample");
    auto tail = session->flush();
    check(tail.error == RenderError::none && tail.audio && tail.audio->info.start_sample == 2 &&
              tail.audio->info.sample_count == 511,
          "retry preserves the tail clock");
    std::vector<float> expected(511);
    expected[253] = .5f;
    expected[254] = -1;
    check(tail.audio->planes[0] == expected && tail.audio->planes[1] == std::vector<float>(511),
          "failed frame leaves previous delay history intact");
}

void decorrelation_diffuse_input_overflow() {
    auto session = decorrelating(make_layout(LayoutPreset::stereo));
    AdmPolarState left{30, 0, 1, 1};
    left.diffuse = 1;
    const AdmPolarRamp motion{0, 0, left, left};
    const auto first = point(0, 1, motion);
    auto retry = point(1, 1, motion);
    retry.planes[0].samples[0] = -.25f;
    auto overflow = retry;
    // Each object contributes a finite PCM sample to the same diffuse bus.
    overflow.planes[0].samples[0] = std::numeric_limits<float>::max();
    overflow.elements.push_back({kit, MonoObject{voice, motion, {}}});
    const auto suffix = [&] {
        auto head = render(*session, retry);
        auto tail = session->flush();
        check(tail.error == RenderError::none && tail.audio && tail.audio->info.start_sample == 2 &&
                  tail.audio->info.sample_count == 511,
              "diffuse retry preserves the tail clock");
        return std::pair{std::move(head.planes), std::move(tail.audio->planes)};
    };
    render(*session, first);
    const auto expected = suffix();
    session->reset(7);
    render(*session, first);
    const auto failed = session->process(*frame(overflow));
    check(failed.error == RenderError::numeric_overflow && !failed.audio && !failed.element,
          "diffuse bus overflow is rejected before history commit");
    check(suffix() == expected, "diffuse retry preserves previous FIR history");
}

void decorrelation_tail_overflow() {
    auto session = decorrelating(make_layout(LayoutPreset::stereo));
    // Separate finite buses can still exceed float range when the delayed
    // direct impulse meets the same-sign diffuse response in the tail.
    AdmPolarState full{30, 0, 1, 1};
    full.diffuse = 1;
    auto impulse = point(0, 1, AdmPolarRamp{0, 0, full, full});
    render(*session, impulse);
    auto tail = session->flush();
    check(tail.error == RenderError::none && tail.audio, "finite diffuse impulse tail");
    for (const auto& plane : tail.audio->planes)
        for (const auto sample : plane)
            check(std::isfinite(sample), "diffuse tail contains finite PCM");
    const float tap = tail.audio->planes[0][254];
    check(std::abs(tap) > std::numeric_limits<float>::epsilon(), "diffuse response at direct delay");
    constexpr auto max_pcm = std::numeric_limits<float>::max();
    AdmDirectSpeaker left;
    left.position = {30, 0, 1};
    left.signal = drum;
    impulse.planes[0].samples[0] = max_pcm;
    impulse.planes.push_back({drum, {std::copysign(max_pcm, tap)}});
    impulse.elements.push_back({kit, left});
    session->reset(7);
    render(*session, impulse);
    tail = session->flush();
    check(tail.error == RenderError::numeric_overflow && !tail.audio &&
              session->pending_tail_samples() == 511,
          "overflowing tail leaves history pending");
    tail = session->flush();
    check(tail.error == RenderError::numeric_overflow && !tail.audio, "failed flush preserves filter history");
    session->reset(7);
    tail = session->flush();
    check(tail.error == RenderError::none && !tail.audio, "reset clears failed tail");
}

void periodic_zone_bounds() {
    auto session = renderer(seven_one_four_target());
    const auto pcm = [&](double source, double start, double end) {
        session->reset(7);
        const AdmPolarState state{source, 0, 1, 1, {}, std::nullopt, {}, {AdmPolarZone{-10, 10, start, end}}};
        return render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state})).planes;
    };
    // The represented offset is just outside the 1e-6 degree tolerance.
    const double shifted = -4290.0 + 1e-6;
    check(pcm(30, shifted, shifted) == pcm(30, shifted + 4320, shifted + 4320),
          "point-zone tolerance is independent of the number of turns");

    const double max = std::numeric_limits<double>::max();
    // 10^20 mod 360 is 280; the largest binary64 value mod 360 is 128.
    for (const auto& [start, end, first, last] : std::array<std::array<double, 4>, 8>{{
             {0, 1e20, 0, -80}, {-1e20, 1e20, 80, -80}, {max, -max, 128, -128},
             {-max, max, -128, 128}, {160, 560, 160, -160}, {-180, 900, -180, 180},
             {900, -180, -180, -180}, {1e20, 1e20, -80, -80}}}) {
        for (const double source : {-135., -30., 0., 30., 135.})
            check(pcm(source, start, end) == pcm(source, first, last), "periodic polar zone PCM");
    }
    check(pcm(30, -180, 180) != pcm(30, -180, -180), "full middle ring and point have distinct PCM");
}

void adm_direct_routing() {
    static constexpr const char* lfe_urn = "urn:itu:bs:2051:0:speaker:LFE";
    auto stereo = renderer(make_layout(LayoutPreset::stereo));
    auto installed = make_layout(LayoutPreset::surround_5_1);
    installed[4].position = PolarPosition{100,0,1.7};
    auto surround = renderer(installed);
    AdmDirectSpeaker speaker;
    speaker.position = {30,0,1};
    speaker.speaker_labels = {lfe_urn};
    check_direct_pcm(*stereo, speaker, {0,0}, "LFE URN is omitted in stereo without frequency metadata");
    check_direct_pcm(*surround, speaker, {0,0,0,1,0,0}, "LFE URN goes to the dedicated plane");

    speaker.speaker_labels.clear();
    speaker.low_pass = 120;
    check_direct_pcm(*stereo, speaker, {0,0}, "low pass alone designates LFE");
    speaker.high_pass = 50;
    check_direct_pcm(*stereo, speaker, {1,0}, "band pass does not designate LFE");
    speaker = {};
    speaker.speaker_labels = {"private:unmapped", "M-030", "M+030"};
    check_direct_pcm(*stereo, speaker, {0,1}, "first usable label wins");
    speaker.position = {0,0,0};
    speaker.speaker_labels = {"M+030"};
    check_direct_pcm(*stereo, speaker, {1,0}, "label supplies a route for the origin");
    speaker = {};
    speaker.position = {14,0,.7};
    check_direct_pcm(*stereo, speaker, {.9295002195110167,.3688215583842296},
                     "no common pack or label uses a nonunit polar direction");

    speaker.position = {68,0,1};
    speaker.azimuth_min = 30;
    speaker.azimuth_max = 110;
    check_direct_pcm(*surround, speaker, {1,0,0,0,0,0},
                     "nearest bounded candidate uses nominal direction with adjusted installation");
    speaker.position.azimuth = 155;
    speaker.azimuth_min = 100;
    speaker.azimuth_max = -100;
    check_direct_pcm(*surround, speaker, {0,0,0,0,1,0}, "azimuth bounds cross the rear seam");
    speaker.position.azimuth = 68;
    speaker.azimuth_min = -180;
    speaker.azimuth_max = 180;
    check_direct_pcm(*surround, speaker, {1,0,0,0,0,0}, "full azimuth bounds admit front left");
    speaker.azimuth_min = 180;
    speaker.azimuth_max = -180;
    check_direct_pcm(*surround, speaker, {.6523579396722999,0,0,0,.7579110228427293,0},
                     "single rear azimuth uses actual installation for fallback");

    speaker = {};
    speaker.position = {106,6,.5};
    speaker.azimuth_min = 99;
    speaker.azimuth_max = 111;
    speaker.elevation_min = 0;
    speaker.distance_max = 1;
    check_direct_pcm(*surround, speaker, {0,0,0,0,1,0}, "lower elevation and upper distance bounds");
    speaker.position = {106,-6,1.5};
    speaker.elevation_min.reset();
    speaker.distance_max.reset();
    speaker.elevation_max = 0;
    speaker.distance_min = 1;
    check_direct_pcm(*surround, speaker, {0,0,0,0,1,0}, "upper elevation and lower distance bounds");
    speaker.elevation_max.reset();
    speaker.distance_min.reset();
    check_direct_pcm(*surround, speaker, {0,0,0,0,.9845528918623111,.1750874156687468},
                     "omitted bounds take the source coordinate");
}

void adm_direct_mixing_and_lifecycle() {
    auto stereo = renderer(make_layout(LayoutPreset::stereo));
    AdmDirectSpeaker centre;
    centre.speaker_labels = {"M+000"};
    centre.common_pack_id = "AP_00010003";
    centre.gain = .625 * .8;
    auto input = direct_source(centre);
    input.planes.push_back({drum, {-.875f, .125f, .5f, -.375f, 0}});
    const auto start = input.info.start_sample;
    const AdmPolarState left{30,0,1,.25}, right{-30,0,1,.375};
    input.elements.push_back({kit, MonoObject{voice, AdmPolarRamp{start,start,left,left}, {}}});
    input.elements.push_back({ElementId{72}, MonoObject{drum, AdmPolarRamp{start,start,right,right}, {}}});
    input.elements.push_back({ElementId{81}, DirectSpeakers{{{SpeakerRole::front_left,{},0}}, {drum}}});
    AdmDirectSpeaker shared;
    shared.signal = voice;
    shared.speaker_labels = {"M-030"};
    shared.gain = .125;
    input.elements.push_back({ElementId{90}, shared});
    const auto owned = render(*stereo, input);
    constexpr double centre_gain = .35355339059327384;
    for (std::size_t i = 0; i < input.info.sample_count; ++i) {
        const double voice_pcm = input.planes[0].samples[i], drum_pcm = input.planes[1].samples[i];
        close(owned.planes[0][i], (centre_gain + .25)*voice_pcm + drum_pcm, 1e-6,
              "ADM, object, and bed contribute once to left");
        close(owned.planes[1][i], (centre_gain + .125)*voice_pcm + .375*drum_pcm, 1e-6,
              "two ADM elements can add the same signal");
    }
    check(owned.info.start_sample == start && owned.info.sample_count == 5 &&
          owned.info.codec_valid.begin == 1 && owned.info.codec_valid.end == 4 &&
          stereo->delay_samples() == 0, "direct path preserves media time and codec trim");

    const auto snapshot = owned.planes;
    stereo->drain();
    rejects(*stereo, input, RenderError::drained);
    stereo->reset(8);
    std::size_t offset = 0;
    for (std::uint32_t count : {2, 1, 2}) {
        auto part = input;
        part.info = {8, 48000, start + static_cast<std::int64_t>(offset), count, {}};
        for (auto& plane : part.planes)
            plane.samples = {plane.samples.begin() + offset, plane.samples.begin() + offset + count};
        const auto output = render(*stereo, part);
        for (std::size_t c = 0; c < output.planes.size(); ++c)
            check(std::equal(output.planes[c].begin(), output.planes[c].end(),
                             owned.planes[c].begin() + offset), "direct PCM is sample-identical after split and reset");
        offset += count;
    }
    stereo.reset();
    check(owned.planes == snapshot, "owned PCM remains available after subsequent processing and teardown");
}

void adm_direct_failures() {
    auto stereo = renderer(make_layout(LayoutPreset::stereo));
    AdmDirectSpeaker speaker;
    speaker.speaker_labels = {"M+030"};
    auto input = direct_source(speaker);
    (void)render(*stereo, input);
    input.info.start_sample += input.info.sample_count;
    constexpr ElementId failed_id{612};
    AdmDirectSpeaker unresolved;
    unresolved.signal = voice;
    unresolved.position.distance = 0;
    input.elements.push_back({failed_id, unresolved});
    auto& unresolved_element = std::get<AdmDirectSpeaker>(input.elements.back().content);
    auto rejection = [&](EarRenderer& session, RenderError error, std::optional<ElementId> element) {
        const auto result = session.process(*frame(input));
        check(result.error == error && !result.audio && result.element == element,
              "direct render failure reports the element and no partial PCM");
    };
    rejection(*stereo, RenderError::undefined_physical_direction, failed_id);
    unresolved_element.common_pack_id = "AP_00010003";
    rejection(*stereo, RenderError::unsupported_adm_direct_speaker, failed_id);
    unresolved_element.common_pack_id.reset();
    unresolved_element.speaker_labels = {"M-030"};
    unresolved_element.gain = std::numeric_limits<double>::max();
    rejection(*stereo, RenderError::numeric_overflow, failed_id);
    unresolved_element.gain = .5;
    const auto retry = render(*stereo, input);
    close(retry.planes[0][0], .625, 1e-6, "first element appears once after retry");
    close(retry.planes[1][0], .3125, 1e-6, "corrected same-timestamp route appears after retry");
    rejection(*stereo, RenderError::discontinuity, std::nullopt);

    auto custom = renderer({{SpeakerRole::custom, PolarPosition{45,0,1}, 7}});
    check(!custom->supports_adm_direct_speakers() && !custom->supports_objects(),
          "custom target retains identity routing only");
    rejection(*custom, RenderError::unsupported_adm_direct_speaker, singer);
    input.elements = {{kit, DirectSpeakers{{{SpeakerRole::custom,PolarPosition{20,0,2},7}}, {voice}}}};
    check(render(*custom, input).planes[0] == input.planes[0].samples, "custom identity bed still routes");
}

void identities() {
    for (auto preset : {LayoutPreset::stereo, LayoutPreset::surround_5_1,
                        LayoutPreset::itu_2_5_0, LayoutPreset::surround_5_1_2_top_side,
                        LayoutPreset::surround_7_1_2_top_side}) {
        const auto source = make_layout(preset);
        auto target = source;
        std::rotate(target.begin(), target.begin() + 1, target.end());
        auto session = renderer(target);
        check(session->supports_objects(), "qualified output topology");
        SceneFrameData data;
        data.info = {7, 48000, -12, 5, {1,4}};
        DirectSpeakers bed;
        for (std::size_t i = source.size(); i-- > 0;) {
            SignalId id{101 + 17*i};
            bed.layout.push_back({source[i].role, {}, 0});
            bed.signals.push_back(id);
            data.planes.push_back({id, std::vector<float>(5, static_cast<float>(i + 1))});
        }
        std::reverse(data.planes.begin(), data.planes.end());
        data.elements.push_back({kit, std::move(bed)});
        auto output = render(*session, data);
        session.reset();
        check(output.info.start_sample == -12 && output.info.epoch == 7 &&
              output.info.sample_rate == 48000 && output.info.sample_count == 5 &&
              output.info.codec_valid.begin == 1 && output.info.codec_valid.end == 4,
              "owned media mapping and trim");
        check(output.planes.size() == source.size(), "real output planes");
        for (std::size_t i = 0; i < target.size(); ++i) {
            const float expected = static_cast<float>((i + 1) % target.size() + 1);
            check(output.layout[i].role == target[i].role &&
                  output.planes[i] == std::vector<float>(5, expected), "bed route by identity");
        }
    }
}

void output_gain_targets() {
    using enum SpeakerRole;
    const std::vector<OutputGain> gains{{2, .25}, {5, .5}, {8, .75}, {9, 1.5}};
    SceneFrameData data{{7, 48000, 0, 2, {}}, {{voice, {1, -.5f}}, {drum, {-.25f, .125f}}},
                        {{kit, DirectSpeakers{make_layout(LayoutPreset::stereo), {voice, drum}}}}, {}};
    const auto input = SceneFrame::create(data, {}, gains);
    check(bool(input), "bed with output gains");
    // Reuse the same two signals. Seven full-band outputs fall between
    // thresholds, and the eleven in 7.1.4 exceed the last threshold.
    const auto verify = [&](const SpeakerLayout& target, float level) {
        const auto out = renderer(target)->process(*input.frame);
        check(out.audio && out.audio->planes.size() == target.size(), "output gain target");
        for (std::size_t ch = 0; ch < target.size(); ++ch)
            for (std::size_t n = 0; n < 2; ++n)
                check(out.audio->planes[ch][n] == (ch < 2 ? data.planes[ch].samples[n] * level : 0),
                      "output gain selected by installed full-band channels");
    };
    verify(make_layout(LayoutPreset::stereo), .25f);
    verify(make_layout(LayoutPreset::surround_5_1), .5f);
    verify(make_layout(LayoutPreset::itu_2_5_0), .75f);
    verify(make_layout(LayoutPreset::surround_7_1_2_top_side), 1.5f);
    verify(seven_one_four_target(), 1.5f);

    const auto too_loud = SceneFrame::create(data, {}, {{2, 2.0 * std::numeric_limits<float>::max()}});
    auto retry = renderer(make_layout(LayoutPreset::stereo));
    check(too_loud && retry->process(*too_loud.frame).error == RenderError::numeric_overflow,
          "reject an unrepresentable scaled sample");
    check(retry->process(*input.frame).audio.has_value(), "failed scaling leaves the sample clock intact");

    // Both LFE feeds receive the selected gain and leave the threshold at two.
    auto target = make_layout(LayoutPreset::stereo);
    target.push_back({lfe, {}, 0});
    target.push_back({lfe2, {}, 0});
    data.elements[0].content = DirectSpeakers{target, {voice, drum, drum, voice}};
    const auto bass = SceneFrame::create(data, {}, gains);
    check(bool(bass), "dual LFE bed with output gains");
    const auto out = renderer(target)->process(*bass.frame);
    check(out.audio && out.audio->planes[2][0] == -.0625f && out.audio->planes[3][0] == .25f,
          "output gain on both LFE feeds");
}

void bed_surround_reference() {
    using Role = SpeakerRole;
    const auto surround = make_layout(LayoutPreset::surround_5_1)[4];
    const auto side = make_layout(LayoutPreset::surround_7_1_2_top_side)[4];
    auto session = renderer({surround, side});
    SceneFrameData data;
    data.info = {7, 48000, 0, 2, {}};
    data.planes = {{voice, {.5f, -.25f}}, {drum, {1, .125f}}};
    data.elements = {{singer, DirectSpeakers{{{Role::surround_left, {}, 0}}, {voice}, SurroundReference::side_pair}},
                     {kit, DirectSpeakers{{{Role::surround_left, {}, 0}}, {drum}}}};
    auto output = render(*session, data);
    check(output.planes[0] == data.planes[1].samples && output.planes[1] == data.planes[0].samples,
          "each bed resolves its own native surround reference");
}

void bed_adaptation() {
    using enum SpeakerRole;
    auto setup = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 7, {.adapt_bed = true});
    check(bool(setup.renderer), "adapted bed renderer");
    // Native side reference, explicitly positioned custom source, second
    // LFE and an identity route with an off-axis source position.
    SceneFrameData data;
    data.info = {7, 48000, 10, 4, {}};
    data.planes = {{voice, {1, -1, .25f, -.25f}}, {drum, {.5f, -.5f, 1, -1}}};
    DirectSpeakers input{{{surround_right, {}, 0}, {custom, PolarPosition{30, 0, 2}, 18},
                          {lfe2, PolarPosition{-30, 0, 1}, 0}, {front_left, PolarPosition{90, 0, 1}, 0}},
                         {voice, drum, voice, voice}, SurroundReference::side_pair,
                         {{{10, 14, {IamfCurveShape::linear, 0, -12}}}, {{10, 14, {IamfCurveShape::step, -3}}}}};
    data.elements = {{kit, input}};
    auto& bed = std::get<DirectSpeakers>(data.elements[0].content);
    bed.layout[1] = {surround_direct_left, {}, 0};
    rejects(*setup.renderer, data, RenderError::missing_speaker);
    bed.layout[1] = input.layout[1];
    const auto out = render(*setup.renderer, data);
    for (std::size_t n = 0; n < 4; ++n) {
        const double gain = std::pow(10., (-3. - 3. * n) / 20.);
        const double v = data.planes[0].samples[n] * gain;
        close(out.planes[0][n], v + data.planes[1].samples[n] * gain, 1e-6, "bed gains on summed routes");
        close(out.planes[1][n], v * .367322643855, 1e-6, "side reference front contribution");
        close(out.planes[3][n], v, 1e-6, "second LFE only reaches the installed LFE");
        close(out.planes[5][n], v * .930093584169, 1e-6, "side reference surround contribution");
        check(out.planes[2][n] == 0 && out.planes[4][n] == 0, "no cross-feed to centre or opposite surround");
    }
}

void python_ear_reference() {
    // Complete, delay-aligned ObjectRenderer PCM for these two tracks and
    // three four-sample ADM blocks. Python EAR 5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3,
    // BS.2051 2+5+0, direct point objects, 48 kHz, reference delay 767.
    constexpr double expected[][8] = {
        {0.8, 0.06000000089, 0, 0, 0, 0, 0, 0},
        {-0.6, 0.15, 0, 0, 0, 0, 0, 0},
        {0.1, -0.075, 0, 0, 0, 0, 0, 0},
        {0.8, -0.3, 0, 0, 0, 0, 0, 0},
        {0.3200000048, -0.2400000036, 0, 0, 0, 0, 0, 0},
        {0.4473557648, 0.1610818895, 0, 0, 0.04770551264, 0.07484725431, 0.03343884791, 0.003171595412},
        {-0.2700824315, 0.02044828832, 0, 0, 0.02726029381, -0.1995926732, 0.0191079137, -0.008457587556},
        {0.1373145427, 0.02473868339, 0, 0, 0.06133566259, 0.04677953209, 0.04299280689, 0.001982247054},
        {0.1996702931, 0.02387927997, 0, 0, 0.1090411752, 0.4989816756, 0.0764316548, 0.02114396857},
        {-0.2246290854, -0.0265167245, 0, 0, -0.1241912964, -0.1508846527, -0.1384518826, -0.02413210449},
        {0.2495878627, 0.0758524568, 0, 0, 0.138733421, 0.2383488391, 0.1794855985, 0.03438257398},
        {0.03119848284, 0.02934014436, 0, 0, 0.02250957999, 0.1126525426, 0.2008210212, 0.07418919796},
    };
    AdmPolarState a{30,0,1,.8}, b{-105,15,1,.5}, c{15,35,1,.9};
    AdmPolarState d{-30,0,1,.3}, e{50,10,1,.6}, f{-90,0,1,.4};
    SceneFrameData data;
    data.info = {7, 48000, 0, 12, {}};
    data.planes = {{drum, {.2f,.5f,-.25f,-1,-.8f,.7f,.2f,.3f,.4f,-.6f,1,.25f}},
                   {voice, {1,-.75f,.125f,1,.4f,.6f,-.8f,.125f,1,-.25f,.2f,.3f}}};
    data.elements = {{singer, MonoObject{voice, AdmPolarRamp{0,0,a,a},
                                         {AdmPolarRamp{4,8,a,b}, AdmPolarRamp{8,12,b,c}}}},
                     {kit, MonoObject{drum, AdmPolarRamp{0,0,d,d},
                                      {AdmPolarRamp{4,8,d,e}, AdmPolarRamp{8,12,e,f}}}}};
    auto target = make_layout(LayoutPreset::itu_2_5_0);
    std::reverse(target.begin(), target.end());
    auto session = renderer(target);
    auto whole = render(*session, data);
    for (std::size_t i = 0; i < std::size(expected); ++i)
        for (std::size_t ch = 0; ch < target.size(); ++ch)
            close(whole.planes[ch][i], expected[i][7-ch], 2e-7, "complete Python EAR PCM");
}

void motion_and_updates() {
    auto session = renderer(make_layout(LayoutPreset::surround_5_1));
    constexpr auto origin = std::numeric_limits<std::int64_t>::max() - 32;
    auto left = *to_cartesian({30,0,4}), right = *to_cartesian({-30,0,4});
    PhysicalRamp motion{origin, origin+4, {left,1}, {right,.5}};
    auto physical = point(origin, 5, motion);
    auto direct = render(*session, physical);
    close(direct.planes[0][0], 1, 1e-6, "physical left unit gain at distance four");
    close(direct.planes[2][2], .75, 1e-6, "Cartesian midpoint passes centre");
    close(direct.planes[1][4], .5, 1e-6, "physical right target gain held");
    session->reset(7);
    AdmPolarState a{30,0,1,1}, b{-30,0,1,.5}, c{0,0,1,2};
    auto adm = point(origin, 8, AdmPolarRamp{origin, origin+4, a, b});
    auto& obj = std::get<MonoObject>(adm.elements.front().content);
    obj.updates = {AdmPolarRamp{origin+5, origin+5, b, c}};
    auto actual = render(*session, adm);
    close(actual.planes[0][2], .5, 1e-6, "ADM interpolates left speaker gain");
    close(actual.planes[1][2], .25, 1e-6, "ADM interpolates right speaker gain");
    close(actual.planes[2][2], 0, 1e-6, "ADM path at midpoint");
    for (std::size_t i = 4; i < 8; ++i)
        close(actual.planes[2][i], i < 5 ? 0 : 2, 1e-6, "sample-exact update following hold");
}

void smoothing_lifecycle() {
    auto session = renderer(make_layout(LayoutPreset::stereo));
    const ObjectState left{*to_cartesian({30, 0, 1}), 1}, right{*to_cartesian({-30, 0, 1}), 1};
    const auto smoothed = [](const SceneFrameData& data) {
        auto result = SceneFrame::create(data, {{singer, .5}});
        check(bool(result), "smoothed physical frame");
        return result.frame;
    };

    // Silent PCM still advances the gain filter to 1 - .5^3 on the left.
    auto first = point(-3, 3, PhysicalRamp{-3, -3, left, left});
    std::fill_n(first.planes[0].samples.begin(), 3, 0);
    const auto silent = session->process(*smoothed(first));
    check(silent.audio && silent.audio->planes[0] == std::vector<float>(3, 0), "silent PCM");
    auto next = point(0, 1, PhysicalRamp{0, 0, right, right});
    auto broken = next;
    broken.elements.push_back({kit, DirectSpeakers{{{SpeakerRole::side_left, {}, 0}}, {voice}}});
    const auto rejected = session->process(*smoothed(broken));
    check(rejected.error == RenderError::missing_speaker && !rejected.audio, "late failure");
    const auto reused = SceneFrame::create(next, {{singer, .5}}, {}, {singer});
    auto restarted = session->clone(7);
    check(reused && restarted, "new object with the same element id");
    const auto start = restarted->process(*reused.frame);
    check(start.audio && start.audio->planes[0][0] == 0 && start.audio->planes[1][0] == .5f,
          "reused element starts with zero gain history");
    const auto retry = session->process(*smoothed(next));
    check(retry.audio && retry.audio->planes[0][0] == .4375f && retry.audio->planes[1][0] == .5f,
          "failed render must not advance panning history");

    render(*session, {{7, 48000, 1, 1, {}}, {}, {}, {}});
    next.info.start_sample = 2;
    const auto fresh = session->process(*smoothed(next));
    check(fresh.audio && fresh.audio->planes[0][0] == 0 && fresh.audio->planes[1][0] == .5f,
          "absent object drops history");

    // A ramp spanning frames uses the previous gain of each actual speaker.
    const PhysicalRamp motion{0, 29, left, right};
    auto panner = renderer(make_layout(LayoutPreset::surround_5_1));
    const auto whole = panner->process(*smoothed(point(0, 33, motion)));
    check(bool(whole.audio), "whole smoothed motion");
    panner->reset(7);
    unsigned offset = 0;
    for (const auto count : {1u, 5u, 21u, 6u}) {
        const auto part = panner->process(*smoothed(point(offset, count, motion)));
        check(bool(part.audio), "split smoothed motion");
        for (size_t c = 0; c < part.audio->planes.size(); ++c)
            check(std::equal(part.audio->planes[c].begin(), part.audio->planes[c].end(),
                             whole.audio->planes[c].begin() + offset), "smoothed ramp partition");
        offset += count;
    }
}

void shared_gain_history() {
    auto live = EarRenderer::create(seven_one_four_target(), 48000, 7, {.psr_auto = true}).renderer;
    check(bool(live), "shared PSR renderer");
    // Two objects follow the same moving path along the centre axis.
    // Distinct input levels make a swap of their gain histories audible.
    const auto path = [](double gain) {
        return PhysicalRamp{0, 8, {{0, 1, 0}, gain}, {{0, 2, 0}, gain}};
    };
    auto data = point(0, 1, path(1));
    data.planes.push_back({drum, {.5f}});
    data.elements.push_back({kit, MonoObject{drum, path(.25), {}}});
    for (auto& element : data.elements)
        element.point_controls = PointControls{0, true, {}, {{0, 1, 0, 0}}};
    const auto step = [&](ObjectSmoothing smoothing, double centre) {
        const auto input = SceneFrame::create(data, std::move(smoothing));
        check(bool(input), "shared PSR frame");
        const auto result = live->process(*input.frame);
        check(bool(result.audio), "shared PSR output");
        close(result.audio->planes[2][0], centre, 1e-6, "shared motion preserves gains by element ID");
        ++data.info.start_sample;
    };
    step({}, 1.125);
    for (auto& element : data.elements) std::get<MonoObject>(element.content).initial = path(0);
    step({{singer, .5}, {kit, .5}}, .5625);
    std::swap(data.elements[0], data.elements[1]);
    step({{singer, .5}, {kit, .5}}, .28125);
    data.elements[0].id = ElementId{91};
    step({{singer, .5}, {ElementId{91}, .5}}, .125);
    data.elements[0].id = kit;
    step({{singer, .5}, {kit, .5}}, .0625);
}

void output_gain_history() {
    const auto layout = make_layout(LayoutPreset::surround_5_1);
    auto actual = decorrelating(layout), control = decorrelating(layout);
    const ObjectState left{*to_cartesian({30, 0, 1})}, right{*to_cartesian({-30, 0, 1})};
    AdmPolarState centre{0, 0};
    centre.diffuse = .5;
    // The object turns during a muted frame. Scale the control PCM by
    // powers of two for an exact comparison through the delay and FIR.
    std::int64_t start = 0;
    for (const auto& [count, gain] : {std::pair{37u, .25f}, {11u, 0.f}, {282u, 2.f}, {23u, .5f}}) {
        const auto position = start ? right : left;
        auto source = point(start, count, PhysicalRamp{start, start, position, position});
        source.elements.push_back({kit, MonoObject{voice, AdmPolarRamp{0, 0, centre, centre}, {}}});
        const auto input = SceneFrame::create(source, {{singer, .9375}}, {{2, .125}, {5, gain}, {9, .75}});
        for (auto& x : source.planes.front().samples) x *= gain;
        const auto reference = SceneFrame::create(source, {{singer, .9375}});
        check(input && reference, "output gain and smoothing frames");
        const auto got = actual->process(*input.frame), expected = control->process(*reference.frame);
        check(got.audio && expected.audio && got.audio->planes == expected.audio->planes,
              "frame gain preserves object history and precedes decorrelation");
        start += count;
    }
    const auto tail = actual->flush(), expected = control->flush();
    check(tail.audio && expected.audio && tail.audio->planes == expected.audio->planes &&
              tail.audio->info.start_sample == start && tail.audio->planes[1][0] != 0,
          "pending direct and diffuse samples keep their input gains");
}

void clone_lifecycle() {
    auto live = decorrelating(make_layout(LayoutPreset::surround_5_1));
    const ObjectState left{*to_cartesian({30, 0, 1})}, right{*to_cartesian({-30, 0, 1})};
    auto prefix = point(-3, 3, PhysicalRamp{-3, -3, left, left});
    AdmPolarState spread{0, 0};
    spread.diffuse = 1;
    prefix.elements.push_back({kit, MonoObject{voice, AdmPolarRamp{-3, -3, spread, spread}, {}}});
    render(*live, prefix);
    auto copy = live->clone(11);
    check(copy && copy->pending_tail_samples() == 511 && copy->delay_samples() == 255, "copy of a live FIR");

    // The direct delay and diffuse decay both cross the checkpoint. The
    // first right-hand gain step still starts at the old left-hand gains.
    auto next = point(0, 307, PhysicalRamp{0, 0, right, right});
    const auto turn = [&](EarRenderer& renderer) {
        const auto input = SceneFrame::create(next, {{singer, .999}});
        check(bool(input), "smoothed turn");
        return renderer.process(*input.frame);
    };
    const auto expected = turn(*live);
    const auto tail = live->flush();
    check(expected.audio && tail.audio && !live->clone(11), "flushed renderer cannot resume");
    live.reset();
    rejects(*copy, next, RenderError::epoch_mismatch);
    next.info.epoch = 11;
    next.info.start_sample = 1;
    rejects(*copy, next, RenderError::discontinuity);
    next.info.start_sample = 0;
    const auto resumed = turn(*copy);
    const auto rest = copy->flush();
    check(resumed.audio && resumed.audio->planes == expected.audio->planes, "resumed gains and delay");
    check(rest.audio && rest.audio->info.epoch == 11 && rest.audio->info.start_sample == 307 &&
              rest.audio->planes == tail.audio->planes, "resumed FIR tail");
}

void split_equivalence() {
    auto session = renderer(make_layout(LayoutPreset::surround_7_1_2_top_side));
    constexpr auto low = std::numeric_limits<std::int64_t>::min();
    constexpr auto high = std::numeric_limits<std::int64_t>::max();
    const AdmPolarState a{27,5,1,.65}, b{-101,32,1,.43};
    const auto verify = [&](const ObjectMotion& motion, std::int64_t start) {
        session->reset(7);
        auto whole = render(*session, point(start, 27, motion));
        session->reset(7);
        std::uint32_t offset{};
        for (const std::uint32_t count : {1,3,8,1,14}) {
            auto part = render(*session, point(start+offset, count, motion));
            for (std::size_t c = 0; c < part.planes.size(); ++c)
                check(std::equal(part.planes[c].begin(), part.planes[c].end(),
                                 whole.planes[c].begin()+offset), "sample-identical ramp partition");
            offset += count;
        }
    };
    verify(AdmPolarRamp{low+40, low+78, a, b}, low+52);
    verify(AdmPolarRamp{high-40, high-1, a, b}, high-35);
    verify(AdmPolarRamp{low, high, a, b}, -9); // Crosses a libear local window.
    verify(AdmPolarRamp{low, low+(1<<25), a, b}, low+(1<<24)-11);
    verify(PhysicalRamp{low+40,low+70,{{-2,1,1},.34},{{1,2,0},.81}}, low+54);
    const AdmPolarState wide{-101,32,1,.43,{80,30,.4}};
    verify(AdmPolarRamp{low+40, low+78, a, wide}, low+52); // The size changes along the ramp.
    verify(AdmCartesianRamp{low+40, low+78, {-1,1,0,1,{}}, {1,.5,0,.5,{.6,.2,.3}}}, low+52);
    verify(AdmPolarRamp{low+40, low+78, a, {-101,32,.2,.43}}, low+52); // Approaching the listener.
    verify(AdmCartesianRamp{low+40, low+78, {-1,1,0,1}, {.2,-.3,.1,.5}}, low+52);
    session->reset(7);
    auto mid = render(*session, point(-1, 3, AdmPolarRamp{low, high, {30,0,1,1}, {-30,0,1,1}}));
    close(mid.planes[0][1], .5, 1e-6, "full signed media range midpoint left");
    close(mid.planes[1][1], .5, 1e-6, "full signed media range midpoint right");
}

void speaker_geometry() {
    for (auto preset : {LayoutPreset::surround_5_1, LayoutPreset::itu_2_5_0,
                        LayoutPreset::surround_5_1_2_top_side, LayoutPreset::surround_7_1_2_top_side}) {
        auto target = make_layout(preset);
        std::reverse(target.begin(), target.end());
        auto session = renderer(target);
        for (std::size_t i = 0; i < target.size(); ++i) {
            if (!target[i].position) continue;
            auto pos = *target[i].position;
            auto n = static_cast<std::int64_t>(i);
            AdmPolarState state{pos.azimuth,pos.elevation,1,.75};
            session->reset(7);
            auto audio = render(*session, point(n, 1, AdmPolarRamp{n,n,state,state}));
            for (std::size_t c = 0; c < target.size(); ++c)
                close(audio.planes[c][0], c == i ? .75 : 0, 1e-6, "object at each real speaker");
        }
    }
    const AdmPolarState high_side{90,30,1,1};
    auto source = point(0,1,AdmPolarRamp{0,0,high_side,high_side});
    auto front = render(*renderer(make_layout(LayoutPreset::itu_2_5_0)), source);
    auto side = render(*renderer(make_layout(LayoutPreset::surround_5_1_2_top_side)), source);
    close(front.planes[4][0], .947801, 1e-6, "front geometry routes side point to surround");
    close(side.planes[6][0], 1, 1e-6, "side geometry places side point overhead");
    auto adjusted = make_layout(LayoutPreset::surround_5_1);
    adjusted[4].position = PolarPosition{118,10,2.5};
    auto session = renderer(adjusted);
    AdmPolarState installed{118,10,1,1};
    auto placed = render(*session, point(0, 1, AdmPolarRamp{0,0,installed,installed}));
    close(placed.planes[4][0], 1, 1e-6, "panner consumes real installation direction");
}

void lifecycle() {
    auto target = make_layout(LayoutPreset::stereo);
    check(EarRenderer::create({}, 48000, 7).error == RenderError::invalid_layout, "invalid target");
    check(EarRenderer::create(target, 0, 7).error == RenderError::invalid_sample_rate, "invalid rate");
    auto session = renderer(target);
    AdmPolarState left{30,0,1,.5}, right{-30,0,1,1};
    auto data = point(0, 2, AdmPolarRamp{0,0,left,left});
    // The bed and the first object deliberately share a signal.
    data.elements.push_back({kit, DirectSpeakers{{{SpeakerRole::front_right, {}, 0}}, {voice}}});
    auto original = render(*session, data);
    close(original.planes[0][0], .5, 1e-6, "object and bed first plane");
    close(original.planes[1][0], 1, 1e-6, "object and bed shared signal");
    rejects(*session, data, RenderError::discontinuity);
    data.info.start_sample = 3;
    rejects(*session, data, RenderError::discontinuity);
    data.info.start_sample = 2;
    data.info.epoch = 3;
    rejects(*session, data, RenderError::epoch_mismatch);
    data.info.epoch = 7;
    data.info.sample_rate = 44100;
    rejects(*session, data, RenderError::sample_rate_mismatch);
    data.info.sample_rate = 48000;
    auto& bed = std::get<DirectSpeakers>(data.elements.back().content);
    bed.layout[0].role = SpeakerRole::side_left;
    rejects(*session, data, RenderError::missing_speaker); // Late rejection after the first object.
    data.elements.clear();
    auto empty = render(*session, data);
    check(empty.planes == std::vector<std::vector<float>>(2,std::vector<float>(2)),
          "removed elements leave no stale contribution");
    auto introduced = point(4, 2, AdmPolarRamp{4,4,right,right});
    auto replay = render(*session, introduced);
    close(replay.planes[0][0], 0, 1e-6, "reintroduced element has fresh left gain");
    close(replay.planes[1][0], 1, 1e-6, "reintroduced element points right");
    check(session->delay_samples() == 0 && session->tail_samples() == 0 && replay.info.start_sample == 4,
          "zero-delay output time");
    session->drain();
    session->drain();
    rejects(*session, introduced, RenderError::drained);
    session->reset(9);
    introduced.info.epoch = 9;
    check(render(*session, introduced).planes == replay.planes, "reset replays owned samples");
}

void layout_admission_at_installed_speakers() {
    auto target = make_layout(LayoutPreset::surround_5_1_2_top_side);
    target[4].position->azimuth = 100;
    std::reverse(target.begin(), target.end());
    auto session = renderer(target);
    check(!session->supports_objects(), "upper speaker mapped to horizontal channels");
    AdmPolarState position{90,30,1,1};
    auto input = point(3, 1, AdmPolarRamp{3,3,position,position});
    rejects(*session, input, RenderError::unsupported_object_layout);
    input.elements = {{kit, DirectSpeakers{{{SpeakerRole::top_side_left,{},0}}, {voice}}}};
    auto bed = render(*session, input);
    for (std::size_t i = 0; i < target.size(); ++i)
        check(bed.planes[i][0] == (target[i].role == SpeakerRole::top_side_left ? 1 : 0),
              "same installation retains bed identity routing");
    check(session->supports_adm_direct_speakers(), "direct speaker admission is independent of objects");
    AdmDirectSpeaker labelled;
    labelled.signal = voice;
    labelled.speaker_labels = {"U+090"};
    input.elements = {{kit, labelled}};
    ++input.info.start_sample;
    const auto direct = render(*session, input);
    check(direct.planes == bed.planes, "explicit ADM label routes on the same installation");
    target[3].position->azimuth = 101; // Left surround in reversed order.
    session = renderer(target);
    check(session->supports_objects(), "nearby installation reproduces its speaker directions");
}

void precise_ramp_samples() {
    auto session = renderer(make_layout(LayoutPreset::surround_5_1));
    PhysicalRamp crossing{0,48000,{{0,1,0},1},{{0,-2,0},1}};
    rejects(*session, point(16000, 1, crossing), RenderError::undefined_physical_direction);
    crossing.first.position.x = crossing.last.position.x = 1e-220;
    auto passing = render(*session, point(16000, 1, crossing));
    AdmPolarState side{-90,0,1,1};
    session->reset(7);
    auto reference = render(*session, point(0, 1, AdmPolarRamp{0,0,side,side}));
    check(passing.planes == reference.planes, "tiny genuine lateral offset defines direction");
    constexpr std::int64_t long_span = std::int64_t{1} << 54;
    PhysicalRamp approach{0,long_span,{{0,1,0},1},{{0,0,0},1}};
    session->reset(7);
    auto last = render(*session, point(long_span-1, 1, approach));
    close(last.planes[2][0], 1, 1e-6, "positive direction one sample before origin");
    constexpr int duration = 13103685;
    for (double gain : {1.0, static_cast<double>(duration)}) {
        AdmPolarRamp fade{0,duration,{0,0,1,gain},{0,0,1,0}};
        session->reset(7);
        constexpr auto count = 41;
        auto whole = render(*session, point(duration-count, count, fade));
        session->reset(7);
        int offset = 0;
        for (int n : {2,17,1,3,18}) {
            auto part = render(*session, point(duration-count+offset, n, fade));
            for (int i = 0; i < n; ++i) {
                const double expected = gain * (count-offset-i) / duration;
                close(part.planes[2][i], expected, expected*2e-7, "non-power-of-two fade tail");
                check(part.planes[2][i] == whole.planes[2][offset+i],
                      "identical samples across tail subwindow boundaries");
            }
            offset += n;
        }
    }
}

void fractional_ramp_samples() {
    auto session = renderer(make_layout(LayoutPreset::stereo));
    constexpr auto lo = std::numeric_limits<std::int64_t>::min();
    constexpr auto hi = std::numeric_limits<std::int64_t>::max();
    const AdmPolarState left{30,0,1,1}, right{-30,0,1,1};
    constexpr std::array pcm{.5f, -.75f, .25f, -1.f};
    // Independent Python EAR stereo gains at samples 1..4 for (.5, 2.5).
    // Apply the signed input to the two endpoint-gain sequences.
    constexpr float expected[][4]{{.375f, -.1875f, 0, 0}, {.125f, -.5625f, .25f, -1}};
    for (const auto origin : std::array<std::int64_t, 3>{lo, 0, hi - 5}) {
        const AdmPolarRamp ramp{origin + 1, origin + 3, left, right, {1, 2}, {1, 2}};
        const auto run = [&](std::uint32_t offset, std::uint32_t count) {
            auto scene = point(origin + 1 + offset, count, ramp);
            scene.planes[0].samples.assign(pcm.begin() + offset, pcm.begin() + offset + count);
            return render(*session, scene);
        };
        session->reset(7);
        const auto whole = run(0, 4);
        for (std::size_t c = 0; c < whole.planes.size(); ++c)
            for (std::size_t i = 0; i < pcm.size(); ++i)
                close(whole.planes[c][i], expected[c][i], 1e-6, "fractional signed PCM");

        const auto check_range = [&](const RenderedAudio& chunk, std::uint32_t offset) {
            for (std::size_t c = 0; c < chunk.planes.size(); ++c)
                check(std::equal(chunk.planes[c].begin(), chunk.planes[c].end(),
                                 whole.planes[c].begin() + offset),
                      "original fractional PCM survives reframing and seek");
        };
        for (const auto boundary : {1u, 2u, 3u}) {
            session->reset(7);
            check_range(run(0, boundary), 0);
            check_range(run(boundary, 4 - boundary), boundary);
        }
        session->reset(7);
        check_range(run(1, 2), 1);
    }

    session->reset(7);
    const AdmPolarRamp long_fade{lo, hi, left, right, {}, {1, 2}};
    const auto tail = render(*session, point(hi - 1, 1, long_fade));
    const auto residual = std::ldexp(1., -65);
    close(tail.planes[0][0], residual, residual * 2e-7, "fractional residual across full clock span");
    close(tail.planes[1][0], 1, 1e-6, "fractional final gain across full clock span");

    session->reset(7);
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const AdmPolarRamp short_fade{0, 1, left, right, {1, 2}, {max - 1, max}};
    const auto short_tail = render(*session, point(0, 2, short_fade));
    const auto short_residual = std::ldexp(1., -63);
    close(short_tail.planes[0][0], short_residual, short_residual * 2e-7,
          "fractional endpoint complement remains positive");
    close(short_tail.planes[1][0], 1, 1e-6, "fractional endpoint nearly reached");
    close(short_tail.planes[0][1], 0, 1e-6, "fractional ramp holds final left gain");
    close(short_tail.planes[1][1], 1, 1e-6, "fractional ramp holds final right gain");
}

void admission() {
    auto target = make_layout(LayoutPreset::surround_5_1);
    auto session = renderer(target);
    PhysicalRamp crossing{0,2,{{-1,0,0},1},{{1,0,0},1}};
    rejects(*session, point(0,2,crossing), RenderError::undefined_physical_direction);
    constexpr auto huge = std::numeric_limits<double>::max();
    auto overflow = point(0,2,AdmPolarRamp{0,0,{},{30,0,1,huge}});
    rejects(*session, overflow, RenderError::numeric_overflow);
    auto large = point(0,2,AdmPolarRamp{0,0,{},{30,0,1,2}});
    large.planes[0].samples[1] = std::numeric_limits<float>::max();
    rejects(*session, large, RenderError::numeric_overflow);
    auto unit = point(0,2,AdmPolarRamp{0,0,{},{30,0,1,1}});
    close(render(*session, unit).planes[0][0], 1, 1e-6, "retry same interval after rejected scene");
    target[4].position->azimuth = 50;
    auto adjusted = renderer(target);
    check(!adjusted->supports_objects(), "unqualified installation");
    rejects(*adjusted, unit, RenderError::unsupported_object_layout);
    auto upper = make_layout(LayoutPreset::itu_2_5_0);
    auto source = unit;
    source.elements = {{kit, DirectSpeakers{upper, std::vector<SignalId>(upper.size(), voice)}}};
    auto top_side = renderer(make_layout(LayoutPreset::surround_5_1_2_top_side));
    rejects(*top_side, source, RenderError::missing_speaker);
    auto seven = make_layout(LayoutPreset::surround_7_1_2_top_side);
    seven.resize(8);
    auto side_and_rear = renderer(seven);
    rejects(*side_and_rear, source, RenderError::missing_speaker);
    SpeakerLayout custom{{SpeakerRole::custom,PolarPosition{45,0,1},2},
                         {SpeakerRole::lfe2,{},0},{SpeakerRole::custom,PolarPosition{-45,0,1},3}};
    auto native = renderer(custom);
    unit.elements = {{singer, DirectSpeakers{{{SpeakerRole::custom,PolarPosition{20,0,2},3},
                                    {SpeakerRole::lfe2,{},0}}, {voice,drum}}}};
    unit.planes.push_back({drum,{.5f,-.5f}});
    auto bed = render(*native, unit);
    check(bed.planes == std::vector<std::vector<float>>{{0,0},{.5f,-.5f},{1,1}},
          "matching custom and second LFE routed separately by identity");
}
} // namespace

// AmbiX real spherical harmonics in SN3D, ACN 0..15, in closed form (azimuth
// left, elevation up, no Condon-Shortley phase), independent of the renderer.
std::array<double, 16> ambix(double azimuth, double elevation) {
    const double a = azimuth * std::numbers::pi / 180, e = elevation * std::numbers::pi / 180;
    const double c = std::cos(e), s = std::sin(e);
    return {1,
            std::sin(a) * c,
            s,
            std::cos(a) * c,
            std::sqrt(3.0) / 2 * std::sin(2 * a) * c * c,
            std::sqrt(3.0) / 2 * std::sin(a) * std::sin(2 * e),
            (3 * s * s - 1) / 2,
            std::sqrt(3.0) / 2 * std::cos(a) * std::sin(2 * e),
            std::sqrt(3.0) / 2 * std::cos(2 * a) * c * c,
            std::sqrt(5.0 / 8) * std::sin(3 * a) * c * c * c,
            std::sqrt(15.0) / 2 * std::sin(2 * a) * s * c * c,
            std::sqrt(3.0 / 8) * std::sin(a) * c * (5 * s * s - 1),
            s * (5 * s * s - 3) / 2,
            std::sqrt(3.0 / 8) * std::cos(a) * c * (5 * s * s - 1),
            std::sqrt(15.0) / 2 * std::cos(2 * a) * s * c * c,
            std::sqrt(5.0 / 8) * std::cos(3 * a) * c * c * c};
}

// An HOA element of ACN components 0..count-1, each on its own signal from
// 1001 on, with the given samples.
SceneFrameData hoa_scene(const std::vector<std::vector<float>>& signals,
                         HoaNormalization normalization = HoaNormalization::sn3d, std::vector<IamfGainTrack> gains = {}) {
    const auto samples = static_cast<std::uint32_t>(signals[0].size());
    SceneFrameData data{{7, 48000, 0, samples, {}}, {}, {}, {}};
    HoaScene hoa{{}, normalization, std::move(gains)};
    for (std::uint32_t k = 0; k < signals.size(); ++k) {
        data.planes.push_back({SignalId{1001 + k}, signals[k]});
        hoa.components.push_back(hoa_acn_component(SignalId{1001 + k}, k));
    }
    data.elements.push_back({ElementId{900}, std::move(hoa)});
    return data;
}

void custom_scene_geometry() {
    using enum SpeakerRole;
    const EarRendererOptions adapt{.adapt_bed = true};
    const ObjectState front{{0, 1, 0}, .75};
    const auto source = frame(point(0, 1, PhysicalRamp{0, 0, front, front}));
    // For a source facing forward, the squared chord to each speaker is
    // 2(1 - cos(azimuth) cos(elevation)). Speaker radii are calibration data.
    SpeakerLayout target;
    std::vector<double> weights;
    double power = 0;
    for (unsigned size = 1; size <= 64; ++size) {
        const double az = 173.0 - 5.5 * size, el = size % 2 ? 21 : -35;
        target.push_back({custom, PolarPosition{az, el, .25 * size}, 100 - size});
        constexpr double rad = std::numbers::pi / 180;
        const auto w = 1 / (1 - std::cos(az * rad) * std::cos(el * rad));
        weights.push_back(w);
        power += w * w;
        auto renderer = EarRenderer::create(target, 48000, 7, adapt).renderer;
        check(renderer && renderer->supports_objects(), "custom array setup");
        const auto out = renderer->process(*source);
        check(out.audio && out.audio->planes.size() == size, "custom array plane count");
        for (unsigned i = 0; i < size; ++i) {
            check(out.audio->layout[i].custom_id == target[i].custom_id, "custom array plane identity");
            close(out.audio->planes[i][0], .75 * weights[i] / std::sqrt(power), 1e-7, "custom array point gain");
        }
    }
    target.push_back({custom, PolarPosition{0, 0, 1}, 1});
    check(EarRenderer::create(target, 48000, 7, adapt).error == RenderError::unsupported_object_layout,
          "custom array upper limit");

    // Co-located endpoints divide point power, but keep distinct identities
    // when a source names one of them. Never include either sub in a pan.
    target = {{custom, PolarPosition{90, 0, 1}, 21}, {lfe2, PolarPosition{0, 0, 1}},
              {custom, PolarPosition{90, 0, 3}, 17}, {lfe}, {front_right, PolarPosition{-90, 0, 2}}};
    check(EarRenderer::create(target, 48000, 7, {.decorrelate = true, .adapt_bed = true}).error ==
              RenderError::unsupported_object_layout, "custom geometry has no named decorrelators");
    auto live = EarRenderer::create(target, 48000, 7, adapt).renderer;
    check(live && live->supports_adm_direct_speakers(), "custom array bed setup");
    const auto facing_left = point(0, 1, AdmPolarRamp{0, 0, {}, {90, 0, 1}});
    const auto split = render(*live, facing_left);
    check(split.planes[0] == split.planes[2] && split.planes[1][0] == 0 &&
          split.planes[3][0] == 0 && split.planes[4][0] == 0, "coincident endpoints share sound");
    close(split.planes[0][0], std::sqrt(.5), 1e-7, "coincident endpoint power");
    SceneFrameData bed{{7, 48000, 1, 2, {}}, {{voice, {1, -1}}, {drum, {.125f, .25f}}},
        {{kit, DirectSpeakers{{{custom, PolarPosition{-90, 0, 1}, 17}, {lfe2}, {surround_right}},
                             {voice, drum, drum}, SurroundReference::side_pair}}}};
    const auto out = render(*live, bed);
    check(out.planes == std::vector<std::vector<float>>{{0, 0}, {.125f, .25f}, {1, -1}, {0, 0}, {.125f, .25f}},
          "identity overrides direction and a missing side pans by playback role");

    // A missing custom ID falls back to its declared position. The ADM
    // cube front centre must produce the same directional gain vector.
    bed.info.start_sample = 3;
    bed.elements = {{kit, DirectSpeakers{{{custom, PolarPosition{0, 0, 4}, 70}}, {voice}}}};
    const auto missing = render(*live, bed);
    const auto cube = render(*live, point(5, 1, AdmCartesianRamp{5, 5, {}, {0, 1, 0}}));
    for (unsigned c : {0, 2, 4}) {
        close(missing.planes[c][0], std::sqrt(1. / 3), 1e-7, "missing ID directional fallback");
        check(missing.planes[c][0] == cube.planes[c][0], "ADM cube point on custom array");
    }

    // Midpoints of a 20 degree arc about the left axis are both five
    // degrees from each of the left endpoints and 175 from the right.
    auto arc = point(6, 1, PhysicalRamp{6, 6, {}, {{-1, 0, 0}, 1}});
    arc.elements[0].point_controls = PointControls{0, true, {}, {{0, 1, 20, 0}}};
    const auto spread = render(*live, arc);
    const double cosine = std::cos(5 * std::numbers::pi / 180);
    const double ratio = (1 - cosine) / (1 + cosine);
    close(spread.planes[4][0], ratio / std::sqrt(2 + ratio * ratio), 1e-8, "custom horizontal arc");

    AdmDirectSpeaker direct;
    direct.position = {90, 0, 1};
    direct.speaker_labels = {"urn:itu:bs:2051:0:speaker:M-030"};
    check_direct_pcm(*live, direct, {0, 0, 0, 0, 1}, "ADM label overrides position");
    direct.speaker_labels = {"LFER"};
    check_direct_pcm(*live, direct, {0, 1, 0, 0, 0}, "ADM second sub label");
    direct.speaker_labels.clear();
    direct.position = {0, 0, 1};
    direct.azimuth_min = -120;
    check_direct_pcm(*live, direct, {0, 0, 0, 0, 1}, "unique ADM candidate within the authored bounds");
    direct.low_pass = 100;
    check_direct_pcm(*live, direct, {0, 0, 0, 1, 0}, "low-frequency channel cannot reach a main");
}

void custom_scene_motion() {
    using enum SpeakerRole;
    const SpeakerLayout vertical{{custom, PolarPosition{0, -90, 1}, 99}, {lfe}, {custom, PolarPosition{0, 90, 2}, 2}};
    auto live = EarRenderer::create(vertical, 48000, 7, {.adapt_bed = true}).renderer;
    check(live && live->supports_hoa(), "custom array HOA setup");
    auto dipole = hoa_scene({{1.f}}, HoaNormalization::n3d);
    auto& component = std::get<HoaScene>(dipole.elements[0].content).components[0];
    component = hoa_acn_component(component.signal, 2);
    const auto decoded = render(*live, dipole);
    close(decoded.planes[0][0], -std::sqrt(.5), 1e-7, "negative vertical dipole");
    close(decoded.planes[2][0], std::sqrt(.5), 1e-7, "positive vertical dipole");
    check(decoded.planes[1][0] == 0, "custom HOA excludes LFE");
    live->reset(7);

    const PhysicalRamp path{0, 8, {{0, 1, 1}, 1}, {{0, 1, -1}, 1}};
    const auto run = [&](EarRenderer& r, unsigned start, unsigned count) {
        auto data = point(start, count, path);
        auto input = SceneFrame::create(data, {{singer, .5}});
        check(bool(input), "smoothed path");
        auto result = r.process(*input.frame);
        check(bool(result.audio), "custom motion");
        return std::move(result.audio->planes);
    };
    const auto complete = run(*live, 0, 9);
    check(complete[2].front() > complete[0].front() && complete[0].back() > complete[2].back(),
          "physical motion crosses the horizontal plane");
    live->reset(7);
    run(*live, 0, 3);
    auto resumed = live->clone(7);
    check(bool(resumed), "custom motion snapshot");
    live.reset();
    rejects(*resumed, point(3, 6, AdmPolarRamp{3, 3, {}, {0, 0, 1, 1, {12, 0, 0}}}),
            RenderError::unsupported_object_layout);
    const auto rest = run(*resumed, 3, 6);
    for (auto c : {0, 1, 2})
        check(std::equal(rest[c].begin(), rest[c].end(), complete[c].begin() + 3),
              "custom geometry and smoothing survive clone and failed input");
}

void layout_mixes() {
    using enum SpeakerRole;
    const auto stereo = make_layout(LayoutPreset::stereo);
    const auto surround = make_layout(LayoutPreset::surround_5_1);
    const SpeakerLayout left{stereo[0]}, swapped{stereo[1], stereo[0]};
    const SpeakerLayout five{surround[0], surround[1], surround[2], surround[4], surround[5]};
    const SignalId raw{UINT64_MAX};
    SceneFrameData data{{7, 48000, -3, 6, {}},
                        {{voice, std::vector<float>(6, 2)}, {drum, std::vector<float>(6, .125f)},
                         {raw, {1, 2, 3, 4, 5, 6}}}, {}, {}};
    // The same plane feeds another element. The matrix also reads a raw
    // signal which the source bed itself does not use.
    DirectSpeakers bed{surround, {voice, voice, voice, drum, voice, voice}};
    data.elements = {{kit, bed, {
        {0, 2, true, false, left, {{voice, 0, .5}}},
        {0, 2, false, false, swapped, {{raw, 0, .5}, {voice, 0, -.25}, {raw, 1, -1}}},
        {0, 2, false, false, stereo, {{drum, 0, 4}}},
        {0, 2, false, false, five, {{raw, 2, 1}}},
        {2, 4, false, true, stereo, {}},
        {4, 6, false, true, stereo, {{voice, 1, 3}}},
        {4, 6, true, false, left, {{raw, 0, 2}}}}},
        {ElementId{UINT64_MAX}, DirectSpeakers{left, {voice}}}};
    const auto source = frame(data);
    const auto two = renderer(swapped)->process(*source);
    check(two.audio && two.audio->planes[0] == std::vector<float>{0, .5f, 0, 0, 0, 0} &&
          two.audio->planes[1] == std::vector<float>{1, 0, 2, 2, 12, 14},
          "layout mix identity, rank, tie, empty bus and full replacement without LFE");
    const auto six = renderer(surround)->process(*source);
    check(six.audio && six.audio->planes[0] == std::vector<float>{2, 2, 4, 4, 12, 14} &&
          six.audio->planes[2] == std::vector<float>{1, 2, 2, 2, 0, 0} &&
          six.audio->planes[3] == data.planes[1].samples, "layout changes retain LFE and ordinary intervals");
    for (unsigned c : {1u, 4u, 5u})
        check(six.audio->planes[c] == std::vector<float>{0, 0, 2, 2, 0, 0}, "silent extra outputs");

    data.elements[0].layout_mixes = {{1, 6, false, false, stereo, {}}};
    rejects(*renderer(stereo), data, RenderError::missing_speaker);
    bed.layout[3].role = lfe2;
    data.elements = {{kit, bed, {{0, 6, false, false, five, {}}}}};
    auto adapted = EarRenderer::create(surround, 48000, 7, {.adapt_bed = true});
    check(adapted.renderer && render(*adapted.renderer, data).planes[3] == data.planes[1].samples,
          "fold a second LFE independently of the full-band matrix");

    auto hoa = hoa_scene({{1, -1, .25f, -.5f}});
    const auto normal = render(*renderer(stereo), hoa);
    hoa.elements[0].layout_mixes = {{1, 3, false, false, stereo, {{SignalId{1001}, 1, -.5}}}};
    const auto mixed = render(*renderer(stereo), hoa);
    for (unsigned c = 0; c < 2; ++c) {
        auto expected = normal.planes[c];
        expected[1] = c ? .5f : 0;
        expected[2] = c ? -.125f : 0;
        check(mixed.planes[c] == expected, "HOA decoding in gaps and direct signal in matched region");
    }
    // Fully covered HOA also renders on an identity-only speaker layout.
    hoa.elements[0].layout_mixes = {{0, 4, false, false, left, {{SignalId{1001}, 0, 2}}}};
    check(render(*renderer(left), hoa).planes[0] == std::vector<float>{2, -2, .5f, -1}, "full HOA replacement");
}

void smoothed_layout_mixes() {
    const auto stereo = make_layout(LayoutPreset::stereo);
    const SpeakerLayout swapped{stereo[1], stereo[0]}, left{stereo[0]};
    const std::vector<float> a{1, -1, 2, -2, 1, .75f, 1, -1}, b{1, 2, -1, 1, -1, 1, 1, 2};
    const std::vector<LayoutMix> mixes{
        {0, 2, false, false, stereo, {{voice, 0, .25}, {voice, 0, .75}, {drum, 1, -1}}},
        {2, 4, false, false, swapped, {{voice, 0, .5}, {drum, 1, -1}}},
        {4, 5, true, false, left, {}},
        {5, 6, false, false, left, {{drum, 0, 4}}},
        {6, 8, false, false, stereo, {{voice, 0, 1}, {drum, 1, -1}}}};
    // At sample 2 the old sends decay from +/-.75 as the new sends start.
    // Sample 4 fades every send, including the omitted right bus. Sample 5
    // uses the original bed and the next interval starts with a cold matrix.
    constexpr float l[]{.5f, -.75f, 1.25f, -1.125f, .46875f, .75f, .5f, -.75f};
    constexpr float r[]{-.5f, -1.5f, .875f, -.9375f, .28125f, 0, -.5f, -1.5f};
    auto session = renderer(swapped);
    const auto part = [&](unsigned start, unsigned count) {
        SceneFrameData data{{7, 48000, start, count, {}},
                            {{voice, {a.begin() + start, a.begin() + start + count}},
                             {drum, {b.begin() + start, b.begin() + start + count}}},
                            {{kit, DirectSpeakers{left, {voice}}}}, {}};
        if (start % 2) std::ranges::reverse(data.planes);
        for (auto mix : mixes) {
            if (mix.begin >= start + count || mix.end <= start) continue;
            mix.begin = std::max(mix.begin, start) - start;
            mix.end = std::min(mix.end, start + count) - start;
            data.elements[0].layout_mixes.push_back(std::move(mix));
        }
        const auto input = SceneFrame::create(data, {{kit, .5}});
        check(bool(input), "smoothed layout intervals");
        const auto got = session->process(*input.frame);
        check(got.audio && std::ranges::equal(got.audio->planes[0], std::span(r).subspan(start, count)) &&
              std::ranges::equal(got.audio->planes[1], std::span(l).subspan(start, count)),
              "matrix smoothing follows signals and installed outputs through reordered intervals");
    };
    part(0, 8);
    session->reset(7);
    for (unsigned i = 0; i < 8; ++i) part(i, 1);
}

void layout_mix_history() {
    const auto stereo = make_layout(LayoutPreset::stereo);
    const DirectSpeakers bed{{stereo[0]}, {voice}};
    const HoaScene hoa{{hoa_acn_component(voice, 0)}};
    SceneFrameData data{{7, 48000, 0, 1, {}}, {{voice, {1}}, {drum, {1}}},
                        {{kit, bed, {{0, 1, false, false, stereo, {{voice, 0, 1}}}}},
                         {singer, hoa, {{0, 1, false, false, stereo, {{voice, 0, -.5}, {drum, 1, 1}}}}}}, {}};
    auto live = renderer(stereo);
    // Both elements use the same signal and output. The instantaneous
    // coefficients seed separate filters before the common output gain.
    const auto initial = SceneFrame::create(data, {}, {{2, .25}});
    check(bool(initial), "instantaneous bed and HOA mix");
    const auto first = live->process(*initial.frame);
    check(first.audio && first.audio->planes[0][0] == .125f && first.audio->planes[1][0] == .25f,
          "shared signal in two matrices");
    ++data.info.start_sample;
    std::ranges::reverse(data.elements);
    for (auto& element : data.elements) element.layout_mixes[0].terms.clear();
    data.planes.pop_back(); // Drop the raw drum plane for one frame.
    const ObjectSmoothing both{{kit, .5}, {singer, .75}};
    // A silent signal can mask overflow on a repeated route. Reject the
    // coefficient sum without poisoning the next frame's decay.
    auto overflow = data;
    overflow.planes[0].samples[0] = 0;
    overflow.elements[0].layout_mixes[0].terms.assign(2, LayoutMixTerm{voice, 0, 1e308});
    for (const auto& mode : {ObjectSmoothing{}, both}) {
        const auto silent = SceneFrame::create(overflow, mode);
        check(bool(silent), "finite individual terms");
        check(live->process(*silent.frame).error == RenderError::numeric_overflow, "repeat route overflow");
    }
    auto broken = data;
    broken.elements.push_back({ElementId{99}, DirectSpeakers{{{SpeakerRole::side_left, {}, 0}}, {voice}}});
    const auto bad = SceneFrame::create(broken, both);
    check(bool(bad), "late routing failure after matrix selection");
    const auto failed = live->process(*bad.frame);
    check(failed.error == RenderError::missing_speaker && !failed.audio, "reject unmapped final bed");

    const auto step = [&](float expected, const ObjectSmoothing& smoothing, GainHistoryResets resets = {}) {
        const auto input = SceneFrame::create(data, smoothing, {}, std::move(resets));
        check(bool(input), "bed and HOA smoothing history");
        const auto out = live->process(*input.frame);
        check(out.audio && out.audio->planes[0][0] == expected && out.audio->planes[1][0] == 0,
              "matrix history by element and signal after retry, reset or absence");
        ++data.info.start_sample;
    };
    step(.125f, both); // Retry: .5 - .375.
    live = live->clone(++data.info.epoch);
    check(bool(live), "clone with two matrix histories");
    data.planes.push_back({drum, {1}});
    step(-.28125f, both, {kit}); // Only the HOA decay survives the reset.
    data.elements.erase(data.elements.begin());
    data.elements[0].layout_mixes[0].terms = {{voice, 0, 1}};
    step(.5f, {{kit, .5}});
    data.elements.push_back({singer, hoa, {{0, 1, false, false, stereo, {{voice, 0, 1}}}}});
    step(1.f, both); // .75 from the bed and .25 from the returning HOA.
}

void point_snap_and_exclusion() {
    auto layout = make_layout(LayoutPreset::surround_5_1);
    layout[4].position = PolarPosition{118, 10, 2.5};
    auto session = renderer(layout);
    const auto pan = [&](double azimuth, double elevation, double aperture, SpeakerLayout excluded = {}) {
        session->reset(7);
        const ObjectState state{*to_cartesian({azimuth, elevation, 4})};
        auto data = point(0, 1, PhysicalRamp{0, 0, state, state});
        data.elements[0].point_controls = PointControls{aperture, false, std::move(excluded), {}};
        return render(*session, data).planes;
    };
    // The installed surround is about 4.2 degrees away in 3D. Its
    // nominal direction and either single-axis distance give different cuts.
    const auto free = pan(115, 7, 0);
    check(free[4][0] < 1 && pan(115, 7, 8) == free, "outside the half aperture");
    close(pan(115, 7, 10)[4][0], 1, 1e-6, "snap to installed direction");
    close(pan(15, 0, 32)[2][0], 1, 1e-6, "centre wins equal-distance snap");
    close(pan(5, 0, 52, {layout[2]})[0][0], 1, 1e-6, "nearest eligible speaker in the cap");

    // Exclude the centre after it has accumulated gain. The centre's
    // power splits between the front pair and its old gain vanishes.
    session->reset(7);
    const ObjectState centre{{0, 1, 0}};
    const auto step = [&](int at, SpeakerLayout excluded, double pair, double middle) {
        auto data = point(at, 1, PhysicalRamp{at, at, centre, centre});
        if (!excluded.empty()) data.elements[0].point_controls = PointControls{0, false, std::move(excluded), {}};
        const auto input = SceneFrame::create(data, {{singer, .5}});
        check(bool(input), "controlled point frame");
        const auto out = session->process(*input.frame);
        check(bool(out.audio), "controlled point render");
        for (unsigned c = 0; c < layout.size(); ++c)
            close(out.audio->planes[c][0], c < 2 ? pair : c == 2 ? middle : 0, 1e-6, "exclusion and gain history");
    };
    step(0, {}, 0, .5);
    step(1, {layout[2]}, std::sqrt(.125), 0);
    step(2, {layout[0], layout[1], layout[2], layout[4], layout[5]}, 0, 0);
    step(3, {}, 0, .5);
}

void point_spread_segments() {
    auto session = renderer(seven_one_four_target());
    const auto adm = [&](double azimuth, double width, double height) {
        session->reset(7);
        const AdmPolarState state{azimuth, 20, 1, .625, {width, height, 0}};
        return render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state})).planes;
    };
    const auto plain = adm(176, 0, 0), extent = adm(176, 27, 21);
    // A 27-degree arc at elevation 20 has three 9-degree cells. The
    // last centre crosses the rear seam. Each cell uses a circular cap.
    const auto a = adm(167, 21, 21), b = adm(176, 21, 21), c = adm(-175, 21, 21);
    const ObjectState state{*to_cartesian({176, 20, 3}), .625};
    auto data = point(-2, 6, PhysicalRamp{-2, -2, state, state});
    data.planes[0].samples = {-1, .5f, -1, .25f, -.5f, 1};
    for (bool arc : {false, true}) {
        session->reset(7);
        data.elements[0].point_controls = PointControls{0, arc, {}, {{1, 3, 27, 21}, {4, 5, 27, 21}}};
        const auto out = render(*session, data);
        for (std::size_t ch = 0; ch < out.planes.size(); ++ch) {
            const double cap = std::hypot(a[ch][0], b[ch][0], c[ch][0]) / std::sqrt(3.);
            for (unsigned n = 0; n < 6; ++n) {
                const bool active = n == 1 || n == 2 || n == 4;
                const double gain = !active ? plain[ch][0] : arc ? cap : extent[ch][0];
                close(out.planes[ch][n], gain * data.planes[0].samples[n], 2e-6, "segmented physical spread");
            }
        }
    }
}

void psr_motion() {
    auto setup = EarRenderer::create(seven_one_four_target(), 48000, 7, {.psr_auto = true});
    check(bool(setup.renderer), "PSR renderer");
    // Uncontrolled physical points can switch to an ADM update within
    // the same frame. A point has no spread to integrate ahead.
    const ObjectState physical{{0, 1, 0}};
    const AdmPolarState adm{30, 0, 1};
    auto mixed = point(0, 2, PhysicalRamp{0, 0, physical, physical});
    std::get<MonoObject>(mixed.elements[0].content).updates.emplace_back(AdmPolarRamp{1, 1, adm, adm});
    const auto transition = render(*setup.renderer, mixed);
    close(transition.planes[2][0], 1, 1e-6, "PSR centre point before ADM update");
    close(transition.planes[0][1], 1, 1e-6, "ADM front left following PSR point");
    // A later crossing through the listener must not mask the current
    // sample's gain overflow when evaluating two cap centres together.
    PhysicalRamp crossing{0, 2, {{0, 1, .1}, 1e100}, {{0, -1, -.1}, 1}};
    for (const auto error : {RenderError::numeric_overflow, RenderError::undefined_physical_direction}) {
        setup.renderer->reset(7);
        auto scene = point(0, 3, crossing);
        scene.elements[0].point_controls = PointControls{0, true, {}, {{0, 3, 15, 20}}};
        rejects(*setup.renderer, scene, error);
        crossing.first.gain = 1;
    }
    // Element order wins even if the second object fails at sample 0 and
    // the first reaches the listener much later on their shared path.
    auto pair = [&](double height, double gain) {
        PhysicalRamp ramp{0, 32, {{0, 1, 0}, 1}, {{0, -1, height}, 1}};
        auto data = point(0, 33, ramp);
        ramp.first.gain = gain;
        data.elements.push_back({kit, MonoObject{voice, ramp, {}}});
        for (auto& element : data.elements)
            element.point_controls = PointControls{0, true, {}, {{0, 33, 60, 90}}};
        auto result = SceneFrame::create(data, {{singer, .9}, {kit, .8}});
        check(bool(result), "shared PSR motion with independent smoothing");
        return result.frame;
    };
    const auto first = setup.renderer->process(*pair(0, 1e100));
    check(!first.audio && first.error == RenderError::undefined_physical_direction && first.element == singer,
          "first PSR object reports the later crossing");
    const auto second = setup.renderer->process(*pair(.25, 1e100));
    check(!second.audio && second.error == RenderError::numeric_overflow && second.element == kit,
          "second PSR object reports its own overflow");
    const auto retry = setup.renderer->process(*pair(.25, .5));
    setup.renderer->reset(7);
    const auto fresh = setup.renderer->process(*pair(.25, .5));
    check(retry.audio && fresh.audio && retry.audio->planes == fresh.audio->planes,
          "failed PSR objects leave the clock and smoothing histories intact");
    auto sample = [&](PhysicalRamp ramp, bool arc, std::int64_t at, std::uint32_t count) {
        setup.renderer->reset(7);
        auto data = point(at, count, ramp);
        data.elements[0].point_controls = PointControls{0, arc, {}, {{0, count, 0, 150}}};
        return render(*setup.renderer, data).planes;
    };
    for (bool arc : {false, true}) {
        for (double z : {-1., 1.}) {
            const PhysicalRamp path{0, 2, {{-1e-9, 4e-9, z}, 1}, {{1e-9, -4e-9, z}, 1}};
            const auto through = sample(path, arc, 0, 3);
            const auto centre = sample(path, arc, 1, 1);
            for (std::size_t i = 0; i < through.size(); ++i) {
                close(through[i][0], through[i][1], 1e-6, "spread approaches pole");
                close(through[i][1], through[i][2], 1e-6, "spread leaves pole");
                check(through[i][1] == centre[i][0], "pole orientation survives partition");
            }
        }
    }

    const PhysicalRamp fade{0, 47, {{1, 1, .125}, .125}, {{1, 1, .125}, 2}};
    auto data = point(0, 48, fade);
    auto& source = data.elements.front();
    source.point_controls = PointControls{0, true, {}, {{0, 13, 47, 150}, {13, 48, 75, 30}}};
    source.point_geometry = PointGeometry{{}, {{0, 27, 2, 3}, {27, 48, .25, 1}}};
    setup.renderer->reset(7);
    const auto all = render(*setup.renderer, data);
    // A clone starts with a fresh calculator. Evaluate each instantaneous
    // reference without reusing powers computed during the full ramp.
    for (unsigned i : {0u, 5u, 12u, 13u, 22u, 26u, 27u, 45u, 47u}) {
        const auto state = sample_physical(fade, i);
        auto single = point(i, 1, PhysicalRamp{i, i, state, state});
        auto spread = source.point_controls->spreads[i >= 13];
        auto radius = source.point_geometry->radii[i >= 27];
        spread.begin = radius.begin = 0;
        spread.end = radius.end = 1;
        single.elements[0].point_controls = PointControls{0, true, {}, {spread}};
        single.elements[0].point_geometry = PointGeometry{{}, {radius}};
        auto reference = setup.renderer->clone(7);
        check(bool(reference), "PSR reference clone");
        reference->reset(7);
        const auto one = render(*reference, single);
        for (std::size_t c = 0; c < all.planes.size(); ++c)
            check(one.planes[c][0] == all.planes[c][i], "PSR fade across control segments");
    }
}

void psr_shared_direction() {
    const auto layout = make_layout(LayoutPreset::surround_5_1);
    auto setup = EarRenderer::create(layout, 48000, 7, {.psr_5_1 = true});
    check(bool(setup.renderer), "shared PSR direction");
    const ObjectState a{{0, 1, 0}}, b{{0, 1, 0}, .25};
    const auto step = [&](int at, SpeakerLayout first, SpeakerLayout second, double radius,
                          double pair, double centre) {
        auto data = point(at, 1, PhysicalRamp{at, at, a, a});
        data.elements.push_back({kit, MonoObject{voice, PhysicalRamp{at, at, b, b}, {}}});
        data.elements[0].point_controls = PointControls{0, false, std::move(first), {}};
        data.elements[1].point_controls = PointControls{0, false, std::move(second), {}};
        data.elements[1].point_geometry = PointGeometry{{}, {{0, 1, radius, radius}}};
        if (at == 1) std::ranges::reverse(data.elements);
        const auto input = SceneFrame::create(data, {{singer, .5}, {kit, .5}});
        check(bool(input), "coincident physical objects");
        const auto out = setup.renderer->process(*input.frame);
        check(bool(out.audio), "coincident PSR render");
        for (unsigned i = 0; i < layout.size(); ++i)
            close(out.audio->planes[i][0], i < 2 ? pair : i == 2 ? centre : 0, 1e-6,
                  "per-object PSR exclusion, attenuation and smoothing");
    };
    // Both objects point to centre. First redirect the louder one,
    // then suppress it and double the quieter one's radius. Releasing
    // the first object starts from silence while the other changes route.
    step(0, {layout[2]}, {}, 1, std::sqrt(.125), .125);
    step(1, {layout[0], layout[1], layout[2], layout[4], layout[5]}, {}, 2, 0, .125);
    step(2, {}, {layout[2]}, 1, .25 * std::sqrt(.125), .5);
}

void point_screen_mapping() {
    const auto layout = seven_one_four_target();
    // This offset Cartesian display spans [0,45] in azimuth. Its top
    // edge has z = 0.5 at horizontal distance hypot(.25,.5).
    auto session = renderer(layout, AdmCartesianScreen{1, -.25, .5, .25, .5});
    const double top = std::atan2(.5, std::hypot(.25, .5)) * 180 / std::numbers::pi;
    PointScreen reference{90, std::sqrt(3.)}; // +/-45 by +/-30 degrees.
    const auto compare = [&](double az, double el, double expected_az, double expected_el, double snap = 0.) {
        session->reset(7);
        const ObjectState state{*to_cartesian({az, el, 4})};
        auto data = point(0, 1, PhysicalRamp{0, 0, state, state});
        data.elements[0].point_geometry = PointGeometry{reference, {}};
        if (snap) data.elements[0].point_controls = PointControls{snap};
        const auto actual = render(*session, data);
        session->reset(7);
        const AdmPolarState target{expected_az, expected_el};
        const auto expected = render(*session, point(0, 1, AdmPolarRamp{0, 0, target, target}));
        for (std::size_t c = 0; c < layout.size(); ++c)
            close(actual.planes[c][0], expected.planes[c][0], 1e-6, "screen-linked point direction");
    };
    compare(22.5, 15, 33.75, .75 * top);
    compare(-45, 30, 0, top);
    compare(46, 15, 46, 15);
    compare(20, 31, 20, 31);
    session = renderer(layout, std::nullopt);
    compare(22.5, 15, 22.5, 15);
    // At the left edge (25 degrees), the nearer front left at 30 is
    // outside the display. A wider cap can reach the in-screen centre.
    session = renderer(layout, AdmPolarScreen{1, 5, 0, 1, 40});
    compare(45, 0, 25, 0, 16);
    compare(45, 0, 0, 0, 60);
    // The left speaker lies on the edge, its upper neighbour above it.
    session = renderer(layout, AdmPolarScreen{1.2, 0, 0, 1, 60});
    compare(45, 30, 30, 0, 60);
    reference = {180, 1};
    compare(90, 0, 30, 0);
}

void point_radius_and_spread() {
    const auto layout = seven_one_four_target();
    auto session = renderer(layout);
    const auto adm = [&](double az, double distance, double diameter) {
        session->reset(7);
        const AdmPolarState state{az, 12, distance, .75, {diameter, diameter, 0}};
        return render(*session, point(0, 1, AdmPolarRamp{0, 0, state, state})).planes;
    };
    const auto plain = adm(15, 1, 0), origin = adm(15, 0, 0);
    // A 16-degree arc has two cell centres. At radius 2 their unit
    // distance gains halve. The near endpoint widens each cell separately.
    const auto a = adm(11, 1, 14), b = adm(19, 1, 14);
    const auto near_a = adm(11, .35, 14), near_b = adm(19, .35, 14);
    const ObjectState state{*to_cartesian({15, 12, 4}), .75};
    auto data = point(-3, 8, PhysicalRamp{-3, -3, state, state});
    data.planes[0].samples = {1, -.5f, 1, -.25f, 1, -1, .5f, 1};
    auto& element = data.elements[0];
    element.point_controls = PointControls{0, true, {}, {{1, 5, 16, 14}}};
    element.point_geometry = PointGeometry{{}, {{2, 4, .35, 2}, {5, 7, 0, 0}}};
    element.layout_mixes = {{3, 6, true, false, {layout[0]}, {{voice, 0, -.5}}}};
    const auto input = SceneFrame::create(data, {{singer, .5}});
    check(bool(input), "point with radius and spread");
    session->reset(7);
    const auto out = session->process(*input.frame);
    check(bool(out.audio), "render point with radius and spread");
    for (std::size_t c = 0; c < layout.size(); ++c) {
        const double unit = std::hypot(a[c][0], b[c][0]) / std::sqrt(2.);
        const double inner = std::hypot(near_a[c][0], near_b[c][0]) / std::sqrt(2.);
        const double mixed = std::hypot(inner, .5 * unit) / std::sqrt(2.);
        const double row = c == 0 ? -.5 : 0;
        const double targets[]{plain[c][0], unit, mixed, row, row, row, origin[c][0], plain[c][0]};
        double gain = 0;
        for (std::size_t i = 0; i < std::size(targets); ++i) {
            gain = .5 * (gain + targets[i]);
            close(out.audio->planes[c][i], gain * data.planes[0].samples[i], 1e-6, "smoothed radial and matrix gains");
        }
    }

    // The two endpoint amplitudes are 1 and 1/2 even at a scale where
    // squaring the attenuation alone would underflow.
    const ObjectState centre{{0, 1, 0}, 1e200};
    auto scaled = point(0, 1, PhysicalRamp{0, 0, centre, centre});
    scaled.elements[0].point_geometry = PointGeometry{{}, {{0, 1, 1e200, 2e200}}};
    session->reset(7);
    close(render(*session, scaled).planes[2][0], std::sqrt(.625), 1e-6, "radial scale invariance");
}

void physical_layout_mixes() {
    constexpr std::int64_t at = (INT64_C(1) << 53) + 13;
    const auto layout = make_layout(LayoutPreset::surround_5_1);
    const auto left = *to_cartesian({30, 0, 1}), right = *to_cartesian({-30, 0, 1});
    auto source = point(at, 11, PhysicalRamp{at, at + 4, {left, .5}, {right, 1.5}});
    source.planes[0].samples = {1, -1, .5f, 1, 0, 1, -1, 1, .25f, .5f, 1};
    auto& object = std::get<MonoObject>(source.elements[0].content);
    object.updates = {PhysicalRamp{at + 5, at + 9, {right, .25}, {left, .75}}};
    // The first row order starts at Ls. The stereo-only candidate misses
    // sample 2, and the second motion starts inside a matched interval.
    source.elements[0].layout_mixes = {
        {1, 2, false, false, {layout[4], layout[5], layout[2], layout[1], layout[0]},
            {{voice, 0, -.5}, {voice, 4, .75}, {voice, 4, -.25}}},
        {2, 3, false, false, make_layout(LayoutPreset::stereo), {{voice, 0, 4}}},
        {3, 6, true, false, {layout[1]}, {{voice, 0, -.5}}},
        {6, 7, true, false, {layout[0]}, {{voice, 0, .25}}},
        {8, 9, true, false, {layout[0]}, {}}};
    const ObjectState second{right, .25};
    source.elements.push_back({kit, MonoObject{voice, PhysicalRamp{at, at, second, second}, {}}});
    // The bed is routed first. Its empty full-band bus leaves only its LFE,
    // while both objects still share the original voice plane.
    source.planes.push_back({drum, std::vector<float>(11, .125f)});
    const DirectSpeakers bed{{layout[0], layout[3]}, {drum, drum}};
    source.elements.insert(source.elements.begin(), {ElementId{70}, bed, {{0, 11, true, false, {layout[0]}, {}}}});

    // The two midpoints hit C with gains 1 and .5. All other positions
    // heard directly are installed speaker directions. Targets in L,R,C,LFE,Ls,Rs order.
    constexpr double targets[][6]{{.5}, {.5, 0, 0, 0, -.5}, {0, 0, 1}, {0, -.5}, {0, -.5},
                                  {0, -.5}, {.25}, {0, 0, .5}, {}, {.75}, {.75}};
    auto reordered = layout;
    std::rotate(reordered.begin(), reordered.begin() + 3, reordered.end());
    for (bool smooth : {false, true}) {
        const auto input = SceneFrame::create(source, smooth ? ObjectSmoothing{{singer, .5}, {kit, .75}}
                                                              : ObjectSmoothing{});
        check(bool(input), "physical layout mix with staggered updates");
        const auto out = renderer(reordered)->process(*input.frame);
        check(bool(out.audio), "render physical matrix to reordered 5.1");
        for (unsigned ch = 0; ch < 6; ++ch) {
            double gain = 0;
            for (unsigned i = 0; i < std::size(targets); ++i) {
                gain = smooth ? .5 * (gain + targets[i][ch]) : targets[i][ch];
                const double other = ch != 1 ? 0 : .25 * (smooth ? 1 - std::pow(.75, i + 1) : 1);
                const double bass = ch == 3 ? .125 : 0;
                close(out.audio->planes[(ch + 3) % 6][i], source.planes[0].samples[i] * (gain + other) + bass,
                      1e-6, "one gain history for panned and matrix targets, independent shared source");
            }
        }
    }
}

void physical_mix_transitions() {
    const auto stereo = make_layout(LayoutPreset::stereo);
    const ObjectState left{*to_cartesian({30, 0, 1})}, right{*to_cartesian({-30, 0, 1})};
    auto live = renderer(stereo);
    render(*live, point(-1, 1, PhysicalRamp{-1, -1, left, left}));
    // A complete matrix supplies the direction even at the origin.
    auto data = point(0, 1, PhysicalRamp{0, 0, {}, {}});
    data.elements[0].layout_mixes = {{0, 1, false, false, stereo, {{voice, 1, -.5}}}};
    auto broken = data;
    broken.elements.push_back({kit, DirectSpeakers{{{SpeakerRole::side_left, {}, 0}}, {voice}}});
    const auto process = [&](const SceneFrameData& d) {
        const auto input = SceneFrame::create(d, {{singer, .5}});
        check(bool(input), "physical object with a matrix target");
        return live->process(*input.frame);
    };
    const auto failed = process(broken);
    check(failed.error == RenderError::missing_speaker && !failed.audio, "failure after physical mix");
    const auto retry = process(data);
    check(retry.audio && retry.audio->planes[0][0] == .5f && retry.audio->planes[1][0] == -.25f,
          "retry starts from the last accepted pan");
    live = live->clone(11);
    check(bool(live), "physical mix checkpoint");
    auto next = point(1, 1, PhysicalRamp{1, 1, right, right});
    next.info.epoch = 11;
    const auto resumed = process(next);
    check(resumed.audio && resumed.audio->planes[0][0] == .25f && resumed.audio->planes[1][0] == .375f,
          "pan resumes the cloned matrix gains");
    live->reset(7);
    render(*live, data);
    next.info.epoch = 7;
    const auto seeded = process(next);
    check(seeded.audio && seeded.audio->planes[0][0] == 0 && seeded.audio->planes[1][0] == .25f,
          "instantaneous matrix seeds the next smoothed pan");
}

void physical_mix_admission() {
    const ObjectState front{{0, 1, 0}, .5};
    const auto base = point(0, 4, PhysicalRamp{0, 0, front, front});
    const auto reject_mix = [](SceneFrameData data, SignalId input = voice) {
        check(bool(SceneFrame::create(data)), "valid standalone point");
        data.elements[0].layout_mixes = {{0, 4, false, false, make_layout(LayoutPreset::stereo),
                                         {{voice, 0, 1}, {input, 1, -1}}}};
        check(SceneFrame::create(data).error == FrameError::invalid_layout_mix, "invalid point matrix");
    };
    auto foreign = base;
    foreign.planes.push_back({drum, {1, 0, 0, 0}});
    reject_mix(foreign, drum);
    auto gained = base;
    std::get<MonoObject>(gained.elements[0].content).iamf_gains = {{{0, 4, {IamfCurveShape::step, -6}}}};
    reject_mix(gained);
    reject_mix(point(0, 4, AdmPolarRamp{0, 0, {}, {}}));
    auto mixed = base;
    std::get<MonoObject>(mixed.elements[0].content).updates = {AdmCartesianRamp{2, 2, {}, {}}};
    reject_mix(mixed);
}

void layout_mix_heights() {
    using enum SpeakerRole;
    const SpeakerLayout high{{top_front_left, PolarPosition{45, 45, 1}, 0}};
    const SpeakerLayout top{{top_front_left, PolarPosition{45, 60, 1}, 0}};
    const SpeakerLayout middle{{top_middle_left, PolarPosition{90, 45, 1}, 0}};
    const auto base = make_layout(LayoutPreset::stereo);
    SceneFrameData data{{7, 48000, 0, 1, {}}, {{voice, {1}}}, {{kit, DirectSpeakers{base, {voice, voice}}, {
        {0, 1, true, false, high, {{voice, 0, 1}}},
        {0, 1, true, false, top, {{voice, 0, -1}}},
        {0, 1, true, false, middle, {{voice, 0, .5}}}}}}, {}};
    for (int order = 0; order < 2; ++order) {
        auto front = make_layout(LayoutPreset::itu_2_5_0);
        check(render(*renderer(front), data).planes[6][0] == 1, "prefer high front on the standard bus");
        front[6].position = PolarPosition{45, 60, 1};
        front[7].position = PolarPosition{-45, 60, 1};
        check(render(*renderer(front), data).planes[6][0] == -1, "60 degree top has separate identity");
        const auto side = make_layout(LayoutPreset::surround_5_1_2_top_side);
        check(render(*renderer(side), data).planes[6][0] == .5f, "middle pair on a top-side bus");
        std::ranges::reverse(data.elements[0].layout_mixes);
    }
}

void layout_mix_delay() {
    const auto layout = make_layout(LayoutPreset::stereo);
    auto session = decorrelating(layout);
    SceneFrameData data{{7, 48000, 0, 2, {}}, {{voice, {2, -4}}},
                        {{kit, DirectSpeakers{{layout[0]}, {voice}},
                          {{0, 2, false, false, layout, {{voice, 1, std::numeric_limits<float>::max()}}}}}}, {}};
    rejects(*session, data, RenderError::numeric_overflow);
    data.elements[0].layout_mixes[0].terms[0].gain = -.5;
    const auto input = SceneFrame::create(data, {}, {{2, .25}});
    check(bool(input) && session->process(*input.frame).audio.has_value(), "retry matrix at same clock");
    auto tail = session->flush();
    const auto offset = session->delay_samples() - 2;
    check(tail.audio && tail.audio->planes[1][offset] == -.25f && tail.audio->planes[1][offset + 1] == .5f &&
          tail.audio->planes[0] == std::vector<float>(session->tail_samples()), "output gain precedes direct delay");
}

struct HoaTarget {
    const char* name;
    SpeakerLayout layout;
    const double (*weighted)[ear_hoa::components];
    const double (*ear)[ear_hoa::components];
};

std::vector<HoaTarget> hoa_targets() {
    return {{"2.0", make_layout(LayoutPreset::stereo), ear_hoa::stereo_weighted, ear_hoa::stereo_ear},
            {"5.1", make_layout(LayoutPreset::surround_5_1), ear_hoa::five_one_weighted, ear_hoa::five_one_ear},
            {"5.1.4", five_one_four_target(), ear_hoa::five_one_four_weighted, ear_hoa::five_one_four_ear},
            {"7.1.4", seven_one_four_target(), ear_hoa::seven_one_four_weighted, ear_hoa::seven_one_four_ear},
            {"9.1.6", nine_one_six_target(), ear_hoa::nine_one_six_weighted, ear_hoa::nine_one_six_ear}};
}

// Third-order SN3D components excited one at a time, an impulse each at its
// own sample, give the decode matrix column by column: equal to Python EAR's
// AllRAD design over the same quadrature, and within 4e-4 of EAR's own design
// over its 5200-point spherical design. LFE outputs stay silent.
void hoa_ear_reference() {
    std::cout << "target | max |D - EAR over this quadrature| | max |D - EAR's own design|\n";
    for (const auto& target : hoa_targets()) {
        auto session = renderer(target.layout);
        check(session->supports_hoa(), "HOA decodes on the object targets");
        std::vector<std::vector<float>> impulses(ear_hoa::components, std::vector<float>(ear_hoa::components));
        for (std::size_t k = 0; k < ear_hoa::components; ++k) impulses[k][k] = 1;
        const auto out = render(*session, hoa_scene(impulses));
        double same = 0, own = 0;
        for (std::size_t c = 0; c < target.layout.size(); ++c)
            for (std::size_t k = 0; k < ear_hoa::components; ++k) {
                same = std::max(same, std::abs(out.planes[c][k] - target.weighted[c][k]));
                own = std::max(own, std::abs(out.planes[c][k] - target.ear[c][k]));
                if (target.layout[c].role == SpeakerRole::lfe) check(out.planes[c][k] == 0, "HOA leaves the LFE silent");
            }
        std::cout << target.name << " | " << same << " | " << own << '\n';
        check(same <= 1e-6, "HOA decode matrix equals Python EAR's design over the same quadrature");
        check(own <= 4e-4, "HOA decode matrix close to Python EAR's own design");
    }
}

// The decoded first-order components point where their spherical harmonics
// do: W plays in phase on every loudspeaker, Y positive on the left and
// negative on the right, X positive at the front and negative at the back,
// Z positive at the top layer and negative at ear height. A third-order plane
// wave from each loudspeaker's direction (AmbiX closed forms) plays loudest
// on that loudspeaker, a mirrored one on the mirrored loudspeaker with the
// same gains, and the same scene in N3D or FuMa signals plays the same. An
// IAMF gain of -6 dB scales the output, and the component order of the
// element does not matter. Targets without object panning refuse HOA.
// Each scene of a test from sample 0 again.
RenderedAudio render_again(EarRenderer& renderer, const SceneFrameData& data) {
    renderer.reset(7);
    return render(renderer, data);
}

void hoa_nfc_response() {
    constexpr double reference = .5, playback = 2;
    constexpr std::uint32_t rate = 44100;
    // First-order H(s) = (s + c/Rref) / (s + c/Rplay). The bilinear
    // transform gives a direct term followed by a geometric sequence.
    const auto impulse = [](int n) {
        constexpr double a = 343. / (2 * rate * reference), b = 343. / (2 * rate * playback);
        if (n < 0) return 0.;
        if (!n) return (1 + a) / (1 + b);
        return 2 * (a - b) / ((1 + b) * (1 + b)) * std::pow((1 - b) / (1 + b), n - 1);
    };
    constexpr int length = 128;
    std::vector<std::vector<float>> signals(ear_hoa::components, std::vector<float>(length));
    signals[1][0] = 1;
    signals[3][7] = -.5f;
    signals[0][29] = .25f;
    auto input = hoa_scene(signals, HoaNormalization::sn3d,
                           {{{0, 1, {IamfCurveShape::step, -6}}, {1, length, {IamfCurveShape::step, 0}}}});
    input.info.sample_rate = rate;
    auto& hoa = std::get<HoaScene>(input.elements.front().content);
    for (const auto& target : hoa_targets()) {
        auto setup = EarRenderer::create(target.layout, rate, 7, {.hoa_playback_distance_m = playback});
        check(bool(setup.renderer), "HOA playback radius");
        auto& session = *setup.renderer;
        hoa.nfc_ref_dist = 0;
        const auto plain = render_again(session, input);
        hoa.nfc_ref_dist = playback;
        check(render_again(session, input).planes == plain.planes, "matching HOA radii preserve the ordinary decode");
        hoa.nfc_ref_dist = reference;
        const auto out = render_again(session, input);
        for (std::size_t c = 0; c < target.layout.size(); ++c) {
            const auto* d = target.weighted[c];
            for (int n = 0; n < length; ++n) {
                const double expected = d[1] * std::pow(10., -.3) * impulse(n) - d[3] * .5 * impulse(n - 7)
                                        + (n == 29 ? d[0] * .25 : 0.);
                close(out.planes[c][static_cast<std::size_t>(n)], expected, 1e-7,
                      "IAMF gain, NFC impulse and EAR AllRAD column");
            }
        }
        check(session.delay_samples() == 0 && session.pending_tail_samples() == 0 && !session.flush().audio,
              "NFC is causal and stops at the element boundary");
    }
}

void hoa_nfc_history() {
    const auto layout = make_layout(LayoutPreset::stereo);
    auto setup = EarRenderer::create(layout, 48000, 7, {.hoa_playback_distance_m = 2.});
    check(bool(setup.renderer), "HOA near-field renderer");
    auto& session = *setup.renderer;
    const auto dipole = [](std::int64_t start, std::uint32_t length, float sample) {
        auto data = hoa_scene({std::vector<float>(length)});
        data.info.start_sample = start;
        data.planes.front().samples.front() = sample;
        auto& scene = std::get<HoaScene>(data.elements.front().content);
        scene.nfc_ref_dist = .5;
        scene.components.front() = hoa_acn_component(data.planes.front().id, 1);
        return data;
    };
    const auto first = dipole(0, 3, 1);
    const auto rest = dipole(3, 15, 0);
    const auto whole = render(session, dipole(0, 18, 1));
    const auto prefix = render_again(session, first);
    auto copy = session.clone(8);
    check(bool(copy), "NFC checkpoint");
    auto bad = rest;
    bad.elements.push_back({kit, DirectSpeakers{{{SpeakerRole::centre, {}, 0}}, {bad.planes.front().id},
                                                SurroundReference::as_labelled, {}}});
    rejects(session, bad, RenderError::missing_speaker);
    rejects(session, dipole(3, 1, std::numeric_limits<float>::max()), RenderError::numeric_overflow);
    const auto suffix = render(session, rest);
    auto resumed = rest;
    resumed.info.epoch = 8;
    check(render(*copy, resumed).planes == suffix.planes, "checkpoint and retry preserve independent IIR state");
    for (std::size_t c = 0; c < layout.size(); ++c) {
        check(suffix.planes[c].front() != 0 &&
              std::ranges::equal(prefix.planes[c], std::span(whole.planes[c]).first(3)) &&
              std::ranges::equal(suffix.planes[c], std::span(whole.planes[c]).subspan(3)),
              "NFC split matches the complete nonzero response");
    }
    // Only the impulse at sample 0 is codec-valid. Across the intervening
    // padding its response must decay at the rate of the complete stream.
    auto trimmed = dipole(-1, 4, .5f);
    trimmed.planes.front().samples = {.5f, 1, 0, -.25f};
    trimmed.info.codec_valid = {1, 3};
    const auto head = render_again(session, trimmed);
    auto gap = dipole(3, 3, .25f);
    gap.info.codec_valid = {0, 0};
    render(session, gap);
    auto following = dipole(6, 12, .75f);
    following.info.codec_valid.begin = 1;
    const auto end = render(session, following);
    check(head.info.start_sample == -1 && head.info.sample_count == 4 &&
          head.info.codec_valid.begin == 1 && head.info.codec_valid.end == 3 &&
          end.info.start_sample == 6 && end.info.sample_count == 12 &&
          end.info.codec_valid.begin == 1 && !end.info.codec_valid.end, "NFC preserves the source clock and trim");
    for (std::size_t c = 0; c < layout.size(); ++c) {
        check(std::ranges::equal(std::span(head.planes[c]).subspan(1, 2), std::span(whole.planes[c]).first(2)) &&
              std::ranges::equal(std::span(end.planes[c]).subspan(1), std::span(whole.planes[c]).subspan(7)),
              "codec padding advances the NFC filter with silence");
    }
    const auto silent = render_again(session, rest).planes;
    check(silent == std::vector<std::vector<float>>(2, std::vector<float>(15)), "reset clears the NFC response");
    const auto new_component = [&](auto change) {
        render_again(session, first);
        auto next = rest;
        auto& element = next.elements.front();
        auto& hoa = std::get<HoaScene>(element.content);
        change(element.id, next.planes.front().id, hoa);
        check(render(session, next).planes == silent, "only a continuing HOA component inherits NFC history");
    };
    new_component([](auto& id, auto&, auto&) { id = kit; });
    new_component([](auto&, auto& signal, auto& hoa) { signal = hoa.components.front().signal = drum; });
    new_component([](auto&, auto&, auto& hoa) { hoa.components.front().degree = 1; });
    new_component([](auto&, auto&, auto& hoa) { hoa.components.front().order = 3; });
    new_component([](auto&, auto&, auto& hoa) { hoa.normalization = HoaNormalization::n3d; });
    new_component([](auto&, auto&, auto& hoa) { hoa.nfc_ref_dist = 1; });
    render_again(session, first);
    render(session, {{7, 48000, 3, 1, {}}, {}, {}, {}});
    check(render(session, dipole(4, 15, 0)).planes == silent, "an absent HOA element releases its filters");
}

void hoa_nfc_admission() {
    const auto layout = make_layout(LayoutPreset::stereo);
    for (double radius : {.099, 100.1, std::numeric_limits<double>::quiet_NaN()})
        check(EarRenderer::create(layout, 48000, 7, {.hoa_playback_distance_m = radius}).error ==
                  RenderError::unsupported_hoa, "invalid HOA playback radius");
    auto setup = EarRenderer::create(layout, 48000, 7, {.hoa_playback_distance_m = .1});
    check(bool(setup.renderer), "minimum playback radius");
    auto& session = *setup.renderer;
    auto input = hoa_scene({{1, -.2f, .5f}});
    auto& hoa = std::get<HoaScene>(input.elements.front().content);
    const auto plain = render(session, input);
    hoa.nfc_ref_dist = 100;
    rejects(*renderer(layout), input, RenderError::unsupported_hoa);
    check(render_again(session, input).planes == plain.planes, "zeroth order is independent of the radii");
    session.reset(7);
    hoa.nfc_ref_dist = .01;
    rejects(session, input, RenderError::unsupported_hoa);
    hoa.nfc_ref_dist = 1;
    hoa.components.front() = hoa_acn_component(input.planes.front().id, 73); // Order 8, null on stereo.
    rejects(session, input, RenderError::unsupported_hoa);
    hoa.components.front() = hoa_acn_component(input.planes.front().id, 80); // Order 8, degree 8.
    hoa.nfc_ref_dist = .1;
    const auto high = render(session, input);
    hoa.nfc_ref_dist = 0;
    check(high.planes[0][0] != 0 && render_again(session, input).planes == high.planes,
          "matching radii preserve higher-order support");
}

void hoa_vertical_projection() {
    auto vertical = hoa_scene({{1.0f}});
    auto& components = std::get<HoaScene>(vertical.elements.front().content).components;
    components.front() = hoa_acn_component(components.front().signal, 2);
    auto seven = make_layout(LayoutPreset::surround_7_1_2_top_side);
    seven.resize(8);
    for (const auto& layout : {make_layout(LayoutPreset::stereo), make_layout(LayoutPreset::surround_5_1),
                               seven, nine_one_target()}) {
        auto session = renderer(layout);
        const auto flat = render(*session, vertical);
        for (const auto& plane : flat.planes)
            check(plane[0] == 0, "flat layout must not amplify a vertical null");
    }
    // Compare the two layers at the same azimuth. With only top sides,
    // the vertical dipole can also project onto the front pair.
    for (const auto& layout : {five_one_four_target(), five_one_six_target(), nine_one_two_target()}) {
        auto raised = renderer(layout);
        const auto pcm = render(*raised, vertical);
        for (std::size_t i = 0; i < layout.size(); ++i) {
            if (!layout[i].position || layout[i].position->elevation <= 0) continue;
            check(pcm.planes[i][0] > 0, "upper speakers resolve vertical HOA");
            for (std::size_t j = 0; j < layout.size(); ++j) {
                const auto p = layout[j].position;
                if (p && p->elevation == 0 && p->azimuth == layout[i].position->azimuth)
                    check(pcm.planes[j][0] < 0, "lower speakers resolve opposite vertical HOA polarity");
            }
        }
    }
}

void hoa_directions_and_polarity() {
    for (const auto& target : hoa_targets()) {
        auto session = renderer(target.layout);
        std::vector<std::vector<float>> first(4, std::vector<float>(4));
        for (std::size_t k = 0; k < 4; ++k) first[k][k] = 1;
        const auto out = render_again(*session, hoa_scene(first));
        for (std::size_t c = 0; c < target.layout.size(); ++c) {
            const auto& speaker = target.layout[c];
            if (speaker.role == SpeakerRole::lfe) continue;
            const auto p = *speaker.position;
            check(out.planes[c][0] > 0, "W plays in phase");
            if (p.azimuth > 1 && p.azimuth < 179) check(out.planes[c][1] > 0, "Y positive on the left");
            if (p.azimuth < -1 && p.azimuth > -179) check(out.planes[c][1] < 0, "Y negative on the right");
            if (std::abs(p.azimuth) < 89) check(out.planes[c][3] > 0, "X positive at the front");
            if (std::abs(p.azimuth) > 91) check(out.planes[c][3] < 0, "X negative at the back");
            if (target.layout.size() > 6)
                check(p.elevation > 0 ? out.planes[c][2] > 0 : out.planes[c][2] < 0, "Z up at the top layer");
        }
        for (std::size_t s = 0; s < target.layout.size(); ++s) {
            if (target.layout[s].role == SpeakerRole::lfe) continue;
            const auto p = *target.layout[s].position;
            const auto wave = [&](double azimuth) {
                const auto y = ambix(azimuth, p.elevation);
                std::vector<std::vector<float>> signals(16, std::vector<float>(1));
                for (std::size_t k = 0; k < 16; ++k) signals[k][0] = static_cast<float>(y[k]);
                return render_again(*session, hoa_scene(signals));
            };
            const auto here = wave(p.azimuth), mirrored = wave(-p.azimuth);
            std::size_t loudest = 0;
            for (std::size_t c = 1; c < target.layout.size(); ++c)
                if (std::abs(here.planes[c][0]) > std::abs(here.planes[loudest][0])) loudest = c;
            check(loudest == s, "a plane wave plays loudest on the loudspeaker in its direction");
            for (std::size_t c = 0; c < target.layout.size(); ++c) {
                const auto q = target.layout[c].position;
                if (!q) continue;
                for (std::size_t m = 0; m < target.layout.size(); ++m) {
                    const auto r = target.layout[m].position;
                    if (r && target.layout[m].role != SpeakerRole::lfe && std::abs(r->azimuth + q->azimuth) < 1e-9 &&
                        std::abs(r->elevation - q->elevation) < 1e-9)
                        close(mirrored.planes[m][0], here.planes[c][0], 1e-6, "mirrored plane wave on mirrored loudspeakers");
                }
            }
        }
        // N3D and FuMa signals of the same sound field, an IAMF gain and a shuffled order.
        const auto y = ambix(70, 20);
        std::vector<std::vector<float>> sn3d(16, std::vector<float>(1)), n3d = sn3d, fuma(4, std::vector<float>(1));
        constexpr double fuma_scale[4]{0.70710678118654752, 1, 1, 1};
        for (std::uint32_t k = 0; k < 16; ++k) {
            const auto n = static_cast<std::uint32_t>(std::sqrt(double(k)));
            sn3d[k][0] = static_cast<float>(y[k]);
            n3d[k][0] = static_cast<float>(y[k] * std::sqrt(2.0 * n + 1));
            if (k < 4) fuma[k][0] = static_cast<float>(y[k] * fuma_scale[k]);
        }
        const auto reference = render_again(*session, hoa_scene(sn3d));
        const auto as_n3d = render_again(*session, hoa_scene(n3d, HoaNormalization::n3d));
        std::vector<std::vector<float>> first_order(sn3d.begin(), sn3d.begin() + 4);
        const auto first_sn3d = render_again(*session, hoa_scene(first_order));
        const auto as_fuma = render_again(*session, hoa_scene(fuma, HoaNormalization::fuma));
        const auto quieter = render_again(*session, hoa_scene(sn3d, HoaNormalization::sn3d,
                                                        {{{0, 1, {IamfCurveShape::step, -6, -6, 0, 0}}}}));
        auto shuffled = hoa_scene(sn3d);
        auto& components = std::get<HoaScene>(shuffled.elements[0].content).components;
        std::reverse(components.begin(), components.end());
        const auto reordered = render_again(*session, shuffled);
        for (std::size_t c = 0; c < target.layout.size(); ++c) {
            close(as_n3d.planes[c][0], reference.planes[c][0], 1e-6, "N3D signals decode alike");
            close(as_fuma.planes[c][0], first_sn3d.planes[c][0], 1e-6, "FuMa signals decode alike");
            close(quieter.planes[c][0], reference.planes[c][0] * std::pow(10.0, -6 / 20.0), 1e-6, "IAMF gain");
            close(reordered.planes[c][0], reference.planes[c][0], 1e-6, "component order");
        }
    }
    // Without adaptation a custom target retains identity-only bed routing.
    auto custom = renderer({{SpeakerRole::custom, PolarPosition{45, 0, 1}, 7}});
    check(!custom->supports_objects() && !custom->supports_hoa(), "no HOA without object panning");
    rejects(*custom, hoa_scene({std::vector<float>(2, 1.0f)}), RenderError::unsupported_hoa);
}

int main() {
    try {
        custom_scene_geometry();
        custom_scene_motion();
        layout_mixes();
        smoothed_layout_mixes();
        layout_mix_history();
        point_snap_and_exclusion();
        point_spread_segments();
        psr_motion();
        psr_shared_direction();
        point_screen_mapping();
        point_radius_and_spread();
        physical_layout_mixes();
        physical_mix_transitions();
        physical_mix_admission();
        layout_mix_heights();
        layout_mix_delay();
        hoa_ear_reference();
        hoa_nfc_response();
        hoa_nfc_history();
        hoa_nfc_admission();
        hoa_vertical_projection();
        hoa_directions_and_polarity();
        identities();
        output_gain_targets();
        bed_surround_reference();
        bed_adaptation();
        adm_direct_ear_reference();
        wide_and_height_targets_ear_reference();
        cartesian_ear_reference();
        extent_ear_reference();
        distance_ear_reference();
        channel_lock_ear_reference();
        divergence_ear_reference();
        zone_exclusion_ear_reference();
        screen_ear_reference();
        diffuse_ear_reference();
        diffuse_lifecycle();
        decorrelation_tail_overflow();
        decorrelation_input_overflow();
        decorrelation_diffuse_input_overflow();
        periodic_zone_bounds();
        adm_direct_routing();
        adm_direct_mixing_and_lifecycle();
        adm_direct_failures();
        python_ear_reference();
        motion_and_updates();
        smoothing_lifecycle();
        shared_gain_history();
        output_gain_history();
        clone_lifecycle();
        split_equivalence();
        speaker_geometry();
        lifecycle();
        admission();
        layout_admission_at_installed_speakers();
        precise_ramp_samples();
        fractional_ramp_samples();
        std::cout << "Known-scene renderer PCM, timing, geometry and lifecycle passed\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
