// SPDX-License-Identifier: Apache-2.0
#include <ooa/joc_signal_decoder.hpp>
#include <ooa/qmf.hpp>
#include OOA_TEST_ETSI_HEADER

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace {
using namespace ooa;
using ooa::etsi_ts103420::prot64;
using Status = JocSignalStatus;
using Boundary = JocSignalBoundary;
using Role = SpeakerRole;
using Pcm = std::vector<std::vector<float>>;
constexpr int frame = 1536;
constexpr int delay = 577;
constexpr int tail = 1152;
std::size_t samples_compared{};
double worst_error{};

void check(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

std::vector<Role> roles(unsigned config) {
    std::vector<Role> result{Role::front_left, Role::front_right, Role::centre,
                             Role::surround_left, Role::surround_right};
    if (config == 1) result.insert(result.end(), {Role::rear_left, Role::rear_right});
    if (config == 2 || config == 4)
        result.insert(result.end(), {Role::top_front_left, Role::top_front_right});
    return result;
}

Pcm signal(std::size_t planes, int part) {
    Pcm samples(planes, std::vector<float>(frame));
    for (std::size_t ch = 0; ch < planes; ++ch) {
        for (int i = 0; i < frame; ++i)
            samples[ch][i] = static_cast<float>(0.09 * std::sin((0.011 + 0.035 * ch) * (i + part * frame))
                               + 0.017 * std::cos((0.19 + 0.039 * ch) * (i + part * frame)));
        samples[ch][(ch * 113 + part * 179) % frame] += 0.45F;
        samples[ch].back() += static_cast<float>(0.1 * (ch + 1));
    }
    return samples;
}

// Source planes, layout entries and signal IDs deliberately use different orders.
std::shared_ptr<const SceneFrame> base(const Pcm& pcm, std::vector<Role> labels, std::int64_t at,
                                       std::uint64_t epoch = 8, unsigned rate = 48000,
                                       bool alias = false,
                                       SurroundReference reference = SurroundReference::as_labelled) {
    if (labels.size() + 1 == pcm.size()) labels.push_back(Role::lfe);
    check(labels.size() == pcm.size(), "fixture channel count");
    SceneFrameData data;
    data.info = {epoch, rate, at, static_cast<std::uint32_t>(pcm.front().size()), {}};
    DirectSpeakers bed;
    bed.surround_reference = reference;
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        const auto ch = (i + 3) % pcm.size();
        const auto id = SignalId{31 + ch * 2};
        data.planes.push_back({id, pcm[ch]});
        bed.layout.push_back({labels[ch], {}, 0});
        bed.signals.push_back(id);
    }
    std::ranges::reverse(data.planes);
    if (alias) bed.signals.back() = bed.signals.front();
    data.elements.push_back({ElementId{79}, std::move(bed)});
    auto result = SceneFrame::create(data);
    check(bool(result), "valid source frame");
    return result.frame;
}

std::size_t selected(std::size_t row, std::size_t channels) {
    return (channels - 1 - row % channels);
}

// A different endpoint per row and parameter band. Coarse quantizer units.
int step(std::size_t row, unsigned band, int part, int point) {
    return (1 + static_cast<int>((row * 3 + band * 2) % 7)) * (point ? 2 : -1) + part;
}

struct GainCode {
    unsigned x, y;
    double printed, encoded;
};
constexpr GainCode unity{4, 0, 1, 1}, boosted{5, 6, 1.375, 2.375};

JocDecodedFrame parameters(unsigned config, unsigned seq, int part, std::size_t row_count = 0,
                           GainCode gain = unity) {
    JocDecodedFrame joc;
    joc.downmix_config = config;
    joc.channels = static_cast<unsigned>(roles(config).size());
    joc.sequence_count = seq;
    joc.clip_gain_x = gain.x;
    joc.clip_gain_y = gain.y;
    joc.clip_gain = gain.printed;
    joc.objects.resize(row_count ? row_count : joc.channels);
    for (std::size_t i = 0; i < joc.objects.size(); ++i) {
        auto& row = joc.objects[i];
        row.side_info_present = true;
        row.sparse = (i % 2 == 0);
        row.band_count = 3;
        row.quantization_steps = 96;
        row.data_points = 2;
        row.slope = part == 0 ? JocSlope::smooth : JocSlope::steep;
        row.offsets = {4, 30};
        row.coefficients.assign(2 * joc.channels * 3, 48);
        for (int p = 0; p < 2; ++p)
            for (unsigned b = 0; b < 3; ++b)
                row.coefficients[(p * joc.channels + selected(i, joc.channels)) * 3 + b] =
                    static_cast<std::uint8_t>(48 + step(i, b, part, p));
    }
    return joc;
}

// Independent realization: QMF banks coupled by per-band scalar weights for the
// known fixture, with explicit endpoint history and independent LFE delay.
Pcm reference(const Pcm& first, const Pcm& second, std::size_t channels, std::size_t rows,
              std::array<double, 2> gains, bool shifted) {
    auto restored = [&](std::size_t ch, int sample) {
        if (sample < frame) return first[ch][sample] * gains[0];
        const int n = sample - frame;
        const double gain = n < 256 ? ((256 - n) * gains[0] + n * gains[1]) / 256 : gains[1];
        return second[ch][n] * gain;
    };
    std::vector<QmfAnalysis> a;
    std::vector<QmfSynthesis> s;
    for (std::size_t i = 0; i < channels; ++i) a.emplace_back(prot64);
    for (std::size_t i = 0; i < rows; ++i) s.emplace_back(prot64);
    const int slots = 48 + (shifted ? 38 : 18);
    Pcm out(rows + (first.size() > channels), std::vector<float>(slots * 64));
    std::vector<std::vector<JocQmfSlot>> analysis(channels, std::vector<JocQmfSlot>(slots));
    for (std::size_t ch = 0; ch < channels; ++ch) {
        for (int t = 0; t < slots; ++t) {
            std::array<double, 64> x{};
            for (int j = 0; t < 48 && j < 64; ++j)
                x[j] = restored(ch, t * 64 + j);
            a[ch].process(x, analysis[ch][t]);
        }
    }
    // Direct centered convolution on the full analysis sequence. The measured
    // coefficient vector is rounded to nine decimals for this PCM oracle.
    constexpr std::complex<double> lowband[]{
        {.094750294,-1.196151944}, {.092474810,-.183549131}, {.085923142,-.151178130},
        {.075850159,-.111305045}, {.063397635,-.075060834}, {.049866221,-.047560993},
        {.036590776,-.028750948}, {.024629153,-.016459238}, {.014842188,-.008773880},
        {.007468491,-.004102010}, {.002710253,-.001625664}};
    for (int t = 0; t < slots; ++t) {
        for (std::size_t r = 0; r < rows; ++r) {
            JocQmfSlot z;
            for (int k = 0; k < 64; ++k) {
                const unsigned b = k < 3 ? 0 : (k < 14 ? 1 : 2);
                const double first0 = step(r, b, 0, 0), first1 = step(r, b, 0, 1);
                double gain;
                if (t < 12) gain = (t + 1) * first0 / 12;
                else if (t < 24) gain = ((23 - t) * first0 + (t - 11) * first1) / 12;
                else if (t < 28) gain = first1;
                else if (t < 48) gain = step(r, b, 1, 0);
                else gain = step(r, b, 1, 1);
                const auto ch = selected(r, channels);
                const int center = shifted ? t - 10 : t;
                std::complex<double> sample = center >= 0 ? analysis[ch][center][k] : 0.;
                if (shifted && (ch == 3 || ch == 4)) {
                    if (k == 0) {
                        sample = {};
                        for (int d = -10; d <= 10; ++d) {
                            const int index = center - d;
                            if (index >= 0)
                                sample += lowband[std::abs(d)] * analysis[ch][index][0];
                        }
                    } else {
                        sample *= std::complex<double>(0, -1);
                    }
                }
                z[k] = sample * (gain * 820 / 4096);
            }
            std::array<double, 64> pcm;
            s[r].process(z, pcm);
            for (int j = 0; j < 64; ++j) out[r][t * 64 + j] = static_cast<float>(pcm[j]);
        }
    }
    if (first.size() > channels) {
        for (int n = 0; n < 2 * frame; ++n)
            out.back()[n + (shifted ? 1217 : delay)] = static_cast<float>(restored(channels, n));
    }
    return out;
}

void compare(const Pcm& actual, const Pcm& expected, double tolerance = 0) {
    check(actual.size() == expected.size(), "output plane count");
    for (std::size_t p = 0; p < actual.size(); ++p) {
        check(actual[p].size() == expected[p].size(), "output plane length");
        for (std::size_t n = 0; n < actual[p].size(); ++n) {
            double error = std::abs(static_cast<double>(actual[p][n]) - expected[p][n]);
            check(error <= tolerance, "output sample differs");
            worst_error = std::max(worst_error, error);
            ++samples_compared;
        }
    }
}

void append(Pcm& output, const JocSignalBlock& block) {
    output.resize(block.row_count() + !block.lfe().empty());
    for (std::size_t r = 0; r < block.row_count(); ++r)
        output[r].insert(output[r].end(), block.row(r).begin(), block.row(r).end());
    if (!block.lfe().empty())
        output.back().insert(output.back().end(), block.lfe().begin(), block.lfe().end());
}

// Both decode and drain can be read in slices, including one sample and cuts
// across the 64-sample QMF phase and the 577-sample bypass delay.
Pcm run_pair(JocSignalDecoder& worker, unsigned config, bool with_lfe, std::size_t chunk,
             const std::array<GainCode, 2>& codes, std::array<double, 2> gains) {
    const auto labels = roles(config);
    const auto profile = config >= 3 ? JocSignalProfile::ooa_phase_48k_v1 : JocSignalProfile::unshifted;
    const JocSignalTiming timing = config >= 3 ? JocSignalTiming{1217, 2432} : JocSignalTiming{};
    const auto rows = config == 2 ? 16 : labels.size();
    const auto a = signal(labels.size() + with_lfe, 0), b = signal(a.size(), 1);
    const std::int64_t origin = -123456789012LL;
    int consumed{};
    Pcm actual;
    check(worker.receive(1).status == Status::need_input, "initial need input");
    for (int part = 0; part < 2; ++part) {
        auto params = parameters(config, part == 0 ? 1023 : 1, part, rows, codes[part]);
        const auto reference = config == 1 ? SurroundReference::side_pair : SurroundReference::as_labelled;
        const auto& input = part ? b : a;
        auto source = base(input, labels, origin + part * frame, 8, 48000, false, reference);
        check(worker.submit(params, *source) == Status::ok, "accepted parameter and PCM frame");
        for (std::size_t ch = 0; ch < input.size(); ++ch) {
            const auto& retained = source->plane(SignalId{31 + ch * 2})->samples;
            check(std::memcmp(retained.data(), input[ch].data(), frame * sizeof(float)) == 0,
                  "caller retains bit-identical encoded base presentation");
        }
        if (part == 0) {
            auto next = parameters(config, 1, 1, rows, codes[1]);
            auto next_source = base(b, labels, origin + frame, 8, 48000, false, reference);
            check(worker.submit(next, *next_source) == Status::need_output, "retry changed gain after output");
        }
        params.objects.clear();
        source.reset();
        if (part == 1) worker.finish();
        while (consumed < (part + 1) * frame) {
            check(worker.receive(0).status == Status::invalid_chunk_size, "zero chunk preserves output");
            auto result = worker.receive(chunk);
            const auto& info = result.block.info();
            check(result.status == Status::ok && info.sample_count > 0 && !info.filter_tail &&
                  info.start_sample == origin + consumed - timing.delay_samples && info.epoch == 8 &&
                  info.sample_rate == 48000 && info.profile == profile && info.timing == timing,
                  "regular output clock and active signal profile");
            check(info.boundary == (consumed == 0 ? Boundary::stream_start : Boundary::continuous),
                  "first slice boundary, 1023 to 1 continuity");
            consumed += info.sample_count;
            append(actual, result.block);
        }
    }
    worker.finish();
    while (consumed < 2 * frame + timing.tail_samples) {
        auto result = worker.receive(chunk);
        const auto& info = result.block.info();
        check(result.status == Status::ok && info.sample_count > 0 && info.filter_tail &&
              info.start_sample == origin + consumed - timing.delay_samples &&
              info.boundary == Boundary::continuous && info.profile == profile && info.timing == timing,
              "tail on contiguous media clock");
        append(actual, result.block);
        consumed += info.sample_count;
    }
    check(consumed == 2 * frame + timing.tail_samples && worker.receive(1).status == Status::end_of_stream &&
          worker.receive(99).status == Status::end_of_stream, "exact stable EOF");
    const auto expected = reference(a, b, labels.size(), rows, gains, config >= 3);
    compare(actual, expected, 2e-7);
    if (config >= 3) {
        const auto row = labels.size() - 1 - 3; // Ls
        const auto& observed = actual[row];
        const auto& ideal = expected[row];
        double energy = 0, residual = 0;
        for (std::size_t n = ideal.size() - 64; n < ideal.size(); ++n) {
            energy += double(ideal[n]) * ideal[n];
            residual += std::pow(double(observed[n]) - ideal[n], 2);
        }
        check(energy > 0 && residual < 1e-10 * energy, "last surround tail hop retains signal");
    }
    if (with_lfe) check(actual.back() == expected.back(), "sample-exact restored LFE including delay and tail");
    return actual;
}

void gain_vectors() {
    constexpr GainCode min{0,0,1,.0625}, low{0,31,1.060546875,.123046875},
                       high{7,0,1,8}, max{7,31,8.75,15.75};
    constexpr std::array pairs{std::array{boosted, low}, std::array{min, max}, std::array{high, unity}};
    for (unsigned config : {0, 1, 2, 3, 4}) {
        const auto& codes = pairs[config % pairs.size()];
        for (bool lfe : {false, true}) {
            for (bool printed : {false, true}) {
                const auto gains = printed ? std::array{codes[0].printed, codes[1].printed}
                                           : std::array{codes[0].encoded, codes[1].encoded};
                Pcm full;
                for (std::size_t chunk : {1536, 257, 1}) {
                    auto window = prot64;
                    auto worker = printed ? JocSignalDecoder(window, {JocClipGainInterpretation::etsi_103420})
                                          : JocSignalDecoder(window);
                    window.fill(0);
                    auto pcm = run_pair(worker, config, lfe, chunk, codes, gains);
                    if (chunk == 1536) full = std::move(pcm);
                    else compare(pcm, full);
                }
            }
        }
    }
}

Pcm full_output(JocSignalDecoder& worker, Boundary expected) {
    auto block = worker.receive(frame);
    check(block.status == Status::ok && block.block.info().boundary == expected, "expected boundary");
    Pcm result;
    append(result, block.block);
    worker.finish();
    auto last = worker.receive(block.block.info().timing.tail_samples);
    check(last.status == Status::ok && last.block.info().filter_tail, "finished sequence tail");
    append(result, last.block);
    check(worker.receive(1).status == Status::end_of_stream, "finished sequence end");
    return result;
}

void boundaries() {
    const auto old = base(signal(6, 0), roles(0), 100);
    const auto previous = parameters(0, 20, 0, 0, {7, 31, 8.75, 15.75});
    for (int change = 0; change < 10; ++change) {
        unsigned config = change == 5 ? 1 : 0;
        bool lfe = change != 7;
        auto next = parameters(config, change == 0 ? 25 : 21, 1, change == 4 ? 2 : 5, boosted);
        if (change == 1) next.reset_history = true;
        if (change == 8) next.sequence_count = 0;
        auto src = base(signal(roles(config).size() + lfe, 1), roles(config),
                        100 + frame + (change == 2), change == 3 ? 9 : 8,
                        change == 6 ? 44100 : 48000);
        const JocSignalOptions options{JocClipGainInterpretation::etsi_103420};
        JocSignalDecoder worker(prot64, options), fresh(prot64, options);
        check(worker.submit(previous, *old) == Status::ok, "previous sequence accepted");
        check(worker.receive(frame).status == Status::ok, "regular output before boundary");
        if (change == 9) worker.reset();
        check(worker.submit(next, *src) == Status::ok && fresh.submit(next, *src) == Status::ok,
              "accept boundary frame");
        auto expected = change >= 4 && change <= 7 ? Boundary::configuration_change : Boundary::discontinuity;
        if (change == 9) expected = Boundary::stream_start;
        compare(full_output(worker, expected), full_output(fresh, Boundary::stream_start));
    }
}

void validation_and_ownership(unsigned config) {
    const JocSignalTiming timing = config == 3 ? JocSignalTiming{1217, 2432} : JocSignalTiming{};
    auto params = parameters(config, 0, 0, 0, {0, 31, 1.060546875, .123046875});
    auto src = base(signal(6, 0), roles(config), 0);
    const auto next = parameters(config, 1, 1, 0, boosted);
    auto next_base = base(signal(6, 1), roles(config), frame);
    JocSignalDecoder worker(prot64), control(prot64);
    for (auto* w : {&worker, &control}) {
        check(w->submit(params, *src) == Status::ok, "good initial input");
        check(w->receive(frame).status == Status::ok, "good initial output");
    }
    auto bad = next;
    bad.objects.back().coefficients.pop_back();
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "invalid continuous matrix");
    bad.reset_history = true;
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "invalid splice matrix");
    bad = next;
    bad.objects.back().side_info_present = false;
    check(worker.submit(bad, *next_base) == Status::missing_matrix, "no inferred absent row");
    bad = next;
    bad.clip_gain_x = 8;
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "coded exponent exceeds three bits");
    bad = next;
    bad.clip_gain_y = 32;
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "coded fraction exceeds five bits");
    bad = next;
    bad.clip_gain = 2;
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "printed scalar and fields disagree");
    bad.clip_gain = std::numeric_limits<double>::quiet_NaN();
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "malformed gain");
    for (unsigned config : {3, 4}) {
        bad = parameters(config, 1, 1);
        auto other_rate = base(signal(bad.channels, 1), roles(config), frame, 8, 96000);
        check(worker.submit(bad, *other_rate) == Status::unsupported_phase_shift, "phase sample rate");
    }
    bad.downmix_config = 5;
    check(worker.submit(bad, *next_base) == Status::invalid_parameters, "reserved config");
    auto wrong = base(signal(8, 1), roles(1), frame);
    check(worker.submit(parameters(2, 1, 1), *wrong) == Status::incompatible_base_layout,
          "top-front and rear identities differ");
    check(worker.submit(parameters(4, 1, 1), *wrong) == Status::incompatible_base_layout,
          "shifted height columns require top-front identities");
    auto aliased = base(signal(6, 1), roles(0), frame, 8, 48000, true);
    check(worker.submit(next, *aliased) == Status::incompatible_base_layout, "reused source signal");
    auto missing = roles(0);
    missing.pop_back();
    auto incomplete = base(signal(4, 0), missing, frame);
    check(worker.submit(next, *incomplete) == Status::incompatible_base_layout, "missing named channel");
    auto physical = roles(0);
    physical[3] = Role::side_left;
    physical[4] = Role::side_right;
    check(worker.submit(next, *base(signal(5, 0), physical, frame)) == Status::incompatible_base_layout,
          "physical side labels do not supply native Ls and Rs columns");
    auto shortened = signal(5, 0);
    for (auto& plane : shortened) plane.pop_back();
    check(worker.submit(next, *base(shortened, roles(0), frame)) == Status::invalid_interval,
          "partial parameter frame");
    auto lo = std::numeric_limits<std::int64_t>::min();
    auto hi = std::numeric_limits<std::int64_t>::max();
    for (auto at : {lo + timing.delay_samples - 1,
                    hi - frame - timing.tail_samples + timing.delay_samples + 1}) {
        check(worker.submit(next, *base(signal(5, 0), roles(0), at)) == Status::invalid_interval,
              "clock bounds include preroll and tail");
    }
    for (auto at : {lo + timing.delay_samples, hi - frame - timing.tail_samples + timing.delay_samples}) {
        JocSignalDecoder edge(prot64);
        check(edge.submit(next, *base(signal(5, 0), roles(config), at)) == Status::ok,
              "exact representable interval accepted");
        edge.finish();
        auto regular = edge.receive(frame);
        auto end = edge.receive(timing.tail_samples - 1);
        auto final = edge.receive(1);
        check(regular.block.info().start_sample == at - timing.delay_samples &&
              end.block.info().start_sample == at - timing.delay_samples + frame &&
              final.block.info().start_sample == at - timing.delay_samples + frame + timing.tail_samples - 1 &&
              edge.receive(1).status == Status::end_of_stream, "exact preroll and final sample labels");
    }

    check(worker.submit(next, *next_base) == Status::ok && control.submit(next, *next_base) == Status::ok,
          "valid continuation after rejected inputs");
    compare(full_output(worker, Boundary::continuous), full_output(control, Boundary::continuous));
    check(worker.submit(next, *next_base) == Status::input_closed, "reject after finish");
    worker.reset();
    check(worker.receive(64).status == Status::need_input, "fresh worker after EOF reset");
    worker.finish();
    check(worker.receive(64).status == Status::end_of_stream, "empty stream has no tail");

    JocSignalBlock saved;
    Pcm saved_copy;
    {
        JocSignalDecoder scoped(prot64);
        check(scoped.submit(params, *src) == Status::ok, "own inputs");
        auto slice = scoped.receive(777);
        saved = scoped.receive(141).block;
        append(saved_copy, saved);
        scoped.reset();
        check(slice.block.row_count() == 5 && slice.block.lfe().size() == 777, "pending reset ownership");
        src.reset();
        params.objects.clear();
    }
    Pcm after_destroy;
    append(after_destroy, saved);
    compare(after_destroy, saved_copy);
}

