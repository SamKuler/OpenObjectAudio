// SPDX-License-Identifier: Apache-2.0
#include "downmix.hpp"

#include "fields.hpp"

#include <kiss_fftr.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <new>
#include <numbers>
#include <type_traits>
#include <utility>

namespace ooa::mpegh {
namespace {
using Error = std::string_view;

// The coded order of DownmixMatrix() walks a compact view of each layout:
// a left/right pair at mirrored azimuths is one entry led by its left
// speaker, a speaker at 0 or 180 degrees is a centre entry, and any other
// speaker stands alone. Both open MPEG-H decoders build it this way
// (libmpegh f7ff0ac and Fraunhofer mpeghdec 4448b69).
struct Compact {
    enum class Kind { centre, single, pair };
    Kind kind{};
    std::size_t first{}, second{}; // second is the mirrored speaker of a pair.
    bool lfe{};
};

std::vector<Compact> compact(std::span<const BedSpeaker> speakers) {
    std::vector<Compact> entries;
    std::vector<bool> used(speakers.size());
    for (std::size_t i = 0; i < speakers.size(); ++i) {
        if (used[i]) continue;
        used[i] = true;
        const auto& a = speakers[i];
        if (a.azimuth == 0 || a.azimuth == 180 || a.azimuth == -180) {
            entries.push_back({Compact::Kind::centre, i, i, a.low_frequency()});
            continue;
        }
        Compact entry{Compact::Kind::single, i, i, a.low_frequency()};
        for (std::size_t j = i + 1; j < speakers.size(); ++j) {
            if (used[j] || !a.mirrors(speakers[j])) continue;
            used[j] = true;
            entry.kind = Compact::Kind::pair;
            entry.first = a.azimuth > 0 ? i : j;
            entry.second = a.azimuth > 0 ? j : i;
            break;
        }
        entries.push_back(entry);
    }
    return entries;
}

// Templates predict presence only. Each mirrored pair is represented
// by its left speaker, including the two low-frequency feeds in CICP 13.
bool has_template(unsigned source, unsigned target) noexcept {
    if (source == 13)
        return target == 2 || target == 6 || target == 7 || target == 12 || target == 14;
    return target == 6 && (source == 7 || source == 12 || source == 14);
}

bool template_route(unsigned source, unsigned target, SpeakerRole from, SpeakerRole to) noexcept {
    using enum SpeakerRole;
    if (source != 13)
        return from == to ||
               (to == front_left && (from == wide_left || from == top_front_left)) ||
               (to == surround_left && (from == wide_left || from == rear_left));

    if (target == 2) return true;
    // The 5.1.2 template gathers the upper layer into the height pair,
    // except for the upper back centre, which feeds the surround pair.
    switch (from) {
    case wide_left:
        if (target == 7) return to == wide_left;
        [[fallthrough]];
    case side_left: return to == front_left || to == surround_left;
    case rear_left:
    case back_centre: return to == (target == 12 ? rear_left : surround_left);
    case top_front_left:
    case top_front_centre: return to == (target == 14 ? top_front_left : front_left);
    case top_centre: return target == 14 ? to == top_front_left : to != lfe;
    case top_rear_left: return to == (target == 14 ? top_front_left : surround_left);
    case top_side_left: return target == 14 ? to == top_front_left : to == front_left || to == surround_left;
    case top_rear_centre: return to == surround_left;
    case bottom_front_left: return to == front_left;
    case bottom_front_centre: return to == centre;
    default: return from == to;
    }
}

bool read(BitReader& bits, unsigned width, unsigned& value) noexcept {
    std::uint64_t field;
    if (!bits.read(width, field)) return false;
    value = static_cast<unsigned>(field);
    return true;
}

// Truncated binary code for one of `size` symbols.
bool read_range(BitReader& bits, unsigned size, unsigned& value) noexcept {
    unsigned width = 0;
    while ((size >> (width + 1)) != 0) ++width;
    const auto unused = (1u << (width + 1)) - size;
    if (!read(bits, width, value)) return false;
    if (value >= unused) {
        unsigned extra;
        if (!read(bits, 1, extra)) return false;
        value = (value << 1) - unused + extra;
    }
    return true;
}

// EqualizerConfig() precedes the matrix and addresses original input slots.
// Reciprocal peak sections cancel at every frequency. Compare the coded Q
// and signed gain steps exactly, including at 0.1 dB precision.
struct Peak {
    unsigned frequency, q_twentieths;
    int steps;
    bool operator==(const Peak&) const = default;
};

using Response = DownmixResponses::value_type;

// 48 kHz downmix. Group widths measured from the windowed
// impulse response of mpeghdec 4448b69. Bins 0..32 stand alone and
// the last group includes Nyquist.
constexpr auto edges = [] {
    constexpr unsigned widths[]{3, 3, 4, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7,
                                8, 9, 10, 11, 12, 12, 14, 15, 16, 17, 19, 16};
    std::array<unsigned, Response{}.size() + 1> limits{};
    for (unsigned i = 0; i < Response{}.size(); ++i)
        limits[i + 1] = limits[i] + (i < 33 ? 1 : widths[i - 33]);
    return limits;
}();
static_assert(edges.back() == DownmixStft::hop + 1);

// Evaluate the cascade in power, using reciprocal responses for cuts.
// Each band's centre is its mean bin index times 24 kHz / 257.
Response peak_response(std::span<const Peak> peaks, double db_step) {
    std::array<double, Response{}.size()> power;
    power.fill(1.);
    for (const auto& peak : peaks) {
        const double fc = peak.frequency;
        const double q = peak.q_twentieths / 20.;
        const double boost = std::pow(10., std::abs(peak.steps) * db_step / 10.);
        for (std::size_t i = 0; i < power.size(); ++i) {
            const double f = (edges[i] + edges[i + 1] - 1) * (12000. / edges.back());
            const double a = f * f - fc * fc;
            const double b = f * fc / q;
            const double ratio = (a * a + boost * b * b) / (a * a + b * b);
            power[i] *= peak.steps > 0 ? ratio : 1. / ratio;
        }
    }
    Response result;
    for (std::size_t i = 0; i < result.size(); ++i) result[i] = static_cast<float>(std::sqrt(power[i]));
    return result;
}

bool flat(const Response& response) {
    return std::ranges::all_of(response, [](float gain) { return gain == 1.f; });
}

Error read_equalizers(BitReader& bits, std::span<double> offsets, DownmixResponses* responses) {
    constexpr auto truncated = "truncated MPEG-H downmix equalizer";
    std::uint64_t count;
    unsigned precision, extended;
    if (!escaped_value(bits, {3, 5, 0}, count) || !read(bits, 2, precision) || !read(bits, 1, extended))
        return truncated;
    const auto scale_precision = std::min(precision + 1, 3u);
    // Both gain fields bias 0 dB to the midpoint of the unsigned code range.
    const auto gain_steps = [&](unsigned level, int& steps) {
        const auto width = 4 + extended + level;
        unsigned code;
        if (!read(bits, width, code)) return false;
        steps = static_cast<int>(code) - (1 << (width - 1));
        return true;
    };

    // Keep each definition until the channel map selects it. Unassigned
    // frequency-dependent filters do not change any input.
    constexpr double db_step[]{1., .5, .25, .1};
    struct Equalizer {
        double scale;
        std::vector<Peak> peaks;
    };
    std::vector<Equalizer> filters(count + 1);
    for (auto& filter : filters) {
        std::uint64_t sections;
        if (!escaped_value(bits, {2, 4, 0}, sections)) return truncated;
        auto& unmatched = filter.peaks;
        unsigned decade = 0, leading = 10;
        for (unsigned i = 0; i <= sections; ++i) {
            unsigned delta, q, extra = 0;
            if (!read_range(bits, 4 - decade, delta)) return truncated;
            if (delta) leading = 10;
            decade += delta;
            const unsigned last = decade == 3 ? 24 : 99;
            int steps;
            if (!read_range(bits, last - leading + 1, delta) || !read(bits, 5, q) ||
                (q > 19 && !read(bits, 3, extra)) || !gain_steps(precision, steps))
                return truncated;
            leading += delta;
            if (!steps) continue;
            constexpr unsigned multipliers[]{1, 10, 100, 1000};
            const auto quality = q < 20 ? q + 1 : 22 + 2 * ((q - 20) * 8 + extra);
            Peak peak{leading * multipliers[decade], quality, steps};
            const auto inverse = std::ranges::find(unmatched, Peak{peak.frequency, quality, -steps});
            if (inverse == unmatched.end()) unmatched.push_back(peak);
            else unmatched.erase(inverse);
        }
        int steps;
        if (!gain_steps(scale_precision, steps)) return truncated;
        filter.scale = steps * db_step[scale_precision];
    }
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        unsigned present, index;
        if (!read(bits, 1, present)) return truncated;
        if (!present) continue;
        if (!read_range(bits, static_cast<unsigned>(filters.size()), index)) return truncated;
        const auto& filter = filters[index];
        offsets[i] = filter.scale;
        if (filter.peaks.empty()) continue;
        if (!responses) return "unsupported MPEG-H downmix equalizer frequency response";
        const auto response = peak_response(filter.peaks, db_step[precision]);
        if (flat(response)) continue;
        if (responses->empty()) {
            responses->resize(offsets.size());
            for (auto& row : *responses) row.fill(1.f);
        }
        (*responses)[i] = response;
    }
    return {};
}

// Limited Golomb-Rice code: a run of zeros (at most max_head) ends with a
// one, then `param` low bits follow.
bool read_rice(BitReader& bits, unsigned param, unsigned max_head, unsigned& value) noexcept {
    unsigned head = 0, bit;
    while (head < max_head) {
        if (!read(bits, 1, bit)) return false;
        if (bit) break;
        ++head;
    }
    unsigned low;
    if (!read(bits, param, low)) return false;
    value = (head << param) + low;
    return true;
}

constexpr double silent = -std::numeric_limits<double>::infinity();

struct GainCoder {
    int minimum{}, maximum{};
    unsigned precision{};
    bool raw{};
    unsigned param{};
    std::vector<double> table{}; // dB in coded order, ending with silence.

