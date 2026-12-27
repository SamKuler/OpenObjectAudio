// SPDX-License-Identifier: Apache-2.0
#include "fixtures/dts_mode1.hpp"
#include "fixtures/dts_xbr.hpp"
#include "fixtures/dts_xch.hpp"
#include "fixtures/dts_xll_standalone.hpp"
#include "fixtures/dts_xll_ma.hpp"
#include "fixtures/dts_xxch.hpp"
#include "fixtures/dts_uhd_object_stream.hpp"
#include "fixtures/dts_uhd_multipoint.hpp"
#include "fixtures/dts_uhd_groups.hpp"
#include "fixtures/dts_uhd_bed.hpp"
#include "fixtures/dts_uhd_enhanced.hpp"
#include "fixtures/dts_uhd_hoa.hpp"
#include "fixtures/dts_uhd_interaction.hpp"
#include "fixtures/dts_uhd_late.hpp"
#include "fixtures/dts_uhd_metadata_parts.hpp"
#include "fixtures/dts_uhd_new_points.hpp"
#include "fixtures/dts_uhd_pbr.hpp"
#include "fixtures/dts_uhd_playback.hpp"
#include "fixtures/dts_uhd_point_activity.hpp"
#include "fixtures/dts_uhd_point_rem.hpp"
#include "fixtures/dts_uhd_presentations.hpp"
#include "fixtures/dts_uhd_psr.hpp"
#include "fixtures/dts_uhd_split.hpp"
#include "fixtures/dts_uhd_static.hpp"
#ifdef OOA_HAVE_DTS_LBR
#include "dts_express_frame.hpp"
#endif

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <tuple>

using namespace dts_fixture;

static Bytes presentation(Heights mode) {
    auto bytes = core(192, true);
    const auto extension = exss(8, 24, true, true, 512, true, mode);
    bytes.insert(bytes.end(), extension.begin(), extension.end());
    return bytes;
}

