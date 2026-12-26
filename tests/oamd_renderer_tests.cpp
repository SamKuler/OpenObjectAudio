// SPDX-License-Identifier: Apache-2.0
#include <ooa/oamd_renderer.hpp>
#include "../src/renderers/oamd_gains.hpp"
#include "fixtures/oamd_render_stream.hpp"
#ifdef OOA_TEST_ISF_HEADER
#include OOA_TEST_ISF_HEADER
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <random>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Error = OamdRenderError;
using Role = SpeakerRole;
using Layout = OamdLayout;
constexpr auto room_v1 = OamdRenderProfile::ooa_room_v1;
constexpr std::array profiles{OamdRenderer::profile, room_v1, OamdRenderProfile::ooa_isf_reference_v1};
constexpr OamdTargetScreen screen{{.20, 0, -.45}, .50, 1.10};
constexpr std::array presets{Layout::stereo,         Layout::surround_5_1,
                             Layout::surround_7_1,   Layout::surround_5_1_2_top_side,
                             Layout::surround_5_1_4, Layout::surround_7_1_2_top_side,
                             Layout::surround_7_1_4};
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x);                               \
    } while (false)

OamdFrame decode(OamdDecoder& decoder, std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    auto result = decoder.decode({bytes, 0, bytes.size() * 8});
    CHECK(result.error == OamdError::none);
    return std::move(result.frame);
}

OamdFrame decode(std::string_view hex) {
    OamdDecoder decoder;
    return decode(decoder, hex);
}

constexpr auto point = "010c5c001803c164a740804002500000";
constexpr auto centre_bed = "0011008628000c01e0b020b010708c0e1181c23038460708c0e1181c23038460708c014000";

using ooa::test::Stream;

std::unique_ptr<OamdRenderer> renderer(SpeakerLayout layout,
                                       OamdColdStart cold = OamdColdStart::silence_until_first_update,
                                       OamdRenderProfile profile = OamdRenderer::profile) {
    auto setup = OamdRenderer::create({std::move(layout), 48000, 7, screen, cold, {}, profile});
    CHECK(setup.error == Error::none && setup.renderer);
    CHECK(setup.renderer->render_profile() == profile);
    return std::move(setup.renderer);
}

void compare_planes(const JocBoundFrame& frame, SpeakerLayout canonical,
                    const std::vector<double>& expected, unsigned ramp_samples = 7,
                    OamdRenderProfile profile = OamdRenderer::profile, std::size_t slot = 0) {
    auto target = canonical;
    std::ranges::reverse(target);
    const auto processor = renderer(target, OamdColdStart::silence_until_first_update, profile);
    const auto result = processor->process(frame);
    CHECK(result.error == Error::none && result.audio);
    const auto& audio = *result.audio;
    CHECK(audio.info.start_sample == -577 && audio.info.sample_count == 1536 && audio.info.epoch == 7);
    CHECK(audio.planes.size() == expected.size());
    const auto pcm = frame.samples(frame.audio_owner->slots.at(slot).signal);
    CHECK(*std::ranges::max_element(pcm) > .01 && *std::ranges::min_element(pcm) < -.01);
    for (std::size_t c = 0; c < expected.size(); ++c) {
        const auto ch = expected.size() - 1 - c;
        CHECK(audio.layout[c].role == canonical[ch].role && audio.planes[c].size() == pcm.size());
        for (unsigned i = 0; i < pcm.size(); ++i) {
            const double ramp = std::clamp((static_cast<int>(i) - 576) / (1. + ramp_samples), 0., 1.);
            CHECK(std::abs(audio.planes[c][i] - pcm[i] * ramp * expected[ch]) < 2e-7);
        }
    }
}

void target_warp() {
    // Left wall at Y=15/62. The four payloads differ only in the two warp bits.
    constexpr std::array points{"0108540004403e01004002", "0108540004403e01004022",
                                "0108540004403e01004042", "0108540004403e01004062"};
    constexpr std::array stereo_trim{"0108540004403e010046040a3fc0", "0108540004403e010046240a3fc0",
                                     "0108540004403e010046440a3fc0", "0108540004403e010046640a3fc0"};
    constexpr auto five_one_family = [](Layout layout) {
        return layout == Layout::surround_5_1 || layout == Layout::surround_5_1_2_top_side ||
               layout == Layout::surround_5_1_4;
    };
    for (unsigned warp = 0; warp < points.size(); ++warp) {
        Stream stream;
        stream.submit(decode(points[warp]));
        const auto frame = stream.take(1536);
        for (auto preset : presets) {
            const auto layout = make_oamd_layout(preset);
            const double y = warp == 1 && five_one_family(preset) ? 30. / 62 : 15. / 62;
            const double angle = std::numbers::pi * y; // Side speaker at Y=0.5.
            std::vector<double> gains;
            for (const auto& speaker : layout) {
                double gain = 0;
                if (speaker.role == Role::front_left) gain = preset == Layout::stereo ? 1 : std::cos(angle);
                if (speaker.role == Role::surround_left || speaker.role == Role::side_left)
                    gain = std::sin(angle);
                gains.push_back(gain);
            }
            for (auto profile : {OamdRenderer::profile, room_v1})
                compare_planes(*frame, layout, gains, 0, profile);
        }
        CHECK(std::get<OamdTrim>(frame->updates.at(0).source->native.elements.at(1).data).warp_mode == warp);

        Stream stereo;
        stereo.submit(decode(stereo_trim[warp]));
        const auto trimmed = stereo.take(1536);
        // The two-speaker point gains alone cannot expose Y. The -6 dB surround trim can.
        const double direct_trim = std::pow(10., -6 * (30. / 62) / 20);
        compare_planes(*trimmed, make_oamd_layout(Layout::stereo), {direct_trim, 0}, 0);
        const auto& trim = std::get<OamdTrim>(trimmed->audio_owner->native.elements.at(1).data);
        CHECK(trim.warp_mode == warp && trim.configs.at(0).surround_db == -6.);
    }

    constexpr std::array beds{"121917c430000221084210842100200100", "121917c430000221084210842100201100"};
    constexpr std::array isf{"0620214000110842010008", "0620214000110842010088"};
    std::span<const OamdIsfMatrixView> matrices;
#ifdef OOA_TEST_ISF_HEADER
    matrices = etsi_ts103190::isf_matrices;
#endif
    for (const auto& pair : {beds, isf}) {
        Stream off, on;
        off.submit(decode(pair[0]));
        on.submit(decode(pair[1]));
        const auto a = off.take(1536), b = on.take(1536);
        const bool needs_matrix = std::holds_alternative<OamdIsfSlot>(b->audio_owner->native.program.slots[0]);
        for (auto preset : presets) {
            auto layout = make_oamd_layout(preset);
            std::ranges::reverse(layout);
            auto setup =
                OamdRenderer::create({layout, 48000, 7, screen, OamdColdStart::first_target, matrices});
            CHECK(setup.renderer);
            const auto result = setup.renderer->process(*b);
            if (five_one_family(preset) || (needs_matrix && matrices.empty())) {
                const auto expected = five_one_family(preset) ? Error::unsupported_warp : Error::missing_isf_matrix;
                CHECK(result.error == expected && !result.audio && result.diagnostic);
                CHECK(result.diagnostic->source == b->audio_owner && result.diagnostic->slot_index == 0);
                continue;
            }
            setup.renderer->reset(7);
            const auto plain = setup.renderer->process(*a);
            CHECK(result.audio && plain.audio && result.audio->planes == plain.audio->planes);
            CHECK(std::ranges::any_of(result.audio->planes.front(), [](float s) { return std::abs(s) > .01f; }));
        }
        CHECK(std::get<OamdTrim>(b->audio_owner->native.elements.at(1).data).warp_mode == 1);
    }
}

void extended_room_trim(Layout preset, unsigned trim_index = 8) {
    const auto layout = make_oamd_layout(preset);
    const bool wide = std::ranges::find(layout, Role::wide_left, &Speaker::role) != layout.end();
    const bool five = layout[4].role == Role::surround_left;
    // The same point at Y=15/62, with the warp bit off and on.
    for (const auto* packet : {"0108540004403e01004002", "0108540004403e01004022"}) {
        auto native = decode(packet);
        auto& trim = std::get<OamdTrim>(native.elements.at(1).data);
        trim.mode = OamdTrimMode::custom;
        trim.configs.assign(9, {OamdTrimMode::custom});
        trim.configs[trim_index].surround_db = -6;
        const double y = five && trim.warp_mode == 1 ? 30. / 62 : 15. / 62;
        const double amplitude = std::pow(10., -6 * (2 * y) / 20);
        const double angle = std::numbers::pi / 2 * y / (wide ? .2929 : .5);
        std::vector<double> expected(layout.size());
        expected[0] = amplitude * std::cos(angle);
        expected[wide ? 8 : 4] = amplitude * std::sin(angle);
        Stream stream;
        stream.submit(native);
        const auto frame = stream.take(1536);
        for (const auto profile : profiles) compare_planes(*frame, layout, expected, 0, profile);
    }
}

