// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_scene.hpp>
#include <ooa/dts_uhd_xll.hpp>
#include "../src/dts/uhd_framer.hpp"
#include "../src/dts/xll_bed.hpp"

#include "fixtures/dts_uhd_psr.hpp"
#include "fixtures/dts_uhd_split.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using uhd_fixture::Audio;
using uhd_fixture::Bits;
using uhd_fixture::Bytes;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

DtsUhdXllResult decode_frame(const Bytes& bytes) {
    const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    CHECK(parsed.status == DtsProbeStatus::frame_ready);
    CHECK(parsed.consumed_bytes == bytes.size());
    return decode_dts_uhd_xll(parsed.frame);
}

DtsUhdXllResult decode(const std::vector<Audio>& audio, unsigned samples = 512) {
    return decode_frame(uhd_fixture::frame(true, {}, audio, false, samples));
}

void reject(const std::vector<Audio>& audio, unsigned samples = 512) {
    const auto result = decode(audio, samples);
    CHECK(!result && !result.error.empty() && result.signals.empty());
}

void independent_planes() {
    for (unsigned samples : {512U, 1024U}) {
        const auto [header, payload] = dts_uhd_fixture::xll(samples);
        const auto result = decode({{9, 0x40, header}, {201, 0x41, payload}}, samples);
        CHECK(result && result.sample_rate == 48000 && result.frames == samples);
        CHECK(result.signals.size() == 2);
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto& signal = result.signals[ch];
            CHECK(signal.chunk_index == 201 && signal.channel_index == ch);
            CHECK(signal.pcm.size() == samples);
            for (unsigned i = 0; i < samples; ++i)
                CHECK(signal.pcm[i] == static_cast<float>(dts_uhd_fixture::sample(ch, i)) / 32768);
        }
    }
}

void split_planes() {
    using dts_uhd_fixture::Split;
    using dts_uhd_fixture::split_frame;
    for (const auto cfg : {Split{}, Split{16, {1, 1}, true, 16}, Split{16, {3, 7}},
                           Split{18, {0, 5}}, Split{20, {0, 0}}, Split{24, {8, 8}, true},
                           Split{24, {15, 4}}, Split{.band_crc = 1},
                           Split{.band_crc = 2}, Split{.band_crc = 3},
                           Split{.band_crc = 2, .discarded = {2, 3}},
                           Split{.low = {6, 6}, .fixed = true, .discarded = {2, 2}}}) {
        const auto result = decode_frame(split_frame(cfg));
        CHECK(result && result.sample_rate == 48000 && result.frames == 512);
        CHECK(result.signals.size() == 2);
        const float full_scale = static_cast<float>(1 << (cfg.precision - 1));
        const auto stereo = split_frame(cfg, true);
        const auto bed = dts::XllBedDecoder{}.decode(stereo);
        CHECK(bed && bed.channels == 2 && bed.frames == 512);
#ifdef OOA_TEST_DTS
        // Verify the same signal through the public ExSS presentation.
        const auto reference = DtsDecoder{}.decode(stereo);
        CHECK(reference && reference.profile == DtsPcmProfile::hd_ma);
        CHECK(reference.channels == 2 && reference.frames == 512 && !reference.compatibility_fallback);
#endif
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto& signal = result.signals[ch];
            CHECK(signal.chunk_index == 3 && signal.channel_index == ch);
            CHECK(signal.pcm.size() == 512);
            for (unsigned i = 0; i < 512; ++i) {
                const int source = dts_uhd_fixture::split_sample(ch, i, cfg.precision);
                const int quantum = 1 << cfg.discarded[ch];
                CHECK(signal.pcm[i] == static_cast<float>(source / quantum * quantum) / full_scale);
                CHECK(signal.pcm[i] == bed.pcm[2 * i + ch]);
#ifdef OOA_TEST_DTS
                CHECK(signal.pcm[i] == reference.pcm[2 * i + ch]);
#endif
            }
        }
    }

    // ExSS can store a split 18-bit source in a 20-bit word. The UHD
    // chunk carrying the same residuals still requires 16 or 24 bits.
    const Split packed{.precision = 18, .storage = 20};
    const auto packed_bed = dts::XllBedDecoder{}.decode(split_frame(packed, true));
    CHECK(packed_bed && packed_bed.channels == 2 && packed_bed.frames == 512);
    for (unsigned i = 0; i < packed_bed.frames; ++i)
        for (unsigned ch = 0; ch < packed_bed.channels; ++ch)
            CHECK(packed_bed.pcm[2 * i + ch] * 0x1p17f == dts_uhd_fixture::split_sample(ch, i, 18));
    const auto uhd = decode_frame(split_frame(packed));
    CHECK(!uhd && uhd.error == "unsupported_dts_xll_set" && uhd.signals.empty());

    const auto reject_split = [](Split cfg) {
        const auto result = decode_frame(split_frame(cfg));
        CHECK(!result && !result.error.empty() && result.signals.empty());
        const auto bed = dts::XllBedDecoder{}.decode(split_frame(cfg, true));
        CHECK(!bed && bed.pcm.empty());
    };
    reject_split({.precision = 15});
    reject_split({.precision = 18, .storage = 16});
    reject_split({.storage = 25});
    reject_split({.fixed = true}); // Fixed split disagrees with channel 1.
    // The actual LSB section is 320 bytes per segment. Keep NAVI, total
    // length and checksums valid while moving only the MSB/LSB boundary.
    for (unsigned size : {0U, 319U, 321U, 4095U})
        reject_split({.declared_low_bytes = size});

    // The second segment ends immediately before the five-byte NAVI.
    // Flip its data or checksum after successfully decoding the first one.
    auto bytes = split_frame({.band_crc = 2});
    for (unsigned from_end : {6u, 8u, 328u, 330u}) {
        bytes[bytes.size() - from_end] ^= 1;
        const auto broken = decode_frame(bytes);
        CHECK(!broken && broken.signals.empty());
        CHECK(broken.error == (from_end < 328 ? "dts_xll_lsb_crc" : "dts_xll_msb_crc"));
        bytes[bytes.size() - from_end] ^= 1;
    }
}

