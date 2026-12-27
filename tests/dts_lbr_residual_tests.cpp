// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/lbr_residual.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::dts::lbr;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct Payload {
    std::vector<std::uint8_t> bytes;
    unsigned pos{};

    void put(unsigned value, unsigned width) {
        for (unsigned i = 0; i < width; ++i, ++pos) {
            if (pos % 8 == 0) bytes.push_back(0);
            bytes.back() |= static_cast<std::uint8_t>(((value >> i) & 1) << (pos % 8));
        }
    }

    void code(std::string_view word) {
        for (const char bit : word) put(bit == '1', 1);
    }

    void repeat(std::string_view word, unsigned n) {
        for (unsigned i = 0; i < n; ++i) code(word);
    }
};

// Table 9-59. First value 16, then seven unit distances with zero delta.
constexpr std::string_view flat = "00010001000100010001000100010001";
constexpr std::string_view flat18 = "01010" "0001000100010001000100010001";
constexpr double gain = 76.10925536017415; // 2^6.25

void near(double got, double expected) {
    CHECK(std::abs(got - expected) <= std::max(1e-7, 1e-6 * std::abs(expected)));
}

void reject(const Chunks& chunks, std::string_view reason, unsigned channels = 1, unsigned flags = 0x14) {
    const auto clock = ooa::dts::lbr_clock(48000, flags);
    std::vector<float> out(clock.coded_frames * channels);
    try {
        Residual{}.decode(chunks, channels, 48000, 384000, out, clock);
    } catch (std::string_view error) {
        if (error != reason) throw std::runtime_error(std::string(error) + " instead of " + std::string(reason));
        return;
    }
    throw std::runtime_error("accepted malformed LBR residual");
}

void envelopes() {
    Payload high;
    high.put(0xc0, 8); // one-bit quantizers
    high.repeat("0001", 32); // neutral reflection coefficients
    high.repeat("0", 129);
    high.code("0");
    high.repeat("1", 128);
    // Knots 16, 19, 16, 16. The intermediate values truncate signed deltas.
    high.code("0001" "101111" "11100111" "0001");
    // Escaped first value 16 and escaped distance 7.
    high.code("0011111011" "001" "00001" "11111" "010" "011" "001");
    Chunks chunks{};
    chunks[64] = high.bytes;
    std::array<float, 4096> out{};
    Residual{}.decode(chunks, 1, 48000, 384000, out);
    constexpr int scales[]{16, 17, 19, 19, 18, 17, 16, 16};
    for (unsigned i = 0; i < 128; ++i) {
        near(out[i], -0.47 * std::exp2(scales[i / 16] / 2.0 - 1.75));
        near(out[i + 128], 0.47 * gain);
    }
    chunks[64] = chunks[64].first(high.bytes.size() - 1);
    reject(chunks, "truncated_dts_lbr_data");

    Payload bad;
    bad.code("0001" "11111" "010" "111"); // distance 8 exceeds seven intervals
    chunks[48] = bad.bytes;
    reject(chunks, "invalid_dts_lbr_grid_distance");
}

void prediction() {
    Payload high;
    high.put(0x40, 8); // three-level quantizers
    high.put(7, 4);
    high.put(10, 4);
    high.repeat("0001", 6);
    high.put(5, 4);
    high.repeat("0001", 23);
    high.code("1"); // variable-length samples, pulses at 15 and 127
    high.repeat("0", 15);
    high.code("11");
    high.repeat("0", 111);
    high.code("10");
    high.code("0"); // direct packing, descending powers of three
    high.put(191, 8); // digits 2,1,0,0,2
    for (unsigned i = 1; i < 26; ++i) high.put(121, 8);
    high.repeat(flat, 2);

    Chunks chunks{};
    chunks[64] = high.bytes;
    Residual decoder;
    std::array<float, 4096> out{}, tail{}, replay{};
    decoder.decode(chunks, 1, 48000, 384000, out);
    const auto pulse = 0.645 * gain;
    const auto a = std::sin(std::numbers::pi / 17);
    const auto b = std::sin(2 * std::numbers::pi / 15);
    near(out[15], pulse);
    near(out[16], pulse * a * (1 + b));
    near(out[17], pulse * (a * a * (1 + b) * (1 + b) - b));
    near(out[127], -pulse);
    constexpr int signs[]{1, 0, -1, -1, 1};
    for (unsigned i = 0; i < 5; ++i) near(out[128 + i], signs[i] * pulse);

    // A missing layer is silent; a transmitted zero prediction error
    // still continues the previous selector for the first 16 samples.
    auto copy = decoder;
    copy.decode({}, 1, 48000, 384000, replay);
    CHECK(std::ranges::all_of(replay, [](float x) { return x == 0; }));
    Payload zero;
    zero.put(0x40, 8);
    zero.repeat("0001", 32);
    for (unsigned b = 0; b < 2; ++b) {
        zero.put(1, 1);
        zero.repeat("0", 128);
    }
    zero.repeat(flat, 2);
    chunks[64] = zero.bytes;
    auto snapshot = decoder;
    decoder.decode(chunks, 1, 48000, 384000, tail);
    snapshot.decode(chunks, 1, 48000, 384000, replay);
    CHECK(tail == replay);
    for (unsigned i = 0; i < 16; ++i)
        near(tail[i], -pulse * std::pow(std::sin(3 * std::numbers::pi / 17), i + 1));
    CHECK(std::ranges::all_of(std::span(tail).subspan(16), [](float x) { return x == 0; }));
}

