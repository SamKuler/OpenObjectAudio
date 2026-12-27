// SPDX-License-Identifier: Apache-2.0
#include "fixtures/oamd_render_stream.hpp"
#include "../src/renderers/oamd_gains.hpp"
#include OOA_TEST_ISF_HEADER

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <ranges>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace ooa::etsi_ts103190;
using Error = OamdRenderError;
using Layout = OamdLayout;
using Role = SpeakerRole;
using ooa::test::Stream;
constexpr auto reference_v1 = OamdRenderProfile::ooa_isf_reference_v1;

// TS 103 190-2 A.25–A.26 modes in the renderer's supported physical layouts.
constexpr std::array presets{Layout::stereo, Layout::surround_5_1, Layout::surround_7_1,
                             Layout::surround_5_1_2_top_side, Layout::surround_5_1_4,
                             Layout::surround_7_1_2_top_side, Layout::surround_7_1_4};
constexpr std::array modes{0, 1, 2, 4, 5, 6, 7};

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x); } while (false)

// Authored ISF metadata, custom height = -12 dB in each target configuration.
// M3 inactive; M2 and U1 at -6 dB; U2 exempt from trim when present.
constexpr std::array pcm_packets{
    "0620216000e00f1252929168104c0981302604c0981302604c00",
    "0e22219000e00f12528424a4210170104c0981302604c0981302604c8100",
    "122421a000e00f125284210929084170104c0981302604c0981302604c8040",
    "1a2621d000e00f1252842108424a4210840178104c0981302604c0981302604c801000",
    "1c2821d000e00f125284210929084210842178104c0981302604c0981302604c804000",
};
constexpr auto height_packet = "0620215000e00f10842168104c0981302604c0981302604c00";
constexpr auto default_packet = "0620215000e00f1084210000";
constexpr auto disabled_packet = "0620215000e00f1084210008";
constexpr auto exempt_upper_packet = "0620215000e00f10842168104c0981302604c0981302604c88";

// The same source gains and activity, with M trim exemptions and surround=-6 dB.
constexpr std::array constant_pcm_packets{
    "0620216000e00f1252929104808346068c0d181a30346068c0d181a303467800",
    "0e22219000e00f12528424a4210104808346068c0d181a30346068c0d181a303467e80",
    "122421a000e00f125284210929084104c08346068c0d181a30346068c0d181a303467fa000",
    "1a2621d000e00f1252842108424a4210840104c08346068c0d181a30346068c0d181a303467fe800",
    "1c2821d000e00f125284210929084210842104c08346068c0d181a30346068c0d181a303467fa000",
};
constexpr auto constant_packet = "0620215000e00f10842104808346068c0d181a30346068c0d181a303467800";
constexpr auto equal_packet = "0620215000e00f1084210480834406880d101a2034406880d101a203447800";
constexpr auto pure_equal_packet = "0620215000e00f1084216810480901202404809012024048f0";
constexpr auto equivalent_packet = "0620215000e00f10842104808336066c0cd819b0336066c0cd819b03367800";
constexpr auto varying_packet = "0620215000e00f1084210480836406c80d901b2036406c80d901b203647800";
constexpr auto active_middle_packet = "0620215000e00f10842104408346068c0d181a30346068c0d181a3034600";
constexpr auto absent_height_packet = "0620215000e00f1084216810280500a0140280500a014028f0";
constexpr auto inactive_middle_packet = "0620214000e00fa84104408346068c0d181a30346068c0d181a3034600";
constexpr auto exempt_constant_packet = "0620215000e00f10842104808346068c0d181a30346068c0d181a303467c00";
constexpr auto slow_packet = "0620215000efff10842104808346068c0d181a30346068c0d181a303467800";
constexpr auto centre_constant_packet = "0620215000e00f1084210580838460708c0e1181c23038460708c0e1181c2303846780";
constexpr auto top_constant_packet = "0620215000e00f10842105c087465c7465c7465c7465c7465c7465c7465c7465c7465fc0";
constexpr auto warp_constant_packet = "0620215000e00f10842104848346068c0d181a30346068c0d181a303467800";
constexpr auto positive_centre_packet = "0620215000e00f108421681010020040080100200400801000";
constexpr auto surround_packet = "0620215000e00f1084216810280500a0140280500a01402800";
constexpr auto strong_surround_packet = "0620215000e00f10842168102f05e0bc1782f05e0bc1782f00";

OamdFrame decode(std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    auto result = OamdDecoder{}.decode({bytes, 0, bytes.size() * 8});
    CHECK(result.error == OamdError::none && result.frame.issues.empty());
    return std::move(result.frame);
}

std::unique_ptr<OamdRenderer> renderer(SpeakerLayout layout,
                                       std::span<const OamdIsfMatrixView> tables = isf_matrices,
                                       OamdRenderProfile profile = OamdRenderProfile::ooa_room_v1) {
    auto setup = OamdRenderer::create({std::move(layout), 48000, 7, {},
                                       OamdColdStart::silence_until_first_update, tables, profile});
    CHECK(setup.renderer && setup.renderer->render_profile() == profile);
    return std::move(setup.renderer);
}

void controlled_pcm(const std::array<const char*, 5>& packets) {
    double worst{};
    for (std::size_t fmt = 0; fmt < packets.size(); ++fmt) {
        const auto native = decode(packets[fmt]);
        CHECK(native.program.isf_format == fmt);
        const auto& trim = std::get<OamdTrim>(native.elements.at(1).data);
        for (const auto& cfg : trim.configs) CHECK(cfg.height_db == -12.);
        for (std::size_t p = 0; p < presets.size(); ++p) {
            auto layout = make_oamd_layout(presets[p]);
            std::ranges::reverse(layout);
            auto processor = renderer(layout);
            Stream stream;
            stream.submit(native);
            const auto& table = isf_matrices[10 * fmt + modes[p]];
            // The update at 32 and its 7-sample ramp cross the slice boundary at 35.
            for (unsigned count : {612u, 3u, 921u}) {
                const auto bound = stream.take(count);
                const auto result = processor->process(*bound);
                CHECK(result.audio && std::ranges::equal(result.audio->layout, layout, std::equal_to{},
                                                         &Speaker::role, &Speaker::role));
                const auto& audio = *result.audio;
                for (std::size_t out = 0; out < layout.size(); ++out) {
                    const auto canonical = layout.size() - 1 - out;
                    const auto col = canonical > 3 ? canonical - 1 : canonical;
                    for (unsigned i = 0; i < count; ++i) {
                        double expected{};
                        if (layout[out].role != Role::lfe) {
                            for (std::size_t r = 0; r < table.inputs.size(); ++r) {
                                const auto& slot = table.inputs[r];
                                const bool middle = slot.ring == OamdRing::middle;
                                const bool upper = slot.ring == OamdRing::upper;
                                if (middle && slot.number == 3) continue;
                                const bool attenuated = (middle && slot.number == 2) || (upper && slot.number == 1);
                                const bool trimmed = !middle && !(upper && slot.number == 2);
                                const double db = (attenuated ? -6. : 0.) + (trimmed ? -12. : 0.);
                                const double weight = table.coefficients[r * table.outputs.size() + col];
                                expected += bound->audio.row(r)[i] * weight * std::pow(10., db / 20);
                            }
                        }
                        const auto t = audio.info.start_sample + i;
                        const auto ramp = std::clamp((t - 31) / 8., 0., 1.);
                        const auto error = std::abs(audio.planes[out][i] - ramp * expected);
                        worst = std::max(worst, error);
                        CHECK(error < 2e-6);
                    }
                }
            }
        }
    }
    std::cout << packets.size() << " bound formats x " << presets.size()
              << " permuted targets, max PCM error " << worst << '\n';
}

