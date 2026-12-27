// SPDX-License-Identifier: Apache-2.0
#include "lbr_residual.hpp"
#include "lbr_downmix.hpp"

#include <bit>
#include <cmath>
#include <numbers>
#include <optional>

namespace ooa::dts::lbr {
namespace {
using namespace std::string_view_literals;
using Coefficients = std::array<double, 8>;
using Factors = std::array<int, 8>;
using Samples = std::span<float, 128>;

// TS 102 114 Tables 9-20 and 9-24. The profile is per channel pair.
// Reordering changes the destination band, not the quantizer in the coded slot.
struct Profile {
    unsigned bands, clock_bands, min_mono, max_mono, detail;
    std::array<unsigned, 32> levels{};

    Profile(LbrClock clock, unsigned channels, unsigned rate, unsigned bitrate)
        : bands(clock.coded_frames / 128), clock_bands(clock.frames / 128) {
        // Coded rate / coded bands = source rate / (output frames / 128).
        // Keep this ratio exact for 2/3 and 1/3 bandwidth streams.
        const auto base = 500 + 250 * channels;
        const auto from_khz = [&](unsigned k) { return std::min(bands, clock_bands * 2000 * k / rate); };
        min_mono = from_khz(2);
        max_mono = from_khz(14);
        detail = from_khz(bitrate >= 176 * base ? 24 : bitrate >= 100 * base ? 18 : 16);
    }

    void quantizers(unsigned code, unsigned rate) {
        const auto level = (code >> 3) & 7;
        const auto slope = code >> 6;
        for (unsigned b = 0; b < bands; ++b) {
            const auto f = 12 * b * rate / (1000 * clock_bands);
            const auto snr = 18000 / (f + 100 + 40 * slope) + 20 * level;
            levels[b] = snr <= 95 ? 1 : snr <= 140 ? 2 : snr <= 180 ? 3 : snr <= 230 ? 4 : 5;
        }
        // The peak selector reallocates the first eight slots. In slots
        // 6..7 the peak can be transmitted as an explicit band index.
        constexpr unsigned source[8][8]{
            {0, 1, 2, 3, 4, 5, 6, 7}, {1, 0, 2, 3, 4, 5, 6, 7},
            {3, 1, 0, 2, 4, 5, 6, 7}, {1, 2, 3, 0, 4, 5, 6, 7},
            {1, 2, 5, 3, 0, 4, 6, 7}, {1, 2, 2, 5, 3, 0, 4, 6},
            {1, 2, 2, 6, 5, 3, 0, 4}, {1, 2, 2, 6, 5, 4, 0, 3}
        };
        const auto peak = code & 7;
        if (peak >= bands) throw "unsupported_dts_lbr_peak_band"sv;
        const auto base = levels;
        for (unsigned i = 0; i < std::min(bands, 8u); ++i) levels[i] = base[source[peak][i]];
    }
};

// Table 9-29. Interpolate signed deltas toward the preceding knot.
void read_envelope(Bits& bits, Factors& f) {
    f[0] = static_cast<int>(bits.variable(tables::fstRsdAmp));
    for (unsigned pos = 0; pos < 7;) {
        const auto step = bits.variable(tables::rsdAppx) + 1;
        if (step > 7 - pos) throw "invalid_dts_lbr_grid_distance"sv;
        const auto d = static_cast<int>(bits.variable(tables::rsdAmp));
        const auto delta = (d & 1) ? (d + 1) / 2 : -(d / 2);
        for (unsigned i = 1; i <= step; ++i)
            f[pos + i] = f[pos] + delta * static_cast<int>(i) / static_cast<int>(step);
        pos += step;
    }
}

int escape(Bits& bits) {
    const auto value = bits.escape();
    if (value > 56) throw "invalid_dts_lbr_grid_value"sv;
    return static_cast<int>(value);
}

// Tables 9-27 and 9-30. Decode each bit of the prefix once, including
// the suffixes of the two five-bit escape prefixes 10111 and 00111.
int grid2_value(Bits& bits) {
    if (!bits.read(1)) return bits.read(1) ? 1 : 2;
    if (bits.read(1)) return 0;
    for (int i = 3; i <= 5; ++i)
        if (!bits.read(1)) return i;
    for (int i = 6; i <= 9; ++i)
        if (bits.read(1)) return i;
    switch (bits.read(2)) {
        case 0: return 10;
        case 3: return 11;
        case 2: return bits.read(1) ? 16 : 12;
    }
    if (!bits.read(1)) {
        if (bits.read(1)) return 17;
        return bits.read(1) ? 13 : 18;
    }
    if (!bits.read(1)) return 14;
    return bits.read(1) ? escape(bits) : 15;
}

int grid3_value(Bits& bits) {
    if (bits.read(1)) return 16;
    if (bits.read(1)) return 15;
    if (!bits.read(1)) return 17;
    if (!bits.read(1)) return 14;
    if (!bits.read(1)) return 18;
    if (!bits.read(1)) return 13;
    if (bits.read(1)) return 19;
    if (!bits.read(1)) return 12;
    if (bits.read(1)) return 20;
    if (!bits.read(1)) return 11;
    if (bits.read(1)) return 21;
    return bits.read(1) ? escape(bits) : 10;
}

struct Grid {
    std::array<Factors, 11> coarse{};
    std::array<std::array<int, 64>, 3> temporal{};
    std::array<int, 32> average{};
    std::array<Factors, 32> detail{};

