// SPDX-License-Identifier: Apache-2.0
#include "cpe.hpp"
#include "fields.hpp"
#include "prefix.hpp"
#include "oam.hpp"
#include "hoa.hpp"
#include "../aac/filterbank.hpp"
#include "../aac/scalefactor.hpp"
#include "../aac/tns.hpp"
#include "../audio_math.hpp"
#include "../../third_party/mpegh-aac/spectral.hpp"

#ifdef OOA_HAVE_MPEGH_FDP
#include <ooa_mpegh_fdp.hpp>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numbers>
#include <utility>

namespace ooa::mpegh {
namespace {
using namespace std::string_view_literals;
using ooa::aac::Sequence;
using ooa::aac::Spectrum;
using ooa::aac::Tns;
constexpr unsigned n = ooa::aac::long_bins;
constexpr unsigned short_n = ooa::aac::short_bins;
constexpr unsigned long_bands = std::size(aac::long_offsets) - 1;
constexpr unsigned short_bands = std::size(aac::short_offsets) - 1;
constexpr unsigned max_group_bands = std::max(long_bands, 8 * short_bands);
using Context = std::array<std::uint8_t, n / 2>;

#ifdef OOA_HAVE_MPEGH_FDP
// Frequency-domain prediction covers the first 132 lines of a 48 kHz
// long transform, which is also the end of scale-factor band 19.
constexpr unsigned fdp_lines = 132;

// The two preceding integer reconstructions of each predicted line,
// in units of 2^-9 of the dequantized spectrum.
struct FdpHistory {
    std::array<std::int16_t, fdp_lines> previous{}, earlier{};
};
#endif

struct ChannelHistory {
    Sequence sequence{Sequence::initial};
    bool kbd{};
    Context context{};
#ifdef OOA_HAVE_MPEGH_FDP
    FdpHistory fdp{};
#endif
};
struct Signal {
    ChannelHistory history, pending;
    Spectrum spectrum;
};

struct Prediction {
    double real{}, imag{};
};

// Two adjacent scale-factor bands share one coefficient. Only the final
// group carries over. Either prediction direction may follow, so keep both
// reconstructed spectra, including when the current frame uses plain L/R.
struct StereoHistory {
    using Coefficients = std::array<Prediction, (long_bands + 1) / 2>;
    Coefficients previous{}, pending{};
    Spectrum left{}, right{};
};

struct Windows {
    unsigned length;
    const std::uint16_t* offsets;
    Sequence code;
    bool kbd;
    unsigned bands;
    unsigned groups{1};
    std::array<unsigned, 8> group{};
};

unsigned read(BitReader& bits, unsigned width) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw "truncated MPEG-H channel element"sv;
    return static_cast<unsigned>(value);
}

void parse_tns(BitReader& bits, const Windows& windows, Tns& tns) {
    const bool shorts = windows.length == short_n;
    tns.parse(bits, read, shorts, shorts ? short_bands : long_bands, Tns::Profile::mpegh);
}

void apply_tns(const Windows& windows, const Tns& tns, Spectrum& spectrum) {
    // ISO/IEC 23003-3 Table 136 at 48 kHz. Even a common filter has
    // a per-channel limit.
    const auto limit = std::min(windows.bands, windows.length == short_n ? 14u : 40u);
    tns.apply({windows.offsets, limit + 1}, limit, spectrum);
}

const auto& model(unsigned context) {
    // A run ends at its inclusive upper bound. The final run reaches
    // 0xfffff (17 bits of neighbour history plus 3 escape-level bits).
    const auto ranges = std::span(aac::ranges);
    const auto entry = std::lower_bound(ranges.begin(), ranges.end(), context << 8);
    return aac::msb[*entry & 255];
}

// ISO/IEC 23003-3 §7.4. The code register sees 14 bits beyond the
// consumed range. Only that preview may extend past the element or AU with zeros.
class Arithmetic {
    BitReader& payload_;
    BitReader preview_;
    unsigned low_{}, high_{65536}, code_{};

public:
    explicit Arithmetic(BitReader& bits) : payload_(bits), preview_(bits) {
        if (!payload_.skip(2)) throw "truncated MPEG-H arithmetic code"sv;
        const auto width = static_cast<unsigned>(std::min<std::size_t>(16, preview_.remaining_bits()));
        code_ = read(preview_, width) << (16 - width);
    }