void matrix_only_30_tracks() {
    auto target = oamd_render::qualify(make_oamd_layout(Layout::surround_5_1_4));
    CHECK(target);
    target->profile = OamdRenderProfile::ooa_room_v1;
    CHECK(oamd_render::prepare_isf(*target, isf_matrices) == Error::none);
    const auto& table = isf_matrices[55]; // SR15.9.5.1, 5.x.4 outputs
    CHECK(table.inputs.size() == 30 && table.inputs.back().ring == OamdRing::zenith);
    for (const auto& [packet, db] : {std::pair{height_packet, -12.}, {constant_packet, -12.}, {equal_packet, -6.}}) {
        const auto config_frame = decode(packet);
        const auto& config = std::get<OamdTrim>(config_frame.elements.at(1).data).configs.at(7);
        oamd_render::IsfProjections projections(*target, config, false);
        for (std::size_t r = 0; r < table.inputs.size(); ++r) {
            const auto slot = table.inputs[r];
            const bool exempt = slot.ring == OamdRing::middle && config.surround_db;
            std::vector<double> row;
            CHECK(projections.row(slot, row, exempt) == Error::none);
            CHECK(row.size() == 10 && row[3] == 0);
            for (std::size_t col = 0; col < table.outputs.size(); ++col) {
                const auto factor = slot.ring == OamdRing::middle ? 1. : std::pow(10., db / 20);
                CHECK(row[col < 3 ? col : col + 1] == table.coefficients[r * table.outputs.size() + col] * factor);
            }
        }
    }
}

void cancellation() {
    const auto& stereo = isf_matrices[0];
    const double middle = stereo.coefficients[0], upper = stereo.coefficients[6];
    CHECK(std::abs(middle - .56612289) < 1e-7 && std::abs(upper - .61250198) < 1e-7);
    const double m1 = -.5 * upper / middle;
    const auto stimulus = [m1](Role role, unsigned i) {
        const double amplitude = role == Role::front_left ? m1 : role == Role::surround_left ? .5 : 0.;
        return static_cast<float>(amplitude * std::sin(.053 * i));
    };
    double neutral_peak{}, controlled_peak{};
    for (const auto& [packet, apply_height] : {std::pair{height_packet, true}, {constant_packet, true}, {default_packet, false},
                                               {disabled_packet, false}, {exempt_upper_packet, false},
                                               {exempt_constant_packet, false}}) {
        Stream stream;
        stream.submit(decode(packet), 0, 0, 0, {}, JocSignalStatus::ok, {}, stimulus);
        const auto frame = stream.take(1536);
        for (const auto profile : {OamdRenderer::profile, OamdRenderProfile::ooa_room_v1}) {
            const bool trimmed = profile == OamdRenderProfile::ooa_room_v1 && apply_height;
            auto setup = renderer(make_oamd_layout(Layout::stereo), isf_matrices, profile);
            const auto result = setup->process(*frame);
            CHECK(result.audio);
            for (const auto& plane : result.audio->planes) {
                for (unsigned i = 617; i < plane.size(); ++i) {
                    // QMF synthesis is linear. The two bound tracks share the same reconstructed wave.
                    const auto reference = 2. * frame->audio.row(3)[i];
                    const auto gain = trimmed ? -.22932422 : 0.;
                    CHECK(std::abs(plane[i] - gain * reference) < 2e-6);
                    auto& peak = trimmed ? controlled_peak : neutral_peak;
                    peak = std::max(peak, std::abs(static_cast<double>(plane[i])));
                }
            }
        }
    }
    CHECK(controlled_peak > .01 && neutral_peak < 2e-6);
    std::cout << "stereo cancellation peaks, neutral " << neutral_peak << ", -12 dB " << controlled_peak << '\n';
}

void overlapping_height_controls() {
    for (const auto& [packet, conflict] : {std::pair{height_packet, true}, {exempt_upper_packet, false}}) {
        Stream stream;
        auto processor = renderer(make_oamd_layout(Layout::stereo));
        stream.submit(decode(default_packet), 0, 0, 0, 3072);
        const auto first = stream.take(1536);
        CHECK(processor->process(*first).audio);
        stream.submit(decode(packet), 1536, 1);
        const auto second = stream.take(1536);
        const auto result = processor->process(*second);
        if (conflict) {
            CHECK(result.error == Error::ambiguous_frame_controls && result.diagnostic);
            CHECK(result.diagnostic->source == first->audio_owner && result.diagnostic->slot_index == 3);
        } else {
            CHECK(result.error == Error::none && result.audio);
        }
    }
}

void constant_boundaries() {
    const auto render = [](const char* packet, Layout layout, Error error, unsigned slot = 0) {
        Stream stream;
        stream.submit(decode(packet));
        const auto frame = stream.take(1536);
        auto result = renderer(make_oamd_layout(layout))->process(*frame);
        CHECK(result.error == error);
        if (error == Error::none) {
            CHECK(result.audio);
            return result.audio->planes;
        }
        CHECK(!result.audio && result.diagnostic);
        CHECK(result.diagnostic->source == frame->audio_owner && result.diagnostic->slot_index == slot);
        return std::vector<std::vector<float>>{};
    };
    for (const auto layout : {Layout::stereo, Layout::surround_5_1_4}) {
        const auto pure = render(height_packet, layout, Error::none);
        CHECK(render(constant_packet, layout, Error::none) == pure);
        CHECK(render(equivalent_packet, layout, Error::none) == pure);
        CHECK(render(equal_packet, layout, Error::none) == render(pure_equal_packet, layout, Error::none));
        CHECK(render(centre_constant_packet, layout, Error::none) == pure);
        render(active_middle_packet, layout, Error::unsupported_isf_trim);
        render(varying_packet, layout, Error::unsupported_isf_trim, 3);
        render(absent_height_packet, layout, Error::unsupported_isf_trim, 3);
        render(top_constant_packet, layout, Error::unsupported_balance, 3);
        const auto upper = render(inactive_middle_packet, layout, Error::none);
        Stream reference;
        auto inactive = decode(height_packet);
        auto& objects = std::get<OamdObjects>(inactive.elements[0].data).updates[0].objects;
        for (unsigned i = 0; i < 3; ++i) objects[i].active = false;
        reference.submit(inactive);
        const auto baseline = renderer(make_oamd_layout(layout))->process(*reference.take(1536));
        CHECK(baseline.audio && upper == baseline.audio->planes);
    }
    render(warp_constant_packet, Layout::surround_5_1_4, Error::unsupported_warp);
    for (const auto layout : {Layout::surround_7_1_2_top_side, Layout::surround_7_1_4})
        CHECK(render(warp_constant_packet, layout, Error::none) == render(constant_packet, layout, Error::none));
}

