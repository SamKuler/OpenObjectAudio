// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xll_buffer.hpp"
#include "fixtures/dts_xll_ma.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreDecoder;
using enum SpeakerRole;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// The common fixture emits independent signals. Clear selected bits in
// nResidualChEncode, numbered from the LSB within each set (TS 102 114 §8.3).
Bytes packet(Bytes prefix, std::initializer_list<Set> sets, unsigned add_core,
             unsigned storage = 24, unsigned bits = 24, unsigned low = 0, unsigned groups = 0) {
    Bytes body;
    append_sets(body, sets, storage, low != 0, {bits, low});
    unsigned offset{}, channels{};
    for (const auto& set : sets) {
        const auto start = body.begin() + offset;
        const unsigned bytes = 1 + (unsigned{start[0]} << 2) + (start[1] >> 6);
        Bits header;
        header.data.assign(start, start + bytes - 2);
        for (unsigned i = 0; i < set.channels; ++i) {
            if (!(add_core & (1u << (channels + i)))) continue;
            const auto bit = 14 + set.channels - 1 - i;
            header.data[bit / 8] &= ~(0x80u >> (bit % 8));
        }
        header.crc();
        std::copy(header.data.begin(), header.data.end(), start);
        channels += set.channels;
        offset += bytes;
    }
    const auto payload = xll_frame(body, static_cast<unsigned>(sets.size()), low != 0);
    const auto exss = wrap_xll(payload, channels, storage, !prefix.empty(), true, 512, true, groups);
    prefix.insert(prefix.end(), exss.begin(), exss.end());
    return prefix;
}

struct Plane {
    SpeakerRole role;
    unsigned coded;
    int core_channel; // Core playback order, or -1 for an independent signal.
};

void verify(const DtsPcmResult& bed, const DtsPcmResult& base, std::initializer_list<Plane> planes,
            unsigned bits = 24, unsigned low = 0) {
    CHECK(bed && bed.profile == DtsPcmProfile::hd_ma && !bed.compatibility_fallback);
    CHECK(base && base.frames == 512 && bed.frames == 512 && bed.sample_rate == 48000);
    CHECK(bed.channels == planes.size() && bed.speakers.size() == planes.size());
    CHECK(bed.pcm.size() == 512 * planes.size());
    const double scale = 1 << (bits - 1);
    const int quantum = 1 << low;
    unsigned dest{};
    for (const auto& [role, coded, source] : planes) {
        CHECK(bed.speakers[dest] == role);
        for (unsigned i = 0; i < bed.frames; ++i) {
            int expected = sample(coded, i);
            if (source >= 0) {
                // Round in the MSB domain. Half steps round toward +infinity.
                const double input = base.pcm.at(i * base.channels + static_cast<unsigned>(source));
                expected += static_cast<int>(std::floor(input * scale / quantum + 0.5)) * quantum;
            }
            CHECK(bed.pcm[i * bed.channels + dest] * scale == expected);
        }
        ++dest;
    }
}

void precision() {
    // The right channel hits both positive and negative half steps.
    const auto prefix = core(192, false, 13);
    const auto base = CoreDecoder{CoreDecoder::Output::core}.decode(prefix);
    struct Format { unsigned storage, bits, low; };
    constexpr Format formats[]{{16, 16, 0}, {24, 20, 0}, {24, 20, 4}, {24, 24, 0}};
    for (const auto [storage, bits, low] : formats) {
        const auto au = packet(prefix, {{2, 0, 6}}, 2, storage, bits, low);
        const auto bed = CoreDecoder{CoreDecoder::Output::xll}.decode(au);
        verify(bed, base, {{front_left, 0, -1}, {front_right, 1, 1}}, bits, low);
    }
}

