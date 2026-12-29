// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace dts_fixture {

using Bytes = std::vector<std::uint8_t>;

struct Bits {
    Bytes data;
    unsigned count{};

    void put(unsigned width, unsigned value) {
        while (width) {
            if (count % 8 == 0) data.push_back(0);
            data.back() |= ((value >> --width) & 1) << (7 - count++ % 8);
        }
    }

    void crc(unsigned skip = 0) {
        unsigned sum = 0xffff;
        for (unsigned i = skip; i < data.size(); ++i) {
            sum ^= unsigned{data[i]} << 8;
            for (int j = 0; j < 8; ++j)
                sum = (sum << 1) ^ ((sum & 0x8000) ? 0x1021U : 0U);
        }
        data.push_back(static_cast<std::uint8_t>(sum >> 8));
        data.push_back(static_cast<std::uint8_t>(sum));
    }
};

struct CoreWindow {
    unsigned blocks{16}, padding{};
};

// TS 102 114 §5. One group per subframe, one active subband per
// primary channel. Signed 8-bit samples, no predictors or Huffman coding.
inline Bytes core_layout(unsigned mode, unsigned channels, bool subwoofer, unsigned size, unsigned amplitude,
                         unsigned frequency_code = 13, CoreWindow window = {}, std::span<const int> levels = {}) {
    const unsigned groups = (window.blocks + 7) / 8;
    Bits b;
    b.put(32, 0x7ffe8001);
    b.put(7, window.padding ? (window.padding - 1) << 1 : 0x7e);
    b.put(7, window.blocks - 1); b.put(14, size - 1);
    b.put(6, mode); b.put(4, frequency_code); b.put(5, 29);
    b.put(10, 0); b.put(2, subwoofer ? 2 : 0); b.put(2, 0);
    b.put(4, 7); b.put(11, 0);
    b.put(4, groups - 1); b.put(3, channels - 1);
    b.put(5 * channels, 0);
    for (unsigned c = 0; c < channels; ++c) b.put(5, 1);
    b.put(5 * channels, 0);
    for (unsigned c = 0; c < 2 * channels; ++c) b.put(3, 6);
    for (unsigned c = 0; c < channels; ++c) b.put(24, 0xffffff);
    for (unsigned block = 0; block < groups; ++block) {
        b.put(2, 0); b.put(3, block + 1 == groups ? window.blocks % 8 : 0);
        b.put(2 * channels, 0);
        for (unsigned c = 0; c < channels; ++c) b.put(10, 11 << 5);
        for (unsigned c = 0; c < channels; ++c) b.put(7, 110);
        if (subwoofer) {
            b.put(32, 0x002800d8);
            b.put(8, 90);
        }
        for (unsigned c = 0; c < channels; ++c)
            for (unsigned i = 0; i < 8; ++i) {
                const unsigned value = levels.empty() ? amplitude * (c + 1) : static_cast<unsigned>(levels[c]);
                b.put(8, i % 2 ? 256 - value : value);
            }
        b.put(16, 0xffff);
    }
    b.data.resize(size);
    return b.data;
}

inline Bytes core(unsigned size = 192, bool surround = false, unsigned amplitude = 16,
                  unsigned frequency_code = 13, bool with_lfe = true, CoreWindow window = {}) {
    return core_layout(surround ? 9 : 2, surround ? 5 : 2, surround && with_lfe, size, amplitude,
                       frequency_code, window);
}

inline Bytes dual_mono(unsigned amplitude, CoreWindow window = {}) {
    return core_layout(1, 2, false, 192, amplitude, 13, window);
}

// Retag a single big-endian Core AU with the 36-byte, single-asset
// ExSS header used by the X96, XBR and XXCH fixtures, if present.
inline Bytes clock_44100(Bytes unit) {
    unit.at(8) = (unit[8] & 0xc3u) | (8u << 2); // Table 5-5, SFREQ
    const auto size = 1u + ((unit[5] & 3u) << 12) + (unsigned{unit[6]} << 4) + (unit[7] >> 4);
    const auto start = (size + 3u) & ~3u;
    if (start >= unit.size() || !(unit.at(start + 8) & 0x10)) return unit;

    Bits h;
    h.data.assign(unit.begin() + start, unit.begin() + start + 34);
    h.data[8] = (h.data[8] & 0xf3u) | (1u << 2); // Table 7-3, 44100 reference ticks/s
    // Table 7-9. nuMaxSampleRate straddles bytes 15 and 16.
    // The low bit selects double rate in both pairs of codes (12/13 and 6/7).
    h.data[15] = (h.data[15] & 0xfcu) | 1u;
    h.data[16] |= 0x80;
    h.crc(5);
    std::copy(h.data.begin(), h.data.end(), unit.begin() + start);
    return unit;
}

inline int sample(unsigned coded_channel, unsigned i) {
    const int value = static_cast<int>((coded_channel + 1) * 1301 + i);
    return i % 2 ? -value : value;
}