    void grid1(Bits& bits, unsigned first, unsigned bands) {
        const auto size = bands == 32 ? 11u : bands == 16 ? 8u : std::min(bands, 6u);
        for (unsigned b = first; b < size; ++b) read_envelope(bits, coarse[b]);
        for (unsigned b = 4; b < bands; ++b)
            average[b] = 16 - static_cast<int>(bits.variable(tables::avgG3));
    }

    void grid2(Bits& bits, unsigned first, unsigned last) {
        for (unsigned b = first; b < last; ++b)
            for (unsigned i = 0; i < 64; i += 8)
                if (bits.read(1))
                    for (unsigned j = i; j < i + 8; ++j) temporal[b][j] = grid2_value(bits);
    }

    void grid3(Bits& bits, unsigned band) {
        for (auto& v : detail[band]) v = 16 - grid3_value(bits);
    }

    // Interpolate the overlapping Grid 1 envelopes at the centers of
    // the 32-band grid in Q7. Bands 4 and 5 share the same envelope.
    int scale(unsigned b, unsigned pair) const {
        constexpr unsigned centers[]{0, 1, 2, 3, 4, 6, 9, 13, 18, 24, 31};
        const auto block = pair / 8;
        if (b < 4) return coarse[b][block];
        unsigned k = 4;
        while (centers[k] < b) ++k;
        int value = coarse[k][block];
        if (b == 5) value = coarse[4][block];
        else if (b != centers[k]) {
            const auto width = centers[k] - centers[k - 1];
            const auto weight = static_cast<int>((128 * (b - centers[k - 1]) + width / 2) / width);
            value = ((128 - weight) * coarse[k - 1][block] + weight * value) >> 7;
        }
        return value + average[b] + detail[b][block] - temporal[b < 10 ? 0 : b < 18 ? 1 : 2][pair];
    }
};

// Table 9-28, nCodeVal. The symbol at the root beginning with '1'
// takes two bits; the two longest positive codes take six.
std::optional<unsigned> level8(Bits& bits) {
    if (bits.remaining() < 2) return {};
    const auto start = bits.read(2);
    if (start & 1) return start == 1 ? 2 : 3;
    if (start == 2) {
        if (!bits.remaining()) return {};
        return bits.read(1) ? 0 : 4;
    }
    for (auto index : {1u, 5u, 6u, 7u}) {
        if (!bits.remaining()) return {};
        if (!bits.read(1)) return index;
    }
    return 4;
}

template<std::size_t Base>
unsigned unpack(Bits& bits, Samples out, const std::array<double, Base>& levels,
                const StereoDownmix::Sources& sources) {
    constexpr unsigned group = Base == 3 ? 5 : 3;
    constexpr unsigned width = Base == 3 ? 8 : 7;
    constexpr unsigned limit = Base == 3 ? 243 : 125;
    // Table 9-28 carries excess digits through an ordinary band. In a
    // mixed ECS band each local quarter has its own final codeword
    // (V1.3.1 §9.4.8.4). Its unused digits must stay out of the next quarter.
    const unsigned span = sources == StereoDownmix::Sources{} ? 128 : 32;
    for (unsigned begin = 0; begin < out.size(); begin += span) {
        if (sources[begin / 32]) continue;
        const auto end = begin + span;
        for (unsigned i = begin; i < end; i += group) {
            if (bits.remaining() < width) return i;
            auto word = bits.read(width);
            if (word >= limit) throw "invalid_dts_lbr_packed_samples"sv;
            for (unsigned j = group; j-- > 0;) {
                if (i + j < end) out[i + j] = static_cast<float>(levels[word % Base]);
                word /= Base;
            }
        }
    }
    return 128;
}

unsigned read_samples(Bits& bits, unsigned level, Samples samples, const StereoDownmix::Sources& sources) {
    if (!bits.remaining()) return 0;
    const auto method = bits.read(1);
    // TS 102 114 V1.3.1 §9.4.8.4. Replaced quarters still have a
    // band coding method, but contribute no local sample bits.
    if (level == 2 && !method) return unpack(bits, samples, tables::residualLevels3, sources);
    if (level == 3) return unpack(bits, samples, tables::residualLevels5, sources);
    for (unsigned i = 0; i < samples.size(); ++i) {
        if (sources[i / 32]) continue;
        auto& x = samples[i];
        switch (level) {
            case 1:
                if (!bits.remaining()) return i;
                x = static_cast<float>(tables::residualQuant10[bits.read(1)]);
                break;
            case 2:
                if (!bits.remaining()) return i;
                if (bits.read(1)) {
                    if (!bits.remaining()) return i;
                    x = static_cast<float>(tables::residualQuant16[bits.read(1)]);
                } else x = 0;
                break;
            case 4: {
                const auto index = level8(bits);
                if (!index) return i;
                x = static_cast<float>(tables::residualLevels8[*index]);
                break;
            }
            case 5:
                if (bits.remaining() < 4) return i;
                x = static_cast<float>(tables::residualLevels16[bits.read(4)]);
                break;
        }
    }
    return 128;
}

bool zero_tail(Bits bits) {
    while (bits.remaining() >= 8)
        if (bits.read(8)) return false;
    return !bits.read(static_cast<unsigned>(bits.remaining()));
}

// Some encoders append three zero bytes after byte alignment. Test only
// at boundaries where a zero prefix cannot describe the next field.
bool zero_lookahead(Bits bits) {
    return bits.remaining() / 8 == 3 && zero_tail(bits);
}

// Complete high-grid and first time-sample layers can carry zero
// lookahead after the final symbol, in addition to byte alignment.
void end_of_layer(Bits bits, bool zero_alignment = false) {
    if ((zero_alignment || bits.remaining() >= 8) && !zero_tail(bits))
        throw "unsupported_dts_lbr_layer_data"sv;
}

// Section 9.6.3.5. Asymmetric sine quantization around code 8,
// followed by the reflection-to-direct step-up recursion.
Coefficients read_lpc(Bits& bits) {
    Coefficients a{};
    for (unsigned i = 0; i < 8; ++i) {
        const auto code = static_cast<int>(bits.read(4)) - 8;
        const auto k = std::sin(std::numbers::pi * code / (code < 0 ? 17 : 15));
        const auto previous = a;
        for (unsigned j = 0; j < i; ++j) a[j] += k * previous[i - 1 - j];
        a[i] = k;
    }
    return a;
}

// The residual grid has half-octave index steps with two low-end
// reconstruction levels. This scale is distinct from tonal amplitudes.
float amplitude(int index) {
    static const auto values = [] {
        std::array<float, 56> a{0.125f, 0.375f};
        for (unsigned i = 2; i < a.size(); ++i) a[i] = std::exp2(0.5f * static_cast<float>(i) - 1.75f);
        return a;
    }();
    // Apply both differential corrections before the range decision.
    // A grid cell outside the 56 active steps has zero gain.
    const auto i = static_cast<unsigned>(index);
    return i < values.size() ? values[i] : 0.0f;
}

using Balance = std::array<float, 4>;
using BalanceCodes = std::array<unsigned, 4>;

BalanceCodes read_balance(Bits& bits, unsigned minimum) {
    BalanceCodes codes{};
    for (auto& code : codes) code = bits.variable(tables::stGrid) + minimum;
    return codes;
}

// Convert Table 9-23 codes using measured FFmpeg 9.1 impulse ratios.
// The base-two exponent advances by 0.5 through rank 10, then by 1.
// The last boost repeats the previous peak. The last cut mutes.
float balance_gain(unsigned code) {
    const bool cut = code & 1;
    const auto rank = code / 2;
    if (rank > (cut ? 17u : 16u)) throw "unsupported_dts_lbr_balance"sv;
    if (rank == 17) return 0;
    if (!rank) return 1;
    const auto step = static_cast<float>(std::min(rank, cut ? 16u : 15u));
    const auto octaves = step <= 10 ? step * 0.5f - 0.25f : step - 5.25f;
    return std::exp2(cut ? -octaves : octaves);
}

Balance gains(const BalanceCodes& codes) {
    Balance result{};
    std::ranges::transform(codes, result.begin(), balance_gain);
    return result;
}

struct ShortImage {
    std::array<BalanceCodes, 2> balance;
    bool neutral_average;
    bool neutral_extra{true};
};

// Table 9-23 counts one Grid 3 average at four bands. §9.6.3.3.6
// leaves all four bands outside Grid 3. Check both bit positions through
// the last channel image and byte alignment before applying either image.
std::optional<ShortImage> short_image(Bits bits, bool average, unsigned additional_channels) {
    try {
        ShortImage image{};
        image.neutral_average = !average || bits.variable(tables::avgG3) == 16;
        const unsigned minimum[]{bits.read(4), bits.read(4)};
        for (unsigned c = 0; c < 2; ++c) image.balance[c] = read_balance(bits, minimum[c]);
        // Pair zero can carry one four-knot group per additional channel.
        // A non-neutral suffix is still a possible alternative parsing.
        if (bits.remaining() >= 8) {
            for (unsigned c = 0; c < additional_channels; ++c) {
                const auto codes = read_balance(bits, bits.read(4));
                if (codes != BalanceCodes{}) image.neutral_extra = false;
            }
        }
        if (bits.remaining() > 7 || !zero_tail(bits)) return {};
        return image;
    } catch (std::string_view) {
        return {};
    }
}

struct ChannelData {
    Grid grid;
    std::array<std::array<Coefficients, 2>, 3> filters{};
    std::array<unsigned, 32> coded{};
    std::array<Balance, 8> balance{};
};

struct Substitution {
    std::minstd_rand& noise;
    std::span<float> shared;
    std::array<bool, 32> ready{};