// L and C both carry differences from Core. C was folded into L at
// unity and R at negative unity. Each contribution fits both precisions.
void mixed_precision() {
    constexpr unsigned fold[]{497, 497, 0, 0, 0, 497, 241, 0, 0, 0};
    const auto prefix = core(192, true, 3);
    CoreDecoder core_reader;
    CHECK(core_reader.decode(prefix));
    const auto base = core_reader.decode(prefix);
    // FFmpeg 9.1 +bitexact, Q23 L and C on the second AU.
    CHECK(base && base.pcm.at(0) * 0x1p23 == 281748 && base.pcm.at(2) * 0x1p23 == 140861);
    struct Format { unsigned front, extra, low, front_storage, extra_storage; };
    constexpr Format formats[]{{24, 16, 0, 24, 16}, {24, 20, 4, 24, 24}, {20, 24, 4, 24, 24},
                               {16, 24, 8, 16, 24}, {18, 20, 2, 19, 21}};
    for (const auto [front, extra, low, front_storage, extra_storage] : formats) {
        const auto signal = [=](unsigned ch, unsigned i) {
            return sample(ch, i) * (ch == 2 && extra > front ? 1 << (extra - front) : 1);
        };
        Bytes body;
        append_sets(body, {{2, 0, 6, true, front, {}, true, front_storage},
                           {4, 2, 0x039, true, extra, fold, true, extra_storage}},
                    24, low != 0, {24, low}, signal);
        const auto au = pbr::packet(prefix, xll_frame(body, 2, low != 0), {.channels = 6});
        CoreDecoder reader{CoreDecoder::Output::xll};
        CHECK(reader.decode(au, true));
        const auto bed = reader.decode(au);
        CHECK(bed && !bed.compatibility_fallback && bed.channels == 6 && bed.frames == 512);
        // Compute in Q23. Only the Core contribution is quantized to the
        // MSB grid of its own set before the two sets are combined.
        const int left_unit = 1 << (24 - front), centre_unit = 1 << (24 - extra);
        for (unsigned i = 0; i < 512; ++i) {
            const auto reference = [&](unsigned ch, int unit) {
                const int step = unit << low;
                return std::floor(base.pcm[6 * i + ch] * 0x1p23 / step + 0.5) * step;
            };
            const auto centre_q23 = sample(2, i) * std::max(left_unit, centre_unit) + reference(2, centre_unit);
            CHECK(bed.pcm[6 * i] * 0x1p23 == sample(0, i) * left_unit + reference(0, left_unit) - centre_q23);
            CHECK(bed.pcm[6 * i + 1] * 0x1p23 == sample(1, i) * left_unit + centre_q23);
            CHECK(bed.pcm[6 * i + 2] * 0x1p23 == centre_q23);
        }
    }
}

// FNV-1a over interleaved Q23 words. FFmpeg 9.1 +bitexact decodes the
// residual directly at 96 and 192 kHz. For each other clock, decode the
// same Core with an embedded X96 ending at band 31, add the resulting
// 64-band left plane to the low-band signal, then decode the independent
// XLL pair at its actual rate. All three clocks give identical samples.
uint64_t fingerprint(const DtsPcmResult& bed) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (float v : bed.pcm) {
        const auto word = static_cast<int32_t>(v * 0x1p23f);
        hash = (hash ^ static_cast<uint32_t>(word)) * UINT64_C(1099511628211);
    }
    return hash;
}

