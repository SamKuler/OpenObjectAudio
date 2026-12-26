// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#ifdef OOA_TEST_EAR_RENDERER
#include <ooa/renderer.hpp>
#endif

#include "fixtures/dts_uhd_bed.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_uhd_fixture;
using group_data::header;
using uhd_fixture::variable;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

DtsUhdSceneDecoder decoder(std::span<const DtsUhdAdjustment> requests = {}) {
    return DtsUhdSceneDecoder({}, DtsUhdIndexWidth::automatic, DtsUhdScale::strict,
                              std::nullopt, DtsUhdNewPoints::strict, DtsUhdBedOrder::mask, requests);
}

void define(Bits& md, unsigned layout, unsigned first = 0, bool interactive = false, unsigned chunk = 3) {
    md.put(3, 0b101); // Dynamic, active
    md.put(3, 0); md.put(3, 7); md.put(1, 0);
    variable(md, chunk, {1, 4, 4, 8});
    variable(md, first, {3, 3, 4, 8});
    md.put(2, interactive); md.put(4, layout);
}

// The stereo case is implicit. Three or more channels can signal
// exceptions. Bits 0x08 and 0x1000 in an explicit mask name LFE1 and LFE2.
void masks() {
    for (auto [index, mask] : {std::pair{14u, 0x100fu}, {15u, 0xc0007u}}) {
        auto md = header(true, {7});
        define(md, index);
        md.put(index == 14 ? 16 : 32, mask);
        md.put(3, 0);
        auto parsed = DtsUhdObjects{}.parse(md.data, true, 512);
        CHECK(parsed && parsed.beds.size() == 1);
        const auto& bed = parsed.beds[0];
        CHECK(bed.channel_mask == mask && bed.gains == std::vector<double>{1});
        if (index == 14) {
            CHECK(bed.layout.size() == 7 && bed.layout[5].role == SpeakerRole::lfe);
            CHECK(bed.layout.back().role == SpeakerRole::lfe2);
        } else {
            CHECK(bed.layout.size() == 9 && bed.layout[5].role == SpeakerRole::top_front_left);
            CHECK(bed.layout.back().position->elevation == 60);
        }
    }
    auto md = header(true, {7});
    define(md, 15);
    md.put(32, 1u << 31);
    CHECK(DtsUhdObjects{}.parse(md.data, true, 512).error == "invalid_dts_uhd_channel_mask");
    auto nav = header(true, {7});
    define(nav, 1, 31);
    CHECK(DtsUhdObjects{}.parse(nav.data, true, 512).error == "invalid_dts_uhd_object_navigation");
}

// One raw C waveform is mixed to FL (or FR). Other columns have
// no contribution. The 5.1 input has only five full-band columns.
void matrix(Bits& md, bool share, bool swap, bool negative) {
    md.put(1, share); md.put(2, 0); md.put(1, negative);
    md.put(1, 0); md.put(12, 7); md.put(1, 0);
    md.put(5, swap ? 4 : 2);
    if (negative) md.put(1, 1);
    md.put(6, 60);
    md.put(20, 0);
}

enum class Receiver { shared, local, conflict };

// AP 0 has two chunks in alternating wire order. The first bed is 5.1,
// the second 5.0 starting at waveform 1. Changing the matrix must not
// change the recipient's waveform offset, object gain or LFE routing.
void sharing(Receiver mode, bool adjusted) {
    DtsUhdDirectoryProbe probe;
    std::vector<DtsUhdAdjustment> requests;
    if (adjusted) requests = {{9, 3}, {7, 6}};
    auto stream = decoder(requests);
#ifdef OOA_TEST_EAR_RENDERER
    auto output = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, 1).renderer;
    CHECK(output);
