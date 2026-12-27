// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/ajoc_qmf.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace ooa::ac4;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

AjocFrame parse(std::string_view data, unsigned objects, AjocState& state, bool wet = false) {
    std::vector<std::uint8_t> bytes((data.size() + 7) / 8);
    for (std::size_t i = 0; i < data.size(); ++i)
        if (data[i] == '1') bytes[i/8] |= 0x80 >> (i % 8);
    BitReader bits(bytes);
    CHECK(bits.limit(data.size()));
    auto frame = read_ajoc_matrix(bits, objects, state, wet);
    CHECK(bits.remaining_bits() == 0);
    return frame;
}

void reject(std::string_view data, unsigned objects, AjocState& state, bool wet = false) {
    try {
        (void)parse(data, objects, state, wet);
    } catch (std::string_view) {
        return;
    }
    CHECK(false);
}

bool zero_row(std::span<const AjocGains> row) {
    return row.size() == 5 && std::ranges::all_of(row, [](const auto& gains) { return gains == AjocGains{}; });
}

void matrices() {
    // Sparse rows with two data points, followed by an inactive object.
    // All six dry books have different codewords. DF wraps twice at 51.
    constexpr std::string_view bits =
        "000" "110" "10" "00000" "000000" "11101" "010000"
        "110" "1" "1" "10001" "110" "0" "1" "01000" "1"
        "1010110110110011" "11" "100" "1111" "0" "0"     // 50,0,50 and 30,30,30
        "1" "100" "11" "100" "0" "0" "11" "0"            // 49,1,49 and 25,26,26
        "100100" "101" "100" "1" "101" "0" "100";         // 60,59,60 -> 59,59,61
    AjocState state;
    for (std::size_t i = 0; i < bits.size(); ++i) reject(bits.substr(0, i), 3, state);
    const auto matrix = parse(bits, 3, state);
    CHECK(matrix.points.size() == 2);
    const auto& a = matrix.points[0];
    const auto& b = matrix.points[1];
    CHECK(a.start == 0 && a.length == 1 && b.start == 29 && b.length == 17);
    constexpr double step = 205. / 2048;
    for (unsigned sb = 0; sb < 64; ++sb) {
        const bool mid = sb >= 3 && sb < 14;
        CHECK(a.matrix.dry[0][0][sb] == (mid ? -50 : 50) * step);
        CHECK(b.matrix.dry[0][0][sb] == (mid ? -48 : 48) * step);
        CHECK(a.matrix.dry[0][4][sb] == 10 * step);
        CHECK(b.matrix.dry[0][4][sb] == (sb < 3 ? 0 : 2) * step);
        CHECK(a.matrix.dry[1][1][sb] == (mid ? 9 : 10) * step);
        CHECK(b.matrix.dry[1][1][sb] == (sb < 14 ? 9 : 11) * step);
        CHECK(b.matrix.dry[1][0][sb] == 0);
    }
    CHECK(zero_row(a.matrix.dry[2]) && zero_row(b.matrix.dry[2]));

    // A sparse omission predicts zero gain, so a +10 fine DT on input 2
    // reaches the same level as F0 index 60 on an explicitly coded input.
    const auto next = parse("000" "010" "01" "00000" "000000"
                            "110" "0" "1" "00100" "0" "1" "111100101" "0" "0", 3, state);
    CHECK(next.points[0].matrix.dry[1][2][0] == 10 * step);
    CHECK(next.points[0].matrix.dry[1][2][3] == 0);

    AjocState fresh;
    reject("001", 1, fresh); // Decorrelators.
    reject("000" "1" "11", 1, fresh);
    reject("000" "1" "10" "11111" "000000" "10000" "000000", 1, fresh);
    reject("000" "1" "00" "0", 1, fresh);
    const std::string header = "000" "1" "01" "00000" "000000" "111" "1" "1" "10000";
    reject(header + "0" "1" "11", 1, fresh); // No predictor.
    (void)parse(header + "1" "1010110110110011", 1, fresh);
    reject(header + "0" "1" "11", 1, fresh); // q = 50 + 1.
    // The coarse maximum (50) predicts the fine zero, then fine
    // index 51 returns to coarse index 50 via a signed -1 delta.
    const std::string fine = "000" "1" "01" "00000" "000000" "111" "0" "1" "10000";
    const auto muted = parse(fine + "0" "1" "0", 1, fresh);
    CHECK(zero_row(muted.points.front().matrix.dry[0]));
    const auto up = parse(fine + "0" "1" "100", 1, fresh);
    CHECK(up.points.front().matrix.dry[0][0][0] == step);
    reject(header + "0" "1" "0", 1, fresh); // 51 exceeds the coarse maximum.
    const auto down = parse(header + "0" "1" "100", 1, fresh);
    CHECK(down.points.front().matrix.dry[0][0][0] == 50 * step);

    // Contract [30,31,32] to the single predictor at band index 0.
    // Older entries for bands 1 and 2 cannot be reused after contraction.
    const std::string three = "000" "1" "01" "00000" "000000" "110" "1" "1" "10000";
    const auto seed = three + "1" "1111" "11" "11";
    (void)parse(seed, 1, fresh);
    const auto one = parse(header + "0" "1" "0", 1, fresh);
    CHECK(std::ranges::all_of(one.points.front().matrix.dry[0][0], [](double x) { return x == 1025./1024; }));
    reject(three + "0" "1" "000", 1, fresh);
    (void)parse(seed, 1, fresh); // An absolute update restores all three bands.
    const auto held = parse(three + "0" "1" "000", 1, fresh);
    CHECK(held.points.front().matrix.dry[0][0][63] == 14 * step);
}