// The second AU uses a doubled Core reference for its left low band.
// A further two-band synthesis doubles the final output clock again.
void double_rate_bed() {
    struct Clock { unsigned hz, core_code, xll_code, reference_clock; };
    constexpr Clock clocks[]{{32000, 3, 3, 0}, {44100, 8, 7, 1}, {48000, 13, 13, 2}};
    const std::vector<SpeakerRole> stereo{front_left, front_right};
    for (const auto [hz, core_code, xll_code, reference_clock] : clocks) {
        for (const bool upper : {false, true}) {
            const unsigned code = xll_code + upper;
            const auto make_au = [&](bool residual) {
                return ma::high_rate_bed(core_code, code, reference_clock, upper, residual);
            };
            const auto verify_bed = [&](const DtsPcmResult& bed) {
                CHECK(bed && bed.profile == DtsPcmProfile::hd_ma && !bed.compatibility_fallback);
                CHECK(bed.sample_rate == hz * (upper ? 4 : 2) && bed.frames == (upper ? 2048u : 1024u));
                CHECK(bed.channels == 2 && bed.speakers == stereo && bed.pcm.size() == 2 * bed.frames);
            };
            // At the split sync word the decoder cannot know whether any
            // channel will require a Core reference. Independent XLL must
            // still work on builds without the D.9 synthesis table.
            const auto split = [&](const Bytes& whole) {
                const auto data = pbr::payload(whole), low = pbr::carrier(whole);
                const auto start = pbr::packet(low, data.first(4), {.channels=2, .delay=1, .rate_code=code,
                                                                   .reference_clock=reference_clock});
                const auto rest = pbr::packet(low, data.subspan(4), {.static_fields=false, .sync=false});
                CoreDecoder delayed{CoreDecoder::Output::xll};
                CHECK(!delayed.decode(start));
                delayed.reset();
                CHECK(delayed.decode(start, true));
                return delayed.decode(rest);
            };
            CoreDecoder reader{CoreDecoder::Output::xll};
            const auto independent = make_au(false);
            const auto bed = reader.decode(independent);
            verify_bed(bed);
            const auto independent_split = split(independent);
            verify_bed(independent_split);
            CHECK(independent_split.pcm == bed.pcm);
            CHECK(fingerprint(bed) == (upper ? UINT64_C(0x0c9ef6e072ef20f7) : UINT64_C(0xd11be0a32c5c0f25)));
            if (!upper)
                for (unsigned i = 0; i < bed.frames; ++i)
                    for (unsigned ch = 0; ch < 2; ++ch)
                        CHECK(bed.pcm[2 * i + ch] * 0x1p23 == sample(ch, i));

            const auto whole = make_au(true);
            const auto next = reader.decode(whole);
            const auto resumed = split(whole);
#ifdef OOA_HAVE_DTS_D9
            verify_bed(next);
            CHECK(fingerprint(next) == (upper ? UINT64_C(0xf31bb4dfa1dbc42a) : UINT64_C(0xe75a160876a13cc5)));
            const unsigned mid = next.frames / 2;
            CHECK(next.pcm[0] * 0x1p23 == (upper ? 8148 : 772737));
            CHECK(next.pcm[2 * (mid - 1)] * 0x1p23 == (upper ? 1000800 : 808429));
            CHECK(next.pcm[2 * mid] * 0x1p23 == (upper ? 990872 : 773249));
            CHECK(next.pcm[2 * (next.frames - 1)] * 0x1p23 == (upper ? 999995 : 807917));
            for (unsigned i = 0; i < next.frames; ++i)
                CHECK(next.pcm[2 * i + 1] == bed.pcm[2 * i + 1]);

            verify_bed(resumed);
            CHECK(resumed.pcm == next.pcm);
#else
            CHECK(!next && next.failure == DtsDecodeFailure::unsupported && next.pcm.empty());
            CHECK(!resumed && resumed.failure == next.failure && resumed.error == next.error && resumed.pcm.empty());
#endif
        }
    }
}