// A mono 24-bit Rice signal, optionally preceded by sixteen 16-bit
// first differences in reversed channel order. Each set reuses its
// own coding parameters at the boundary between the two segments.
Bytes channel_sets(bool pair, unsigned mono_rate_code = 12) {
    Bytes data;
    const auto append = [&](const Bits& bits) {
        data.insert(data.end(), bits.data.begin(), bits.data.end());
    };
    if (pair) {
        Bits a;
        a.put(10, 29); a.put(4, 15); a.put(16, 0xffff);
        a.put(5, 15); a.put(5, 15); a.put(4, 12);
        a.put(5, 0); a.put(1, 1);
        for (unsigned ch = 0; ch < 16; ++ch) a.put(4, 15 - ch);
        a.put(8, 0); // All pair gains zero.
        for (unsigned ch = 0; ch < 16; ++ch) a.put(4, 0);
        for (unsigned ch = 0; ch < 16; ++ch) a.put(2, 1);
        a.crc();
        append(a);
    }
    Bits b;
    b.put(10, 7); b.put(4, 0); b.put(1, 1);
    b.put(5, 23); b.put(5, 23); b.put(4, mono_rate_code);
    b.put(12, 0); // Independent mono with no prediction.
    b.crc();
    append(b);
    Bits navi;
    const auto segment = [&](const Bits& bits) {
        navi.put(12, static_cast<unsigned>(bits.data.size() - 1));
        append(bits);
    };
    for (unsigned index = 0; index < 2; ++index) {
        if (pair) {
            Bits linear;
            if (index) linear.put(1, 1);
            else {
                linear.put(2, 2);
                linear.put(5, 0); linear.put(5, 5); // 6-bit signed residuals.
            }
            for (unsigned ch = 0; ch < 16; ++ch)
                for (unsigned i = 0; i < 256; ++i) linear.put(6, 2 * (16 - ch));
            segment(linear);
        }
        Bits rice;
        if (index) rice.put(1, 1);
        else {
            rice.put(2, 3);
            rice.put(5, 0); rice.put(5, 18);
        }
        for (unsigned i = 0; i < 256; ++i) {
            rice.put(1, 1);
            rice.put(18, (i % 2 == pair) ? 262143 : 131072);
        }
        segment(rice);
    }
    navi.crc();
    append(navi);
    return data;
}

