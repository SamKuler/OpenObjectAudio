// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core_subbands.hpp"
#include "../src/dts/core.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace ooa;
using dts_fixture::Bits;
using dts_fixture::Bytes;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

dts::CoreBands decode(const Bytes& bytes) {
    const auto probe = probe_dts_frame(bytes, true);
    CHECK(probe.status == DtsProbeStatus::frame_ready);
    return dts::CoreSubbands{}.decode(probe.frame);
}

void reject(const Bytes& bytes, std::string_view error) {
    try {
        (void)decode(bytes);
    } catch (std::string_view reason) {
        CHECK(reason == error);
        return;
    }
    throw std::runtime_error("accepted invalid Core audio data");
}

void linear() {
    const auto bands = decode(dts_fixture::core(192, true));
    CHECK(!bands.perfect && bands.channels.size() == 5);
    // SCALE7[110] = 1412538, STEP[11] = 146801 in Q22. Channel 3
    // lands on a signed half-step after the step product is normalized.
    constexpr int positive[]{791023, 1582046, 2373069, 3164093, 3955116};
    constexpr int negative[]{-791023, -1582046, -2373069, -3164092, -3955116};
    for (unsigned ch = 0; ch < 5; ++ch) {
        CHECK(bands.channels[ch].size() == 16);
        for (unsigned i = 0; i < 16; ++i)
            CHECK(bands.channels[ch][i][0] == (i % 2 ? negative[ch] : positive[ch]));
    }
    const std::vector<std::int32_t> lfe{0, 157082, 0, -157083, 0, 157082, 0, -157083};
    CHECK(bands.lfe == lfe);
    CHECK(decode(dts_fixture::core(192, false, 127)).channels[0][1][0] == -6278746);
}

// A silent AU in a different coding basis must not remix the preceding
// signal still present in the synthesis bank.
void pair_history() {
    for (const unsigned flags : {0x20u, 0x10u, 0x30u}) {
        for (const bool initial_pair : {false, true}) {
            auto active = dts_fixture::core(192, true, 2, 13, false);
            auto silence = dts_fixture::core(192, true, 0, 13, false);
            if (initial_pair) {
                active[12] |= flags;
                silence[12] |= flags;
            }
            dts::CoreDecoder fixed;
            CHECK(fixed.decode(active));
            auto changed = fixed;
            const auto reference = fixed.decode(silence);
            silence[12] ^= flags;
            const auto next = changed.decode(silence);
            CHECK(reference && next);
            CHECK(std::ranges::any_of(reference.pcm, [](float v) { return v != 0; }));
            CHECK(next.pcm == reference.pcm);
        }
    }
}

// AMODE 3 and stereo with SUMF carry the same pair. Move between
// representations without losing the preceding frame's filter history.
void stereo_coding_switch() {
    dts::CoreDecoder stream, reference;
    for (const bool matrix : {true, false, false, true, false}) {
        auto coded = dts_fixture::core(192, false, matrix ? 2 : 7);
        auto stereo = coded;
        if (matrix) {
            coded[8] |= 0x40;
            stereo[12] |= 0x20;
        }
        const auto actual = stream.decode(coded);
        const auto expected = reference.decode(stereo);
        CHECK(actual && expected && actual.pcm == expected.pcm);
    }
    const auto changed = stream.decode(dts_fixture::core_layout(4, 2, false, 192, 2));
    CHECK(!changed && changed.failure == DtsDecodeFailure::unsupported);
}

