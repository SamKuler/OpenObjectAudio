// SPDX-License-Identifier: Apache-2.0
// Rate conversion for ExSS mix voices, checked against an independent direct
// convolution and against analytic tones, sweeps and impulses.
#include "../src/dts/mix_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using ooa::dts::MixResampler;
using Signal = std::vector<float>;
constexpr int half = MixResampler::half_taps;

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// Independent long double Kaiser prototype: 22 kHz cut-off at 96 kHz.
std::vector<long double> reference_taps() {
    const auto i0 = [](long double x) {
        long double sum = 1, term = 1;
        for (int k = 1; k < 200; ++k) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    std::vector<long double> h(2 * half + 1);
    long double sum = 0;
    for (int k = -half; k <= half; ++k) {
        const long double fc = 22000.0L / 96000.0L, x = 2 * fc * k, r = k / static_cast<long double>(half);
        const long double sinc = k ? std::sin(std::numbers::pi_v<long double> * x) /
                                         (std::numbers::pi_v<long double> * x) : 1.0L;
        sum += h[k + half] = 2 * fc * sinc * i0(10.06L * std::sqrt(1 - r * r)) / i0(10.06L);
    }
    for (auto& v : h) v /= sum;
    return h;
}

// Zero-stuffed interpolation or decimation of the whole signal, written as
// the textbook convolution with input sample k at output 2k (or 2m at m).
Signal direct(const Signal& input, unsigned channels, bool up) {
    const auto h = reference_taps();
    const auto frames = static_cast<long>(input.size() / channels);
    const auto out_frames = up ? 2 * frames : frames / 2;
    // Interpolation normalises each output phase to unit DC gain.
    long double gain[2]{};
    for (int j = -half; j <= half; ++j) gain[(j % 2 + 2) % 2] += h[j + half];
    Signal output(static_cast<std::size_t>(out_frames) * channels);
    for (long n = 0; n < out_frames; ++n)
        for (unsigned c = 0; c < channels; ++c) {
            long double acc = 0;
            for (int j = -half; j <= half; ++j) {
                const long t = up ? n - j : 2 * n - j; // Position on the 96 kHz grid.
                if (up && t % 2) continue;
                const long k = up ? t / 2 : t;
                if (k < 0 || k >= frames) continue;
                acc += input[k * channels + c] * h[j + half] / (up ? gain[n % 2] : 1.0L);
            }
            output[n * channels + c] = static_cast<float>(acc);
        }
    return output;
}

// Feed the input in the given chunk pattern and read whenever possible.
Signal stream(const Signal& input, unsigned channels, bool up, const std::vector<unsigned>& chunks,
              std::function<void(MixResampler&)> midway = {}) {
    MixResampler r(up ? 48000 : 96000, up ? 96000 : 48000, channels);
    Signal output;
    const auto frames = input.size() / channels;
    std::size_t at = 0;
    for (std::size_t i = 0; at < frames; ++i) {
        const auto n = std::min<std::size_t>(chunks[i % chunks.size()], frames - at);
        r.push(std::span(input).subspan(at * channels, n * channels));
        at += n;
        const auto part = r.read(static_cast<unsigned>(r.available()));
        output.insert(output.end(), part.begin(), part.end());
        if (i == 3 && midway) midway(r);
    }
    r.end();
    const auto tail = r.read(static_cast<unsigned>(r.available()));
    output.insert(output.end(), tail.begin(), tail.end());
    check(r.available() == 0, "resampler drained");
    return output;
}

Signal tones(unsigned rate, std::size_t frames, const std::vector<double>& freqs, double amplitude = 0.5) {
    const auto channels = freqs.size();
    Signal s(frames * channels);
    for (std::size_t i = 0; i < frames; ++i)
        for (std::size_t c = 0; c < channels; ++c)
            s[i * channels + c] = static_cast<float>(amplitude * std::sin(2 * std::numbers::pi * freqs[c] * i / rate + 0.3 * c));
    return s;
}

double peak_error(const Signal& a, const Signal& b, std::size_t channels, std::size_t skip) {
    double worst = 0;
    const auto frames = std::min(a.size(), b.size()) / channels;
    for (std::size_t i = skip; i + skip < frames; ++i)
        for (std::size_t c = 0; c < channels; ++c)
            worst = std::max(worst, std::abs(static_cast<double>(a[i * channels + c]) - b[i * channels + c]));
    return worst;
}

void prototype_matches_reference() {
    const auto& taps = MixResampler::prototype();
    const auto ref = reference_taps();
    check(taps.size() == ref.size(), "tap count");
    for (std::size_t i = 0; i < taps.size(); ++i) {
        check(std::abs(taps[i] - static_cast<double>(ref[i])) < 1e-15, "prototype tap " + std::to_string(i));
        check(taps[i] == taps[taps.size() - 1 - i], "symmetric prototype");
    }
}

// Streaming in AU-sized and odd chunks equals the whole-signal convolution.
void matches_direct_convolution() {
    for (const bool up : {true, false}) {
        const unsigned rate = up ? 48000 : 96000;
        auto input = tones(rate, 3000, {997.0, 15011.0, up ? 23000.0 : 31000.0});
        input[1500 * 3 + 1] = 0.9f; // An impulse on one channel only.
        const auto expected = direct(input, 3, up);
        for (const auto& chunks : {std::vector<unsigned>{512}, {1024}, {1, 37, 700, 41}, {3000}}) {
            const auto actual = stream(input, 3, up, chunks);
            check(actual.size() == expected.size(), "output length");
            check(peak_error(actual, expected, 3, 0) <= 2e-7, "direct convolution");
        }
    }
}

// Sample k at 48 kHz and 2k at 96 kHz share an instant: an impulse stays
// centred and its response is exactly symmetric.
void alignment() {
    Signal low(2048), high(4096);
    low[1000] = 1.0f;
    auto up = stream(low, 1, true, {512});
    check(std::ranges::max_element(up) - up.begin() == 2000, "48 to 96 kHz impulse centre");
    for (int j = 1; j <= half; ++j) check(up[2000 + j] == up[2000 - j], "48 to 96 kHz symmetry");
    check(up[2000 + half + 1] == 0 && up[2000 - half - 1] == 0, "48 to 96 kHz support");
    high[2000] = 1.0f;
    auto down = stream(high, 1, false, {1024});
    check(std::ranges::max_element(down) - down.begin() == 1000, "96 to 48 kHz impulse centre");
    for (int j = 1; j <= half / 2; ++j) check(down[1000 + j] == down[1000 - j], "96 to 48 kHz symmetry");
    // An odd 96 kHz sample lies halfway between two 48 kHz instants.
    high[2000] = 0.0f;
    high[2001] = 1.0f;
    down = stream(high, 1, false, {1024});
    check(down[1000] == down[1001] && down[1000] > down[999] && down[1001] > down[1002],
          "96 to 48 kHz half-sample position");
}

// Pass band to 20 kHz within 1e-5 of the analytic tone at amplitude 0.5.
void pass_band() {
    const std::vector<double> freqs{1000.0, 10000.0, 19500.0};
    for (const bool up : {true, false}) {
        const unsigned in_rate = up ? 48000 : 96000, out_rate = up ? 96000 : 48000;
        const auto input = tones(in_rate, up ? 6000 : 12000, freqs);
        const auto actual = stream(input, 3, up, {up ? 512u : 1024u});
        const auto expected = tones(out_rate, actual.size() / 3, freqs);
        const auto error = peak_error(actual, expected, 3, 2 * half);
        std::printf("pass band %s: peak error %.3g\n", up ? "48->96" : "96->48", error);
        check(error <= 1e-5, "pass band error");
    }
}

// Decimation rejects 24 to 48 kHz: aliases stay 100 dB below the input.
void aliasing() {
    const std::vector<double> freqs{24500.0, 30000.0, 40000.0, 47000.0};
    const auto actual = stream(tones(96000, 12000, freqs), 4, false, {1024});
    const auto error = peak_error(actual, Signal(actual.size()), 4, 2 * half);
    std::printf("alias peak %.3g (%.1f dB below 0.5)\n", error, 20 * std::log10(0.5 / error));
    check(error <= 5e-6, "alias rejection");
}

Signal sweep(unsigned rate, std::size_t frames, double f0, double f1, double seconds) {
    Signal s(frames);
    const double k = (f1 - f0) / seconds;
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / rate;
        s[i] = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * (f0 * t + k * t * t / 2)));
    }
    return s;
}