void overlapping_constant_controls() {
    for (const auto* packet : {constant_packet, equivalent_packet, height_packet, equal_packet}) {
        Stream stream;
        auto processor = renderer(make_oamd_layout(Layout::stereo));
        stream.submit(decode(constant_packet), 0, 0, 0, 3072);
        const auto first = stream.take(1536);
        CHECK(processor->process(*first).audio);
        stream.submit(decode(packet), 1536, 1);
        const auto second = stream.take(1536);
        const auto result = processor->process(*second);
        if (packet == equal_packet) {
            CHECK(result.error == Error::ambiguous_frame_controls && result.diagnostic);
            CHECK(result.diagnostic->source == first->audio_owner && result.diagnostic->slot_index == 3);
        } else {
            CHECK(result.audio && result.error == Error::none);
            const auto& table = isf_matrices[0];
            for (unsigned out = 0; out < 2; ++out) {
                for (unsigned n = 0; n < 1536; ++n) {
                    double expected{};
                    for (unsigned i = 0; i < 4; ++i)
                        expected += second->audio.row(i)[n] * table.coefficients[2 * i + out] *
                                    (i == 3 ? std::pow(10., -.6) : 1.);
                    CHECK(std::abs(result.audio->planes[out][n] - expected) < 2e-6);
                }
            }
        }
    }
}

void interrupted_constant_ramp() {
    const auto layout = make_oamd_layout(Layout::surround_5_1_4);
    auto processor = renderer(layout);
    const auto& table = isf_matrices[5];
    double worst{};
    const auto run = [&](unsigned chunk) {
        Stream stream;
        std::vector<std::vector<float>> pcm(layout.size());
        for (unsigned owner = 0; owner < 2; ++owner) {
            const auto native = decode(owner == 0 ? slow_packet : equal_packet);
            const auto& update = std::get<OamdObjects>(native.elements[0].data).updates[0];
            CHECK(update.start_sample == 32 && update.ramp_samples == (owner == 0 ? 2047 : 7));
            stream.submit(native, owner * 1536, owner);
            for (unsigned remaining = 1536; remaining;) {
                const auto count = std::min(chunk, remaining);
                remaining -= count;
                const auto frame = stream.take(count);
                const auto result = processor->process(*frame);
                CHECK(result.audio);
                for (unsigned out = 0; out < layout.size(); ++out) {
                    const unsigned column = out > 3 ? out - 1 : out;
                    for (unsigned n = 0; n < count; ++n) {
                        const auto t = result.audio->info.start_sample + n;
                        double expected{};
                        if (layout[out].role != Role::lfe) {
                            for (unsigned row = 0; row < 4; ++row) {
                                const double first = row == 3 ? std::pow(10., -.6) : 1.;
                                const double last = row == 3 ? std::pow(10., -.3) : 1.;
                                // At 1567 the first ramp has advanced 1536/2048 = 3/4.
                                const double gain = t < 1568 ? first * std::clamp((t - 31) / 2048., 0., 1.) :
                                    std::lerp(.75 * first, last, std::clamp((t - 1567) / 8., 0., 1.));
                                expected += frame->audio.row(row)[n] * table.coefficients[9 * row + column] * gain;
                            }
                        }
                        worst = std::max(worst, std::abs(result.audio->planes[out][n] - expected));
                        CHECK(std::abs(result.audio->planes[out][n] - expected) < 2e-6);
                    }
                    const auto& samples = result.audio->planes[out];
                    pcm[out].insert(pcm[out].end(), samples.begin(), samples.end());
                }
            }
        }
        return pcm;
    };
    const auto entire = run(1536);
    processor->reset(7);
    CHECK(run(257) == entire);
    processor->reset(7);
    CHECK(run(1536) == entire);
    std::cout << "constant trim interrupted ramp, reset and 257/1536 slices, max PCM error " << worst << '\n';
}

void controls_and_provenance() {
    constexpr auto upper_centre = "0620214000e00fa841681010020040080100200400801000";
    constexpr auto exempt_surround = "0620215000e00f1084216810280500a0140280500a014028f8";
    constexpr auto listener = "0620215000e00f10842170110b90b90b90b90b90b90b90b90b80";
    constexpr auto upper_listener = "0620214000e00fa84170110b90b90b90b90b90b90b90b90b80";
    constexpr auto top = "0620215000e00f10842170108388388388388388388388388380";
    constexpr auto warp = "0620215000e00f1084210088"; // Global warp, trim disabled.
    const auto check = [](const char* packet, Layout layout, Error expected, unsigned slot = 0,
                          std::span<const OamdIsfMatrixView> tables = isf_matrices) {
        Stream stream;
        auto native = decode(packet);
        stream.submit(native);
        auto frame = stream.take(1536);
        auto actual = renderer(make_oamd_layout(layout), tables)->process(*frame);
        CHECK(actual.error == expected);
        if (expected == Error::none) {
            // Mutually exclusive ring/target tools and slot overrides select the standard row.
            std::erase_if(native.elements, [](const auto& el) { return std::holds_alternative<OamdTrim>(el.data); });
            Stream reference;
            reference.submit(native);
            auto neutral = renderer(make_oamd_layout(layout), tables)->process(*reference.take(1536));
            CHECK(actual.audio && neutral.audio && neutral.audio->planes == actual.audio->planes);
            CHECK(std::ranges::any_of(actual.audio->planes, [](const auto& plane) {
                return std::ranges::any_of(plane, [](float s) { return std::abs(s) > .01f; });
            }));
        } else {
            CHECK(!actual.audio && actual.diagnostic);
            CHECK(actual.diagnostic->source == frame->updates.at(0).source);
            CHECK(actual.diagnostic->element_index == frame->updates.at(0).element_index);
            CHECK(actual.diagnostic->slot_index == slot);
        }
    };
    check(positive_centre_packet, Layout::stereo, Error::unsupported_isf_trim);
    check(positive_centre_packet, Layout::surround_5_1, Error::none);
    check(upper_centre, Layout::stereo, Error::none);
    check(surround_packet, Layout::surround_7_1, Error::unsupported_isf_trim);
    check(exempt_surround, Layout::stereo, Error::none);
    check(listener, Layout::surround_5_1, Error::unsupported_balance);
    check(upper_listener, Layout::surround_5_1, Error::none);
    check(top, Layout::surround_5_1, Error::unsupported_balance, 3);
    check(warp, Layout::surround_5_1_2_top_side, Error::unsupported_warp);
    check(warp, Layout::surround_7_1_2_top_side, Error::none);
    check(height_packet, Layout::stereo, Error::missing_isf_matrix, 0, {});
}

constexpr std::array<std::array<double, 3>, 9> reference_positions{{
    {0, 0, 0}, {1, 0, 0}, {.5, 0, 0}, {0, .5, 0}, {1, .5, 0},
    {.25, .25, 1}, {.75, .25, 1}, {.25, .75, 1}, {.75, .75, 1},
}};

std::array<double, 2> copan(double fraction) {
    if (fraction <= 0) return {1, 0};
    if (fraction >= 1) return {0, 1};
    const double angle = fraction * std::numbers::pi / 2;
    return {std::cos(angle), std::sin(angle)};
}

using ReferenceRow = std::array<double, 11>;