    // Integers in steps of 3 dB first, the remaining integers, then each
    // finer step that the previous one lacks. Values at or below zero
    // precede positive values at every stage.
    void build() {
        const int scale = 1 << precision;
        const auto add = [&](int units) { table.push_back(double(units) / scale); };
        for (int g = 0; g >= minimum; g -= 3) add(g * scale);
        for (int g = 3; g <= maximum; g += 3) add(g * scale);
        for (int g = 0; g >= minimum; --g) if (g % 3) add(g * scale);
        for (int g = 1; g <= maximum; ++g) if (g % 3) add(g * scale);
        for (unsigned p = 1; p <= precision; ++p) {
            const int step = scale >> p;
            for (int u = 0; u >= minimum * scale; u -= step) if ((-u) & step) add(u);
            for (int u = step; u <= maximum * scale; u += step) if (u & step) add(u);
        }
        table.push_back(silent);
    }

    Error decode(BitReader& bits, double& gain) const {
        if (raw) {
            const auto size = (unsigned(maximum - minimum) << precision) + 2;
            unsigned index;
            if (!read_range(bits, size, index)) return "truncated MPEG-H downmix gain";
            // libmpegh keeps the fractional step. Fraunhofer's raw path
            // shifts it away and skips its own fixed-point scaling.
            gain = maximum - double(index) / (1 << precision);
        } else {
            unsigned index;
            if (!read_rice(bits, param, unsigned(table.size() - 1) >> param, index))
                return "truncated MPEG-H downmix gain";
            if (index >= table.size()) return "invalid MPEG-H downmix gain index";
            gain = table[index];
        }
        if (gain < minimum) gain = silent;
        return {};
    }
};
} // namespace

