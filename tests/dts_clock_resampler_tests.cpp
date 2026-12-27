// SPDX-License-Identifier: Apache-2.0
// Conversion for independent programmes and 128 ms ExSS assets, checked
// against a continuous-time evaluation and analytic tones.
#include "../src/dts/clock_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using ooa::dts::ClockResampler;
using Signal = std::vector<float>;

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

long double i0(long double x) {
    long double sum = 1, term = 1;
    for (int k = 1; k < 200; ++k) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
    }
    return sum;
}

// Window and sinc in seconds: 72 periods of 44.1 kHz each side, cutoff 21,025 Hz.
// Each output frame is normalised over the inputs inside the window.
Signal reference(const Signal& input, unsigned channels, unsigned in_rate, unsigned out_rate,
                 std::uint64_t first, std::uint64_t count) {
    const long double span = 72.0L / 44100, fc = 21025.0L, beta = 10.5L;
    const auto frames = static_cast<std::int64_t>(input.size() / channels);
    // Tick sizes on the 7,056 kHz clock keep the window edges exact.
    const std::int64_t in_tick = 7056000 / in_rate, out_tick = 7056000 / out_rate, edge = 72 * 160;
    Signal out(count * channels);
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto n = static_cast<std::int64_t>(first + i);
        const auto centre = n * out_tick;
        std::vector<long double> acc(channels);
        long double total = 0;
        for (auto m = (centre - edge) / in_tick - 1; m <= (centre + edge) / in_tick + 1; ++m) {
            const auto ticks = centre - m * in_tick;
            if (ticks < -edge || ticks > edge) continue;
            const long double t = static_cast<long double>(n) / out_rate - static_cast<long double>(m) / in_rate;
            const long double x = 2 * fc * t, r = t / span;
            const long double w = (ticks ? std::sin(std::numbers::pi_v<long double> * x) /
                                               (std::numbers::pi_v<long double> * x) : 1.0L) *
                                  i0(beta * std::sqrt(std::max(0.0L, 1 - r * r))) / i0(beta);
            total += w;
            if (m < 0 || m >= frames) continue;
            for (unsigned c = 0; c < channels; ++c) acc[c] += w * input[m * channels + c];
        }
        for (unsigned c = 0; c < channels; ++c) out[i * channels + c] = static_cast<float>(acc[c] / total);
    }
    return out;
}

double tone(double hz, unsigned rate, std::uint64_t n, double phase = 0) {
    // Reduce the cycle count exactly before scaling, for late positions.
    const auto cycles = static_cast<long double>(n) * hz / rate;
    return std::sin(2 * std::numbers::pi * static_cast<double>(cycles - std::floor(cycles)) + phase);
}

Signal tones(unsigned rate, std::uint64_t first, std::uint64_t frames) {
    Signal s(frames * 2);
    for (std::uint64_t i = 0; i < frames; ++i) {
        s[2 * i] = static_cast<float>(0.5 * tone(997, rate, first + i) + 0.25 * tone(15013, rate, first + i, 1));
        s[2 * i + 1] = static_cast<float>(0.7 * tone(19500, rate, first + i, 0.3));
    }
    return s;
}

// Push in the given chunk sizes and read whatever is ready after each push.
Signal convert(ClockResampler& r, const Signal& input, const std::vector<unsigned>& chunks) {
    Signal out;
    std::size_t at = 0, k = 0;
    const unsigned ch = r.channels();
    while (at < input.size()) {
        const auto take = std::min<std::size_t>(std::size_t{chunks[k++ % chunks.size()]} * ch, input.size() - at);
        r.push({input.data() + at, take});
        at += take;
        const auto ready = r.read(static_cast<unsigned>(r.available()));
        out.insert(out.end(), ready.begin(), ready.end());
    }
    r.end();
    const auto tail = r.read(static_cast<unsigned>(r.available()));
    out.insert(out.end(), tail.begin(), tail.end());
    return out;
}

void test_lengths() {
    // Ten minutes of either clock convert to exactly ten minutes of the other.
    check(ClockResampler::output_length(44100ull * 600, 44100, 48000) == 48000ull * 600, "10 min up");
    check(ClockResampler::output_length(48000ull * 600, 48000, 44100) == 44100ull * 600, "10 min down");
    // The final count fits in 64 bits even when N times the rate does not.
    constexpr std::uint64_t cycles = 1ull << 42;
    check(ClockResampler::output_length(147 * cycles + 1, 44100, 48000) == 160 * cycles + 2, "long up");
    check(ClockResampler::output_length(160 * cycles + 1, 48000, 44100) == 147 * cycles + 1, "long down");
    // Half-open ends round up to the output clock.
    check(ClockResampler::output_length(1, 44100, 48000) == 2, "one frame up");
    check(ClockResampler::output_length(1, 48000, 44100) == 1, "one frame down");
    check(ClockResampler::output_length(147, 44100, 48000) == 160, "147 up");
    check(ClockResampler::output_length(161, 48000, 44100) == 148, "161 down");
    check(ClockResampler::output_length(0, 48000, 44100) == 0, "empty");
    for (const auto [in, out] : {std::pair{44100u, 48000u}, std::pair{48000u, 44100u}}) {
        for (const std::uint64_t frames : {1u, 2u, 146u, 147u, 160u, 4096u, 10007u}) {
            ClockResampler r(in, out, 1);
            const Signal input(frames, 0.25f);
            const auto got = convert(r, input, {1000});
            check(got.size() == ClockResampler::output_length(frames, in, out), "drained length");
            check(r.produced() == got.size() && !r.available(), "drained state");
        }
    }
    // An 11-minute stream read in AU-sized steps keeps the exact count.
    ClockResampler r(48000, 44100, 1);
    const Signal block(4096, 0.0f);
    std::uint64_t total = 0, pushed = 0;
    while (pushed < 48000ull * 661) {
        r.push(block);
        pushed += block.size();
        total += r.read(static_cast<unsigned>(r.available())).size();
    }
    r.end();
    total += r.read(static_cast<unsigned>(r.available())).size();
    check(total == ClockResampler::output_length(pushed, 48000, 44100), "11 min stream");
}