void channel_sets() {
    const auto prefix = core(192, true, 9);
    const auto base = CoreDecoder{CoreDecoder::Output::core}.decode(prefix);
    const std::vector<SpeakerRole> roles{front_left, front_right, centre, lfe, surround_left, surround_right};
    CHECK(base && base.speakers == roles);
    const auto decode = [&](std::initializer_list<Set> sets, unsigned mask) {
        return CoreDecoder{CoreDecoder::Output::xll}.decode(packet(prefix, sets, mask));
    };
    verify(decode({{6, 0, 0x03f}}, 0x1f), base,
           {{front_left, 1, 0}, {front_right, 2, 1}, {centre, 0, 2}, {lfe, 5, -1},
            {surround_left, 3, 4}, {surround_right, 4, 5}});
    // 5.1 surrounds feed the 7.1 sides. The rear pair stays independent
    // even when it precedes the side pair in the coded channel order.
    verify(decode({{8, 0, 0x7a7}}, 0xc7), base,
           {{front_left, 1, 0}, {front_right, 2, 1}, {centre, 0, 2}, {lfe, 3, -1},
            {side_left, 6, 4}, {side_right, 7, 5}, {rear_left, 4, -1}, {rear_right, 5, -1}});
    verify(decode({{6, 0, 0x627}, {2, 6, 0x180}}, 0x31), base,
           {{front_left, 1, -1}, {front_right, 2, -1}, {centre, 0, 2}, {lfe, 3, -1},
            {side_left, 4, 4}, {side_right, 5, 5}, {rear_left, 6, -1}, {rear_right, 7, -1}});
    verify(decode({{4, 0, 0x027}, {4, 4, 0x780}}, 0xc0), base,
           {{front_left, 1, -1}, {front_right, 2, -1}, {centre, 0, -1}, {lfe, 3, -1},
            {side_left, 6, 4}, {side_right, 7, 5}, {rear_left, 4, -1}, {rear_right, 5, -1}});

    // Ls and Lss are distinct when both are present. Only Ls has a Core reference.
    const auto dual = [&](unsigned mask) {
        const auto au = packet(prefix, {{8, 0, 0x63f}}, mask, 24, 24, 0, 0x80f);
        return CoreDecoder{CoreDecoder::Output::xll}.decode(au);
    };
    verify(dual(0x08), base,
           {{front_left, 1, -1}, {front_right, 2, -1}, {centre, 0, -1}, {lfe, 5, -1},
            {surround_left, 3, 4}, {surround_right, 4, -1}, {side_left, 6, -1}, {side_right, 7, -1}});
    const auto ambiguous = dual(0x48);
    CHECK(!ambiguous && ambiguous.failure == DtsDecodeFailure::unsupported && ambiguous.pcm.empty());
    const auto rear = decode({{8, 0, 0x7a7}}, 0x10);
    CHECK(!rear && rear.pcm.empty());
    const auto sub = decode({{6, 0, 0x03f}}, 0x20);
#ifdef OOA_HAVE_DTS_VQ
    // A Core +bitexact reference for the first two 64x LFE impulses.
    // The second AU needs filter history even when the first LFE was independent.
    CoreDecoder warmed{CoreDecoder::Output::xll};
    CHECK(warmed.decode(packet(prefix, {{6, 0, 0x03f}}, 0)));
    const auto next = warmed.decode(packet(prefix, {{6, 0, 0x03f}}, 0x20));
    CHECK(sub && next && sub.speakers[3] == lfe && next.speakers[3] == lfe);
    constexpr struct { unsigned i; int first, second; } measurements[]{
        {0, 0, 1700}, {63, 0, 138586}, {64, 114, 138586}, {127, 993, 1700},
        {241, 6900, -48267}, {256, 28843, 1700}, {412, -88613, -89195}, {511, -1700, -1700}};
    for (const auto [i, first, second] : measurements) {
        CHECK(sub.pcm[6 * i + 3] * 0x1p23 == sample(5, i) + first);
        CHECK(next.pcm[6 * i + 3] * 0x1p23 == sample(5, i) + second);
    }
#else
    CHECK(!sub && sub.failure == DtsDecodeFailure::unsupported && sub.pcm.empty());
#endif
    const auto missing = CoreDecoder{CoreDecoder::Output::xll}.decode(packet({}, {{2, 0, 6}}, 1));
    CHECK(!missing && missing.pcm.empty());
}

void history() {
    CoreDecoder base{CoreDecoder::Output::core}, bed{CoreDecoder::Output::xll};
    const auto first = core(192, false, 9);
    const auto next = core(192, false, 17);
    const auto independent = packet(first, {{2, 0, 6}}, 0);
    const auto residual = packet(next, {{2, 0, 6}}, 3);
    // An AU with independent XLL signals still contributes Core filter history.
    verify(bed.decode(independent), base.decode(first), {{front_left, 0, -1}, {front_right, 1, -1}});
    const auto warm = bed.decode(residual);
    verify(warm, base.decode(next), {{front_left, 0, 0}, {front_right, 1, 1}});
    bed.reset();
    const auto cold = bed.decode(residual);
    verify(cold, CoreDecoder{CoreDecoder::Output::core}.decode(next),
           {{front_left, 0, 0}, {front_right, 1, 1}});
    CHECK(cold.pcm != warm.pcm);
    bed.reset();
    CHECK(bed.decode(independent));
    CHECK(bed.decode(residual).pcm == warm.pcm);
}