void wet_matrices() {
    // All six wet books. The coarse and fine F0/DF words wrap in opposite
    // directions at both band boundaries; the second point uses DT.
    constexpr std::string_view bits =
        "011" "101" "110" "10" "00000" "000000" "11101" "111111"
        "110" "1" "1" "10000" "10" "110" "0" "1" "10000" "11" "1"
        "1111" "00" "11010101100" "101" "100"   // d0: 20,0,20
        "1000" "1" "100" "11" "100"            // d0: 19,1,19
        "100100" "00" "10001011110" "111" "1000" "111" "00" // d0: 0,40,0; d2: 19,19,19
        "1000" "1" "101" "100" "101" "1" "101" "0" "100";  // d0: 1,39,1; d2: 20,19,18
    AjocState state;
    reject(bits, 3, state);
    for (std::size_t i = 0; i < bits.size(); ++i) reject(bits.substr(0, i), 3, state, true);
    const auto frame = parse(bits, 3, state, true);
    const auto& a = frame.points[0].matrix;
    const auto& b = frame.points[1].matrix;
    constexpr double step = 205. / 2048;
    for (unsigned sb = 0; sb < 64; ++sb) {
        const int sign = sb >= 3 && sb < 14 ? -1 : 1;
        const int band = sb < 3 ? 0 : sb < 14 ? 1 : 2;
        CHECK(a.wet[0][0][sb] == sign * 20 * step);
        CHECK(b.wet[0][0][sb] == sign * 18 * step);
        CHECK(a.wet[0][1][sb] == -sign * 20 * step);
        CHECK(b.wet[0][1][sb] == -sign * 19 * step);
        CHECK(a.wet[2][1][sb] == -step && b.wet[2][1][sb] == -band * step);
        // Equal dry gains, opposite wet signs. The contributions add in D.
        CHECK(a.pre[0][0][sb] == 400 * step * step);
        CHECK(b.pre[0][0][sb] == 370 * step * step);
        CHECK(b.pre[2][0][sb] == band * 10 * step * step);
    }
    CHECK(zero_row(a.pre[1]) && zero_row(b.pre[1]));
    CHECK(a.wet[2][0] == AjocGains{} && b.wet[2][2] == AjocGains{});
    (void)parse("011" "101" "110" "00" "0", 3, state, true);
    // Continue d2 from its omitted (zero) target after a zero-point AU.
    constexpr std::string_view dt = "011" "101" "100" "01" "00000" "000000"
                                    "110" "1" "1" "00000" "01" "0" "1" "11" "100" "0";
    const auto next = parse(dt, 3, state, true);
    const auto& wet = next.points.front().matrix.wet[2][0];
    CHECK(wet[0] == 2 * step && wet[3] == -2 * step && wet[14] == 0);
    state = {};
    reject(dt, 3, state, true);
    const auto inactive = parse("011" "111" "000" "01" "00000" "000000" "1", 3, state, true);
    CHECK(zero_row(inactive.points.front().matrix.pre[2]));

    // Dense rows code even the disabled column. Invalid DT must leave
    // the preceding target intact for subsequent prediction.
    state = {};
    const std::string dense = "010" "01" "1" "01" "00000" "000000" "111" "1" "0" "1" "00000";
    reject(dense + "100" "0", 1, state, true);
    const auto both = parse(dense + "0" "11010101100", 1, state, true);
    CHECK(both.points.front().matrix.wet[1][0][0] == 20 * step);
    const std::string delta = "010" "01" "1" "01" "00000" "000000" "111" "1" "1" "00000" "1" "0" "1";
    reject(delta + "11", 1, state, true);
    const auto lower = parse(delta + "100", 1, state, true);
    CHECK(lower.points.front().matrix.wet[1][0][0] == 18 * step);

    // A zero-point AU cannot turn a nonzero target into a zero one.
    reject("010" "00" "1" "00" "0", 1, state, true);
    const auto fade = parse("010" "00" "1" "01" "00000" "111111" "11111" "00000" "1", 1, state, true);
    CHECK(fade.points.front().matrix.wet[1][0] == AjocGains{});
    (void)parse("010" "01" "1" "00" "0", 1, state, true);
    (void)parse("010" "00" "1" "00" "0", 1, state, true);
    // DT +1 starts from the omitted target, independent of the remaining ramp.
    const auto restarted = parse(delta + "11", 1, state, true);
    CHECK(restarted.points.front().matrix.wet[1][0][0] == 2 * step);

    // Removing d1 discards its predictor even on a zero-point frame.
    // It cannot be restored by a hold or a delta against the old target.
    (void)parse("001" "0" "1" "00" "0", 1, state, true);
    reject("010" "01" "1" "00" "0", 1, state, true);
    reject(delta + "11", 1, state, true);
    // On expansion point 0 supplies an absolute zero. The new column
    // can immediately predict +1 at point 1 within the same frame.
    const auto expanded = parse("010" "01" "1" "10" "00000" "000000" "00001" "000000"
                                "11111" "00000" "1" "1" "0" "1" "11", 1, state, true);
    CHECK(expanded.points.back().matrix.wet[1][0][0] == 2 * step);
}