void pairs(bool surround) {
    auto bytes = dts_fixture::core(192, surround, 25);
    const auto coded = dts::CoreDecoder{}.decode(bytes);
    if (surround) bytes[12] |= 0x30; // SUMF and SUMS
    else bytes[8] |= 0x40; // AMODE=3 without SUMF
    const auto output = dts::CoreDecoder{}.decode(bytes);
    CHECK(coded && output && coded.channels == (surround ? 6u : 2u));
    CHECK(coded.channels == output.channels && output.frames == coded.frames);
    // Feed the reconstructed subbands through independent filter banks.
    // The surround case crosses the Q23 limit before synthesis.
    const auto bands = decode(bytes);
    auto expected = coded.pcm;
    bool clipped{};
    for (unsigned dest = 0; dest < coded.channels; dest += 4) {
        const unsigned left = !surround ? 0 : dest == 0 ? 1 : 3;
        for (unsigned side : {0u, 1u}) {
            dts::CoreSynthesis filter;
            for (unsigned i = 0; i < bands.channels[left].size(); ++i) {
                dts::CoreBlock signal{}, pcm{};
                const auto delta = bands.channels[left + 1][i][0];
                signal[0] = bands.channels[left][i][0] + (side ? -delta : delta);
                clipped |= signal[0] < -8388608 || signal[0] > 8388607;
                filter.synthesize(signal, bands.perfect, pcm);
                for (unsigned j = 0; j < pcm.size(); ++j)
                    expected[(32 * i + j) * coded.channels + dest + side] = static_cast<float>(pcm[j]) * 0x1p-23f;
            }
        }
    }
    CHECK(output.pcm == expected);
    if (surround) CHECK(clipped);
}

// One 512-sample subframe, two groups. C12 encodes allocations 1
// and 2. SA129 carries scale deltas +46, +1 across the transient, -2
// for the next band. Each group ends with a separate DSYNC.
Bytes transient(unsigned block = 312, unsigned transition = 1, unsigned range = 127) {
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7f); b.put(7, 15); b.put(14, 95);
    b.put(6, 0); b.put(4, 13); b.put(5, 29);
    b.put(13, 0x808); // DYNF and ASPF
    b.put(16, 0xdead); // Legacy HCRC
    b.put(1, 1); b.put(4, 7); b.put(11, 0);
    b.put(7, 0); b.put(5, 0); b.put(5, 1);
    b.put(3, 0); b.put(2, 0); b.put(3, 0); b.put(3, 2);
    b.put(24, 0x7fffff); // A3 and block code V5
    b.put(2, 3); // A3 adjustment 23/16
    b.put(16, 0xface); // AHCRC
    b.put(2, 1); b.put(3, 0); b.put(2, 0);
    b.put(2, 0); b.put(3, 7); // C12
    if (transition == 1) b.put(2, 0b10); // A4
    else b.put(3, 0b110);
    b.put(1, 0);
    b.put(14, 15061); b.put(3, 6); b.put(4, 15); // SA129
    b.put(8, range); b.put(16, 0xbeef); // RANGE, SICRC
    for (unsigned i = 0; i < 2; ++i) {
        b.put(4, 0b1011); b.put(6, 0); // A3 (+1, -1, six zeros)
        b.put(10, 553); b.put(10, block); // V5 (+1, -2, 0, +2), then silence
        b.put(16, 0xffff);
    }
    b.data.resize(96);
    return b.data;
}

// The size starts immediately after the sync word and includes the CRC.
Bytes rev2(std::initializer_list<unsigned> broadcast, unsigned scale = 0) {
    Bits b;
    b.put(32, 0x7004c070);
    b.put(7, static_cast<unsigned>(broadcast.size()) + 2 + (scale != 0));
    b.put(1, scale != 0);
    if (scale) b.put(8, scale);
    for (auto byte : broadcast) b.put(8, byte);
    b.crc(4);
    return b.data;
}