// TS 102 114 §8. Each set uses linear-coded segments. A mask of
// zero selects the separate, four-channel height set with implicit order.
struct Set {
    unsigned channels, first_channel, mask;
    bool residual{};
    unsigned precision{}; // Per-set override for mixed-resolution speaker feeds.
    std::span<const unsigned> matrix{};
    bool embedded{true};
    unsigned storage{};
    bool primary{}; // The first set is primary by default.
    bool parallel{};
    unsigned replacement{};
    bool active{};
    unsigned downmix_type{1}; // Table 8-8, Lo/Ro.
};

struct HeightCoding {
    unsigned precision{}; // Zero inherits the bed's precision.
    unsigned low_bits{};
};

template <class Signal = decltype(&sample)>
inline void append_sets(Bytes& frame, std::initializer_list<Set> sets, unsigned storage,
                        bool scalable = false, HeightCoding coding = {}, Signal signal = sample,
                        unsigned rate_code = 12, unsigned segment_samples = 256, unsigned mask_bits = 11,
                        unsigned segments = 2) {
    const auto width = [storage](const Set& s) { return s.storage ? s.storage : storage; };
    const auto precision = [&](const Set& s) {
        return s.precision ? s.precision : coding.precision ? coding.precision : width(s);
    };
    const auto append = [&](const Bits& b) { frame.insert(frame.end(), b.data.begin(), b.data.end()); };
    for (const auto& s : sets) {
        Bits h;
        const auto extra = s.matrix.empty() ? 0u : (9 * static_cast<unsigned>(s.matrix.size()) + 4 + 7) / 8;
        // External matrix inputs carry one residual bit and six
        // predictor bits per channel, plus the optional activity flag.
        const auto external = 2 + (34 + 7 * s.channels + (s.replacement != 0) + 7) / 8;
        const unsigned bytes = (!s.mask ? std::max(10u, external) : s.channels > 2 ? 16 : 12)
                             + (scalable ? 2 + s.channels : 0) + extra
                             + (mask_bits > 11 ? (mask_bits - 11 + 7) / 8 : 0);
        h.put(10, bytes - 1); h.put(4, s.channels - 1);
        h.put(s.channels, (1U << s.channels) - 1 - s.residual);
        h.put(5, precision(s) - 1); h.put(5, width(s) - 1); h.put(4, rate_code);
        h.put(2, 0); h.put(2, s.replacement);
        if (s.replacement) h.put(1, s.active);
        if (s.mask) {
            const bool primary = !s.first_channel || s.primary;
            h.put(1, primary);
            h.put(1, !s.matrix.empty());
            if (!s.matrix.empty()) {
                h.put(1, s.embedded);
                if (primary) h.put(3, s.downmix_type);
            }
            h.put(1, !s.parallel);
            for (auto coef : s.matrix) h.put(9, coef);
            h.put(1, 1);
            h.put(mask_bits, s.mask);
        } else {
            h.put(1, 0);
        }
        h.put(1, 0);
        for (unsigned c = 0; c < s.channels; ++c) h.put(6, 0);
        if (scalable) {
            h.put(16, s.channels * segment_samples * coding.low_bits / 8);
            for (unsigned c = 0; c < s.channels; ++c) h.put(4, coding.low_bits);
            h.put(4 * s.channels, 0); // No bit-width reduction.
        }
        h.data.resize(bytes - 2);
        h.crc();
        append(h);
    }
    Bits navi;
    for (unsigned block = 0; block < segments; ++block)
        for (const auto& s : sets)
            navi.put(16, (block ? 0 : 1) + s.channels * segment_samples * precision(s) / 8);
    navi.crc();
    append(navi);
    for (unsigned block = 0; block < segments; ++block) {
        for (const auto& s : sets) {
            const unsigned allocation = width(s) > 16 || sets.size() > 1 ? 5 : 4;
            const auto high_bits = precision(s) - coding.low_bits;
            Bits segment, low;
            if (block) segment.put(1, 0);
            segment.put(2, 2); // Common parameters, linear coding.
            if (!block) segment.put(allocation, 0);
            segment.put(allocation, high_bits - 1);
            for (unsigned c = 0; c < s.channels; ++c)
                for (unsigned i = 0; i < segment_samples; ++i) {
                    const auto v = signal(s.first_channel + c, i + block * segment_samples);
                    const auto high = v >> coding.low_bits;
                    segment.put(high_bits, static_cast<unsigned>(high < 0 ? -2 * high - 1 : 2 * high));
                    low.put(coding.low_bits, static_cast<unsigned>(v));
                }
            append(segment);
            append(low);
        }
    }
}

enum class Heights { none, original, residual_bed };

// XLL identifies individual speakers, ExSS groups stereo pairs.
struct BedMasks { unsigned speakers, groups; };

inline BedMasks bed_masks(unsigned channels) {
    switch (channels) {
    case 1: return {0x001, 0x001}; // C
    case 2: return {0x006, 0x002}; // L R
    case 6: return {0x03f, 0x00f}; // C L R Ls Rs LFE
    case 8: return {0x7a7, 0x84b}; // C L R LFE Lsr Rsr Lss Rss
    default: throw std::invalid_argument("unknown DTS fixture layout");
    }
}