Error append_downmix_matrix(BitReader bits, DownmixLayout input, DownmixLayout output,
                            std::vector<float>& gains, DownmixResponses* responses) {
    const auto inputs = input.speakers, outputs = output.speakers;
    const auto in = compact(inputs), out = compact(outputs);
    unsigned equalizer;
    if (!read(bits, 1, equalizer)) return "truncated MPEG-H downmix matrix";
    std::vector<double> offsets;
    DownmixResponses decoded;
    if (equalizer) {
        offsets.resize(inputs.size());
        if (auto error = read_equalizers(bits, offsets, responses ? &decoded : nullptr); !error.empty()) return error;
    }
    GainCoder coder;
    std::uint64_t maximum, minimum;
    if (!read(bits, 2, coder.precision) || !escaped_value(bits, {3, 4, 0}, maximum) ||
        !escaped_value(bits, {4, 5, 0}, minimum))
        return "truncated MPEG-H downmix gain range";
    if (coder.precision > 2) return "invalid MPEG-H downmix precision level";
    coder.maximum = static_cast<int>(maximum);
    coder.minimum = -static_cast<int>(minimum) - 1;

    const auto flags = [&](std::vector<unsigned>& values, bool pairs_only) {
        unsigned all;
        if (!read(bits, 1, all)) return false;
        values.assign(out.size(), 0);
        for (std::size_t j = 0; j < out.size(); ++j) {
            if (pairs_only && out[j].kind != Compact::Kind::pair) continue;
            if (all) values[j] = 1;
            else if (!read(bits, 1, values[j])) return false;
        }
        return true;
    };
    std::vector<unsigned> separable, symmetric;
    unsigned lfe_only, raw_matrix;
    if (!flags(separable, true) || !flags(symmetric, false) || !read(bits, 1, lfe_only) ||
        !read(bits, 1, raw_matrix))
        return "truncated MPEG-H downmix matrix flags";

    // Which compact input feeds which compact output.
    std::vector<unsigned> present(in.size() * out.size());
    const auto at = [&](std::size_t i, std::size_t j) -> unsigned& { return present[i * out.size() + j]; };
    if (raw_matrix) {
        for (std::size_t i = 0; i < in.size(); ++i)
            for (std::size_t j = 0; j < out.size(); ++j)
                if ((!lfe_only || in[i].lfe == out[j].lfe) && !read(bits, 1, at(i, j)))
                    return "truncated MPEG-H downmix compact matrix";
    } else {
        unsigned template_flag;
        if (!read(bits, 1, template_flag)) return "truncated MPEG-H downmix compact matrix";
        // Only signalled CICP layouts identify a template.
        if (template_flag && !has_template(input.cicp, output.cicp))
            return "unsupported MPEG-H downmix compact template";
        std::size_t in_count = in.size(), out_count = out.size();
        if (lfe_only) {
            for (const auto& e : in) in_count -= e.lfe;
            for (const auto& e : out) out_count -= e.lfe;
        }
        const auto total = static_cast<unsigned>(in_count * out_count);
        // Runs of zeros, each closed by a one unless the matrix ends. The
        // run code follows Fraunhofer: libmpegh counts ones in the head.
        std::vector<unsigned> flat;
        unsigned param;
        if (!read(bits, total >= 256 ? 4 : 3, param)) return "truncated MPEG-H downmix compact matrix";
        do {
            unsigned run;
            if (!read_rice(bits, param, total >> param, run)) return "truncated MPEG-H downmix compact matrix";
            if (run > total - flat.size()) return "invalid MPEG-H downmix compact matrix run";
            flat.insert(flat.end(), run, 0u);
            if (flat.size() < total) flat.push_back(1);
        } while (flat.size() < total);
        std::size_t next = 0;
        for (std::size_t i = 0; i < in.size(); ++i) {
            for (std::size_t j = 0; j < out.size(); ++j) {
                if (lfe_only && in[i].lfe && out[j].lfe) {
                    if (!read(bits, 1, at(i, j))) return "truncated MPEG-H downmix compact matrix";
                } else if (!lfe_only || in[i].lfe == out[j].lfe) {
                    at(i, j) = flat[next++];
                    if (template_flag)
                        at(i, j) ^= template_route(input.cicp, output.cicp,
                                                   inputs[in[i].first].role, outputs[out[j].first].role);
                }
            }
        }
    }

    unsigned full_single, raw_gains;
    if (!read(bits, 1, full_single) || !read(bits, 1, raw_gains)) return "truncated MPEG-H downmix gain coding";
    coder.raw = raw_gains;
    if (!coder.raw) {
        if (!read(bits, 3, coder.param)) return "truncated MPEG-H downmix gain coding";
        coder.build();
        if (coder.table.size() != (std::size_t(coder.maximum - coder.minimum) << coder.precision) + 2)
            return "invalid MPEG-H downmix gain table";
    }

    const auto outputs_count = outputs.size();
    std::vector<double> db(inputs.size() * outputs_count, silent);
    const auto cell = [&](std::size_t i, std::size_t o) -> double& { return db[i * outputs_count + o]; };
    for (std::size_t i = 0; i < in.size(); ++i) {
        const auto& a = in[i];
        for (std::size_t j = 0; j < out.size(); ++j) {
            if (!at(i, j)) continue;
            const auto& b = out[j];
            const auto i1 = a.first, i2 = a.second, o1 = b.first, o2 = b.second;
            const bool in_pair = a.kind == Compact::Kind::pair, out_pair = b.kind == Compact::Kind::pair;
            const auto gain = [&](double& value) { return coder.decode(bits, value); };
            Error error;
            if ((error = gain(cell(i1, o1))).size()) return error;
            if (!in_pair && out_pair) {
                // A single speaker may code each side of the output pair.
                const bool full = a.kind == Compact::Kind::single && full_single;
                if (symmetric[j] && !full) cell(i1, o2) = cell(i1, o1);
                else if ((error = gain(cell(i1, o2))).size()) return error;
            } else if (in_pair && !out_pair) {
                if (symmetric[j]) cell(i2, o1) = cell(i1, o1);
                else if ((error = gain(cell(i2, o1))).size()) return error;
            } else if (in_pair && out_pair) {
                if (separable[j] && symmetric[j]) {
                    cell(i2, o2) = cell(i1, o1);
                } else if (symmetric[j]) {
                    if ((error = gain(cell(i1, o2))).size()) return error;
                    cell(i2, o1) = cell(i1, o2);
                    cell(i2, o2) = cell(i1, o1);
                } else if (separable[j]) {
                    if ((error = gain(cell(i2, o2))).size()) return error;
                } else {
                    for (auto* value : {&cell(i1, o2), &cell(i2, o1), &cell(i2, o2)})
                        if ((error = gain(*value)).size()) return error;
                }
            }
        }
    }
    if (bits.remaining_bits()) return "invalid MPEG-H downmix matrix length";
    // EQ maps are local to the group. Once any group needs the filter
    // bank, unfiltered inputs on either side need explicit unity rows.
    if (responses && (!decoded.empty() || !responses->empty())) {
        Response unity;
        unity.fill(1.f);
        if (responses->empty()) responses->resize(gains.size() / outputs_count, unity);
        if (decoded.empty()) responses->insert(responses->end(), inputs.size(), unity);
        else responses->insert(responses->end(), decoded.begin(), decoded.end());
    }
    for (std::size_t k = 0; k < db.size(); ++k) {
        const double scale = equalizer ? offsets[k / outputs_count] : 0.;
        gains.push_back(db[k] == silent ? 0.f : static_cast<float>(std::pow(10.0, (db[k] + scale) / 20)));
    }
    return {};
}

