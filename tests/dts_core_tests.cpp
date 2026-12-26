// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa;
using dts::CoreDecoder;
using namespace dts_fixture;
using enum SpeakerRole;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void history() {
    CoreDecoder decoder;
    auto bytes = core();
    const auto cold = decoder.decode(bytes);
    CHECK(cold && cold.profile == DtsPcmProfile::core && cold.sample_rate == 48000 && cold.frames == 512);
    CHECK(cold.speakers == std::vector<SpeakerRole>({front_left, front_right}));
    const auto warm = decoder.decode(bytes);
    CHECK(warm && warm.pcm != cold.pcm);
    CHECK(decoder.decode(bytes).pcm == warm.pcm);
    // One 512-sample frame of silence flushes the bank.
    auto silence = core(192, false, 0);
    const auto tail = decoder.decode(silence);
    CHECK(tail && std::ranges::any_of(tail.pcm, [](float x) { return x != 0; }));
    CHECK(decoder.decode(bytes).pcm == cold.pcm);

    // libdcaenc flushes the filter bank with a full window marked FTYPE=0, SHORT=31.
    silence[4] &= 0x7f;
    const auto flush = decoder.decode(silence);
    CHECK(flush && flush.frames == 512 && !flush.core_padding_samples && flush.pcm == tail.pcm);
    decoder.reset();
    for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
    CHECK(decoder.decode(bytes).pcm == cold.pcm);

    const auto changed = decoder.decode(core(192, true));
    CHECK(!changed && changed.failure == DtsDecodeFailure::unsupported);
    decoder.reset();
    const auto surround = decoder.decode(core(192, true));
    CHECK(surround && surround.channels == 6);
    CHECK(surround.speakers == std::vector<SpeakerRole>({front_left, front_right, centre, lfe,
                                                         surround_left, surround_right}));
    constexpr std::array<float, 6> factors{2, 3, 1, 0, 4, 5};
    float peak = 0, sub = 0;
    for (unsigned i = 0; i < 512; ++i) {
        auto row = surround.pcm.data() + i * 6;
        peak = std::max(peak, std::abs(row[2]));
        sub = std::max(sub, std::abs(row[3]));
        for (unsigned ch = 0; ch < 6; ++ch) {
            if (ch != 3) CHECK(std::abs(row[ch] - factors[ch] * row[2]) < 0.0001f);
        }
    }
    CHECK(peak > 0.1f && peak < 0.2f && sub > 0.001f && sub < 0.01f);
}

void termination() {
    // The transport still codes eight samples per subband. A complete
    // 128-block frame contains the same prefix as every shorter window.
    for (const bool surround : {false, true}) {
        const auto make = [&](unsigned blocks, unsigned pad) {
            return core(1280, surround, 13, 13, true, {blocks, pad});
        };
        const auto reference = CoreDecoder{}.decode(make(128, 0));
        CHECK(reference && reference.frames == 4096);
        for (unsigned n = 6; n <= 128; ++n) {
            const auto pad = 1 + n % 31;
            const auto tail = CoreDecoder{}.decode(make(n, pad));
            CHECK(tail && tail.frames == n * 32 + pad && tail.speakers == reference.speakers);
            CHECK(tail.pcm.size() == tail.frames * tail.channels);
            const auto boundary = tail.pcm.begin() + n * 32 * tail.channels;
            CHECK(std::equal(tail.pcm.begin(), boundary, reference.pcm.begin()));
            CHECK(std::all_of(boundary, tail.pcm.end(), [](float sample) { return sample == 0; }));
        }
    }
    // Two consecutive termination AUs carry the same alternating samples
    // as one ordinary frame. Neither coded fill nor padding enters the QMF.
    CoreDecoder reader;
    const auto first = reader.decode(core(192, false, 16, 13, false, {10, 31}));
    const auto last = reader.decode(core(192, false, 16, 13, false, {6, 1}));
    const auto normal = CoreDecoder{}.decode(core());
    CHECK(first && last && first.frames == 351 && last.frames == 193);
    CHECK(std::equal(last.pcm.begin(), last.pcm.end() - 2, normal.pcm.begin() + 640));
    auto bad = core(192, false, 16, 13, false, {10, 1});
    bad[5] += 4; // Eleven blocks declared, two valid samples in the last group.
    CHECK(CoreDecoder{}.decode(bad).failure == DtsDecodeFailure::corrupt);
    bad = core();
    bad[25] |= 4; // Nonzero PSC in the first subframe.
    CHECK(CoreDecoder{}.decode(bad).failure == DtsDecodeFailure::corrupt);
}