    unsigned symbol(std::span<const std::uint16_t> cdf) {
        // The descending CDF ends in zero. Each interval is [low, high).
        const unsigned range = high_ - low_;
        unsigned value = 0;
        for (const auto probability : cdf) {
            const unsigned split = low_ + ((probability * range) >> 14);
            if (code_ >= split) {
                low_ = split;
                break;
            }
            high_ = split;
            ++value;
        }
        while (high_ <= 32768 || low_ >= 32768 || (low_ >= 16384 && high_ <= 49152)) {
            if (!payload_.skip(1)) throw "truncated MPEG-H arithmetic code"sv;
            const unsigned origin = high_ <= 32768 ? 0 : low_ >= 32768 ? 32768 : 16384;
            low_ = 2 * (low_ - origin);
            high_ = 2 * (high_ - origin);
            code_ = 2 * (code_ - origin) + (preview_.remaining_bits() ? read(preview_, 1) : 0);
        }
        return value;
    }
};

void magnitudes(BitReader& bits, std::span<double> bins, std::span<const std::uint8_t> previous,
                std::span<std::uint8_t> current) {
    // ISO/IEC 23003-3 §7.4.3. Every uncoded pair, including those after
    // ARITH_STOP or above max_sfb, contributes the context of (0, 0).
    std::ranges::fill(current, 1);
    if (bins.empty()) return;
    Arithmetic arithmetic(bits);
    for (unsigned i = 0; i < bins.size() / 2; ++i) {
        // Pack the three neighbours in the mapped previous window
        // above the last decoded pair.
        auto context = unsigned{previous[i]} << 8;
        if (i + 1 < previous.size()) context |= unsigned{previous[i + 1]} << 12;
        if (i) context |= (unsigned{previous[i - 1]} << 4) | current[i - 1];
        if (i > 3 && current[i - 3] + current[i - 2] + current[i - 1] < 5) context |= 1 << 16;
        unsigned level = 0;
        unsigned msb;
        while ((msb = arithmetic.symbol(model(context + (std::min(level, 7u) << 17)))) == 16) {
            if (++level > 11) throw "unsupported MPEG-H spectral magnitude"sv;
        }
        if (level && !msb) break; // ARITH_STOP
        unsigned a = msb & 3, b = msb >> 2;
        for (unsigned k = 0; k < level; ++k) {
            const auto tail = arithmetic.symbol(aac::lsb[!a ? 1 : !b ? 0 : 2]);
            a = 2 * a + (tail & 1);
            b = 2 * b + (tail >> 1);
        }
        current[i] = static_cast<std::uint8_t>(std::min(15u, a + b + 1));
        bins[2 * i] = a;
        bins[2 * i + 1] = b;
    }
}

#ifdef OOA_HAVE_MPEGH_FDP
// ISO/IEC 23008-3 frequency-domain prediction, in the integer form shared
// by the Fraunhofer and Ittiam decoders. Every FD channel updates its
// history, even without the tool. Prediction applies to the coded spectrum
// of this channel, before TNS and before any M/S or stereo prediction.
void predict(const Windows& windows, std::span<const int> scales, std::span<const int, fdp_lines> quant,
             int spacing, const FdpHistory& prior, FdpHistory& next, Spectrum& spectrum) {
    // 64 q^(4/3) up to q = 181, and 2^((j + 1) / 4) for scale factor 121 + j.
    static const auto power = [] {
        std::array<std::uint32_t, 182> table;
        for (unsigned q = 0; q < table.size(); ++q)
            table[q] = static_cast<std::uint32_t>(std::lround(64 * q * std::cbrt(q)));
        return table;
    }();
    static const auto gain = [] {
        std::array<std::uint32_t, 63> table;
        for (unsigned j = 0; j < table.size(); ++j)
            table[j] = static_cast<std::uint32_t>(std::lround(std::exp2((j + 1) * .25)));
        return table;
    }();
    next = {}; // Lines without a new value restart from zero.
    if (windows.length != n || !windows.bands) return;
    const auto* offsets = windows.offsets;
    unsigned active = windows.bands;
    std::int32_t harmonic = 0;
    if (offsets[active] > fdp_lines) {
        // Limit the update to whole bands, ending exactly at line 132.
        active = 0;
        while (offsets[active] < fdp_lines) ++active;
        // The flag of a narrower spectrum is parsed but predicts nothing.
        if (spacing >= 0) {
            const std::int32_t value = 894 / 3 - spacing;
            harmonic = (894 * 512 + value) / (2 * value); // Harmonic spacing in 1/256 lines.
        }
    }
    const unsigned end = offsets[active];
    std::array<std::int32_t, fdp_lines> estimate{};
    if (harmonic) {
        // Track the harmonic grid. Lines within 1.5 bins of the current
        // harmonic use its second-order predictor. The taps are Q15 and
        // |s1| + |s2| <= 67584, so the sum stays within 32-bit range.
        std::int32_t position = -128, update = 256, s1 = 0, s2 = 0;
        for (unsigned i = 0; i < end; ++i) {
            const auto line = static_cast<std::int32_t>(256 * i);
            if (std::abs(line - position) < 384) {
                const auto sum = std::int64_t{s1} * prior.previous[i] + std::int64_t{s2} * prior.earlier[i];
                const auto rounded = static_cast<std::int32_t>((std::abs(sum) + 16384) >> 15);
                estimate[i] = sum < 0 ? -rounded : rounded;
            }
            if (line == update) {
                position += harmonic;
                auto phase = position & 255;
                if (phase > 128) phase = 256 - phase;
                s1 = fdp_s1[phase];
                s2 = fdp_s2[phase];
                if (!((position >> 8) & 1)) s1 = -s1;
                update = 256 + ((position + 128) >> 8) * 256;
            }
        }
    }
    for (unsigned band = 0; band < active; ++band) {
        const int j = scales[band] - 121;
        const std::uint32_t factor = j < 0 ? 0 : j > 62 ? 65536 : gain[j];
        for (unsigned i = offsets[band]; i < offsets[band + 1]; ++i) {
            const auto q = quant[i];
            auto x = static_cast<std::int32_t>((512 + power[std::min(std::abs(q), 181)] * factor) >> 10);
            if (q < 0) x = -x;
            next.earlier[i] = prior.previous[i];
            next.previous[i] = static_cast<std::int16_t>(std::clamp(x + estimate[i], -31775, 31775));
        }
    }
    for (unsigned i = 0; i < end; ++i) spectrum[i] += 512. * estimate[i];
}
#endif

void channel(BitReader& bits, const Windows& windows, int scale, bool independent, Tns* tns,
             Signal& signal, bool lfe, FdTools tools) {
    const auto bands = windows.bands;
    if (read(bits, 1)) throw "unsupported MPEG-H LTPF"sv;
#ifdef OOA_HAVE_MPEGH_FDP
    int spacing = -1;
    std::array<int, max_group_bands> scales;
    std::array<int, fdp_lines> quant{};
#endif
    if (!independent && windows.length == n && read(bits, 1)) {
        if (lfe) throw "invalid MPEG-H LFE FDP"sv;
        if (tools == FdTools::baseline_sce) throw "invalid MPEG-H Baseline Level 3 object FDP"sv;
#ifdef OOA_HAVE_MPEGH_FDP
        spacing = static_cast<int>(read(bits, 8));
#else
        throw "unsupported MPEG-H FDP"sv;
#endif
    }
    if (read(bits, independent ? 2 : 1)) throw "unsupported MPEG-H alias symmetry"sv;
    std::array<double, max_group_bands> levels;
    for (unsigned i = 0; i < windows.groups * bands; ++i) {
        if (i) scale += ooa::aac::scale_delta(bits, read);
        if (scale < 0 || scale > 255) throw "invalid MPEG-H scale factor"sv;
#ifdef OOA_HAVE_MPEGH_FDP
        scales[i] = scale;
#endif
        levels[i] = std::exp2((scale - 100) * .25);
    }
    if (tns) parse_tns(bits, windows, *tns);

    // ISO/IEC 23003-3 Table 34 and §7.4.3. A reset applies to window
    // zero only. Remap the last window by the ratio of transform sizes.
    const auto prior_length = signal.history.sequence == Sequence::eight_short ? short_n : n;
    const auto previous = std::span(signal.history.context).first(prior_length / 2);
    const auto current = std::span(signal.pending.context).first(windows.length / 2);
    const bool reset = independent || read(bits, 1);
    Context mapped{};
    auto prior = std::span(mapped).first(current.size());
    if (!reset) {
        if (previous.size() == current.size()) {
            std::ranges::copy(previous, prior.begin());
        } else {
            for (unsigned i = 0; i < current.size(); ++i)
                prior[i] = previous[i * previous.size() / current.size()];
        }
    }
    const auto* offsets = windows.offsets;
    auto& spectrum = signal.spectrum;
    spectrum.fill(0);
    for (unsigned w = 0; w < n / windows.length; ++w) {
        auto bins = std::span(spectrum).subspan(w * windows.length, offsets[bands]);
        if (w) std::ranges::copy(current, prior.begin());
        magnitudes(bits, bins, prior, current);
        for (unsigned band = 0; band < bands; ++band) {
            const double level = levels[windows.group[w] * bands + band];
            for (unsigned k = offsets[band]; k < offsets[band + 1]; ++k) {
                auto& q = bins[k];
                if (q == 0) continue;
                const bool positive = read(bits, 1);
#ifdef OOA_HAVE_MPEGH_FDP
                if (windows.length == n && k < fdp_lines) quant[k] = positive ? int(q) : -int(q);
#endif
                q = (positive ? q : -q) * std::cbrt(q) * level;
            }
        }
    }
    if (read(bits, 1)) throw "unsupported MPEG-H FAC"sv;
#ifdef OOA_HAVE_MPEGH_FDP
    static constexpr FdpHistory empty{};
    predict(windows, scales, quant, spacing, independent ? empty : signal.history.fdp, signal.pending.fdp, spectrum);
#endif
}

unsigned read_bands(BitReader& bits, bool shorts) {
    const auto bands = read(bits, shorts ? 4 : 6);
    if (bands > (shorts ? short_bands : long_bands)) throw "invalid MPEG-H max_sfb"sv;
    return bands;
}

Windows read_windows(BitReader& bits) {
    const auto code = static_cast<Sequence>(read(bits, 2));
    const bool kbd = read(bits, 1);
    const bool shorts = code == Sequence::eight_short;
    Windows windows{shorts ? short_n : n, shorts ? aac::short_offsets : aac::long_offsets,
                    code, kbd, read_bands(bits, shorts)};
    if (shorts) {
        for (unsigned w = 1; w < 8; ++w) {
            if (!read(bits, 1)) ++windows.groups;
            windows.group[w] = windows.groups - 1;
        }
    }
    return windows;
}

// ISO/IEC 23003-3 Tables 93 and 138. A common code describes the new
// transform. Each channel still joins its own preceding slope.
Sequence transition(Sequence previous, Sequence code) {
    if (code == Sequence::long_start && short_tail(previous)) return Sequence::stop_start;
    if (previous != Sequence::initial && short_tail(previous) != short_head(code))
        throw "invalid MPEG-H window transition"sv;
    return code;
}

void read_signal(BitReader& bits, bool independent, Signal& s, Tns* tns, Windows& w,
                 FdTools tools, bool common, bool lfe = false) {
    const auto gain = static_cast<int>(read(bits, 8));
    if (!common) w = read_windows(bits);
    if (lfe && w.code != Sequence::only_long) throw "invalid MPEG-H LFE window"sv;
    s.pending.sequence = transition(s.history.sequence, w.code);
    s.pending.kbd = w.kbd;
    channel(bits, w, gain, independent, tns, s, lfe, tools);
}

// An LFE element has neither core_mode nor tns_data_present. A normal
// single-channel element can also carry the signal for an LFE speaker.
void single(BitReader& bits, bool independent, Signal& s, bool lfe, FdTools tools) {
    if (!lfe && read(bits, 1)) throw "unsupported MPEG-H time-domain core"sv;
    const bool filter = !lfe && read(bits, 1);
    Tns tns;
    Windows w{};
    read_signal(bits, independent, s, filter ? &tns : nullptr, w, tools, false, lfe);
    if (filter) apply_tns(w, tns, s.spectrum);
}

// ISO/IEC 23003-3:2020 §7.7.2.3.1, Tables 129–130. Project the window
// products onto sine and cosine modes to obtain the two seven-tap MDST
// kernels. Antisymmetry (current) and symmetry (previous) leave four lags.
struct MdstFilter {
    std::array<double, 4> current{}, previous{};