void mix_pcm(std::span<const float> source, std::size_t inputs, std::span<const float> gains,
             std::span<float> target) noexcept {
    const auto outputs = gains.size() / inputs;
    for (std::size_t n = 0; n < source.size() / inputs; ++n) {
        const auto* x = &source[n * inputs];
        auto* y = &target[n * outputs];
        for (std::size_t o = 0; o < outputs; ++o) {
            float sum = 0;
            for (std::size_t i = 0; i < inputs; ++i) sum += x[i] * gains[i * outputs + o];
            y[o] = sum;
        }
    }
}

struct DownmixStft::Impl {
    static_assert(std::is_same_v<kiss_fft_scalar, double>);
    struct FreePlan {
        void operator()(kiss_fftr_cfg plan) const noexcept { kiss_fftr_free(plan); }
    };
    using Plan = std::unique_ptr<kiss_fftr_state, FreePlan>;
    Plan forward{kiss_fftr_alloc(2 * hop, 0, nullptr, nullptr)};
    Plan inverse{kiss_fftr_alloc(2 * hop, 1, nullptr, nullptr)};
    std::array<double, hop> rise;
    std::array<double, 2 * hop> windowed;
    using Spectrum = std::array<kiss_fft_cpx, hop + 1>;
    using Energy = std::array<double, Response{}.size()>;
    Spectrum spectrum;

