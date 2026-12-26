// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/xll.hpp"
#include "../src/dts/xll_bed.hpp"
#include "fixtures/dts_xll_buffer.hpp"

#include <stdexcept>
#include <vector>

namespace {
using namespace ooa;
using dts_fixture::Bits;
using dts_fixture::Bytes;
namespace xll = ooa::dts::xll;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

constexpr unsigned segment_samples = 512;

struct Example {
    unsigned crc{};
    bool split_upper{true};
    unsigned history_bits{32};
    unsigned rate_code{14};
    bool scalable{true};
};

int history(unsigned ch, unsigned index) {
    return (ch ? -1 : 1) * (1234 + 17 * static_cast<int>(index));
}

// TS 102 114 Table 8-4. Band 0 is direct stereo. In the upper band,
// code the right channel first, then left minus right at unity pair gain.
Bytes encode(Example cfg) {
    Bits header;
    header.put(10, 23); header.put(4, 1); header.put(2, 3);
    header.put(5, 15); header.put(5, 15); header.put(4, cfg.rate_code); header.put(4, 0);
    header.put(4, 0b1011); header.put(11, 6); // Primary, hierarchical L/R mask.
    header.put(1, 0); // Two bands.
    header.put(1, 0); header.put(12, 0); // Direct order, no predictors.
    if (cfg.scalable) {
        header.put(16, 192); header.put(8, 0x12); header.put(8, 0); // LSB widths 1 and 2.
    }
    header.put(3, 0b110); header.put(1, 1); header.put(7, 16);
    header.put(8, 0); header.put(2, 1); header.put(2, 0); // First differences on R.
    header.put(1, cfg.split_upper);
    if (cfg.split_upper) {
        header.put(16, 256); header.put(8, 0x31); // LSB widths 3 and 1.
    }
    header.put(1, 1); header.put(8, 2); // Discard two bits from R.
    header.data.resize(22);
    header.crc();

    Bits navi;
    Bytes data;
    for (bool upper : {false, true}) {
        const unsigned width = upper ? 13 : 12;
        for (unsigned block = 0; block < 2; ++block) {
            Bits high, low;
            if (block) high.put(1, 1); // Reuse parameters from this band.
            else {
                high.put(2, 2); high.put(5, 0); high.put(5, width - 1);
            }
            for (unsigned ch = 0; ch < 2; ++ch) {
                for (unsigned j = 0; j < segment_samples; ++j) {
                    const unsigned i = block * segment_samples + j;
                    const int t = static_cast<int>(i);
                    const int value = upper ? (ch ? -2 * (t + 1) : 1)
                                            : (ch ? 7 - t : t - 8);
                    high.put(width, static_cast<unsigned>(value < 0 ? -2 * value - 1 : 2 * value));
                    if (!upper && cfg.scalable) low.put(ch + 1, i);
                    if (upper && cfg.split_upper) low.put(ch ? 1 : 3, i);
                }
            }
            if (upper && !block) {
                high.put(5, cfg.history_bits - 1);
                for (unsigned ch = 0; ch < 2; ++ch)
                    for (unsigned i = 0; i < 7; ++i)
                        high.put(32, static_cast<unsigned>(history(ch, i)));
            }
            if (!upper && cfg.crc) high.crc();
            if (!upper && cfg.scalable && cfg.crc >= 2) low.crc();
            high.data.insert(high.data.end(), low.data.begin(), low.data.end());
            if (upper && cfg.crc == 3) high.crc();
            navi.put(16, static_cast<unsigned>(high.data.size() - 1));
            data.insert(data.end(), high.data.begin(), high.data.end());
        }
    }
    navi.crc();
    header.data.insert(header.data.end(), navi.data.begin(), navi.data.end());
    header.data.insert(header.data.end(), data.begin(), data.end());
    return header.data;
}

void decode(const Bytes& bytes, Example cfg) {
    DtsXllFrame frame;
    frame.channel_sets = 1;
    frame.segments = 2;
    frame.samples_per_segment = segment_samples;
    frame.segment_size_bits = 16;
    frame.band_crc = cfg.crc;
    frame.scalable_lsb = cfg.scalable;
    frame.mask_bits = 11;
    xll::Bytes data = bytes;
    auto set = xll::read_set(data, frame, dts_hd_sample_rates[cfg.rate_code], xll::Carrier::bed);
    CHECK(set.bands == 2 && set.channels == 2);
    std::int32_t samples[4][2 * segment_samples]{};
    for (unsigned ch = 0; ch < set.channels; ++ch) {
        set.pcm[ch] = samples[ch];
        set.upper.pcm[ch] = samples[ch + 2];
    }
    CHECK(xll::decode_segments(data, frame, {&set, 1}, xll::Carrier::bed).empty());
    for (unsigned ch = 0; ch < set.channels; ++ch)
        for (unsigned i = 0; i < 7; ++i)
            CHECK(set.history[ch][i] == history(ch, i));
    for (int i = 0; i < 1024; ++i) {
        CHECK(samples[0][i] == (cfg.scalable ? 2 * (i - 8) + i % 2 : i - 8));
        CHECK(samples[1][i] == (cfg.scalable ? 4 * (7 - i) + i % 4 : 7 - i));
        CHECK(samples[2][i] == (cfg.split_upper ? -8 * (i + 1) + i % 8 : -(i + 1)));
        CHECK(samples[3][i] == 4 * (i + 1) + (cfg.split_upper ? 4 * (i % 2) : 0));
    }
}

void reject(const Bytes& bytes, Example cfg, std::string_view reason) {
    try {
        decode(bytes, cfg);
    } catch (std::string_view error) {
        CHECK(error == reason);
        return;
    }
    throw std::runtime_error("invalid XLL extension band accepted");
}

void stereo_192k() {
    auto body = encode({3});
    while ((14 + body.size()) % 4) body.push_back(0);
    const auto frame = dts_fixture::xll_frame(body, 1, true, 9, 3);
    auto au = dts_fixture::wrap_xll(frame, 2, 16, false, true, 512, true, 0, 14);
    dts::XllBedDecoder decoder;
    const auto out = decoder.decode(au);
    CHECK(out && out.sample_rate == 192000 && out.frames == 2048);
    CHECK(out.channels == 2 && out.speakers.size() == 2 && out.pcm.size() == 4096);
    namespace pbr = dts_fixture::pbr;
    dts::XllBedDecoder delayed;
    const auto lead = pbr::packet({}, pbr::View(frame).first(8),
                                  {.channels=2, .bits=16, .delay=1, .rate_code=14});
    const auto rest = pbr::packet({}, pbr::View(frame).subspan(8), {.static_fields=false, .sync=false});
    CHECK(delayed.preroll(lead).empty());
    CHECK(delayed.decode(rest).pcm == out.pcm);
    delayed.reset();
    const auto quiet = delayed.decode(lead);
    CHECK(quiet && delayed.muted() && delayed.missing_xll());
    CHECK(quiet.sample_rate == 192000 && quiet.frames == 2048 && quiet.speakers == out.speakers);
    CHECK(quiet.pcm == std::vector<float>(4096, 0));
    CHECK(delayed.decode(rest).pcm == out.pcm && !delayed.fade_in() && !delayed.missing_xll());
    CHECK(out.speakers[0] == SpeakerRole::front_left && out.speakers[1] == SpeakerRole::front_right);

    // FFmpeg 9.1 +bitexact, signed 16-bit PCM at the history tail,
    // the boundary between the two 512-sample segments, and the final pair.
    constexpr struct { unsigned i; std::int16_t left, right; } reference[]{
        {0, 1052, -1052}, {13, 121, -102}, {14, -41, 43}, {1023, 3038, -3013},
        {1024, -1051, -965}, {2046, -2074, -1988}, {2047, 6109, -6086}};
    for (const auto& [i, left, right] : reference) {
        CHECK(out.pcm[2 * i] * 32768 == left);
        CHECK(out.pcm[2 * i + 1] * 32768 == right);
    }

    au[au.size() - 8] ^= 1; // Within the second upper-band LSB payload.
    const auto damaged = decoder.decode(au);
    CHECK(!damaged && damaged.failure == DtsDecodeFailure::corrupt && damaged.pcm.empty());
    CHECK(damaged.error == "dts_xll_band_crc");
}

enum class Fold { none, low, both, loro };

// TS 102 114 Table 8-4. L/R and C share 24-bit storage. Encode each
// signal in its own units, with an optional unity C contribution to L.
Bytes mixed_192k(Fold fold, bool wide_centre) {
    Bytes body, payload;
    Bits navi;
    const auto precision = [=](bool centre) { return centre == wide_centre ? 20u : 16u; };
    for (bool centre : {false, true}) {
        const unsigned channels = centre ? 1 : 2;
        const bool embedded = centre && (fold == Fold::low || fold == Fold::both);
        const bool reduction = !centre && fold == Fold::loro;
        const unsigned size = reduction ? 26 : 18;
        Bits h;
        h.put(10, size - 1); h.put(4, channels - 1); h.put(channels, (1u << channels) - 1);
        h.put(5, precision(centre) - 1); h.put(5, 23); h.put(4, 14); h.put(4, 0);
        h.put(1, !centre || fold == Fold::loro); h.put(1, embedded || reduction);
        if (embedded || reduction) h.put(1, embedded);
        if (reduction) h.put(3, 1);
        h.put(1, 1); // Hierarchical.
        if (embedded)
            for (unsigned code : {497u, 497u, 497u, 0u}) h.put(9, code);
        if (reduction)
            for (unsigned code : {497u, 0u, 473u, 0u, 497u, 217u}) h.put(9, code);
        h.put(1, 1); h.put(11, centre ? 1 : 6);
        h.put(1, 0); // Two bands, direct order, no predictors.
        for (unsigned band = 0; band < 2; ++band) h.put(1 + 6 * channels, 0);
        if (embedded) h.put(1, fold == Fold::both);
        h.put(2, 0); // No split or width adjustment in the upper band.
        h.data.resize(size - 2);
        h.crc();
        body.insert(body.end(), h.data.begin(), h.data.end());
    }
    for (bool upper : {false, true}) {
        const bool mix = fold == Fold::both || (!upper && fold == Fold::low);
        for (unsigned block = 0; block < 2; ++block) {
            for (bool centre : {false, true}) {
                const unsigned width = precision(centre);
                const unsigned first = centre ? 2 : 0, end = centre ? 3 : 2;
                const auto value = [&](unsigned ch, unsigned i) {
                    int v = dts_fixture::sample(ch, i);
                    if (mix && ch == 0) v += dts_fixture::sample(2, i);
                    return v * (width == 20 ? 16 : 1);
                };
                Bits data;
                if (block) data.put(1, 1);
                else { data.put(2, 2); data.put(5, 0); data.put(5, width - 1); }
                for (unsigned ch = first; ch < end; ++ch)
                    for (unsigned i = 0; i < segment_samples; ++i) {
                        const int v = value(ch, block * segment_samples + i + (upper ? 31 : 0));
                        data.put(width, static_cast<unsigned>(v < 0 ? -2 * v - 1 : 2 * v));
                    }
                if (upper && !block) {
                    data.put(5, 31);
                    for (unsigned ch = first; ch < end; ++ch)
                        for (unsigned i = 0; i < 7; ++i) data.put(32, static_cast<unsigned>(value(ch, 77 + i)));
                }
                navi.put(16, static_cast<unsigned>(data.data.size() - 1));
                payload.insert(payload.end(), data.data.begin(), data.data.end());
            }
        }
    }
    navi.crc();
    body.insert(body.end(), navi.data.begin(), navi.data.end());
    body.insert(body.end(), payload.begin(), payload.end());
    while ((14 + body.size()) % 4) body.push_back(0);
    return dts_fixture::wrap_xll(dts_fixture::xll_frame(body, 2, false, 9), 3, 20, false, true, 512, true, 3, 14);
}

void mixed_precision() {
    for (bool wide_centre : {false, true}) {
        const auto direct = dts::XllBedDecoder{}.decode(mixed_192k(Fold::none, wide_centre));
        CHECK(direct && direct.sample_rate == 192000 && direct.frames == 2048 && direct.channels == 3);
        CHECK(direct.pcm.size() == 6144 && direct.pcm.front() != 0);
        for (auto fold : {Fold::low, Fold::both}) {
            const auto bed = dts::XllBedDecoder{}.decode(mixed_192k(fold, wide_centre));
            CHECK(bed && bed.speakers == direct.speakers && bed.pcm == direct.pcm);
        }
        // Apply C after both bands have been combined, including history.
        dts::XllBedDecoder reader({}, dts::XllBedDecoder::Output::loro);
        const auto mix = reader.decode(mixed_192k(Fold::loro, wide_centre));
        CHECK(mix && mix.channels == 2 && mix.frames == direct.frames && mix.sample_rate == direct.sample_rate);
        for (unsigned i = 0; i < mix.frames; ++i) {
            const auto c = static_cast<std::int64_t>(direct.pcm[3 * i + 2] * 0x1p19);
            CHECK(mix.pcm[2 * i] * 0x1p19 == direct.pcm[3 * i] * 0x1p19 + ((23170 * c + 16384) >> 15));
            CHECK(mix.pcm[2 * i + 1] * 0x1p19 == direct.pcm[3 * i + 1] * 0x1p19 + ((-23170 * c + 16384) >> 15));
        }
    }
}
} // namespace

int main() {
    stereo_192k();
    mixed_precision();
    for (unsigned crc = 0; crc <= 3; ++crc)
        for (bool split : {false, true})
            decode(encode({crc, split}), {crc, split});
    decode(encode({.rate_code = 8}), {.rate_code = 8});
    decode(encode({.rate_code = 4}), {.rate_code = 4});
    const Example reduced{.split_upper = false, .scalable = false};
    decode(encode(reduced), reduced);
    const Example bad_split{.scalable = false};
    reject(encode(bad_split), bad_split, "invalid_dts_xll_upper_split");
    const Example bad_history{.history_bits = 31};
    reject(encode(bad_history), bad_history, "invalid_dts_xll_history_width");
    auto bytes = encode({3});
    bytes.pop_back();
    reject(bytes, {3}, "invalid_dts_xll_segment_size");
}
