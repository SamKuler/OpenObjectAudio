// SPDX-License-Identifier: Apache-2.0
#include "fixtures/ffmpeg/decoder_test.hpp"
#include "fixtures/ffmpeg/eac3_audio_frames.hpp"
#include "native_eac3.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <numbers>
#include <utility>

namespace {

using namespace eac3_test;
using eac3_fixture::channel_frame;
using Role = ooa::SpeakerRole;
using Options = ooa::Eac3DecoderOptions;
using Issue = ooa::Eac3SubstreamIssue;
using Planes = std::map<Role, std::vector<float>>;

Planes samples(Decoder& decoder, const Bytes& group, unsigned blocks = 1,
               std::optional<Role> silent_role = {}) {
    const auto result = decode_au(decoder, access_unit(group, blocks));
    require(result.frames.size() * blocks == 6, "one frame per coded time group");
    Planes planes;
    for (const auto& frame : result.frames) {
        const auto& data = frame.scene->data();
        const auto& bed = std::get<ooa::DirectSpeakers>(data.elements.at(0).content);
        require(data.info.sample_count == blocks * 256 && data.planes.size() == bed.layout.size(),
                "all native planes at the coded block length");
        for (std::size_t i = 0; i < bed.layout.size(); ++i) {
            const auto role = bed.layout[i].role;
            const auto& pcm = frame.scene->plane(bed.signals[i])->samples;
            require(role == silent_role || std::any_of(pcm.begin(), pcm.end(), [](float v) { return v != 0; }),
                    "empty channel plane");
            auto& output = planes[role];
            output.insert(output.end(), pcm.begin(), pcm.end());
        }
    }
    for (const auto& [role, plane] : planes)
        require(plane.size() == 1536, "one plane per speaker in every group");
    return planes;
}

Planes decode(const Bytes& group, Options options = {}) {
    Decoder decoder(options);
    return samples(decoder, group);
}

void check_routes(const Bytes& base, const Bytes& dep, const Planes& expected) {
    require(decode(joined(base, dep)) == expected, "channel identities or PCM differ");
}

void default_maps() {
    const auto base = channel_frame(7, true, 2048);
    const auto independent = decode(base);
    for (unsigned acmod = 0; acmod < 8; ++acmod) {
        for (bool lfe : {false, true}) {
            auto expected = independent;
            // Both dual-mono programmes need explicit locations in a presentation.
            if (acmod == 0) {
                const auto implicit = channel_frame(0, lfe, 8192, true);
                const auto error = reject(access_unit(joined(base, implicit), 1), Status::unsupported_substream);
                require(error.detail == static_cast<int>(Issue::dual_mono_dependent_without_channel_map),
                        "dual mono with no locations");
                for (const auto& [id, pcm] : decode(channel_frame(2, lfe, 8192)))
                    expected[id] = pcm;
                check_routes(base, channel_frame(0, lfe, 8192, true, 0xa000 | lfe), expected);
            } else {
                for (const auto& [id, pcm] : decode(channel_frame(acmod, lfe, 8192)))
                    expected[id] = pcm;
                check_routes(base, channel_frame(acmod, lfe, 8192, true), expected);
            }
        }
    }
}

void custom_locations() {
    // Table E.1.4 in transmitted bit order, with each pair in coded order.
    const std::array<std::vector<Role>, 16> locations{{
        {Role::front_left}, {Role::centre}, {Role::front_right},
        {Role::surround_left}, {Role::surround_right},
        {Role::front_left_of_centre, Role::front_right_of_centre},
        {Role::rear_left, Role::rear_right}, {Role::back_centre}, {Role::top_centre},
        {Role::surround_direct_left, Role::surround_direct_right},
        {Role::wide_left, Role::wide_right}, {Role::top_front_left, Role::top_front_right},
        {Role::top_front_centre}, {Role::top_surround_left, Role::top_surround_right},
        {Role::lfe2}, {Role::lfe}
    }};
    const auto base = channel_frame(1, false, 2048);
    const auto independent = decode(base);
    const auto stereo = decode(channel_frame(2, false, 8192));
    const auto& left = stereo.at(Role::front_left);
    const auto& right = stereo.at(Role::front_right);
    require(left != right && left != independent.at(Role::centre), "distinct reference signals");
    for (unsigned bit = 0; bit < locations.size(); ++bit) {
        const auto& ids = locations[bit];
        const bool pair = ids.size() == 2;
        auto expected = independent;
        expected[ids[0]] = left;
        if (pair) expected[ids[1]] = right;
        check_routes(base, channel_frame(pair ? 2 : 1, false, 8192, true, 1u << (15 - bit)), expected);
    }
}

void multichannel_permutations() {
    const auto base = channel_frame(7, true, 2048);
    const auto independent = decode(base);
    for (unsigned acmod : {6u, 7u}) {
        const auto reference = decode(channel_frame(acmod, true, 8192));
        auto expected = independent;
        for (const auto& [id, pcm] : reference) expected[id] = pcm;
        const uint16_t canonical = acmod == 6 ? 0xb801 : 0xf801;
        check_routes(base, channel_frame(acmod, true, 8192, true, canonical), expected);
    }
    // Lrs/Rrs, Vhl/Vhr, LFE2, LFE assign six coded inputs to five new positions and one replacement.
    const auto source = decode(channel_frame(7, true, 8192));
    auto expected = independent;
    expected[Role::rear_left] = source.at(Role::front_left);
    expected[Role::rear_right] = source.at(Role::centre);
    expected[Role::top_front_left] = source.at(Role::front_right);
    expected[Role::top_front_right] = source.at(Role::surround_left);
    expected[Role::lfe2] = source.at(Role::surround_right);
    expected[Role::lfe] = source.at(Role::lfe);
    check_routes(base, channel_frame(7, true, 8192, true, 0x0213), expected);
}

void channel_counts() {
    const auto base = channel_frame(7, true, 2048);
    for (uint16_t map : {0x0000, 0x0200}) {
        const auto dep = channel_frame(1, false, 8192, true, map);
        const auto error = reject(access_unit(joined(base, dep), 1), Status::corrupt_audio);
        require(error.stage == Stage::bitstream_header && error.detail == -0x7030c0a &&
                error.source_byte_offset == base.size(), "chanmap count must match coded channels");
    }
}

void parsed_headers() {
    const auto read = [](const Bytes& frame) {
        ooa::eac3::Header result{};
        require(ooa::eac3::parse_header(frame, result),
                "read complete E-AC-3 BSI");
        return result;
    };
    const auto independent = read(eac3_fixture::mono_frame(6, false, false).bytes);
    require(independent.stream_type == Type::independent && independent.substream_id == 0 &&
            independent.acmod == 1 && independent.lfeon == 0 &&
            independent.sample_rate == 48000 && independent.num_blocks == 6 &&
            !independent.channel_map_present && independent.channel_map == 0x4000 && !independent.parser_detail,
            "independent six-block header");

    const auto core = read(eac3_fixture::ac3_mono());
    require(core.stream_type == Type::ac3_core && core.substream_id == 0 && !core.channel_map_present &&
            core.channel_map == 0x4000, "AC-3 core effective mono locations");

    const auto implicit = read(channel_frame(6, true, 8192, true));
    const auto custom = read(channel_frame(6, true, 8192, true, 0xb801));
    require(implicit.stream_type == Type::dependent && implicit.substream_id == 0 && implicit.acmod == 6 &&
            implicit.lfeon == 1 && implicit.num_blocks == 1 && !implicit.channel_map_present &&
            implicit.channel_map == 0xb801 && custom.channel_map_present &&
            custom.channel_map == implicit.channel_map, "transmitted and effective dependent maps");

    ooa::eac3::Header bad{};
    const auto invalid = channel_frame(1, false, 8192, true, 0x0200);
    require(!ooa::eac3::parse_header(invalid, bad) && bad.parser_detail == -0x7030c0a,
            "original channel-map diagnostic");
    const auto complete = channel_frame(1, false, 8192);
    require(!ooa::eac3::parse_header(std::span(complete).first(complete.size() - 2), bad) && !bad.parser_detail,
            "declared frame size differs from input length");
}

void programme_gain() {
    using Programme = ooa::Eac3DualMonoProgramme;
    std::array<eac3_fixture::ProgrammeGain, 2> words{};
    words[1].dialnorm = 25;
    const auto reference = decode(channel_frame(2, false, 8192));
    const auto check = [&](int target, bool heavy, std::array<float, 2> scales) {
        const auto frame = channel_frame(0, false, 8192, false, std::nullopt, words);
        for (int ch = 0; ch < 2; ++ch) {
            const Options opts{.drc_scale = 1, .heavy_compr = heavy, .target_level = target,
                               .dual_mono_programme = ch == 0 ? Programme::first : Programme::second};
            const auto& original = reference.at(ch == 0 ? Role::front_left : Role::front_right);
            const auto selected = decode(frame, opts);
            const auto& pcm = selected.at(Role::centre);
            for (std::size_t n = 0; n < original.size(); ++n)
                require(pcm[n] == original[n] * scales[ch], "incorrect programme gain");
        }
    };
    check(-31, false, {1.0f, 0.5f});
    words[0].dynrng = 0xe0; // half
    words[1].dynrng = 0x20; // double
    check(0, false, {0.5f, 2.0f});
    words[0].compr = 0xe0;  // quarter
    words[1].compr = 0xf0;  // half
    check(0, true, {0.25f, 0.5f});
    words[1].compr.reset();
    check(0, true, {0.25f, 2.0f});
}

void block_gain_overlap() {
    // Three blocks carry gains 1/2, 2, 2. The last block reuses the previous word.
    // Encode the reference gains directly into each block's spectral coefficient.
    const std::array<std::optional<uint8_t>, 2> updates{0x20, std::nullopt};
    Decoder scaled({.drc_scale = 1}), reference;
    for (const unsigned window : {0u, 1u, 0u}) {
        const auto coded = channel_frame(1, false, 2048, false, {}, {{{31, {}, 0xe0}, {}}}, {updates, window});
        ooa::eac3::Header h;
        ooa::eac3::Regions regions;
        require(ooa::eac3::parse_header(coded, h) && ooa::eac3::valid_crc(coded) &&
                ooa::eac3::NativePcm{}.read(coded, h, regions, true) == ooa::eac3::ParseStatus::ok &&
                regions.dynrng[0][0] == 0xe0 && regions.dynrng[1][0] == 0x20 && !regions.dynrng[2][0],
                "explicit gain words and reuse remain distinct");
        const auto pcm = samples(scaled, coded, 3).at(Role::centre);
        const auto half = channel_frame(1, false, 1024, false, {}, {}, {.short_transform_mask = window});
        const auto twice = channel_frame(1, false, 4096, false, {}, {}, {.short_transform_mask = window});
        const auto au = access_unit(joined(joined(half, twice), twice), 3);
        const auto expected = decode_au(reference, au);
        std::size_t i = 0;
        float peak = 0, error = 0;
        for (const auto& frame : expected.frames)
            for (const float value : frame.scene->data().planes.at(0).samples) {
                peak = std::max(peak, std::abs(value));
                error = std::max(error, std::abs(value - pcm.at(i++)));
            }
        require(i == pcm.size() && peak > 0 && error <= 8 * std::numeric_limits<float>::epsilon() * peak,
                "changing gains across transform overlap match pre-scaled coefficients");
    }
}

// TS 102 366 6.9.4, specialized to the first two spectral bins. Integrate
// I0 over a full turn for an independent reference to the alpha-5 KBD window.
void two_bin_pcm(bool converted) {
    constexpr double pi = std::numbers::pi;
    std::array<double, 257> window{};
    double sum = 0;
    for (unsigned n = 0; n < window.size(); ++n) {
        const double x = (n - 128.0) / 128;
        const double radius = 5 * pi * std::sqrt(1 - x * x);
        for (unsigned j = 0; j < 64; ++j)
            sum += std::exp(radius * std::cos(2 * pi * j / 64));
        window[n] = sum;
    }
    for (double& value : window) value = std::sqrt(value / sum);

    struct Block { int first, second; bool short_windows; uint8_t dynrng; double scale; };
    constexpr std::array<Block, 6> blocks{{
        {4096, -1024, false, 0, 1}, {-2048, 4096, true, 0xe0, 0.5},
        {1024, 2048, true, 0x20, 2}, {-1024, 0, false, 0, 1},
        {0, -2048, true, 0, 1}, {0, 0, false, 0, 1}}};
    Bytes au;
    for (const auto& b : blocks) {
        eac3_fixture::ChannelCoding coding{.short_transform_mask = b.short_windows ? 1u : 0u,
                                          .second_mantissa = static_cast<uint16_t>(b.second)};
        if (converted) {
            coding.ac3_source.emplace();
            if (au.empty()) coding.ac3_source->size_code = 37;
        }
        au = joined(std::move(au), channel_frame(1, false, static_cast<uint16_t>(b.first), false, {},
                    {{{31, {}, b.dynrng}, {}}}, coding));
    }
    Decoder decoder({.drc_scale = 1});
    const auto result = decode_au(decoder, au);
    require(result.frames.size() == blocks.size(), "six single-block transforms");
    std::array<double, 256> tail{};
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const auto& b = blocks[i];
        const auto& pcm = result.frames[i].scene->data().planes.at(0).samples;
        require(pcm.size() == tail.size(), "one 256-sample transform hop");
        const auto coefficient = [&](unsigned n) {
            if (b.short_windows) {
                const double angle = pi * (n % 256 + 0.5) / 256;
                return n < 256 ? -b.first * std::cos(angle) : b.second * std::sin(angle);
            }
            const double angle = pi * (n + 128.5) / 512;
            return -b.first * std::cos(angle) - b.second * std::cos(3 * angle);
        };
        for (unsigned n = 0; n < pcm.size(); ++n) {
            const double scale = b.scale / 16384;
            const double sample = tail[n] + scale * coefficient(n) * window[n];
            require(std::abs(pcm[n] - sample) < 2 * std::numeric_limits<float>::epsilon(),
                    "two-bin long and short window reconstruction");
            tail[n] = scale * coefficient(n + 256) * window[255 - n];
        }
    }
}