// One bound slot carries a signed impulse pair. Compare every sample in every
// (reversed) output plane, including the silent preroll and unused speakers.
void room_row(std::string_view packet, Layout preset, std::size_t slot,
              std::initializer_list<std::pair<Role, double>> sends) {
    Stream stream;
    stream.submit(decode(packet), 0, 0, 0, {}, JocSignalStatus::ok, slot);
    const auto frame = stream.take(1536);
    const auto pcm = frame->samples(frame->audio_owner->slots.at(slot).signal).subspan(577);
    CHECK(*std::ranges::min_element(pcm) < -.01 && *std::ranges::max_element(pcm) > .01);
    auto layout = make_oamd_layout(preset);
    std::vector<double> gains(layout.size());
    for (auto [role, gain] : sends) {
        auto it = std::ranges::find(layout, role, &Speaker::role);
        CHECK(it != layout.end());
        gains[it - layout.begin()] = gain;
    }
    compare_planes(*frame, layout, gains, 0, room_v1, slot);
}

void room_beds() {
    constexpr auto target = Layout::surround_5_1_4;
    constexpr auto m = std::numbers::sqrt2 / 2;
    constexpr auto off = "1e197fc436000221084210842108421084200100";
    constexpr auto warp = "1e197fc436000221084210842108421084201100";
    constexpr auto balance = "1e197fc4360002210842108421084210842402fe60f78000";
    constexpr auto trim = "1e197fc4360002210842108421084210842302fe1a3200";
    // B.10 label motion transports each nonzero Table 6 send. The two Tsl
    // sends converge to Tbl under warp. The wide label retains half-power.
    room_row(off, target, 10, {{Role::top_front_left, m}, {Role::top_rear_left, m}});
    room_row(warp, target, 10, {{Role::top_rear_left, 1}});
    room_row(warp, target, 8, {{Role::top_front_left, 1}});
    room_row(off, target, 14, {{Role::front_left, m}});
    room_row(warp, target, 14, {{Role::front_left, .61825621}, {Role::surround_left, .34316066}});
    room_row(balance, target, 2, {{Role::surround_left, m}, {Role::surround_right, m}});
    room_row(balance, target, 10, {{Role::top_front_left, std::sqrt(.75)}, {Role::top_rear_left, .5}});
    room_row(trim, target, 12, {{Role::top_rear_left, std::pow(10., -12. / 20)}});
    room_row(trim, Layout::surround_5_1, 12, {{Role::surround_left, m * std::pow(10., -3. / 20)}});
    room_row("021920042600022100200000", target, 0, {{Role::top_rear_left, std::pow(10., -1.5 / 20)}});
    // Two standard assignments carry Ls/Rs and Lb/Rb in different bed instances.
    room_row("06190604280002210840201100", target, 0, {{Role::surround_left, m}});
    room_row("061c204208085000044210804022", target, 0, {{Role::surround_left, 1}});
    // Both wides get global warp. Only Rw gets listener +.5 and surround -6 dB.
    constexpr auto override = "0219400426000221002412fe4a2fc000";
    room_row(override, target, 0, {{Role::front_left, .61825621}, {Role::surround_left, .34316066}});
    room_row(override, target, 1, {{Role::surround_right, m * std::pow(10., -.3)}});
    // Source -6 dB plus a +6 dB stereo centre trim restores the original signal.
    room_row("0019008426000294802302021fe000", Layout::stereo, 0, {{Role::front_left, m}, {Role::front_right, m}});
    room_row("021901842800029492902512fe7a30f78000", target, 1, {{Role::lfe, std::pow(10., -.3)}});
    room_row("021901842800029492902512fe7a30f78000", Layout::stereo, 1, {});
}

void room_lfe2_endpoint() {
    auto source = std::make_shared<JocBindingMetadata>();
    source->native = decode("021980842800029492902512fe7a30f78000");
    CHECK(std::get<OamdBedSlot>(source->native.program.slots.at(1)).speaker == OamdSpeaker::lfe2);
    CHECK(JocSceneBinding::check_topology(source->native, 1, true) == JocBindingStatus::unsupported_lfe_assignment);
    // The label and its source gain exist before a JOC row can be identified.
    const JocBoundUpdate event{source, 0, 0, 0, 0};
    for (auto preset : presets) {
        auto target = oamd_render::qualify(make_oamd_layout(preset));
        CHECK(target);
        target->profile = room_v1;
        oamd_render::Matrix rows;
        OamdRenderDiagnostic diagnostic;
        CHECK(oamd_render::endpoint(*target, screen, event, rows, diagnostic) == Error::none);
        for (std::size_t ch = 0; ch < target->layout.size(); ++ch) {
            const double gain = target->layout[ch].role == Role::lfe ? std::pow(10., -.3) : 0;
            CHECK(std::abs(rows.at(1).at(ch) - gain) < 1e-7);
        }
    }
}

void room_points() {
    constexpr auto target = Layout::surround_5_1_4;
    constexpr auto m = std::numbers::sqrt2 / 2;
    // EBU EAR AllocentricPanner on the balanced room point at -8/15 or +8/15 height.
    room_row("0108540004403d01004805fcc5cf00", target, 0,
             {{Role::front_left, .66787446}, {Role::surround_left, .74427396}});
    const std::initializer_list<std::pair<Role, double>> above{
        {Role::front_left, .44689524}, {Role::surround_left, .49801648},
        {Role::top_front_left, .74205965}, {Role::top_rear_left, .04014661}};
    room_row("0108540004403f01004805fcc5cf00", target, 0, above);
    // Alternate ID 7 carries a conflicting warp and two balances ahead of the default control.
    room_row("014c5800004403f0100048725fcc5cf024002fe62e7800", target, 0, above);
    room_row("0108540004403e0100460590bfe0", Layout::surround_7_1, 0,
             {{Role::side_left, .928653}, {Role::rear_left, .37094960}});
    // The sole slot disables trim/balance while the frame still applies warp.
    room_row("0108540004403e01004825fc945f80", target, 0,
             {{Role::front_left, .05064917}, {Role::surround_left, .99871651}});
    // Warp saturates Y=47/62 at the rear wall; top balance -.5 then halves it.
    room_row("010854000440bfe1004625fc41e0", target, 0, {{Role::top_front_left, m}, {Role::top_rear_left, m}});
    room_row("010854000440fbe1004605fc3464", target, 0, {{Role::top_rear_left, std::pow(10., -.6)}});
    room_row("0108580005297c0804004604043fc0", Layout::stereo, 0, {{Role::front_left, m}, {Role::front_right, m}});

    // Both packets use Y=15/62, Z=8/15, surround -6 and height -12 dB.
    // Snap selects one upper speaker; elevation exclusion pans on the ground.
    const double y = 15. / 62;
    const double scalar = std::pow(10., (-6 * 2 * y - 12 * 8. / 15) / 20);
    room_row("0108540004403f01104605fc3464", target, 0, {{Role::top_front_left, scalar}});
    room_row("0108540004403f00004605fc3464", target, 0,
             {{Role::front_left, scalar * std::cos(std::numbers::pi * y)},
              {Role::surround_left, scalar * std::sin(std::numbers::pi * y)}});
    // The screen maps Z=0 to .1 and blends toward the source with weight Y/8.
    const double z = .1 * (1 - y / 8), b = .5 * z, balanced = (1 - b) * y + b;
    room_row("0108580004403e0122804805fc7465e0", target, 0,
             {{Role::surround_left, std::pow(10., (-6 * 2 * balanced - 12 * z) / 20)}});
}

void room_overlap() {
    constexpr auto off = "1e197fc436000221084210842108421084200100";
    constexpr auto warp = "1e197fc436000221084210842108421084201100";
    Stream stream;
    stream.submit(decode(off), 0, 0, 0, 3072);
    const auto first = stream.take(1536);
    stream.submit(decode(warp), 1536, 1);
    const auto second = stream.take(1536);
    for (auto preset : {Layout::surround_7_1_2_top_side, Layout::surround_5_1_4}) {
        const auto r = renderer(make_oamd_layout(preset), OamdColdStart::first_target, room_v1);
        CHECK(r->process(*first).audio);
        const auto result = r->process(*second);
        if (preset == Layout::surround_5_1_4) {
            // Tsl is the first bed whose transported row differs on this target.
            CHECK(result.error == Error::ambiguous_frame_controls && !result.audio && result.diagnostic);
            CHECK(result.diagnostic->source == first->audio_owner && result.diagnostic->slot_index == 10);
            auto retry = *second;
            std::erase(retry.payloads, first->audio_owner);
            CHECK(r->process(retry).audio);
        } else {
            CHECK(result.error == Error::none && result.audio);
        }
    }
}