// Closed-form projection in ISF column order. The reference sources are
// exclusively on the floor or height plane.
ReferenceRow projected(std::size_t target, std::array<double, 3> q) {
    const auto [x, y, z] = q;
    const auto [left, right] = copan(x);
    ReferenceRow row{};
    if (target == 0) {
        row[0] = left;
        row[1] = right;
        return row;
    }
    if (target >= 3 && z == 1) {
        const auto [tl, tr] = copan(2 * (x - .25));
        if (target == 4 || target == 6) {
            const auto col = target == 4 ? 5 : 7;
            const auto [front, rear] = copan(2 * (y - .25));
            row[col] = front * tl;
            row[col + 1] = front * tr;
            row[col + 2] = rear * tl;
            row[col + 3] = rear * tr;
        } else {
            const auto col = target == 3 ? 5 : 7;
            row[col] = tl;
            row[col + 1] = tr;
        }
        return row;
    }
    const auto [front, side] = copan(2 * y);
    const auto [side_at_back, rear] = copan(2 * y - 1);
    const auto [fl, c_left] = copan(2 * x);
    const auto [c_right, fr] = copan(2 * x - 1);
    const bool rear_pair = target == 2 || target == 5 || target == 6;
    const double sides = rear_pair ? side * side_at_back : side;
    row[0] = x <= .5 ? front * fl : 0;
    row[1] = x >= .5 ? front * fr : 0;
    row[2] = front * (x <= .5 ? c_left : c_right);
    row[3] = sides * left;
    row[4] = sides * right;
    if (rear_pair) {
        row[5] = rear * left;
        row[6] = rear * right;
    }
    return row;
}

double linear_db(double db) { return std::pow(10., db / 20); }

// Calculate a fixed neutral residual separately and add the controlled sends.
// This oracle shares the supplied tables with the renderer and computes its own
// projection, weighting, and accumulation.
ReferenceRow reference_row(unsigned format, std::size_t target, std::size_t input,
                           const OamdTrimConfig& trim, bool request_warp) {
    const auto& neutral = isf_matrices[10 * format + modes[target]];
    const auto& ref = isf_matrices[10 * format + 5];
    const bool middle = neutral.inputs[input].ring == OamdRing::middle;
    const bool custom = trim.mode == OamdTrimMode::custom;
    const bool warp = request_warp && (target == 1 || target == 3 || target == 4);
    const double b = custom ? (middle ? trim.balance_listener : trim.balance_top_bottom).value_or(0) : 0;
    const double height = custom ? trim.height_db.value_or(0) : 0;
    const double surround = custom ? trim.surround_db.value_or(0) : 0;
    const double centre = custom && target == 0 ? trim.centre_db.value_or(0) : 0;
    const double ring_db = middle ? 0 : height;
    ReferenceRow residual{}, controlled{};
    for (std::size_t col = 0; col < neutral.outputs.size(); ++col)
        residual[col] = neutral.coefficients[input * neutral.outputs.size() + col];
    for (std::size_t k = 0; k < reference_positions.size(); ++k) {
        const auto before = projected(target, reference_positions[k]);
        auto pos = reference_positions[k];
        if (warp) pos[1] = std::min(1., 2 * pos[1]);
        pos[1] = std::lerp(pos[1], b > 0 ? 1. : 0., std::abs(b));
        const auto after = projected(target, pos);
        const double centre_weight = middle ? std::clamp((.15 - std::max(std::abs(pos[0] - .5), pos[1])) / .1,
                                                         0., 1.) : 0.;
        const double send_db = centre * centre_weight + std::max(std::min(surround, height),
                                                                ring_db + surround * std::min(1., 2 * pos[1]));
        const double send = ref.coefficients[input * reference_positions.size() + k];
        for (std::size_t col = 0; col < neutral.outputs.size(); ++col) {
            residual[col] -= send * before[col];
            controlled[col] += linear_db(send_db) * send * after[col];
        }
    }
    for (std::size_t col = 0; col < neutral.outputs.size(); ++col)
        controlled[col] += linear_db(ring_db) * residual[col];
    return controlled;
}

OamdTrimConfig custom_trim(double centre, double surround, double height,
                           double listener = 0, double top = 0) {
    const auto field = [](double value) -> std::optional<double> {
        return value == 0 ? std::nullopt : std::optional(value);
    };
    return {OamdTrimMode::custom, field(centre), field(surround), field(height), field(top), field(listener)};
}

OamdFrame with_controls(OamdFrame frame, const OamdTrimConfig& config, bool warp = false) {
    auto& trim = std::get<OamdTrim>(frame.elements.at(1).data);
    trim.mode = config.mode;
    trim.warp_mode = warp;
    trim.configs.assign(config.mode == OamdTrimMode::custom ? 9 : 0, config);
    return frame;
}

std::size_t full_band_index(std::size_t channel) { return channel < 3 ? channel : channel - 1; }

bool same_pcm(std::span<const float> a, std::span<const float> b) {
    const auto bits = [](float x) { return std::bit_cast<std::uint32_t>(x); };
    return std::ranges::equal(a, b, std::equal_to{}, bits, bits);
}

bool same_pcm(const RenderedAudio& a, const RenderedAudio& b) {
    return std::ranges::equal(a.planes, b.planes, [](const auto& x, const auto& y) { return same_pcm(x, y); });
}

struct ReversedTable {
    explicit ReversedTable(const OamdIsfMatrixView& table)
        : inputs(table.inputs.rbegin(), table.inputs.rend()), outputs(table.outputs.rbegin(), table.outputs.rend()),
          coefficients(table.coefficients.rbegin(), table.coefficients.rend()) {}

    OamdIsfMatrixView view() const { return {inputs, outputs, coefficients}; }

    std::vector<OamdIsfSlot> inputs;
    std::vector<IsfOutputSpeaker> outputs;
    std::vector<float> coefficients;
};

// ooa_isf_916_approx_v1 renders the bound ISF slots to 9.1.6 as ISF reference
// v1 renders them to 7.1.4: each shared speaker carries the same samples, the
// wides and top sides stay silent, and the default and reference profiles refuse.
void approximate_9_1_6_pcm(const std::array<const char*, 5>& packets) {
    constexpr auto approx = OamdRenderProfile::ooa_isf_916_approx_v1;
    std::size_t planes{};
    for (std::size_t fmt = 0; fmt < packets.size(); ++fmt) {
        double energy{};
        const auto native = decode(packets[fmt]);
        auto layout = make_oamd_layout(Layout::surround_9_1_6);
        std::ranges::reverse(layout);
        auto processor = renderer(layout, isf_matrices, approx);
        auto seven = renderer(make_oamd_layout(Layout::surround_7_1_4), isf_matrices, reference_v1);
        Stream stream;
        stream.submit(native);
        for (unsigned count : {612u, 3u, 921u}) {
            const auto bound = stream.take(count);
            const auto result = processor->process(*bound);
            const auto expected = seven->process(*bound);
            CHECK(result.audio && expected.audio);
            for (std::size_t out = 0; out < layout.size(); ++out) {
                const auto& actual = result.audio->planes[out];
                const auto& want_layout = expected.audio->layout;
                const auto match = std::ranges::find(want_layout, layout[out].role, &Speaker::role);
                if (match == want_layout.end()) {
                    CHECK(std::ranges::all_of(actual, [](float x) { return x == 0; }));
                } else {
                    const auto& want = expected.audio->planes[match - want_layout.begin()];
                    CHECK(same_pcm(actual, want));
                    for (float x : want) energy += double(x) * x;
                }
                ++planes;
            }
        }
        CHECK(energy > .1);
        for (auto profile : {OamdRenderer::profile, OamdRenderProfile::ooa_room_v1, reference_v1}) {
            auto refused = renderer(layout, isf_matrices, profile);
            Stream again;
            again.submit(native);
            CHECK(refused->process(*again.take(612)).error == Error::missing_isf_matrix);
        }
    }
    std::cout << "9.1.6 approximation: " << packets.size() << " bound formats, " << planes
              << " planes equal to ISF reference v1 at 7.1.4 or silent\n";
}