// Linear sweeps: the pass band follows the analytic sweep, the stop band of
// the decimator stays below 1e-5, and the 20 to 24 kHz transition is skipped.
void sweeps() {
    const double seconds = 1.0;
    const auto high = sweep(96000, 96000, 20.0, 47980.0, seconds);
    const auto down = stream(high, 1, false, {1024});
    const auto reference = sweep(48000, 48000, 20.0, 47980.0, seconds);
    double pass = 0, stop = 0;
    for (std::size_t i = 2 * half; i + 2 * half < down.size(); ++i) {
        const double f = 20.0 + (47980.0 - 20.0) * i / 48000.0;
        if (f <= 19500) pass = std::max(pass, std::abs(static_cast<double>(down[i]) - reference[i]));
        if (f >= 24500) stop = std::max(stop, std::abs(static_cast<double>(down[i])));
    }
    const auto low = sweep(48000, 48000, 20.0, 23980.0, seconds);
    const auto up = stream(low, 1, true, {512});
    const auto target = sweep(96000, 96000, 20.0, 23980.0, seconds);
    double image = 0;
    for (std::size_t i = 4 * half; i + 4 * half < up.size(); ++i) {
        const double f = 20.0 + (23980.0 - 20.0) * i / 96000.0;
        if (f <= 19500) image = std::max(image, std::abs(static_cast<double>(up[i]) - target[i]));
    }
    std::printf("sweep: 96->48 pass %.3g stop %.3g, 48->96 pass %.3g\n", pass, stop, image);
    check(pass <= 2e-5 && stop <= 1e-5 && image <= 2e-5, "sweep");
}