void room_interrupted_ramp(Layout preset) {
    const auto layout = make_oamd_layout(preset);
    auto r = renderer(layout, OamdColdStart::silence_until_first_update, room_v1);
    // The packet sets listener balance to +.5 for 7.1. The same left-wall
    // source at Y=15/62 uses defaults for 7.1.4 and arrives at Y=1 in both.
    constexpr double angle = std::numbers::pi * (15. / 62);
    const bool balanced = preset == Layout::surround_7_1;
    const auto run = [&](unsigned chunk) {
        Stream stream;
        stream.submit(decode("01086c08090c403e0101280fa01000460590bfe0"));
        std::vector<std::vector<float>> actual(layout.size());
        for (unsigned done = 0; done < 1536;) {
            const auto frame = stream.take(std::min(chunk, 1536 - done));
            const auto output = r->process(*frame);
            CHECK(output.audio);
            const auto input = frame->audio.row(0);
            for (std::size_t ch = 0; ch < layout.size(); ++ch) {
                double a = 0;
                if (layout[ch].role == Role::front_left && !balanced) a = std::cos(angle);
                if (layout[ch].role == Role::side_left) a = balanced ? std::cos(angle / 2) : std::sin(angle);
                if (layout[ch].role == Role::rear_left && balanced) a = std::sin(angle / 2);
                const double b = layout[ch].role == Role::rear_left ? 1 : 0;
                for (std::size_t n = 0; n < input.size(); ++n) {
                    const auto t = frame->audio.info().start_sample + static_cast<std::int64_t>(n);
                    // At t=256 the next 513-sample ramp starts at the last applied gain.
                    const double gain = t < 256 ? a * std::clamp((t + 1) / 513., 0., 1.) :
                        std::lerp(a * 256. / 513, b, std::min(1., (t - 255) / 513.));
                    CHECK(std::abs(output.audio->planes[ch][n] - input[n] * gain) < 2e-7);
                }
                const auto& plane = output.audio->planes[ch];
                actual[ch].insert(actual[ch].end(), plane.begin(), plane.end());
            }
            done += frame->audio.info().sample_count;
        }
        return actual;
    };
    const auto whole = run(1536);
    r->drain();
    r->reset(7);
    CHECK(run(257) == whole);
}

struct SpatialCase {
    const char* name;
    const char* hex;
    std::array<double, 8> gains;
};