void native_stereo_history() {
    Decoder stereo, left, right;
    for (unsigned frame = 0; frame < 4; ++frame) {
        const bool short_left = frame == 2;
        const auto both = channel_frame(2, false, 4096, false, {}, {},
                                        {.short_transform_mask = short_left ? 2u : 0u});
        const auto l = channel_frame(1, false, 4096, false, {}, {},
                                     {.short_transform_mask = short_left ? 1u : 0u});
        const auto r = channel_frame(1, false, 4608);
        const auto pcm = samples(stereo, both);
        require(pcm.at(Role::front_left) == samples(left, l).at(Role::centre) &&
                pcm.at(Role::front_right) == samples(right, r).at(Role::centre),
                "native stereo overlap must match each isolated source");
    }
}

void extended_programme_history() {
    using eac3_fixture::ChannelCoding;
    using eac3_fixture::ProgrammeGain;
    const std::array<std::optional<uint8_t>, 2> main_updates{0, 0};
    const ChannelCoding base_coding{.later_dynrng = main_updates};
    for (bool heavy : {false, true}) {
        const Options opts{.drc_scale = 0.75, .heavy_compr = heavy};
        Decoder whole(opts), primary_reference(opts), surround_reference(opts);
        for (int frame = 0; frame < 4; ++frame) {
            const uint8_t word = frame % 2 ? 0x2d : 0xe0;
            const std::array<std::optional<uint8_t>, 2> updates{word, std::nullopt};
            const ChannelCoding control{.later_dynrng = updates};
            const ChannelCoding switched{.later_dynrng = updates, .short_transform_mask = 2};
            const std::array<ProgrammeGain, 2> unity{{{31, 0, 0}, {}}};
            const std::array<ProgrammeGain, 2> selected{{{31, word, 0xd2}, {}}};
            const auto base = channel_frame(7, true, 2048, false, {}, unity, base_coding);
            const auto extension = channel_frame(2, false, 8192, true, 0x0200, selected, switched);
            const auto primary = channel_frame(7, true, 2048, false, {}, selected, control);
            const auto surrounds = channel_frame(2, false, 8192, false, {}, selected, switched);
            auto expected = samples(primary_reference, primary, 3);
            const auto stereo = samples(surround_reference, surrounds, 3);
            expected[Role::rear_left] = stereo.at(Role::front_left);
            expected[Role::rear_right] = stereo.at(Role::front_right);
            require(samples(whole, joined(base, extension), 3) == expected,
                    "extended gain and overlap on each retained and added plane");
        }
    }
}