Bytes common_header(unsigned sets, unsigned segment_exponent, unsigned bytes, unsigned band_crc = 0,
                    unsigned mask_bits = 1) {
    const unsigned size = 16 + (4 - bytes % 4) % 4;
    Bits header;
    header.put(32, 0x41a29547); header.put(4, 0); header.put(8, size - 1);
    header.put(5, 15); header.put(16, bytes + size - 1);
    header.put(4, sets - 1); header.put(4, 1); header.put(4, segment_exponent);
    header.put(5, 11); header.put(2, band_crc); header.put(1, 0); header.put(5, mask_bits - 1);
    header.data.resize(size - 2);
    header.crc(4);
    return header.data;
}

#ifdef OOA_TEST_DTS
// TS 102 114 §8.3. Replace the unmapped 8-byte subheader of the
// two-channel fixture with direct L/R. Move the two 12-bit NAVI lengths
// and their CRC ahead of the residuals, leaving both segments intact.
Bytes psr_stereo(std::span<const std::uint8_t> chunk) {
    CHECK(chunk.size() == 8 + 1026 + 1025 + 5);
    Bits set;
    set.put(10, 11); set.put(4, 1); set.put(2, 3);
    set.put(5, 15); set.put(5, 15); set.put(4, 12); set.put(4, 0);
    set.put(4, 0xb); set.put(11, 6); set.put(13, 0);
    set.data.resize(10);
    set.crc();
    set.data.insert(set.data.end(), chunk.end() - 5, chunk.end());
    set.data.insert(set.data.end(), chunk.begin() + 8, chunk.end() - 5);
    auto xll = common_header(1, 8, static_cast<unsigned>(set.data.size()), 0, 11);
    xll.insert(xll.end(), set.data.begin(), set.data.end());
    return dts_fixture::wrap_xll(xll, 2, 16);
}
#endif

// Verify the two unprocessed signals behind the TS 103 584 comparison.
// Read through each object's binding so a waveform swap also fails here.
void psr_waveforms() {
    const auto bytes = dts_uhd_fixture::psr();
    std::span<const std::uint8_t> input{bytes};
    DtsUhdDirectoryProbe probe;
    DtsUhdSceneDecoder decoder;
#ifdef OOA_TEST_DTS
    DtsDecoder stereo;
#endif
    for (unsigned step = 0; step < 240; ++step) {
        const auto unit = probe.probe_frame(input, true);
        CHECK(unit.status == DtsProbeStatus::frame_ready && unit.consumed_bytes <= input.size());
        const auto decoded = decoder.decode(unit.frame, 1, step * 512);
        CHECK(decoded && decoded.waveform_count == 2);
#ifdef OOA_TEST_DTS
        CHECK(unit.frame.audio.size() == 2 && unit.frame.audio[1].id == 0x41);
        const auto reference = stereo.decode(psr_stereo(unit.frame.audio[1].bytes));
        CHECK(reference && reference.profile == DtsPcmProfile::hd_ma && !reference.compatibility_fallback);
        CHECK(reference.channels == 2 && reference.frames == 512);
#endif
        const auto& elements = decoded.frame->data().elements;
        for (unsigned id : {7u, 11u}) {
            const auto it = std::ranges::find(elements, ElementId{1 + 256 * id}, &SceneElement::id);
            CHECK(it != elements.end());
            const auto signal = std::get<MonoObject>(it->content).signal;
            const auto* plane = decoded.frame->plane(signal);
            CHECK(plane && plane->samples.size() == 512);
            for (unsigned n = 0; n < 512; ++n) {
                const int t = static_cast<int>((step % 24) * 512 + n);
                const int magnitude = (id == 7 ? 9000 : 3000) + t;
                const int sample = (t & (id == 7 ? 2 : 1)) ? -magnitude : magnitude;
                CHECK(plane->samples[n] == sample / 32768.0f);
#ifdef OOA_TEST_DTS
                CHECK(plane->samples[n] == reference.pcm[2 * n + (id == 7 ? 1 : 0)]);
#endif
            }
        }
        input = input.subspan(unit.consumed_bytes);
    }
    CHECK(input.empty());
}

