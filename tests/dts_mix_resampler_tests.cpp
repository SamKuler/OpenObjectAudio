// SPDX-License-Identifier: Apache-2.0
// Rate conversion for ExSS mix voices, checked against an independent direct
// convolution and against analytic tones, sweeps and impulses.
#include "../src/mix_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using ooa::MixResampler;
using Signal = std::vector<float>;

struct Clock {
    unsigned low, high;
    int half; // Filter radius on the higher clock.
    long double beta, pass_edge;

    int ratio() const { return static_cast<int>(high / low); }
};

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// Independent long double Kaiser prototype with the midpoint of the transition as cutoff.
std::vector<long double> reference_taps(Clock clock) {
    const auto [low, high, half, beta, pass_edge] = clock;
    const auto i0 = [](long double x) {
        long double sum = 1, term = 1;
        for (int k = 1; k < 200; ++k) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    std::vector<long double> h(2 * half + 1);
    const long double fc = (pass_edge + low / 2.0L) / (2.0L * high);
    long double sum = 0;
    for (int k = -half; k <= half; ++k) {
        const long double x = 2 * fc * k, r = k / static_cast<long double>(half);
        const long double sinc = k ? std::sin(std::numbers::pi_v<long double> * x) /
                                         (std::numbers::pi_v<long double> * x) : 1.0L;
        sum += h[k + half] = 2 * fc * sinc * i0(beta * std::sqrt(1 - r * r)) / i0(beta);
    }
    for (auto& v : h) v /= sum;
    return h;
}

// Zero-stuffed interpolation or decimation of the whole signal.
// Low-rate sample k is at high-rate sample k * ratio.
Signal direct(Clock clock, const Signal& input, unsigned channels, bool up) {
    const int half = clock.half;
    const auto h = reference_taps(clock);
    const auto frames = static_cast<long>(input.size() / channels);
    const int ratio = clock.ratio();
    const auto out_frames = up ? ratio * frames : frames / ratio;
    // The prototype centre is a multiple of the ratio.
    std::vector<long double> gain(ratio);
    for (int j = 0; j <= 2 * half; ++j) gain[j % ratio] += h[j];
    Signal output(static_cast<std::size_t>(out_frames) * channels);
    // Sum only the original input frames whose centres fall in the FIR window.
    const int spacing = up ? ratio : 1;
    for (long n = 0; n < out_frames; ++n) {
        const long t = up ? n : n * ratio;
        const auto first = std::max(0L, (t - half + spacing - 1) / spacing);
        const auto last = std::min(frames - 1, (t + half) / spacing);
        for (unsigned c = 0; c < channels; ++c) {
            long double acc = 0;
            for (long k = first; k <= last; ++k)
                acc += input[k * channels + c] * h[half + t - k * spacing];
            output[n * channels + c] = static_cast<float>(up ? acc / gain[n % ratio] : acc);
        }
    }
    return output;
}

// Feed the input in the given chunk pattern and read whenever possible.
Signal stream(Clock clock, const Signal& input, unsigned channels, bool up, const std::vector<unsigned>& chunks) {
    MixResampler r(up ? clock.low : clock.high, up ? clock.high : clock.low, channels);
    Signal output;
    const auto frames = input.size() / channels;
    std::size_t at = 0;
    for (std::size_t i = 0; at < frames; ++i) {
        const auto n = std::min<std::size_t>(chunks[i % chunks.size()], frames - at);
        r.push(std::span(input).subspan(at * channels, n * channels));
        at += n;
        const auto part = r.read(static_cast<unsigned>(r.available()));
        output.insert(output.end(), part.begin(), part.end());
    }
    r.end();
    const auto tail = r.read(static_cast<unsigned>(r.available()));
    output.insert(output.end(), tail.begin(), tail.end());
    check(r.available() == 0, "resampler drained");
    const auto expected = up ? frames * clock.ratio() : frames / clock.ratio();
    check(output.size() == expected * channels && r.produced() == expected, "exact output length");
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
    const auto frames = a.size() / channels;
    check(a.size() == b.size() && frames > 2 * skip, "signal comparison range");
    for (std::size_t i = skip * channels; i < a.size() - skip * channels; ++i) {
        const double error = std::abs(static_cast<double>(a[i]) - b[i]);
        if (!std::isfinite(error)) throw std::runtime_error("non-finite sample");
        worst = std::max(worst, error);
    }
    return worst;
}

void prototype_matches_reference(Clock clock) {
    const MixResampler down(clock.high, clock.low, 1);
    const auto& taps = down.prototype();
    const auto ref = reference_taps(clock);
    check(taps.size() == ref.size(), "tap count");
    for (std::size_t i = 0; i < taps.size(); ++i) {
        check(std::abs(taps[i] - static_cast<double>(ref[i])) < 1e-15, "prototype tap " + std::to_string(i));
        check(taps[i] == taps[taps.size() - 1 - i], "symmetric prototype");
    }
}

// Scan the eight distinct FIR designs on a 1 Hz grid, including both band edges.
// The interpolator's zero insertion reduces the signal gain by the rate ratio.
void frequency_response(Clock clock) {
    const MixResampler down(clock.high, clock.low, 1);
    const auto& h = down.prototype();
    const int half = clock.half, ratio = clock.ratio();
    std::vector<double> dc(ratio), interpolated(h.size());
    for (int j = 0; j <= 2 * half; ++j) dc[j % ratio] += h[j];
    for (int j = 0; j <= 2 * half; ++j) interpolated[j] = h[j] / (dc[j % ratio] * ratio);
    double ripple = 0, stop = 0;
    const double nyquist = clock.low / 2.0;
    const auto measure = [&](double hz) {
        const double cosine = std::cos(2 * std::numbers::pi * hz / clock.high);
        double previous = 1, current = cosine;
        double dec = h[half], interp = interpolated[half];
        for (int j = 1; j <= half; ++j) {
            dec += 2 * h[half + j] * current;
            interp += (interpolated[half - j] + interpolated[half + j]) * current;
            // cos((j + 1) w) = 2 cos(w) cos(j w) - cos((j - 1) w).
            const double next = 2 * cosine * current - previous;
            previous = current;
            current = next;
        }
        for (double gain : {dec, interp}) {
            if (hz <= clock.pass_edge) {
                if (!(gain > 0)) throw std::runtime_error("non-positive pass band response");
                ripple = std::max(ripple, std::abs(20 * std::log10(gain)));
            }
            if (hz >= nyquist) stop = std::max(stop, std::abs(gain));
        }
    };
    for (unsigned hz = 0; hz <= clock.high / 2; ++hz) measure(hz);
    if (clock.low % 2) measure(nyquist); // 5512.5 Hz is between grid points.
    std::printf("%u/%u Hz: pass ripple %.8f dB, stop peak %.3f dB\n",
                clock.low, clock.high, ripple, 20 * std::log10(stop));
    check(ripple <= 0.0001 && stop <= 1e-5, "pass band ripple and stop band rejection");
}

// Streaming in AU-sized and odd chunks equals the whole-signal convolution.
void matches_direct_convolution(Clock clock) {
    for (const bool up : {true, false}) {
        const unsigned rate = up ? clock.low : clock.high;
        const unsigned frames = up ? 1031 : std::max(1024, 256 * clock.ratio()) + 3;
        auto input = tones(rate, frames, {997.0, 0.31 * clock.low, (up ? 0.47 : 0.7) * clock.low});
        input[(frames / 2) * 3 + 1] = 0.9f; // An impulse on one channel only.
        const auto expected = direct(clock, input, 3, up);
        for (const auto& chunks : {std::vector<unsigned>{512}, {1024}, {1, 37, 700, 41}, {frames}}) {
            const auto actual = stream(clock, input, 3, up, chunks);
            check(peak_error(actual, expected, 3, 0) <= 2e-7, "direct convolution");
        }
    }
}

// Check both clocks at a common instant, and an input exactly halfway
// between decimated output frames.
void alignment(Clock clock) {
    const int half = clock.half, ratio = clock.ratio();
    constexpr int k = 127;
    const int centre = k * ratio;
    Signal low(256), high(256 * ratio);
    low[k] = 1.0f;
    const auto up = stream(clock, low, 1, true, {89});
    check(std::ranges::max_element(up) - up.begin() == centre, "interpolation impulse centre");
    for (int j = 1; j <= half; ++j) check(up[centre + j] == up[centre - j], "interpolation symmetry");
    check(up[centre + half + 1] == 0 && up[centre - half - 1] == 0, "interpolation support");
    high[centre] = 1.0f;
    auto down = stream(clock, high, 1, false, {173});
    check(std::ranges::max_element(down) - down.begin() == k, "decimation impulse centre");
    for (int j = 1; j <= half / ratio; ++j) check(down[k + j] == down[k - j], "decimation symmetry");
    high[centre] = 0.0f;
    high[centre + ratio / 2] = 1.0f;
    down = stream(clock, high, 1, false, {1024});
    check(down[k] == down[k + 1] && down[k] > down[k - 1] && down[k + 1] > down[k + 2],
          "decimation half-sample position");
}

// Include the pass-band edge at each lower rate.
void pass_band(Clock clock) {
    const double edge = static_cast<double>(clock.pass_edge);
    const std::vector<double> freqs{1000.0, edge * 0.5, edge * 0.975, edge};
    for (const bool up : {true, false}) {
        const unsigned in_rate = up ? clock.low : clock.high, out_rate = up ? clock.high : clock.low;
        const auto input = tones(in_rate, up ? 512 : 512 * clock.ratio(), freqs);
        const auto actual = stream(clock, input, freqs.size(), up, {up ? 512u : 1024u});
        const auto expected = tones(out_rate, actual.size() / freqs.size(), freqs);
        const auto error = peak_error(actual, expected, freqs.size(), up ? clock.half : clock.half / clock.ratio());
        std::printf("pass band %u->%u: peak error %.3g\n", in_rate, out_rate, error);
        check(error <= 1e-5, "pass band error");
    }
}

// Decimation rejects aliases from the lower Nyquist frequency onwards.
void aliasing(Clock clock) {
    const std::vector<double> freqs{clock.low / 2.0 + 500, 0.625 * clock.low, 5.0 * clock.low / 6,
                                    clock.high / 2.0 - 1000, clock.low / 2.0};
    const auto input = tones(clock.high, 512 * clock.ratio(), freqs);
    const auto actual = stream(clock, input, freqs.size(), false, {1024});
    const auto error = peak_error(actual, Signal(actual.size()), freqs.size(), clock.half / clock.ratio());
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

// Limit the one-second chirp so a full window spans at most a quarter
// of the transition band. The FIR scan covers all images.
void sweeps(Clock clock) {
    const int half = clock.half, radius = half / clock.ratio();
    const double transition = clock.low / 2.0 - static_cast<double>(clock.pass_edge);
    const double sweep_limit = transition * clock.low / (8 * radius);
    const double high_end = std::min({clock.high / 2.0, 2.0 * clock.low, sweep_limit}) - 20.0;
    const double low_end = clock.low / 2.0 - 20;
    const double pass_limit = 0.975 * static_cast<double>(clock.pass_edge);
    const auto high = sweep(clock.high, clock.high, 20.0, high_end, 1.0);
    const auto down = stream(clock, high, 1, false, {1024});
    const auto reference = sweep(clock.low, clock.low, 20.0, high_end, 1.0);
    double pass = 0, stop = 0;
    for (std::size_t i = radius; i + radius < down.size(); ++i) {
        const double f = 20.0 + (high_end - 20.0) * i / clock.low;
        if (f <= pass_limit) pass = std::max(pass, std::abs(static_cast<double>(down[i]) - reference[i]));
        if (f >= 0.51 * clock.low) stop = std::max(stop, std::abs(static_cast<double>(down[i])));
    }
    const auto low = sweep(clock.low, clock.low, 20.0, low_end, 1.0);
    const auto up = stream(clock, low, 1, true, {512});
    const auto target = sweep(clock.high, clock.high, 20.0, low_end, 1.0);
    double image = 0;
    for (std::size_t i = half; i + half < up.size(); ++i) {
        const double f = 20.0 + (low_end - 20.0) * i / clock.high;
        if (f <= pass_limit) image = std::max(image, std::abs(static_cast<double>(up[i]) - target[i]));
    }
    std::printf("sweep: %u->%u pass %.3g stop %.3g, %u->%u pass %.3g\n",
                clock.high, clock.low, pass, stop, clock.low, clock.high, image);
    check(pass <= 2e-5 && stop <= 1e-5 && image <= 2e-5, "sweep");
}

// Channels stay separate; an inverted copy is inverted exactly.
void channels(Clock clock) {
    for (const bool up : {true, false}) {
        const double f = 0.125 * clock.low;
        auto input = tones(up ? clock.low : clock.high, up ? 512 : 512 * clock.ratio(), {f, f, 0.0});
        for (std::size_t i = 0; i < input.size() / 3; ++i) {
            input[i * 3 + 1] = -input[i * 3];
            input[i * 3 + 2] = 0.0f;
        }
        const auto output = stream(clock, input, 3, up, {up ? 512u : 1024u});
        for (std::size_t i = 0; i < output.size() / 3; ++i) {
            check(output[i * 3 + 1] == -output[i * 3], "inverted channel");
            check(output[i * 3 + 2] == 0.0f, "silent channel");
        }
    }
}

// Copy with unread output after a long prefix. The split lies between
// interpolation phases or between the input samples retained by decimation.
void copies_and_length(Clock clock) {
    for (const bool up : {true, false}) {
        const unsigned in_rate = up ? clock.low : clock.high, out_rate = up ? clock.high : clock.low;
        // Compact the retained history even at 16:1, then clone partway
        // through a phase cycle with more input still to come.
        constexpr unsigned split = 7169, frames = 8192;
        const auto input = tones(in_rate, frames, {440.0, 0.27 * clock.low});
        const auto whole = stream(clock, input, 2, up, {frames});
        MixResampler original(in_rate, out_rate, 2);
        original.push(std::span(input).first(2 * split));
        const auto prefix = original.read(static_cast<unsigned>(original.available()) - 3);
        MixResampler copy = original;
        for (auto* branch : {&copy, &original}) {
            check(branch->pushed() == split && 2 * branch->produced() == prefix.size(), "snapshot position");
            branch->push(std::span(input).subspan(2 * split));
            branch->end();
            Signal result = prefix;
            while (branch->available()) {
                const auto available = static_cast<unsigned>(branch->available());
                const auto part = branch->read(branch == &copy ? available : std::min(37u, available));
                result.insert(result.end(), part.begin(), part.end());
            }
            check(result == whole, "snapshot and odd-sized reads match continuous output");
        }
    }
}

void lookahead_is_enforced(Clock clock) {
    MixResampler up(clock.low, clock.high, 1), down(clock.high, clock.low, 1);
    const auto half = static_cast<unsigned>(clock.half), ratio = static_cast<unsigned>(clock.ratio());
    check(up.lookahead() == half / ratio && down.lookahead() == half, "input lookahead");
    check(up.output_lookahead() == half && down.output_lookahead() == half / ratio, "output lookahead");
    up.push(Signal(half / ratio));
    down.push(Signal(half));
    check(!up.available() && !down.available(), "waiting for first complete filter window");
    up.push(Signal(1));
    down.push(Signal(1));
    check(up.available() == ratio && down.available() == 1, "first complete window");
    bool refused = false;
    try {
        (void)up.read(ratio + 1);
    } catch (std::string_view) {
        refused = true;
    }
    check(refused, "read past the lookahead");
    // Check unit DC gain on all phases and in both directions.
    for (bool interpolate : {true, false}) {
        const auto flat = stream(clock, Signal(interpolate ? 256 : 256 * ratio, 0.25f), 1, interpolate, {37});
        const auto skip = interpolate ? half : half / ratio;
        for (std::size_t i = skip; i + skip < flat.size(); ++i)
            check(std::abs(flat[i] - 0.25f) <= 1e-7f, "DC gain");
    }
}
} // namespace

int main() {
    for (auto [first, last] : {std::pair{8000u, 128000u}, {12000u, 192000u}, {11025u, 176400u}}) {
        const bool narrow = first == 11025;
        const unsigned reference = narrow ? 44100 : 48000;
        for (unsigned low = first; low < last; low *= 2) {
            for (unsigned high = 2 * low; high <= last; high *= 2) {
                const auto ratio = high / low;
                const Clock clock{low, high, (narrow ? 72 : 40) * static_cast<int>(ratio),
                                  narrow ? 10.5L : 10.06L, 20000.0L * low / reference};
                check(MixResampler::supported(low, high) && MixResampler::supported(high, low), "same-family rates");
                prototype_matches_reference(clock);
                // The 8 and 12 kHz families share normalised coefficients.
                // Scan each design at the reference rate, or the highest available rate below it.
                if (first != 8000 && low == std::min(reference, last / ratio)) {
                    frequency_response(clock);
                    sweeps(clock);
                }
                matches_direct_convolution(clock);
                alignment(clock);
                pass_band(clock);
                aliasing(clock);
                channels(clock);
                copies_and_length(clock);
                lookahead_is_enforced(clock);
            }
        }
    }
    for (const auto& [in, out] : {std::pair{48000u, 48000u}, {44100u, 96000u}, {48000u, 88200u},
                                  {32000u, 96000u}, {11025u, 48000u}, {96000u, 384000u}}) {
        check(!MixResampler::supported(in, out) && !MixResampler::supported(out, in), "unsupported ratio");
    }
}