void entropy() {
    Payload hi;
    hi.put(0x10, 8);
    hi.repeat("0001", 32);
    // Includes both forms of code 4 and the long codes for 6 and 7.
    hi.code("0" "011" "000" "10" "11" "010" "0010" "00110" "001110" "001111");
    hi.repeat("11", 119);
    hi.code("0");
    hi.repeat("11", 128);
    hi.repeat(flat, 2);
    Chunks chunks{};
    chunks[64] = hi.bytes;
    std::array<float, 4096> out{};
    Residual{}.decode(chunks, 1, 48000, 384000, out);
    constexpr double q[]{-1, -0.625, -7.0 / 24, 0, .25, .5, .75, 1, .25};
    for (unsigned i = 0; i < 9; ++i) near(out[i], gain * q[i]);

    Payload invalid;
    invalid.put(0, 8);
    invalid.repeat("0001", 32);
    invalid.code("0");
    invalid.put(125, 7); // 5^3
    chunks[64] = invalid.bytes;
    reject(chunks, "invalid_dts_lbr_packed_samples");
}

void grids() {
    Payload low, high, time;
    low.repeat(flat, 9);
    low.code("10"); // band 4 average 14
    low.repeat("11", 27);
    high.put(0xc0, 8);
    high.repeat("0001", 32);
    high.repeat("0", 258);
    high.repeat(flat, 2);
    time.repeat("0001", 8);
    time.repeat("0", 258);
    // Grid 2 at times 32..47. First two samples have correction 2,
    // then 1, 3, 4, 5, 6, 7, then an escaped correction 8.
    time.code("001" "00" "01" "100" "1010" "10110" "101111" "1011101"
              "10111000010111" "110" "0001" "00000");
    time.code("11" "01" "11111"); // Grid 3 code 15, times 32..47
    time.repeat("0", 129);
    time.repeat("1", 8);
    time.repeat("0", 129);
    Chunks chunks{};
    chunks[48] = low.bytes;
    chunks[64] = high.bytes;
    chunks[80] = time.bytes;
    std::array<float, 4096> out{};
    Residual{}.decode(chunks, 1, 48000, 384000, out);
    constexpr unsigned corrections[]{2, 1, 3, 4, 5, 6, 7, 8};
    for (unsigned i = 0; i < 16; ++i) {
        const auto shift = 3.0 - corrections[i / 2];
        near(out[4 * 128 + 32 + i], -0.47 * gain * std::exp2(shift / 2));
        near(out[5 * 128 + 32 + i], -0.47 * gain * std::exp2((shift - 3) / 2));
    }

    Payload order;
    order.put(0, 16);
    order.put(7, 5);
    order.repeat("1", 8);
    order.repeat("0", 129);
    // A complete reordered band can end with three bytes of lookahead.
    // A nonzero suffix must still reach the duplicate-band check.
    auto padded = order;
    padded.put(0, 24);
    chunks[96] = padded.bytes;
    Residual{}.decode(chunks, 1, 48000, 384000, out);
    near(out[7 * 128 + 127], -0.47 * gain);
    padded.bytes.back() = 1;
    reject(chunks, "invalid_dts_lbr_band_order");
    order.put(7, 5);
    chunks[96] = order.bytes;
    reject(chunks, "invalid_dts_lbr_band_order");

    // A scaled TS2 ends ten samples into the reordered band. The
    // coded prefix survives and only its suffix receives fresh noise.
    Payload scaled;
    scaled.put(0, 16);
    scaled.put(7, 5);
    scaled.repeat("1", 8);
    scaled.put(0, 1);
    scaled.repeat("1", 10);
    chunks[96] = scaled.bytes;
    Residual decoder;
    std::array<float, 4096> next{}, replay{};
    decoder.decode(chunks, 1, 48000, 384000, out);
    auto snapshot = decoder;
    decoder.decode(chunks, 1, 48000, 384000, next);
    snapshot.decode(chunks, 1, 48000, 384000, replay);
    CHECK(next == replay);
    for (unsigned i = 0; i < 10; ++i) near(out[7 * 128 + i], 0.47 * gain);
    CHECK(out[7 * 128 + 10] != next[7 * 128 + 10]);

    // The first original pair has no time samples. The last (mono)
    // channel transmits ten values in band 7, then needs the same noise
    // as the pair starting at time 10, even though other bands differ.
    Payload ecs;
    ecs.put(0, 14);
    Chunks surround{};
    surround[11] = ecs.bytes;
    surround[49] = surround[50] = low.bytes;
    surround[66] = high.bytes;
    surround[82] = time.bytes;
    surround[98] = scaled.bytes;
    std::vector<float> bed(5 * 4096);
    Residual{}.decode(surround, 5, 48000, 384000, bed);
    for (unsigned i = 0; i < 128; ++i) {
        const auto index = 7 * 128 + i;
        const auto centre = bed[4 * 4096 + index];
        if (i < 10) near(centre, 0.47 * gain);
        else {
            const auto correction = i >= 32 && i < 48 ? corrections[(i - 32) / 2] : 0;
            near(centre, bed[2 * 4096 + index] * std::exp2(-0.5 * correction));
        }
    }

    // An explicit invalid symbol in the same layer must fail.
    Payload malformed;
    malformed.put(0, 16);
    malformed.put(6, 5);
    malformed.code("001111010101" "101"); // Grid3 escape, six bits
    malformed.put(57, 6);
    chunks[96] = malformed.bytes;
    reject(chunks, "invalid_dts_lbr_grid_value");
}