    // The filter prototype uses N=1024 and KBD alpha=4 even for a
    // shortened transition slope. EIGHT_SHORT shares ONLY_LONG's filters.
    template<unsigned slope>
    static MdstFilter project(bool kbd) {
        constexpr unsigned pad = (n - slope) / 2;
        const auto& rise = kbd_rise<slope, 4>();
        Spectrum edge;
        for (unsigned t = 0; t < n; ++t) {
            if (t < pad) edge[t] = 0;
            else if (t >= pad + slope) edge[t] = 1;
            else edge[t] = kbd ? rise[t - pad]
                               : std::sin(std::numbers::pi * .5 * (t - pad + .5) / slope);
        }
        MdstFilter sums;
        for (unsigned t = 0; t < n; ++t) {
            const double phase = std::numbers::pi * (t + .5 - n * .5) / n;
            for (unsigned d = 0; d <= 3; ++d) {
                sums.current[d] += edge[t] * edge[t] * std::sin(d * phase);
                sums.previous[d] += edge[t] * edge[n - 1 - t] * std::cos(d * phase);
            }
        }
        return sums;
    }

    static MdstFilter make(Sequence sequence, bool head, bool tail) {
        static const std::array full{project<n>(false), project<n>(true)};
        static const std::array compact{project<short_n>(false), project<short_n>(true)};
        const auto& a = (sequence == Sequence::long_stop || sequence == Sequence::stop_start
                         ? compact : full)[head];
        const auto& b = (sequence == Sequence::long_start || sequence == Sequence::stop_start
                         ? compact : full)[tail];
        // The MDCT half-block phase changes the sign of even lags on
        // the rising edge. Round only the combined taps to six decimals.
        const auto tap = [](double sum) { return std::round(sum * (1e6 / n)) / 1e6; };
        MdstFilter filter;
        for (unsigned d = 0; d <= 3; ++d) {
            filter.current[d] = tap(b.current[d] + (d % 2 ? a.current[d] : -a.current[d]));
            filter.previous[d] = tap(a.previous[d]);
        }
        return filter;
    }