void reference_matrix_oracle() {
    const auto trim = custom_trim(6, -16, -6, .5, -.5);
    double worst{}, peak{}, largest_row_energy{};
    std::size_t rows{};
    for (unsigned fmt = 0; fmt < 6; ++fmt) {
        for (std::size_t p = 0; p < presets.size(); ++p) {
            const auto canonical = make_oamd_layout(presets[p]);
            auto layout = canonical;
            std::ranges::reverse(layout);
            auto target = oamd_render::qualify(layout);
            auto original = oamd_render::qualify(canonical);
            CHECK(target && original);
            target->profile = original->profile = reference_v1;
            CHECK(oamd_render::prepare_isf(*original, isf_matrices) == Error::none);
            const auto& table = isf_matrices[10 * fmt + modes[p]];
            const auto& ref = isf_matrices[10 * fmt + 5];
            const ReversedTable reversed_target(table), reversed_ref(ref);
            const std::array bank{reversed_ref.view(), reversed_target.view()};
            CHECK(oamd_render::prepare_isf(*target, std::span(bank).first(p == 4 ? 1 : 2)) == Error::none);
            const bool warp = p == 1 || p == 3 || p == 4;
            oamd_render::IsfProjections ordered(*original, trim, warp), reversed(*target, trim, warp);
            for (std::size_t i = 0; i < table.inputs.size(); ++i) {
                const auto expected = reference_row(fmt, p, i, trim, warp);
                std::vector<double> actual, normal_order;
                CHECK(reversed.row(table.inputs[i], actual) == Error::none);
                CHECK(ordered.row(table.inputs[i], normal_order) == Error::none);
                CHECK(actual.size() == layout.size());
                CHECK(std::ranges::equal(actual, std::views::reverse(normal_order)));
                double row_energy{};
                for (std::size_t out = 0; out < layout.size(); ++out) {
                    const std::size_t canonical_channel = layout.size() - 1 - out;
                    const double sample = actual[out];
                    const double want = layout[out].role == Role::lfe ? 0 : expected[full_band_index(canonical_channel)];
                    const double error = std::abs(sample - want);
                    CHECK(error < 2e-12);
                    worst = std::max(worst, error);
                    peak = std::max(peak, std::abs(sample));
                    row_energy += sample * sample;
                }
                largest_row_energy = std::max(largest_row_energy, row_energy);
                ++rows;
            }
        }
    }
    std::cout << "ISF reference matrix: " << rows << " rows, max absolute error " << worst
              << ", peak coefficient " << peak << ", maximum row energy " << largest_row_energy << '\n';
}

const auto& source_update(const OamdFrame& frame) {
    return std::get<OamdObjects>(frame.elements.at(0).data).updates.at(0);
}

void isolate_slot(OamdFrame& frame, std::size_t slot, double db) {
    auto& update = std::get<OamdObjects>(frame.elements.at(0).data).updates.at(0);
    for (std::size_t i = 0; i < update.objects.size(); ++i) update.objects[i].active = i == slot;
    update.objects[slot].gain_db.value = db;
}

// SR3.1.0.0, M2 and U1 separately. Unshifted 504 sends vanish on the
// four extra speakers. Both profiles apply the same balance residual.
void balanced_9_1_6_pcm(OamdRenderProfile profile) {
    const auto layout = make_oamd_layout(Layout::surround_9_1_6);
    const bool overlap = profile == OamdRenderProfile::ooa_isf_overlap_v1;
    constexpr std::array channels{8u, 9u, 12u, 13u}; // Lw, Rw, Tsl, Tsr
    std::array<double, 4> peaks{};
    double worst{};
    for (const auto slot : {1u, 3u}) {
        auto native = with_controls(decode(default_packet), {OamdTrimMode::custom});
        std::get<OamdTrim>(native.elements.at(1).data).configs[8] = custom_trim(0, 0, 0, -.5, .5);
        isolate_slot(native, slot, -6.);

        // M2 moves Ls/Rs from Y=.5 to .25, between front and wide.
        // U1 moves Tfl/Tfr to .625, halfway from top side to rear; the
        // rear sends move beyond the last row and stay on the rear pair.
        const auto sends = isf_matrices[5].coefficients.subspan(slot * 9, 9); // 504
        const double wide = std::sin(std::numbers::pi / 2 * .25 / .2929);
        const double side = std::numbers::sqrt2 / 2;
        std::array gains{wide * sends[3], wide * sends[4], side * sends[5], side * sends[6]};
        if (overlap) {
            const auto row = isf_matrices[7].coefficients.subspan(slot * 11, 11); // 704
            const auto middle = [](double a, double b, double t) {
                if (a * b <= 0) return 0.;
                return std::copysign(1 / std::sqrt((1 - t) / (a * a) + t / (b * b)), a);
            };
            for (unsigned i = 0; i < 2; ++i) {
                gains[i] += middle(row[i], row[3 + i], .2929 / .5);
                gains[2 + i] += middle(row[7 + i], row[9 + i], .5);
            }
        }

        Stream whole, split;
        whole.submit(native);
        split.submit(native);
        const auto full = renderer(layout, isf_matrices, profile)->process(*whole.take(1536));
        CHECK(full.audio && full.audio->info.start_sample == -577);
        auto processor = renderer(layout, isf_matrices, profile);
        unsigned offset{};
        for (const unsigned count : {612u, 3u, 921u}) {
            const auto frame = split.take(count);
            const auto part = processor->process(*frame);
            CHECK(part.audio && part.audio->info.start_sample == full.audio->info.start_sample + offset);
            for (std::size_t ch = 0; ch < layout.size(); ++ch)
                CHECK(same_pcm(part.audio->planes[ch], std::span(full.audio->planes[ch]).subspan(offset, count)));
            for (unsigned n = 0; n < count; ++n) {
                CHECK(part.audio->planes[3][n] == 0); // ISF never feeds the LFE.
                const double phase = std::clamp((frame->audio.info().start_sample + n - 31) / 8., 0., 1.);
                const double source = frame->audio.row(slot)[n] * linear_db(-6.) * phase;
                // U1 has equal 704 and 504 upper sends. Either balance sign
                // excites the top sides, but +.5 leaves only the neutral
                // residual at the front: zero for ID 4, (1/sqrt(2)-1) for ID 5.
                if (slot == 3) {
                    for (unsigned i = 0; i < 2; ++i) {
                        const auto front = part.audio->planes[10 + i][n];
                        if (overlap)
                            CHECK(std::abs(front - source * (side - 1) * sends[5 + i]) < 2e-6);
                        else
                            CHECK(front == 0);
                    }
                }
                for (std::size_t i = 0; i < channels.size(); ++i) {
                    const double sample = part.audio->planes[channels[i]][n];
                    const double error = std::abs(sample - source * gains[i]);
                    CHECK(error < 2e-6);
                    worst = std::max(worst, error);
                    peaks[i] = std::max(peaks[i], std::abs(sample));
                }
            }
            offset += count;
        }
    }
    CHECK(std::ranges::all_of(peaks, [](double peak) { return peak > .001; }));
    std::cout << "9.1.6 profile " << static_cast<unsigned>(profile)
              << " M2/U1 balance: 1536 vs 612/3/921, max PCM error " << worst
              << ", Lw/Rw/Tsl/Tsr peaks " << peaks[0] << "/" << peaks[1] << "/" << peaks[2] << "/" << peaks[3]
              << ", LFE zero\n";
}