    struct Filter {
        std::size_t channel;
        std::array<float, hop + 1> amplitude;
    };
    struct Bus {
        Spectrum sum;
        Energy power, target{}, realized{};
    };
    std::vector<Filter> filters;
    std::vector<Bus> buses;
    std::vector<std::array<double, hop>> tails;
    std::vector<float> previous;

    Impl(std::size_t inputs, std::size_t active_outputs, const DownmixResponses& responses)
        : buses(active_outputs), previous(hop * inputs) {
        if (!forward || !inverse) throw std::bad_alloc();
        for (std::size_t i = 0; i < hop; ++i)
            rise[i] = std::sin(std::numbers::pi * (i + .5) / (2 * hop));
        for (std::size_t ch = 0; ch < inputs; ++ch) {
            if (!active_outputs && flat(responses[ch])) continue;
            auto& filter = filters.emplace_back();
            filter.channel = ch;
            if (responses.empty()) {
                filter.amplitude.fill(1.f);
                continue;
            }
            const auto& row = responses[ch];
            for (std::size_t b = 0; b < row.size(); ++b)
                std::fill(filter.amplitude.begin() + edges[b], filter.amplitude.begin() + edges[b + 1], row[b]);
        }
        tails.resize(active_outputs ? active_outputs : filters.size());
    }