// Self-authored OAMD payloads. Expected endpoints use EBU Python EAR's
// AllocentricPanner with S448 speaker targets and independent NumPy extent integration.
constexpr SpatialCase cases[] = {
    {"base",
     "010c5c001803c164a740804002500000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"center", "010c5c001803c16fbf00804002500000", {0, 0, 0, 0, 0.707106781, 0.707106781, 0, 0}},
    {"front", "010c5c001803c1680100804002500000", {0.688966919, 0, 0.724792787, 0, 0, 0, 0, 0}},
    {"width",
     "010c64001803c164a740d700004002500000",
     {0.419866103, 0.278923903, 0.284530121, 0, 0.590438718, 0.351992796, 0.345488023, 0.270328948}},
    {"height",
     "010c64001803c164a740c005c04002500000",
     {0.4140644, 0, 0.285886059, 0, 0.609999294, 0.262800745, 0.552862066, 0}},
    {"depth",
     "010c64001803c164a740c0b8004002500000",
     {0.617390735, 0, 0.349118136, 0, 0.530468121, 0.278083077, 0.371777599, 0}},
    {"extent",
     "010c64001803c164a740c79e404002500000",
     {0.473995893, 0.00256904289, 0.282185603, 0, 0.558195258, 0.17549537, 0.586542589, 0.0963317137}},
    {"div",
     "010c5c001803c164a740804002503300",
     {0.43909951, 0, 0.215388593, 0, 0.742674969, 0.172341095, 0.42286231, 0.0268193645}},
    {"div_extent",
     "010c64001803c164a740c79e404002503300",
     {0.43909951, 0, 0.215388593, 0, 0.742674969, 0.172341095, 0.42286231, 0.0268193645}},
    {"screen",
     "010c60001803c164a7409b004002500000",
     {0.380663136, 0, 0.364954248, 0, 0.703003122, 0.282555946, 0.384516216, 0}},
    {"screen_snap", "010c60001803c164a7409b404002500000", {0, 0, 0, 0, 1, 0, 0, 0}},
    {"snap_virtual", "010c5c001803c16ff700884002500000", {0, 0, 0, 0, 1, 0, 0, 0}},
    {"snap_extent_div", "010c64001803c164a740c79e504002503300", {0, 0, 0, 0, 1, 0, 0, 0}},
    {"noelev",
     "010c5c001803c164a740004002500000",
     {0.512887197, 0, 0.251583181, 0, 0.799518922, 0.185531992, 0, 0}},
    {"zone1", "010c5c001803c164a741804002500000", {0.820185259, 0, 0.402320077, 0, 0, 0, 0.406736643, 0}},
    {"zone2",
     "010c5c001803c164a742804002500000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"zone3",
     "010c5c001803c164a743804002500000",
     {0, 0, 0.521879483, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"zone4", "010c5c001803c164a744804002500000", {0.820185259, 0, 0.402320077, 0, 0, 0, 0.406736643, 0}},
    {"zone5", "010c5c001803c164a745804002500000", {0, 0, 0, 0, 0.889899382, 0.206505188, 0.406736643, 0}},
    {"gain",
     "010c60001803d285929d02004002500000",
     {0.234829158, 0, 0.115189201, 0, 0.366065591, 0.0849471809, 0.203851213, 0}},
    {"warp", "010c5c001803c164a740804022500000", {0, 0, 0, 0, 0.889899382, 0.206505188, 0.406736643, 0}},
    {"custom_trim",
     "010c5c001803c164a74080416020e1181c23038460708c0e1181c23038460708c0e118028000",
     {0.212266301, 0, 0.104121592, 0, 0.330893275, 0.0767852854, 0.18426478, 0}},
    {"no_trim",
     "010c5c001803c164a74080416020e1181c23038460708c0e1181c23038460708c0e119828000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"default_trim",
     "010c5c001803c164a740804000500000",
     {0.401714347, 0, 0.197050295, 0, 0.626216103, 0.145316287, 0.348721418, 0}},
    {"distance",
     "010c60001803c164a748c4004002500000",
     {0.627882714, 0, 0, 0, 0.544063469, 0, 0.556559286, 0}},
    {"priority",
     "010c5c001803c3e4a740804002500000",
     {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0}},
    {"inactive", "010c4c001803e04002500000", {0, 0, 0, 0, 0, 0, 0, 0}},
};
const std::vector<double> point_gains[] = {
    {0.974116148, 0.226048071},
    {0.512887197, 0, 0.251583181, 0, 0.799518922, 0.185531992},
    {0.512887197, 0, 0.251583181, 0, 0.799518922, 0.185531992, 0, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.406736643, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0.400356989, 0, 0.0717563835, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0, 0, 0.406736643, 0},
    {0.468545769, 0, 0.229832672, 0, 0.730396879, 0.169491909, 0, 0, 0.400356989, 0, 0.0717563835, 0},
};

void spatial() {
    for (const auto& entry : cases) {
        Stream stream;
        stream.submit(decode(entry.hex));
        auto frame = stream.take(1536);
        try {
            compare_planes(*frame, make_oamd_layout(Layout::surround_5_1_2_top_side),
                           {entry.gains.begin(), entry.gains.end()});
        } catch (const std::exception& ex) {
            throw std::runtime_error(std::string(entry.name) + " " + ex.what());
        }
    }
    Stream stream;
    stream.submit(decode(point));
    auto frame = stream.take(1536);
    for (std::size_t i = 0; i < presets.size(); ++i)
        compare_planes(*frame, make_oamd_layout(presets[i]), point_gains[i]);
    const auto front = make_layout(LayoutPreset::itu_2_5_0);
    CHECK(make_channel_permutation(front, make_oamd_layout(Layout::surround_5_1_2_top_front)));
    compare_planes(*frame, front, point_gains[3]);
    auto mislabeled = make_oamd_layout(Layout::surround_5_1_2_top_side);
    mislabeled[6].role = Role::top_front_left;
    mislabeled[7].role = Role::top_front_right;
    CHECK(OamdRenderer::create({mislabeled, 48000, 7}).error == Error::invalid_layout);
    auto geometry = make_oamd_layout(Layout::surround_5_1_4);
    geometry.back().position->azimuth = -110;
    CHECK(OamdRenderer::create({geometry, 48000, 7}).error == Error::invalid_layout);
    CHECK(OamdRenderer::create({make_oamd_layout(Layout::stereo), 0, 7}).error == Error::invalid_sample_rate);
}

struct TimedGain {
    unsigned offset, duration;
    double db;
    bool active;
};
using Events = std::vector<TimedGain>;

OamdFrame events(const Events& values) {
    auto native = decode(centre_bed);
    auto& updates = std::get<OamdObjects>(native.elements[0].data).updates;
    const auto model = updates.front();
    updates.clear();
    for (const auto& e : values) {
        auto u = model;
        u.start_sample = e.offset;
        u.ramp_samples = e.duration;
        u.objects[0].active = e.active;
        u.objects[0].gain_db.value = e.db;
        updates.push_back(std::move(u));
    }
    return native;
}

// Scalar recurrence reads the bound row directly and runs once per media sample.
// It is independent of the renderer's packet splitting and libear's interpolation.
void timeline(std::int64_t origin, unsigned seed, OamdColdStart cold) {
    const Events sequence{{0, 127, 0, true},     {33, 63, -12, true},  {81, 7, 0, false},
                          {89, 0, -6, true},     {321, 1536, 0, true}, {1536, 2048, -3, true},
                          {2601, 512, 0, false}, {3500, 37, 0, true}};
    Stream stream;
    const auto target = make_oamd_layout(Layout::surround_5_1);
    const auto processor = renderer(target, cold);
    std::mt19937 random(seed);
    double applied{}, step{}, target_gain{};
    unsigned remaining{};
    std::size_t event{};
    std::int64_t next = origin - 577;
    std::optional<RenderedAudio> held;
    bool tested_retry{};
    auto consume = [&](unsigned count) {
        while (count) {
            unsigned chunk = seed ? 1 + random() % 149 : count;
            if (seed == 2 && event < sequence.size() && origin + sequence[event].offset > next)
                chunk = static_cast<unsigned>(
                    std::min<std::int64_t>(chunk, origin + sequence[event].offset - next));
            auto frame = stream.take(std::min(count, chunk));
            if (!tested_retry && frame->updates.size() && event > 0) {
                auto malformed = *frame;
                auto src = std::make_shared<JocBindingMetadata>(*malformed.updates.back().source);
                auto& u = malformed.updates.back();
                std::get<OamdObjects>(src->native.elements[u.element_index].data)
                    .updates[u.update_index]
                    .objects[0]
                    .gain_db.value = 9000;
                std::get<OamdObjects>(src->native.elements[u.element_index].data)
                    .updates[u.update_index]
                    .objects[0]
                    .active = true;
                u.source = std::move(src);
                const auto bad = processor->process(malformed);
                CHECK(bad.error == Error::numeric_overflow && !bad.audio && bad.diagnostic->slot_index == 0);
                tested_retry = true;
            }
            auto r = processor->process(*frame);
            CHECK(r.error == Error::none && r.audio);
            const auto& audio = *r.audio;
            CHECK(audio.info.start_sample == next &&
                  audio.info.sample_count == frame->audio.info().sample_count);
            const auto pcm = frame->audio.row(0);
            for (std::size_t n = 0; n < pcm.size(); ++n, ++next) {
                if (event < sequence.size() && next - origin == sequence[event].offset) {
                    const auto& e = sequence[event];
                    target_gain = e.active ? std::pow(10., e.db / 20) : 0;
                    remaining = e.duration + 1;
                    if (event == 0 && cold == OamdColdStart::first_target) remaining = 1;
                    step = (target_gain - applied) / remaining;
                    ++event;
                }
                if (remaining) {
                    applied += step;
                    if (!--remaining) applied = target_gain;
                }
                for (std::size_t ch = 0; ch < target.size(); ++ch) {
                    const double expected = target[ch].role == Role::centre ? pcm[n] * applied : 0;
                    CHECK(std::abs(audio.planes[ch][n] - expected) < 2e-7);
                }
            }
            count -= audio.info.sample_count;
            if (!held && next > origin + 600) held = std::move(r.audio);
        }
    };
    for (unsigned i = 0; i < 2; ++i) {
        Events part;
        for (auto e : sequence)
            if (e.offset >= i * 1536 && (i || e.offset < 1536)) {
                e.offset -= i * 1536;
                part.push_back(e);
            }
        stream.submit(events(part), origin + i * 1536, i);
        consume(1536);
    }
    stream.binding.finish();
    stream.signal.finish();
    consume(1152);
    CHECK(event == sequence.size() && tested_retry && held && next == origin + 3647);
    const auto saved = held->planes;
    stream.signal.reset();
    stream.binding.reset();
    processor->drain();
    CHECK(processor->process({}).error == Error::drained);
    processor->reset(8);
    CHECK(processor->process({}).error == Error::epoch_mismatch);
    CHECK(saved == held->planes);
}

void cold_slice_and_continuity() {
    Stream stream;
    stream.submit(events({{0, 256, 0, true}, {32, 255, -6, true}}));
    auto prefix = stream.take(577 + 65);
    auto later = stream.take(128);
    CHECK(later->previous && later->current && later->updates.empty());
    const double last_target = std::pow(10., -.3);
    for (auto policy : {OamdColdStart::silence_until_first_update, OamdColdStart::first_target}) {
        auto target = make_oamd_layout(Layout::surround_5_1);
        auto r = renderer(target, policy);
        auto result = r->process(*later);
        CHECK(result.audio);
        for (unsigned n = 0; n < 128; ++n) {
            double gain = policy == OamdColdStart::first_target ? last_target : last_target * (34 + n) / 256;
            CHECK(std::abs(result.audio->planes[2][n] - gain * later->audio.row(0)[n]) < 1e-7);
        }
        CHECK(r->process(*prefix).error == Error::discontinuity);
        r->reset(7);
        CHECK(r->process(*prefix).audio);
        auto invalid = *later;
        auto owner = std::make_shared<JocBindingMetadata>(*invalid.audio_owner);
        owner->native.program.slots[0] = OamdDynamicSlot{0};
        invalid.audio_owner = std::move(owner);
        CHECK(r->process(invalid).error == Error::topology_change);
        CHECK(r->process(*later).audio);
        r->reset(6);
        CHECK(r->process(*later).error == Error::epoch_mismatch);
        CHECK(OamdRenderer::create({target, 44100, 7}).renderer->process(*later).error ==
              Error::sample_rate_mismatch);
    }
}

void tool_diagnostics() {
    const auto check = [](const OamdFrame& native, Error expected,
                          std::optional<OamdTargetScreen> calibration = screen) {
        Stream stream;
        stream.submit(native);
        auto frame = stream.take(1536);
        auto setup = OamdRenderer::create({make_oamd_layout(Layout::stereo), 48000, 7, calibration});
        auto r = setup.renderer->process(*frame);
        CHECK(r.error == expected && !r.audio && r.diagnostic->source == frame->audio_owner);
        CHECK(r.diagnostic->source->native.payload == native.payload);
        return *r.diagnostic;
    };
    auto native = decode(point);
    auto& obj = std::get<OamdObjects>(native.elements[0].data).updates[0].objects[0];
    obj.zones = {OamdOrigin::reserved, {}};
    auto diagnostic = check(native, Error::reserved_metadata);
    CHECK(diagnostic.slot_index == 0 && diagnostic.property_origin == OamdOrigin::reserved);
    obj.zones.origin = OamdOrigin::missing_predecessor;
    CHECK(check(native, Error::missing_metadata).property_origin == OamdOrigin::missing_predecessor);
    check(decode("010c60001803c164a7409b004002500000"), Error::missing_screen, {});
    check(decode("010c5c001803c164a745804002500000"), Error::empty_zone);
    check(decode("010c5c001803c164a74080431023e1187d9f08c3ecf8461f67c230fb3e1187d9f08c3ecf8461f67c230fb3e1187"
                 "d828000"),
          Error::unsupported_balance);
    native = decode(point);
    native.elements.emplace_back().id = 13;
    CHECK(check(native, Error::unsupported_element).element_index == 3);
    native = decode(point);
    auto& trim = std::get<OamdTrim>(native.elements[1].data);
    trim.mode = OamdTrimMode::reserved;
    check(native, Error::reserved_metadata);
    native = decode(point);
    std::erase_if(native.elements, [](const auto& el) { return el.id == 1; });
    check(native, Error::ambiguous_frame_controls);
    native.elements.clear();
    check(native, Error::missing_metadata);
}

void overlapping_controls() {
    Stream stream;
    stream.submit(decode(point));
    const auto frame = stream.take(1536);
    const auto& event = frame->updates.front();
    auto other = std::make_shared<JocBindingMetadata>(*frame->audio_owner);
    other->applies_at = event.start_sample - 1;
    other->coverage_end = event.start_sample + 1;
    auto competing = *frame;
    competing.payloads.push_back(other);
    auto r = renderer(make_oamd_layout(Layout::surround_5_1));
    CHECK(r->process(competing).audio); // Identical effective controls agree.
    r->reset(7);
    std::get<OamdTrim>(other->native.elements[1].data).mode = OamdTrimMode::defaults;
    const auto rejected = r->process(competing);
    CHECK(rejected.error == Error::ambiguous_frame_controls && rejected.diagnostic->source == other);
    other->coverage_end = event.start_sample; // Half-open carrier interval.
    CHECK(r->process(competing).audio);
    r->reset(7);
    competing.payloads.pop_back();
    other->coverage_end.reset();
    competing.prior_unknown_coverage = other;
    CHECK(r->process(competing).error == Error::ambiguous_frame_controls);
    CHECK(r->process(*frame).audio);
}

// Three delayed carriers have unknown duration. Source B begins at 3072,
// then activates its default-trim update at 3104. A disables trim at 1536.
void unknown_coverage_splits() {
    const auto delayed = decode("010c5c003803c164a740804000500000");
    CHECK(std::get<OamdObjects>(delayed.elements[0].data).updates[0].start_sample == 32);
    const auto render = [&](const std::vector<unsigned>& cuts, std::optional<unsigned> first_duration) {
        Stream stream;
        auto r = renderer(make_oamd_layout(Layout::surround_5_1));
        std::vector<std::vector<float>> planes(6);
        for (unsigned owner = 0; owner < 3; ++owner) {
            stream.submit(owner == 1 ? delayed : decode(point), owner * 1536, owner, 1536,
                          owner == 0 ? first_duration : std::nullopt);
            for (const unsigned chunk : owner == 2 ? cuts : std::vector<unsigned>{1536}) {
                const auto frame = stream.take(chunk);
                const auto out = r->process(*frame);
                if (first_duration && owner == 2 && !frame->updates.empty()) {
                    CHECK(out.error == Error::ambiguous_frame_controls &&
                          out.diagnostic->source->applies_at == 1536);
                    return planes;
                }
                CHECK(out.error == Error::none && out.audio);
                for (unsigned ch = 0; ch < planes.size(); ++ch)
                    planes[ch].insert(planes[ch].end(), out.audio->planes[ch].begin(),
                                      out.audio->planes[ch].end());
            }
        }
        CHECK(!first_duration && planes[0].size() == 4608);
        return planes;
    };
    auto entire = render({1536}, {});
    CHECK(*std::ranges::max_element(entire[0]) > .001);
    for (const std::vector<unsigned>& cuts :
         std::vector<std::vector<unsigned>>{{600, 600, 336}, {577, 959}, {609, 927}, {577, 32, 927}}) {
        CHECK(render(cuts, {}) == entire);
        // A separately transmitted end still covers B's update.
        render(cuts, 3072);
    }
}

void anchor_control_overlaps() {
    constexpr auto bed_default = "0011008628000c01e0b02000280000";
    constexpr auto bed_disabled = "0011008628000c01e0b02001280000";
    // Centre bed + one dynamic at (9/62,19/62,4/15). The per-slot override
    // disables trim for the dynamic only, leaving the centre on global default.
    constexpr auto mixed_default = "02510080319000600f058164a740800100014000";
    constexpr auto mixed_disabled = "02510080319000600f058164a740800100094000";
    constexpr auto mixed_override = "02510080319000600f058164a74080010805014000";
    constexpr auto mixed_warp = "02510080319000600f058164a740800100894000";
    const auto render = [](const char* a, const char* b, Error expected, bool compare_bed = false) {
        Stream stream;
        auto r = renderer(make_oamd_layout(Layout::surround_5_1));
        for (unsigned i = 0; i < 2; ++i) {
            stream.submit(decode(i ? b : a), i * 1536, i, 0,
                          i ? std::nullopt : std::optional<unsigned>{3072});
            const auto frame = stream.take(1536);
            const auto out = r->process(*frame);
            CHECK(out.error == (i ? expected : Error::none));
            if (i && out.audio) {
                if (compare_bed) {
                    for (unsigned ch = 0; ch < 6; ++ch)
                        for (unsigned n = 0; n < 1536; ++n)
                            CHECK(out.audio->planes[ch][n] == (ch == 2 ? frame->audio.row(0)[n] : 0));
                }
                return out.audio->planes;
            }
            if (i) CHECK(out.diagnostic && out.diagnostic->source && !out.audio);
        }
        return std::vector<std::vector<float>>{};
    };
    render(bed_default, bed_disabled, Error::none, true);
    auto baseline = render(mixed_disabled, mixed_disabled, Error::none);
    CHECK(render(mixed_override, mixed_disabled, Error::none) == baseline);
    render(mixed_default, mixed_disabled, Error::ambiguous_frame_controls);
    render(mixed_disabled, mixed_warp, Error::unsupported_warp);
}

// Self-authored OAMD packets. One update starts at sample 32 with a 7-sample
// coded ramp, a -6 dB M2 and unit gain on the other components.
constexpr std::array isf_packets{"0620116000e00f12521080", "0e22119000e00f12521084210800",
                                 "122411a000e00f1252108421084200", "1a2611c000e00f12521084210842108420",
                                 "1c2811d000e00f1252108421084210842100"};
// C and LFE bed, SR3100 with M3 inactive, then a front-left dynamic.
constexpr auto mixed_isf = "0c7101800236001c01e21092942100080440";

void supplied_isf_matrix() {
    using Label = IsfOutputSpeaker;
    // SR15.9.5.1 carries thirty real components. Parsing and metadata submission
    // succeed, while the 16-row E-AC-3 JOC signal profile rejects its audio setup.
    Stream large;
    auto large_native = decode("3a2a110b000700789290842108421084210842108421084210842100");
    CHECK(large_native.program.slots.size() == 30);
    large.submit(large_native, 0, 0, 0, {}, JocSignalStatus::invalid_parameters);
    CHECK(large.signal.receive(1).status == JocSignalStatus::need_input);

    auto native = decode(isf_packets[0]);
    Stream stream;
    stream.submit(native);
    auto frame = stream.take(1536);
    auto target = make_oamd_layout(Layout::stereo);
    const auto setup = [&](std::span<const OamdIsfMatrixView> views) {
        return OamdRenderer::create({target, 48000, 7, screen, OamdColdStart::first_target, views});
    };
    auto missing = setup({}).renderer->process(*frame);
    CHECK(missing.error == Error::missing_isf_matrix && missing.diagnostic->slot_index == 0);

    std::unique_ptr<OamdRenderer> owned;
    {
        std::array rows{OamdIsfSlot{0, OamdRing::upper, 1}, OamdIsfSlot{0, OamdRing::middle, 3},
                        OamdIsfSlot{0, OamdRing::middle, 2}, OamdIsfSlot{0, OamdRing::middle, 1}};
        std::array outputs{Label::right, Label::left};
        std::array gains{4.f, -4.f, 3.f, -3.f, 2.f, -2.f, 1.f, -1.f};
        OamdIsfMatrixView table{rows, outputs, gains};
        const std::span one(&table, 1);
        constexpr std::array surround_outputs{Label::left, Label::right, Label::centre,
                                              Label::left_surround, Label::right_surround};
        std::array<float, 20> surround_gains{};
        surround_gains.front() = std::numeric_limits<float>::quiet_NaN();
        const std::array bank{table, OamdIsfMatrixView{rows, surround_outputs, surround_gains}};
        const auto five_one = OamdRenderer::create({make_oamd_layout(Layout::surround_5_1), 48000, 7,
                                                    screen, OamdColdStart::first_target, bank});
        CHECK(five_one.error == Error::invalid_isf_matrix);
        owned = setup(bank).renderer;
        CHECK(owned);
        std::array duplicates{table, table};
        CHECK(setup(duplicates).error == Error::invalid_isf_matrix);
        table.coefficients = table.coefficients.first(7);
        CHECK(setup(one).error == Error::invalid_isf_matrix);
        table.coefficients = gains;
        rows[0] = rows[1];
        CHECK(setup(one).error == Error::invalid_isf_matrix);
        rows[0] = {0, OamdRing::upper, 1};
        outputs[0] = Label::left;
        CHECK(setup(one).error == Error::invalid_isf_matrix);
        outputs[0] = Label::right;
        gains[0] = std::numeric_limits<float>::infinity();
        CHECK(setup(one).error == Error::invalid_isf_matrix);
    }
    // A 5.x.2 top-front table and the qualified 5.1.2 Tl/Tr target both
    // have seven full-range speakers. Their height columns differ.
    constexpr std::array front_outputs{Label::left, Label::right, Label::centre, Label::left_surround,
                                       Label::right_surround, Label::top_front_left, Label::top_front_right};
    std::array<float, 28> front_coefficients{};
    front_coefficients.front() = std::numeric_limits<float>::quiet_NaN();
    const std::array rows{OamdIsfSlot{0, OamdRing::middle, 1}, OamdIsfSlot{0, OamdRing::middle, 2},
                          OamdIsfSlot{0, OamdRing::middle, 3}, OamdIsfSlot{0, OamdRing::upper, 1}};
    const std::array front_table{OamdIsfMatrixView{rows, front_outputs, front_coefficients}};
    const auto side = OamdRenderer::create({make_oamd_layout(Layout::surround_5_1_2_top_side), 48000, 7,
                                            screen, OamdColdStart::first_target, front_table});
    CHECK(side.renderer && side.renderer->process(*frame).error == Error::missing_isf_matrix);
    const auto front = OamdRenderer::create({make_oamd_layout(Layout::surround_5_1_2_top_front), 48000, 7,
                                             screen, OamdColdStart::first_target, front_table});
    CHECK(front.error == Error::invalid_isf_matrix);

    const auto result = owned->process(*frame);
    CHECK(result.audio);
    for (unsigned t = 0; t < 1536; ++t) {
        double expected{};
        if (frame->audio.info().start_sample + t >= 32)
            for (unsigned i = 0; i < 4; ++i)
                expected += frame->audio.row(i)[t] * (i == 1 ? std::pow(10., -.3) : 1.) * (i + 1);
        CHECK(std::abs(result.audio->planes[0][t] + expected) < 2e-6);
        CHECK(std::abs(result.audio->planes[1][t] - expected) < 2e-6);
    }
}

#ifdef OOA_TEST_ISF_HEADER
// A.25–A.26: 2.x, 5.x, 7.x, 5.x.2, 5.x.4, 7.x.2, 7.x.4 for each qualified preset.
// Rows are in M/U/L/Z order. The matrices use native output order, excluding LFE.
void official_isf_render() {
    using namespace etsi_ts103190;
    constexpr std::size_t modes[]{0, 1, 2, 4, 5, 6, 7};
    double worst{};
    for (unsigned scene = 0; scene <= isf_packets.size(); ++scene) {
        const bool mixed = scene == isf_packets.size();
        const auto fmt = mixed ? 0 : scene;
        const auto native = decode(mixed ? mixed_isf : isf_packets[fmt]);
        CHECK(native.issues.empty() && native.program.isf_format == fmt);
        for (std::size_t p = 0; p < presets.size(); ++p) {
            Stream stream;
            stream.submit(native);
            auto target = make_oamd_layout(presets[p]);
            std::ranges::reverse(target);
            auto setup = OamdRenderer::create({target, 48000, 7, screen,
                                              OamdColdStart::silence_until_first_update, isf_matrices});
            CHECK(setup.renderer);
            auto& renderer = *setup.renderer;
            const auto& mat = isf_matrices[fmt * 10 + modes[p]];
            const auto check_slice = [&](const JocBoundFrame& frame) {
                const auto& info = frame.audio.info();
                const auto result = renderer.process(frame);
                CHECK(result.error == Error::none && result.audio);
                const auto& audio = *result.audio;
                CHECK(audio.info.start_sample == info.start_sample && audio.info.sample_count == info.sample_count);
                for (std::size_t out = 0; out < target.size(); ++out) {
                    const auto canonical = target.size() - 1 - out;
                    const auto col = canonical > 3 ? canonical - 1 : canonical;
                    for (unsigned t = 0; t < info.sample_count; ++t) {
                        const auto time = info.start_sample + t;
                        const auto ramp = std::clamp((time - 31) / 8., 0., 1.);
                        double y{};
                        if (target[out].role == Role::lfe) {
                            if (mixed) y = frame.audio.lfe()[t];
                        } else {
                            for (std::size_t r = 0; r < mat.inputs.size(); ++r) {
                                if (mixed && r == 2) continue;
                                const double gain = r == 1 ? std::pow(10., -.3) : 1;
                                y += static_cast<double>(frame.audio.row(r + unsigned(mixed))[t]) *
                                     mat.coefficients[r * mat.outputs.size() + col] * gain;
                            }
                            if (mixed) {
                                if (target.size() == 2)
                                    y += frame.audio.row(0)[t] * (std::numbers::sqrt2 / 2);
                                if (target[out].role == Role::centre) y += frame.audio.row(0)[t];
                                if (target[out].role == Role::front_left) y += frame.audio.row(5)[t];
                            }
                        }
                        const auto err = std::abs(audio.planes[out][t] - ramp * y);
                        worst = std::max(worst, err);
                        CHECK(err < 2e-6);
                    }
                }
            };
            // The event and the interior of its ramp fall in different slices.
            for (unsigned cycle = 0; cycle < 2; ++cycle) {
                if (cycle) {
                    renderer.reset(7);
                    stream.binding.reset();
                    stream.signal.reset();
                    stream.submit(native);
                }
                for (auto count : {609u, 3u, 251u, 673u}) check_slice(*stream.take(count));
                stream.binding.finish();
                stream.signal.finish();
                for (auto count : {257u, 895u}) check_slice(*stream.take(count));
                CHECK(stream.signal.receive(1).status == JocSignalStatus::end_of_stream);
                renderer.drain();
            }
        }
    }
    std::cout << "ISF native PCM oracle maximum absolute error " << worst << '\n';
}
#endif

void adjacent_divergence_pcm() {
    constexpr auto half = "01085400045b160100a060", one = "01085400045b160100a066";
    constexpr auto reuse = "01085400045b160100a068";
    const auto render_pair = [&](std::string_view second) {
        OamdDecoder decoder;
        auto first = decode(decoder, half);
        auto& a = std::get<OamdObjects>(first.elements[0].data).updates[0].objects[0];
        CHECK(a.divergence.value == .500755 && a.divergence.origin == OamdOrigin::signalled);
        a.divergence.value = 1.;
        Stream stream;
        auto processor = renderer(make_oamd_layout(Layout::surround_5_1));
        stream.submit(first);
        const auto af = stream.take(1536);
        CHECK(af->updates.size() == 1 && !af->updates[0].resolved);
        CHECK(processor->process(*af).audio);
        stream.submit(decode(decoder, second), 1536, 1);
        const auto bf = stream.take(1536);
        const auto& event = bf->updates.at(0);
        if (second == reuse) {
            CHECK(event.native().objects[0].divergence.value == .500755);
            const auto& effective = event.effective().objects[0].divergence;
            CHECK(effective.value == 1. && effective.origin == OamdOrigin::previous_update);
        }
        auto result = processor->process(*bf);
        CHECK(result.audio);
        return std::move(result.audio->planes);
    };
    const auto actual = render_pair(reuse);
    CHECK(actual == render_pair(one));
    const auto stale = render_pair(half);
    float max_difference{};
    for (std::size_t ch = 0; ch < actual.size(); ++ch)
        for (std::size_t i = 0; i < actual[ch].size(); ++i)
            max_difference = std::max(max_difference, std::abs(actual[ch][i] - stale[ch][i]));
    CHECK(max_difference > .01f);
}

void crossed_endpoint_pcm() {
    auto native = decode("0108680800452528b88409bc42002c001285e2a48200");
    // The explicit gain at 32 and explicit snap at 64 are caller-adjusted typed values.
    std::get<OamdObjects>(native.elements[1].data).updates[0].objects[0].gain_db.value = 8;
    std::get<OamdObjects>(native.elements[0].data).updates[1].objects[0].snap.value = true;
    Stream stream;
    stream.submit(native);
    const auto frame = stream.take(1536);
    const auto& event = frame->updates.at(2);
    CHECK(event.start_sample == 64 && event.native().objects[0].gain_db.value == -4);
    CHECK(event.effective().objects[0].gain_db.value == 8 && event.effective().objects[0].snap.value == true);
    auto processor = renderer(make_oamd_layout(Layout::stereo));
    for (bool bad_count : {false, true}) {
        auto malformed = *frame;
        auto altered = std::make_shared<OamdUpdate>(event.effective());
        if (bad_count)
            altered->objects.clear();
        else
            ++altered->ramp_samples;
        malformed.updates.back().resolved = std::move(altered);
        CHECK(processor->process(malformed).error == Error::invalid_bound_frame);
    }
    const auto rendered = processor->process(*frame);
    CHECK(rendered.audio);
    const auto row = frame->audio.row(0);
    CHECK(*std::ranges::min_element(row.subspan(641)) < -.01 &&
          *std::ranges::max_element(row.subspan(641)) > .01);
    // The effective X of 52/62 snaps to right. The native 13/62 would select left.
    for (std::size_t i = 577 + 64; i < row.size(); ++i) {
        CHECK(rendered.audio->planes[0][i] == 0);
        CHECK(std::abs(rendered.audio->planes[1][i] - std::pow(10., .4) * row[i]) < 2e-7);
    }
}

// Table 6 for the standard ground beds. The eight-slot source has the complete rear pair.
double ground_bed_gain(std::size_t slot, bool rear_pair, Role out, Layout layout) {
    constexpr double m = std::numbers::sqrt2 / 2;
    const bool stereo = layout == Layout::stereo;
    const bool seven = layout == Layout::surround_7_1 || layout == Layout::surround_7_1_2_top_side ||
                       layout == Layout::surround_7_1_4;
    if (slot < 2) return out == (slot == 0 ? Role::front_left : Role::front_right);
    if (slot == 2) return stereo ? m : double(out == Role::centre);
    if (slot == 3) return out == Role::lfe;
    const bool left = slot % 2 == 0;
    if (stereo) return out == (left ? Role::front_left : Role::front_right) ? (rear_pair ? .5 : m) : 0;
    if (!seven) return out == (left ? Role::surround_left : Role::surround_right) ? (rear_pair ? m : 1) : 0;
    if (slot < 6) return out == (left ? Role::side_left : Role::side_right);
    return out == (left ? Role::rear_left : Role::rear_right);
}

void distributed_beds() {
    for (auto bytes : {"0a1903c22a000221084210", "0e1907c22c00022108421084"}) {
        const auto native = decode(bytes);
        CHECK(native.program.distribute_bed_channels);
        const auto slots = native.program.slots.size();
        // Isolate every input with a signed impulse pair, then excite all inputs simultaneously.
        for (std::size_t run = 0; run <= slots; ++run) {
            Stream stream;
            stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok,
                          run < slots ? std::optional{run} : std::nullopt);
            const auto frame = stream.take(1536);
            CHECK(frame->audio_owner->native.program.distribute_bed_channels);
            for (std::size_t i = 0; i < slots; ++i) {
                const auto pcm = frame->samples(frame->audio_owner->slots[i].signal);
                if (i == run || run == slots) {
                    CHECK(*std::ranges::min_element(pcm) < -.01 && *std::ranges::max_element(pcm) > .01);
                } else {
                    CHECK(std::ranges::all_of(pcm, [](float v) { return v == 0; }));
                }
            }
            for (auto preset : presets) {
                auto layout = make_oamd_layout(preset);
                std::ranges::reverse(layout);
                const auto output = renderer(layout)->process(*frame);
                CHECK(output.audio && output.audio->planes.size() == layout.size());
                for (std::size_t ch = 0; ch < layout.size(); ++ch) {
                    std::vector<double> expected(1536);
                    for (std::size_t i = 0; i < slots; ++i) {
                        const auto pcm = frame->samples(frame->audio_owner->slots[i].signal);
                        const auto gain = ground_bed_gain(i, slots == 8, layout[ch].role, preset);
                        for (unsigned n = 577; n < pcm.size(); ++n)
                            expected[n] += gain * pcm[n];
                    }
                    for (unsigned n = 0; n < expected.size(); ++n)
                        CHECK(std::abs(output.audio->planes[ch][n] - expected[n]) < 2e-7);
                }
            }
        }
    }
}

void surround_7_1_4_bed_endpoints() {
    const auto layout = make_oamd_layout(Layout::surround_7_1_4);
    // Table 6, configuration 3. Each source is separately excited, including
    // the LFE bypass and both top-side beds, which each have two sends.
    const auto native = decode("1e197fc436000221084210842108421084200100");
    constexpr std::array channels{0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 8u, 9u, 10u, 11u};
    for (std::size_t slot = 0; slot < channels.size(); ++slot) {
        Stream stream;
        stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, slot);
        const auto frame = stream.take(1536);
        std::vector<double> expected(layout.size());
        const auto ch = channels[slot];
        if (slot == 10 || slot == 11) {
            expected[ch] = expected[ch + 2] = std::numbers::sqrt2 / 2;
        } else {
            expected[ch] = 1;
        }
        for (const auto profile : profiles) compare_planes(*frame, layout, expected, 0, profile, slot);
    }
}