// Tables 6-17, 6-1 and 6-21. Only the extension boundary is consumed
// for compatible playback. The payload after each header is opaque.
Bytes extended(unsigned id, unsigned offset = 168, bool legacy = false) {
    constexpr unsigned size = 128;
    auto data = core(offset + size, true);
    data[10] |= static_cast<std::uint8_t>((id << 5) | 0x10);
    Bits header;
    if (id == 0) {
        header.put(32, 0x5a5a5a5a);
        header.put(10, legacy ? size : size - 1); header.put(4, 1);
    } else if (id == 2) {
        header.put(32, 0x1d95f262);
        header.put(12, size - 1); header.put(4, 1);
    } else {
        header.put(32, 0x47004a03);
        header.put(6, 10); header.put(1, 0); header.put(5, 10);
        header.put(2, 0); header.put(14, size - 11 - 1);
        header.put(11, 0x627); header.put(1, 0);
        header.crc(4);
    }
    std::ranges::copy(header.data, data.begin() + offset);
    return data;
}

void compatible_mix() {
    CoreDecoder decoder, reference;
    for (auto frame : {extended(0), extended(0, 168, true), extended(2), extended(6), core(192, true)}) {
        const auto expected = reference.decode(core(192, true));
        const auto result = decoder.decode(frame);
        CHECK(result && result.profile == DtsPcmProfile::core && !result.compatibility_fallback);
        CHECK(result.sample_rate == 48000 && result.frames == 512 && result.channels == 6);
        CHECK(result.speakers == expected.speakers && result.pcm == expected.pcm);
    }

    auto frame = extended(0);
    const auto hd = exss(8, 24, true, true, 512, true, Heights::original);
    frame.insert(frame.end(), hd.begin(), hd.end());
    CHECK(CoreDecoder{}.decode(frame).pcm == CoreDecoder{}.decode(core(192, true)).pcm);
    for (auto target : {CoreDecoder::Output::xll, CoreDecoder::Output::objects, CoreDecoder::Output::fixed_heights}) {
        const auto result = CoreDecoder{target}.decode(frame);
        CHECK(!result && result.failure == DtsDecodeFailure::unsupported);
    }
}

void extension_boundaries() {
    for (unsigned id : {0u, 2u, 6u}) {
        auto frame = extended(id);
        frame[168 + 5] ^= 0x80; // Broken end distance or XXCH header CRC.
        CHECK(CoreDecoder{}.decode(frame).failure == DtsDecodeFailure::corrupt);

        // An aligned sync alias in the second block's linear samples has
        // the wrong length/CRC. Its samples must survive in the Core.
        frame = extended(id);
        std::copy_n(frame.begin() + 168, 4, frame.begin() + 124);
        const auto decoded = CoreDecoder{}.decode(frame);
        frame[10] &= 0x0f;
        CHECK(decoded && decoded.pcm == CoreDecoder{}.decode(frame).pcm);

        // A real boundary at that position would put the final DSYNC in
        // extension data. Even a decodable sample sequence must stop there.
        auto overlap = extended(id, 124);
        CHECK(CoreDecoder{}.decode(overlap).failure == DtsDecodeFailure::corrupt);
        overlap[10] &= 0x0f;
        CHECK(CoreDecoder{}.decode(overlap));
    }
    auto reserved = extended(0);
    reserved[10] |= 0x20;
    CHECK(CoreDecoder{}.decode(reserved).failure == DtsDecodeFailure::unsupported);
    // Even a length that points to FSIZE can occur in the primary samples.
    auto alias = extended(0);
    std::copy_n(alias.begin() + 168, 4, alias.begin() + 124);
    alias[128] = 171 >> 2;
    alias[129] = 0xc4;
    const auto output = CoreDecoder{}.decode(alias);
    alias[10] &= 0x0f;
    CHECK(output && output.pcm == CoreDecoder{}.decode(alias).pcm);
}

void reject() {
    auto invalid = core();
    invalid[47] ^= 1; // First DSYNC, complete declared frame.
    CoreDecoder decoder;
    const auto broken = decoder.decode(invalid);
    CHECK(!broken && broken.failure == DtsDecodeFailure::corrupt);
    CHECK(!decoder.decode(core()));
    decoder.reset();
    auto ordinary = core();
    const auto extension = exss(2, 16, true);
    ordinary.insert(ordinary.end(), extension.begin(), extension.end());
    CHECK(decoder.decode(ordinary).pcm == CoreDecoder{}.decode(core()).pcm);
    decoder.reset();
    CHECK(!decoder.decode(exss()));
}
} // namespace

int main() {
    history();
    termination();
    compatible_mix();
    extension_boundaries();
    reject();
}