    double estimate(unsigned k, std::span<const double> now, std::span<const double> prior) const {
        double odd = 0, even = prior.empty() ? 0 : previous[0] * prior[k];
        for (unsigned d = 1; d <= 3; ++d) {
            // Reflect around the half-sample boundaries of this transform.
            const auto lo = k >= d ? k - d : d - 1 - k;
            const auto hi = k + d < now.size() ? k + d : 2 * now.size() - 1 - k - d;
            odd += current[d] * (now[hi] - now[lo]);
            if (!prior.empty()) even += previous[d] * (prior[hi] + prior[lo]);
        }
        return odd + (k % 2 ? even : -even);
    }
};

// ISO/IEC 23003-3 §7.7.2. M/S is the same sum and difference with no
// prediction term, but signals its mask once per SFB instead of per pair.
struct Stereo {
    struct Band {
        bool used{};
        Prediction alpha;
    };
    std::array<Band, max_group_bands> data{};
    unsigned bands{}, stride{1}, count{};
    double sign{1};
    bool complex{}, use_previous{};

    void parse(BitReader& bits, bool independent, const Windows& w, unsigned right_bands,
               const Signal& a, const Signal& b, StereoHistory& history) {
        const auto mode = read(bits, 2);
        if (!mode) return;
        bands = std::max(w.bands, right_bands);
        stride = mode == 3 ? 2 : 1;
        count = (bands + stride - 1) / stride;
        const bool all = mode == 2 || (mode == 3 && read(bits, 1));
        for (auto& band : std::span(data).first(w.groups * count))
            band.used = all || read(bits, 1);
        if (mode != 3) return;
        sign = read(bits, 1) ? -1 : 1;
        complex = read(bits, 1);
        use_previous = complex && !independent && read(bits, 1);
        const bool time = !independent && read(bits, 1);
        const auto matches = [&](const Signal& s) {
            return (s.history.sequence == Sequence::eight_short) == (w.code == Sequence::eight_short);
        };
        const bool same_length = matches(a) && matches(b);
        if (use_previous && !same_length) throw "invalid MPEG-H prediction transform length"sv;
        if (time && same_length)
            std::copy_n(history.previous.begin(), count, history.pending.begin());
        for (unsigned g = 0; g < w.groups; ++g) {
            Prediction prior;
            for (unsigned i = 0; i < count; ++i) {
                auto& band = data[g * count + i];
                // Prediction uses the opposite sign to a scale-factor
                // delta. Keep integer steps until inverse quantization.
                const auto base = time ? history.pending[i] : prior;
                prior.real = band.used ? base.real - ooa::aac::scale_delta(bits, read) : 0;
                prior.imag = band.used && complex ? base.imag - ooa::aac::scale_delta(bits, read) : 0;
                history.pending[i] = prior;
                band.alpha = {prior.real * .1, prior.imag * .1};
            }
        }
    }

