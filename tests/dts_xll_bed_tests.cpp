// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/xll_bed.hpp"
#include "fixtures/dts_audio.hpp"
#include "fixtures/dts_mode1.hpp"
#include "fixtures/dts_xll_standalone.hpp"

#include <ooa/dts_access_unit.hpp>
#include <ooa/dts_decoder.hpp>

#include <cmath>
#include <initializer_list>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using enum SpeakerRole;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct Plane {
    SpeakerRole role;
    unsigned coded;
};

// Match each playback role to its independently coded ramp, including
// the boundary between the two 256-sample segments.
void verify(const DtsPcmResult& frame, std::initializer_list<Plane> planes, unsigned bits,
            bool reverse = false) {
    CHECK(frame && !frame.compatibility_fallback && !frame.standard_heights);
    CHECK(frame.objects.empty() && frame.hd_fold == DtsHdFold::none);
    CHECK(frame.sample_rate == 48000 && frame.frames == 512);
    CHECK(frame.channels == planes.size() && frame.speakers.size() == planes.size());
    CHECK(frame.pcm.size() == 512 * planes.size());
    unsigned dest = 0;
    for (auto [role, coded] : planes) {
        CHECK(frame.speakers[dest] == role);
        for (unsigned i = 0; i < 512; ++i) {
            const unsigned t = reverse ? 511 - i : i;
            const auto magnitude = static_cast<int>((coded + 1) * 1301 + t);
            const int expected = t % 2 ? -magnitude : magnitude;
            CHECK(static_cast<double>(frame.pcm[i * frame.channels + dest]) * (1u << (bits - 1)) == expected);
        }
        ++dest;
    }
}

void single_sets() {
    for (unsigned bits = 16; bits <= 24; ++bits) {
        const auto check = [&](std::initializer_list<Plane> planes) {
            const auto au = exss(static_cast<unsigned>(planes.size()), bits);
            const auto decoded = dts::XllBedDecoder{}.decode(au);
            verify(decoded, planes, bits);
#ifdef OOA_TEST_DTS
            const auto reference = DtsDecoder(DtsPresentation::compatibility_bed).decode(au);
            CHECK(reference && reference.speakers == decoded.speakers && reference.pcm == decoded.pcm);
#endif
        };
        check({{centre, 0}});
        check({{front_left, 0}, {front_right, 1}});
        check({{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 5},
               {surround_left, 3}, {surround_right, 4}});
        check({{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3},
               {side_left, 6}, {side_right, 7}, {rear_left, 4}, {rear_right, 5}});
    }
}

// §8.5.2.2. Only L has an adaptive predictor. Common parameters give
// R the same first partition. Distinct parameters leave R unsplit.
void reused_partitions() {
    for (bool common : {false, true}) {
        Bits header, navi;
        header.put(10, 11); header.put(4, 1); header.put(2, 3);
        header.put(5, 15); header.put(5, 15); header.put(4, 12); header.put(4, 0);
        header.put(4, 0xb); header.put(11, 6); // Direct stereo, 16-bit, 48 kHz.
        header.put(1, 0); header.put(8, 0x10); header.put(2, 0);
        header.put(8, 2); // L reflection coefficient +3070 in Q16.
        header.data.resize(10);
        header.crc();

        Bytes payload;
        std::vector<float> expected(512 * 2);
        int previous = 0;
        for (unsigned block = 0; block < 4; ++block) {
            Bits segment;
            if (block) segment.put(1, block % 2); // Reuse, refresh, reuse.
            if (!block) {
                segment.put(1, common);
                segment.put(common ? 1 : 2, 0); // Linear.
                segment.put(4, 11); segment.put(4, 6);
                if (!common) { segment.put(4, 0); segment.put(4, 6); }
            } else if (block == 2) {
                segment.put(2, 2); segment.put(4, 3); // Common, four bits throughout.
            }
            for (unsigned ch = 0; ch < 2; ++ch) {
                for (unsigned i = 0; i < 128; ++i) {
                    const bool first = block < 2 && i == 0 && (!ch || common);
                    const unsigned width = first ? 12 : block < 2 ? 7 : 4;
                    const int magnitude = first ? 730 : block < 2 ? 19 : 4;
                    segment.put(width, 2 * magnitude - ch);
                    // Prediction continues through both parameter changes.
                    if (!ch) previous = magnitude - ((3070 * previous + 32768) >> 16);
                    expected[(block * 128 + i) * 2 + ch] = (ch ? -magnitude : previous) * 0x1p-15f;
                }
            }
            navi.put(16, static_cast<unsigned>(segment.data.size() - 1));
            payload.insert(payload.end(), segment.data.begin(), segment.data.end());
        }
        navi.crc();
        auto& body = header.data;
        body.insert(body.end(), navi.data.begin(), navi.data.end());
        body.insert(body.end(), payload.begin(), payload.end());
        const auto au = wrap_xll(xll_frame(body, 1, false, 7, 0, 11, 2), 2, 16);
        const auto decoded = dts::XllBedDecoder{}.decode(au);
        CHECK(decoded && decoded.pcm == expected);
#ifdef OOA_TEST_DTS
        CHECK(DtsDecoder{}.decode(au).pcm == expected);
#endif
    }
}

void direct_sets() {
    for (unsigned bits : {16u, 24u}) {
        Bytes body;
        append_sets(body, {{6, 0, 0x627}, {2, 6, 0x180}}, bits);
        const auto payload = xll_frame(body, 2);
        const auto au = wrap_xll(payload, 8, bits);
        const auto bed = dts::XllBedDecoder{}.decode(au);
        verify(bed, {{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3},
                     {side_left, 4}, {side_right, 5}, {rear_left, 6}, {rear_right, 7}}, bits);
#ifdef OOA_TEST_DTS
        CHECK(DtsDecoder{}.decode(au).pcm == bed.pcm);
#endif
        CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(payload, 8, bits, false, true, 1024)));
        CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(payload, 6, bits)));
        if (bits == 24) CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(payload, 8, 16)));
    }
    for (unsigned mask : {0x003u, 0x020u, 0x180u}) {
        Bytes body;
        // 2 channels in ExSS. Reject a partial pair, a missing signal
        // and the correct count assigned to the wrong speaker group.
        append_sets(body, {{2, 0, mask}}, 24);
        CHECK(!dts::XllBedDecoder{}.decode(wrap_xll(xll_frame(body, 1), 2, 24)));
    }
}