void additional_room_beds() {
    // One sixteen-slot bed, with an isolated signed impulse pair in
    // each column. The two 12-plane rooms have different ground layers.
    const auto native = decode("1e197fc436000221084210842108421084200100");
    const struct {
        Layout preset;
        std::vector<Role> roles;
        std::array<unsigned, 16> output;
        std::vector<unsigned> folded;
    } cases[]{
        {Layout::surround_9_1,
         {Role::front_left, Role::front_right, Role::centre, Role::lfe, Role::side_left, Role::side_right,
          Role::rear_left, Role::rear_right, Role::wide_left, Role::wide_right},
         {0, 1, 2, 3, 4, 5, 6, 7, 4, 5, 4, 5, 4, 5, 8, 9}, {8, 9, 10, 11, 12, 13}},
        {Layout::surround_9_1_2_top_side,
         {Role::front_left, Role::front_right, Role::centre, Role::lfe, Role::side_left, Role::side_right,
          Role::rear_left, Role::rear_right, Role::wide_left, Role::wide_right, Role::top_side_left, Role::top_side_right},
         {0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 10, 11, 10, 11, 8, 9}, {8, 9, 12, 13}},
        {Layout::surround_5_1_6,
         {Role::front_left, Role::front_right, Role::centre, Role::lfe, Role::surround_left, Role::surround_right,
          Role::top_front_left, Role::top_front_right, Role::top_side_left, Role::top_side_right,
          Role::top_rear_left, Role::top_rear_right},
         {0, 1, 2, 3, 4, 5, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1}, {4, 5, 6, 7, 14, 15}},
        {Layout::surround_5_1_2_top_front,
         {Role::front_left, Role::front_right, Role::centre, Role::lfe, Role::surround_left, Role::surround_right,
          Role::top_front_left, Role::top_front_right},
         {0, 1, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 6, 7, 0, 1}, {4, 5, 6, 7, 10, 11, 12, 13, 14, 15}},
    };
    for (const auto& [preset, roles, output, folded] : cases) {
        const auto layout = make_oamd_layout(preset);
        CHECK(std::ranges::equal(layout, roles, {}, &Speaker::role));
        for (std::size_t slot = 0; slot < output.size(); ++slot) {
            Stream stream;
            stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, slot);
            const auto frame = stream.take(1536);
            std::vector<double> expected(layout.size());
            const bool fold = std::ranges::find(folded, slot) != folded.end();
            expected.at(output[slot]) = fold ? std::numbers::sqrt2 / 2 : 1;
            for (const auto profile : profiles) compare_planes(*frame, layout, expected, 0, profile, slot);
        }
    }
}

