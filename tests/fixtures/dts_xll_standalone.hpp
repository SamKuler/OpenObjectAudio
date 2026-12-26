// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_xll_buffer.hpp"
#include "dts_uhd_bands.hpp"

namespace dts_fixture::standalone {

// Table 8-4. Leave the channels unassigned for an external matrix.
// A 16-bit pair uses four-bit ABIT. Adding a 24-bit mono set widens ABIT
// for both sets. Each band carries two segments and its own CRCs.
inline Bytes matrix_bands(unsigned rate_code, std::initializer_list<Set> sets) {
    using namespace dts_uhd_fixture::bands;
    std::vector<Channel> channels;
    const auto width = [](const Set& set) { return set.storage ? set.storage : 24u; };
    const unsigned allocation = sets.size() == 1 && width(*sets.begin()) == 16 ? 4 : 5;
    Bytes body, payload;
    Bits navi;
    for (const auto& set : sets) {
        const auto count = set.channels, bits = width(set);
        for (unsigned ch = 0; ch < count; ++ch)
            channels.push_back(analyse(2048, [&](unsigned i) { return sample(set.first_channel + ch, i); }));
        Bits h;
        const unsigned size = set.replacement ? 12 : 10;
        h.put(10, size - 1); h.put(4, count - 1); h.put(count, (1u << count) - 1);
        h.put(5, bits - 1); h.put(5, bits - 1); h.put(4, rate_code);
        h.put(2, 0); h.put(2, set.replacement);
        if (set.replacement) h.put(1, set.active);
        h.put(1, 0); h.put(1, 0); // No mapping coefficients, two bands.
        h.put(1 + 6 * count, 0); h.put(3 + 6 * count, 0);
        h.data.resize(size - 2);
        h.crc();
        body.insert(body.end(), h.data.begin(), h.data.end());
    }
    for (unsigned band : {0u, 1u}) {
        for (unsigned start : {0u, 512u}) {
            auto remaining = std::span(channels);
            for (const auto& set : sets) {
                const auto bits = width(set);
                const auto group = remaining.first(set.channels);
                remaining = remaining.subspan(set.channels);
                Bits part;
                if (start) part.put(1, 1); // Reuse linear coding.
                else {
                    part.put(2, 2); part.put(allocation, 0); part.put(allocation, bits - 1);
                }
                for (const auto& ch : group)
                    for (auto v : std::span(ch.codes[band]).subspan(start, 512)) part.put(bits, v);
                if (band && !start) {
                    part.put(5, 31);
                    for (const auto& ch : group)
                        for (auto x : ch.history) part.put(32, static_cast<unsigned>(x));
                }
                part.crc();
                navi.put(16, static_cast<unsigned>(part.data.size() - 1));
                payload.insert(payload.end(), part.data.begin(), part.data.end());
            }
        }
    }
    navi.crc();
    body.insert(body.end(), navi.data.begin(), navi.data.end());
    body.insert(body.end(), payload.begin(), payload.end());
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, static_cast<unsigned>(sets.size()), false, 9, 3);
}