void stereo() {
    Payload high, low, time;
    high.put(0xc0, 8);
    high.repeat("0001", 64);
    for (unsigned b = 0; b < 2; ++b) {
        high.put(4, 8); // mid/side on samples 32..47
        high.repeat("0", 129);
        high.put(0, 1);
        high.repeat("1", 128);
    }
    high.repeat(flat, 4);
    high.put(0, 24); // complete layer with zero lookahead
    low.repeat(flat, 9);
    low.repeat("11", 28);
    low.put(2, 4);
    low.put(5, 4);
    low.repeat("01", 64); // balance codes 2 and 5
    time.repeat("0001", 16);
    for (unsigned b = 2; b <= 5; ++b) {
        if (b == 4) time.put(0, 8);
        if (b >= 4) time.repeat("1", 8);
        time.put(4, 8); // partial mono with right polarity inversion
        time.put(0, 1);
        time.repeat("1", 128);
    }
    Chunks chunks{};
    chunks[48] = low.bytes;
    chunks[64] = high.bytes;
    chunks[80] = time.bytes;
    Residual decoder;
    std::array<float, 8192> out{};
    decoder.decode(chunks, 2, 48000, 384000, out);
    const auto peak = gain * 0.47;
    near(out[31], -peak);
    near(out[4096 + 31], peak);
    near(out[32], 0);
    near(out[4096 + 32], -peak);
    const auto left = std::exp2(0.25), right = std::exp2(-0.75);
    for (unsigned b = 2; b <= 5; ++b) {
        const auto base = b * 128;
        near(out[base + 16], peak * (1 + left) / 2);
        near(out[base + 4096 + 32], -peak * right);
        near(out[base + 4096 + 48], peak * right);
    }
    // An aligned stereo image can carry the same lookahead with or
    // without an additional centre. It contributes no balance codes.
    auto padded = low.bytes;
    padded.resize(padded.size() + 3);
    chunks[48] = padded;
    for (auto channels : {2u, 3u}) {
        std::vector<float> check(channels * 4096);
        Residual{}.decode(chunks, channels, 48000, 384000, check);
        CHECK(std::equal(out.begin(), out.end(), check.begin()));
    }
    padded.back() = 1;
    reject(chunks, "unsupported_dts_lbr_spatial", 2);
    padded.back() = 0;
    padded.push_back(0);
    chunks[48] = padded;
    reject(chunks, "unsupported_dts_lbr_spatial", 2);
    chunks[48] = low.bytes;
    decoder.decode(chunks, 2, 48000, 384000, out);
    near(out[2 * 128], peak * left); // previous frame's final balance

    // The first pair may carry another coarse image for the centre.
    low.put(1, 4);
    low.repeat("01", 32);
    chunks[48] = low.bytes;
    reject(chunks, "unsupported_dts_lbr_spatial", 3);
}