    void fill(unsigned b, std::span<float> missing) {
        const float peak = (std::numbers::pi_v<float> / 16) * static_cast<float>(std::min(4u, b - 1));
        constexpr float unit = 2.0f / static_cast<float>(std::minstd_rand::max());
        const auto generate = [&](std::span<float> samples) {
            for (auto& x : samples) x = peak * (static_cast<float>(noise()) * unit - 1);
        };
        if (shared.empty()) return generate(missing);

        // V1.3.1 §9.5.7. Each original channel needs the same value at
        // a given band and time, even if TS2 ended at a different sample.
        const auto band = shared.subspan(128 * b, 128);
        if (!ready[b]) {
            generate(band);
            ready[b] = true;
        }
        std::ranges::copy(band.last(missing.size()), missing.begin());
    }
};

struct Pair {
    Profile p;
    unsigned channels;
    std::span<float> output;
    const StereoDownmix& downmix;
    unsigned channel_start;
    std::array<ChannelData, 2> data{};
    std::array<unsigned, 32> ms{}, lr{};
    std::array<unsigned, 32> order{};
    bool spatial{};

    Samples band(unsigned ch, unsigned b) {
        return output.subspan(128 * (p.bands * ch + b)).first<128>();
    }

    void grid1(Bits bits, unsigned additional_channels, Mix mix) {
        // At 8/16/32 kHz the 2 kHz split occurs at band 4. The two
        // lower stereo envelopes are interleaved in the first layer.
        const auto first = channels == 1 ? 2u : p.min_mono;
        for (unsigned b = 2; b < first; ++b)
            for (auto& ch : data) read_envelope(bits, ch.grid.coarse[b]);
        data[0].grid.grid1(bits, first, p.bands);
        if (p.bands == 4) {
            // Two four-bit minima and eight variable codes need at least
            // 16 bits. Only pair zero can also carry an image for other pairs.
            std::optional<ShortImage> direct, prefixed;
            if (bits.remaining() >= 16 && first < p.bands && channels == 2) {
                direct = short_image(bits, false, additional_channels);
                prefixed = short_image(bits, true, additional_channels);
            }
            // Long zero fill can also spell eight non-neutral 0000 codes.
            const auto code = bits.remaining() >= 2 ? bits.read(2) : 0u;
            const bool empty = (code == 0 || code == 3) && zero_tail(bits);
            if (empty + direct.has_value() + prefixed.has_value() != 1 || (prefixed && !prefixed->neutral_average))
                throw "unsupported_dts_lbr_short_grid"sv;
            if (empty) return;
            const auto& image = direct ? *direct : *prefixed;
            if (!image.neutral_extra && mix != Mix::embedded_stereo) throw "unsupported_dts_lbr_spatial"sv;
            for (unsigned c = 0; c < 2; ++c) data[c].balance[0] = gains(image.balance[c]);
            spatial = true;
            return;
        }
        if (channels < 2) return end_of_layer(bits);
        if (bits.remaining() < 8) return;
        spatial = true;
        const unsigned minimum[]{bits.read(4), bits.read(4)};
        for (unsigned i = 0; i < p.bands / 4; ++i)
            for (unsigned c = 0; c < 2; ++c) data[c].balance[i] = gains(read_balance(bits, minimum[c]));
        // Table 9-23. Pair zero may end with a separate image for other
        // channels. A stereo-only output has no use for those gains.
        // At eight or more bands an all-zero extra image needs at least
        // 4 + 8 * 4 bits (Table 9-60, stGrid code 0000).
        if (mix == Mix::embedded_stereo || zero_lookahead(bits)) return;
        if (bits.remaining() >= 8) {
            for (unsigned c = 0; c < additional_channels; ++c) {
                if (bits.read(4)) throw "unsupported_dts_lbr_spatial"sv;
                for (unsigned i = 0; i < p.bands; ++i)
                    if (bits.variable(tables::stGrid)) throw "unsupported_dts_lbr_spatial"sv;
            }
            if (bits.remaining() >= 8) throw "unsupported_dts_lbr_spatial"sv;
        }
    }