void multi_set_navigation() {
    const auto one = channel_sets(false);
    auto two = channel_sets(true);
    const auto header = common_header(3, 8, static_cast<unsigned>(one.size() + two.size()));
    const std::vector<Audio> chunks{{0, 0x40, header}, {90, 0x41, one}, {1, 0, {}}, {7, 0x42, two}};
    const auto result = decode(chunks);
    CHECK(result && result.frames == 512 && result.signals.size() == 18);
    // The smoothed directory owes three sets. The NULL entry contributes
    // no samples or bytes, while the last chunk carries two sets.
    Bytes payload;
    for (const auto& chunk : chunks)
        payload.insert(payload.end(), chunk.bytes.begin(), chunk.bytes.end());
    const auto smoothed = decode_frame(uhd_fixture::frame(true, {}, chunks, false, 512, 2, 0,
        {uhd_fixture::Presentation{}}, false, false, uhd_fixture::Pbr{std::move(payload), 0}));
    CHECK(smoothed && smoothed.signals.size() == result.signals.size());
    for (unsigned index = 0; index < 18; ++index) {
        const auto& signal = result.signals[index];
        CHECK(signal.pcm == smoothed.signals[index].pcm);
        CHECK(signal.chunk_index == (index == 0 ? 90 : 7));
        CHECK(signal.channel_index == (index == 0 ? 0 : index - 1));
        CHECK(signal.pcm.size() == 512);
        for (unsigned i = 0; i < 512; ++i) {
            if (index == 0 || index == 17) {
                const bool negative = (i % 2 == (index == 17));
                CHECK(signal.pcm[i] == (negative ? -1.0f / 64 : 1.0f / 128));
            } else {
                CHECK(signal.pcm[i] == static_cast<float>(index * (i + 1)) / 32768);
            }
        }
    }

    const auto packet = uhd_fixture::frame(true, {}, chunks);
    CHECK(dts::UhdFramer{}.probe(packet, true).consumed_bytes == packet.size());
    // Only the final set in the 0x42 chunk switches to 44.1 kHz.
    // Its CRC and the two earlier 48 kHz sets remain valid.
    auto wrong = chunks;
    wrong.back().bytes = channel_sets(true, 6);
    const auto changed = uhd_fixture::frame(true, {}, wrong);
    CHECK(dts::UhdFramer{}.probe(changed, true).error == "invalid_dts_uhd_xll_set_rate");
    const auto decoded = decode_frame(changed);
    CHECK(!decoded && decoded.error == "unsupported_dts_xll_set" && decoded.signals.empty());

    // Keep all audio bytes in place. The last CRC byte of the first
    // subheader now belongs to the next chunk, so it cannot be borrowed.
    auto short_set = chunks;
    short_set[1].bytes.resize(7);
    short_set.back().bytes.insert(short_set.back().bytes.begin(), one.begin() + 7, one.end());
    const auto split = uhd_fixture::frame(true, {}, short_set);
    CHECK(dts::UhdFramer{}.probe(split, true).error == "invalid_dts_xll_set_size");

    // A failure in the final channel set also invalidates earlier signals.
    two[31] ^= 1; // Second sub-header.
    reject({{0, 0x40, header}, {90, 0x41, one}, {7, 0x42, two}});
    two[31] ^= 1;
    two.back() ^= 1; // Shared NAVI.
    reject({{0, 0x40, header}, {90, 0x41, one}, {7, 0x42, two}});
}