// Band 2 carries a constant positive primary and, when present, a
// negative secondary. Solve y[n] = x + a*y[n-1] for each constant run.
void shared_prediction() {
    const auto step = [](double x, double a, unsigned count, double prior) {
        const double steady = x / (1 - a);
        return steady + (prior - steady) * std::pow(a, count);
    };
    Payload high, grid, tail;
    high.put(0xc0, 8);
    high.repeat("0001", 64);
    high.repeat("0", 2 * (8 + 2 * 129));
    high.repeat(flat, 4);
    grid.repeat(flat, 2);
    tail.repeat(flat, 2);
    tail.put(0, 8); // Grid 2.
    tail.repeat("0", 2 * (8 + 129));
    tail.put(0, 24); // Secondary lookahead.
    const auto primary = [](unsigned left, unsigned right) {
        Payload time;
        for (auto code : {left, right}) {
            time.put(code, 4);
            time.repeat("0001", 7);
        }
        time.put(0x88, 8); // Invert the shared right at 48..63 and 112..127.
        time.put(0, 1);
        time.repeat("1", 128);
        time.repeat("0", 8 + 129 + 8); // Band 3 and Grid 2.
        return time;
    };

    // Table 9-60. Four balance knots per channel, starting at unity.
    // The left codes are 0,2,4,6 and the right codes are 1,3,5,7.
    // Two escaped scale-16 envelopes leave one padding bit, keeping
    // the image distinct from a grid with a leading Grid 3 average.
    Payload image;
    for (unsigned b = 2; b < 4; ++b) {
        image.code("0011111011");
        image.put(5, 3);
        image.put(16, 6);
        image.repeat("0001", 7);
    }
    image.put(0, 8);
    image.code("01" "0001" "0011011" "001100010");
    image.code("0011010111" "0000" "1" "0010");
    const auto balance = [](unsigned i, double sign) {
        constexpr double powers[]{0, 0, 0.25, 0.75, 1.25};
        const unsigned knot = i / 32, t = i % 32;
        return ((32 - t) * std::exp2(sign * powers[knot]) + t * std::exp2(sign * powers[knot + 1])) / 32;
    };
    const auto clock = ooa::dts::lbr_clock(48000, 0x18);
    const auto independent = primary(10, 7), neutral = primary(8, 8);
    const double peak = 0.47 * gain;
    const double old_left = -std::sin(2 * std::numbers::pi / 15);
    const double new_left = std::sin(3 * std::numbers::pi / 17);
    const double previous = step(peak, old_left, 112, peak);
    const double at15 = step(peak, old_left, 16, previous);
    const double last_l = step(peak, new_left, 112, at15) * balance(127, 1);
    const double last_r = -peak * balance(127, -1);

    for (unsigned right : {8u, 12u}) {
        Residual decoder;
        Chunks chunks{};
        chunks[48] = grid.bytes;
        chunks[64] = high.bytes;
        chunks[80] = independent.bytes;
        chunks[96] = tail.bytes;
        std::array<float, 1024> out{};
        decoder.decode(chunks, 2, 48000, 384000, out, clock);
        near(out[256 + 127], previous);
        near(out[768 + 127], step(-peak, std::sin(std::numbers::pi / 17), 112, -peak));

        // Only the primary is predicted. The right uses the original
        // residual, with its own balance and polarity.
        const auto shared = primary(5, right);
        chunks[48] = image.bytes;
        chunks[80] = shared.bytes;
        chunks[96] = {};
        decoder.decode(chunks, 2, 48000, 384000, out, clock);
        for (unsigned i = 0; i < 128; ++i) {
            const auto predicted = i < 16 ? step(peak, old_left, i + 1, previous)
                                          : step(peak, new_left, i - 15, at15);
            const bool invert = (i >= 48 && i < 64) || i >= 112;
            near(out[256 + i], predicted * balance(i, 1));
            near(out[768 + i], (invert ? -peak : peak) * balance(i, -1));
        }

        // The shared frame's taps and final balanced samples feed the
        // first 16 independent samples. Neutral taps take over at 16.
        const double new_right = right == 8 ? 0 : -std::sin(4 * std::numbers::pi / 15);
        chunks[48] = grid.bytes;
        chunks[80] = neutral.bytes;
        chunks[96] = tail.bytes;
        decoder.decode(chunks, 2, 48000, 384000, out, clock);
        for (unsigned i = 0; i <= 16; ++i) {
            near(out[256 + i], i < 16 ? step(peak, new_left, i + 1, last_l) : peak);
            near(out[768 + i], i < 16 ? step(-peak, new_right, i + 1, last_r) : -peak);
        }
    }
}

void low_rate_pair() {
    // At 8 kHz the 2 kHz transition is at subband 4. The first
    // grid stores L2, R2, L3, R3 and then the shared higher bands.
    Payload low, high, time, tail;
    low.code(flat);
    low.code("01010"); // R2 starts at 18
    low.repeat("0001", 7);
    low.repeat(flat, 4);
    low.repeat("11", 4);
    high.put(0xc0, 8);
    high.repeat("0001", 64);
    high.repeat("0", 2 * (8 + 2 * 129));
    high.repeat(flat, 4);
    time.repeat("0001", 16);
    time.repeat("0", 2 * (8 + 2 * 129));
    time.put(0, 8);
    for (unsigned b : {4u, 5u, 7u, 6u}) {
        auto& payload = b < 6 ? time : tail;
        if (b >= 6) payload.put(b, 3);
        payload.repeat("1", 8);
        payload.put(0, 9);
        payload.repeat(b == 6 ? "1" : "0", 128);
    }
    Chunks chunks{};
    chunks[48] = low.bytes;
    chunks[64] = high.bytes;
    chunks[80] = time.bytes;
    chunks[96] = tail.bytes;
    std::array<float, 2048> out{};
    Residual{}.decode(chunks, 2, 8000, 128000, out);
    near(out[256], -0.47 * gain);
    near(out[1024 + 256], -0.94 * gain);
    near(out[384], -0.47 * gain);
    near(out[1024 + 384], -0.47 * gain);
    near(out[768], 0.47 * gain);
    CHECK(out[896] < 0);
}

