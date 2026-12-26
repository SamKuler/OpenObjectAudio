// SPDX-License-Identifier: Apache-2.0
#include "downmix.hpp"

#include "fields.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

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
    unsigned frequency, q_code;
    int steps;
    bool operator==(const Peak&) const = default;
};

Error read_equalizers(BitReader& bits, std::span<double> offsets) {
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
    std::vector<std::optional<double>> scales(count + 1);
    std::vector<Peak> unmatched;
    for (auto& scale : scales) {
        std::uint64_t sections;
        if (!escaped_value(bits, {2, 4, 0}, sections)) return truncated;
        unmatched.clear();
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
            Peak peak{leading * multipliers[decade], q * 8 + extra, steps};
            const auto inverse = std::ranges::find(unmatched, Peak{peak.frequency, peak.q_code, -steps});
            if (inverse == unmatched.end()) unmatched.push_back(peak);
            else unmatched.erase(inverse);
        }
        int steps;
        if (!gain_steps(scale_precision, steps)) return truncated;
        constexpr double db_step[]{1., .5, .25, .1};
        if (unmatched.empty()) scale = steps * db_step[scale_precision];
    }
    for (auto& db : offsets) {
        unsigned present, index;
        if (!read(bits, 1, present)) return truncated;
        if (!present) continue;
        if (!read_range(bits, static_cast<unsigned>(scales.size()), index)) return truncated;
        if (!scales[index]) return "unsupported MPEG-H downmix equalizer frequency response";
        db = *scales[index];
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

Error decode_downmix_matrix(BitReader bits, DownmixLayout input, DownmixLayout output,
                            std::vector<float>& gains) {
    const auto inputs = input.speakers, outputs = output.speakers;
    const auto in = compact(inputs), out = compact(outputs);
    unsigned equalizer;
    if (!read(bits, 1, equalizer)) return "truncated MPEG-H downmix matrix";
    std::vector<double> offsets;
    if (equalizer) {
        offsets.resize(inputs.size());
        if (auto error = read_equalizers(bits, offsets); !error.empty()) return error;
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
    gains.resize(db.size());
    for (std::size_t k = 0; k < db.size(); ++k) {
        const double scale = equalizer ? offsets[k / outputs_count] : 0.;
        gains[k] = db[k] == silent ? 0.f : static_cast<float>(std::pow(10.0, (db[k] + scale) / 20));
    }
    return {};
}

} // namespace ooa::mpegh