void reference_pcm_grid() {
    const auto combined = custom_trim(6, -16, -6, .5, -.5);
    constexpr std::array config_index{0, 1, 2, 4, 7, 5, 8};
    double worst{}, peak{}, max_energy_ratio{};
    double minimum_change = std::numeric_limits<double>::infinity(), min_energy_ratio = minimum_change;
    for (unsigned fmt = 0; fmt < pcm_packets.size(); ++fmt) {
        const auto constant = decode(pcm_packets[fmt]);
        for (std::size_t p = 0; p < presets.size(); ++p) {
            auto native = with_controls(constant, combined, true);
            auto& trim = std::get<OamdTrim>(native.elements.at(1).data);
            trim.configs.assign(9, {});
            trim.configs[config_index[p]] = combined;
            if (presets[p] == Layout::surround_7_1_4) trim.configs[7] = custom_trim(0, 0, -1.5);
            const auto& exemptions = trim.disable_for_object;
            const auto& update = source_update(native);
            const auto canonical = make_oamd_layout(presets[p]);
            auto layout = canonical;
            std::ranges::reverse(layout);
            const ReversedTable ref(isf_matrices[10 * fmt + 5]);
            const ReversedTable target(isf_matrices[10 * fmt + modes[p]]);
            const std::array bank{ref.view(), target.view()};
            auto processor = renderer(layout, std::span(bank).first(p == 4 ? 1 : 2), reference_v1);
            auto ordered = renderer(canonical, isf_matrices, reference_v1);
            auto baseline = renderer(layout);
            std::vector<ReferenceRow> gains;
            for (std::size_t i = 0; i < update.objects.size(); ++i) {
                const bool exempt = !exemptions.empty() && exemptions[i];
                auto row = reference_row(fmt, p, i, exempt ? OamdTrimConfig{} : combined, true);
                for (double& coefficient : row) {
                    const auto& object = update.objects[i];
                    coefficient *= object.active ? linear_db(object.gain_db.value.value()) : 0;
                }
                gains.push_back(row);
            }
            Stream stream, old;
            stream.submit(native);
            old.submit(constant);
            double change{}, energy{}, prior_energy{};
            for (const unsigned count : {612u, 3u, 921u}) {
                const auto frame = stream.take(count);
                const auto result = processor->process(*frame);
                const auto original = ordered->process(*frame);
                const auto prior = baseline->process(*old.take(count));
                CHECK(result.error == Error::none && result.audio && original.audio && prior.audio);
                const auto& audio = *result.audio;
                CHECK(std::ranges::equal(audio.layout, layout, std::equal_to{}, &Speaker::role, &Speaker::role));
                for (std::size_t out = 0; out < layout.size(); ++out) {
                    const auto canonical_channel = layout.size() - 1 - out;
                    CHECK(same_pcm(audio.planes[out], original.audio->planes[canonical_channel]));
                    const auto col = full_band_index(canonical_channel);
                    for (unsigned n = 0; n < count; ++n) {
                        const auto time = audio.info.start_sample + n;
                        const double phase = std::clamp((time - 31) / 8., 0., 1.);
                        double expected{};
                        if (layout[out].role != Role::lfe) {
                            for (std::size_t r = 0; r < gains.size(); ++r)
                                expected += frame->audio.row(r)[n] * gains[r][col] * phase;
                        }
                        const double sample = audio.planes[out][n];
                        const double before = prior.audio->planes[out][n];
                        const double residual = std::abs(sample - expected);
                        CHECK(residual < 2e-6);
                        worst = std::max(worst, residual);
                        peak = std::max(peak, std::abs(sample));
                        change = std::max(change, std::abs(sample - before));
                        energy += sample * sample;
                        prior_energy += before * before;
                    }
                }
            }
            CHECK(change > .01 && prior_energy > 0);
            minimum_change = std::min(minimum_change, change);
            min_energy_ratio = std::min(min_energy_ratio, energy / prior_energy);
            max_energy_ratio = std::max(max_energy_ratio, energy / prior_energy);
        }
    }
    std::cout << "ISF reference PCM: " << pcm_packets.size() << " formats x " << presets.size()
              << " targets, max absolute error " << worst
              << ", peak sample " << peak << ", minimum per-case peak change " << minimum_change
              << ", energy ratio " << min_energy_ratio << " to " << max_energy_ratio << '\n';
}

void reference_exact_paths() {
    for (std::size_t fmt = 0; fmt < pcm_packets.size(); ++fmt) {
        for (const auto target : presets) {
            const auto layout = make_oamd_layout(target);
            const auto neutral = decode(pcm_packets[fmt]);
            for (const auto& metadata : {with_controls(neutral, {}), with_controls(neutral, {OamdTrimMode::disabled}),
                                        with_controls(neutral, custom_trim(0, 0, 0)),
                                        neutral, decode(constant_pcm_packets[fmt])}) {
                Stream stream;
                stream.submit(metadata);
                const auto frame = stream.take(1536);
                const auto actual = renderer(layout, isf_matrices, reference_v1)->process(*frame);
                const auto want = renderer(layout)->process(*frame);
                CHECK(actual.audio && want.audio && same_pcm(*actual.audio, *want.audio));
                const auto& trim = std::get<OamdTrim>(metadata.elements.at(1).data);
                if (trim.mode != OamdTrimMode::custom) {
                    const auto defaults = renderer(layout, isf_matrices, OamdRenderer::profile)->process(*frame);
                    CHECK(defaults.audio && same_pcm(*actual.audio, *defaults.audio));
                }
            }
        }
    }
}

void polar_centre_trim() {
    // An isolated centre correction on the 504 reference projects to a
    // symmetric stereo pair with the same coefficient under either pan law.
    auto native = decode(positive_centre_packet);
    isolate_slot(native, 1, -6.);
    Stream stream, flat;
    stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, 1);
    flat.submit(with_controls(native, {}), 0, 0, 0, {}, JocSignalStatus::ok, 1);
    const auto source = stream.take(1536), untrimmed = flat.take(1536);
    const auto layout = make_oamd_layout(Layout::stereo);
    const auto delta = [&](OamdRenderProfile profile) {
        auto a = renderer(layout, isf_matrices, profile)->process(*source);
        auto b = renderer(layout, isf_matrices, profile)->process(*untrimmed);
        CHECK(a.audio && b.audio);
        auto planes = a.audio->planes;
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned n = 0; n < 1536; ++n) planes[c][n] -= b.audio->planes[c][n];
        return planes;
    };
    const auto expected = delta(reference_v1);
    const auto actual = delta(OamdRenderProfile::ooa_polar_v1);
    double peak{};
    for (unsigned c = 0; c < 2; ++c)
        for (unsigned n = 0; n < 1536; ++n) {
            peak = std::max(peak, std::abs(double(expected[c][n])));
            CHECK(std::abs(actual[c][n] - expected[c][n]) < 2e-6);
        }
    CHECK(peak > 0.001);
}