void dynamic_range() {
    // One RANGE applies to both 256-sample groups. Rev2 supplies two
    // independent codes without changing the unscaled Core samples.
    const auto legacy = transient(312, 1, 87);
    const auto bands = decode(legacy);
    CHECK(bands.drc.revision == 0 && bands.drc.count == 2);
    CHECK(bands.drc.codes[0] == 87 && bands.drc.codes[1] == 87);
    const auto chunk = rev2({0xe2, 0, 255, 0x40}, 192); // DRC v1 plus dialnorm.
    auto with_aux = legacy;
    std::ranges::copy(chunk, with_aux.begin() + 64);
    dts::CoreDecoder reader;
    const auto plain = dts::CoreDecoder{}.decode(legacy);
    CHECK(plain && reader.decode(with_aux).pcm == plain.pcm);
    CHECK(reader.drc().revision == 1 && reader.drc().count == 2);
    CHECK(reader.drc().codes[0] == 0 && reader.drc().codes[1] == 255);
    CHECK(reader.es_downmix_index() == 192);
    CHECK(reader.decode(legacy) && reader.drc().revision == 0 && !reader.es_downmix_index());
    reader.reset();
    CHECK(!reader.drc().count && !reader.es_downmix_index());

    // Corrupt, misaligned, or undersized candidates must never supply gains.
    with_aux[70] ^= 1;
    const auto damaged = decode(with_aux);
    CHECK(damaged.drc.codes == bands.drc.codes && !damaged.es_downmix_index);
    for (const auto& candidate : {rev2({0xc2, 8}), rev2({0xe2, 8, 9}), rev2({0xc2, 8, 9}, 39)}) {
        auto bad = legacy;
        std::ranges::copy(candidate, bad.begin() + 64);
        CHECK(decode(bad).drc.codes == bands.drc.codes);
    }
    std::ranges::copy(chunk, with_aux.begin() + 81);
    CHECK(decode(with_aux).drc.revision == 0);
    std::ranges::copy(rev2({0xc4, 8, 9}), with_aux.begin() + 84);
    const auto future = decode(with_aux);
    CHECK(future.drc.revision == 2 && !future.drc.count);
    std::ranges::copy(rev2({}, 240), with_aux.begin() + 84);
    const auto es = decode(with_aux);
    CHECK(es.es_downmix_index == 240 && es.drc.codes == bands.drc.codes);

    auto primary = dts_fixture::core(192, true);
    std::ranges::copy(chunk, primary.begin() + 64); // Aligned alias in linear samples.
    CHECK(!decode(primary).drc.count);
    auto old_aux = dts_fixture::core();
    old_aux[9] |= 2; // AUXF. Last DSYNC ends at bit 575. AUXCT = 16.
    old_aux[72] = 16 << 3;
    std::ranges::copy(chunk, old_aux.begin() + 80); // Inside the old auxiliary data.
    CHECK(!decode(old_aux).drc.count);
    std::ranges::copy(chunk, old_aux.begin() + 96);
    CHECK(decode(old_aux).drc.count == 2);

    auto extended = dts_fixture::core(320, true);
    extended[10] |= 0x10;
    Bits xch;
    xch.put(32, 0x5a5a5a5a); xch.put(10, 127); xch.put(4, 1);
    std::ranges::copy(xch.data, extended.begin() + 192);
    std::ranges::copy(chunk, extended.begin() + 208);
    CHECK(!decode(extended).drc.count); // Extension bytes belong to XCh.
    std::ranges::copy(chunk, extended.begin() + 176);
    CHECK(decode(extended).es_downmix_index == 192);

    // Eight 256-sample periods, little-endian transport, no AUXF.
    auto long_frame = dts_fixture::core(512, false, 13, 13, false, {64, 0});
    std::ranges::copy(rev2({0xc2, 1, 2, 3, 4, 5, 6, 7, 8}), long_frame.begin() + 496);
    for (std::size_t i = 0; i < long_frame.size(); i += 2) std::swap(long_frame[i], long_frame[i + 1]);
    const auto long_drc = decode(long_frame).drc;
    CHECK(long_drc.count == 8 && long_drc.codes[0] == 1 && long_drc.codes[7] == 8);
}

void huffman_and_blocks() {
    const auto out = decode(transient());
    CHECK(out.perfect && out.channels.size() == 1 && out.channels[0].size() == 16);
    const auto& channel = out.channels[0];
    for (unsigned i : {0u, 8u}) {
        const auto magnitude = i ? 428280 : 332451;
        CHECK(channel[i][0] == magnitude && channel[i + 1][0] == -magnitude);
        constexpr int block[]{112202, -224404, 0, 224404, 0, 0, 0, 0};
        for (unsigned j = 0; j < 8; ++j) CHECK(channel[i + j][1] == block[j]);
    }
    reject(transient(625), "invalid_dts_core_block_code"); // 5^4 is the first unused code.
    reject(transient(312, 2), "invalid_dts_core_transition"); // TMODE=2 requires a third group.
}

