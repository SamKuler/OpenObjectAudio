// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_probe.hpp>
#include "../src/dts/hd_layout.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Data = std::vector<std::uint8_t>;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

void put(Data& data, unsigned offset, unsigned width, unsigned value) {
    for (unsigned i = 0; i < width; ++i) {
        auto& byte = data.at((offset + i) / 8);
        const unsigned mask = 128U >> ((offset + i) % 8);
        byte = static_cast<std::uint8_t>((value >> (width - i - 1)) & 1U ? byte | mask : byte & ~mask);
    }
}

// 48 kHz stereo, 768 kbit/s, 512 samples. The body is opaque and includes
// two false syncwords to check that only the declared size advances the cursor.
Data core(unsigned size = 1024) {
    Data data{0x7f, 0xfe, 0x80, 0x01, 0xfc, 0x3c, 0x3f, 0xf0, 0xb5, 0xe0, 0x01, 0x38,
              0x00, 0x03, 0x64, 0x58, 0x20, 0x25, 0x7f, 0xfe, 0x80, 0x01};
    put(data, 46, 14, size - 1);
    for (auto i = data.size(); i < size; ++i)
        data.push_back(static_cast<std::uint8_t>(i * 83 + 5));
    return data;
}

Data pack(Bytes data, DtsPacking packing) {
    if (packing == DtsPacking::be16) return {data.begin(), data.end()};
    const auto width = packing == DtsPacking::le16 ? 16U : 14U;
    Data result;
    for (std::size_t i = 0; i < data.size() * 8; i += width) {
        unsigned word{};
        for (auto bit = i; bit < i + width; ++bit) {
            word <<= 1;
            if (bit / 8 < data.size()) word |= (data[bit / 8] >> (7 - bit % 8)) & 1U;
        }
        if (width == 14 && (word & 0x2000)) word |= 0xc000;
        result.push_back(static_cast<std::uint8_t>(word));
        result.push_back(static_cast<std::uint8_t>(word >> 8));
        if (packing == DtsPacking::be14) std::iter_swap(result.end() - 1, result.end() - 2);
    }
    return result;
}

Data exss(bool large, unsigned header, unsigned size) {
    Data data{0x64, 0x58, 0x20, 0x25, 0x77, 0x80};
    data.resize(size, 0xab);
    put(data, 42, 1, large);
    put(data, 43, large ? 12 : 8, header - 1);
    put(data, large ? 55 : 51, large ? 20 : 16, size - 1);
    return data;
}

void check_prefixes(Bytes frame) {
    for (std::size_t i = 1; i < frame.size(); ++i) {
        const auto partial = probe_dts_frame(frame.first(i));
        CHECK(partial.status == DtsProbeStatus::need_more && partial.error.empty());
        CHECK(partial.required_bytes > i && partial.required_bytes <= frame.size());
        CHECK(!partial.consumed_bytes && partial.frame.bytes.empty());
        const auto truncated = probe_dts_frame(frame.first(i), true);
        CHECK(truncated.status == DtsProbeStatus::error && !truncated.error.empty());
        CHECK(!truncated.consumed_bytes && truncated.frame.bytes.empty());
    }
}

void packing_and_boundaries() {
    const auto extension = exss(false, 28, 137);
    check_prefixes(extension);
    for (auto packing : {DtsPacking::be16, DtsPacking::le16, DtsPacking::be14, DtsPacking::le14}) {
        for (unsigned count : {96U, 97U, 98U, 99U, 100U, 101U, 102U, 1024U, 16384U}) {
            const auto logical = core(count);
            auto stream = pack(logical, packing);
            const auto size = stream.size();
            if (count == 1024) {
                CHECK(size == ((packing == DtsPacking::be14 || packing == DtsPacking::le14) ? 1172 : 1024));
                check_prefixes(stream);
            }
            stream.insert(stream.end(), extension.begin(), extension.end());
            const auto result = probe_dts_frame(stream);
            CHECK(result.status == DtsProbeStatus::frame_ready && result.consumed_bytes == size);
            const auto& frame = result.frame;
            CHECK(frame.kind == DtsFrameKind::core && frame.packing == packing);
            CHECK(frame.frame_bytes == size && frame.core_bytes == count);
            CHECK(frame.bytes.data() == stream.data() && frame.bytes.size() == size);
            CHECK(frame.sample_rate == 48000 && frame.blocks == 16 && frame.samples == 512);
            CHECK(!frame.termination && frame.short_code == 31 && frame.encoder_version == 7);
            CHECK(frame.audio_mode == 2 && frame.rate_code == 15 && !frame.lfe && !frame.extension_present);
            Data out(count + 1, 0x5a);
            CHECK(!unpack_dts_core(frame, std::span(out).first(count - 1)));
            CHECK(out == Data(count + 1, 0x5a));
            CHECK(unpack_dts_core(frame, out));
            CHECK(std::equal(logical.begin(), logical.end(), out.begin()) && out.back() == 0x5a);

            const auto next = probe_dts_frame(Bytes(stream).subspan(result.consumed_bytes), true);
            CHECK(next.status == DtsProbeStatus::frame_ready && next.consumed_bytes == extension.size());
            CHECK(next.frame.kind == DtsFrameKind::exss && next.frame.exss_index == 2);
            CHECK(!next.frame.large_header && next.frame.header_bytes == 28);
            CHECK(!unpack_dts_core(next.frame, out));
        }
    }
    CHECK(probe_dts_frame({}).status == DtsProbeStatus::need_more);
    CHECK(probe_dts_frame({}, true).status == DtsProbeStatus::end);
}