    void lpc(Bits& bits, unsigned b) {
        for (unsigned c = 0; c < channels; ++c) {
            auto& filters = data[c].filters[b];
            filters[0] = read_lpc(bits);
            filters[1] = b == 2 ? filters[0] : read_lpc(bits);
        }
    }

    // Tables 9-22..28. In the partial-mono range the first pass
    // transmits a single signal. A second pass can add the other channel
    // using the same permutation. Higher bands carry both consecutively.
    void samples(Bits& bits, unsigned slot, bool second = false) {
        const bool shared = channels == 2 && slot >= p.min_mono && slot < p.max_mono;
        const unsigned first = second && shared ? 1 : 0;
        const unsigned end = shared ? first + 1 : channels;
        const auto width = static_cast<unsigned>(std::bit_width(p.bands - 1));
        const auto b = first ? order[slot] : slot < 6 ? slot : bits.read(width);
        if (data[first].coded[b]) throw "invalid_dts_lbr_band_order"sv;
        order[slot] = b;
        auto& grid = data[first].grid;
        if (slot == 12) {
            for (unsigned i = 4; i < p.detail; ++i)
                if (!data[first].coded[i]) grid.grid3(bits, i);
        } else if (slot < 12 && b >= 4) {
            grid.grid3(bits, b);
        }
        // V1.3.1 §9.4.8.4. The slot determines how many channels
        // follow; the reordered band determines which flags precede them.
        if (channels == 2 && (!second || b >= p.max_mono)) ms[b] = bits.read(8);
        if (second) lr[b] = bits.read(8);
        for (unsigned c = first; c < end; ++c) {
            const auto count = read_samples(bits, p.levels[slot], band(c, b), downmix.sources(channel_start + c, b));
            if (count != 128 && !second && slot < 6) throw "truncated_dts_lbr_data"sv;
            data[c].coded[b] = count;
        }
        // SecChPres (Table 9-28) commits a complete secondary subband
        // only while the partial-mono pass still has its lookahead.
        if (first && bits.remaining() < 20) data[1].coded[b] = 0;
    }