void fourteen_channel_rooms() {
    const auto native = decode("1e197fc436000221084210842108421084200100");
    constexpr double half = std::numbers::sqrt2 / 2;
    for (auto preset : {Layout::surround_7_1_6, Layout::surround_9_1_4}) {
        const bool wide = preset == Layout::surround_9_1_4;
        const auto layout = make_oamd_layout(preset);
        auto reference = make_oamd_layout(Layout::surround_9_1_6);
        std::erase_if(reference, [wide](const Speaker& s) {
            return wide ? s.role == Role::top_side_left || s.role == Role::top_side_right
                        : s.role == Role::wide_left || s.role == Role::wide_right;
        });
        CHECK(make_channel_permutation(reference, layout));
        CHECK(std::ranges::equal(reference, layout, {}, &Speaker::role, &Speaker::role));
        const auto target = oamd_render::qualify(layout);
        CHECK(target && target->mid == (wide ? 6u : 4u) && target->top == (wide ? 4u : 6u));
        CHECK(oamd_render::trim_db({}, *target, {0, 1, 1}) == 0);

        // Dynamic points on the optional speaker pairs follow the available grid.
        using Z = OamdHorizontalZone;
        const auto speakers = oamd_render::panner_speakers(*target, {Z::all, true});
        CHECK(speakers.positions.size() == 13);
        for (auto role : {Role::wide_left, Role::top_side_right}) {
            const auto gains = oamd_render::point_gains(speakers.positions, oamd_render::coordinate(role));
            for (std::size_t i = 0; i < gains.size(); ++i) {
                const auto out = layout[speakers.channels[i]].role;
                double expected = out == role ? 1. : 0.;
                if (role == Role::top_side_right && wide &&
                    (out == Role::top_front_right || out == Role::top_rear_right)) expected = half;
                if (role == Role::wide_left && !wide) {
                    if (out == Role::front_left) expected = std::cos(std::numbers::pi * .2929);
                    if (out == Role::side_left) expected = std::sin(std::numbers::pi * .2929);
                }
                CHECK(std::abs(gains[i] - expected) < 1e-12);
            }
        }
        const auto reduced = oamd_render::panner_speakers(*target, {Z::exclude_side, false});
        CHECK((reduced.channels == std::vector<std::size_t>{0, 1, 2, 6, 7}));

        // Isolate all sixteen bed inputs. LFE keeps its own plane; a missing
        // top side splits between two tops, a missing wide folds to the front.
        for (std::size_t slot = 0; slot < native.program.slots.size(); ++slot) {
            Stream stream;
            stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, slot);
            const auto frame = stream.take(1536);
            std::vector<double> expected(layout.size());
            if (!wide) {
                if (slot < 14) expected[slot] = 1;
                else expected[slot - 14] = half;
            } else {
                constexpr std::array output{0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 10u, 11u, 10u, 11u, 12u, 13u, 8u, 9u};
                const auto ch = output.at(slot);
                if (slot == 10 || slot == 11) expected[ch] = expected[ch + 2] = half;
                else expected[ch] = 1;
            }
            for (const auto profile : profiles) compare_planes(*frame, layout, expected, 0, profile, slot);
        }
    }
}