// Table 9-20 uses the residual clock. These encoded 48 kHz programmes
// have the same grid as independent, full-band streams at the lower rate.
void reduced_grid(unsigned flags, unsigned rate, unsigned bands, unsigned split, unsigned wide) {
    const auto groups = bands == 32 ? 3u : bands == 16 ? 2u : 1u;
    const auto coarse = bands == 32 ? 11u : bands == 16 ? 8u : 6u;
    const auto width = bands == 32 ? 5u : bands == 16 ? 4u : 3u;
    const auto end = std::min(bands, 28000 * bands / rate);
    Payload low, high, time, tail;
    low.repeat(flat, coarse - 2 + split - 2);
    low.repeat("11", bands - 4);
    // Profile 0xe0. The final five-level slot is 6 for 500 Hz bands
    // or 4 for 750 Hz bands. Following slots have three levels.
    const auto samples = [&](Payload& body, unsigned band, bool right) {
        body.put(0, 1);
        if (band < wide) body.repeat(right ? "0011111" : "0000000", 43); // 124
        else body.repeat(right ? "01001111" : "00000000", 26); // 242
    };
    high.put(0xe0, 8);
    high.repeat("0001", 64);
    for (unsigned b = 0; b < 2; ++b) {
        high.put(0, 8);
        samples(high, b, false);
        samples(high, b, true);
    }
    high.repeat(flat, 4);
    time.repeat("0001", 16);
    const auto detail = [&](Payload& body, unsigned b) {
        if (b == 12) body.repeat("1", 8 * (bands - 12));
        else if (b >= 4 && b < 12) body.repeat("1", 8);
    };
    for (unsigned b = 2; b < 6; ++b) {
        if (b == 4) time.put(0, 8);
        detail(time, b);
        time.put(0, 8);
        samples(time, b, false);
        if (b < split) samples(time, b, true);
    }
    tail.put(0, 8 * (groups - 1));
    for (unsigned b = 6; b < end; ++b) {
        tail.put(b, width);
        detail(tail, b);
        tail.put(0, 8);
        samples(tail, b, false);
    }
    tail.repeat(flat, coarse - split);
    tail.repeat("11", bands - 4);
    tail.put(0, 8 * groups);
    Payload partial;
    for (unsigned b = split; b < bands; ++b) {
        if (b >= end) tail.put(b, width);
        detail(tail, b);
        tail.put(0, 8);
        if (b >= end) {
            tail.put(0, 8);
            samples(tail, b, false);
        }
        samples(tail, b, true);
        if (b == end) partial = tail;
    }
    tail.put(0, 24);
    Chunks chunks{};
    chunks[48] = low.bytes;
    chunks[64] = high.bytes;
    chunks[80] = time.bytes;
    chunks[96] = tail.bytes;
    const auto frames = 128 * bands;
    std::vector<float> out(2 * frames), reference(2 * frames);
    Residual{}.decode(chunks, 2, 48000, 384000, out, ooa::dts::lbr_clock(48000, flags));
    Residual{}.decode(chunks, 2, rate, 384000, reference);
    CHECK(out == reference);
    if (end < bands) {
        // End TS2 just after the first explicit two-channel band.
        partial.put(0, 24);
        chunks[96] = partial.bytes;
        std::vector<float> scaled(2 * frames);
        Residual{}.decode(chunks, 2, 48000, 384000, scaled, ooa::dts::lbr_clock(48000, flags));
        for (auto base : {0u, frames}) {
            const auto start = base + 128 * end;
            CHECK(std::equal(out.begin() + start, out.begin() + start + 128, scaled.begin() + start));
        }
    }
    for (unsigned b = 0; b < bands; ++b) {
        // The last short-grid cells interpolate toward the next empty knot.
        const int scale = bands == 8 && b == 7 ? 10 :
                          bands == 16 && b == 14 ? 12 : bands == 16 && b == 15 ? 9 : 16;
        const auto x = (b < wide ? 0.875 : 0.645) * std::exp2(scale / 2.0 - 1.75);
        near(out[128 * b], -x);
        near(out[frames + 128 * b], -out[128 * b]);
    }
}

void four_band_high() {
    Payload high;
    high.put(0xc0, 8);
    high.repeat("0001", 32);
    high.repeat("0", 129);
    high.put(0, 1);
    high.repeat("1", 128);
    high.repeat(flat, 2);
    Chunks chunks{};
    chunks[64] = high.bytes;
    for (unsigned peak = 0; peak < 8; ++peak) {
        high.bytes[0] = static_cast<std::uint8_t>(0xc0 | peak);
        if (peak >= 4) {
            reject(chunks, "unsupported_dts_lbr_peak_band", 1, 0x18);
            continue;
        }
        for (unsigned rate : {32000u, 44100u, 48000u}) {
            std::array<float, 512> out{};
            Residual{}.decode(chunks, 1, rate, 384000, out, ooa::dts::lbr_clock(rate, 0x18));
            for (unsigned i = 0; i < 128; ++i) {
                near(out[i], -0.47 * gain);
                near(out[128 + i], 0.47 * gain);
            }
            CHECK(std::ranges::all_of(std::span(out).subspan(256), [](float x) { return x == 0; }));
        }
    }
    high.bytes[0] = 0xc0;
    chunks[80] = high.bytes;
    reject(chunks, "unsupported_dts_lbr_residual_layers", 1, 0x18);
    // The short grid covers only the two remaining envelopes. There is
    // no high-frequency data after the first Grid 2 flag group.
    Payload low, time;
    low.code(flat);
    low.code("01010"); // Band 3 starts at 18.
    low.repeat("0001", 7);
    time.repeat("0001", 8);
    time.put(0, 1);
    time.repeat("1", 128);
    time.repeat("0", 129);
    const auto marker = time.pos;
    time.put(0, 8);
    chunks[48] = low.bytes;
    chunks[80] = time.bytes;
    const auto clock = ooa::dts::lbr_clock(48000, 0x18);
    std::array<float, 512> projected{};
    Residual{}.decode(chunks, 1, 48000, 384000, projected, clock);
    near(projected[256], 0.47 * gain);
    near(projected[384], -0.94 * gain);
    near(projected[511], -0.94 * gain);
    time.bytes[marker / 8] |= 1u << (marker % 8);
    reject(chunks, "unsupported_dts_lbr_short_grid", 1, 0x18);

    // Profile 0x09 places the eight-level peak on band 1. Band 0
    // receives the packed five-level quantizer previously on band 1.
    Payload swap;
    swap.put(0x09, 8);
    swap.repeat("0001", 32);
    swap.put(0, 1);
    swap.repeat("0011111", 43);
    swap.put(0, 1);
    swap.repeat("000", 128);
    swap.repeat(flat, 2);
    chunks = {};
    chunks[64] = swap.bytes;
    std::array<float, 512> out{};
    Residual{}.decode(chunks, 1, 48000, 384000, out, ooa::dts::lbr_clock(48000, 0x18));
    near(out[127], 0.875 * gain);
    near(out[128], -0.625 * gain);
}