void aligned_impulses() {
    for (unsigned config : {0, 1, 2, 3, 4}) {
        struct Probe { Role role; unsigned column; float pulse; };
        std::vector<Probe> probes{{Role::surround_right, 4, -.25f}, {Role::centre, 2, .5f},
                                  {Role::surround_left, 3, .125f}};
        if (config == 1) probes.insert(probes.end(), {{Role::rear_right, 6, -.375f}, {Role::rear_left, 5, .25f}});
        if (config == 2 || config == 4)
            probes.insert(probes.end(), {{Role::top_front_right, 6, -.375f}, {Role::top_front_left, 5, .25f}});
        auto p = parameters(config, 0, 0, probes.size());
        Pcm zeros(p.channels + 1, std::vector<float>(frame));
        auto pcm = zeros;
        std::vector<Role> labels{Role::front_left, Role::front_right};
        for (std::size_t r = 0; r < probes.size(); ++r) {
            const auto [role, column, pulse] = probes[r];
            auto& input = pcm[labels.size()];
            labels.push_back(role);
            input.front() = pulse;
            input.back() = -1.5f * pulse;
            auto& row = p.objects[r];
            row.band_count = 1;
            row.data_points = 1;
            row.coefficients.assign(p.channels, 48);
            row.coefficients[column] = 53;
        }
        pcm.back().front() = .5f;
        pcm.back().back() = -.75f;
        auto ref = config == 1 ? SurroundReference::side_pair : SurroundReference::as_labelled;
        JocSignalDecoder worker(prot64);
        check(worker.submit(p, *base(zeros, labels, 0, 8, 48000, false, ref)) == Status::ok, "warm matrix");
        check(worker.receive(frame).status == Status::ok, "warm output");
        p.sequence_count = 1;
        check(worker.submit(p, *base(pcm, labels, frame, 8, 48000, false, ref)) == Status::ok, "named impulses");
        auto actual = full_output(worker, Boundary::continuous);
        const int latency = config >= 3 ? 1217 : delay;
        const int last = frame - 1 + latency;
        for (int n = 0; n < static_cast<int>(actual.front().size()); ++n) {
            const double impulse = n == latency ? 1.0 : (n == last ? -1.5 : 0.0);
            check(actual.back()[n] == impulse * .5, "sample-exact delayed LFE bypass");
            for (std::size_t r = 0; r < probes.size(); ++r) {
                if (config >= 3 && (probes[r].column == 3 || probes[r].column == 4)) {
                    // Independently measured signed lobes, impulse phases 0 and 63.
                    if (n == latency - 1 || n == latency + 1 || n == last - 1 || n == last + 1) {
                        const bool first = n < last - 1;
                        const double lobe = n < (first ? latency : last) ? -.635128 : .638090;
                        const double peak = lobe * (first ? 1 : -1.5) * probes[r].pulse * (5.0 * 820 / 4096);
                        check(std::abs(actual[r][n] - peak) < 1e-6, "signed surround impulse lobes");
                    }
                    continue;
                }
                const double expected = impulse * probes[r].pulse * (5.0 * 820 / 4096);
                check(std::abs(actual[r][n] - expected) < (impulse ? 1e-6 : 2.3e-4),
                      "native matrix column and first/last impulse QMF phase");
            }
        }
    }
}