    void high(Bits bits, unsigned rate) {
        p.quantizers(bits.read(8), rate);
        lpc(bits, 0);
        lpc(bits, 1);
        samples(bits, 0);
        samples(bits, 1);
        for (unsigned b = 0; b < 2; ++b)
            for (unsigned c = 0; c < channels; ++c)
                read_envelope(bits, data[c].grid.coarse[b]);
        end_of_layer(bits);
    }

    // The first Grid 2 group is carried by both time-sample passes.
    // On a four-band grid it maps to no coded samples (§9.6.3.3.5).
    void first_temporal_grid(Bits& bits, unsigned channel) {
        if (p.bands == 4) {
            // V1.3.1 §9.4.8.3 also carries Grid3 averages in TS2.
            // The eight zero Grid2 flags start with 0000 (avgG3 = 13),
            // so neither encoding of mean 16 can consume a bare grid.
            if (channel == 1) {
                auto after_average = bits;
                if (after_average.variable(tables::avgG3) == 16) bits = after_average;
            }
            if (bits.read(8)) throw "unsupported_dts_lbr_short_grid"sv;
        } else {
            data[channel].grid.grid2(bits, 0, 1);
        }
    }

    void times1(Bits bits) {
        lpc(bits, 2);
        samples(bits, 2);
        samples(bits, 3);
        first_temporal_grid(bits, 0);
        for (unsigned b = 4; b < std::min(p.bands, 6u); ++b) samples(bits, b);
        end_of_layer(bits, p.bands == 4);
    }

