// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xxch.hpp"

#include <ooa/bit_reader.hpp>
#include <algorithm>
#include <array>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreDecoder;
using enum SpeakerRole;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Bytes packet(const Bytes& payload, XxchLayer layer = XxchLayer::none) {
    auto bytes = core(192, true, 7);
    const auto exss = xxch_exss(false, payload, layer);
    bytes.insert(bytes.end(), exss.begin(), exss.end());
    return bytes;
}

auto hra(const Bytes& bytes) {
    return CoreDecoder{CoreDecoder::Output::hra}.decode(bytes);
}

void presentation() {
    const auto plain = hra(packet(xxch({.embedded = false})));
    const auto folded = hra(packet(xxch()));
    CoreDecoder reader(CoreDecoder::Output::hra);
    CHECK(reader.decode(embedded_xxch()));
    auto next = reader;
    const auto full = reader.decode(embedded_xxch());
    const auto tail = next.decode(xxch_core(xxch(), 196, {13, 7}));
    CHECK(full && tail && tail.frames == 423 && tail.channels == 8 && tail.core_padding_samples == 7);
    CHECK(std::equal(tail.pcm.begin(), tail.pcm.begin() + 416 * 8, full.pcm.begin()));
    auto pairs = packet(xxch());
    pairs[12] |= 0x30; // C.3.5: SUMF and SUMS on the primary pairs
    const auto sums = hra(pairs);
    const auto compatible = CoreDecoder{}.decode(pairs);
    CHECK(compatible && compatible.channels == 6);
    const auto cross = hra(packet(xxch({.scale = 41, .coefficient = 61, .left = 0x400, .right = 0x200})));
    const std::vector<SpeakerRole> order{front_left, front_right, centre, lfe, side_left, side_right,
                                         rear_left, rear_right};
    CHECK(plain && folded && sums && cross && plain.speakers == order && folded.speakers == order);
    CHECK(folded.profile == DtsPcmProfile::hd_hra && folded.frames == 512 && folded.sample_rate == 48000);
    const auto pcm = [](const DtsPcmResult& frame, unsigned i, unsigned ch) {
        return static_cast<std::int64_t>(frame.pcm.at(8 * i + ch) * 0x1p23f);
    };
    // Q23 responses at sample 250 from independent FFmpeg +bitexact decoding.
    CHECK(pcm(folded, 250, 6) == 822091 && pcm(folded, 250, 7) == -356384);
    for (unsigned i = 0; i < folded.frames; ++i) {
        for (unsigned ch = 0; ch < 8; ++ch) {
            const auto source = pcm(plain, i, ch);
            if (ch >= 6) {
                CHECK(pcm(folded, i, ch) == source && pcm(sums, i, ch) == source);
                continue;
            }
            // XXCH unmixes the compatible speaker feeds after synthesis.
            // The HRA LFE has its own interpolation filter.
            const auto pair = ch == 3 ? source :
                static_cast<std::int64_t>(compatible.pcm.at(6 * i + ch) * 0x1p23f);
            const auto removal = ch < 4 ? 0 : (pcm(plain, i, ch + 2) * 32767 + 16384) >> 15;
            CHECK(pcm(folded, i, ch) == ((source * 92682 + 32768) >> 16) - removal);
            CHECK(pcm(sums, i, ch) == ((pair * 92682 + 32768) >> 16) - removal);

            // D.11 row 160. The product with negative unity lands on
            // a half step and must round toward positive infinity.
            auto value = (source * 207243 + 32768) >> 16;
            if (ch >= 4) value -= (pcm(plain, i, ch == 4 ? 7 : 6) * -103621 + 16384) >> 15;
            CHECK(pcm(cross, i, ch) == std::clamp<std::int64_t>(value, -8388608, 8388607));
        }
    }
}

// Table E-2. The same 7.1 programme, with the XXCH pair moved from
// ExSS to Core. XBR in ExSS covers the channels of the Core substream:
// keep its extra 2-channel set silent here so the corrections are equal.
void carriers() {
    using enum XxchLayer;
    for (auto layer : {none, xbr, x96}) {
        CoreDecoder inside{CoreDecoder::Output::hra}, outside{CoreDecoder::Output::hra};
        CoreDecoder compatible, base;
        const auto factor = layer == x96 ? 2u : 1u;
        for (auto matrix : {XxchMatrix{}, XxchMatrix{.embedded = false},
                            XxchMatrix{.scale = 41, .coefficient = 61, .left = 0x400, .right = 0x200}}) {
            auto inner = embedded_xxch(layer, matrix, false);
            auto outer = packet(xxch(matrix), layer);
            auto primary = core(192, true, 7);
            if (!matrix.embedded) {
                for (auto* bytes : {&inner, &outer, &primary}) (*bytes)[12] |= 0x30;
            }
            const auto expected = outside.decode(outer);
            const auto actual = inside.decode(inner);
            CHECK(expected && actual && actual.profile == DtsPcmProfile::hd_hra && !actual.compatibility_fallback);
            CHECK(actual.frames == 512 * factor && actual.sample_rate == 48000 * factor);
            CHECK(actual.channels == 8 && actual.speakers == expected.speakers && actual.pcm == expected.pcm);
            const auto mix = compatible.decode(inner);
            const auto ref = base.decode(primary);
            CHECK(mix && ref && mix.profile == DtsPcmProfile::core && mix.channels == 6);
            CHECK(mix.speakers == ref.speakers && mix.pcm == ref.pcm);
        }
    }
}