#endif
    for (unsigned au = 0; au < 3; ++au) {
        const bool sync = !au;
        std::vector<Bytes> metadata;
        for (bool second : {false, true}) {
            const bool rem = !second || mode != Receiver::shared;
            auto md = header(sync, {second ? 9u : 7u});
            if (sync) {
                define(md, second ? 12 : 3, second, adjusted);
                md.put(1, rem);
                md.put(2, 3); md.put(6, second ? 54 : 60);
            } else {
                md.put(2, 3);
                md.put(1, au == 2);
                if (au == 2) {
                    md.put(1, 0); // Hold gain.
                    if (rem) md.put(1, 1);
                }
            }
            if (au != 1 && rem) matrix(md, !second || mode == Receiver::conflict, au == 2, second);
            md.put(1, 0); // Hold for the second tick.
            if (rem) {
                if (sync) { md.put(2, 3); md.put(5, 0); }
                else md.put(1, 0);
            }
            md.put(1, 0);
            metadata.push_back(std::move(md.data));
        }
        if (au == 1) std::swap(metadata[0], metadata[1]);
        auto [common, set] = hoa_xll(6, 1024 * au);
        const auto packet = uhd_fixture::frame(sync, metadata, {{2, 0x40, common, sync}, {3, 0x41, set, sync}},
                                                true, 1024, 2, 0, {uhd_fixture::Presentation{}}, true);
        auto parsed = probe.probe_frame(packet, true);
        CHECK(parsed.status == DtsProbeStatus::frame_ready);
        auto scene = stream.decode(parsed.frame, 1, au * 1024);
        CHECK(scene && scene.frame->data().elements.size() == 2 && scene.waveform_count == 6);
        const auto& receiver = scene.frame->data().elements[au == 1 ? 0 : 1];
        CHECK(receiver.id == ElementId{2305});
        const auto& mixes = receiver.layout_mixes;
        if (mode == Receiver::conflict) {
            CHECK(mixes.empty() && scene.frame->data().elements[au == 1 ? 1 : 0].layout_mixes.empty());
        } else {
            CHECK(mixes.size() == (mode == Receiver::shared ? 2 : 4));
            CHECK(mixes.front().fallback == (mode == Receiver::shared));
            CHECK(mixes.front().terms.front().signal == SignalId{770});
            CHECK(mixes.front().terms.front().output == (au == 2 ? 2u : 1u));
        }
#ifdef OOA_TEST_EAR_RENDERER
        const auto result = output->process(*scene.frame);
        CHECK(result.audio);
        const auto& pcm = result.audio->planes;
        for (unsigned t = 0; t < 1024; ++t) {
            const auto input = [&](unsigned ch) {
                const auto n = 1024 * au + t;
                return (n >> ch & 1 ? -1.0 : 1.0) * (1000 * (ch + 1) + n) / 32768;
            };
            const double donor = adjusted ? std::pow(10.0, 0.30) : 1.0;
            const double gain = (23170.0 / 32768) * (adjusted ? std::pow(10.0, 0.15) : 1.0);
            const double mixed = donor * input(0) + (mode == Receiver::local ? -gain : gain) * input(1);
            CHECK(std::abs(pcm[3][t] - donor * input(5)) < 1e-7);
            if (mode == Receiver::conflict) {
                CHECK(std::abs(pcm[2][t] - mixed) < 1e-7);
                CHECK(std::abs(pcm[0][t] - (donor * input(1) + gain * input(2))) < 1e-7);
            } else {
                CHECK(std::abs(pcm[au == 2 ? 1 : 0][t] - mixed) < 1e-7);
                CHECK(pcm[2][t] == 0 && pcm[4][t] == 0 && pcm[5][t] == 0);
            }
        }
#endif
        stream = stream.clone(1);
    }
}