void coupling_dither() {
    const auto source = eac3_fixture::coupled_noise();
    for (bool seeded : {false, true}) {
        Decoder decoder({.cons_noisegen = seeded});
        const auto pcm = samples(decoder, source, 6);
        const auto& left = pcm.at(Role::front_left);
        const auto& right = pcm.at(Role::front_right);
        double ll = 0, rr = 0, lr = 0;
        for (std::size_t n = 0; n < left.size(); ++n) {
            ll += left[n] * left[n];
            rr += right[n] * right[n];
            lr += left[n] * right[n];
        }
        const double similarity = lr / std::sqrt(ll * rr);
        // TS 102 366 6.3.4 assigns independent draws after uncoupling.
        require(std::abs(similarity) < 0.2, "independent upper-band dither");
    }
}

void snr_strategies() {
    Decoder reference;
    const auto expected = samples(reference, eac3_fixture::snr_offsets(0), 3);
    require(expected.at(Role::front_left) != expected.at(Role::front_right), "distinct stereo SNR references");
    for (unsigned strategy : {1u, 2u}) {
        const auto coded = eac3_fixture::snr_offsets(strategy);
        Decoder decoder;
        require(samples(decoder, coded, 3) == expected, "block SNR update and reuse preserve spectral values");
    }

    // Authored 48 kbit/s stereo AC-3. The first channel retains nonzero
    // allocations with fine offset 0 because the second channel uses 1.
    Bytes mixed{0x0b,0x77,0xc1,0xc8,0x04,0x40,0x43,0xe0,0x00,0xa1,0xe0,0x00,0xcf,0x9f,
                0x3e,0x7c,0xf9,0xf0,0xcf,0x9f,0x3e,0x7c,0xf9,0xf1,0x96,0xf0,0x03,0x8c};
    mixed.resize(192);
    auto control = mixed;
    control[26] = 0x07; // Fine offset 1 on both sides, identical allocation.
    control[2] = 0xba;
    control[3] = 0xa5;
    Decoder uniform;
    const auto planes = samples(uniform, control, 6, Role::front_right);
    require(planes.at(Role::front_right) == std::vector<float>(1536), "silent right channel");
    Decoder decoder;
    require(samples(decoder, mixed, 6, Role::front_right) == planes, "all-zero SNR shortcut is block-wide");
}