    void apply(const Windows& win, Signal& a, Signal& b, const StereoHistory& history) const {
        auto& left = a.spectrum;
        auto& right = b.spectrum;
        Spectrum downmix, preceding;
        std::span<const double> prior;
        if (use_previous) {
            for (unsigned k = n - win.length; k < n; ++k)
                preceding[k] = .5 * (history.left[k] + sign * history.right[k]);
            prior = std::span(preceding).last(win.length);
        }
        bool head = a.history.sequence == Sequence::initial ? win.kbd : a.history.kbd;
        for (unsigned w = 0; w < n / win.length; ++w) {
            const unsigned base = w * win.length;
            const auto group = std::span(data).subspan(win.group[w] * count, count);
            auto now = std::span(downmix).subspan(base, win.length);
            MdstFilter filter;
            if (complex) {
                // Unselected neighbours still contribute to the MDST.
                std::copy_n(left.begin() + base, win.length, now.begin());
                for (unsigned sfb = 0; sfb < bands; ++sfb) {
                    if (group[sfb / stride].used) continue;
                    for (unsigned k = win.offsets[sfb]; k < win.offsets[sfb + 1]; ++k)
                        now[k] = .5 * (left[base + k] + sign * right[base + k]);
                }
                filter = MdstFilter::make(a.pending.sequence, head, win.kbd);
            }
            for (unsigned i = 0; i < count; ++i) {
                const auto& band = group[i];
                if (!band.used) continue;
                const auto end = base + win.offsets[std::min(bands, (i + 1) * stride)];
                for (unsigned k = base + win.offsets[i * stride]; k < end; ++k) {
                    const double x = left[k];
                    double predicted = right[k] - band.alpha.real * x;
                    if (complex) predicted -= band.alpha.imag * filter.estimate(k - base, now, prior);
                    left[k] = x + predicted;
                    right[k] = sign * (x - predicted);
                }
            }
            // Every subsequent short transform uses its direct predecessor.
            prior = now;
            head = win.kbd;
        }
    }
};

void pair(BitReader& bits, bool independent, Signal& a, Signal& b, StereoHistory& history, FdTools tools) {
    if (read(bits, 2)) throw "unsupported MPEG-H time-domain core"sv;
    const bool tns_active = read(bits, 1);
    const bool common_window = read(bits, 1);
    std::array<Windows, 2> windows{};
    Stereo stereo;
    history.pending = {};
    if (common_window) {
        windows[0] = read_windows(bits);
        windows[1] = windows[0];
        if (!read(bits, 1)) {
            if (tools != FdTools::lc) throw "invalid MPEG-H Baseline common_max_sfb"sv;
            windows[1].bands = read_bands(bits, windows[0].length == short_n);
        }
        stereo.parse(bits, independent, windows[0], windows[1].bands, a, b, history);
    }
    if (read(bits, 1)) throw "unsupported MPEG-H common LTPF"sv;
    std::array<Tns, 2> tns;
    std::array<bool, 2> separate{};
    bool tns_on_lr = false;
    if (tns_active) {
        const bool common_tns = common_window && read(bits, 1);
        tns_on_lr = read(bits, 1);
        if (!tns_on_lr && tools != FdTools::lc) throw "invalid MPEG-H Baseline tns_on_lr"sv;
        if (common_tns) {
            parse_tns(bits, windows[0], tns[0]);
            tns[1] = tns[0];
        } else if (read(bits, 1)) {
            separate.fill(true);
        } else {
            separate[read(bits, 1)] = true;
        }
    }
    read_signal(bits, independent, a, separate[0] ? &tns[0] : nullptr, windows[0], tools, common_window);
    read_signal(bits, independent, b, separate[1] ? &tns[1] : nullptr, windows[1], tools, common_window);
    auto& left = a.spectrum;
    auto& right = b.spectrum;
    const auto filter = [&] {
        apply_tns(windows[0], tns[0], left);
        apply_tns(windows[1], tns[1], right);
    };
    // tns_on_lr orders filtering relative to stereo. With separate windows
    // there is no stereo transform, so both orders apply each filter once.
    if (!stereo.bands) {
        if (tns_active) filter();
        return;
    }
    if (tns_active && !tns_on_lr) filter();
    stereo.apply(windows[0], a, b, history);
    if (tns_on_lr) filter();
    // Alternating pred_dir can feed an amplified residual back through
    // the MDST across many AUs. Limit that recursive spectrum before
    // committing either channel's history or converting the PCM to float.
    if (stereo.use_previous) {
        const auto in_range = [](double x) { return std::abs(x) <= std::numeric_limits<float>::max(); };
        if (!std::ranges::all_of(left, in_range) || !std::ranges::all_of(right, in_range))
            throw "unsupported MPEG-H stereo prediction range"sv;
    }
}

// The inspector stops after a coded prefix. It needs the same arithmetic,
// window and prediction histories as playback, without a synthesis bank.
struct Spectra final : Prefix {
    Spectra(std::vector<FdElement> plan, FdTools profile) : elements(std::move(plan)), tools(profile) {
        unsigned stereo{};
        for (auto& e : elements)
            if (e.type == MpeghChannelElement::Type::pair) e.stereo = stereo++;
        signals.resize(elements.size() + stereo);
        pairs.resize(stereo);
    }