// §8.6.2.3. Both parallel matrices address L/R. The first folds in
// 24-bit C, the second folds in the 16-bit surrounds. With two -3 dB
// scales their effective Q15 gains are 32767 and ±65536 respectively.
inline Bytes parallel(unsigned au) {
    constexpr unsigned centre[]{473, 473, 473, 473};
    constexpr unsigned surround[]{473, 497, 0, 0, 473, 0, 241, 0};
    Bytes body;
    append_sets(body, {{2, 0, 6},
                       {.channels = 1, .first_channel = 2, .mask = 1, .matrix = centre, .parallel = true},
                       {.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround,
                        .storage = 16, .parallel = true}},
                24, false, {}, [au](unsigned channel, unsigned i) {
                    const unsigned t = i + 1000 * au;
                    if (channel >= 3) return sample(channel, t);
                    const int c = 16 * sample(0, t);
                    if (channel == 2) return c;
                    const int fold = (32767 * c + 16384) >> 15;
                    return sample(channel + 1, t) + fold + (channel ? -512 : 512) * sample(channel + 3, t);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    return wrap_xll(xll_frame(body, 3), 6, 24);
}

// Two stereo versions share the same speaker positions. Each XLL
// frame independently selects its version, including on a cold seek.
inline Bytes alternates() {
    Bytes stream;
    for (bool second : {false, true, true, false}) {
        Bytes body;
        append_sets(body, {{.channels=2, .first_channel=0, .mask=6, .replacement=1, .active=!second},
                           {.channels=2, .first_channel=2, .mask=6, .primary=true, .replacement=1, .active=second}},
                    24);
        const auto au = wrap_xll(xll_frame(body, 2), 2, 24);
        stream.insert(stream.end(), au.begin(), au.end());
    }
    return stream;
}

// §8.6.2.1 with the parallel matrices of §8.6.2.3. Two versions of C
// replace each other ahead of a 16-bit surround set. The versions differ
// in signal, scale and coefficients. Following the documented magnitude
// chain from C.9, version A folds C into L and R at 32767 and the
// surround pair at +/-65536. Version B folds C into L only, at -32768.
// Its unity scale leaves the surround pair at +/-46341.
namespace alternate {
struct Gains {
    int centre_left, centre_right, surround;
};
inline constexpr Gains first{32767, 32767, 65536}, second{-32768, 0, 46341};

inline int centre(bool version, unsigned t) { return 16 * sample(version ? 6 : 2, t); }

// One rounding per contribution, half steps toward +infinity.
inline int fold(int gain, int source, unsigned shift) {
    return static_cast<int>((std::int64_t{gain} * source + (std::int64_t{1} << (shift - 1))) >> shift);
}

// Coded channels 0..5 are L R C Ls Rs LFE. Version B codes C as channel 6.
inline int original(unsigned channel, bool version, unsigned t) {
    return channel == 2 ? centre(version, t) : sample(channel, t);
}

inline Bytes frame(bool version, unsigned au, bool residual = false) {
    static constexpr unsigned centre_a[]{473, 473, 473, 473};
    static constexpr unsigned centre_b[]{497, 241, 497, 0};
    static constexpr unsigned surround[]{473, 497, 0, 0, 473, 0, 241, 0};
    const auto& g = version ? second : first;
    Bytes body;
    append_sets(body, {{.channels = 2, .first_channel = 0, .mask = 6, .residual = residual},
                       {.channels = 1, .first_channel = 2, .mask = 1, .matrix = centre_a,
                        .parallel = true, .replacement = 1, .active = !version},
                       {.channels = 1, .first_channel = 6, .mask = 1, .matrix = centre_b,
                        .parallel = true, .replacement = 1, .active = version},
                       {.channels = 3, .first_channel = 3, .mask = 0x38, .matrix = surround,
                        .storage = 16, .parallel = true}},
                24, false, {}, [&](unsigned channel, unsigned i) {
                    const unsigned t = i + 1000 * au;
                    if (channel == 2 || channel == 6) return centre(channel == 6, t);
                    if (channel >= 3) return sample(channel, t);
                    const int c = centre(version, t);
                    return sample(channel, t) + fold(channel ? g.centre_right : g.centre_left, c, 15) +
                           fold(channel ? -g.surround : g.surround, sample(channel + 3, t), 7);
                });
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, 4);
}

// The first frame waits one AU. Then B, B, A, one per AU.
inline std::vector<Bytes> stream() {
    const auto first = frame(false, 1);
    const pbr::View data(first);
    return {
        pbr::packet({}, data.first(8), {.channels = 6, .delay = 1}),
        pbr::packet({}, data.subspan(8), {.static_fields = false, .sync = false}),
        pbr::packet({}, frame(true, 2), {.static_fields = false}),
        pbr::packet({}, frame(true, 3), {.static_fields = false}),
        pbr::packet({}, frame(false, 4), {.static_fields = false})
    };
}
} // namespace alternate

// Assign a different signed ramp to each channel and presentation time.
// Index each waveform by the AU where it is due, even if sent earlier.
inline Bytes waveform(unsigned channels, unsigned au, bool residual = false, bool high = false) {
    Bytes body;
    append_sets(body, {{channels, 0, bed_masks(channels).speakers, residual}}, 24, false, {},
        [au](unsigned channel, unsigned i) {
            const auto value = static_cast<int>((channel + 1) * 1301 + au * 10000 + i);
            return i % 2 ? -value : value;
        }, high ? 13 : 12, high ? 512 : 256);
    while ((14 + body.size()) % 4) body.push_back(0);
    return xll_frame(body, 1, false, high ? 9 : 8);
}

inline std::vector<Bytes> delayed() {
    const auto first = waveform(6, 1);
    const pbr::View data(first);
    return {
        pbr::packet({}, data.first(8), {.channels=6, .delay=1}),
        pbr::packet({}, data.subspan(8), {.static_fields=false, .sync=false}),
        pbr::packet({}, waveform(6, 2), {.static_fields=false})
    };
}

inline std::vector<Bytes> switched() {
    // The first switch has a complete XLL frame. The second splits a
    // common header and takes two more AUs before XLL can resume.
    const auto first = waveform(8, 6);
    const pbr::View data(first);
    return {
        pbr::packet({}, waveform(8, 0)),
        pbr::packet({}, waveform(8, 1), {.id=1}),
        pbr::packet({}, waveform(8, 2), {.static_fields=false, .id=1}),
        pbr::packet({}, waveform(8, 3), {.static_fields=false, .id=1}),
        pbr::packet({}, data.first(4), {.delay=2, .id=2}),
        pbr::packet({}, data.subspan(4, 8), {.static_fields=false, .sync=false, .id=2}),
        pbr::packet({}, data.subspan(12), {.static_fields=false, .sync=false, .id=2}),
        pbr::packet({}, waveform(8, 7), {.static_fields=false, .id=2})
    };
}

} // namespace dts_fixture::standalone