void independent_noise_history() {
    using eac3_fixture::ChannelCoding;
    const ChannelCoding noisy{.dither_only = true};
    const ChannelCoding extension_coding{.short_transform_mask = 2, .dither_only = true};
    const auto base = channel_frame(7, true, 0, false, {}, {}, noisy);
    const auto dep = channel_frame(2, false, 0, true, 0x0200, {}, extension_coding);
    for (bool seed_from_frame : {false, true}) {
        const Options opts{.cons_noisegen = seed_from_frame};
        Decoder single(opts), paired(opts);
        for (int frame = 0; frame < 3; ++frame) {
            // The zero-SNR fixture enables dither only on the full-band channels.
            auto extended = samples(paired, joined(base, dep), 1, Role::lfe);
            require(extended.erase(Role::rear_left) && extended.erase(Role::rear_right) &&
                    extended.at(Role::lfe) == std::vector<float>(1536) &&
                    samples(single, base, 1, Role::lfe) == extended, "dependent channels preserve the base dither history");
        }
    }
}

void multiple_source_history() {
    using eac3_fixture::ProgrammeGain;
    const std::array<std::optional<uint8_t>, 2> no_updates{};
    for (bool heavy : {false, true}) {
        const Options opts{.drc_scale = 0.75, .heavy_compr = heavy, .target_level = -31};
        Decoder group(opts), independent(opts), rear(opts), centre(opts);
        for (unsigned frame = 0; frame < 4; ++frame) {
            const uint8_t word = frame % 2 ? 0x2d : 0xe0;
            const std::array<std::optional<uint8_t>, 2> updates{word, std::nullopt};
            const std::array<ProgrammeGain, 2> owner{{{26, word, 0xd2}, {}}};
            auto primary_gain = owner, rear_gain = owner;
            primary_gain[0].dialnorm = 31;
            rear_gain[0].dialnorm = 29;
            const std::array<ProgrammeGain, 2> ignored{{{31, 0xf0, 0x20}, {}}};
            const std::array<ProgrammeGain, 2> intermediate{{{29, {}, {}}, {}}};
            const unsigned rear_switch = frame == 1 ? 2 : 0, centre_switch = frame == 2;
            const unsigned mantissa = 512 + frame * 512;
            const auto base = channel_frame(7, true, mantissa, false, {}, ignored, {no_updates});
            const auto d0 = channel_frame(2, false, 8192 + mantissa, true, 0x0200, intermediate,
                                           {no_updates, rear_switch, false, 0, false});
            const auto d1 = channel_frame(1, false, 4096 + mantissa, true, 0x4000, owner,
                                           {updates, centre_switch, false, 1});
            const auto primary = channel_frame(7, true, mantissa, false, {}, primary_gain, {updates});
            const auto stereo = channel_frame(2, false, 8192 + mantissa, false, {}, rear_gain, {updates, rear_switch});
            const auto mono = channel_frame(1, false, 4096 + mantissa, false, {}, owner, {updates, centre_switch});
            auto expected = samples(independent, primary, 3);
            const auto surrounds = samples(rear, stereo, 3);
            expected[Role::rear_left] = surrounds.at(Role::front_left);
            expected[Role::rear_right] = surrounds.at(Role::front_right);
            expected[Role::centre] = samples(centre, mono, 3).at(Role::centre);
            require(samples(group, joined(joined(base, d0), d1), 3) == expected,
                    "all source gains, windows and overlap");
        }
    }
}