void compare_new_history(unsigned previous_config, unsigned config, Boundary boundary,
                         unsigned old_rate = 48000, unsigned rate = 48000) {
    auto p = parameters(previous_config, 3, 0);
    auto q = parameters(config, 4, 1);
    q.reset_history = boundary == Boundary::discontinuity;
    JocSignalDecoder worker(prot64), fresh(prot64);
    check(worker.submit(p, *base(signal(p.channels + 1, 0), roles(previous_config), 0, 8, old_rate)) == Status::ok,
          "previous base configuration accepted");
    check(worker.receive(frame).status == Status::ok, "regular output before change");
    if (boundary == Boundary::stream_start) worker.reset();
    auto input = base(signal(q.channels + 1, 1), roles(config), frame, 8, rate);
    check(worker.submit(q, *input) == Status::ok && fresh.submit(q, *input) == Status::ok,
          "new base configuration accepted");
    compare(full_output(worker, boundary), full_output(fresh, Boundary::stream_start));
}

void numerical_failure(unsigned config) {
    auto p = parameters(config, 0, 0, 1);
    auto& row = p.objects.front();
    row.data_points = 1;
    row.band_count = 1;
    row.coefficients.assign(5, 95);
    Pcm over(5, std::vector<float>(frame, std::numeric_limits<float>::max()));
    JocSignalDecoder worker(prot64);
    check(worker.submit(p, *base(over, roles(0), 0)) == Status::numerical_failure &&
          worker.receive(frame).status == Status::numerical_failure, "float32 overflow diagnosed");
    worker.reset();
    auto normal = base(signal(5, 1), roles(0), 0);
    check(worker.submit(p, *normal) == Status::ok, "recover numerical failure by reset");
    JocSignalDecoder fresh(prot64);
    check(fresh.submit(p, *normal) == Status::ok, "fresh numerical comparison");
    compare(full_output(worker, Boundary::stream_start), full_output(fresh, Boundary::stream_start));

    auto boosted_lfe = parameters(config, 0, 0, 1, boosted);
    for (int pulse : {0, frame - 1}) {
        Pcm pcm(6, std::vector<float>(frame));
        pcm.back()[pulse] = std::numeric_limits<float>::max();
        worker.reset();
        check(worker.submit(boosted_lfe, *base(pcm, roles(0), 0)) == Status::numerical_failure &&
              worker.receive(frame).status == Status::numerical_failure,
              "LFE restoration overflow in output or delayed history");
    }
    Pcm late(5, std::vector<float>(frame));
    late[0].back() = std::numeric_limits<float>::max();
    worker.reset();
    check(worker.submit(p, *base(late, roles(config), 0)) == Status::ok, "retained final impulse");
    worker.finish();
    check(worker.receive(frame).status == Status::ok &&
          worker.receive(64).status == Status::numerical_failure &&
          worker.receive(1).status == Status::numerical_failure, "overflow in buffered tail requires reset");
}