void test_reference() {
    // Short programmes with signal at both ends cover the start, the tail and every phase.
    for (const auto [in, out] : {std::pair{44100u, 48000u}, std::pair{48000u, 44100u}}) {
        Signal input = tones(in, 0, 900);
        input[2 * 450] = 1.0f; // Impulse on the left channel.
        input[2 * 899 + 1] = -1.0f;
        ClockResampler r(in, out, 2);
        const auto got = convert(r, input, {900});
        const auto want = reference(input, 2, in, out, 0, got.size() / 2);
        double worst = 0;
        for (std::size_t i = 0; i < got.size(); ++i) worst = std::max(worst, std::abs(double(got[i]) - want[i]));
        std::printf("%u -> %u: reference %.3g over %zu frames\n", in, out, worst, got.size() / 2);
        check(worst <= 2e-7, "independent reference");
    }
}

void test_chunks() {
    for (const auto [in, out] : {std::pair{44100u, 48000u}, std::pair{48000u, 44100u}}) {
        const auto input = tones(in, 0, 20000);
        ClockResampler whole(in, out, 2);
        const auto expected = convert(whole, input, {20000});
        for (const auto& chunks : {std::vector<unsigned>{1}, {7, 1, 300}, {1024}, {2048, 4096, 512},
                                                   {147}, {160, 3}}) {
            ClockResampler r(in, out, 2);
            check(convert(r, input, chunks) == expected, "chunking changes output");
        }
        // A copy continues independently and exactly.
        ClockResampler a(in, out, 2);
        a.push({input.data(), 2 * 8000});
        auto head = a.read(static_cast<unsigned>(a.available()));
        ClockResampler b = a;
        for (auto* r : {&a, &b}) {
            r->push({input.data() + 2 * 8000, input.size() - 2 * 8000});
            r->end();
        }
        const auto ta = a.read(static_cast<unsigned>(a.available()));
        const auto tb = b.read(static_cast<unsigned>(b.available()));
        check(ta == tb, "copy");
        head.insert(head.end(), ta.begin(), ta.end());
        check(head == expected, "copy continues the stream");
    }
}

void test_ranges() {
    // An interval started at first_output equals the same frames of the whole conversion.
    for (const auto [in, out] : {std::pair{44100u, 48000u}, std::pair{48000u, 44100u}}) {
        const auto input = tones(in, 0, 30000);
        ClockResampler whole(in, out, 2);
        const auto full = convert(whole, input, {30000});
        for (const std::uint64_t start : {0u, 1u, 78u, 79u, 146u, 147u, 160u, 5000u, 12345u, 30000u}) {
            if (start >= full.size() / 2) continue;
            ClockResampler r(in, out, 2, start);
            check(r.produced() == start, "first output");
            // Lowest input inside the window of the first output, on the 7,056 kHz clock.
            const auto lowest = static_cast<std::int64_t>(start * (7056000 / out)) - 72 * 160;
            const auto step = static_cast<std::int64_t>(7056000 / in);
            const auto from = r.first_input();
            check(from == static_cast<std::uint64_t>(lowest <= 0 ? 0 : (lowest + step - 1) / step), "first input");
            const Signal tail(input.begin() + static_cast<std::ptrdiff_t>(2 * from), input.end());
            const auto got = convert(r, tail, {333, 4096});
            check(got.size() == full.size() - 2 * start, "range length");
            check(std::equal(got.begin(), got.end(), full.begin() + static_cast<std::ptrdiff_t>(2 * start)),
                  "range differs from the whole conversion at start " + std::to_string(start));
        }
    }
}