    // Sum each path's power before mixing. The power of the complex sum
    // also accounts for reinforcement and cancellation across paths.
    void accumulate(Bus& bus, double gain) const noexcept {
        for (std::size_t b = 0; b < bus.power.size(); ++b) {
            double power = 0;
            for (auto k = edges[b]; k < edges[b + 1]; ++k) {
                const double r = spectrum[k].r * gain, i = spectrum[k].i * gain;
                bus.sum[k].r += r;
                bus.sum[k].i += i;
                power += r * r + i * i;
            }
            bus.power[b] += power;
        }
    }

    static void normalize(Bus& bus) noexcept {
        // libmpegh f7ff0ac, active downmix: full adaptive EQ, no phase
        // alignment. Each target channel has its own 58 pairs of histories.
        constexpr double alpha = .0435;
        for (std::size_t b = 0; b < bus.power.size(); ++b) {
            double actual = 0;
            for (auto k = edges[b]; k < edges[b + 1]; ++k) {
                const auto [r, i] = bus.sum[k];
                actual += r * r + i * i;
            }
            bus.target[b] = (1 - alpha) * bus.target[b] + alpha * bus.power[b];
            bus.realized[b] = (1 - alpha) * bus.realized[b] + alpha * actual;
            const auto gain = std::clamp(std::sqrt(bus.target[b] / (1e-35 + bus.realized[b])),
                                         .31622776601683794, 2.51188643150958); // -10 to +8 dB
            for (auto k = edges[b]; k < edges[b + 1]; ++k) {
                bus.sum[k].r *= gain;
                bus.sum[k].i *= gain;
            }
        }
    }