void wet_signals() {
    // Three equal dry rows. The first two add opposite wet gains; the
    // last omits wet entirely. Use one enabled column at different indices.
    std::vector<float> input(2048 * 5);
    for (unsigned i = 0; i < 2048; i += 61) input[i * 5] = .25f;
    const auto decode = [&](const std::string& mask, bool lfe = false) {
        AjocState state;
        const std::string header = "111" + mask + "111";
        const auto first = parse(header + "01" "00000" "111111"
                                 "11111" "10000" "1" "11111" "10000" "1" "11111" "10000" "0"
                                 "1" "1111" "100" "1111" "101" "1111", 3, state, true);
        const auto hold = parse(header + "00" "0", 3, state, true);
        std::vector<float> block(2048 * (5 + lfe));
        for (unsigned i = 0; i < 2048; ++i) {
            block[i * (5 + lfe)] = input[i * 5];
            if (lfe) block[i * 6 + 5] = i % 23 ? .125f : -.375f;
        }
        AjocQmf qmf(3, lfe);
        CHECK(qmf.push(block, first).empty());
        auto out = qmf.push(block, hold);
        const auto tail = qmf.finish(block);
        out.insert(out.end(), tail.begin(), tail.end());
        return out;
    };
    const auto wet = decode("0000100"); // d4 = D2, even with the first four disabled.
    CHECK(wet == decode("0100000"));
    CHECK(wet != decode("1000000"));
    const auto with_lfe = decode("0000100", true);
    AjocState state;
    AjocQmf dry(1);
    CHECK(dry.push(input, parse("000" "1" "01" "00000" "111111" "11111" "10000" "1" "1111",
                                1, state)).empty());
    const std::array blocks{dry.push(input, parse("000" "1" "00" "0", 1, state)), dry.finish(input)};
    CHECK(wet.size() == 3 * 4096 && with_lfe.size() == 4 * 4096);
    for (unsigned i = 0; i < 4096; ++i) {
        const auto reference = blocks[i / 2048][i % 2048];
        CHECK(wet[3 * i + 2] == reference);
        CHECK(std::abs((wet[3 * i] + wet[3 * i + 1]) * .5 - reference) < 3e-8);
        for (unsigned o = 0; o < 3; ++o) CHECK(with_lfe[4 * i + o + 1] == wet[3 * i + o]);
    }
}