void source_noise_isolation() {
    for (bool raw_seed : {false, true}) {
        for (bool change_rear : {false, true}) {
            const Options opts{.cons_noisegen = raw_seed};
            Decoder control(opts), changed(opts);
            for (unsigned frame = 0; frame < 4; ++frame) {
                const auto base = channel_frame(7, false, 0, false, {}, {}, {.dither_only = true});
                auto stream = [&](bool rear, bool perturb) {
                    const unsigned change = perturb && frame == 1;
                    return channel_frame(rear ? 2 : 1, false, 512, true, rear ? 0x0200 : 0x4000, {},
                                         {.short_transform_mask = change, .dither_only = !change,
                                          .substream_id = rear ? 0u : 1u, .last_dependent = !rear});
                };
                const auto expected = samples(control, joined(joined(base, stream(true, false)), stream(false, false)));
                const auto actual = samples(changed, joined(joined(base, stream(true, change_rear)), stream(false, !change_rear)));
                for (const auto& [role, plane] : expected) {
                    const bool changed_source = change_rear ? role == Role::rear_left || role == Role::rear_right
                                                            : role == Role::centre;
                    if (!changed_source) require(actual.at(role) == plane, "unrelated source dither changed");
                    else if (frame == 1) require(actual.at(role) != plane, "perturbation produced equal PCM");
                }
            }
        }
    }
}