    void times2(Bits bits) {
        const auto groups = p.bands == 32 ? 3u : p.bands == 16 ? 2u : 1u;
        data[0].grid.grid2(bits, 1, groups);
        const auto end = channels == 1 ? p.bands : p.max_mono;
        for (unsigned slot = 6; slot < end; ++slot) {
            // A new explicit band index of zero would repeat band 0.
            if (bits.remaining() < 8 || zero_lookahead(bits)) return;
            samples(bits, slot);
        }
        if (channels == 2 && p.min_mono < p.bands && bits.remaining() >= 8) {
            auto& grid = data[1].grid;
            grid.grid1(bits, p.min_mono, p.bands);
            first_temporal_grid(bits, 1);
            grid.grid2(bits, 1, groups);
            for (unsigned slot = p.min_mono; slot < p.bands; ++slot) {
                // Shared slots reuse the primary permutation and can
                // legitimately begin with zero-valued stereo flags.
                if (bits.remaining() < 20 || (slot >= p.max_mono && zero_lookahead(bits))) return;
                samples(bits, slot, true);
            }
        }
        end_of_layer(bits, p.bands == 4);
    }

    // ECS replaces time samples (V1.3.1 §9.4.8.4). Copy dequantized
    // samples before applying each channel's scale grid (§9.6.3.6)
    // and predictor. Local decoding skips exactly these quarters.
    void distribute(std::span<float> planes, unsigned total) {
        for (unsigned ch = 2; ch < total; ++ch) {
            for (unsigned b = 0; b < p.bands; ++b) {
                const auto sources = downmix.sources(ch, b);
                for (unsigned q = 0; q < sources.size(); ++q) {
                    if (!sources[q]) continue;
                    const auto c = sources[q] - 1;
                    // For complete upper pairs MS only changes polarity
                    // during an LR swap (§9.6.3.6). Exclude any interval
                    // where coded samples and channel identities can differ.
                    const auto joint = b >= p.min_mono && data[1].coded[b] == 128 ? lr[b] : (ms[b] | lr[b]);
                    if (data[c].coded[b] < 32 * (q + 1) || (joint & (3u << (2 * q))))
                        throw "unsupported_dts_lbr_replacement_source"sv;
                    const auto dest = 128 * (ch * p.bands + b) + 32 * q;
                    std::copy_n(band(c, b).begin() + 32 * q, 32, planes.begin() + dest);
                }
            }
        }
    }