// Only rates above 48 kHz allow 512 samples per segment. In both
// segments the last position carries a full-scale hybrid Rice outlier.
void long_segments() {
    Bits set, navi;
    set.put(10, 7); set.put(4, 0); set.put(1, 1);
    set.put(5, 23); set.put(5, 23); set.put(4, 13); set.put(12, 0);
    set.crc();
    for (unsigned index = 0; index < 2; ++index) {
        Bits segment;
        if (index) segment.put(1, 1);
        else {
            segment.put(3, 0b011); segment.put(5, 23); segment.put(10, 0);
        }
        segment.put(9, 1); segment.put(9, 511);
        for (unsigned i = 0; i < 511; ++i) segment.put(1, 1);
        segment.put(24, index ? 0xfffffe : 0xffffff);
        navi.put(12, static_cast<unsigned>(segment.data.size() - 1));
        set.data.insert(set.data.end(), segment.data.begin(), segment.data.end());
    }
    navi.crc();
    set.data.insert(set.data.end(), navi.data.begin(), navi.data.end());
    const auto header = common_header(1, 9, static_cast<unsigned>(set.data.size()));
    DtsUhdDirectory frame;
    frame.clock_rate = 48000;
    frame.frame_duration = 512;
    frame.sample_rate = 96000;
    frame.samples = 1024;
    frame.audio = {{0, 0x40, header}, {1, 0x41, set.data}};
    const auto result = decode_dts_uhd_xll(frame);
    CHECK(result && result.sample_rate == 96000 && result.signals.size() == 1);
    const auto& plane = result.signals[0].pcm;
    CHECK(plane.size() == 1024);
    for (unsigned i = 0; i < plane.size(); ++i)
        CHECK(plane[i] == (i == 511 ? -1.0f : i == 1023 ? 8388607.0f / 8388608 : 0.0f));
}

// One 0x42 chunk, two mono sets and two segments per band. A low-band
// impulse immediately before the segment boundary and a high-band impulse
// just after it must emerge on different channels without a filter reset.
Bytes paired_bands(unsigned second_bits = 24, bool extra_bands = false) {
    Bytes payload;
    for (unsigned bits : {24u, second_bits}) {
        Bits set;
        set.put(10, 9); set.put(4, 0); set.put(1, 1);
        set.put(5, bits - 1); set.put(5, 23); set.put(4, 14); // 192 kHz
        set.put(5, 0); set.put(1, extra_bands);
        set.put(7, 0); set.put(9, 0); // Both bands direct, all bits retained.
        set.data.resize(8);
        set.crc();
        payload.insert(payload.end(), set.data.begin(), set.data.end());
    }
    Bits navi;
    for (unsigned band : {0u, 1u}) {
        for (unsigned seg : {0u, 1u}) {
            for (unsigned ch : {0u, 1u}) {
                Bits chunk;
                if (seg) chunk.put(1, 1);
                else {
                    chunk.put(2, 2);
                    chunk.put(5, 0); chunk.put(5, 21); // Linear, 22-bit codes.
                }
                for (unsigned i = 0; i < 512; ++i)
                    chunk.put(22, band == ch && seg * 512 + i == 511 + ch ? 1u << 21 : 0);
                if (band && !seg) {
                    chunk.put(5, 31);
                    for (unsigned i = 0; i < 7; ++i) chunk.put(32, 0);
                }
                chunk.crc();
                navi.put(12, static_cast<unsigned>(chunk.data.size() - 1));
                payload.insert(payload.end(), chunk.data.begin(), chunk.data.end());
            }
        }
    }
    navi.crc();
    payload.insert(payload.end(), navi.data.begin(), navi.data.end());
    const auto header = common_header(2, 9, static_cast<unsigned>(payload.size()), 3);
    return uhd_fixture::frame(true, {}, {{2, 0x40, header}, {5, 0x42, payload}}, false, 512, 2, 2);
}