void replacements() {
    // An extra mono signal after the mix pair. The outer two quarters
    // are local, the middle two borrow the left and right residuals.
    Payload high, mono, ecs;
    high.put(0xc0, 8);
    high.repeat("0001", 64);
    const auto mix_mask = high.bytes.size();
    for (unsigned b = 0; b < 2; ++b) {
        high.put(0, 8);
        high.repeat("0", 129);
        high.put(0, 1);
        high.repeat("1", 128);
    }
    high.repeat(flat, 4);
    mono.put(0xc0, 8);
    mono.repeat("0001", 32);
    mono.put(0, 1);
    mono.repeat("1", 32);
    mono.repeat("0", 32);
    mono.put(0, 1);
    mono.repeat("1", 128);
    mono.repeat(flat, 2);
    ecs.put(0, 7);
    ecs.put(1, 7);
    ecs.code("0" "10" "11" "0");
    Chunks chunks{};
    chunks[11] = ecs.bytes;
    chunks[64] = high.bytes;
    chunks[65] = mono.bytes;
    std::array<float, 3 * 1024> out{};
    Residual{}.decode(chunks, 3, 48000, 384000, out, ooa::dts::lbr_clock(48000, 0x10));
    for (unsigned i = 0; i < 128; ++i) {
        near(out[2048 + i], ((i / 32) % 2 ? -0.47 : 0.47) * gain);
        near(out[2048 + 128 + i], 0.47 * gain);
    }

    // Only the destination's predictor acts on the copied samples.
    high.bytes[1] ^= 1;
    std::array<float, 3 * 1024> alternate{};
    Residual{}.decode(chunks, 3, 48000, 384000, alternate, ooa::dts::lbr_clock(48000, 0x10));
    CHECK(std::equal(out.begin() + 2048, out.end(), alternate.begin() + 2048));
    high.bytes[1] ^= 1;
    // The borrowed quarter at samples 32..63 must come from an
    // independent mix channel, even when the target is mono.
    high.bytes[mix_mask] = 1u << 2;
    reject(chunks, "unsupported_dts_lbr_replacement_source", 3, 0x10);
    high.bytes[mix_mask] = 0;
    chunks[64] = {};
    reject(chunks, "unsupported_dts_lbr_replacement_source", 3, 0x10);
    chunks[64] = high.bytes;
    chunks[65] = {};
    reject(chunks, "unsupported_dts_lbr_replacement_target", 3, 0x10);
    chunks[65] = mono.bytes;

    // The local quarters contain 30 negative samples, one positive
    // and one negative sample. The unused digits of their last word
    // are positive. The following band is coded as one continuous run.
    for (const bool ternary : {false, true}) {
        const unsigned width = ternary ? 8 : 7;
        const unsigned maximum = ternary ? 242 : 124;
        Payload packed;
        packed.put(ternary ? 0x40 : 0, 8);
        packed.repeat("0001", 32);
        packed.put(0, 1);
        for (unsigned q = 0; q < 2; ++q) {
            for (unsigned w = 0; w < (ternary ? 6u : 10u); ++w) packed.put(0, width);
            packed.put(ternary ? 188 : 104, width); // 20222 base 3, 404 base 5
        }
        const auto cut = packed.bytes.size();
        packed.put(0, 1);
        for (unsigned w = 0; w < (ternary ? 26u : 43u); ++w) packed.put(maximum, width);
        packed.repeat(flat, 2);
        chunks[65] = packed.bytes;
        Residual{}.decode(chunks, 3, 48000, 384000, out, ooa::dts::lbr_clock(48000, 0x10));
        const auto peak = ternary ? 0.645 : 0.875;
        for (unsigned i = 0; i < 128; ++i) {
            const auto x = i < 32 || i >= 96 ? (i % 32 == 30 ? peak : -peak) : (i < 64 ? -0.47 : 0.47);
            near(out[2048 + i], x * gain);
            near(out[2048 + 128 + i], peak * gain);
        }
        chunks[65] = chunks[65].first(cut - 1);
        reject(chunks, "truncated_dts_lbr_data", 3, 0x10);
        packed.bytes[17] |= 0xfe; // First code starts one bit into this byte.
        packed.bytes[18] |= 1;
        chunks[65] = packed.bytes;
        reject(chunks, "invalid_dts_lbr_packed_samples", 3, 0x10);
    }

    // A fully replaced band keeps the coding-method bits. The following
    // local band must still decode at the right bit position.
    Payload two, paired;
    two.put(0, 7);
    two.put(1, 7);
    two.repeat("11", 4);
    two.repeat("10", 4);
    paired.put(0xc0, 8);
    paired.repeat("0001", 64);
    paired.put(0x69, 8); // One M/S interval in each borrowed quarter.
    paired.put(0, 2);
    paired.put(0, 8);
    paired.repeat("0", 129);
    paired.put(0, 1);
    paired.repeat("1", 128);
    paired.code(flat18);
    paired.repeat(flat, 3);
    chunks[11] = two.bytes;
    chunks[65] = paired.bytes;
    std::array<float, 4 * 1024> stereo_out{};
    Residual{}.decode(chunks, 4, 48000, 384000, stereo_out, ooa::dts::lbr_clock(48000, 0x10));
    const double mid = 0.47 * 2 * gain, side = -0.47 * gain;
    for (unsigned i = 0; i < 128; ++i) {
        const bool ms = i < 16 || (i >= 48 && i < 64) || (i >= 80 && i < 112);
        near(stereo_out[2048 + i], ms ? (mid + side) / 2 : mid);
        near(stereo_out[3072 + i], ms ? (mid - side) / 2 : side);
        near(stereo_out[2048 + 128 + i], -0.47 * gain);
        near(stereo_out[3072 + 128 + i], 0.47 * gain);
    }
}