void reference_stereo_vectors() {
    // Independently evaluated from the ETSI float32 matrices and the analytic
    // stereo projection. M2 and U1 are exercised as isolated reconstructed slots.
    constexpr auto stereo = Layout::stereo;
    const auto layout = make_oamd_layout(stereo);
    struct Case {
        unsigned slot;
        const char* packet;
        std::array<double, 2> coefficients;
    };
    const std::array cases{
        Case{1, "0620215000e00f1084216810180300600c0180300600c01800", {1.326840497478528, -.15479076661201008}},
        Case{1, positive_centre_packet, {1.2672288813447878, -.21440238274575027}},
        Case{1, surround_packet, {.8644755975334333, -.247242939006303}},
        Case{3, strong_surround_packet, {-.2983576690493177, -.2983576690493177}},
        Case{3, "0620215000e00f10842104408346068c0d181a30346068c0d181a3034600", {.15385354100068868, .15385354100068868}},
    };
    double worst{}, inverted_peak{};
    for (const auto& test : cases) {
        auto native = decode(test.packet);
        isolate_slot(native, test.slot, -6.);
        auto untrimmed = with_controls(native, {});
        Stream stream, old;
        stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, test.slot);
        old.submit(untrimmed, 0, 0, 0, {}, JocSignalStatus::ok, test.slot);
        const auto frame = stream.take(1536);
        const auto rendered = renderer(layout, isf_matrices, reference_v1)->process(*frame);
        const auto neutral = renderer(layout)->process(*old.take(1536));
        CHECK(rendered.audio && neutral.audio);
        for (unsigned col = 0; col < 2; ++col) {
            for (unsigned n = 0; n < 1536; ++n) {
                const auto absolute = frame->audio.info().start_sample + n;
                const double phase = std::clamp((absolute - 31) / 8., 0., 1.);
                const double expected = phase * frame->audio.row(test.slot)[n] * linear_db(-6.) * test.coefficients[col];
                const double sample = rendered.audio->planes[col][n];
                const double discrepancy = std::abs(sample - expected);
                CHECK(discrepancy < 2e-6);
                worst = std::max(worst, discrepancy);
                if (test.slot == 3 && test.coefficients[col] < 0 && std::abs(sample) > 1e-4) {
                    CHECK(sample * neutral.audio->planes[col][n] < 0);
                    inverted_peak = std::max(inverted_peak, std::abs(sample));
                }
            }
        }
    }
    CHECK(inverted_peak > .01);
    std::cout << "ISF reference stereo fixed vectors: max PCM error " << worst
              << ", inverted PCM peak " << inverted_peak << '\n';
}

void reference_signed_cancellation() {
    const auto layout = make_oamd_layout(Layout::stereo);
    auto native = decode(strong_surround_packet);
    isolate_slot(native, 0, 0.);
    auto& upper = std::get<OamdObjects>(native.elements.at(0).data).updates.at(0).objects.at(3);
    upper.active = true;
    upper.gain_db.value = -6.;
    // Correlate M1 and U1 using independently computed signed stereo endpoints.
    constexpr double m1 = .8506363206204297, u1 = -.2983576690493177;
    const double m1_amplitude = -.5 * u1 * linear_db(-6.) / m1;
    const auto stimulus = [m1_amplitude](Role role, unsigned n) {
        const double amplitude = role == Role::front_left ? m1_amplitude : role == Role::surround_left ? .5 : 0.;
        return static_cast<float>(amplitude * std::sin(.053 * n));
    };
    Stream stream;
    stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, {}, stimulus);
    const auto frame = stream.take(1536);
    const auto result = renderer(layout, isf_matrices, reference_v1)->process(*frame);
    CHECK(result.audio);
    double cancelled_peak{}, unsummed_peak{};
    for (const auto& plane : result.audio->planes) {
        for (unsigned n = 617; n < 1536; ++n) {
            const double a = frame->audio.row(0)[n] * m1, b = frame->audio.row(3)[n] * u1 * linear_db(-6.);
            CHECK(std::abs(plane[n] - (a + b)) < 2e-6);
            cancelled_peak = std::max(cancelled_peak, std::abs(static_cast<double>(plane[n])));
            unsummed_peak = std::max(unsummed_peak, std::max(std::abs(a), std::abs(b)));
        }
    }
    CHECK(cancelled_peak < 2e-6 && unsummed_peak > .02);
    std::cout << "ISF reference signed cancellation: peak " << cancelled_peak
              << ", independent input peak " << unsummed_peak << '\n';
}

void reference_directionality() {
    struct Case {
        std::size_t target, slot;
        OamdTrimConfig trim;
        bool warp, exempt, changes_pcm;
    };
    const auto listener = custom_trim(0, 0, 0, 1.);
    const auto top = custom_trim(0, 0, 0, 0., -1.);
    const std::array cases{
        Case{4, 1, listener, false, false, true},
        Case{4, 1, listener, false, true, false},
        Case{4, 3, top, false, false, true},
        Case{4, 3, top, false, true, false},
        Case{4, 3, {}, true, false, true},
        Case{4, 3, top, true, true, true},
        Case{0, 1, listener, true, false, false},
        Case{5, 3, {}, true, false, false},
    };
    double min_change = std::numeric_limits<double>::infinity(), worst{};
    for (const auto& test : cases) {
        auto native = with_controls(decode(default_packet), test.trim, test.warp);
        isolate_slot(native, test.slot, 0.);
        if (test.exempt) std::get<OamdTrim>(native.elements.at(1).data).disable_for_object.assign(4, true);
        Stream stream, old;
        stream.submit(native, 0, 0, 0, {}, JocSignalStatus::ok, test.slot);
        old.submit(with_controls(native, {}), 0, 0, 0, {}, JocSignalStatus::ok, test.slot);
        const auto frame = stream.take(1536);
        const auto layout = make_oamd_layout(presets[test.target]);
        const auto result = renderer(layout, isf_matrices, reference_v1)->process(*frame);
        const auto neutral = renderer(layout)->process(*old.take(1536));
        CHECK(result.audio && neutral.audio);
        if (!test.changes_pcm) CHECK(same_pcm(*result.audio, *neutral.audio));
        const auto row = reference_row(0, test.target, test.slot, test.exempt ? OamdTrimConfig{} : test.trim, test.warp);
        double change{};
        for (std::size_t out = 0; out < layout.size(); ++out) {
            for (unsigned n = 0; n < 1536; ++n) {
                const double phase = std::clamp((frame->audio.info().start_sample + n - 31) / 8., 0., 1.);
                const double expected = layout[out].role == Role::lfe ? 0. :
                    phase * frame->audio.row(test.slot)[n] * row[full_band_index(out)];
                const double sample = result.audio->planes[out][n];
                const double error = std::abs(sample - expected);
                CHECK(error < 2e-6);
                worst = std::max(worst, error);
                change = std::max(change, std::abs(sample - neutral.audio->planes[out][n]));
            }
        }
        if (test.changes_pcm) {
            CHECK(change > .01);
            min_change = std::min(min_change, change);
        }
    }
    std::cout << "ISF reference directional controls: max PCM error " << worst
              << ", minimum directional peak change " << min_change << '\n';
}