void lfe_clock() {
    // Five separate fullband targets, each taking one SIMPLE input.
    // Compare the LFE bypass and every fullband route at all hop phases.
    AjocState state;
    const auto first = parse("000" "11111" "01" "00000" "000000"
                             "11111" "10000" "11111" "01000" "11111" "00100"
                             "11111" "00010" "11111" "00001" "1"
                             "1111" "1111" "1111" "1111" "1111", 5, state, true);
    const auto hold = parse("000" "11111" "00" "0", 5, state, true);
    AjocQmf qmf(5, true);
    std::vector<float> input(2048 * 6);
    CHECK(qmf.push(input, first).empty());
    for (unsigned phase = 0; phase < 64; ++phase) {
        std::fill(input.begin(), input.end(), 0);
        for (unsigned ch = 0; ch < 6; ++ch)
            input[(phase + 64 * ch) * 6 + ch] = ch == 5 ? -.5f : 1.f;
        const auto out = phase == 63 ? qmf.finish(input) : qmf.push(input, hold);
        CHECK(out.size() == 2048 * 6);
        for (unsigned ch = 0; ch < 6; ++ch) {
            const auto peak = 1024 + phase + 64 * ch;
            const auto o = (ch + 1) % 6;
            CHECK(std::abs(out[peak * 6 + o] - (ch == 5 ? -.5 : 1.0009765625)) < 1e-6);
        }
        // Same polyphase position five hops later. LFE must retain the
        // filter pair's sidelobes even though it bypasses the matrix.
        for (unsigned i = 0; i < 2048 - 320; ++i)
            CHECK(std::abs(1.0009765625 * out[(i + 320) * 6] + .5 * out[i * 6 + 1]) < 1e-7);
    }
}

void impulse_clock() {
    // Every polyphase position travels through the full static 5.0 path.
    // The extra IMDCT half lies in the next push or the supplied tail.
    AjocState state;
    const auto frame = parse("000" "1" "01" "00000" "000000" "111" "1" "0" "1"
                             "0" "0" "0" "0" "1111", 1, state);
    const auto hold = parse("000" "1" "00" "0", 1, state);
    AjocQmf qmf(1);
    std::vector<float> in(2048 * 5);
    CHECK(qmf.push(in, frame).empty());
    constexpr double gain = 1.0009765625;
    for (unsigned phase = 0; phase < 64; ++phase) {
        std::fill(in.begin(), in.end(), 0);
        in[phase * 5 + 4] = 1;
        const auto out = phase == 63 ? qmf.finish(in) : qmf.push(in, hold);
        CHECK(out.size() == 2048);
        CHECK(std::abs(out[1024 + phase] - gain) < 1e-6);
        double energy = 0, moment = 0;
        for (unsigned i = 0; i < out.size(); ++i) {
            const double power = double(out[i]) * out[i];
            energy += power;
            moment += power * i;
        }
        CHECK(std::abs(moment / energy - (1024 + phase)) < 1e-6);
    }
    CHECK(qmf.finish(in).empty());
}