void maximum_group() {
    struct Location { unsigned map; Role first, second = Role::custom; };
    const std::array<Location, 8> locations{{
        {0x0200, Role::rear_left, Role::rear_right}, {0x4000, Role::centre},
        {0x8000, Role::front_left}, {0x0400, Role::front_left_of_centre, Role::front_right_of_centre},
        {0x0020, Role::wide_left, Role::wide_right}, {0x0010, Role::top_front_left, Role::top_front_right},
        {0x0080, Role::top_centre}, {0x0008, Role::top_front_centre}
    }};
    const auto base = channel_frame(7, true, 1536);
    auto expected = decode(base);
    const auto padded = [](Bytes f) {
        f.resize(f.size() - 2);
        f.resize(4096);
        eac3_fixture::write(f, 21, 11, 2047);
        eac3_fixture::update_crc(f);
        return f;
    };
    Bytes compact, large, over_limit, collision;
    for (unsigned id = 0; id < locations.size(); ++id) {
        const auto& channel = locations[id];
        const bool pair = channel.second != Role::custom;
        const unsigned level = 3072 + id * 2048;
        const auto reference = decode(channel_frame(pair ? 2 : 1, false, level));
        expected[channel.first] = reference.at(pair ? Role::front_left : Role::centre);
        if (pair) expected[channel.second] = reference.at(Role::front_right);
        const auto make = [&](unsigned map) {
            return channel_frame(pair ? 2 : 1, false, level, true, map, {},
                                 {.substream_id = id, .last_dependent = id == 7});
        };
        const auto dep = make(channel.map);
        compact = joined(compact, dep);
        large = joined(large, padded(dep));
        over_limit = joined(over_limit, id == 2 ? make(0x0100) : dep);
        collision = joined(collision, id == 2 ? make(0x4000) : dep);
    }
    const auto group = joined(base, compact);
    require(expected.size() == 16 && decode(group) == expected &&
            decode(joined(padded(base), large)) == expected, "eight dependents, 16 planes, 36864-byte group");
    Decoder history;
    require(samples(history, group) == expected && samples(history, group) != expected,
            "second AU carries per-source overlap");
    history.reset(1, 0);
    require(samples(history, group) == expected, "reset clears all nine encoded-source histories");
    const auto unsupported = [&](const Bytes& invalid, Issue issue) {
        const auto error = reject(access_unit(joined(base, invalid), 1), Status::unsupported_substream);
        require(error.detail == static_cast<int>(issue), "invalid layout diagnostic");
    };
    unsupported(over_limit, Issue::channel_union_exceeds_limit);
    unsupported(collision, Issue::conflicting_dependent_channels);
}