void reference_table_diagnostics() {
    auto native = decode(default_packet);
    isolate_slot(native, 3, 0.);
    Stream stream;
    stream.submit(native);
    const auto frame = stream.take(1536);
    const auto stereo = make_oamd_layout(Layout::stereo);
    const std::span target(isf_matrices, 1);
    const std::span reference(isf_matrices + 5, 1);
    for (const auto bank : {target, reference}) {
        const auto result = renderer(stereo, bank, reference_v1)->process(*frame);
        CHECK(result.error == Error::missing_isf_matrix && !result.audio && result.diagnostic);
        CHECK(result.diagnostic->source == frame->audio_owner);
        CHECK(result.diagnostic->element_index == frame->updates.at(0).element_index);
        CHECK(result.diagnostic->slot_index == 3);
    }
    CHECK(renderer(stereo, target)->process(*frame).audio);
    CHECK(renderer(stereo, target, OamdRenderer::profile)->process(*frame).audio);

    ReversedTable malformed(reference.front());
    malformed.coefficients.at(5) = std::numeric_limits<float>::quiet_NaN();
    const std::array bank{target.front(), malformed.view()};
    const auto rejected = OamdRenderer::create({stereo, 48000, 7, {}, OamdColdStart::first_target, bank, reference_v1});
    CHECK(rejected.error == Error::invalid_isf_matrix && !rejected.renderer);
    CHECK(renderer(stereo, bank)->process(*frame).audio);

    const auto surround = make_oamd_layout(Layout::surround_7_1_4);
    // 902 and 704 have eleven columns each. Only 704 has the four top
    // roles of this target. The reference profile separately needs 504.
    const std::array matrices{isf_matrices[8], isf_matrices[7], reference.front()};
    for (const auto profile : {OamdRenderer::profile, OamdRenderProfile::ooa_room_v1, reference_v1}) {
        const auto wrong = renderer(surround, std::span(matrices).first(1), profile)->process(*frame);
        CHECK(wrong.error == Error::missing_isf_matrix && !wrong.audio && wrong.diagnostic);
        CHECK(wrong.diagnostic->source == frame->audio_owner && wrong.diagnostic->slot_index == 3);
        CHECK(renderer(surround, matrices, profile)->process(*frame).audio);
    }
    CHECK(renderer(surround, std::span(matrices).first(2), reference_v1)->process(*frame).error ==
          Error::missing_isf_matrix);
}

void reference_overlapping_controls() {
    struct Case {
        Layout target;
        bool no_trim, warp, conflict;
    };
    const std::array cases{Case{Layout::stereo, false, true, false},
                           Case{Layout::surround_5_1_4, true, false, false},
                           Case{Layout::surround_5_1_4, false, false, true},
                           Case{Layout::surround_5_1_4, true, true, true}};
    for (const auto& test : cases) {
        auto neutral = decode(default_packet);
        isolate_slot(neutral, 3, 0.);
        auto moved = with_controls(neutral, custom_trim(0, 0, 0, 0., 1.), test.warp);
        if (test.no_trim) std::get<OamdTrim>(moved.elements.at(1).data).disable_for_object.assign(4, true);
        // Effective endpoints must be compared even if both source blocks carry silence.
        const auto silence = [](Role, unsigned) { return 0.f; };
        Stream stream;
        auto processor = renderer(make_oamd_layout(test.target), isf_matrices, reference_v1);
        stream.submit(neutral, 0, 0, 0, 3072, JocSignalStatus::ok, {}, silence);
        const auto first = stream.take(1536);
        CHECK(processor->process(*first).audio);
        stream.submit(moved, 1536, 1, 0, {}, JocSignalStatus::ok, {}, silence);
        const auto second = stream.take(1536);
        const auto result = processor->process(*second);
        if (test.conflict) {
            CHECK(result.error == Error::ambiguous_frame_controls && !result.audio && result.diagnostic);
            CHECK(result.diagnostic->source == first->audio_owner && result.diagnostic->slot_index == 3);
        } else {
            CHECK(result.error == Error::none && result.audio);
        }
    }
}

void reference_signed_timeline() {
    const auto layout = make_oamd_layout(Layout::stereo);
    auto processor = renderer(layout, isf_matrices, reference_v1);
    auto slow = with_controls(decode(slow_packet), {});
    auto flipped = decode(strong_surround_packet);
    isolate_slot(slow, 3, -6.);
    isolate_slot(flipped, 3, -6.);
    const double start_gain = .6125019788742065 * linear_db(-6.);
    const double end_gain = -.2983576690493177 * linear_db(-6.);
    double worst{};
    const auto run = [&](unsigned chunk) {
        Stream stream;
        std::vector<float> pcm;
        auto next = std::int64_t{-577};
        bool positive{}, negative{};
        const auto consume = [&](unsigned remaining) {
            while (remaining) {
                const auto count = std::min(chunk, remaining);
                remaining -= count;
                const auto frame = stream.take(count);
                const auto result = processor->process(*frame);
                CHECK(result.error == Error::none && result.audio && result.audio->info.start_sample == next);
                for (unsigned n = 0; n < count; ++n, ++next) {
                    // The first ramp is interrupted at exactly 1536/2048 of its span.
                    const auto gain = next < 1568 ? start_gain * std::clamp((next - 31) / 2048., 0., 1.) :
                        std::lerp(.75 * start_gain, end_gain, std::clamp((next - 1567) / 8., 0., 1.));
                    const double input = frame->audio.row(3)[n];
                    const double sample = result.audio->planes[0][n];
                    const double error = std::abs(sample - gain * input);
                    CHECK(error < 2e-6 && sample == result.audio->planes[1][n]);
                    worst = std::max(worst, error);
                    if (next < 32) CHECK(sample == 0.);
                    if (next >= 1568 && next <= 1575) {
                        if (sample * input > 1e-8) positive = true;
                        if (sample * input < -1e-8) negative = true;
                    }
                    pcm.push_back(static_cast<float>(sample));
                }
            }
        };
        stream.submit(slow);
        consume(1536);
        stream.submit(flipped, 1536, 1);
        consume(1536);
        stream.binding.finish();
        stream.signal.finish();
        consume(1152);
        CHECK(positive && negative && stream.signal.receive(1).status == JocSignalStatus::end_of_stream);
        return pcm;
    };
    const auto full = run(1536);
    processor->reset(7);
    CHECK(same_pcm(run(257), full));
    processor->reset(7);
    CHECK(same_pcm(run(1536), full));
    processor->reset(8);
    Stream stale;
    stale.submit(slow);
    CHECK(processor->process(*stale.take(1536)).error == Error::epoch_mismatch);
    std::cout << "ISF reference signed D+1 ramp, preroll, reset and 257/1536 slices: max PCM error " << worst << '\n';
}
} // namespace

int main() {
    try {
        controlled_pcm(pcm_packets);
        controlled_pcm(constant_pcm_packets);
        approximate_9_1_6_pcm(pcm_packets);
        balanced_9_1_6_pcm(OamdRenderProfile::ooa_isf_916_approx_v1);
        balanced_9_1_6_pcm(OamdRenderProfile::ooa_isf_overlap_v1);
        matrix_only_30_tracks();
        cancellation();
        overlapping_height_controls();
        constant_boundaries();
        overlapping_constant_controls();
        interrupted_constant_ramp();
        controls_and_provenance();
        reference_stereo_vectors();
        polar_centre_trim();
        reference_signed_cancellation();
        reference_matrix_oracle();
        reference_pcm_grid();
        reference_exact_paths();
        reference_directionality();
        reference_table_diagnostics();
        reference_overlapping_controls();
        reference_signed_timeline();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