    std::vector<FdElement> elements;
    FdTools tools;
    std::vector<Signal> signals;
    std::vector<StereoHistory> pairs;

    std::string_view read(BitReader& bits, std::size_t ordinal, bool independent) override try {
        const auto& e = elements[ordinal];
        if (e.type == MpeghChannelElement::Type::pair)
            pair(bits, independent, signals[e.first], signals[e.second], pairs[e.stereo], tools);
        else
            single(bits, independent, signals[e.first], e.type == MpeghChannelElement::Type::lfe, tools);
        return {};
    } catch (std::string_view error) {
        return error;
    }

    void commit() noexcept override {
        for (const auto& e : elements) {
            if (e.type != MpeghChannelElement::Type::pair) continue;
            auto& p = pairs[e.stereo];
            p.previous = p.pending;
            p.left = signals[e.first].spectrum;
            p.right = signals[e.second].spectrum;
        }
        for (auto& s : signals) s.history = s.pending;
    }

    void reset() noexcept override {
        for (auto& p : pairs) p = {};
        for (auto& s : signals) s.history = {};
    }

    std::size_t bytes() const noexcept override {
        return sizeof(*this) + elements.capacity() * sizeof(FdElement) + signals.capacity() * sizeof(Signal)
               + pairs.capacity() * sizeof(StereoHistory);
    }
};
} // namespace