void extended_speaker_assignments() {
    // Table 6-22 places Ch between Lh and Rh. The output groups each
    // pair together. Use distinct ramps to catch any change of source.
    const auto packet = [](unsigned mask, std::optional<unsigned> groups, unsigned width) {
        Bytes body;
        append_sets(body, {{8, 0, mask}}, 24, false, {}, sample, 12, 256, width);
        return wrap_xll(xll_frame(body, 1, false, 8, 0, width), 8, 24, false, true, 512, true, groups);
    };
    const auto high = packet(0x1c8e001, 0xc1a1, 25);
    const auto decoded = dts::XllBedDecoder{}.decode(high);
    verify(decoded, {{centre, 0}, {top_front_left, 1}, {top_front_right, 3}, {top_front_centre, 2},
                     {top_centre, 4}, {top_rear_left, 6}, {top_rear_right, 7}, {top_rear_centre, 5}}, 24);
#ifdef OOA_TEST_DTS
    const auto compatibility = DtsDecoder{}.decode(high);
    CHECK(compatibility && compatibility.speakers == decoded.speakers && compatibility.pcm == decoded.pcm);
#endif
    const auto pairs = packet(0x371820, 0x3608, 32);
    verify(dts::XllBedDecoder{}.decode(pairs),
           {{lfe, 0}, {front_left_of_centre, 1}, {front_right_of_centre, 2}, {lfe2, 3},
            {wide_left, 4}, {wide_right, 5}, {top_middle_left, 6}, {top_middle_right, 7}}, 24);
    // Without a rear pair, map the side pair from the channel mask.
    const auto omitted = packet(0x4667, std::nullopt, 15);
    const auto conflict = packet(0x4667, 0x9f, 15);
    verify(dts::XllBedDecoder{}.decode(omitted),
           {{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3}, {back_centre, 4},
            {side_left, 5}, {side_right, 6}, {top_front_centre, 7}}, 24);
    CHECK(!dts::XllBedDecoder{}.decode(conflict));
#ifdef OOA_TEST_DTS
    verify(DtsDecoder{}.decode(omitted),
           {{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3}, {side_left, 5},
            {side_right, 6}, {back_centre, 4}, {top_front_centre, 7}}, 24);
    CHECK(!DtsDecoder{}.decode(conflict));
#endif
    // Equal counts cannot substitute another singleton or half a pair.
    for (auto au : {packet(0x1c8e001, 0x91a1, 25), packet(0x371820, 0x6608, 32),
                    packet(0x1c8c003, 0xc1a1, 25)}) {
        const auto rejected = dts::XllBedDecoder{}.decode(au);
        CHECK(!rejected && rejected.pcm.empty() && rejected.speakers.empty());
    }
}

void mixed_precision() {
    Bytes body;
    append_sets(body, {{6, 0, 0x627, false, 20}, {2, 6, 0x180, false, 16}}, 24);
    const auto bed = dts::XllBedDecoder{}.decode(wrap_xll(xll_frame(body, 2), 8, 20));
    CHECK(bed && bed.channels == 8 && bed.frames == 512);
    // The side and rear signals occupy the same storage width but have
    // different zero-dB references, even at the first sample of segment 2.
    for (unsigned i = 0; i < bed.frames; ++i) {
        CHECK(bed.pcm[8 * i + 4] == sample(4, i) * 0x1p-19);
        CHECK(bed.pcm[8 * i + 6] == sample(6, i) * 0x1p-15);
    }
}

void mixed_contributions() {
    // C to L at equal power, C to R at inverted unity. Compute in
    // normalized amplitude so the expected result is independent of
    // integer shifting, including exact positive and negative ties.
    constexpr unsigned mix[]{497, 473, 0, 0, 0, 497, 241, 0, 0, 0};
    for (unsigned target = 16; target <= 24; ++target) {
        for (unsigned source = 16; source <= 24; ++source) {
            const auto wave = [](unsigned c, unsigned i) {
                if (c != 2) return sample(c, i);
                const int v = 128 + static_cast<int>(i / 2);
                return i % 2 ? -v : v;
            };
            Bytes body;
            append_sets(body, {{2, 0, 6, false, target},
                               {4, 2, 0x39, false, source, mix, true, source == 16 ? 16u : 24u}},
                        24, false, {}, wave);
            const auto bed = dts::XllBedDecoder{}.decode(wrap_xll(xll_frame(body, 2), 6, 24));
            CHECK(bed && bed.channels == 6 && bed.frames == 512);
            for (unsigned i = 0; i < bed.frames; ++i) {
                const double c = double(wave(2, i)) / (1u << (source - 1));
                CHECK(bed.pcm[6 * i + 2] == c);
                for (unsigned side = 0; side < 2; ++side) {
                    const double level = c * (side ? -1.0 : 23170.0 / 32768);
                    const auto scale = 1u << (target - 1);
                    CHECK(bed.pcm[6 * i + side] * scale == wave(side, i) - std::floor(level * scale + 0.5));
                }
            }
        }
    }
}