void corrected_rears() {
    // Independent correction in band 0 on each rear. D.2's allocation 2
    // has step 1/2, and scale7[90] = 112202. Reuse only the synthesis
    // filter for the reference, bypassing XBR unpacking and assembly.
    const auto base = core(192, true, 7);
    const auto frame = probe_dts_frame(base, true).frame;
    const auto bands = dts::CoreSubbands{}.decode(frame, dts::CoreExtension::none, {.xxch = xxch()});
    const auto corrected = hra(embedded_xxch(XxchLayer::xbr, {.embedded = false}));
    CHECK(corrected && corrected.channels == 8);
    for (unsigned c = 0; c < 2; ++c) {
        dts::CoreSynthesis filter;
        for (unsigned i = 0; i < 16; ++i) {
            auto block = bands.channels[5 + c][i];
            if (i % 8 == 0) block[0] += (i / 8 == c ? 56101 : -56101);
            std::array<std::int32_t, 32> pcm;
            filter.synthesize(block, bands.perfect, pcm);
            for (unsigned j = 0; j < 32; ++j)
                CHECK(corrected.pcm.at(8 * (32 * i + j) + 6 + c) == static_cast<float>(pcm[j]) * 0x1p-23f);
        }
    }
    // FFmpeg 9.1 +bitexact, Q23: centre correction followed by removal
    // of the corrected rears from the compatible surround pair.
    const auto folded = hra(embedded_xxch(XxchLayer::xbr));
    CHECK(folded && folded.pcm.at(8 * 250 + 2) * 0x1p23f == 516179);
    CHECK(folded.pcm.at(8 * 250 + 4) * 0x1p23f == 877375 && folded.pcm.at(8 * 250 + 5) * 0x1p23f == 2604132);
}

// TS 102 114 §5.3: sign-extend each 14-bit transport word, padding the
// last partial one. FSIZE continues to count only the logical bytes.
Bytes packed14(const Bytes& data) {
    BitReader input(data);
    Bits packed;
    while (input.remaining_bits()) {
        const auto bits = static_cast<unsigned>(std::min<std::size_t>(input.remaining_bits(), 14));
        std::uint64_t word;
        CHECK(input.read(bits, word));
        const auto payload = static_cast<unsigned>(word) << (14 - bits);
        packed.put(16, payload | (payload & 0x2000 ? 0xc000 : 0));
    }
    return packed.data;
}

void packing() {
    const auto original = embedded_xxch();
    const auto expected = hra(packet(xxch()));
    CHECK(expected);
    for (auto bytes : {original, packed14(original)}) {
        CHECK(hra(bytes).pcm == expected.pcm);
        for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
        CHECK(hra(bytes).pcm == expected.pcm);
    }
    // Byte 192 is DWORD aligned but not on a 28-bit boundary.
    const auto dword_only = xxch_core(xxch(), 192);
    CHECK(hra(dword_only).pcm == expected.pcm);
    CHECK(!hra(packed14(dword_only)));
}

void high_band() {
    const auto header = xxch_x96();
    const auto base = core(192, true);
    const auto frame = probe_dts_frame(base, true).frame;
    const auto bands = dts::CoreSubbands{}.decode(frame, dts::CoreExtension::x96,
                                                   {.x96 = header, .xxch = xxch()});
    CHECK(bands.x96.size() == 7);
    CHECK(bands.x96[5][0][32] == 144544 && bands.x96[5][8][32] == -144544);
    for (unsigned i = 0; i < 16; ++i) CHECK(bands.x96[6][i][32] == bands.x96[5][i][32]);
    // FFmpeg 9.1 +bitexact at 96 kHz, Q23 Lsr/Rsr.
    const auto output = hra(embedded_xxch(XxchLayer::x96));
    CHECK(output && output.pcm.at(8 * 500 + 6) * 0x1p23f == 871505);
    CHECK(output.pcm.at(8 * 500 + 7) * 0x1p23f == -297712);
}

Bytes partitioned(XxchLayer layer, bool in_core, RearCoding low, RearCoding high) {
    using namespace xxch_sets;
    const auto rear = low == RearCoding::pair ? xxch({.embedded = false}) :
                      low == RearCoding::split ? extension(group(left), group(right)) :
                                                 extension(group(right), group(left));
    auto unit = in_core ? xxch_core(rear) : core(192, true, 7);
    if (layer == XxchLayer::x96) unit[10] |= 1; // HFLAG preserves the rear predictors.
    while (unit.size() % 4) unit.push_back(0);
    const auto extra = xxch_exss(in_core, in_core ? Bytes{} : rear, layer, true, true, high);
    unit.insert(unit.end(), extra.begin(), extra.end());
    return unit;
}