// The product of the two printed modulation matrices reduces to a real
// cosine sum. Grouping it by parameter band avoids any FFT or FIR state.
using Bands = std::array<double, 3>;
auto kernel() {
    std::array<Bands, 255> table{};
    for (unsigned i = 0; i < table.size(); ++i)
        for (int k = 0; k < 64; ++k)
            table[i][k < 3 ? 0 : k < 14 ? 1 : 2] +=
                std::cos(std::numbers::pi * (k + .5) * (i - 128.) / 64) / 64;
    return table;
}

void direct_sum() {
    // Three AUs, two objects, one discontinuation and one 64-slot ramp
    // extending through a frame with zero data points into the final tail.
    AjocState state;
    const auto first = parse("000" "11" "01" "00000" "000000"
                             "111" "1" "1" "10000" "110" "0" "1" "01000" "1"
                             "1111" "100100" "101" "100", 2, state);
    const auto second = parse("000" "01" "10" "00011" "000111" "11110" "111111"
                              "110" "0" "1" "01000" "1"
                              "10001010000" "100" "101" "1" "111100101" "111100101" "111100101", 2, state);
    const auto last = parse("000" "01" "00" "0", 2, state);
    struct Pulse { unsigned sample, channel; float amplitude; };
    constexpr Pulse pulses[]{
        {1024, 0, 1}, {1147, 0, -.5f}, {3071, 0, .25f}, {3072, 0, -.5f}, {3200, 0, 1},
        {1037, 1, -.5f}, {1222, 1, .25f}, {3045, 1, 1}, {3072, 1, -.5f}, {3294, 1, .5f},
        {3850, 1, -1}, {5072, 1, 1}, {5510, 1, .5f}, {7165, 1, -.5f},
    };
    std::array<std::vector<float>, 4> input;
    for (auto& block : input) block.resize(2048 * 5);
    for (auto p : pulses) input[p.sample / 2048][p.sample % 2048 * 5 + p.channel] = p.amplitude;
    AjocQmf qmf(2);
    CHECK(qmf.push(input[0], first).empty());
    const std::array out{qmf.push(input[1], second), qmf.push(input[2], last), qmf.finish(input[3])};

    const auto response = kernel();
    std::vector<double> expected(3 * 2048 * 2);
    for (int t = 0; t < 3 * 32 + 5; ++t) {
        const double fade = std::clamp((t - 34) / 8., 0., 1.);
        const double rise = std::max(0., (t - 61) / 64.);
        const double outside = 10 * (1 - 2 * fade + rise);
        const double middle = 9 * (1 - 2 * fade) + 10 * rise;
        for (auto p : pulses) {
            const int tap = 1312 + t * 64 + 63 - static_cast<int>(p.sample);
            if (tap < 0 || tap >= 640) continue;
            for (int j = 0; j < 640; ++j) {
                const int position = t * 64 + j - 289;
                if (position < 0 || position >= 3 * 2048) continue;
                const auto& b = response[static_cast<unsigned>(tap % 128 + j % 128)];
                const double mix = p.channel ? (b[0] + b[2]) * outside + b[1] * middle
                                             : (b[0] + b[1] + b[2]) * (10 * (1 - fade));
                expected[2 * static_cast<unsigned>(position) + p.channel] +=
                    double(p.amplitude) * ajoc::qwin[tap] * ajoc::qwin[j] * mix * (205. / 2048);
            }
        }
    }
    double error{};
    for (unsigned i = 0; i < expected.size(); ++i) {
        CHECK(out[i / 4096].size() == 4096);
        error = std::max(error, std::abs(out[i / 4096][i % 4096] - expected[i]));
    }
    CHECK(error < 1e-7);
    std::cout << "A-JOC direct modulation, maximum PCM error " << error << '\n';
}
} // namespace

int main() try {
    matrices();
    wet_matrices();
    wet_signals();
    impulse_clock();
    lfe_clock();
    direct_sum();
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