    void check_replacements() const {
        // Tables 9-28 and 9-32. A shared slot can carry only the primary.
        // Reordering can move its destination past the 14 kHz split.
        const auto slots = std::span(order).subspan(p.min_mono, p.max_mono - p.min_mono);
        for (unsigned b = 0; b < p.bands; ++b) {
            for (unsigned c = 0; c < channels; ++c) {
                if (downmix.sources(channel_start + c, b) == StereoDownmix::Sources{}) continue;
                if (data[c].coded[b] < 128) throw "unsupported_dts_lbr_replacement_target"sv;
                if (channels == 2 && b >= p.min_mono && data[1 - c].coded[b] < 128 &&
                    (c != 0 || std::ranges::find(slots, b) == slots.end()))
                    throw "unsupported_dts_lbr_stereo_replacement"sv;
            }
        }
    }

    void reconstruct(unsigned c, unsigned b, Substitution& noise) {
        auto out = band(c, b);
        const auto& ch = data[c];
        if (ch.coded[b] < 128) {
            if (b < 2) return;
            noise.fill(b, out.subspan(ch.coded[b]));
        }
        for (unsigned i = 0; i < 64; ++i) {
            const auto gain = amplitude(ch.grid.scale(b, i));
            out[2 * i] *= gain;
            out[2 * i + 1] *= gain;
        }
    }

    bool shared(unsigned b) const {
        return channels == 2 && b >= p.min_mono && data[1].coded[b] != 128;
    }

    void stereo(unsigned b) {
        auto l = band(0, b), r = band(1, b);
        for (unsigned i = 0; i < 128; ++i) {
            const auto flag = 1u << (i / 16);
            if (b < p.min_mono) {
                if (ms[b] & flag) {
                    const auto sum = (l[i] + r[i]) * 0.5f;
                    r[i] = (l[i] - r[i]) * 0.5f;
                    l[i] = sum;
                }
            } else if (data[1].coded[b] == 128) {
                if (lr[b] & flag) {
                    std::swap(l[i], r[i]);
                    if (ms[b] & flag) r[i] = -r[i];
                }
            } else {
                r[i] = spatial && (ms[b] & flag) ? -l[i] : l[i];
            }
        }
    }

    // The preceding frame's last selector applies to samples 0..15.
    void predict(unsigned c, unsigned b, Coefficients& taps, Coefficients& delay) {
        const auto& filters = data[c].filters[b];
        auto out = band(c, b);
        for (unsigned i = 0; i < out.size(); ++i) {
            if (i == 16 || i == 80) taps = filters[i / 64];
            double value = out[i];
            for (unsigned j = 0; j < 8; ++j) value -= taps[j] * delay[j];
            std::move_backward(delay.begin(), delay.end() - 1, delay.end());
            delay.front() = value;
            out[i] = static_cast<float>(value);
        }
    }