    void synthesize(Spectrum& bins, std::array<double, hop>& tail, std::span<float> out,
                    std::size_t stride) noexcept {
        kiss_fftri(inverse.get(), bins.data(), windowed.data());
        // Both KISS transforms are unscaled. Apply the synthesis
        // window and overlap the two contributions to this hop.
        for (std::size_t i = 0; i < hop; ++i) {
            const double head = rise[i] * windowed[i] / (2 * hop);
            out[i * stride] = static_cast<float>(tail[i] + head);
            tail[i] = rise[hop - 1 - i] * windowed[i + hop] / (2 * hop);
        }
    }

    void process(std::span<float> source, std::span<const float> gains, std::span<float> target) noexcept {
        // Delay all inputs together. Only passive flat inputs bypass the FFT.
        for (std::size_t i = 0; i < previous.size(); ++i)
            std::swap(previous[i], source[i]);
        const auto channels = previous.size() / hop;
        for (auto& bus : buses) {
            bus.sum = {};
            bus.power = {};
        }
        for (std::size_t f = 0; f < filters.size(); ++f) {
            const auto& filter = filters[f];
            for (std::size_t i = 0; i < hop; ++i) {
                const auto index = i * channels + filter.channel;
                windowed[i] = rise[i] * source[index];
                windowed[i + hop] = rise[hop - 1 - i] * previous[index];
            }
            kiss_fftr(forward.get(), windowed.data(), spectrum.data());
            for (std::size_t k = 0; k < spectrum.size(); ++k) {
                spectrum[k].r *= filter.amplitude[k];
                spectrum[k].i *= filter.amplitude[k];
            }
            if (buses.empty()) {
                synthesize(spectrum, tails[f], source.subspan(filter.channel), channels);
            } else {
                for (std::size_t o = 0; o < buses.size(); ++o) {
                    const auto gain = gains[filter.channel * buses.size() + o];
                    if (gain != 0) accumulate(buses[o], gain);
                }
            }
        }
        if (buses.empty()) return mix_pcm(source, channels, gains, target);
        for (std::size_t o = 0; o < buses.size(); ++o) {
            normalize(buses[o]);
            synthesize(buses[o].sum, tails[o], target.subspan(o), buses.size());
        }
    }
};

DownmixStft::DownmixStft(std::size_t inputs, std::size_t active_outputs, const DownmixResponses& responses)
    : impl_(std::make_unique<Impl>(inputs, active_outputs, responses)) {}
DownmixStft::DownmixStft(DownmixStft&&) noexcept = default;
DownmixStft& DownmixStft::operator=(DownmixStft&&) noexcept = default;
DownmixStft::~DownmixStft() = default;

void DownmixStft::process(std::span<float> source, std::span<const float> gains,
                          std::span<float> target) noexcept {
    impl_->process(source, gains, target);
}

void DownmixStft::reset() noexcept {
    std::ranges::fill(impl_->previous, 0.f);
    for (auto& tail : impl_->tails) tail = {};
    for (auto& bus : impl_->buses) {
        bus.target = {};
        bus.realized = {};
    }
}

} // namespace ooa::mpegh