void declarations() {
    auto data = core();
    put(data, 38, 1, 1); // CPF, with a 16-bit CRC field before FILTS.
    put(data, 105, 4, 8);
    put(data, 60, 6, 9);
    put(data, 66, 4, 8);
    put(data, 70, 5, 29);
    put(data, 80, 3, 6);
    put(data, 83, 1, 1);
    put(data, 85, 2, 2);
    // CRC shifts the matrix flags from bit 98 to bit 114. Their
    // interpretation must survive 14-bit packing and byte swapping.
    put(data, 98, 2, 2);
    put(data, 114, 2, 1);
    for (auto format : {DtsPacking::be16, DtsPacking::le16, DtsPacking::be14, DtsPacking::le14}) {
        const auto wire = pack(data, format);
        const auto result = probe_dts_frame(wire, true);
        CHECK(result.status == DtsProbeStatus::frame_ready);
        const auto flags = dts::core_pair_flags(result.frame);
        CHECK(!flags.sumf && flags.sums);
    }
    for (unsigned blocks : {8U, 16U, 32U, 64U, 128U}) {
        put(data, 39, 7, blocks - 1);
        const auto result = probe_dts_frame(data, true);
        CHECK(result.status == DtsProbeStatus::frame_ready);
        const auto& frame = result.frame;
        CHECK(frame.samples == 32 * blocks && frame.sample_rate == 44100 && frame.rate_code == 29);
        CHECK(frame.audio_mode == 9 && frame.lfe == 2 && frame.encoder_version == 8);
        CHECK(frame.extension_present && frame.extension_id == 6);

        // An aligned termination retains FTYPE even though SHORT reports no deficit.
        put(data, 32, 1, 0);
        const auto aligned = probe_dts_frame(data);
        CHECK(aligned.status == DtsProbeStatus::frame_ready && aligned.frame.termination);
        CHECK(aligned.frame.short_code == 31 && aligned.frame.samples == frame.samples);
        CHECK(aligned.frame.padding_samples() == 0);
        put(data, 32, 1, 1);
    }
    put(data, 32, 6, 17); // Termination, SHORT=17.
    put(data, 39, 7, 5);
    const auto tail = probe_dts_frame(data).frame;
    CHECK(tail.termination && tail.short_code == 17 && tail.blocks == 6 && tail.samples == 192);
    CHECK(tail.padding_samples() == 18);

    auto large = exss(true, 4096, 1048576);
    const auto result = probe_dts_frame(large, true);
    CHECK(result.status == DtsProbeStatus::frame_ready && result.consumed_bytes == large.size());
    CHECK(result.frame.large_header && result.frame.header_bytes == 4096 && result.frame.exss_index == 2);
    CHECK(probe_dts_frame(Bytes(large).first(10)).required_bytes == large.size());
    check_prefixes(exss(true, 19, 128));
}

void malformed() {
    auto reject = [](Bytes bytes) {
        for (bool at_end : {false, true}) {
            const auto result = probe_dts_frame(bytes, at_end);
            CHECK(result.status == DtsProbeStatus::error && !result.error.empty());
            CHECK(!result.consumed_bytes && result.frame.bytes.empty());
        }
    };
    auto bad = core();
    bad[0] = 0;
    reject(bad);
    bad = pack(core(), DtsPacking::be14);
    bad[4] ^= 4; // Sync bit 31 lives in the third word.
    reject(bad);
    reject(core(95));
    auto field = [&](unsigned offset, unsigned width, unsigned value) {
        auto data = core();
        put(data, offset, width, value);
        reject(Bytes(data).first(14));
    };
    field(33, 5, 30); // SHORT in normal frame.
    bad = core();
    put(bad, 32, 1, 0);
    put(bad, 39, 7, 23); // SHORT=31 requires a normal window, even for whole subsubframes.
    reject(bad);
    field(39, 7, 4);
    field(39, 7, 16); // Non-power-of-two normal block count.
    field(66, 4, 15);
    field(70, 5, 25);
    field(75, 1, 1);
    field(85, 2, 3);
    reject(exss(false, 16, 100));
    reject(exss(true, 18, 100));
    reject(exss(false, 40, 40));
    reject(exss(true, 100, 99));
}
} // namespace

int main() try {
    packing_and_boundaries();
    declarations();
    malformed();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