void split_primary() {
    const auto packet = [](std::initializer_list<Set> sets) {
        Bytes body;
        append_sets(body, sets, 24);
        return wrap_xll(xll_frame(body, static_cast<unsigned>(sets.size())), 8, 24);
    };
    // Four primary sets (LR, C, LFE, side) plus two rear feeds. Each
    // rear reaches one side through a distinct row of the primary group.
    const Set pair{2, 0, 6};
    const Set centre_set{.channels = 1, .first_channel = 2, .mask = 1, .primary = true};
    const Set sub{.channels = 1, .first_channel = 3, .mask = 0x20, .precision = 20, .primary = true};
    const Set sides{.channels = 2, .first_channel = 4, .mask = 0x600, .primary = true};
    const unsigned left[]{497, 0, 497, 0, 497, 0, 497, 0, 497, 497, 497, 0};
    const unsigned right[]{497, 0, 497, 0, 497, 0, 497, 0, 497, 0, 497, 241};
    const Set rl{.channels = 1, .first_channel = 6, .mask = 0x80, .matrix = left, .storage = 16, .parallel = true};
    const Set rr{.channels = 1, .first_channel = 7, .mask = 0x100, .matrix = right, .storage = 16, .parallel = true};
    const auto au = packet({pair, centre_set, sub, sides, rl, rr});
    const auto bed = dts::XllBedDecoder{}.decode(au);
    CHECK(bed && bed.channels == 8 && bed.frames == 512);
    // A six-input Lo/Ro matrix may precede the last primary set. With
    // an incorrect two-input count, codes 259 and 0 look like an enabled
    // Ls/Rs mask (0x018) in the first header.
    const unsigned reduction[]{497, 0, 0, 497, 259, 0, 497, 473, 0, 0, 0, 473};
    const auto reduce = [](Set set, std::span<const unsigned> matrix) {
        set.matrix = matrix;
        set.embedded = false;
        return set;
    };
    for (unsigned i = 0; i < 4; ++i) {
        Set group[]{pair, centre_set, sub, sides};
        group[i] = reduce(group[i], reduction);
        const auto data = packet({group[0], group[1], group[2], group[3], rl, rr});
        const auto unit = inspect_dts_access_unit(data, true);
        CHECK(unit.status == DtsProbeStatus::frame_ready && unit.hd.assets[0].xll.direct_speaker_mask == 0x7a7);
        const auto full = dts::XllBedDecoder{}.decode(data);
        CHECK(full && full.speakers == bed.speakers && full.pcm == bed.pcm);
        // The primary matrix excludes two rear feeds. Dropping them
        // after the normal eight-channel unfold would lose their signal.
        dts::XllBedDecoder stereo({}, dts::XllBedDecoder::Output::loro);
        const auto reduced = stereo.decode(data);
        CHECK(!reduced && reduced.failure == DtsDecodeFailure::unsupported && reduced.pcm.empty());
    }
    for (unsigned i = 0; i < bed.frames; ++i) {
        for (unsigned c = 0; c < 8; ++c) {
            int expected = sample(c, i) * (c >= 6 ? 256 : c == 3 ? 16 : 1);
            if (c == 4) expected -= sample(6, i) * 256;
            if (c == 5) expected += sample(7, i) * 256;
            CHECK(bed.pcm[8 * i + c] * 0x1p23 == expected);
        }
    }

    const auto unsupported = [&](std::initializer_list<Set> sets) {
        const auto result = dts::XllBedDecoder{}.decode(packet(sets));
        CHECK(!result && result.failure == DtsDecodeFailure::unsupported && result.pcm.empty());
    };
    // A fifth primary or a third supplementary set exceeds this profile.
    unsupported({pair, centre_set, sub, sides, {.channels = 2, .first_channel = 6, .mask = 0x180, .primary = true}});
    unsupported({pair, {2, 2, 0x21}, {2, 4, 0x600}, {2, 6, 0x180}});
    unsupported({pair, {1, 2, 1}, sub, sides, rl, rr});
    unsupported({pair, centre_set, sub, sides, {.channels = 1, .first_channel = 6, .mask = 0x80, .matrix = left}, rr});
    const unsigned stereo[]{497, 0, 0, 497};
    unsupported({{.channels = 2, .first_channel = 0, .mask = 6, .matrix = stereo}, centre_set, sub, sides, rl, rr});
    unsupported({reduce(pair, reduction), centre_set, reduce(sub, reduction), sides, rl, rr});
}

void primary_matrix() {
    // A Lo/Ro matrix at the end of a split primary group covers all
    // three channels. Its last two coefficients look like a valid
    // surround mask if parsed as a two-channel matrix.
    unsigned stereo[]{497, 0, 0, 497, 259, 0};
    const auto packet = [&](unsigned type = 1) {
        Bytes body;
        append_sets(body, {{1, 0, 1, false, 20},
                           {.channels = 2, .first_channel = 1, .mask = 6, .matrix = stereo,
                            .embedded = false, .primary = true, .downmix_type = type}}, 24);
        return wrap_xll(xll_frame(body, 2), 3, 24, false, true, 512, true, 3);
    };
    const auto au = packet();
    const auto unit = inspect_dts_access_unit(au, true);
    CHECK(unit.status == DtsProbeStatus::frame_ready && unit.hd.assets[0].xll.direct_speaker_mask == 7);
    const auto bed = dts::XllBedDecoder{}.decode(au);
    CHECK(bed && bed.channels == 3 && bed.frames == 512);
    dts::XllBedDecoder reader({}, dts::XllBedDecoder::Output::loro);
    const auto mix = reader.decode(au);
    CHECK(mix && mix.channels == 2 && mix.frames == 512);
    for (unsigned i = 0; i < bed.frames; ++i) {
        CHECK(bed.pcm[3 * i] == sample(1, i) * 0x1p-23);
        CHECK(bed.pcm[3 * i + 1] == sample(2, i) * 0x1p-23);
        CHECK(bed.pcm[3 * i + 2] == sample(0, i) * 0x1p-19);
        // The first column is the 20-bit C. Right adds L at -59 dB.
        CHECK(mix.pcm[2 * i] == bed.pcm[3 * i + 2]);
        const auto right = 16 * sample(0, i) + ((37 * sample(1, i) + 16384) >> 15);
        CHECK(mix.pcm[2 * i + 1] * 0x1p23 == right);
    }
    const auto ltrt = packet(2); // Same dimensions, different presentation.
    CHECK(dts::XllBedDecoder{}.decode(ltrt).pcm == bed.pcm);
    const auto rejected = reader.decode(ltrt);
    CHECK(!rejected && rejected.failure == DtsDecodeFailure::unsupported && rejected.pcm.empty());
    reader.reset();
    CHECK(reader.decode(au).pcm == mix.pcm);
    stereo[5] = 511;
    const auto bad = packet();
    CHECK(!inspect_dts_access_unit(bad, true).hd.assets[0].xll.direct_speaker_mask);
    CHECK(!dts::XllBedDecoder{}.decode(bad));
}

void d4_bed() {
    // The first set carries the sides. The second carries just the rears.
    const std::initializer_list<Plane> planes{
        {front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 3},
        {side_left, 4}, {side_right, 5}, {rear_left, 6}, {rear_right, 7}};
    const auto first = mode1::packet(mode1::tail(5, 0, 58, mode1::Mapping::mixed));
    const auto backwards = [](unsigned c, unsigned i) { return sample(c, 511 - i); };
    const auto next = mode1::packet(mode1::tail(5, 1, 58, mode1::Mapping::mixed), false, backwards, false, false);
    dts::XllBedDecoder reader;
    const auto a = reader.decode(first);
    const auto b = reader.decode(next);
    verify(a, planes, 24);
    verify(b, planes, 24, true);
#ifdef OOA_TEST_DTS
    DtsDecoder reference(DtsPresentation::compatibility_bed);
    CHECK(reference.decode(first).pcm == a.pcm);
    CHECK(reference.decode(next).pcm == b.pcm);
#endif
    reader.reset();
    const auto missing = reader.decode(next);
    CHECK(!missing && missing.pcm.empty() && missing.speakers.empty());
    reader.reset();
    CHECK(reader.decode(first).pcm == a.pcm);
}