void lfe_transform_window() {
    const auto base = channel_frame(7, true, 2048);
    const auto last = channel_frame(1, true, 8192, true, 0x4001, {}, {.short_transform_mask = 1, .substream_id = 1});
    const auto expected = decode(channel_frame(1, true, 8192, false, {}, {}, {.short_transform_mask = 1}));
    for (unsigned rear_window : {1u, 2u}) {
        const auto middle = channel_frame(2, false, 4096, true, 0x0200, {},
                                          {.short_transform_mask = rear_window, .last_dependent = false});
        const auto actual = decode(joined(joined(base, middle), last));
        require(actual.at(Role::centre) == expected.at(Role::centre) &&
                actual.at(Role::lfe) == expected.at(Role::lfe),
                "last mono+LFE source retains its own short and long transforms");
    }
}

void coupled_ac3_extension() {
    std::ifstream input(OOA_TEST_COUPLED_CORE, std::ios::binary);
    Bytes core_bytes{std::istreambuf_iterator<char>(input), {}};
    require(core_bytes.size() == 768, "read two 96 kb/s AC-3 core syncframes");
    const std::array<std::optional<uint8_t>, 5> updates{};
    const auto last = channel_frame(6, false, 0, true, {}, {}, {.later_dynrng = updates, .dither_only = true, .substream_id = 1});
    const auto last_reference = channel_frame(6, false, 0, false, {}, {}, {.later_dynrng = updates, .dither_only = true});
    for (bool mono : {false, true}) {
        const Options opts{.cons_noisegen = false};
        Decoder whole(opts), core(opts), first_source(opts), last_source(opts);
        const unsigned mode = mono ? 1 : 2;
        const auto first = channel_frame(mode, false, 0, true, mono ? 0x4000 : 0x0200, {},
                                         {.later_dynrng = updates, .dither_only = true, .last_dependent = false});
        const auto first_reference = channel_frame(mode, false, 0, false, {}, {}, {.later_dynrng = updates, .dither_only = true});
        for (size_t offset : {0u, 384u}) {
            Bytes group(core_bytes.begin() + offset, core_bytes.begin() + offset + 384);
            auto expected = samples(last_source, last_reference, 6);
            expected[Role::lfe] = samples(core, group, 6, Role::lfe).at(Role::lfe);
            auto pcm = samples(first_source, first_reference, 6);
            if (mono) {
                expected[Role::centre] = pcm.at(Role::centre);
            } else {
                expected[Role::rear_left] = pcm.at(Role::front_left);
                expected[Role::rear_right] = pcm.at(Role::front_right);
            }
            require(samples(whole, joined(joined(group, first), last), 6, Role::lfe) == expected, "coupling, dither and overlap match each encoded source");
        }
    }
}