// 9.1.6 takes the S448 Table A.9 (22.2) speakers of a 9.1.6 room. Every check
// names outputs by role; compare_planes also reverses the output order.
void surround_9_1_6() {
    using R = Role;
    const auto layout = make_oamd_layout(Layout::surround_9_1_6);
    const std::vector<R> roles{R::front_left,     R::front_right,     R::centre,        R::lfe,
                               R::side_left,      R::side_right,      R::rear_left,     R::rear_right,
                               R::wide_left,      R::wide_right,      R::top_front_left, R::top_front_right,
                               R::top_side_left,  R::top_side_right,  R::top_rear_left, R::top_rear_right};
    constexpr std::array<std::array<double, 2>, 16> polar{{{30, 0},   {-30, 0},  {0, 0},    {0, 0},
                                                           {90, 0},   {-90, 0},  {135, 0},  {-135, 0},
                                                           {60, 0},   {-60, 0},  {30, 30},  {-30, 30},
                                                           {90, 30},  {-90, 30}, {135, 30}, {-135, 30}}};
    CHECK(layout.size() == roles.size());
    for (std::size_t i = 0; i < layout.size(); ++i) {
        CHECK(layout[i].role == roles[i]);
        if (roles[i] == R::lfe) continue;
        CHECK(layout[i].position && layout[i].position->azimuth == polar[i][0] &&
              layout[i].position->elevation == polar[i][1] && layout[i].position->distance == 1);
    }
    const auto target = oamd_render::qualify(layout);
    CHECK(target && target->mid == 6 && target->top == 6);

    // Table 6, configuration 7: the sixteen-slot bed (Lw/Rw in the last two slots)
    // reaches the output of its own identity alone, at unit gain, under every profile.
    const auto native = decode("1e197fc436000221084210842108421084200100");
    const std::array<OamdSpeaker, 16> labels{
        OamdSpeaker::left,           OamdSpeaker::right,           OamdSpeaker::centre,
        OamdSpeaker::lfe,            OamdSpeaker::left_surround,   OamdSpeaker::right_surround,
        OamdSpeaker::left_back,      OamdSpeaker::right_back,      OamdSpeaker::top_front_left,
        OamdSpeaker::top_front_right, OamdSpeaker::top_side_left,  OamdSpeaker::top_side_right,
        OamdSpeaker::top_back_left,  OamdSpeaker::top_back_right,  OamdSpeaker::left_wide,
        OamdSpeaker::right_wide};
    CHECK(native.program.slots.size() == labels.size());
    constexpr std::array outputs{0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 10u, 11u, 12u, 13u, 14u, 15u, 8u, 9u};
    for (std::size_t slot = 0; slot < labels.size(); ++slot) {
        CHECK(std::get<OamdBedSlot>(native.program.slots[slot]).speaker == labels[slot]);
        Stream stream;
        stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, slot);
        const auto frame = stream.take(1536);
        std::vector<double> expected(layout.size());
        expected[outputs[slot]] = 1;
        for (const auto profile : profiles) compare_planes(*frame, layout, expected, 0, profile, slot);
    }

    // Point panning on the Table A.9 targets, against hand-computed gains: a
    // point halfway between two targets gives each cos(pi/4); one on a target
    // reaches it alone.
    const auto all = oamd_render::panner_speakers(*target, {OamdHorizontalZone::all, true});
    CHECK(all.positions.size() == 15);
    const auto gains_at = [&](const oamd_render::PannerSpeakers& speakers, const oamd_render::XYZ& position) {
        const auto gains = oamd_render::point_gains(speakers.positions, position);
        std::vector<double> out(layout.size());
        for (std::size_t i = 0; i < gains.size(); ++i) out[speakers.channels[i]] = gains[i];
        return out;
    };
    const double h = std::numbers::sqrt2 / 2;
    const struct {
        oamd_render::XYZ position;
        std::vector<std::pair<std::size_t, double>> sends;
    } points[]{
        {{0, .2929 / 2, 0}, {{0, h}, {8, h}}},            // L to Lw
        {{1, (.2929 + .5) / 2, 0}, {{9, h}, {5, h}}},     // Rw to Rss
        {{0, .75, 0}, {{4, h}, {6, h}}},                  // Lss to Lb
        {{0, .2929, 0}, {{8, 1}}},                        // Lw
        {{.5, 0, 0}, {{2, 1}}},                           // C
        {{.25, .375, 1}, {{10, h}, {12, h}}},             // Tfl to Tsl
        {{.75, .625, 1}, {{13, h}, {15, h}}},             // Tsr to Tbr
        {{0, 0, .5}, {{0, h}, {10, h}}},                  // L to Tfl
    };
    for (const auto& [position, sends] : points) {
        std::vector<double> expected(layout.size());
        for (const auto& [channel, gain] : sends) expected[channel] = gain;
        const auto actual = gains_at(all, position);
        for (std::size_t ch = 0; ch < layout.size(); ++ch) CHECK(std::abs(actual[ch] - expected[ch]) < 1e-12);
    }
    // S420 Table A.7 puts the wide pair in the side zone only.
    const auto zone = [&](OamdHorizontalZone horizontal, bool elevation) {
        std::vector<R> out;
        for (const auto ch : oamd_render::panner_speakers(*target, {horizontal, elevation}).channels)
            out.push_back(layout[ch].role);
        return out;
    };
    using Z = OamdHorizontalZone;
    CHECK((zone(Z::exclude_side, false) == std::vector{R::front_left, R::front_right, R::centre, R::rear_left,
                                                         R::rear_right}));
    CHECK((zone(Z::exclude_back, false) == std::vector{R::front_left, R::front_right, R::centre, R::side_left,
                                                         R::side_right, R::wide_left, R::wide_right}));
    CHECK((zone(Z::surround_only, false) == std::vector{R::side_left, R::side_right}));
    CHECK((zone(Z::screen_only, false) == std::vector{R::front_left, R::front_right, R::centre}));
    CHECK((zone(Z::centre_and_back_only, true) == std::vector{R::centre, R::rear_left, R::rear_right,
                                                                R::top_front_left, R::top_front_right,
                                                                R::top_side_left, R::top_side_right,
                                                                R::top_rear_left, R::top_rear_right}));
    // With the side zone excluded, a point at the wide target pans between L and Lb.
    const double a = std::numbers::pi / 2 * .2929;
    const auto no_side = gains_at(oamd_render::panner_speakers(*target, {Z::exclude_side, true}), {0, .2929, 0});
    CHECK(std::abs(no_side[0] - std::cos(a)) < 1e-12 && std::abs(no_side[6] - std::sin(a)) < 1e-12);

    CHECK(oamd_render::trim_db({}, *target, {0, 1, 1}) == 0);
}