// The HOA matrix operates on the original XLL signals. Its terms and the
// adapted ACN signals each receive the gain once on their respective paths.
void hoa_adjustment() {
    const auto bytes = bed(BedMix::hoa_rem, true);
    const auto packet = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(packet.status == DtsProbeStatus::frame_ready);
    const auto base = decoder().decode(packet.frame, 1, 0);
    const DtsUhdAdjustment controls[]{{7, 6}};
    const auto raised = decoder(controls).decode(packet.frame, 1, 0);
    CHECK(base && raised);
    const double factor = std::pow(10.0, 0.30);
    CHECK(raised.metadata.hoa.front().gains == base.metadata.hoa.front().gains);
    const auto& element = raised.frame->data().elements.front();
    const auto& mixes = element.layout_mixes;
    CHECK(mixes.size() == 2 && !mixes.front().terms.empty());
    for (unsigned t = 0; t < mixes.size(); ++t) {
        const auto& original = base.frame->data().elements.front().layout_mixes[t].terms;
        const auto& terms = mixes[t].terms;
        CHECK(terms.size() == original.size());
        for (unsigned i = 0; i < terms.size(); ++i)
            CHECK(std::abs(terms[i].gain - factor * original[i].gain) < 1e-12);
    }
    // Evaluate the two-input adapter in full precision before the final float conversion.
    for (unsigned i = 0; i < 1024; ++i) {
        const auto a = sample(0, i) / 32768.0;
        const auto b = sample(1, i) / 32768.0;
        CHECK(raised.frame->plane(SignalId{769})->samples[i] == a);
        CHECK(raised.frame->plane(SignalId{770})->samples[i] == b);
        const auto level = i < 512 ? factor : factor * 23170 / 32768.0;
        const double acn[]{32846 * (a + b), 46340 * (a - b), 0, -32846 * b};
        for (unsigned ch = 0; ch < 4; ++ch) {
            const auto* plane = raised.frame->plane(SignalId{65537 + 256 * 7 + ch});
            CHECK(plane && plane->samples[i] == static_cast<float>(acn[ch] / 32768 * level));
        }
    }
    for (auto change : {DtsUhdAdjustment{7, -1}, DtsUhdAdjustment{7, 0, 1}, DtsUhdAdjustment{7, 6.01}}) {
        const auto rejected = decoder(std::span(&change, 1)).decode(packet.frame, 1, 0);
        CHECK(rejected.error == "dts_uhd_adjustment_out_of_range");
    }
}

// Two presentations in one stream use the same L/R waveforms. The
// dependent AP offers a shared matrix; it must not leak into the other AP.
// At 96 kHz a 512-tick period covers 1024 samples.
void dependency(std::optional<unsigned> smoothing, double lambda = 0.0) {
    auto donor = header(false, {7});
    donor.put(1, 0); // Studio absent, dependent AP has no scale header.
    define(donor, 14);
    donor.put(16, 2); donor.put(1, 1); // Explicit LR with matrix.
    donor.put(1, 0); // Unity.
    donor.put(1, 1); donor.put(2, 0); donor.put(1, 0); // Shared, unsigned.
    donor.put(1, 0); donor.put(12, 1); donor.put(1, 1); // Any layout with centre.
    donor.put(1, 1); donor.put(6, 48); donor.put(1, 0);
    donor.put(1, 0); // Hold.
    donor.put(1, smoothing.has_value());
    if (smoothing) { donor.put(1, 1); donor.put(5, *smoothing); }
    donor.put(1, 0);
    Bits primary;
    primary.put(8, 1);
    variable(primary, 1, {0, 2, 4, 4});
    primary.put(4, 0); group_data::id(primary, 11); primary.put(6, 0);
    define(primary, 1); primary.put(3, 0);
    std::vector<uhd_fixture::Presentation> aps(2);
    aps[0].selectable = false;
    aps[1].dependencies = 1;
    auto [common, set] = xll(2048, 0, 13);
    const auto bytes = uhd_fixture::frame(true, {primary.data, donor.data}, {{2, 0x40, common}, {3, 0x41, set}},
                                          true, 1024, 2, 1, aps, true);
    const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready);
    const auto scene = decoder().decode(parsed.frame, 1, 0);
    if (!smoothing) {
        CHECK(scene.error == "unsupported_dts_uhd_rem_smoothing");
        return;
    }
    CHECK(scene && scene.frame->data().elements.size() == 2);
    CHECK(scene.metadata.properties.size() == 2);
    CHECK(scene.metadata.properties[0].object_id == 7 && scene.metadata.properties[0].presentation_index == 0);
    CHECK(scene.metadata.properties[1].object_id == 11 && scene.metadata.properties[1].presentation_index == 1);
    const auto& elements = scene.frame->data().elements;
    CHECK(scene.frame->gain_smoothing(elements[0].id) == lambda);
    CHECK(scene.frame->gain_smoothing(elements[1].id) == 0.0 && elements[1].layout_mixes.empty());
    const auto& edits = elements[0].layout_mixes;
    CHECK(edits.size() == 2 && edits[0].begin == 0 && edits[0].end == 1024);
    CHECK(edits[1].begin == 1024 && edits[1].end == 2048 && edits[1].extend);
    CHECK(edits[1].terms.size() == 1 && edits[1].terms[0].gain == 16423.0 / 32768);
}