inline Bytes xll_frame(const Bytes& body, unsigned set_count, bool scalable = false,
                       unsigned log2_segment_samples = 8, unsigned band_crc = 0, unsigned mask_bits = 11,
                       unsigned log2_segments = 1) {
    Bits common;
    common.put(32, 0x41a29547); common.put(4, 0);
    common.put(8, 13); common.put(5, 15); common.put(16, 13 + static_cast<unsigned>(body.size()));
    common.put(4, set_count - 1); common.put(4, log2_segments); common.put(4, log2_segment_samples);
    common.put(5, 15); common.put(2, band_crc); common.put(1, scalable); common.put(5, mask_bits - 1);
    if (scalable) common.put(4, 0); // Variable split point.
    common.crc(4);
    common.data.insert(common.data.end(), body.begin(), body.end());
    return common.data;
}

inline void append_heights(Bytes& body, unsigned bits, HeightCoding coding) {
    while ((14 + body.size()) % 4) body.push_back(0);
    // Fixed DTS:X standard binding. The 19-byte envelope has its own CRC.
    Bits envelope;
    envelope.data = {0x02, 0x00, 0x08, 0x50, 0x28, 0x4b, 0xfa, 0x71, 0x0d, 0x62,
                     0x02, 0xfa, 0x02, 0xdc, 0x13, 0x71, 0x0d, 0xc8, 0x37};
    envelope.crc();
    body.insert(body.end(), envelope.data.begin(), envelope.data.end());
    body.push_back(2);
    append_sets(body, {{4, 8, 0}}, bits, coding.low_bits != 0, coding);
    body.insert(body.end(), {0, 0});
    while ((14 + body.size()) % 4) body.push_back(0);
}

inline Bytes xll(unsigned channels, unsigned bits, Heights heights, HeightCoding coding = {}) {
    Bytes body;
    const bool scalable = heights != Heights::none && coding.low_bits != 0;
    if (heights == Heights::none) {
        append_sets(body, {{channels, 0, bed_masks(channels).speakers}}, bits);
    } else {
        // Two bed sets: C L R LFE Lss Rss, then Lsr Rsr.
        append_sets(body, {{6, 0, 0x627, heights == Heights::residual_bed}, {2, 6, 0x180}},
                    bits, scalable);
        append_heights(body, bits, coding);
    }
    return xll_frame(body, heights == Heights::none ? 1 : 2, scalable);
}

// TS 102 114 §7. One presentation with a single XLL asset in ExSS 0.
inline Bytes wrap_xll(const Bytes& payload, unsigned channels, unsigned bits, bool with_core = false,
                      bool sync = true, unsigned duration = 512, bool static_fields = true,
                      std::optional<unsigned> speaker_groups = 0, unsigned rate_code = 12, unsigned reference_clock = 2) {
    const auto size = static_cast<unsigned>(payload.size());
    Bits h;
    h.put(32, 0x64582025); h.put(11, 0); h.put(8, 35); h.put(16, size + 35);
    h.put(1, static_fields);
    if (static_fields) {
        h.put(2, reference_clock); h.put(3, duration / 512 - 1); h.put(7, 0);
        h.put(1, 1); h.put(8, 1); h.put(1, 0);
    }
    h.put(16, size - 1);
    const auto end = h.count + 16 * 8;
    h.put(9, 15); h.put(3, 0);
    if (static_fields) {
        h.put(3, 0); h.put(5, bits - 1); h.put(4, rate_code); h.put(8, channels - 1);
        h.put(1, 1);
        if (channels > 2) h.put(1, 0);
        if (channels > 6) h.put(1, 0);
        // nullopt omits the group field. Zero selects the fixture preset.
        h.put(1, speaker_groups.has_value());
        if (speaker_groups) {
            const unsigned groups = *speaker_groups ? *speaker_groups : bed_masks(channels).groups;
            const unsigned width = groups > 0xfff ? 16 : 12;
            h.put(2, width / 4 - 1); h.put(width, groups);
        }
        h.put(3, 0);
    }
    h.put(2, 0); h.put(2, with_core ? 0 : 1);
    if (with_core) h.put(12, 0x201);
    h.put(16, size - 1); h.put(1, sync);
    if (sync) h.put(26, 0);
    while (h.count < end) h.put(1, 0);
    h.put(1, with_core); // Backwards-compatible core, asset 0.
    h.data.resize(34);
    h.crc(5);
    h.data.insert(h.data.end(), payload.begin(), payload.end());
    return h.data;
}

inline Bytes exss(unsigned channels = 2, unsigned bits = 16, bool with_core = false,
                  bool sync = true, unsigned duration = 512, bool static_fields = true,
                  Heights heights = Heights::none, HeightCoding coding = {}) {
    const auto payload = sync ? xll(channels, bits, heights, coding) : Bytes(16, 0x55);
    return wrap_xll(payload, channels, bits, with_core, sync, duration, static_fields);
}

} // namespace dts_fixture