// Exercise C L R Ls Rs LFE separately before summing all six. AU 1
// exchanges the effects feeds, AU 3 swaps the complete output rows.
// Only C uses the optional Core reference.
static Bytes loro(unsigned bits, unsigned au, bool residual) {
    std::array<unsigned, 12> coefficients{473, 497, 0, 217, 0, 449, 217, 0, 497, 0, 473, 241};
    if (au == 1)
        for (unsigned i : {3u, 4u, 5u}) std::swap(coefficients[i], coefficients[i + 6]);
    if (au == 3) std::rotate(coefficients.begin(), coefficients.begin() + 6, coefficients.end());
    Bytes body;
    append_sets(body, {{6, 0, 0x3f, residual, 0, coefficients}}, bits, false, {},
                [au](unsigned ch, unsigned i) {
                    return i < 96 && i / 16 != ch ? 0 : sample(ch, 1000 * au + i);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    const auto carrier = residual ? core(192, true, 3) : Bytes{};
    return pbr::packet(carrier, xll_frame(body, 1), {.channels=6, .bits=bits});
}

// Lo/Ro over L R LFE C₁ C₂ Lsr Rsr Lss Rss. The shorter eight-input
// reading of the first set stops at the sign of the right Lss gain.
// 449 would claim two speakers of the final set. 217 would need one
// more bit than the subheader has, with or without the low words.
static Bytes replacement_loro(unsigned au, bool residual) {
    const bool second = au == 1 || au == 2;
    const bool split = au >= 2;
    const unsigned matrix[]{497, 0, 449, 473, 217, 497, 0, 0, 497,
                            0, 497, 241, 217, 473, 0, 497, au % 2 ? 449u : 217u, 0};
    Bytes body;
    append_sets(body, {{.channels = 3, .first_channel = 0, .mask = 0x26, .matrix = matrix, .embedded = false},
                       {.channels = 1, .first_channel = 3, .mask = 1, .primary = true,
                        .replacement = 1, .active = !second},
                       {.channels = 1, .first_channel = 4, .mask = 1, .residual = residual, .primary = true,
                        .replacement = 1, .active = second},
                       {.channels = 4, .first_channel = 5, .mask = 0x780, .primary = true}},
                24, split, {0, split ? 4u : 0u}, [au](unsigned ch, unsigned i) {
                    return sample(ch, 1000 * au + i);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    return pbr::packet(residual ? core(192, true, au + 3) : Bytes{}, xll_frame(body, 4, split));
}

// Two bands per channel. The low band has a four-tap predictor, the
// high band uses a new eight-sample prefix of a VQ row in each subframe.
static Bytes predicted_core(unsigned frame, bool surround) {
    const auto channels = surround ? 5u : 2u;
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, 15); b.put(14, 191);
    b.put(6, surround ? 9 : 2); b.put(4, 13); b.put(5, 29);
    b.put(10, 0); b.put(2, surround ? 2 : 0);
    b.put(1, frame != 0); // HFLAG retains the preceding four samples.
    b.put(1, 1); b.put(4, 7); b.put(11, 0);
    b.put(4, 1); b.put(3, channels - 1);
    for (unsigned ch = 0; ch < channels; ++ch) b.put(15, 0);
    for (unsigned ch = 0; ch < channels; ++ch) b.put(3, 5);
    for (unsigned ch = 0; ch < channels; ++ch) b.put(3, 6);
    for (unsigned ch = 0; ch < channels; ++ch) b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < 2; ++sf) {
        b.put(5, 0);
        for (unsigned ch = 0; ch < channels; ++ch) b.put(2, 2);
        for (unsigned ch = 0; ch < channels; ++ch) b.put(12, ch ? 4096 - ch : 0);
        for (unsigned ch = 0; ch < channels; ++ch) b.put(5, 2);
        for (unsigned ch = 0; ch < channels; ++ch) {
            b.put(6, 40); b.put(6, 41);
        }
        for (unsigned ch = 0; ch < channels; ++ch) b.put(10, ch ? 1024 - ch - frame : 1 + sf);
        if (surround) {
            b.put(32, 0x002800d8);
            b.put(8, 90);
        }
        for (unsigned ch = 0; ch < channels; ++ch) {
            b.put(10, 312); b.put(10, ch ? 187 : 437); // Final digit -1 or +1.
        }
        b.put(16, 0xffff);
    }
    b.data.resize(192);
    return b.data;
}

// TS 102 114 tables 5-21, 5-29 and 6-1. One full-rate front centre
// channel with independent low and high pulses in each subframe.
static Bytes x96_frame(unsigned index) {
    Bits low, high;
    low.put(32, 0x7ffe8001); low.put(7, 0x7e); low.put(7, 15); low.put(14, 1023);
    low.put(6, 0); low.put(4, 13); low.put(5, 7);
    low.put(5, 0); low.put(3, 2); low.put(1, 1); low.put(4, 0);
    low.put(1, 0); low.put(4, 7); low.put(2, 0); low.put(3, 6); low.put(6, 0);
    low.put(4, 1); low.put(3, 0); low.put(5, 30); low.put(5, 31);
    low.put(5, 0); low.put(3, 5); low.put(3, 6); low.put(24, 0xffffff);
    high.put(32, 0x1d95f262); high.put(12, 511); high.put(4, 8);
    high.put(1, 0); high.put(6, 63); high.put(3, 0);
    high.put(3, 5); high.put(3, 7); high.put(12, 0xfff);
    for (unsigned sf : {0u, 1u}) {
        low.put(5, 0);
        for (Bits* bits : {&low, &high}) {
            const bool upper = bits == &high;
            bits->put(32, 0);
            for (unsigned i = 0; i < 32; ++i) bits->put(upper ? 3 : 5, upper ? 3 : 2);
            for (unsigned i = 0; i < 32; ++i) bits->put(6, 48 + index);
            const unsigned pulse = upper ? 31 - index : index;
            for (unsigned band = 0; band < 32; ++band) {
                bits->put(10, band == pulse && !sf ? 313 : 312);
                bits->put(10, band == pulse && sf ? 187 : 312);
            }
            bits->put(16, 0xffff);
        }
    }
    low.data.resize(512);
    high.data.resize(512);
    mode1::append(low.data, high.data);
    return low.data;
}

static Bytes scale_sweep(unsigned smoothing = 0) {
    using namespace dts_uhd_fixture::group_data;
    Bytes stream;
    const auto append = [&](const Bytes& au) { stream.insert(stream.end(), au.begin(), au.end()); };
    for (int mask = 15; mask >= 0; --mask) {
        auto sync = header(false, {7, 11}); // Supply the sync fields explicitly.
        int bit = 8;
        for (unsigned code : {19u, 0u, 25u, 31u}) {
            sync.put(1, (mask & bit) != 0);
            if (mask & bit) sync.put(5, code);
            bit >>= 1;
        }
        sync.put(2, 0);
        source(sync, 1, {100}, 60, false, true, smoothing);
        source(sync, 0, {140}, 54, false, true, smoothing);
        append(access_unit(std::move(sync.data), 0));
        auto next = header(false, {11, 7});
        next.put(5, 0b11000); // Hold positions, gains and smoothing.
        next.put(5, 0b11000);
        append(access_unit(std::move(next.data), 1));
    }
    return stream;
}

int main(int argc, char** argv) {
    const bool psr = argc == 3 && std::string_view(argv[2]) == "--psr";
    const bool psr_long = argc == 3 && std::string_view(argv[2]) == "--psr-long";
    if (argc != 2 && !psr && !psr_long) return 2;
    const std::filesystem::path root(argv[1]);
    std::filesystem::create_directories(root);
    const auto write = [&](const std::filesystem::path& name, const Bytes& bytes, unsigned count) {
        std::ofstream file(root / name, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        while (count--) file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.close();
    };
    if (psr_long) {
        write("psr-long.dtsuhd", dts_uhd_fixture::psr_long(), 1);
        return 0;
    }
    if (psr) {
        write("psr.dtsuhd", dts_uhd_fixture::psr(), 1);
        write("psr-virtual.dtsuhd", dts_uhd_fixture::psr_virtual(), 1);
        write("psr-auto.dtsuhd", dts_uhd_fixture::psr_auto(), 1);
        write("psr-extent.dtsuhd", dts_uhd_fixture::psr_extent(), 1);
        return 0;
    }
    write("objects.dtsuhd", dts_uhd_fixture::frame(1024), 2);
    write("objects-44100.dtsuhd", dts_uhd_fixture::frame(1024, true, {1, 0, 6}), 2);
    write("objects-88200.dtsuhd", dts_uhd_fixture::frame(1024, true, {1, 1, 7}), 2);
    write("double-rate.dtsuhd", dts_uhd_fixture::frame(1024, true, {2, 1, 13}), 2);
    using dts_uhd_fixture::Rate;
    for (auto [name, rate] : {std::pair{"objects-128000.dtsuhd", Rate{0, 2, 4}},
                             std::pair{"objects-176400.dtsuhd", Rate{1, 2, 8}},
                             std::pair{"objects-192000.dtsuhd", Rate{2, 2, 14}}}) {
        auto stream = dts_uhd_fixture::frame(512, false, rate);
        mode1::append(stream, dts_uhd_fixture::surround_update(rate));
        write(name, stream, 1);
    }
    write("objects-192000-long.dtsuhd", dts_uhd_fixture::frame(4096, false, {2, 2, 14}), 1);
    write("objects-192000-long-pbr.dtsuhd", dts_uhd_fixture::pbr::long_frame(false), 1);
    write("objects-192000-long-lead.dtsuhd", dts_uhd_fixture::pbr::long_frame(true), 1);
    write("objects-pbr.dtsuhd", dts_uhd_fixture::pbr::stream(), 1);
    write("objects-pbr-reference.dtsuhd", dts_uhd_fixture::pbr::stream({}, true), 1);
    write("objects-pbr-silence.dtsuhd", dts_uhd_fixture::pbr::silence_reference(), 1);
    write("objects-192000-pbr.dtsuhd", dts_uhd_fixture::pbr::stream({2, 2, 14}), 1);
    write("objects-192000-pbr-reference.dtsuhd", dts_uhd_fixture::pbr::stream({2, 2, 14}, true), 1);
    write("heights.dtsuhd", dts_uhd_fixture::frame(1024, true), 1);
    const auto update = dts_uhd_fixture::surround_update();
    const auto movement = [&](dts_uhd_fixture::Smoothing smoothing) {
        auto bytes = dts_uhd_fixture::frame(512, false, {}, smoothing);
        bytes.insert(bytes.end(), update.begin(), update.end());
        return bytes;
    };
    write("movement.dtsuhd", movement({0, 0}), 1);
    write("smooth.dtsuhd", movement({22, 31}), 1);
    write("groups.dtsuhd", dts_uhd_fixture::groups(), 1);
    write("static.dtsuhd", dts_uhd_fixture::static_data::stream(), 1);
    using dts_uhd_fixture::playback::Mix;
    write("playback.dtsuhd", dts_uhd_fixture::playback::stream(Mix::smooth), 1);
    write("playback-pbr.dtsuhd", dts_uhd_fixture::playback::delayed(), 1);
    write("playback-instant.dtsuhd", dts_uhd_fixture::playback::stream(Mix::instant), 1);
    write("playback-aps.dtsuhd", dts_uhd_fixture::playback::stream(Mix::dependent), 1);
    using dts_uhd_fixture::Interaction;
    write("interaction.dtsuhd", dts_uhd_fixture::interaction(Interaction::adjustable), 1);
    write("loudness.dtsuhd", dts_uhd_fixture::interaction(Interaction::loudness), 1);
    using dts_uhd_fixture::BedMix;
    write("bed.dtsuhd", dts_uhd_fixture::bed(BedMix::five_one), 1);
    write("bed-71.dtsuhd", dts_uhd_fixture::bed(BedMix::seven_one), 1);
    write("bed-20.dtsuhd", dts_uhd_fixture::bed(BedMix::stereo), 1);
    write("bed-10.dtsuhd", dts_uhd_fixture::bed(BedMix::mono), 1);
    write("bed-mixed.dtsuhd", dts_uhd_fixture::bed(BedMix::mixed), 1);
    write("bed-rem.dtsuhd", dts_uhd_fixture::bed(BedMix::bed_rem), 1);
    write("hoa-rem.dtsuhd", dts_uhd_fixture::bed(BedMix::hoa_rem), 1);
    write("bed-smooth.dtsuhd", dts_uhd_fixture::bed(BedMix::bed_smooth), 1);
    write("hoa-smooth.dtsuhd", dts_uhd_fixture::bed(BedMix::hoa_smooth), 1);
    write("hoa.dtsuhd", dts_uhd_fixture::hoa(0, 4), 1);
    write("hoa-mixed.dtsuhd", dts_uhd_fixture::hoa(0, 4, true), 1);
    write("hoa-order2.dtsuhd", dts_uhd_fixture::hoa(0, 9), 1);
    write("hoa-b-horizontal.dtsuhd", dts_uhd_fixture::hoa(1, 3), 1);
    write("hoa-b.dtsuhd", dts_uhd_fixture::hoa(2, 4), 1);
    write("hoa-matrix.dtsuhd", dts_uhd_fixture::hoa(3, 2), 1);
    write("hoa-2h0v.dtsuhd", dts_uhd_fixture::hoa(4, 5), 1);
    write("hoa-2h1p.dtsuhd", dts_uhd_fixture::hoa(5, 6), 1);
    write("hoa-2h1v.dtsuhd", dts_uhd_fixture::hoa(6, 8), 1);
    write("shared.dtsuhd", dts_uhd_fixture::shared(), 1);
    write("scales.dtsuhd", scale_sweep(), 1);
    write("presentations.dtsuhd", dts_uhd_fixture::presentations(), 1);
    write("presentation-scales.dtsuhd", dts_uhd_fixture::presentations(true), 1);
    write("late.dtsuhd", dts_uhd_fixture::late_presentations(), 1);
    write("scales-smooth.dtsuhd", scale_sweep(22), 1);
    write("point-activity.dtsuhd", dts_uhd_fixture::point_activity(), 1);
    write("point-rem.dtsuhd", dts_uhd_fixture::point_rem(false, 31), 1);
    write("multipoint-rem.dtsuhd", dts_uhd_fixture::point_rem(true, 0), 1);
    write("multipoint-rem-smooth.dtsuhd", dts_uhd_fixture::point_rem(true, 31), 1);
    using dts_uhd_fixture::Enhanced;
    write("enhanced-snap.dtsuhd", dts_uhd_fixture::enhanced(Enhanced::snap), 1);
    write("enhanced-multi.dtsuhd", dts_uhd_fixture::enhanced(Enhanced::multi), 1);
    write("enhanced-width.dtsuhd", dts_uhd_fixture::enhanced(Enhanced::width), 1);
    write("enhanced-arc.dtsuhd", dts_uhd_fixture::enhanced(Enhanced::arc), 1);
    write("enhanced-rem.dtsuhd", dts_uhd_fixture::enhanced(Enhanced::rem), 1);
    using dts_uhd_fixture::GeometryCase;
    write("geometry-screen.dtsuhd", dts_uhd_fixture::geometry(GeometryCase::screen), 1);
    write("geometry-radial.dtsuhd", dts_uhd_fixture::geometry(GeometryCase::radial), 1);
    write("new-points-defaults.dtsuhd", dts_uhd_fixture::new_points(dts_uhd_fixture::NewPoint::defaults), 1);
    write("new-points-start.dtsuhd", dts_uhd_fixture::new_points(dts_uhd_fixture::NewPoint::start), 1);
    write("split.dtsuhd", dts_uhd_fixture::split_frame({.band_crc = 2}), 2);
    write("parts.dtsuhd", dts_uhd_fixture::metadata_parts(true), 1);
    write("parts-reference.dtsuhd", dts_uhd_fixture::metadata_parts(false), 1);
    write("multipoint.dtsuhd", dts_uhd_fixture::multipoint(), 1);
    write("index-ambiguous.dtsuhd", dts_uhd_fixture::index_ambiguous(), 1);
    Bytes sweep;
    for (unsigned code = 0; code < 32; ++code) {
        const auto unit = dts_uhd_fixture::frame(1024, false, {}, {31 - code, code});
        sweep.insert(sweep.end(), unit.begin(), unit.end());
    }
    write("coefficients.dtsuhd", sweep, 1);
    write("d0-lcr.dts", mode1::stream(3, mode1::Mapping::components), 1);
    write("d4-mixed.dts", mode1::stream(5, mode1::Mapping::mixed), 1);
    Bytes history, predicted;
    std::array<Bytes, 8> complete;
    for (unsigned i = 0; i < complete.size(); ++i) {
        const auto ext = mode1::tail(5, i % 2, 58, mode1::Mapping::mixed);
        auto au = mode1::packet(ext, i == 2, sample, false, i != 1);
        mode1::append(history, au);
        complete[i] = au;
        const auto reference = predicted_core(i, true);
        std::copy(reference.begin(), reference.end(), au.begin());
        mode1::append(predicted, au);
    }
    write("d4-history.dts", history, 1);
    write("d4-predicted.dts", predicted, 1);
    Bytes buffered;
    for (const auto& au : pbr::split(complete)) mode1::append(buffered, au);
    write("d4-pbr.dts", buffered, 1);
    // A 5.1 asset contributes only its sync word before the switch to
    // stream 1. The final AU inherits stream 1's 7.1 compatibility map.
    const auto base = pbr::carrier(complete.front());
    const auto xll = pbr::payload(complete.front());
    auto switched = pbr::packet(base, xll.first(4), {.channels = 6, .delay = 1});
    mode1::append(switched, pbr::packet(base, xll.first(4), {.delay = 1, .id = 1}));
    mode1::append(switched, pbr::packet(base, xll.subspan(4), {.static_fields = false, .sync = false, .id = 1}));
    write("d4-pbr-switch.dts", switched, 1);
    // The first AU is co-located. The next AU already carries part of
    // a future frame, and the last packet has no local XLL sync word.
    auto prefetched = pbr::packet(base, xll);
    const auto second = pbr::payload(complete[1]);
    Bytes ahead(second.begin(), second.end());
    ahead.insert(ahead.end(), xll.begin(), xll.begin() + 100);
    mode1::append(prefetched, pbr::packet(base, ahead));
    mode1::append(prefetched, pbr::packet(base, xll.subspan(100), {.sync = false}));
    write("d4-pbr-prefetch.dts", prefetched, 1);
    const auto independent = standalone::waveform(2, 0);
    const Set matrix_pair{.channels = 2, .first_channel = 0, .mask = 0, .storage = 16};
    // The first full-rate pair warms the filter for the residual on the
    // second, inherited AU. Quarter-rate Core assets need 1024 ticks.
    for (auto [rate, base_code, code, ref] : {std::tuple{32000u, 3u, 3u, 0u},
                                            std::tuple{44100u, 8u, 7u, 1u},
                                            std::tuple{48000u, 13u, 13u, 2u}}) {
        write("matrix-" + std::to_string(rate * 4) + ".xll",
              standalone::matrix_bands(code + 1, {matrix_pair, {1, 2, 0}}), 1);
        for (bool upper : {false, true}) {
            Bytes stream, split, longer;
            std::array<Bytes, 3> units;
            for (unsigned n = 0; n < units.size(); ++n) {
                units[n] = ma::high_rate_bed(base_code, code + upper, ref, upper, n == 1, n == 0);
                mode1::append(stream, units[n]);
                mode1::append(longer, ma::high_rate_bed(base_code, code + upper, ref, upper, n == 1, n == 0, 1024));
            }
            for (const auto& au : pbr::split(units, 2, 4, code + upper, ref)) mode1::append(split, au);
            const auto name = "ma-" + std::to_string(rate * (upper ? 4 : 2));
            write(name + ".dts", stream, 1);
            write(name + "-split.dts", split, 1);
            write(name + "-ticks-1024.dts", longer, 1);
        }
    }
    Bytes smoothed, ordinary;
    std::array<Bytes, 4> packets;
    for (unsigned i = 0; i < packets.size(); ++i) {
        packets[i] = pbr::packet(core(), standalone::waveform(2, i, i == 2), {.channels = 2});
        mode1::append(ordinary, packets[i]);
    }
    for (const auto& packet : pbr::split(packets, 2, 4)) mode1::append(smoothed, packet);
    write("ma-stereo.dts", ordinary, 1);
    write("ma-split.dts", smoothed, 1);
    // One 512-tick ExSS interval at a quarter of the reference clock.
    // Only FL uses a residual. The test supplies a split Core and PBR timing.
    for (const auto& [hz, code] : {std::pair{8000, 0u}, std::pair{12000, 10u}}) {
        Bytes body;
        append_sets(body, {{2, 0, 6, true}}, 24, false, {}, sample, code, 64);
        write("ma-" + std::to_string(hz) + ".xll", xll_frame(body, 1, false, 6), 1);
    }
    // Table 8-4. No speaker coefficients: the ExSS matrix consumes
    // the two channels of the first set, then the mono second set.
    for (const auto [hz, code, shift] : {std::array{8000u, 0u, 6u}, {12000u, 10u, 6u},
                                         {22050u, 5u, 7u}, {24000u, 11u, 7u},
                                         {48000u, 12u, 8u}, {96000u, 13u, 9u}}) {
        Bytes body;
        append_sets(body, {{2, 0, 0}, {1, 2, 0}}, 24, false, {}, sample, code, 1u << shift);
        while ((14 + body.size()) % 4) body.push_back(0);
        write("matrix-" + std::to_string(hz) + ".xll", xll_frame(body, 2, false, shift), 1);
    }
    // Table 8-4. Four full primary sets at 12 kHz fit in one short ExSS.
    // Tag each signal with a quarter-scale impulse at its own time.
    const auto tagged = [](unsigned ch, unsigned i) {
        return sample(ch, i) + (i == 2 * ch ? 1 << 21 : 0);
    };
    Bytes wide;
    append_sets(wide, {{16, 0, 0}, {16, 16, 0}, {16, 32, 0}, {16, 48, 0}},
                24, false, {}, tagged, 10, 64);
    while ((14 + wide.size()) % 4) wide.push_back(0);
    write("matrix-64-12000.xll", xll_frame(wide, 4, false, 6), 1);
    write("matrix-pair-192000.xll", standalone::matrix_bands(14, {matrix_pair}), 1);
    // Four active sets in wire order. The fixed mono lies between
    // replacement groups 3 and 1. Group 2 supplies the final signal.
    const auto version = [](unsigned group, unsigned first, bool active, unsigned count = 1) {
        return Set{.channels = count, .first_channel = first, .mask = 0, .replacement = group, .active = active};
    };
    const auto matrix_sets = [&](std::string name, std::initializer_list<Set> sets) {
        Bytes body;
        append_sets(body, sets, 24, true, {24, 4});
        while ((14 + body.size()) % 4) body.push_back(0);
        write("matrix-" + name + ".xll", xll_frame(body, static_cast<unsigned>(sets.size()), true), 1);
    };
    for (unsigned selection : {0u, 3u, 5u, 6u}) {
        const auto sets = {version(3, 0, !(selection & 1), 2), version(3, 2, selection & 1, 2), Set{1, 8, 0},
                           version(1, 4, !(selection & 2)), version(1, 5, selection & 2),
                           version(2, 6, !(selection & 4)), version(2, 7, selection & 4)};
        const auto suffix = "-" + std::to_string(selection);
        matrix_sets("48000" + suffix, sets);
        write("matrix-192000" + suffix + ".xll", standalone::matrix_bands(14, sets), 1);
    }
    matrix_sets("missing", {version(1, 0, false), version(1, 1, false), {2, 2, 0}});
    matrix_sets("conflict", {version(1, 0, true), version(1, 1, true)});
    matrix_sets("width", {version(1, 0, true, 2), version(1, 2, false)});
    matrix_sets("narrow", {version(1, 0, false, 2), version(1, 2, true)});
    matrix_sets("before", {version(1, 0, true), {1, 1, 0}, version(1, 2, false)});
    matrix_sets("interleaved", {version(1, 0, false), {1, 1, 0}, version(1, 2, true)});
    // Groups 3 and 1 each carry stereo and mono alternatives. Their
    // selected widths trade places while the ExSS matrix keeps three rows.
    const auto widths = [&](std::string name, std::initializer_list<Set> sets) {
        matrix_sets(name + "-48000", sets);
        write("matrix-" + name + "-192000.xll", standalone::matrix_bands(14, sets), 1);
    };
    for (bool change : {false, true}) {
        const auto a = version(3, 0, !change, 2), b = version(3, 2, change);
        const auto c = version(1, 3, change, 2), d = version(1, 5, !change);
        widths(change ? "one-two" : "two-one", {a, b, c, d});
        if (change) widths("crossed", {a, c, b, d});
    }
    Bytes pair_inputs;
    append_sets(pair_inputs, {{2, 0, 0}}, 24);
    while ((14 + pair_inputs.size()) % 4) pair_inputs.push_back(0);
    write("matrix-pair.xll", xll_frame(pair_inputs, 1), 1);
    Bytes es_bed, x96_bed, x96_upper;
    const auto upper_pair = ma::high_rate_bed(13, 14, 2, true, false);
    for (unsigned i = 0; i < 3; ++i) {
        mode1::append(es_bed, pbr::packet(xch(i), standalone::waveform(8, i)));
        mode1::append(x96_bed, pbr::packet(x96_frame(i), standalone::waveform(1, i, false, true),
                                          {.channels = 1, .rate_code = 13}));
        mode1::append(x96_upper, pbr::packet(x96_frame(i), pbr::payload(upper_pair),
                                            {.channels = 2, .rate_code = 14}));
    }
    write("ma-xch.dts", es_bed, 1);
    write("ma-x96.dts", x96_bed, 1);
    write("ma-x96-upper.dts", x96_upper, 1);
    // Long Type IV periods use two carrier lanes. Keep the base clock
    // fixed while varying the duration of both Core and its XLL asset.
    for (unsigned shift : {0u, 1u, 2u, 3u}) {
        const auto samples = 512u << shift;
        auto au = core(samples, false, 16, 13, false, {samples / 32});
        Bytes body;
        append_sets(body, {{2, 0, 6}}, 24, false, {}, sample, 12, 256, 11, samples / 256);
        const auto xll = xll_frame(body, 1, false, 8, 0, 11, 1 + shift);
        mode1::append(au, wrap_xll(xll, 2, 24, true, true, samples));
        write("ma-ticks-" + std::to_string(samples) + ".dts", au, 3);
    }

    write("xll-stereo.dts", pbr::packet({}, independent, {.channels=2}), 1);
    write("xll-short.dts", pbr::packet({}, pbr::View(independent).first(8), {.channels=2}), 1);
    write("xll-alternates.dts", standalone::alternates(), 1);
    Bytes xll_matrices;
    for (const auto& au : standalone::alternate::stream()) mode1::append(xll_matrices, au);
    write("xll-alternate-matrices.dts", xll_matrices, 1);
    Bytes xll_hierarchy;
    for (unsigned au = 0; au < 4; ++au) mode1::append(xll_hierarchy, standalone::alternate::hierarchy(au));
    write("xll-hierarchy-versions.dts", xll_hierarchy, 1);
    using MatrixCase = standalone::alternate::MatrixCase;
    for (const auto& [name, mode] : {std::pair{"xll-primary-parallel.dts", MatrixCase::parallel},
                                     std::pair{"xll-primary-loro.dts", MatrixCase::loro},
                                     std::pair{"xll-physical-hierarchy.dts", MatrixCase::physical_hierarchy},
                                     std::pair{"xll-physical-parallel.dts", MatrixCase::physical_parallel},
                                     std::pair{"xll-physical-loro.dts", MatrixCase::physical_loro},
                                     std::pair{"xll-selected-loro.dts", MatrixCase::selected_loro},
                                     std::pair{"xll-occupied-mask.dts", MatrixCase::occupied_mask}}) {
        Bytes stream;
        std::array<Bytes, 5> units;
        for (unsigned au = 0; au < 4; ++au) {
            units[au + 1] = standalone::alternate::primary(au, mode);
            mode1::append(stream, units[au + 1]);
        }
        write(name, stream, 1);
        if (mode == MatrixCase::selected_loro) {
            stream.clear();
            units[0] = units[1]; // Priming AU uses only the carrier.
            // The first split lies inside A's reduction matrix. The
            // following packet also carries the beginning of B.
            for (const auto& au : pbr::split(units, 6, 48)) mode1::append(stream, au);
            write("xll-selected-loro-split.dts", stream, 1);
        }
    }
    Bytes xll_dual;
    for (const auto& au : standalone::alternate::dual_stream()) mode1::append(xll_dual, au);
    write("xll-alternate-192.dts", xll_dual, 1);
    for (unsigned bits : {16u, 24u}) {
        Bytes stereo;
        for (unsigned i = 0; i < 4; ++i) mode1::append(stereo, loro(bits, i, false));
        write("xll-loro-" + std::to_string(bits) + ".dts", stereo, 1);
    }
    Bytes ma_loro;
    for (unsigned i = 0; i < 4; ++i) mode1::append(ma_loro, loro(24, i, true));
    write("ma-loro.dts", ma_loro, 1);
    for (bool residual : {false, true}) {
        Bytes stream;
        for (unsigned i = 0; i < 4; ++i) mode1::append(stream, replacement_loro(i, residual));
        write(residual ? "ma-replacement-loro.dts" : "xll-replacement-loro.dts", stream, 1);
    }
    write("xll-residual.dts", pbr::packet({}, standalone::waveform(2, 0, true), {.channels=2}), 1);
    Bytes xll_delay, xll_switch, xll_96;
    for (const auto& au : standalone::delayed()) mode1::append(xll_delay, au);
    for (const auto& au : standalone::switched()) mode1::append(xll_switch, au);
    for (unsigned i = 0; i < 3; ++i)
        mode1::append(xll_96, pbr::packet({}, standalone::waveform(2, i, false, true),
                                          {.channels=2, .static_fields=i == 0, .rate_code=13}));
    write("xll-delay.dts", xll_delay, 1);
    write("xll-switch.dts", xll_switch, 1);
    write("xll-96.dts", xll_96, 1);
    Bytes xll_parallel;
    for (unsigned i = 0; i < 3; ++i) mode1::append(xll_parallel, standalone::parallel(i));
    write("xll-parallel.dts", xll_parallel, 1);
    // Eight feeds as 5.1 plus Lh/Rh. Later AUs inherit the group mask.
    Bytes xll_high, xll_high_implicit;
    for (unsigned i = 0; i < 3; ++i) {
        Bytes body;
        append_sets(body, {{8, 0, 0xa03f}}, 24, false, {},
                    [i](unsigned c, unsigned t) { return sample(c, 10000 * i + t); }, 12, 256, 16);
        while ((14 + body.size()) % 4) body.push_back(0);
        const auto payload = xll_frame(body, 1, false, 8, 0, 16);
        mode1::append(xll_high, wrap_xll(payload, 8, 24, false, true, 512, i == 0, 0x2f));
        mode1::append(xll_high_implicit, wrap_xll(payload, 8, 24, false, true, 512, i == 0, std::nullopt));
    }
    write("xll-top-front.dts", xll_high, 1);
    write("xll-top-front-implicit.dts", xll_high_implicit, 1);
    // AU 2 fits the signed 24-bit domain with the incoming position ramp.
    // Decoded in isolation the inverse fold exceeds negative full scale.
    Bytes ramp;
    for (unsigned i = 0; i < 4; ++i) {
        auto ext = mode1::tail(2, 1 - i % 2, 58, mode1::Mapping::position);
        mode1::append(ramp, mode1::packet(ext, false, [i](unsigned channel, unsigned t) {
            return i == 2 && channel == 1 && t == 2 ? -8388608 + 37500 : sample(channel, t);
        }));
    }
    write("d1-ramp.dts", ramp, 1);
    write("d0-51.dts", mode1::stream(1, mode1::Mapping::five_one), 1);
    write("d1-position.dts", mode1::stream(2, mode1::Mapping::position), 1);
    write("d0.dts", mode1::stream(1), 1);
    write("d1.dts", mode1::stream(2), 1);
    write("d3.dts", mode1::stream(4), 1);
    const auto fixed = presentation(Heights::original);
    write("fixed.dts", fixed, 3);
    Bytes fixed_split;
    for (const auto& au : pbr::split(std::array{fixed, fixed, fixed})) mode1::append(fixed_split, au);
    write("fixed-split.dts", fixed_split, 1);
    write("bed-only.dts", presentation(Heights::none), 1);
    write("core.dts", core(), 3);
    Bytes varying;
    for (unsigned amplitude : {16u, 4u, 9u}) {
        const auto unit = core(192, false, amplitude);
        varying.insert(varying.end(), unit.begin(), unit.end());
    }
    write("core-varying.dts", varying, 1);
    // Equal Q23 subbands after C.3.5. The signed 8-bit codes ±2 and
    // ±4 dequantize exactly to ±98878 and ±197756 at scale index 110.
    constexpr int lr[]{6, -2};
    write("core-lr.dts", core_layout(2, 2, false, 192, 0, 13, {}, lr), 1);
    write("core-ms.dts", core_layout(3, 2, false, 192, 2), 1);
    write("core-ms-lfe.dts", core_layout(3, 2, true, 192, 2), 1);
    write("core-ltrt.dts", core_layout(4, 2, false, 192, 2), 1);
    // Table 7-7: a Core coded frame can span 2, 4, or 8 ExSS intervals
    // of 512 samples each. Preserve the independent frame as the PCM oracle.
    for (unsigned samples : {1024u, 2048u, 4096u}) {
        Bytes span;
        for (unsigned amplitude : {16u, 4u, 9u})
            mode1::append(span, core(samples / 4, false, amplitude, 13, false, {samples / 32}));
        write("core-span-" + std::to_string(samples) + ".dts", span, 1);
    }
    write("core-span-51.dts", core(2048, true, 16, 13, true, {128}), 3);
    // Same two independent signals as the first two core-varying AUs.
    // Split the second at a non-group boundary and align each tail.
    Bytes dual = dual_mono(16);
    mode1::append(dual, dual_mono(4, {10, 31}));
    mode1::append(dual, dual_mono(4, {6, 1}));
    write("core-dual.dts", dual, 1);
    Bytes stereo;
    for (unsigned i = 0; i < 3; ++i) mode1::append(stereo, predicted_core(i, false));
    write("adpcm.dts", stereo, 1);
    Bytes high_rate;
    for (unsigned i = 0; i < 3; ++i) mode1::append(high_rate, x96_frame(i));
    write("x96.dts", high_rate, 1);
    Bytes hra, hra_44100;
    for (unsigned i = 0; i < 3; ++i) {
        const auto packet = xbr(i);
        mode1::append(hra, packet);
        mode1::append(hra_44100, clock_44100(packet));
    }
    write("hra.dts", hra, 1);
    write("44100-hra.dts", hra_44100, 1);
    // Only the Rsr high band changes. Compare JOINX96=1 with two
    // independently coded controls through the same external decoder.
    const auto high_band = [&](const char* name, X96Band right) {
        auto packet = core(192, true, 2);
        mode1::append(packet, xxch_components(false, xxch({.embedded = false}), {},
                                               xxch_x96(false, {5}, {1}, right), true));
        write(name, packet, 3);
    };
    high_band("xxch-join.dts", {.join = 1});
    high_band("xxch-lsr.dts", {1});
    high_band("xxch-rss.dts", {5});
    // Table E-2. Send the same rear pair inside Core or in ExSS.
    for (auto [layer, inside, outside] : {
             std::tuple{XxchLayer::none, "xxch-3.dts", "xxch-5.dts"},
             std::tuple{XxchLayer::xbr, "xxch-8.dts", "xxch-9.dts"},
             std::tuple{XxchLayer::x96, "xxch-12.dts", "xxch-13.dts"}}) {
        Bytes in_core, in_exss, in_core_44100, in_exss_44100;
        for (unsigned scale : {55u, 54u, 53u}) {
            const XxchMatrix mix{.scale = scale};
            const auto embedded = embedded_xxch(layer, mix);
            auto external = core(192, true, 7);
            mode1::append(external, xxch_exss(false, xxch(mix), layer));
            mode1::append(in_core, embedded);
            mode1::append(in_exss, external);
            mode1::append(in_core_44100, clock_44100(embedded));
            mode1::append(in_exss_44100, clock_44100(external));
        }
        write(inside, in_core, 1);
        write(outside, in_exss, 1);
        write(std::string("44100-") + inside, in_core_44100, 1);
        write(std::string("44100-") + outside, in_exss_44100, 1);
    }
#ifdef OOA_HAVE_DTS_LBR
    write("express.dts", Bytes(std::begin(express_frame), std::end(express_frame)), 3);
#endif
    Bytes es;
    for (unsigned i = 0; i < 3; ++i) mode1::append(es, xch(i));
    write("xch.dts", es, 1);
    write("residual.dts", presentation(Heights::residual_bed), 1);
}