Bytes joint(unsigned scale = 104, unsigned source = 1) {
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, 7); b.put(14, 95);
    b.put(6, 2); b.put(4, 13); b.put(5, 29);
    b.put(10, 0); b.put(2, 1); b.put(2, 0); // LFF=1
    b.put(4, 7); b.put(11, 0);
    b.put(4, 0); b.put(3, 1);
    b.put(5, 2); b.put(5, 0); b.put(5, 3); b.put(5, 1); // 4 and 2 active subbands
    b.put(3, 0); b.put(3, source); b.put(4, 0);
    for (unsigned i = 0; i < 2; ++i) b.put(3, 6);
    for (unsigned i = 0; i < 2; ++i) b.put(3, 5);
    for (unsigned i = 0; i < 2; ++i) b.put(24, 0xffffff);
    b.put(5, 0); b.put(6, 0); // One group, no prediction
    b.put(16, 0x0022); b.put(8, 0);
    b.put(7, scale); b.put(7, 95);
    b.put(3, 0); b.put(3, 6); b.put(3, 5); // SA129 joint offsets +1, -1
    b.put(16, 0x28d8); b.put(8, 90); // LFE (+40, -40)
    b.put(10, 553); b.put(10, 312);
    b.put(10, 311); b.put(10, 312);
    b.put(16, 0xffff);
    b.data.resize(96);
    return b.data;
}

void intensity() {
    const auto out = decode(joint());
    const std::vector<std::int32_t> lfe{157082, -157083};
    CHECK(out.channels.size() == 2 && out.lfe == lfe);
    CHECK(out.channels[0][0][2] == 660693 && out.channels[0][0][3] == -211349);
    // D.3 indices 65 and 63 have Q17 gains 138840 and 123740.
    CHECK(out.channels[1][0][2] == 699849 && out.channels[1][1][2] == -1399698);
    CHECK(out.channels[1][0][3] == -199526);
    // A and B share high bands through JOINX. Deliver only the selected
    // programme as centre, with the separately coded LFE unchanged.
    auto dual = joint();
    dual[8] = (dual[8] & 0x3f) | 0x40;
    const auto both = dts::CoreDecoder{}.decode(joint());
    using Mode = dts::CoreDecoder::Output;
    for (auto mode : {Mode::mono_a, Mode::mono_b}) {
        const auto mono = dts::CoreDecoder(mode).decode(dual);
        CHECK(mono && mono.speakers == std::vector<SpeakerRole>({SpeakerRole::centre, SpeakerRole::lfe}));
        CHECK(mono.frames == both.frames && both.channels == 3);
        for (unsigned i = 0; i < mono.frames; ++i) {
            CHECK(mono.pcm[i * 2] == both.pcm[i * 3 + (mode == Mode::mono_b)]);
            CHECK(mono.pcm[i * 2 + 1] == both.pcm[i * 3 + 2]);
        }
    }
    dual[12] |= 0x20; // SUMF is incompatible with independent programmes.
    CHECK(dts::CoreDecoder(Mode::mono_b).decode(dual).failure == DtsDecodeFailure::corrupt);
    reject(joint(125), "invalid_dts_core_scale");
    reject(joint(104, 2), "invalid_dts_core_joint_source");
}

// The first frame sends a 16-sample vector on the left and shares its
// high band with the right. The next sends only two predictor indices.
Bytes history_frame(bool predicted, unsigned blocks = 16) {
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, blocks == 16 ? 0x7e : 0); b.put(7, blocks - 1); b.put(14, 95);
    b.put(6, 2); b.put(4, 13); b.put(5, 29);
    b.put(13, predicted); b.put(1, 0); b.put(4, 7); b.put(11, 0);
    b.put(4, 0); b.put(3, 1);
    b.put(5, 1); b.put(5, predicted); // SUBS
    b.put(5, predicted ? 2 : 1); b.put(5, predicted ? 2 : 1);
    b.put(6, predicted ? 0 : 1); b.put(4, 0); // JOINX, THUFF
    for (unsigned i = 0; i < 4; ++i) b.put(3, 6);
    for (unsigned i = 0; i < 2; ++i) b.put(24, 0xffffff);
    b.put(2, 1); b.put(3, blocks % 8);
    if (predicted) {
        b.put(6, 0b001001); b.put(24, 0); // PMODE, two PVQ=0
        b.put(30, 0); // No residual bits
    } else {
        b.put(5, 0); b.put(20, 0); // No prediction or scalar samples
        b.put(7, 98); // SCALE7 = 309030
        b.put(3, 6); b.put(7, 1); // Joint gain +0.5 dB
        b.put(10, 1); // HFREQ
    }
    b.put(16, 0xffff);
    b.data.resize(96);
    return b.data;
}