void configured_flush() {
    const Options opts{.drc_scale = 0.75, .heavy_compr = true, .target_level = -31, .cons_noisegen = true};
    Decoder decoder(opts);
    const auto base = channel_frame(7, true, 2048);
    const auto first = channel_frame(2, false, 4096, true, 0x0200, {}, {.dither_only = true, .last_dependent = false});
    const auto last = channel_frame(1, false, 8192, true, 0x4000, {{{26, 0xe0, 0x20}, {}}}, {.substream_id = 1});
    const auto group = joined(joined(base, first), last);
    const auto fresh = samples(decoder, group);
    decoder.reset(1, 0);
    require(samples(decoder, group) == fresh, "reset reproduces gains, dither and zero overlap");
    // Without a compression word the heavy mode falls back to scaled light DRC.
    const auto light = channel_frame(1, false, 8192, false, {}, {{{31, {}, 0xe0}, {}}});
    decoder.reset(2, 0);
    const auto after = samples(decoder, light);
    require(after == decode(light, {.drc_scale = 0.75}) && after != decode(light),
            "light DRC scale survives reset when heavy DRC is enabled");
}

void multiple_dependent_failures() {
    const std::array<std::optional<uint8_t>, 2> no_updates{}, later_word{std::nullopt, 0};
    const auto base = channel_frame(7, true, 1536, false, {}, {}, {no_updates});
    const auto last = channel_frame(1, false, 8192, true, 0x4000, {}, {.later_dynrng = no_updates, .substream_id = 1});
    const auto middle = channel_frame(2, false, 4096, true, 0x0200, {}, {.later_dynrng = no_updates, .last_dependent = false});
    const auto check = [&](const Bytes& first, const Bytes& second) {
        const auto au = access_unit(joined(joined(base, first), second), 3);
        const auto error = reject(au, Status::corrupt_audio);
        require(error.stage == Stage::send && !error.source_byte_offset, "invalid extension group");
    };
    check(channel_frame(2, false, 4096, true, 0x0200, {}, {no_updates}), last);
    check(channel_frame(2, false, 4096, true, 0x0200, {}, {.later_dynrng = later_word, .last_dependent = false}), last);
    check(middle, channel_frame(1, false, 8192, true, 0x4000, {},
                                {.later_dynrng = no_updates, .substream_id = 1, .last_dependent = false}));
    auto crc = last;
    crc.back() ^= 1;
    check(middle, crc);
    const auto dual = channel_frame(0, false, 4096, true, 0x0200, {}, {.later_dynrng = no_updates, .last_dependent = false});
    const auto error = reject(access_unit(joined(joined(base, dual), last), 3), Status::unsupported_substream);
    require(error.detail == static_cast<int>(Issue::dual_mono_with_multiple_dependents) &&
            error.source_byte_offset == base.size(), "dual-mono extension diagnostic");
}

void dependent_transaction() {
    const auto base = channel_frame(7, true, 2048);
    auto dependent = channel_frame(2, false, 8192, true, 0x0200);
    dependent.back() ^= 1;
    reject(access_unit(joined(base, dependent), 1), Status::corrupt_audio);

    auto with_skip = eac3_fixture::mono_frame(1, true, false, true);
    const auto& field = with_skip.skips.front();
    eac3_fixture::write(with_skip.bytes, field.offset, field.count, 0x5838); // EMDF syncword without a length.
    eac3_fixture::update_crc(with_skip.bytes);
    const auto error = reject(access_unit(joined(base, with_skip.bytes), 1), Status::corrupt_emdf);
    require(error.stage == Stage::metadata && error.source_byte_offset == base.size(),
            "dependent metadata failure rejects the entire group");
}

} // namespace

int main() {
    try {
        default_maps();
        custom_locations();
        multichannel_permutations();
        channel_counts();
        parsed_headers();
        programme_gain();
        block_gain_overlap();
        two_bin_pcm(false);
        two_bin_pcm(true);
        native_stereo_history();
        extended_programme_history();
        coupling_dither();
        snr_strategies();
        independent_noise_history();
        multiple_source_history();
        source_noise_isolation();
        maximum_group();
        lfe_transform_window();
        coupled_ac3_extension();
        configured_flush();
        multiple_dependent_failures();
        dependent_transaction();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