void test_tones() {
    // Zero group delay and the pass band: tones keep phase and level at any
    // position, including three hours in, and images or aliases stay small.
    for (const auto [in, out] : {std::pair{44100u, 48000u}, std::pair{48000u, 44100u}}) {
        for (const std::uint64_t start : {std::uint64_t{0}, std::uint64_t{out} * 3 * 3600 + 7}) {
            ClockResampler r(in, out, 2, start);
            const auto from = r.first_input();
            const auto frames = 12000u;
            const auto input = tones(in, from, frames);
            r.push(input);
            const auto count = static_cast<unsigned>(r.available());
            const auto got = r.read(count);
            double worst = 0;
            // Skip the first output lookahead at position 0, where the input starts.
            const unsigned skip = start ? 0 : r.output_lookahead();
            for (unsigned i = skip; i < count; ++i) {
                const auto n = start + i;
                const auto l = 0.5 * tone(997, out, n) + 0.25 * tone(15013, out, n, 1);
                const auto rr = 0.7 * tone(19500, out, n, 0.3);
                worst = std::max({worst, std::abs(got[2 * i] - l), std::abs(got[2 * i + 1] - rr)});
            }
            std::printf("%u -> %u from %llu: tone error %.3g over %u frames\n", in, out,
                        static_cast<unsigned long long>(start), worst, count - skip);
            check(count > 10000 && worst < 3e-5, "tone phase or level");
        }
    }
    // A 23 kHz tone at 48 kHz lies above the 44.1 kHz Nyquist frequency.
    ClockResampler r(48000, 44100, 1);
    Signal input(48000);
    for (unsigned i = 0; i < input.size(); ++i) input[i] = static_cast<float>(tone(23000, 48000, i));
    r.push(input);
    const auto got = r.read(static_cast<unsigned>(r.available()));
    double peak = 0;
    for (std::size_t i = 200; i < got.size(); ++i) peak = std::max(peak, std::abs(double(got[i])));
    std::printf("48000 -> 44100: 23 kHz alias peak %.3g\n", peak);
    check(peak < 1e-5, "alias");
}

void test_extended_express() {
    double pass_error = 0, alias_peak = 0;
    for (auto regular : {8000u, 16000u, 32000u}) {
        for (auto extended : {12000u, 24000u, 48000u}) {
            for (auto [in, out] : {std::pair{regular, extended}, std::pair{extended, regular}}) {
                const auto low = std::min(in, out);
                const auto lead = (40 * out + low - 1) / low;
                auto filter = ClockResampler::extended(in, out, 2);
                check(filter.output_lookahead() == lead, "extended frame lookahead");
                Signal source;
                for (unsigned n = 0; n < in * 128 / 1000; ++n) {
                    source.push_back(static_cast<float>(tone(low * 5.0 / 12, in, n)));
                    source.push_back(in > out ? static_cast<float>(tone(low * 0.53, in, n)) : 1.0f);
                }
                const auto pcm = convert(filter, source, {1, 191, 513});
                check(pcm.size() == out * 128 / 1000 * 2, "128 ms conversion length");
                for (unsigned n = lead; n + lead < pcm.size() / 2; ++n) {
                    const auto expected = tone(low * 5.0 / 12, out, n);
                    pass_error = std::max(pass_error, std::abs(pcm[2 * n] - expected));
                    if (in > out) alias_peak = std::max(alias_peak, std::abs(double(pcm[2 * n + 1])));
                    else check(pcm[2 * n + 1] == 1.0f, "interpolation phase DC gain");
                }
            }
        }
    }
    std::printf("128 ms: passband peak error %.3g, alias peak %.3g\n", pass_error, alias_peak);
    check(pass_error < 3e-5 && alias_peak < 1e-5, "128 ms frequency response");
}

void test_lookahead() {
    ClockResampler up(44100, 48000, 1), down(48000, 44100, 1);
    check(up.lookahead() == 72 && up.output_lookahead() == 79, "up lookahead");
    check(down.lookahead() == 79 && down.output_lookahead() == 72, "down lookahead");
    // Output n waits for input floor((B n + W) / A).
    up.push(Signal(72, 0.0f));
    check(up.available() == 0, "up needs one more frame");
    up.push(Signal(1, 0.0f));
    check(up.available() == 2, "up first frames");  // Outputs 0 and 1 both end at input 72.
    down.push(Signal(79, 0.0f));
    check(down.available() == 1, "down first frame");
    bool threw = false;
    try {
        (void)down.read(2);
    } catch (std::string_view) {
        threw = true;
    }
    check(threw, "read beyond lookahead");
    down.end();
    threw = false;
    try {
        down.push(Signal(1, 0.0f));
    } catch (std::string_view) {
        threw = true;
    }
    check(threw, "push after end");
    for (const auto [in, out] : {std::pair{48000u, 48000u}, std::pair{44100u, 96000u}, std::pair{32000u, 44100u},
                                 std::pair{88200u, 48000u}, std::pair{44100u, 44100u}, std::pair{32000u, 48000u}}) {
        check(!ClockResampler::supported(in, out), "unsupported pair");
        threw = false;
        try {
            ClockResampler bad(in, out, 2);
        } catch (std::string_view error) {
            threw = error == "unsupported_dts_external_mix_clock";
        }
        check(threw, "rejected pair");
    }
}
} // namespace

int main() {
    try {
        test_lengths();
        test_reference();
        test_chunks();
        test_ranges();
        test_tones();
        test_extended_express();
        test_lookahead();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("dts_clock_resampler: ok");
}