void hierarchical_mix() {
    const auto decode = [](std::initializer_list<Set> sets, unsigned channels) {
        Bytes body;
        append_sets(body, sets, 24);
        const auto packet = wrap_xll(xll_frame(body, static_cast<unsigned>(sets.size())), channels, 24);
        return dts::XllBedDecoder{}.decode(packet);
    };
    // A transmitted primary Lo/Ro matrix does not alter the full mix.
    unsigned stereo[]{256, 497, 256, 473, 256, 256, 256, 256, 497, 256, 473, 256};
    verify(decode({{6, 0, 0x03f, false, 0, stereo}}, 6),
           {{front_left, 1}, {front_right, 2}, {centre, 0}, {lfe, 5},
            {surround_left, 3}, {surround_right, 4}}, 24);
    stereo[0] = 511;
    CHECK(!decode({{6, 0, 0x03f, false, 0, stereo}}, 6));

    // Original order: L R | C LFE Lss Rss | Lsr Rsr. The first matrix
    // is evaluated before the second one removes the folded rear feeds.
    const auto layers = [&](unsigned scale, unsigned coefficient) {
        const unsigned inner[]{scale, 256, 256, coefficient, 256, scale, 256, 256, 256, coefficient};
        const unsigned outer[]{473, 256, 256, 473, 256, 256, 473, 256, 256,
                               473, 256, 256, 473, 217, 256, 473, 256, 217};
        return decode({{2, 0, 0x006}, {4, 2, 0x621, false, 0, inner}, {2, 6, 0x180, false, 0, outer}}, 8);
    };
    const auto scene = layers(101, 217);
    CHECK(scene && scene.channels == 8);
    const auto contribution = [](int signal, int gain) {
        return static_cast<int>((std::int64_t{signal} * gain + 16384) >> 15);
    };
    for (unsigned i = 0; i < 512; ++i) {
        for (unsigned side = 0; side < 2; ++side) {
            const auto input = sample(4 + side, i);
            CHECK(scene.pcm[8*i + side] * 0x1p23 == sample(side, i) - contribution(input, -231696));
            CHECK(scene.pcm[8*i + 4 + side] * 0x1p23 == input - contribution(sample(6 + side, i), -32767));
        }
    }
    CHECK(!layers(40, 217)); // Below the -40 dB scale floor.
    CHECK(!layers(101, 242)); // Reserved coefficient.

    // At the exact half-step the magnitude rounds up before the sign is applied.
    const unsigned half[]{95, 241, 0, 0, 0, 497, 0, 0, 0, 0};
    const auto pair = decode({{2, 0, 6}, {4, 2, 0x039, false, 0, half}}, 6);
    CHECK(pair);
    for (unsigned i = 0; i < 512; ++i)
        CHECK(pair.pcm[6*i] * 0x1p23 == sample(0, i) - contribution(sample(2, i), -389449));
    const auto direct = decode({{2, 0, 6}, {4, 2, 0x039, false, 0, half, false}}, 6);
    verify(direct, {{front_left, 0}, {front_right, 1}, {centre, 2}, {lfe, 5},
                    {surround_left, 3}, {surround_right, 4}}, 24);
    const auto reduced = decode({{2, 0, 6, false, 20}, {4, 2, 0x039, false, 20, half}}, 6);
    CHECK(reduced);
    for (unsigned i = 0; i < pair.pcm.size(); ++i) CHECK(reduced.pcm[i] == pair.pcm[i] * 16);
    // The same gain applied to a 16-bit source exceeds the 20-bit target.
    const auto overload = decode({{2, 0, 6, false, 20}, {4, 2, 0x039, false, 16, half}}, 6);
    CHECK(!overload && overload.failure == DtsDecodeFailure::corrupt && overload.pcm.empty());
    const unsigned invalid[]{511, 0, 0, 0, 0, 497, 0, 0, 0, 0};
    CHECK(!decode({{2, 0, 6}, {4, 2, 0x039, false, 0, invalid, false}}, 6));
}

void replacement_sets() {
    const auto version = [](unsigned channels, unsigned first, unsigned mask, unsigned group, bool active) {
        return Set{.channels = channels, .first_channel = first, .mask = mask,
                   .primary = true, .replacement = group, .active = active};
    };
    const auto packet = [](std::initializer_list<Set> sets, unsigned channels) {
        Bytes body;
        append_sets(body, sets, 24, true, {24, 4});
        return wrap_xll(xll_frame(body, static_cast<unsigned>(sets.size()), true), channels, 24);
    };
    // Seven wire sets, four active. The same selection must be applied
    // when navigating the high words and replaying NAVI for the low bits.
    const auto surround = packet({{1, 0, 1}, version(2, 1, 6, 1, false), version(2, 6, 6, 1, true),
                                  version(1, 3, 32, 2, true), version(1, 8, 32, 2, false),
                                  version(2, 4, 24, 3, false), version(2, 9, 24, 3, true)}, 6);
    verify(dts::XllBedDecoder{}.decode(surround),
           {{front_left, 6}, {front_right, 7}, {centre, 0}, {lfe, 3},
            {surround_left, 9}, {surround_right, 10}}, 24);

    auto a = version(2, 0, 6, 1, false);
    auto b = version(2, 2, 6, 1, true);
    a.residual = true;
    auto independent = packet({a, b}, 2);
    const auto unit = inspect_dts_access_unit(independent, true);
    const auto& frame = unit.asset().xll;
    CHECK(unit.status == DtsProbeStatus::frame_ready && frame.direct_speaker_mask == 6);
    CHECK(!frame.has_core_residual && frame.inactive_sets == 1);
    // Inactive payload is skipped by declared size, even when its audio
    // parameters cannot decode. Its protected header must remain valid.
    const auto data = frame.navi_offset + frame.navi_bytes;
    independent.at(data) = 0xff;
    verify(dts::XllBedDecoder{}.decode(independent), {{front_left, 2}, {front_right, 3}}, 24);
    independent.at(unit.asset().byte_offset + unit.asset().components[0].header_bytes + 2) ^= 1;
    CHECK(inspect_dts_access_unit(independent, true).status == DtsProbeStatus::error);

    b.active = false;
    const auto missing = packet({a, b}, 2);
    CHECK(!dts::XllBedDecoder{}.decode(missing));
    CHECK(inspect_dts_access_unit(missing, true).asset().xll.has_core_residual);
    a.active = true;
    const auto dependent = packet({a, b}, 2);
    CHECK(inspect_dts_access_unit(dependent, true).asset().xll.has_core_residual);
    CHECK(!dts::XllBedDecoder{}.decode(dependent));
    b.active = true;
    CHECK(inspect_dts_access_unit(packet({a, b}, 2), true).status == DtsProbeStatus::error);
    a.active = false;
    a.mask = 24;
    CHECK(!dts::XllBedDecoder{}.decode(packet({a, b}, 2)));
}

