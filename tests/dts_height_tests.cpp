// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/height.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Data = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// One aligned extension after a four-byte prefix. The XLL channel set
// uses a common zero allocation. CRCs calculated with binascii.crc_hqx.
Data extension() {
    return {
        0xaa, 0xbb, 0xcc, 0xdd,
        0x02, 0x00, 0x08, 0x50, 0x28, 0x4b, 0xfa, 0x71, 0x0d, 0x62, 0x02,
        0xfa, 0x02, 0xdc, 0x13, 0x71, 0x0d, 0xc8, 0x37, 0x3c, 0xf1, 0x02,
        // Full 24-bit channels, no prediction, zero LSB sizes.
        0x03, 0x8f, 0xef, 0x7c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x8a, 0x22,
        // Two 9-bit NAVI entries, 2 bytes then 1 byte of coded data.
        0x00, 0x80, 0x00, 0xd7, 0x04,
        0x80, 0x00, 0x80, 0, 0, 0
    };
}

DtsHdAsset asset() {
    DtsHdAsset a;
    a.xll.channel_sets = 2;
    a.xll.direct_speaker_mask = 0x7a7;
    a.xll.segments = 2;
    a.xll.samples_per_segment = 256;
    a.xll.segment_size_bits = 9;
    a.xll.scalable_lsb = true;
    a.xll.aligned_tail_offset = 4;
    a.xll.aligned_tail_bytes = 48;
    a.xll.aligned_tail_word = 0x02000850;
    return a;
}

void reject(const DtsHdAsset& a, const Data& data) {
    const auto result = dts::decode_height(a, data);
    CHECK(!result.present && !result.error.empty());
}

void boundaries() {
    auto a = asset();
    auto data = extension();
    const auto valid = dts::decode_height(a, data);
    CHECK(valid.present && valid.error.empty());
    // A sync pattern inside an earlier band cannot activate a height set.
    auto absent = dts::decode_height({}, data);
    CHECK(!absent.present && absent.error.empty());
    for (unsigned n = 4; n < 48; ++n) {
        a.xll.aligned_tail_bytes = n;
        reject(a, data); // Bytes beyond the declared XLL frame remain readable.
    }
    a = asset();
    data.pop_back();
    reject(a, data);
    data = extension();
    data.back() = 1;
    reject(a, data);
    data = extension();
    for (unsigned index : {23U, 39U, 44U}) { // Envelope, channel set and NAVI.
        data[index] ^= 1;
        reject(a, data);
        data[index] ^= 1;
    }
    data[46] = 0xc1; data[47] = 0xf2; // Rice k=31, quotient 2 exceeds a 32-bit code.
    reject(a, data);
}

void damaged_fields_with_valid_crc() {
    // Replace the field and its checksum together. The signal binding,
    // residual mask, LSB split and segment extents must still be validated.
    auto replace = [](unsigned offset, const Data& replacement) {
        auto data = extension();
        std::copy(replacement.begin(), replacement.end(), data.begin() + offset);
        reject(asset(), data);
    };
    replace(22, {0x31, 0x5c, 0x37});
    replace(28, {0xaf, 0x7c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xce, 0xf7});
    replace(34, {0x04, 0, 0, 0, 0, 0x03, 0x24});
    replace(26, {0x02, 0x4f, 0xef, 0x7c, 0, 0, 0, 0, 0x31, 0x0b}); // Missing LSB fields.
    replace(41, {0x00, 0x00, 0x40, 0x84, 0x58}); // First segment too short.
    replace(41, {0x00, 0xfc, 0xc0, 0x43, 0x7c}); // Outside this XLL frame.
    replace(41, {0x00, 0x80, 0x80, 0x46, 0x8c}); // Extends into trailer.
    replace(41, {0x00, 0x80, 0x20, 0xf3, 0x66}); // Nonzero NAVI alignment.
}