FdLimits fd_limits(const MpeghConfig& c) noexcept {
    const auto primary = complexity_level(c.profile_level);
    if (!primary || primary > 4 || c.sample_rate != 48000 || c.frame_length_index != 1) return {};
    const auto level = std::min(primary, c.compatible_baseline_level.value_or(primary));
    constexpr FdLimits limits[]{{5, 5}, {9, 9}, {16, 16}, {ObjectMetadata::max_objects, 24}};
    auto result = limits[level - 1];
    result.level = level;
    if (!uses_baseline(c)) return result;

    // ISO/IEC 23008-3:2019/Amd.2 §4.8.2.5–6. All coded signals are decoded
    // before MAE selection. Either Level 3 limit can require the SCE-only mode.
    if ((c.downmix && c.downmix->phase_align) ||
        std::ranges::any_of(c.groups, [](const auto& g) { return g.type > 1; })) return {};
    result.tools = FdTools::baseline;
    // A compatibility indication cannot raise the primary LC limit.
    if (level != 3 || c.profile_level == 0x0d) return result;
    unsigned signals{};
    for (const auto& group : c.groups) signals += group.signals;
    if (signals <= result.signals && c.reference_layout.speaker_count <= result.reference) return result;
    if (std::ranges::any_of(c.groups, [](const auto& g) { return g.type != 1; }) ||
        std::ranges::any_of(c.channel_elements, [](const auto& e) {
            return e.type != MpeghChannelElement::Type::single || !e.plain;
        })) return {};
    return {24, 24, level, FdTools::baseline_sce};
}

std::string_view make_fd_prefix(const MpeghConfig& config, std::size_t preceding, std::unique_ptr<Prefix>& out) {
    const auto limits = fd_limits(config);
    if (!limits.signals) return "unsupported MPEG-H frame profile";
    if (preceding > config.channel_elements.size()) return "inconsistent MPEG-H extension layout";
    if (preceding > limits.signals) return "unsupported MPEG-H signal count";
    // A shifted CPE only reorders output speakers. Its two spectral
    // histories stay together in transmission order across all AUs.
    std::vector<FdElement> plan;
    plan.reserve(preceding);
    unsigned signals{};
    for (const auto& e : std::span(config.channel_elements).first(preceding)) {
        if (!e.plain) return "unsupported MPEG-H core tools";
        FdElement binding{e.type, signals++};
        if (e.type == MpeghChannelElement::Type::pair) binding.second = signals++;
        if (signals > limits.signals) return "unsupported MPEG-H signal count";
        plan.push_back(binding);
    }
    out = std::make_unique<Spectra>(std::move(plan), limits.tools);
    return {};
}

struct FdChannels::State {
    // An LC low-delay OAM update needs at most 3 framing bits per slot
    // and 64 bits per object (presence, width, eight signed deltas and
    // their flags). Four slots bound a block. HOA uses the same byte budget.
    struct Segments {
        std::array<std::uint8_t, 2 + 32 * ObjectMetadata::max_objects> bytes;
        std::size_t committed{};

        // Write beyond the accepted prefix. If another group or spectrum
        // fails, a retry overwrites only this AU's uncommitted suffix.
        std::size_t append(Extension& part) {
            if (part.start && committed) throw "interrupted MPEG-H metadata segments"sv;
            if (!part.start && !committed) throw "MPEG-H metadata continuation without start"sv;
            if (part.start && part.end) return 0;
            if (part.bytes() > bytes.size() - committed) throw "unsupported MPEG-H metadata block size"sv;
            auto size = committed;
            std::uint64_t byte;
            while (part.payload->read(8, byte)) bytes[size++] = static_cast<std::uint8_t>(byte);
            if (part.end) {
                part.payload.emplace(std::span(bytes).first(size));
                return 0;
            }
            part.payload.reset();
            return size;
        }
    };

    State(std::vector<FdElement> plan, bool lengths, std::vector<FdExtension> ext, bool metadata_at_end, FdTools tools)
        : spectra(std::move(plan), tools), element_lengths(lengths), extensions(std::move(ext)),
          overlap(spectra.signals.size()) {
        if (metadata_at_end) {
            const auto fills = std::ranges::count(extensions, FdExtension::Type::fill, &FdExtension::type);
            segments.resize(extensions.size() - fills);
        }
    }

    Spectra spectra;
    bool element_lengths;
    std::vector<FdExtension> extensions;
    std::vector<Spectrum> overlap;
    std::vector<Segments> segments;
    ooa::aac::Filterbank filterbank;

    struct Frame {
        // Each OAM group and the HOA field consume at least one core signal.
        // Fragments follow declaration order, independently of signal order.
        std::array<std::optional<BitReader>, ObjectMetadata::max_objects> objects;
        std::optional<BitReader> hoa;
        std::array<std::size_t, ObjectMetadata::max_objects> pending;
        std::size_t groups{};
        auto payloads() const noexcept { return std::span(objects).first(groups); }
    };

    std::string_view parse(BitReader, Spectra&, bool independent, bool reuse_oam, Frame&);

    void synthesize(std::size_t ch, std::span<float> pcm) noexcept {
        const auto& s = spectra.signals[ch];
        const auto& current = s.pending;
        // Only the first transform inherits the last AU's trailing shape.
        // On entry both slopes use the transmitted window_shape.
        const bool head = s.history.sequence == Sequence::initial ? current.kbd : s.history.kbd;
        filterbank.synthesize(s.spectrum, current.sequence, head, current.kbd,
                              overlap[ch], pcm.subspan(ch), pcm.size() / n);
    }
};