// Replacement versions carrying parallel matrices. Only the selected
// version's coefficients and scale enter the inverse downmix, including
// the gain of the following surround set and any Core reference.
void replacement_matrices() {
    namespace alt = standalone::alternate;
    const auto expect = [](const DtsPcmResult& bed, bool version, unsigned au, std::span<const int> reference = {}) {
        CHECK(bed && bed.channels == 6 && bed.frames == 512 && bed.sample_rate == 48000);
        const std::array roles{front_left, front_right, centre, lfe, surround_left, surround_right};
        constexpr unsigned coded[]{0, 1, 2, 5, 3, 4};
        CHECK(std::ranges::equal(bed.speakers, roles));
        for (unsigned i = 0; i < 512; ++i) {
            const unsigned t = i + 1000 * au;
            for (unsigned c = 0; c < 6; ++c) {
                int expected = alt::original(coded[c], version, t);
                if (c == 0 && !reference.empty()) expected += reference[i];
                CHECK(bed.pcm[6 * i + c] * (c < 3 ? 0x1p23 : 0x1p15) == expected);
            }
        }
    };
    const auto packet = [](bool version, unsigned au) { return wrap_xll(alt::frame(version, au), 6, 24); };

    // A, B, B, A through one reader, then a cold start on B.
    dts::XllBedDecoder reader;
    for (unsigned au = 0; au < 4; ++au) {
        const bool version = au == 1 || au == 2;
        const auto data = packet(version, au);
        const auto unit = inspect_dts_access_unit(data, true);
        CHECK(unit.status == DtsProbeStatus::frame_ready);
        CHECK(unit.asset().xll.direct_speaker_mask == 0x3f && unit.asset().xll.inactive_sets == (version ? 2 : 4));
        expect(reader.decode(data), version, au);
    }
    expect(dts::XllBedDecoder{}.decode(packet(true, 2)), true, 2);

    // NAVI keeps a segment for the inactive version. Its audio is never
    // decoded, so damaging its first segment leaves the output unchanged.
    for (bool version : {false, true}) {
        auto data = packet(version, 5);
        const auto unit = inspect_dts_access_unit(data, true);
        const auto& frame = unit.asset().xll;
        std::size_t offset = frame.navi_offset + frame.navi_bytes;
        for (unsigned wire = 0; wire < (version ? 1u : 2u); ++wire)
            offset += 1u + (unsigned{data.at(frame.navi_offset + 2 * wire)} << 8 | data.at(frame.navi_offset + 2 * wire + 1));
        data.at(offset) ^= 0xff;
        expect(dts::XllBedDecoder{}.decode(data), version, 5);
    }

    // A Core difference on L is scaled by the inverse of the selected
    // version's scale: 2 for the -3 dB version A, 92682/65536 for B.
    for (bool version : {false, true}) {
        // The Core prefix only routes the asset. Its decoded planes are
        // replaced by a synthetic reference.
        auto data = core(192, true, 3);
        const auto exss_part = wrap_xll(alt::frame(version, 6, true), 6, 24, true);
        data.insert(data.end(), exss_part.begin(), exss_part.end());
        auto unit = inspect_dts_access_unit(data, true);
        CHECK(unit.status == DtsProbeStatus::frame_ready && unit.asset().xll.has_core_residual);
        std::vector<dts::CorePlane> core{{front_left, std::vector<std::int32_t>(512)}};
        std::vector<int> reference(512);
        for (unsigned i = 0; i < 512; ++i) {
            const int input = (i % 3 ? 1 : -1) * static_cast<int>(1000 + 37 * i);
            core[0].samples[i] = input;
            reference[i] = version ? alt::fold(92682, input, 16) : 2 * input;
        }
        dts::XllBedDecoder bed;
        std::span<const std::uint8_t> exss(data);
        exss = exss.subspan(unit.exss_offset);
        CHECK(bed.select(unit, exss).empty());
        expect(bed.decode_selected(unit, exss, core), version, 6, reference);
    }

    const auto custom = [](std::initializer_list<Set> sets, unsigned channels = 6, unsigned groups = 0) {
        Bytes body;
        append_sets(body, sets, 24);
        while ((14 + body.size()) % 4) body.push_back(0);
        return wrap_xll(xll_frame(body, static_cast<unsigned>(sets.size())), channels, 24, false, true, 512, true, groups);
    };
    const auto rejected = [](const Bytes& data) {
        const auto unit = inspect_dts_access_unit(data, true);
        CHECK(unit.status != DtsProbeStatus::frame_ready || !unit.asset().xll.direct_speaker_mask);
        const auto result = dts::XllBedDecoder{}.decode(data);
        CHECK(!result && result.pcm.empty() && result.speakers.empty());
    };
    static constexpr unsigned centre_a[]{473, 473, 473, 473};
    static constexpr unsigned centre_b[]{497, 241, 497, 0};
    static constexpr unsigned surround[]{473, 497, 0, 0, 473, 0, 241, 0};
    const Set front{2, 0, 6};
    const Set rear{.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround, .storage = 16, .parallel = true};
    const auto version = [](std::span<const unsigned> matrix, unsigned first, bool active, bool parallel = true) {
        return Set{.channels = 1, .first_channel = first, .mask = 1, .matrix = matrix,
                   .parallel = parallel, .replacement = 1, .active = active};
    };
    // The custom builder codes plain ramps, so the folds are not undone
    // exactly. The selection itself must still be accepted.
    CHECK(dts::XllBedDecoder{}.decode(custom({front, version(centre_a, 2, true), version(centre_b, 6, false), rear})));
    // The optional primary Lo/Ro matrix covers only L/R. A supplementary
    // version without a fold contributes its own C, even in hierarchical mode.
    static constexpr unsigned stereo[]{497, 0, 0, 497};
    const Set reduced{.channels = 2, .first_channel = 0, .mask = 6, .matrix = stereo, .embedded = false};
    for (bool second : {false, true}) {
        const auto data = custom({reduced, version({}, 2, !second, false), version({}, 6, second, false)}, 3, 3);
        verify(dts::XllBedDecoder{}.decode(data),
               {{front_left, 0}, {front_right, 1}, {centre, second ? 6u : 2u}}, 24);
    }
    // A replacement with no embedded downmix does not select the mode
    // of a separate parallel fold. Both wire orders address the same L/R.
    for (bool second : {false, true}) {
        const auto a = version({}, 2, !second, false), b = version({}, 6, second, false);
        const auto before = dts::XllBedDecoder{}.decode(custom({front, a, b, rear}));
        const auto after = dts::XllBedDecoder{}.decode(custom({front, rear, a, b}));
        CHECK(before && after && before.pcm == after.pcm);
        for (unsigned i = 0; i < 512; ++i) {
            CHECK(before.pcm[6 * i] * 0x1p23 == sample(0, i) - alt::fold(46341, sample(3, i), 7));
            CHECK(before.pcm[6 * i + 1] * 0x1p23 == sample(1, i) - alt::fold(-46341, sample(4, i), 7));
            CHECK(before.pcm[6 * i + 2] * 0x1p23 == sample(second ? 6 : 2, i));
        }
    }
    // Two independent versions, then the same versions between L and R.
    // Only L/R participate in the hierarchy. The centre stays on its 20-bit grid.
    for (unsigned au = 0; au < 4; ++au) {
        const auto data = alt::hierarchy(au);
        const auto unit = inspect_dts_access_unit(data, true);
        CHECK(unit.status == DtsProbeStatus::frame_ready && unit.asset().xll.direct_speaker_mask == 0x3f);
        expect(reader.decode(data), au == 1 || au == 2, au);
    }
    // Both versions can occupy the matrix. Only selected C receives
    // the LFE contribution, even after skipping an earlier C column.
    // A primary reduction leaves the six-channel PCM unchanged.
    for (unsigned au = 0; au < 4; ++au) {
        const bool second = au == 1 || au == 2;
        using enum alt::MatrixCase;
        for (const auto mode : {parallel, loro, physical_hierarchy, physical_parallel,
                                physical_loro, selected_loro, occupied_mask}) {
            const auto data = alt::primary(au, mode);
            const auto unit = inspect_dts_access_unit(data, true);
            CHECK(unit.status == DtsProbeStatus::frame_ready && unit.asset().xll.direct_speaker_mask == 0x3f);
            CHECK(unit.asset().xll.inactive_sets == (second ? 2 : 4));
            expect(reader.decode(data), second, au);
        }
    }
    // Conflicting or missing selections and a version with another position.
    rejected(custom({front, version(centre_a, 2, true), version(centre_b, 6, true), rear}));
    rejected(custom({front, version(centre_a, 2, false), version(centre_b, 6, false), rear}));
    auto moved = version(centre_b, 6, false);
    moved.mask = 0x20;
    rejected(custom({front, version(centre_a, 2, true), moved, rear}));
    // A reserved magnitude or a short matrix in the unselected version.
    // With three codes, its enable bit and mask are read from the wrong place.
    static constexpr unsigned reserved[]{497, 241, 497, 255};
    rejected(custom({front, version(centre_a, 2, true), version(reserved, 6, false), rear}));
    static constexpr unsigned short_matrix[]{497, 241, 497};
    rejected(custom({front, version(centre_a, 2, true), version(short_matrix, 6, false), rear}));
    // A CRC-valid, correctly mapped version cannot store a 20-bit signal
    // in 16 bits. Reject the subheader even when this version is inactive.
    auto invalid = version(centre_b, 6, false);
    invalid.precision = 20;
    invalid.storage = 16;
    const auto malformed = custom({front, version(centre_a, 2, true), invalid, rear});
    const auto probe = inspect_dts_access_unit(malformed, true);
    CHECK(probe.status == DtsProbeStatus::frame_ready && probe.asset().xll.direct_speaker_mask == 0x3f);
    const auto result = dts::XllBedDecoder{}.decode(malformed);
    CHECK(!result && result.failure == DtsDecodeFailure::unsupported && result.pcm.empty());
    // Hierarchical rows also cover earlier supplementary channels, so the
    // surround row count would depend on which version is counted.
    static constexpr unsigned rows[]{473, 497, 0, 0, 473, 0, 241, 0, 473, 0, 0, 0};
    const Set nested{.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = rows, .storage = 16};
    rejected(custom({front, version(centre_a, 2, false, false), version(centre_b, 6, true, false), nested}));
    // The three-column form has a valid mask at the shorter width.
    // With both versions outside the hierarchy, the extra C column is invalid.
    rejected(custom({front, version({}, 2, false, false), version({}, 6, true, false), nested}));
    rejected(custom({front, version({}, 2, false), version({}, 6, true), nested}));
    // A complete L, R, inactive A, selected B matrix. The +unity
    // fourth scale starts with 1 and five mask bits, excluding a
    // shorter three-channel direct map. It must stay unambiguous.
    auto physical = nested;
    unsigned slots[]{497, 497, 0, 0, 497, 0, 241, 0, 497, 0, 0, 0, 497, 0, 0, 473};
    physical.matrix = slots;
    const auto with_slots = [&] {
        return custom({front, version({}, 2, false, false), version({}, 6, true, false), physical});
    };
    const auto neutral = reader.decode(with_slots());
    CHECK(neutral);
    slots[12] = 297; // +41 and zero prefix: three set bits in the alternate mask.
    rejected(with_slots());
    slots[12] = 241; // A polar interpretation also remains possible.
    rejected(with_slots());
    slots[12] = 497;
    // Inactive versions have no output plane. Their codes still
    // have to be in range, including the lower limit for scales.
    slots[8] = 241;
    slots[11] = 473;
    CHECK(reader.decode(with_slots()).pcm == neutral.pcm);
    slots[8] = 296; // Magnitude code 40.
    rejected(with_slots());
    slots[8] = 497;
    slots[11] = 242;
    rejected(with_slots());
    // A participating active C and an inactive version outside the
    // hierarchy give three targets by either physical or active count.
    static constexpr unsigned routes[]{497, 497, 0, 0, 497, 0, 241, 0, 497, 0, 0, 497};
    auto matrix = nested;
    matrix.matrix = routes;
    for (bool second : {false, true}) {
        const auto a = version({}, 2, !second, second), b = version({}, 6, second, !second);
        const auto bed = reader.decode(custom({front, a, b, matrix}));
        CHECK(bed && bed.channels == 6);
        for (unsigned i = 0; i < bed.frames; ++i) {
            CHECK(bed.pcm[6*i] * 0x1p23 == sample(0, i) - 256 * sample(3, i));
            CHECK(bed.pcm[6*i + 1] * 0x1p23 == sample(1, i) + 256 * sample(4, i));
            CHECK(bed.pcm[6*i + 2] * 0x1p23 == sample(second ? 6 : 2, i) - 256 * sample(5, i));
        }
    }
    // Versions of a primary set change the number of parallel targets.
    const auto pair = [](unsigned first, bool active) {
        return Set{.channels = 2, .first_channel = first, .mask = 6, .primary = true, .replacement = 1, .active = active};
    };
    const Set fold{.channels = 1, .first_channel = 2, .mask = 1, .matrix = centre_a, .parallel = true};
    const auto primary_versions = custom({pair(0, true), pair(7, false), fold}, 3, 3);
    rejected(primary_versions);
    // Skip two primary inputs at once. Both shorter boundaries must
    // be impossible. The last scale can masquerade as a one-bit mask
    // even though the first candidate cannot.
    unsigned pair_slots[]{497, 0, 497, 256, 497, 497, 497, 0};
    auto pair_fold = fold;
    pair_fold.matrix = pair_slots;
    const auto with_pair = [&] { return custom({pair(7, false), pair(0, true), pair_fold}, 3, 3); };
    auto restored = reader.decode(with_pair());
    CHECK(restored && restored.channels == 3 && restored.frames == 512);
    for (unsigned i = 0; i < restored.frames; ++i) {
        CHECK(restored.pcm[3 * i] * 0x1p23 == sample(0, i) - sample(2, i));
        CHECK(restored.pcm[3 * i + 1] * 0x1p23 == sample(1, i));
        CHECK(restored.pcm[3 * i + 2] * 0x1p23 == sample(2, i));
    }
    pair_slots[6] = 320; // +64 then zero: one set bit at the intermediate boundary.
    rejected(with_pair());
    // The three-target reading claims Lss (0x200). A later independent
    // pair occupies Lss/Rss, so the C fold must have four target slots.
    const Set sides{.channels = 2, .first_channel = 3, .mask = 0x600};
    for (bool parallel : {true, false}) {
        auto row = pair_fold;
        row.parallel = parallel;
        const auto bed = dts::XllBedDecoder{}.decode(custom({pair(7, false), pair(0, true), row, sides}, 5, 0x803));
        CHECK(bed && bed.frames == 512 && bed.channels == 5);
        for (unsigned i = 0; i < bed.frames; ++i) {
            CHECK(bed.pcm[5 * i] * 0x1p23 == sample(0, i) - sample(2, i));
            for (unsigned ch = 1; ch < 5; ++ch) CHECK(bed.pcm[5 * i + ch] * 0x1p23 == sample(ch, i));
        }
    }
    pair_slots[6] = 497;
    pair_fold.replacement = 2;
    pair_fold.active = true;
    rejected(with_pair()); // Compatibility folds retain selected targets only.
    // The inactive C before the selected primary cannot terminate the
    // primary group. A two-input Lo/Ro matrix for L R C is too short.
    auto skipped = version({}, 2, false), chosen = version({}, 6, true);
    chosen.primary = true;
    rejected(custom({reduced, skipped, chosen}, 3, 3));
    // An inactive compatibility matrix addressing just L R also lacks
    // the selected primary C that follows it.
    rejected(custom({front, version(centre_a, 2, false), chosen}, 3, 3));
    // With both C versions marked primary, a matrix matching just the
    // three selected inputs leaves the physical input count ambiguous.
    static constexpr unsigned trio[]{497, 0, 473, 0, 497, 217};
    chosen.matrix = trio;
    chosen.embedded = false;
    skipped.primary = true;
    rejected(custom({front, skipped, chosen}, 3, 3));
    // Lo/Ro stores all inputs of each output consecutively. Skipping
    // the last C must leave the cursor at the start of the next row.
    unsigned stereo_ab[]{497, 0, 473, 0, 0, 497, 473, 256};
    auto fixed = reduced;
    fixed.matrix = stereo_ab;
    chosen.matrix = {};
    const auto with_stereo = [&] { return custom({fixed, chosen, skipped}, 3, 3); };
    dts::XllBedDecoder stereo_reader({}, dts::XllBedDecoder::Output::loro);
    const auto reference = stereo_reader.decode(with_stereo());
    CHECK(reference && reference.channels == 2);
    stereo_ab[3] = 473;
    stereo_ab[7] = 217;
    CHECK(stereo_reader.decode(with_stereo()).pcm == reference.pcm);
    stereo_ab[3] = 498;
    rejected(with_stereo());
    stereo_ab[3] = 0;
    stereo_ab[7] = 242;
    rejected(with_stereo());
    stereo_ab[7] = 0;
    stereo_ab[6] = 259; // Two set bits at the shorter mask boundary.
    rejected(with_stereo());
    // The selected C can carry the whole matrix, but neither a
    // second copy nor a matrix solely on inactive C is authoritative.
    stereo_ab[6] = 473;
    chosen.matrix = stereo_ab;
    CHECK(dts::XllBedDecoder{}.decode(custom({front, chosen, skipped}, 3, 3)));
    rejected(custom({fixed, chosen, skipped}, 3, 3));
    chosen.matrix = {};
    skipped.matrix = stereo_ab;
    rejected(custom({front, chosen, skipped}, 3, 3));
    skipped.matrix = {};
    // A precedes B but is inactive. The shorter interpretation
    // claims C (mask 1), which A did not occupy. Keep rejecting it.
    unsigned ambiguous[]{497, 0, 0, 473, 0, 497, 256, 64};
    chosen.matrix = ambiguous;
    rejected(custom({front, skipped, chosen}, 3, 3));
    // Changing that mask to R (4) rules it out against the active
    // pair. The full-width map still has to be disjoint as well.
    ambiguous[7] = 256;
    CHECK(dts::XllBedDecoder{}.decode(custom({front, skipped, chosen}, 3, 3)));
    chosen.mask = skipped.mask = 4;
    rejected(custom({front, skipped, chosen}, 3, 3));
    // Without the matrix, the same primary versions remain direct.
    const Set plain{.channels = 1, .first_channel = 2, .mask = 1};
    CHECK(dts::XllBedDecoder{}.decode(custom({pair(0, true), pair(7, false), plain}, 3, 3)));

    // A mono reduction over nine inputs. At the seven-input boundary,
    // code 217 leaves exactly 75 coordinate bits and 19 prediction bits.
    // With a positive sign the alternative has too many speaker bits.
    unsigned mono[]{497, 497, 497, 0, 0, 0, 0, 217, 497};
    const auto seven = [&] {
        return custom({{.channels = 3, .first_channel = 0, .mask = 0x26, .matrix = mono,
                        .embedded = false, .downmix_type = 0},
                       {.channels = 2, .first_channel = 3, .mask = 0x18, .primary = true, .replacement = 1, .active = true},
                       {.channels = 2, .first_channel = 5, .mask = 0x18, .primary = true, .replacement = 1},
                       {.channels = 2, .first_channel = 7, .mask = 0x41, .primary = true}}, 7, 0x1f);
    };
    rejected(seven());
    mono[7] = 473;
    verify(dts::XllBedDecoder{}.decode(seven()), {{front_left, 0}, {front_right, 1}, {centre, 7},
           {lfe, 2}, {surround_left, 3}, {surround_right, 4}, {back_centre, 8}}, 24);

    // A six-input reading sees a polar flag at code 217, with only
    // 95 bits left for five 25-bit positions before the subheader CRC.
    constexpr unsigned wide[]{497, 0, 0, 0, 0, 473, 217, 0, 497, 0, 0, 0, 217, 473};
    const Set five{.channels = 5, .first_channel = 0, .mask = 0x3e, .matrix = wide, .embedded = false};
    for (bool second : {false, true}) {
        auto a = version({}, 5, !second), b = version({}, 6, second);
        a.primary = b.primary = true;
        const auto reduced = stereo_reader.decode(custom({five, a, b}));
        CHECK(reduced && reduced.frames == 512 && reduced.channels == 2);
        for (unsigned i = 0; i < reduced.frames; ++i) {
            const auto c = second ? -sample(6, i) : sample(5, i);
            CHECK(reduced.pcm[2 * i] * 0x1p23 == sample(0, i) + alt::fold(23170, c, 15));
            CHECK(reduced.pcm[2 * i + 1] * 0x1p23 == sample(1, i) + alt::fold(-23170, c, 15));
        }
    }
}