void low_frequency_transfer(unsigned rate) {
    constexpr double f = 20;
    const double omega = 2 * std::numbers::pi * f / rate;
    constexpr int frames = 24;
    JocSignalDecoder worker(prot64);
    auto p = parameters(3, 1, 0, 1);
    auto& row = p.objects[0];
    row.data_points = row.band_count = 1;
    row.coefficients.assign(5, 48);
    row.coefficients[3] = 53;
    Pcm out;
    for (int part = 0; part < frames; ++part) {
        Pcm x(5, std::vector<float>(frame));
        for (int n = 0; n < frame; ++n)
            x[3][n] = static_cast<float>(.4 * std::sin(omega * (n + part * frame)));
        p.sequence_count = part + 1;
        check(worker.submit(p, *base(x, roles(3), part * frame, 8, rate)) == Status::ok, "20 Hz known tone");
        append(out, worker.receive(frame).block);
    }
    // Ten complete periods in the settled region, relative to the media clock.
    std::complex<double> coefficient{};
    const int count = static_cast<int>(rate / 2);
    for (int n = 4800; n < 4800 + count; ++n)
        coefficient += double(out[0][n + 1217]) * std::polar(1.0, -omega * n);
    const auto transfer = coefficient * std::complex<double>(0, 2) / (count * .4 * 5 * 820 / 4096);
    const double phase = std::arg(transfer) * 180 / std::numbers::pi;
    const double model = -90 * std::sin(std::numbers::pi / 2 * f / 75.28);
    check(std::abs(std::abs(transfer) - 1) < .0031 && std::abs(phase - model) < .52,
          "physical-frequency phase compensation at 20 Hz");
    if (rate == 48000)
        check(std::abs(std::abs(transfer) - .99957) < .001 && std::abs(phase + 36.46) < .1,
              "measured 48 kHz lowband gain and signed phase");
}

} // namespace

int main() {
    try {
        gain_vectors();
        boundaries();
        for (unsigned config : {0, 3}) {
            validation_and_ownership(config);
            numerical_failure(config);
        }
        aligned_impulses();
        for (auto pair : {std::pair{1u,2u}, {3u,4u}, {4u,3u}, {0u,3u}, {3u,0u}, {4u,0u}})
            compare_new_history(pair.first, pair.second, Boundary::configuration_change);
        compare_new_history(3, 3, Boundary::discontinuity);
        compare_new_history(4, 4, Boundary::stream_start);
        compare_new_history(3, 3, Boundary::configuration_change, 48000, 44100);
        compare_new_history(4, 4, Boundary::configuration_change, 44100, 32000);
        compare_new_history(3, 3, Boundary::configuration_change, 32000, 48000);
        compare_new_history(3, 3, Boundary::configuration_change, 48000, 24000);
        compare_new_history(4, 4, Boundary::configuration_change, 24000, 22050);
        compare_new_history(3, 3, Boundary::configuration_change, 16000, 32000);
        for (unsigned rate : {16000, 22050, 24000, 32000, 44100, 48000}) low_frequency_transfer(rate);
        std::cout << samples_compared << " PCM comparisons, maximum absolute error " << worst_error << '\n';
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
