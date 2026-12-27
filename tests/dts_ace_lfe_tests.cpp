// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace.hpp"
#include "fixtures/dts_audio.hpp"

#include <ooa_dts_ace.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa::dts::ace;
using Codes = std::array<int, 16>;
using Low = std::array<double, 16>;
using Pcm = std::array<float, 1024>;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// Choose the largest Rice parameter so all integers have the same width.
dts_fixture::Bytes packet(unsigned width, unsigned norm, const Codes& codes = {},
                          unsigned savings = 0, unsigned r0 = 0, unsigned r1 = 0) {
    dts_fixture::Bits bits;
    if (width == 8) bits.put(1, 0);
    else bits.put(2, width == 10 ? 2 : 3);
    bits.put(2, savings ? savings - 1 : 0);
    bits.put(6, norm);
    if (savings) {
        for (unsigned index : {r0, r1}) bits.put(index ? 8 : 7, index ? index + 1 : 0);
        width -= savings;
    } else if (norm > 60) {
        return bits.data;
    } else if (norm > 45) {
        width -= 4;
    }
    const unsigned kbits = width <= 4 ? 2 : width <= 8 ? 3 : 4;
    bits.put(kbits, (1u << kbits) - 1);
    for (int value : codes) bits.put(width, static_cast<unsigned>(value < 0 ? -2 * value - 1 : 2 * value));
    return bits.data;
}

Pcm decode(LfeState& state, const dts_fixture::Bytes& payload, bool predictive = false) {
    Bits bits(payload);
    Pcm out{};
    decode_lfe(bits, state, out, predictive);
    return out;
}

// Zero-stuff and convolve the two adjacent frames as one sequence. The
// previous output starts at offset 15*64 in the continuous convolution.
void convolution(const Pcm& got, const Low& first, const Low& second) {
    std::array<double, 3072> ref{};
    for (unsigned n = 0; n < 32; ++n) {
        const auto x = (n < 16 ? first[n] : second[n - 16]) * 64;
        for (unsigned k = 0; k < 512; ++k) {
            ref[64 * n + k] += x * tables::lfe[k];
            ref[64 * n + 1023 - k] += x * tables::lfe[k];
        }
    }
    for (unsigned n = 0; n < 1024; ++n) {
        const auto expected = ref[960 + n];
        CHECK(std::abs(got[n] - expected) < 2e-12 + 1e-6 * std::abs(expected));
    }
}

void levels() {
    for (unsigned bits : {8u, 10u, 12u}) {
        for (unsigned norm : {0u, 45u, 46u, 60u}) {
            const int peak = 1 << (bits - (norm > 45 ? 5 : 1));
            Codes codes{1, -2, 0, 3, 0, 0, 0, peak - 1, -peak, 0, 1, 0, 0, 3, -4, 7};
            Low x;
            for (unsigned i = 0; i < 16; ++i)
                x[i] = 4.48 * codes[i] / peak / std::pow(2., norm / 3.);
            LfeState state;
            decode(state, packet(bits, norm, codes));
            auto copy = state;
            Pcm last;
            flush_lfe(state, last);
            convolution(last, x, {});
            CHECK(last == decode(copy, packet(8, 0)));
            convolution(decode(state, packet(bits, norm, codes)), x, x);
        }
    }

    // k=1: low bit first, then zeroes and a stop bit. Each cycle codes
    // +1 (001), -1 (11), +2 (0001) and -2 (101).
    dts_fixture::Bits rice;
    rice.put(9, 0);
    rice.put(3, 1);
    for (unsigned i = 0; i < 4; ++i) rice.put(12, 0b001110001101);
    Low expected;
    constexpr double cycle[]{.035, -.035, .070, -.070};
    for (unsigned i = 0; i < 16; ++i) expected[i] = cycle[i % 4];
    LfeState state;
    decode(state, rice.data);
    convolution(decode(state, packet(8, 0)), expected, {});
}

void prediction() {
    // One LFE waveform, no spectral streams. Its history alone supplies
    // the previous AU on a prediction, a new sync, or the final drain.
    Decoder decoder;
    const auto feed = [&](const dts_fixture::Bytes& bytes, bool sync, unsigned set_id = 0) {
        Packet p;
        p.format.rate = 48000;
        p.format.lfe = 1;
        p.format.streamset_id = set_id;
        if (sync) p.layout = {{ooa::SpeakerRole::lfe}};
        p.lfe = bytes;
        return decoder.decode(p, sync);
    };
    // Start with two distinct signed samples. Exercise long and short
    // ReadUniform(255) codes, including both signs and index 254.
    Codes tail{};
    tail[14] = -3;
    tail[15] = 7;
    Low previous{};
    previous[14] = -3 * .035;
    previous[15] = 7 * .035;
    CHECK(feed(packet(8, 0, tail), true).empty());
    constexpr struct { unsigned savings, i, j; double x, y; } cases[]{
        {2, 1, 16, -3070, 17010}, {3, 2, 0, 3070, 0}, {4, 131, 254, -63514, 65491}};
    for (auto test : cases) {
        Codes residuals{2, -1, 0, 0, 0, 0, 0, 0, 0, 0, 1, -2};
        Low next{};
        auto older = previous[14], recent = previous[15];
        for (unsigned i = 0; i < 16; ++i) {
            const auto residual = .035 * (1u << test.savings) * residuals[i] / 4;
            const auto reflection = test.x / 65536.;
            next[i] = residual - reflection * recent - test.y / 65536. * (older + reflection * recent);
            older = recent;
            recent = next[i];
        }
        const auto data = packet(8, 6, residuals, test.savings, test.i, test.j);
        const auto block = feed(data, false);
        CHECK(block.size() == 1);
        convolution(block.front(), previous, next);
        previous = next;
    }
    const auto block = feed(packet(8, 0, {2, -1, 5}), true);
    const Low restart{.070, -.035, .175};
    CHECK(block.size() == 1);
    convolution(block.front(), previous, restart);
    // A new set cannot supply interpolation samples for its predecessor.
    const auto boundary = feed(packet(8, 0, {-5, 2}), false, 1);
    CHECK(boundary.size() == 1);
    convolution(boundary.front(), restart, {});
    const auto last = decoder.finish();
    CHECK(last.size() == 1);
    convolution(last.front(), {-.175, .070}, {});
    CHECK(decoder.finish().empty());
}

void noise_and_failures() {
    LfeState state;
    const auto noise = packet(12, 61);
    decode(state, noise);
    auto copy = state;
    const auto rejected = [&](const auto& data, bool predictive, std::string_view expected) {
        try {
            decode(state, data, predictive);
            throw std::runtime_error("accepted invalid LFE payload");
        } catch (std::string_view error) {
            CHECK(error == expected);
        }
    };
    const auto coded = packet(10, 46, {3, -1}, 2, 29, 16);
    rejected(coded, false, "invalid_ace_lfe_prediction");
    auto truncated = coded;
    truncated.pop_back();
    rejected(truncated, true, "short_ace_payload");
    auto oversized = noise;
    oversized.push_back(0);
    rejected(oversized, true, "invalid_ace_lfe_size");
    const auto a = decode(state, noise, true);
    CHECK(a == decode(copy, noise, true));
    CHECK(a != decode(state, noise, true));
    double power = 0;
    for (float value : a) power += value * value;
    CHECK(power > 1e-12 && power < 1e-8);
    decode(state, noise);
    CHECK(decode(state, noise, true) == a);
}
} // namespace

int main() {
    levels();
    prediction();
    noise_and_failures();
}