void reordered_channels() {
    auto a = asset();
    a.xll.segments = 4;
    a.xll.samples_per_segment = 128;
    a.xll.scalable_lsb = false;
    auto data = extension();
    data.resize(26);
    data.insert(data.end(), {
        0x02, 0x8f, 0xef, 0x7c, 0x07, 0x84, 0, 0, 0, 0x56, 0x3e, // Order 3,2,0,1.
        0x00, 0x80, 0x00, 0x00, 0x00, 0xcc, 0x34,
        0x80, 0, 0x80, 0x80, 0x80, 0, 0, 0
    });
    CHECK(dts::decode_height(a, data).present);
    data[30] = 0x05; data[31] = 0xb4; // Order 1,2,3,1.
    data[35] = 0x3e; data[36] = 0x54;
    reject(a, data);
}

void split_precision() {
    // TS 102 114 §§8.5.2.5, 8.6.1. Each high part starts with one
    // signed impulse. Only the high part passes through the integrator.
    auto a = asset();
    auto data = extension();
    data.resize(26);
    auto append = [&](const dts_fixture::Bits& b) {
        data.insert(data.end(), b.data.begin(), b.data.end());
    };
    dts_fixture::Bits header, navi;
    header.put(10, 14); header.put(4, 3); header.put(4, 15);
    header.put(5, 15); header.put(5, 23); header.put(4, 12); // 16 in 24, 48 kHz.
    header.put(6, 0); header.put(16, 0); header.put(8, 0x55); // Fixed order 1.
    header.put(9, 192); header.put(16, 0x0123); header.put(16, 0);
    header.crc();
    append(header);
    navi.put(9, 449); navi.put(9, 448); // 256 high + 192 low bytes, plus parameters.
    navi.crc();
    append(navi);
    for (unsigned block = 0; block < 2; ++block) {
        dts_fixture::Bits high, low;
        if (block) high.put(1, 1); // Reuse common two-bit linear codes.
        else {
            high.put(2, 2); high.put(5, 0); high.put(5, 1);
        }
        for (unsigned ch = 0; ch < 4; ++ch) {
            const unsigned impulse = ch % 2 ? 1 : 2; // -1 or +1.
            for (unsigned i = 0; i < 256; ++i) {
                high.put(2, block || i ? 0 : impulse);
                low.put(ch, i + block);
            }
        }
        append(high);
        append(low);
    }
    data.resize(data.size() + 3);
    a.xll.aligned_tail_bytes = data.size() - a.xll.aligned_tail_offset;
    const auto result = dts::decode_height(a, data);
    CHECK(result.present);
    for (unsigned ch = 0; ch < 4; ++ch) {
        const int scale = 1 << ch;
        const int base = ch % 2 ? -scale : scale;
        for (unsigned i = 0; i < 512; ++i) {
            const int low = static_cast<int>(i + i / 256) % scale;
            CHECK(result.pcm[ch][i] == (base + low) * 256);
        }
    }
}