void replacement_bands() {
    namespace alt = standalone::alternate;
    using enum alt::Fold;
    const std::array roles{front_left, front_right, centre, lfe, surround_left, surround_right};
    for (const auto& [rate, clock] : {std::pair{4u, 0u}, std::pair{8u, 1u}, std::pair{14u, 2u}}) {
        dts::XllBedDecoder decoder;
        for (const auto mode : {low, both, version_rows, hierarchical, detached_primary,
                                physical_hierarchy, physical_parallel}) {
            for (bool version : {false, true}) {
                // Exercise both legal orders around the parallel fold.
                const bool rear_first = version && (mode == low || mode == both);
                const unsigned au = version ? 2 : 1;
                const auto body = alt::dual(rate, au, version, mode, rear_first);
                auto packet = pbr::packet({}, body, {.channels = 6, .rate_code = rate, .reference_clock = clock});
                const auto bed = decoder.decode(packet);
                CHECK(bed && bed.frames == 2048 && bed.channels == 6 && bed.sample_rate == dts_hd_sample_rates[rate]);
                CHECK(std::ranges::equal(bed.speakers, roles));
                // The authored full-rate ramp precedes band analysis and
                // any folding. Every synthesized sample must equal it.
                const unsigned source[]{0, 1, version ? 6u : 2u, 5, 3, 4};
                for (unsigned i = 0; i < 2048; ++i) {
                    for (unsigned c = 0; c < 6; ++c) {
                        const int value = static_cast<int>(1301 * (source[c] + 1) + 1000 * au + i);
                        const int signed_value = i & 2 ? -value : value;
                        const auto centre_scale = mode == detached_primary ? 256 : 16;
                        CHECK(bed.pcm[6 * i + c] * (c < 3 ? 0x1p23 : 0x1p15) ==
                              signed_value * (c == 2 ? centre_scale : 1));
                    }
                }
                if (mode != both) continue;
                // The upper-band history is inside the first segment's
                // CRC. Only corruption in the selected version must fail.
                const auto unit = inspect_dts_access_unit(packet, true);
                CHECK(unit.status == DtsProbeStatus::frame_ready);
                const auto& frame = unit.asset().xll;
                const unsigned first_version = rear_first ? 2 : 1;
                CHECK(frame.bands == 2 && frame.inactive_sets == (1u << (first_version + !version)));
                const unsigned upper = frame.segments * frame.channel_sets + first_version;
                std::size_t end = frame.navi_offset + frame.navi_bytes;
                for (unsigned j = 0; j < upper + 2; ++j) {
                    const auto pos = frame.navi_offset + 2 * j;
                    end += 1u + ((unsigned{packet.at(pos)} << 8) | packet.at(pos + 1));
                    if (j < upper) continue;
                    auto damaged = packet;
                    damaged.at(end - 4) ^= 0x20;
                    const auto result = dts::XllBedDecoder{}.decode(damaged);
                    if (j == upper + version)
                        CHECK(!result && result.failure == DtsDecodeFailure::corrupt && result.pcm.empty());
                    else
                        CHECK(result && result.pcm == bed.pcm);
                }
            }
        }
    }
}

void core_residuals() {
    for (bool small : {true, false}) {
        const auto tail = small ? mode1::tail(1, 0, 58, mode1::Mapping::five_one)
                                : mode1::tail(5, 0, 58, mode1::Mapping::mixed);
        dts::XllBedDecoder reader;
        CHECK(reader.decode(mode1::packet(tail, false, sample, small)));
        const auto rejected = reader.decode(mode1::packet(tail, true, sample, small));
        CHECK(!rejected && rejected.failure == DtsDecodeFailure::unsupported);
        CHECK(rejected.pcm.empty() && rejected.speakers.empty() && rejected.objects.empty());
    }
}
} // namespace

int main() {
    single_sets();
    reused_partitions();
    direct_sets();
    extended_speaker_assignments();
    mixed_precision();
    mixed_contributions();
    split_primary();
    primary_matrix();
    d4_bed();
    hierarchical_mix();
    replacement_sets();
    replacement_matrices();
    replacement_bands();
    core_residuals();
}