void reordered_replacements() {
    // At 48 kHz slot 6 may carry only the primary, slot 18 must
    // carry both. Exchange their destination bands across 14 kHz.
    Payload high, grid, time;
    high.put(0xc0, 8);
    high.repeat("0001", 64);
    high.repeat("0", 2 * (8 + 2 * 129));
    high.repeat(flat, 4);
    grid.repeat(flat, 9);
    grid.repeat("11", 28);
    time.repeat("0001", 16);
    time.repeat("0", 2 * (8 + 129) + 8);
    for (int b = 4; b < 6; ++b) {
        time.put(255, 8);
        time.repeat("0", 8 + 129);
    }

    for (const auto dest : {18u, 6u}) {
        Payload ecs, mix, target;
        ecs.put(dest, 7);
        ecs.put(dest + 1, 7);
        ecs.repeat("10", 4); // The full primary borrows the mix left.
        ecs.put(0, 4);
        mix.put(0, 16);
        mix.put(dest, 5);
        mix.put(255, 8);
        mix.put(0, 9);
        mix.repeat("1", 128);

        target.put(0, 16);
        if (dest == 6) {
            // Complete the two shared passes before entering slot 18.
            for (unsigned pass = 0; pass < 2; ++pass) {
                if (pass) {
                    target.repeat(flat, 9);
                    target.repeat("11", 28);
                    target.put(0, 24);
                }
                for (unsigned slot = pass ? 2 : 6; slot < 18; ++slot) {
                    if (!pass) target.put(slot == 6 ? 18 : slot, 5);
                    if (slot == 12) target.repeat("1", 8 * 20);
                    else if (slot >= 4 && slot < 12) target.put(255, 8);
                    if (pass && slot == 6) target.put(0x33, 8); // Destination 18 repeats MS.
                    target.put(pass && slot == 6 ? 0x3c : 0, 8);
                    target.repeat("0", 129);
                }
            }
        }
        target.put(dest, 5);
        if (dest == 18) target.put(255, 8); // Grid 3 at slot 6.
        target.put(dest == 18 ? 0 : 0x03, 8); // MS at 18 or LR at 6.
        target.put(0, 1); // Fully borrowed primary.
        if (dest == 6) target.repeat("0", 33); // Only 32 secondary samples.
        Chunks chunks{};
        chunks[11] = ecs.bytes;
        chunks[48] = chunks[49] = grid.bytes;
        chunks[64] = chunks[65] = high.bytes;
        chunks[80] = chunks[81] = time.bytes;
        chunks[96] = mix.bytes;
        chunks[97] = target.bytes;
        if (dest == 6) {
            reject(chunks, "unsupported_dts_lbr_stereo_replacement", 4);
            target.repeat("0", 96);
            chunks[97] = target.bytes;
            std::array<float, 4 * 4096> out{};
            Residual{}.decode(chunks, 4, 48000, 384000, out);
            for (unsigned i = 0; i < 128; ++i) {
                const auto sign = i < 32 ? -1 : 1;
                near(out[2 * 4096 + 6 * 128 + i], sign * 0.47 * gain);
                near(out[3 * 4096 + 6 * 128 + i], -sign * 0.47 * gain);
                near(out[3 * 4096 + 18 * 128 + i], (i >= 64 && i < 96 ? 0.47 : -0.47) * gain);
            }
        } else {
            std::array<float, 4 * 4096> out{};
            Residual{}.decode(chunks, 4, 48000, 384000, out);
            for (unsigned c : {2u, 3u})
                for (unsigned i = 0; i < 128; ++i) near(out[c * 4096 + dest * 128 + i], 0.47 * gain);
        }
    }
}