void dual_band_navigation() {
    auto bytes = paired_bands();
    const auto out = decode_frame(bytes);
    CHECK(out && out.frames == 2048 && out.sample_rate == 192000 && out.signals.size() == 2);
    // Q23 probes from the independent XLL impulse responses in
    // dts_xll_synthesis_tests.cpp. Each nonzero response lasts 16 samples.
    for (unsigned ch = 0; ch < 2; ++ch) {
        const auto& signal = out.signals[ch];
        CHECK(signal.chunk_index == 5 && signal.channel_index == ch && signal.pcm.size() == 2048);
        const auto first = 2 * (511 + ch);
        for (unsigned i = 0; i < signal.pcm.size(); ++i)
            if (i < first || i >= first + 16) CHECK(signal.pcm[i] == 0);
        CHECK(signal.pcm[first] * 8388608 == (ch ? 62064 : -609));
        CHECK(signal.pcm[first + 13] * 8388608 == (ch ? 753 : 1046855));
        CHECK(signal.pcm[first + 15] * 8388608 == (ch ? 304 : 124127));
    }
    // The upper channel alone exceeds 16-bit precision after synthesis.
    const auto narrow = decode_frame(paired_bands(16));
    CHECK(!narrow && narrow.error == "dts_xll_pcm_range" && narrow.signals.empty());
    CHECK(decode_frame(paired_bands(24, true)).error == "unsupported_dts_xll_bands");
    bytes[bytes.size() - 15] ^= 1; // Last high-band CRC just before the 14-byte NAVI.
    const auto corrupt = decode_frame(bytes);
    CHECK(!corrupt && corrupt.error == "dts_xll_band_crc" && corrupt.signals.empty());
}

void boundaries() {
    auto [header, payload] = dts_uhd_fixture::xll();
    DtsUhdDirectory frame;
    frame.audio = {{1, 0x41, payload}};
    CHECK(decode_dts_uhd_xll(frame).error == "missing_dts_uhd_xll_header");
    frame.audio[0].id = 1; // ACE is a different audio codec.
    CHECK(decode_dts_uhd_xll(frame).error == "unsupported_dts_uhd_audio_codec");
    reject({{2, 0, {}}, {0, 0x40, header}, {1, 0x41, payload}}); // Header must come first.
    reject({{0, 0x40, header}, {1, 0, {}}}); // A NULL slot cannot supply the declared set.
    reject({{0, 0x40, header}, {1, 0x43, payload}}); // Reserved ID with a valid set payload.
    reject({{0, 0x40, header}, {1, 0x42, payload}}); // Set count.
    reject({{0, 0x40, header}, {1, 0x41, payload}}, 1024);
    header.back() ^= 1;
    reject({{0, 0x40, header}, {1, 0x41, payload}});
    header.back() ^= 1;
    auto shorter = payload;
    shorter.pop_back();
    reject({{0, 0x40, header}, {1, 0x41, shorter}});

    // Recompute sub-header CRCs to exercise the actual signal contract.
    const auto invalid_set = [&](unsigned byte, std::uint8_t mask) {
        auto data = payload;
        Bits sub{{data.begin(), data.begin() + 6}};
        sub.data[byte] ^= mask;
        sub.crc();
        std::copy(sub.data.begin(), sub.data.end(), data.begin());
        reject({{0, 0x40, header}, {1, 0x41, data}});
    };
    invalid_set(1, 1);    // One signal requires a lossy core.
    invalid_set(3, 0x28); // 44.1 kHz set under a 48 kHz directory.
    invalid_set(4, 0x20); // Speaker mapping coefficients.

    // Preserve the combined data size while shifting a segment boundary.
    // A truncated segment must never borrow bytes from the following one.
    Bits navi;
    navi.put(12, 1024); navi.put(12, 1025); navi.crc();
    std::copy(navi.data.begin(), navi.data.end(), payload.end() - 5);
    reject({{0, 0x40, header}, {1, 0x41, payload}});
}
} // namespace

int main() try {
    independent_planes();
    psr_waveforms();
    split_planes();
    multi_set_navigation();
    long_segments();
    dual_band_navigation();
    boundaries();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