void extended_room_isf() {
    // No TS 103 190-2 matrix has wide or six upper outputs: ISF slots are refused
    // when rendered, with the slot that needs the matrix.
    std::span<const OamdIsfMatrixView> matrices;
#ifdef OOA_TEST_ISF_HEADER
    matrices = etsi_ts103190::isf_matrices;
#endif
    Stream isf;
    isf.submit(decode("0620214000110842010008"));
    const auto isf_frame = isf.take(1536);
    for (auto preset : {Layout::surround_7_1_6, Layout::surround_9_1_4, Layout::surround_9_1_6,
                        Layout::surround_9_1, Layout::surround_9_1_2_top_side,
                        Layout::surround_5_1_6, Layout::surround_5_1_2_top_front}) {
        for (auto profile : {OamdRenderer::profile, room_v1, OamdRenderProfile::ooa_isf_reference_v1,
                             OamdRenderProfile::ooa_isf_916_approx_v1, OamdRenderProfile::ooa_isf_overlap_v1}) {
            const bool derived = (profile == OamdRenderProfile::ooa_isf_overlap_v1 &&
                                  preset != Layout::surround_5_1_2_top_front) ||
                (preset == Layout::surround_9_1_6 && profile == OamdRenderProfile::ooa_isf_916_approx_v1);
            auto setup = OamdRenderer::create({make_oamd_layout(preset), 48000, 7, screen,
                                                OamdColdStart::first_target, matrices, profile});
            CHECK(setup.renderer);
            const auto result = setup.renderer->process(*isf_frame);
            if (derived && !matrices.empty()) {
                CHECK(result.audio && result.error == Error::none);
                if (profile == OamdRenderProfile::ooa_isf_overlap_v1) {
                    for (std::size_t i = 0; i < result.audio->planes.size(); ++i) {
                        const auto active = std::ranges::any_of(result.audio->planes[i],
                                                                [](float x) { return std::abs(x) > 1e-6f; });
                        CHECK(active == (result.audio->layout[i].role != Role::lfe));
                    }
                }
                continue;
            }
            CHECK(result.error == Error::missing_isf_matrix && !result.audio && result.diagnostic);
            CHECK(result.diagnostic->slot_index == 0);
        }
    }
}

void routing() {
    // One actual LFE followed by two independent JOC rows. Turn the rows into
    // a centre and top-side bed pair; each retains its own signed excitation.
    auto native = decode("05847000051d25290b00810b70580400");
    native.program.slots[1] = OamdBedSlot{0, OamdSpeaker::centre};
    native.program.slots[2] = OamdBedSlot{0, OamdSpeaker::top_side_left};
    auto& update = std::get<OamdObjects>(native.elements[0].data).updates[0];
    update.start_sample = update.ramp_samples = 0;
    for (auto& state : update.objects) state.gain_db.value = 0;
    Stream stream;
    stream.submit(native);
    auto frame = stream.take(1536);
    for (auto preset : presets) {
        auto layout = make_oamd_layout(preset);
        std::ranges::rotate(layout, layout.begin() + 1);
        auto r = renderer(layout)->process(*frame);
        CHECK(r.audio);
        for (unsigned n = 577; n < 1536; ++n) {
            const auto centre = frame->audio.row(0)[n], top = frame->audio.row(1)[n];
            for (std::size_t ch = 0; ch < layout.size(); ++ch) {
                const auto role = layout[ch].role;
                double expected{};
                constexpr double m = std::numbers::sqrt2 / 2;
                if (role == Role::lfe) expected = frame->audio.lfe()[n];
                if (role == Role::centre) expected = centre;
                if (preset == Layout::stereo)
                    expected = centre * m + (role == Role::front_left ? top * .5 : 0);
                if (role == Role::top_side_left) expected = top;
                if (preset == Layout::surround_5_1 && role == Role::surround_left) expected = top * m;
                if (preset == Layout::surround_7_1 && role == Role::side_left) expected = top * m;
                if ((preset == Layout::surround_5_1_4 || preset == Layout::surround_7_1_4) &&
                    (role == Role::top_front_left || role == Role::top_rear_left))
                    expected = top * m;
                CHECK(std::abs(r.audio->planes[ch][n] - expected) < 1e-7);
            }
        }
    }
}
} // namespace

int main() {
    try {
        auto config = OamdRenderConfig{make_oamd_layout(Layout::stereo), 48000};
        CHECK(OamdRenderer::create(config).renderer->render_profile() == OamdRenderProfile::native_room_s420_s448_v2);
        for (auto profile : {OamdRenderProfile::native_room_s420_s448_v1, static_cast<OamdRenderProfile>(99)}) {
            config.profile = profile;
            CHECK(OamdRenderer::create(config).error == Error::unsupported_profile);
        }
        room_beds();
        room_lfe2_endpoint();
        room_points();
        room_overlap();
        room_interrupted_ramp(Layout::surround_7_1);
        room_interrupted_ramp(Layout::surround_7_1_4);
        supplied_isf_matrix();
#ifdef OOA_TEST_ISF_HEADER
        official_isf_render();
#endif
        spatial();
        target_warp();
        for (auto preset : {Layout::surround_7_1_4, Layout::surround_7_1_6,
                            Layout::surround_9_1_4, Layout::surround_9_1_6})
            extended_room_trim(preset);
        routing();
        crossed_endpoint_pcm();
        adjacent_divergence_pcm();
        distributed_beds();
        surround_7_1_4_bed_endpoints();
        surround_9_1_6();
        fourteen_channel_rooms();
        additional_room_beds();
        extended_room_trim(Layout::surround_9_1, 2);
        extended_room_trim(Layout::surround_9_1_2_top_side, 5);
        extended_room_trim(Layout::surround_5_1_6, 7);
        extended_room_trim(Layout::surround_5_1_2_top_front, 4);
        extended_room_isf();
        overlapping_controls();
        unknown_coverage_splits();
        anchor_control_overlaps();
        tool_diagnostics();
        cold_slice_and_continuity();
        for (auto start : {std::int64_t{-3031}, std::numeric_limits<std::int64_t>::max() - 7000})
            for (unsigned seed : {0, 1, 2})
                for (auto cold : {OamdColdStart::silence_until_first_update, OamdColdStart::first_target})
                    timeline(start, seed, cold);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