Bytes peak_prediction() {
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, 15); b.put(14, 95);
    b.put(6, 0); b.put(4, 13); b.put(5, 29);
    b.put(14, 0); b.put(4, 7); b.put(11, 0);
    b.put(4, 1); b.put(3, 0);
    b.put(5, 0); b.put(5, 1); b.put(5, 0);
    b.put(3, 6); b.put(3, 6); b.put(24, 0xffffff);
    for (unsigned i = 0; i < 2; ++i) {
        b.put(5, 0); b.put(2, 1); b.put(12, 0); // PVQ=0 in band 1
        b.put(10, 2); b.put(7, 116); // V5, SCALE7 = 3019952
        b.put(10, 438); b.put(10, 576); // +1, 0, 0, +1, -1, -2, +1, +2
        b.put(16, 0xffff);
    }
    b.data.resize(96);
    return b.data;
}

void vector_codebooks() {
#ifdef OOA_HAVE_DTS_VQ
    dts::CoreSubbands decoder;
    const auto read = [&](const Bytes& bytes) {
        const auto frame = probe_dts_frame(bytes, true);
        CHECK(frame.status == DtsProbeStatus::frame_ready);
        return decoder.decode(frame.frame);
    };
    const auto vector = read(history_frame(false));
    CHECK(vector.channels[0][0][2] == -77257 && vector.channels[0][15][2] == -424916);
    CHECK(vector.channels[1][15][2] == -450099);
    auto predicted = history_frame(true);
    const auto warm = read(predicted);
    CHECK(warm.channels[0][0][2] == -530240 && warm.channels[1][0][2] == -561665);
    CHECK(warm.channels[0][15][2] == -162114 && warm.channels[1][15][2] == -171722);
    // Predictor 0 sees the final four valid samples in each channel,
    // including the joint band. The discarded VQ suffix must not leak in.
    const auto tail = read(history_frame(false, 9));
    const auto next = read(history_frame(true, 11));
    for (unsigned ch = 0; ch < 2; ++ch) {
        const auto& x = vector.channels[ch];
        CHECK(tail.channels[ch].size() == 9 && next.channels[ch].size() == 11);
        const auto predicted0 = (9928LL * x[8][2] - 2618LL * x[7][2] - 1093LL * x[6][2] -
                                 1263LL * x[5][2] + 4096) >> 13;
        CHECK(next.channels[ch][0][2] == predicted0);
    }
    dts::CoreDecoder stream;
    CHECK(stream.decode(history_frame(false)));
    stream.reset();
    const auto reset = stream.decode(predicted);
    CHECK(reset && std::ranges::all_of(reset.pcm, [](float x) { return x == 0; }));
    predicted[10] &= 0xfe; // Clear HFLAG
    predicted[11] |= 6; // CHIST is independent copy metadata.
    const auto cold = read(predicted);
    for (const auto& channel : cold.channels)
        for (const auto& block : channel) CHECK(block == dts::CoreBlock{});

    const auto peak = decode(peak_prediction());
    const auto& channel = peak.channels[0];
    CHECK(channel[8][1] == 6060496); // History spans both subframes with HFLAG clear.
    CHECK(channel[9][1] == 8388607);
    CHECK(channel[14][1] == -8388608 + 3019952); // Prediction clips before addition.
    CHECK(channel[15][1] == 542287);
#else
    reject(history_frame(false), "unsupported_dts_core_high_frequency_vq");
    reject(peak_prediction(), "unsupported_dts_core_adpcm");
#endif
}
} // namespace

int main() {
    linear();
    pair_history();
    stereo_coding_switch();
    pairs(false);
    pairs(true);
    huffman_and_blocks();
    dynamic_range();
    intensity();
    vector_codebooks();
}