void adaptive_prediction() {
    auto a = asset();
    a.xll.scalable_lsb = false;
    a.xll.aligned_tail_bytes = 56;
    // A Q16 unit impulse through a first-order predictor yields exactly
    // the negative of its reflection coefficient at the second sample.
    auto frame = [](const std::array<unsigned, 4>& codes) {
        auto data = extension();
        data.resize(26);
        dts_fixture::Bits header;
        header.put(10, 12); header.put(4, 3); header.put(4, 15);
        header.put(5, 23); header.put(5, 23); header.put(4, 12);
        header.put(6, 0); header.put(16, 0x1111);
        for (auto code : codes) header.put(8, code);
        header.crc();
        data.insert(data.end(), header.data.begin(), header.data.end());
        data.insert(data.end(), {
            0x05, 0x00, 0x00, 0x27, 0x6c, // 11-byte and 1-byte segments.
            0xa4, 0x04, 0, 0, 0x80, 0, 0x10, 0, 2, 0, 0, // Four +65536 impulses.
            0x40, 0, 0, 0, 0 // Fresh common linear parameters, zero residuals.
        });
        return data;
    };
    // Positive indices 0..127 from TS 102 114 V1.6.1 §8.5.4 p.145.
    // FNV-1a over the numeric entries, one multiply per coefficient.
    std::uint32_t checksum = 2166136261U;
    for (unsigned i = 0; i < 256; i += 8) {
        const auto result = dts::decode_height(a, frame({i, i + 2, i + 4, i + 6}));
        CHECK(result.present);
        for (const auto& plane : result.pcm) {
            CHECK(plane[0] == 65536 && plane[1] <= 0);
            checksum = (checksum ^ static_cast<unsigned>(-plane[1])) * 16777619U;
        }
    }
    CHECK(checksum == 0xb789737cU);
    const auto bipolar = dts::decode_height(a, frame({2, 3, 128, 253}));
    CHECK(bipolar.present);
    CHECK(bipolar.pcm[0][1] == -3070 && bipolar.pcm[1][1] == 5110);
    CHECK(bipolar.pcm[2][1] == -63250 && bipolar.pcm[3][1] == 65491);
    auto truncated = frame({2, 3, 128, 253});
    truncated[truncated.size() - 5] = 0x80; // Reuse requires four more 18-bit codes.
    reject(a, truncated);
    reject(a, frame({2, 3, 128, 255})); // -128 is outside the quantizer.
}

void hybrid_rice_and_fixed_prediction() {
    auto a = asset();
    a.xll.scalable_lsb = false;
    auto data = extension();
    data.resize(26);
    data.insert(data.end(), {
        // Order 2,0,3,1. Pair gains +4/8 and -4/8. Fixed orders 1,2,3,0.
        0x03, 0x0f, 0xef, 0x7c, 0x06, 0x36, 0x22, 0x1c, 0x00, 0x01, 0xb0, 0x0b, 0x3c,
        0x37, 0x18, 0xc0, 0xdf, 0x3f // NAVI: 111 and 100 bytes.
    });
    dts_fixture::Bits first, second;
    first.put(1, 0); // Independent coding parameters.
    for (int ch = 0; ch < 3; ++ch) first.put(7, 0x63); // Hybrid, 4-bit outliers.
    first.put(1, 0); // Linear fourth channel.
    for (int ch = 0; ch < 4; ++ch) first.put(10, 0); // Zero allocation.
    second.put(1, 1); // Reuse all parameters across the segment boundary.
    for (unsigned value : {3U, 1U, 1U}) {
        first.put(8, 1); first.put(8, 0); first.put(4, 2 * value);
        second.put(8, 0);
        for (int i = 1; i < 256; ++i) first.put(1, 1);
        for (int i = 0; i < 256; ++i) second.put(1, 1);
    }
    data.insert(data.end(), first.data.begin(), first.data.end());
    data.insert(data.end(), second.data.begin(), second.data.end());
    data.resize(data.size() + 5);
    a.xll.aligned_tail_bytes = data.size() - a.xll.aligned_tail_offset;
    const auto result = dts::decode_height(a, data);
    CHECK(result.present);
    for (unsigned i = 0; i < 512; ++i) {
        const auto n = static_cast<int>(i) + 1;
        const auto triangle = n * (n + 1) / 2;
        CHECK(result.pcm[0][i] == n + 2 && result.pcm[1][i] == -triangle / 2);
        CHECK(result.pcm[2][i] == 3 && result.pcm[3][i] == triangle);
    }
    data[44 + 110] &= 0xfe; // Last unary stop bit. Segment two must stay unread.
    reject(a, data);
}
} // namespace

int main() try {
    boundaries();
    damaged_fields_with_valid_crc();
    reordered_channels();
    split_precision();
    adaptive_prediction();
    hybrid_rice_and_fixed_prediction();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