// Two adjacent sync frames. ID 7 either keeps its source or exchanges
// it with inactive ID 11. Both raw XLL signals are present in both frames.
void rebind(bool exchange) {
    std::bitset<256> selection;
    selection.set(7);
    DtsUhdSceneDecoder stream(selection);
#ifdef OOA_TEST_EAR_RENDERER
    auto output = EarRenderer::create(make_layout(LayoutPreset::stereo), 48000, 1).renderer;
    CHECK(output);
#endif
    for (unsigned au : {0u, 1u}) {
        const unsigned channel = au && exchange ? 1 : 0;
        auto md = header(true, {7, 11});
        md.put(3, 0b101); md.put(3, 4); md.put(3, 7); md.put(1, 0);
        variable(md, 3, {1, 4, 4, 8});
        variable(md, channel, {3, 3, 4, 8});
        md.put(4, 0); md.put(3, 0); md.put(1, 1); // Order zero, one waveform, REM.
        md.put(1, 0); md.put(3, 0); md.put(1, 0); md.put(12, 2); md.put(1, 0);
        md.put(2, au ? 0 : 1); // Remove the send on the second frame.
        if (!au) md.put(6, 60);
        md.put(2, 3); md.put(5, 31); md.put(1, 0);
        group_data::source(md, 1 - channel, {140}, 60, true, false);
        auto [common, set] = xll(512, au * 512);
        const auto packet = uhd_fixture::frame(true, {md.data}, {{2, 0x40, common}, {3, 0x41, set}},
                                               true, 512, 2, 0, {uhd_fixture::Presentation{}}, true);
        const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(packet, true);
        CHECK(parsed.status == DtsProbeStatus::frame_ready);
        if (au) {
            // A failed packet invalidates prediction, but a replacement
            // sync frame still follows the last scene sent to the renderer.
            auto retry = stream.clone(au + 1);
            auto truncated = parsed.frame;
            truncated.audio.front().bytes = truncated.audio.front().bytes.first(4);
            const auto failed = retry.decode(truncated, au + 1, au * 512);
            CHECK(!failed && failed.stage == DtsUhdSceneStage::audio);
            const auto recovered = retry.decode(parsed.frame, au + 1, au * 512);
            CHECK(recovered && recovered.frame->data().elements.size() == 1);
            const auto id = recovered.frame->data().elements.front().id;
            CHECK(recovered.frame->gain_history_resets().contains(id) == exchange);
        }
        const auto scene = stream.decode(parsed.frame, au + 1, au * 512);
        CHECK(scene && scene.frame->data().elements.size() == 1);
        const auto& element = scene.frame->data().elements.front();
        CHECK(scene.frame->gain_history_resets().contains(element.id) == (exchange && au));
#ifdef OOA_TEST_EAR_RENDERER
        auto rendered = output->process(*scene.frame);
        CHECK(rendered.audio);
        const auto& samples = scene.frame->plane(SignalId{769})->samples;
        for (unsigned i = 0; i < 512; ++i) {
            const auto gain = au == 0 ? 1 - std::pow(.9999, i + 1)
                            : exchange ? 0 : (1 - std::pow(.9999, 512)) * std::pow(.9999, i + 1);
            CHECK(std::abs(rendered.audio->planes[0][i] - gain * samples[i]) < 1e-8);
        }
        if (!au) output = output->clone(2);
#endif
        if (!au) stream = stream.clone(2);
    }
}