void swapped_replacements() {
    // Four subbands. In band 2 the target left borrows the mix right
    // at 32..63, and the target right borrows the mix left at 64..95.
    Payload ecs, grid, mix, target;
    ecs.put(2, 7);
    ecs.put(3, 7);
    ecs.code("0" "11" "0" "0"  "0" "0" "10" "0");
    grid.code(flat18); // Left gain is twice the right gain.
    grid.code(flat);
    mix.put(0x40, 8); // Three levels through band 2, two in band 3.
    target.put(0xc0, 8); // Two levels throughout.
    for (auto* high : {&mix, &target}) {
        high->repeat("0001", 64);
        for (unsigned b = 0; b < 2; ++b) {
            high->put(0, 8);
            for (unsigned c = 0; c < 2; ++c) {
                high->put(1, 1);
                high->repeat("0", 128);
            }
        }
        high->repeat(flat, 4);
    }

    Payload mix_left, mix_right, left, right;
    for (auto* first : {&mix_left, &left}) first->repeat("0001", 16);
    for (auto* second : {&mix_right, &right}) {
        second->repeat(flat, 2);
        second->put(0, 8); // Grid 2.
    }
    // Independent source channels with sign changes within both halves.
    const auto mix_ms = mix_left.bytes.size(), mix_lr = mix_right.bytes.size();
    mix_left.put(0, 8);
    mix_right.put(0, 8);
    mix_left.put(1, 1);
    mix_right.put(1, 1);
    for (unsigned i = 0; i < 128; ++i) {
        mix_left.code(i == 69 || i == 91 ? "10" : "11");
        mix_right.code(i == 34 || i == 54 ? "11" : "10");
    }
    const auto target_lr = right.bytes.size();
    left.put(0x18, 8);  // Polarity flag at 48..79.
    right.put(0x2c, 8); // Swap at 32..63 and 80..95.
    left.put(0, 1);
    left.repeat("1", 96);
    right.repeat("0", 97);
    for (auto* first : {&mix_left, &left}) {
        first->put(0, 9); // Band 3, no stereo flags.
        first->repeat("0", 128);
        first->put(0, 8); // Grid 2.
    }
    for (auto* second : {&mix_right, &right}) {
        second->put(0, 9);
        second->repeat("1", 128);
        second->put(0, 24); // Complete secondary band with lookahead.
    }
    Chunks chunks{};
    chunks[11] = ecs.bytes;
    chunks[48] = chunks[49] = grid.bytes;
    chunks[64] = mix.bytes;
    chunks[65] = target.bytes;
    chunks[80] = mix_left.bytes;
    chunks[81] = left.bytes;
    chunks[96] = mix_right.bytes;
    chunks[97] = right.bytes;
    const auto clock = ooa::dts::lbr_clock(48000, 0x18);
    const auto primary = [](unsigned i) {
        const double borrowed = i == 34 || i == 54 ? 0.645 : -0.645;
        return 2 * gain * (i >= 32 && i < 64 ? borrowed : 0.47);
    };
    std::array<float, 4 * 512> out{};
    Residual{}.decode(chunks, 4, 48000, 384000, out, clock);
    for (unsigned i = 0; i < 128; ++i) {
        const bool from_right = i >= 32 && i < 64, from_left = i >= 64 && i < 96;
        const double l = primary(i);
        const double r = gain * (from_left ? (i == 69 || i == 91 ? -0.645 : 0.645) : -0.47);
        const bool swap = from_right || (i >= 80 && i < 96);
        const bool invert = i >= 48 && i < 64;
        near(out[2 * 512 + 256 + i], swap ? r : l);
        near(out[3 * 512 + 256 + i], invert ? -l : swap ? l : r);
        near(out[2 * 512 + 384 + i], -0.47 * gain);
        near(out[3 * 512 + 384 + i], 0.47 * gain);
    }

    // With both mix channels coded, MS alone preserves both borrowed
    // quarters. An LR swap at 32..47 changes the first source channel.
    mix_left.bytes[mix_ms] = 0x18;
    std::array<float, 4 * 512> unchanged{};
    Residual{}.decode(chunks, 4, 48000, 384000, unchanged, clock);
    CHECK(std::equal(out.begin() + 2 * 512, out.end(), unchanged.begin() + 2 * 512));
    mix_left.bytes[mix_ms] = 0;
    mix_right.bytes[mix_lr] = 1u << 2;
    reject(chunks, "unsupported_dts_lbr_replacement_source", 4, 0x18);
    mix_right.bytes[mix_lr] = 0;

    // Band 2 of TS2 has eight flags, one method bit and 96 local
    // samples. Cut the last local sample after the borrowed third quarter.
    const auto partial = chunks[97].first(target_lr + (8 + 1 + 95) / 8);
    chunks[97] = partial;
    reject(chunks, "unsupported_dts_lbr_replacement_target", 4, 0x18);
    chunks[97] = {};
    reject(chunks, "unsupported_dts_lbr_replacement_target", 4, 0x18);

    // Only the primary borrows. Without a balance grid or a complete
    // secondary, both channels reproduce the scaled primary in full.
    Payload left_only;
    left_only.put(2, 7);
    left_only.put(3, 7);
    left_only.code("0" "11" "0" "0" "0000");
    chunks[11] = left_only.bytes;
    for (const auto tail : {Bytes{}, partial}) {
        chunks[97] = tail;
        std::array<float, 4 * 512> shared{};
        Residual{}.decode(chunks, 4, 48000, 384000, shared, clock);
        for (unsigned c : {2u, 3u}) {
            for (unsigned i = 0; i < 128; ++i) {
                near(shared[c * 512 + 256 + i], primary(i));
                near(shared[c * 512 + 384 + i], -0.47 * gain);
            }
        }
    }
}
} // namespace

int main() {
    envelopes();
    prediction();
    entropy();
    grids();
    stereo();
    shared_prediction();
    low_rate_pair();
    reduced_grid(0x04, 32000, 32, 4, 7);
    reduced_grid(0x08, 24000, 16, 2, 5);
    reduced_grid(0x0c, 16000, 16, 4, 7);
    reduced_grid(0x10, 12000, 8, 2, 5);
    four_band_high();
    replacements();
    swapped_replacements();
    reordered_replacements();
}