// A fixed surround set feeds C with opposite polarity in versions A
// and B. Only B uses a scaled Core residual. AU 3 carries A alone.
void replacement_history() {
    constexpr unsigned matrix[]{497, 0, 0, 0, 497, 0, 0, 0, 497, 0, 0, 497, 465, 0, 0, 209};
    std::array<Bytes, 5> units;
    for (unsigned au = 0; au < units.size(); ++au) {
        const bool single = au == 3, second = au % 2 == 0;
        const Set a{.channels = 1, .first_channel = 2, .mask = 1, .primary = true,
                    .replacement = single ? 0u : 1u, .active = !second};
        const Set b{.channels = 1, .first_channel = 6, .mask = 1, .residual = true, .primary = true,
                    .replacement = 1, .active = second};
        const Set rear{.channels = 3, .first_channel = 3, .mask = 0x38,
                       .matrix = std::span(matrix).first(single ? 12 : 16), .parallel = true};
        Bytes body;
        if (single) append_sets(body, {{2, 0, 6}, a, rear}, 24);
        else append_sets(body, {{2, 0, 6}, a, b, rear}, 24);
        while ((14 + body.size()) % 4) body.push_back(0);
        units[au] = pbr::packet(core(192, true, 2 + au), xll_frame(body, single ? 3 : 4), {.channels = 6});
    }

    // Each four-column matrix crosses the split in its last code.
    // The Core reference belongs to the AU completing that matrix.
    const auto split = pbr::split(units, 6, 72);
    CoreDecoder base{CoreDecoder::Output::core}, reader{CoreDecoder::Output::xll};
    for (unsigned au = 0; au < units.size(); ++au) {
        const auto reference = base.decode(pbr::carrier(units[au]));
        const auto bed = reader.decode(split[au]);
        CHECK(reference && bed && bed.frames == 512 && bed.channels == 6 && bed.speakers == reference.speakers);
        CHECK(bed.compatibility_fallback == (au == 0));
        if (au == 0) continue;
        for (unsigned i = 0; i < 512; ++i) {
            const auto core_c = static_cast<std::int64_t>(reference.pcm[6 * i + 2] * 0x1p23);
            // D.11 index 208. Inverse Q16 103868 and negative
            // coefficient Q15 -20675 yield a net contribution of -1.
            const auto a = sample(2, i) - sample(5, i);
            const auto b = sample(6, i) + sample(5, i) + ((103868 * core_c + 32768) >> 16);
            CHECK(bed.pcm[6 * i + 2] * 0x1p23 == (au % 2 ? a : b));
        }
    }
}

void wide_residual(bool overflow) {
    auto prefix = core(192, false, 9);
    const auto base = CoreDecoder{CoreDecoder::Output::core}.decode(prefix);
    CHECK(base && base.channels == 2 && base.frames == 512);
    constexpr double scale = 1 << 23;
    // Target the rail opposite the Core sign, then one step beyond it.
    // Both differences need 25 bits. Only the first result fits in 24 bits.
    const auto left = [&](unsigned i) { return static_cast<int>(base.pcm[2 * i] * scale); };
    const auto target = [&](unsigned i) {
        return left(i) < 0 ? 8388607 + overflow : -8388608 - overflow;
    };
    const auto encode = [&](unsigned channel, unsigned i) {
        const int half_right = sample(1, i);
        return channel == 0 ? 2 * half_right : target(i) - left(i) - half_right;
    };
    Bytes body;
    append_sets(body, {{2, 0, 6, false, 25}}, 24, false, {}, encode);
    // Keep the 25-bit linear codes, but declare the source precision and
    // the reversed pair R, L with gain 1/2. Only original L uses Core.
    Bits header;
    header.put(10, 11); header.put(4, 1); header.put(2, 2);
    header.put(5, 23); header.put(5, 23); header.put(4, 12); header.put(4, 0);
    header.put(4, 0xb); header.put(11, 6);
    header.put(1, 1); header.put(2, 2); header.put(1, 1); header.put(7, 8);
    header.data.resize(10); // Zero prediction orders and padding.
    header.crc();
    std::copy(header.data.begin(), header.data.end(), body.begin());
    const auto exss = wrap_xll(xll_frame(body, 1), 2, 24, true);
    prefix.insert(prefix.end(), exss.begin(), exss.end());
    const auto bed = CoreDecoder{CoreDecoder::Output::xll}.decode(prefix);
    if (overflow) {
        CHECK(!bed && bed.failure == DtsDecodeFailure::corrupt && bed.pcm.empty());
        return;
    }
    CHECK(bed && bed.frames == 512 && bed.channels == 2);
    for (unsigned i = 0; i < bed.frames; ++i) {
        CHECK(bed.pcm[2 * i] * scale == target(i));
        CHECK(bed.pcm[2 * i + 1] * scale == 2 * sample(1, i));
    }
}
} // namespace

int main() {
    precision();
    mixed_precision();
    double_rate_bed();
    channel_sets();
    history();
    replacement_history();
    wide_residual(false);
    wide_residual(true);
}