void split_corrections() {
    using enum RearCoding;
    for (const auto layer : {XxchLayer::xbr, XxchLayer::x96}) {
        for (bool in_core : {true, false}) {
            if (layer == XxchLayer::xbr && !in_core) continue; // Only Core channels receive XBR.
            const auto paired = partitioned(layer, in_core, pair, pair);
            CoreDecoder baseline{CoreDecoder::Output::hra}, actual{CoreDecoder::Output::hra};
            // Both residuals change sign between subframes and oppose
            // each other. Move them with the same low-band speaker mask.
            for (auto order : {reversed, split, pair, reversed}) {
                const auto expected = baseline.decode(paired);
                const auto frame = actual.decode(partitioned(layer, in_core, order, order));
                CHECK(expected && frame && expected.speakers == frame.speakers && expected.pcm == frame.pcm);
            }
            if (layer == XxchLayer::x96) {
                // FFmpeg 9.1 +bitexact with independent Lsr/Rsr and
                // nonzero band-32 predictor history on the second AU.
                baseline.reset();
                for (const auto& ref : {std::array{953076, -469638}, std::array{927284, -449420}}) {
                    const auto direct = baseline.decode(paired);
                    for (unsigned c = 0; c < 2; ++c)
                        CHECK(direct.pcm.at(8 * 500 + 6 + c) == static_cast<float>(ref[c]) * 0x1p-23f);
                }
                // Set boundaries may move without moving the signals.
                // Inverting just one layer swaps the two high-band pulses.
                const auto direct = hra(paired);
                CHECK(hra(partitioned(layer, in_core, pair, split)).pcm == direct.pcm);
                CHECK(hra(partitioned(layer, in_core, split, pair)).pcm == direct.pcm);
                const auto inverted = hra(partitioned(layer, in_core, reversed, pair));
                CHECK(inverted && inverted.pcm != direct.pcm);
                CHECK(inverted.pcm == hra(partitioned(layer, in_core, pair, reversed)).pcm);
            }
        }
    }
}

void boundaries() {
    const auto reject = [](const Bytes& data) {
        const auto result = hra(data);
        CHECK(!result && result.pcm.empty());
    };
    const auto reject_both = [&](const Bytes& data) {
        reject(packet(data));
        reject(xxch_core(data));
    };
    for (auto bytes : {xxch({.scale = 10}), xxch({.coefficient = 126}), xxch({.left = 0x80}),
                       xxch({}, 0x3f)}) reject_both(bytes);
    for (unsigned index : {10u, 31u, 53u}) {
        auto data = xxch();
        data[index] ^= 1;
        reject_both(data);
        if (index != 10) {
            const auto compatible = CoreDecoder{}.decode(xxch_core(data));
            CHECK(compatible && compatible.pcm == CoreDecoder{}.decode(core(192, true, 7)).pcm);
        }
    }
    auto short_set = xxch();
    short_set.pop_back();
    reject_both(short_set);
    auto short_core = embedded_xxch();
    short_core.pop_back();
    reject(short_core);

    // Deliberate sync alias after Core DSYNC. Its bad header checksum
    // leaves the actual aligned and CRC-protected header in force.
    auto alias = embedded_xxch();
    std::copy_n(alias.begin() + 196, 11, alias.begin() + 168);
    alias[168 + 10] ^= 1;
    const auto expected = hra(packet(xxch()));
    CHECK(expected && hra(alias).pcm == expected.pcm);
    reject(xxch_core(xxch(), 197));
    for (bool announced : {false, true}) {
        auto duplicate = embedded_xxch();
        while (duplicate.size() % 4) duplicate.push_back(0);
        const auto extra = xxch_exss(announced, xxch(), XxchLayer::none);
        duplicate.insert(duplicate.end(), extra.begin(), extra.end());
        CHECK(inspect_dts_access_unit(duplicate, true).status == DtsProbeStatus::frame_ready);
        reject(duplicate);
    }

    // A change of coding components can keep exactly the same channel
    // count and output rate. Start the new programme from a clean state.
    CoreDecoder stream{CoreDecoder::Output::hra};
    CHECK(stream.decode(embedded_xxch()));
    const auto next = embedded_xxch(XxchLayer::xbr);
    CHECK(!stream.decode(next));
    stream.reset();
    const auto restarted = stream.decode(next);
    CHECK(restarted && restarted.pcm == hra(next).pcm);
}
} // namespace

int main() {
    presentation();
    high_band();
    carriers();
    corrected_rears();
    split_corrections();
    packing();
    boundaries();
}