// A static point shares the first waveform with a stereo bed. The NULL
// slot moves past the live set in the predictive AU, then carries the bed
// itself at the next sync. Packing order must not change the EMA history.
void null_audio_slot() {
    DtsUhdDirectoryProbe probe;
    auto stream = decoder();
#ifdef OOA_TEST_EAR_RENDERER
    auto output = EarRenderer::create(make_layout(LayoutPreset::stereo), 48000, 1).renderer;
    CHECK(output);
#endif
    for (unsigned au = 0; au < 4; ++au) {
        const bool sync = au == 0 || au == 2;
        const unsigned live = au == 2 ? 5 : 3, idle = au == 2 ? 3 : 5;
        auto md = au == 0 ? header(true, {7, 11}) : header(sync, {7});
        if (sync) {
            define(md, 14, 0, false, live);
            md.put(16, 2); md.put(1, 1); // Explicit LR with REM.
            md.put(1, 0); md.put(4, 1); // Unity gain, private signed matrix.
            md.put(13, 2); md.put(1, 0); // Exact stereo bus.
            md.put(2, 2); md.put(7, 60);      // A to FR.
            md.put(2, 1); md.put(7, 64 + 60); // -B to FL.
            md.put(2, 3); md.put(5, 31); md.put(1, 0);
            if (au == 0) group_data::source(md, 0, {100}); // A to FL.
        } else md.put(5, 0b11000); // Keep the bed, matrix and lambda.
        auto [common, set] = xll(512, au * 512);
        std::vector<uhd_fixture::Audio> audio{{2, 0x40, common, sync},
            {live, 0x41, set, au != 1}, {idle, 0, {}, au != 1}};
        if (!au) std::swap(audio[1], audio[2]);
        const auto bytes = uhd_fixture::frame(sync, {md.data}, audio, true, 512, 2, 0, {{}}, true);
        const auto packet = probe.probe_frame(bytes, true);
        CHECK(packet.status == DtsProbeStatus::frame_ready);
        const auto scene = stream.decode(packet.frame, 1, au * 512);
        if (au == 3) {
            // The FTOC now sends audio in slot 3, but the bed still points to NULL slot 5.
            CHECK(scene.error == "missing_dts_uhd_object_waveform");
            continue;
        }
        if (!scene) throw std::runtime_error(std::string(scene.error));
        CHECK(scene.waveform_count == 2 && scene.frame->data().elements.size() == (au == 2 ? 1u : 2u));
        const auto& bed = scene.frame->data().elements.back();
        CHECK(scene.frame->gain_history_resets().contains(bed.id) == (au == 2));
        CHECK(bed.layout_mixes.size() == 1 && bed.layout_mixes.front().terms.size() == 2);
        CHECK(bed.layout_mixes.front().terms.front().signal == SignalId{1 + 256 * live});
#ifdef OOA_TEST_EAR_RENDERER
        const auto result = output->process(*scene.frame);
        CHECK(result.audio);
        for (unsigned i = 0; i < 512; ++i) {
            const auto t = au * 512 + i;
            const auto a = sample(0, t) / 32768.0, b = sample(1, t) / 32768.0;
            const double gain = 1 - std::pow(.9999, (au == 2 ? i : t) + 1);
            const double left = (au == 2 ? 0 : a) - gain * b;
            CHECK(std::abs(result.audio->planes[0][i] - left) < 1e-7);
            CHECK(std::abs(result.audio->planes[1][i] - gain * a) < 1e-7);
        }
#endif
    }
}

void bad_matrix() {
    auto prefix = header(true, {7});
    define(prefix, 3);
    prefix.put(1, 1); prefix.put(1, 0); // REM, default gain.
    prefix.put(4, 0); // Private, one unsigned matrix.
    auto lfe = prefix;
    lfe.put(1, 0); lfe.put(12, 8);
    CHECK(DtsUhdObjects{}.parse(lfe.data, true, 512).error == "invalid_dts_uhd_rem_channel_mask");
    auto coeff = prefix;
    coeff.put(1, 0); coeff.put(12, 2); coeff.put(1, 0); coeff.put(2, 1); coeff.put(6, 61);
    CHECK(DtsUhdObjects{}.parse(coeff.data, true, 512).error == "invalid_dts_uhd_rem_coefficient");
    auto cut = prefix;
    cut.put(3, 7); cut.put(18, 3);
    CHECK(DtsUhdObjects{}.parse(cut.data, true, 512).error == "short_dts_uhd_object_metadata");
}
} // namespace

int main() try {
    masks();
    hoa_adjustment();
    bad_matrix();
    null_audio_slot();
    rebind(false);
    rebind(true);
    dependency(0);
    dependency(17, 0.9897);
    dependency(std::nullopt);
    for (auto mode : {Receiver::shared, Receiver::local, Receiver::conflict}) {
        sharing(mode, false);
        sharing(mode, true);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