// Channels stay separate; an inverted copy is inverted exactly.
void channels() {
    for (const bool up : {true, false}) {
        auto input = tones(up ? 48000 : 96000, 4000, {5000.0, 5000.0, 0.0});
        for (std::size_t i = 0; i < 4000; ++i) {
            input[i * 3 + 1] = -input[i * 3];
            input[i * 3 + 2] = 0.0f;
        }
        input[2000 * 3 + 2] = 0.0f;
        const auto output = stream(input, 3, up, {up ? 512u : 1024u});
        for (std::size_t i = 0; i < output.size() / 3; ++i) {
            check(output[i * 3 + 1] == -output[i * 3], "inverted channel");
            check(output[i * 3 + 2] == 0.0f, "silent channel");
        }
    }
}

// A copy taken mid-stream continues exactly like the original (snapshot and
// preroll), and the output length is the exact rate multiple.
void copies_and_length() {
    for (const bool up : {true, false}) {
        const auto input = tones(up ? 48000 : 96000, 5120, {440.0, 12345.0});
        const auto whole = stream(input, 2, up, {up ? 512u : 1024u});
        check(whole.size() == (up ? input.size() * 2 : input.size() / 2), "exact length");
        Signal resumed;
        std::size_t produced = 0;
        stream(input, 2, up, {up ? 512u : 1024u}, [&](MixResampler& r) {
            MixResampler copy = r;
            produced = copy.produced();
            const auto pushed = copy.pushed();
            copy.push(std::span(input).subspan(pushed * 2));
            copy.end();
            resumed = copy.read(static_cast<unsigned>(copy.available()));
        });
        check(Signal(whole.begin() + produced * 2, whole.end()) == resumed, "copy continues identically");
    }
}

void lookahead_is_enforced() {
    MixResampler up(48000, 96000, 1), down(96000, 48000, 1);
    check(up.lookahead() == 40 && down.lookahead() == 80, "lookahead");
    up.push(Signal(512));
    down.push(Signal(1024));
    check(up.available() == 2 * (512 - 40) && down.available() == (1024 - 80 + 1) / 2, "available output");
    bool refused = false;
    try {
        (void)up.read(2 * 512);
    } catch (std::string_view) {
        refused = true;
    }
    check(refused, "read past the lookahead");
    for (const auto& [in, out] : {std::pair{48000u, 48000u}, {44100u, 88200u}, {48000u, 192000u}}) {
        check(!MixResampler::supported(in, out), "unsupported ratio");
    }
    // Constant input stays constant at either rate.
    MixResampler flat(48000, 96000, 1);
    flat.push(Signal(1024, 0.25f));
    const auto out = flat.read(1024);
    for (std::size_t i = 2 * half; i < out.size(); ++i) check(std::abs(out[i] - 0.25f) <= 1e-7f, "DC gain");
}
} // namespace

int main() {
    prototype_matches_reference();
    matches_direct_convolution();
    alignment();
    pass_band();
    aliasing();
    sweeps();
    channels();
    copies_and_length();
    lookahead_is_enforced();
}