    void apply_balance(unsigned c, unsigned b, float previous) {
        auto out = band(c, b);
        const auto& knots = data[c].balance[(b - 2) / 4];
        for (unsigned q = 0; q < knots.size(); ++q) {
            for (unsigned i = 0; i < 32; ++i)
                out[32 * q + i] *= std::lerp(previous, knots[q], static_cast<float>(i) / 32);
            previous = knots[q];
        }
    }
};

} // namespace

void Residual::decode(const Chunks& chunks, unsigned channels, unsigned rate, unsigned bitrate,
                      std::span<float> output, LbrClock clock, Mix mix) {
    if (!clock.frames) clock = lbr_clock(rate);
    const auto frames = clock.coded_frames;
    const Profile profile(clock, channels, rate, bitrate);
    const StereoDownmix downmix(chunks[11], channels, profile.bands);
    const auto retained = mix == Mix::embedded_stereo ? 2u : channels;
    Substitution noise{noise_, {}};
    history_.resize(retained);
    for (unsigned ch = 0; ch < retained; ch += 2) {
        const auto count = std::min(2u, retained - ch);
        const auto id = ch / 2;
        const auto g = chunks[48 + id], high = chunks[64 + id];
        const auto t1 = chunks[80 + id], t2 = chunks[96 + id];
        Pair pair{profile, count, output.subspan(ch * frames, count * frames), downmix, ch};
        if (!g.empty()) pair.grid1(Bits(g), ch == 0 ? channels - count : 0, mix);
        if (!high.empty()) pair.high(Bits(high), rate);
        if ((!t1.empty() && (g.empty() || high.empty())) || (!t2.empty() && t1.empty()))
            throw "unsupported_dts_lbr_residual_layers"sv;
        if (!t1.empty()) pair.times1(Bits(t1));
        if (!t2.empty()) pair.times2(Bits(t2));

        if (mix == Mix::original && !chunks[11].empty()) {
            if (!ch) {
                pair.distribute(output, channels);
                // All ECS references have been copied. Reuse the hidden
                // mix plane for this frame's unscaled substitution values.
                noise.shared = output.first(frames);
                continue;
            }
            pair.check_replacements();
        }

        if (!g.empty() || !high.empty()) {
            for (unsigned b = 0; b < profile.bands; ++b) {
                if (b >= 2 && g.empty()) continue;
                pair.reconstruct(0, b, noise);
                if (count == 2) {
                    if (!pair.shared(b)) pair.reconstruct(1, b, noise);
                    pair.stereo(b);
                }
            }
        }

        for (unsigned c = 0; c < count; ++c) {
            auto& state = history_[ch + c];
            for (unsigned b = 0; b < profile.bands; ++b) {
                const bool image = pair.spatial && pair.shared(b);
                const bool coded = pair.data[c].coded[b] == 128;
                if (b < state.lpc.size()) {
                    // A missing layer or shared secondary only advances
                    // its selectors. It has no prediction error of its own.
                    auto& [taps, delay] = state.lpc[b];
                    if (coded) pair.predict(c, b, taps, delay);
                    else taps = pair.data[c].filters[b].back();
                }

                // Balance follows prediction. Retain the final samples for
                // a return to independent coding on the next frame.
                if (image) pair.apply_balance(c, b, state.balance[(b - 2) / 4]);
                if (b >= state.lpc.size()) continue;
                const auto out = pair.band(c, b);
                for (float sample : out)
                    if (!std::isfinite(sample)) throw "invalid_dts_lbr_prediction"sv;
                if (!coded || image) {
                    auto& delay = state.lpc[b].delay;
                    std::ranges::reverse_copy(out.last(delay.size()), delay.begin());
                }
            }
            for (unsigned i = 0; i < profile.bands / 4; ++i)
                state.balance[i] = pair.spatial ? pair.data[c].balance[i].back() : 1.0f;
        }
    }
}

} // namespace ooa::dts::lbr