FdChannels::FdChannels(std::vector<FdElement> elements, bool element_lengths,
                       std::vector<FdExtension> extensions, bool metadata_at_end, FdTools tools)
    : state_(std::make_unique<State>(std::move(elements), element_lengths, std::move(extensions),
                                     metadata_at_end, tools)) {}
FdChannels::~FdChannels() = default;
FdChannels::FdChannels(FdChannels&&) noexcept = default;
FdChannels& FdChannels::operator=(FdChannels&&) noexcept = default;

void FdChannels::reset() noexcept {
    state_->spectra.reset();
    for (auto& tail : state_->overlap) tail = {};
    for (auto& segment : state_->segments) segment.committed = 0;
}

bool FdChannels::assembling_metadata() const noexcept {
    return std::ranges::any_of(state_->segments, [](const auto& segment) { return segment.committed; });
}

void FdChannels::copy_overlap(std::span<float> interleaved) const noexcept {
    const auto& overlap = state_->overlap;
    for (std::size_t ch = 0; ch < overlap.size(); ++ch)
        for (std::size_t t = 0; t < interleaved.size() / overlap.size(); ++t)
            interleaved[t * overlap.size() + ch] = static_cast<float>(overlap[ch][t]);
}

std::string_view FdChannels::State::parse(BitReader bits, Spectra& audio, bool independent,
                                          bool reuse_oam, Frame& frame) {
    auto ext = extensions.begin();
    std::size_t segment{};
    for (std::size_t i = 0;; ++i) {
        while (ext != extensions.end() && ext->preceding_elements == i) {
            const auto& e = *ext++;
            Extension block;
            if (const auto error = read_extension(bits, e.default_bytes, e.segment_flags, block); !error.empty())
                return error;
            if (e.type == FdExtension::Type::fill) continue;
            if ((!block.start || !block.end) && (segments.empty() || independent))
                return "unsupported MPEG-H metadata spanning access units";
            if (!segments.empty()) {
                frame.pending[segment] = segments[segment].append(block);
                ++segment;
            }
            const bool object = e.type == FdExtension::Type::oam;
            auto& payload = object ? frame.objects[frame.groups++] : frame.hoa;
            if (block.bytes()) payload = block.payload;
            else if (block.end && !(object && reuse_oam))
                return block.payload ? "invalid MPEG-H metadata length" : "unsupported missing MPEG-H metadata element";
        }
        if (i == audio.elements.size()) break;
        // mpegh3daFrame: only SCE, CPE and LFE carry a 16-bit bit count.
        // Limit the arithmetic preview as well as the consumed payload.
        std::optional<BitReader> bounded;
        if (element_lengths) {
            const auto length = read(bits, 16);
            bounded = bits;
            if (!bits.skip(length)) return "truncated MPEG-H channel element";
            (void)bounded->limit(length);
        }
        auto& payload = bounded ? *bounded : bits;
        if (const auto error = audio.read(payload, i, independent); !error.empty()) return error;
        if (bounded && bounded->remaining_bits()) return "invalid MPEG-H channel element length";
    }
    if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
        return "invalid MPEG-H frame padding";
    return {};
}

std::string_view FdChannels::decode(BitReader bits, std::span<float> interleaved, bool independent,
                                    ObjectMetadata* oam, HoaAmbience* hoa, const FdPreRoll* entry) try {
    auto& spectra = state_->spectra;
    const auto channels = spectra.signals.size();
    const auto stride = channels + (hoa ? hoa->extra_channels() : 0);
    if (interleaved.size() != n * stride) return "invalid MPEG-H PCM extent";
    State::Frame frame;
    const auto error = state_->parse(bits, spectra, independent, oam && (!independent || entry), frame);
    if (!error.empty()) return error;
    if (oam) {
        const auto payloads = frame.payloads();
        if (entry && !entry->cold && std::ranges::any_of(payloads, [](const auto& p) { return !p; })) {
            // A seek uses the embedded AU. Check it in isolation only for
            // a live access point that relies on the preceding trajectory.
            Spectra hidden(spectra.elements, spectra.tools);
            State::Frame prior;
            const auto err = state_->parse(entry->audio, hidden, true, false, prior);
            if (!err.empty()) return err;
            oam->check_preroll(prior.payloads(), payloads);
        }
        oam->prepare(payloads, independent);
    }
    if (hoa) {
        if (frame.hoa) hoa->decode(*frame.hoa, independent);
        else hoa->hold();
    }
    if (oam) oam->commit();
    for (std::size_t i = 0; i < state_->segments.size(); ++i)
        state_->segments[i].committed = frame.pending[i];
    for (std::size_t ch = 0; ch < channels; ++ch)
        state_->synthesize(ch, interleaved);
    spectra.commit();
    if (hoa) hoa->synthesize(interleaved);
    return {};
} catch (std::string_view error) {
    return error;
}

} // namespace ooa::mpegh
