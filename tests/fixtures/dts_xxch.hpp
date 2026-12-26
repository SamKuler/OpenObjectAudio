// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dts_audio.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <utility>

namespace dts_fixture {

struct XxchMatrix {
    bool embedded{true};
    unsigned scale{55}, coefficient{119}, left{0x200}, right{0x400};
};

// Tables 6-21 to 6-25. Separate rear pulses and a single CRC-protected
// set. The first two side feeds come from the compatible Core.
inline Bytes xxch(XxchMatrix mix = {}, unsigned layout = 0x627) {
    Bits set;
    set.put(7, 20); set.put(3, 1); set.put(5, 6); // Lsr/Rsr
    set.put(1, 1); set.put(1, mix.embedded); set.put(6, mix.scale);
    set.put(11, mix.left); set.put(11, mix.right);
    set.put(7, mix.coefficient); set.put(7, mix.coefficient);
    set.put(10, 0); set.put(5, 1); set.put(5, 1); set.put(10, 0);
    for (unsigned i = 0; i < 4; ++i) set.put(3, 6);
    set.put(24, 0xffffff); set.put(24, 0xffffff);
    set.crc();
    Bits audio;
    for (unsigned sf = 0; sf < 2; ++sf) {
        audio.put(4, 0);
        for (unsigned c = 0; c < 2; ++c) audio.put(10, 11 << 5);
        audio.put(7, 110); audio.put(7, 110);
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned i = 0; i < 8; ++i) audio.put(8, i == c + sf ? (c ? 221 : 17) : 0);
        audio.put(16, 0xffff);
    }
    Bits frame;
    frame.put(32, 0x47004a03); frame.put(6, 10); frame.put(1, 1); frame.put(5, 10);
    frame.put(2, 0); frame.put(14, static_cast<unsigned>(set.data.size() + audio.data.size()) - 1);
    frame.put(11, layout); frame.crc(4);
    frame.data.insert(frame.data.end(), set.data.begin(), set.data.end());
    frame.data.insert(frame.data.end(), audio.data.begin(), audio.data.end());
    return frame.data;
}

namespace xxch_sets {
constexpr unsigned left = 0x80, right = 0x100;
struct Fold {
    unsigned scale{};
    unsigned targets{};
    std::array<unsigned, 3> codes{}; // Destinations in ascending mask order.
    bool embedded{true};
};

// Table 6-23. Each mono set codes the same pulses as its channel in
// the combined set, regardless of transmission order.
inline Bytes group(unsigned mask, Fold fold = {}, bool crc = true) {
    Bits h;
    h.put(7, 0); h.put(3, 0); h.put(5, mask >> 6);
    h.put(1, fold.scale != 0);
    if (fold.scale) {
        h.put(1, fold.embedded); h.put(6, fold.scale); h.put(11, fold.targets);
        const auto count = static_cast<unsigned>(std::popcount(fold.targets));
        for (unsigned i = 0; i < count; ++i) h.put(7, fold.codes.at(i));
    }
    h.put(5, 0); h.put(5, 1); h.put(5, 0);
    h.put(3, 6); h.put(3, 6); h.put(24, 0xffffff);
    // Make the set headers unequal, including reserved bits before the CRC.
    if (mask == right) h.put(8, 0xa0);
    h.data[0] |= static_cast<std::uint8_t>((h.data.size() + (crc ? 2 : 0) - 1) << 1);
    if (crc) h.crc();

    Bits audio;
    for (unsigned sf = 0; sf < 2; ++sf) {
        audio.put(2, 0); audio.put(10, 11 << 5); audio.put(7, 110);
        const bool r = mask == right;
        for (unsigned i = 0; i < 8; ++i) audio.put(8, i == sf + r ? (r ? 221 : 17) : 0);
        audio.put(16, 0xffff);
    }
    h.data.insert(h.data.end(), audio.data.begin(), audio.data.end());
    return h.data;
}

// Table 6-21. Vary the internal boundary independently of the total
// byte count to test that neither set borrows bytes from its neighbour.
inline Bytes extension(const Bytes& first, const Bytes& second = {}, bool crc = true,
                       bool lfe_present = true, int shift = 0, unsigned primary = 0x607) {
    Bits frame;
    frame.put(32, 0x47004a03); frame.put(6, second.empty() ? 10 : 12);
    frame.put(1, crc); frame.put(5, 10); frame.put(2, !second.empty());
    frame.put(14, static_cast<unsigned>(static_cast<int>(first.size()) - 1 + shift));
    if (!second.empty()) frame.put(14, static_cast<unsigned>(static_cast<int>(second.size()) - 1 - shift));
    frame.put(11, primary | (lfe_present ? 0x20 : 0)); frame.crc(4);
    frame.data.insert(frame.data.end(), first.begin(), first.end());
    frame.data.insert(frame.data.end(), second.begin(), second.end());
    return frame.data;
}

} // namespace xxch_sets

enum class RearCoding { joint, pair, split, reversed };

// In band 32, a base-five offset of +/-1 excites sample 0, +/-5 sample 1.
// The next subframe reverses polarity. A joint channel sends only the gain.
struct X96Band {
    int pulse{};
    unsigned join{};
};

inline Bytes xxch_x96(bool split, X96Band rss, X96Band first, X96Band second, bool prediction = false,
                      unsigned primary = 5, X96Band preceding = {}) {
    const X96Band inputs[]{{}, {}, {}, preceding, rss, first, second};
    const auto count = split ? 3u : 2u;
    Bits sets[3];
    unsigned offset = 5 - primary;
    for (unsigned s = 0; s < count; ++s) {
        auto& set = sets[s];
        const unsigned channels = !s ? primary : split ? 1 : 2;
        const auto group = std::span(inputs).subspan(offset, channels);
        offset += channels;
        const auto active = static_cast<unsigned>(std::ranges::count_if(group, &X96Band::pulse));
        set.put(7, 0); set.put(1, 0);
        for (auto ch : group) set.put(6, ch.pulse ? 32 : 31);
        for (auto ch : group) set.put(3, ch.join);
        for (unsigned i = 0; i < channels; ++i) set.put(3, 5);
        for (unsigned i = 0; i < channels; ++i) set.put(3, 7);
        for (unsigned i = 0; i < channels; ++i) set.put(12, 0xfff);
        set.data[0] = static_cast<std::uint8_t>((set.data.size() + 1) << 1);
        set.crc();
        Bits audio;
        for (unsigned sf = 0; sf < 2; ++sf) {
            // Each independent channel predicts band 32 from the end of
            // the preceding frame, with ADPCM coefficients from D.10.1.
            const bool predict = prediction && !sf;
            audio.put(active, predict ? (1u << active) - 1 : 0);
            if (predict) audio.put(12 * active, 0);
            for (unsigned c = 0; c < active; ++c) audio.put(3, 3);
            for (unsigned c = 0; c < active; ++c) audio.put(6, 46);
            for (auto ch : group) if (ch.join) audio.put(3, 5);
            for (auto ch : group) if (ch.join) audio.put(6, 0); // D.3 index 64, unity
            for (auto ch : group) {
                if (!ch.pulse) continue;
                audio.put(10, static_cast<unsigned>(312 + (sf ? -ch.pulse : ch.pulse)));
                audio.put(10, prediction && sf ? (ch.pulse < 0 ? 437 : 187) : 312);
            }
            audio.put(16, 0xffff);
        }
        set.data.insert(set.data.end(), audio.data.begin(), audio.data.end());
    }
    Bits header;
    header.put(32, 0x1d95f262); header.put(6, split ? 13 : 11); header.put(4, 8);
    header.put(1, 1); header.put(2, count - 1);
    for (unsigned s = 0; s < count; ++s) header.put(12, static_cast<unsigned>(sets[s].data.size()) - 1);
    header.put(3, primary - 1);
    if (split) header.put(6, 0);
    else header.put(3, 1);
    header.crc(4);
    for (unsigned s = 0; s < count; ++s)
        header.data.insert(header.data.end(), sets[s].data.begin(), sets[s].data.end());
    return header.data;
}

inline Bytes xxch_x96(RearCoding coding = RearCoding::joint) {
    if (coding == RearCoding::joint) return xxch_x96(false, {}, {1}, {.join = 2});
    const int first = coding == RearCoding::reversed ? -1 : 1;
    return xxch_x96(coding != RearCoding::pair, {}, {first}, {-first}, true);
}

// Tables 6-12..6-16. The first set corrects the leading Core channels. Rear
// sets cover Lsr/Rsr only when XXCH is in the Core substream. The first
// base-five digit of block 313 is +1, and that of 311 is -1.
inline Bytes xxch_xbr(bool in_core, bool correct_rears, RearCoding coding, unsigned primary = 5,
                      unsigned corrected = 1) {
    Bits sets[3];
    const bool split = coding == RearCoding::split || coding == RearCoding::reversed;
    const auto count = !in_core ? 1u : split ? 3u : 2u;
    for (unsigned s = 0; s < count; ++s) {
        auto& set = sets[s];
        const unsigned channels = !s ? primary : split ? 1 : 2;
        const unsigned active = !s ? corrected : correct_rears ? channels : 0;
        for (unsigned sf = 0; sf < 2; ++sf) {
            set.put(2 * channels, 0);
            for (unsigned c = 0; c < channels; ++c) set.put(2, c < active ? 2 : 0);
            for (unsigned c = 0; c < channels; ++c) set.put(3, 7);
            for (unsigned c = 0; c < active; ++c) set.put(7, 90);
            for (unsigned c = 0; c < active; ++c) {
                const unsigned side = s ? ((s - 1 + c) ^ (coding == RearCoding::reversed)) : 0;
                set.put(10, side == sf ? 313 : 311);
                set.put(10, 312);
            }
            set.put(16, 0xffff);
        }
    }
    Bits header;
    header.put(32, 0x655e315e); header.put(6, split ? 19 : 17); header.put(2, count - 1);
    for (unsigned s = 0; s < count; ++s) header.put(14, static_cast<unsigned>(sets[s].data.size()) - 1);
    header.put(1, 1); // Inherit transition modes.
    for (unsigned s = 0; s < count; ++s) {
        const unsigned channels = !s ? primary : split ? 1 : 2;
        header.put(3, channels - 1); header.put(2, 0); header.put(5 * channels, 0);
    }
    header.data.resize(split ? 18 : 16);
    header.crc(4);
    for (unsigned s = 0; s < count; ++s)
        header.data.insert(header.data.end(), sets[s].data.begin(), sets[s].data.end());
    return header.data;
}

enum class XxchLayer { none, xbr, x96 };

// Table 7-15. ExSS 0 carries a single asset. Bit 1 refers to XXCH
// inside Core, bit 6 to a separate component in the current substream.
inline Bytes xxch_components(bool in_core, Bytes rear, Bytes residual, Bytes high, bool with_lfe,
                             unsigned primary = 5, unsigned groups = 0x803) {
    while (residual.size() % 4) residual.push_back(0);
    while (!high.empty() && rear.size() % 4) rear.push_back(0);
    const auto size = static_cast<unsigned>(residual.size() + rear.size() + high.size());
    const unsigned mask = 1 | (in_core ? 2 : 0) | (residual.empty() ? 0 : 0x20) |
                          (rear.empty() ? 0 : 0x40) | (high.empty() ? 0 : 0x80);
    Bits h;
    h.put(32, 0x64582025); h.put(11, 0); h.put(8, 35); h.put(16, size + 35);
    h.put(1, 1); h.put(2, 2); h.put(10, 0); h.put(1, 1); h.put(8, 1); h.put(1, 0);
    h.put(16, size - 1);
    const auto end = h.count + 16 * 8;
    h.put(9, 15); h.put(6, 0); h.put(5, 23); h.put(4, high.empty() ? 12 : 13);
    const auto channels = primary + 2 + with_lfe;
    h.put(8, channels - 1); h.put(1, 1); h.put(1, 0);
    if (channels > 6) h.put(1, 0);
    h.put(1, 1); h.put(2, 2); h.put(12, groups | 0x40 | (with_lfe ? 8 : 0)); h.put(3, 0);
    h.put(4, 0); h.put(12, mask);
    if (!residual.empty()) h.put(14, static_cast<unsigned>(residual.size()) - 1);
    if (!rear.empty()) h.put(14, static_cast<unsigned>(rear.size()) - 1);
    if (!high.empty()) h.put(12, static_cast<unsigned>(high.size()) - 1);
    while (h.count < end) h.put(1, 0);
    h.put(1, 1); // Backwards-compatible Core.
    h.data.resize(34);
    h.crc(5);
    for (const auto* part : {&residual, &rear, &high})
        h.data.insert(h.data.end(), part->begin(), part->end());
    return h.data;
}

inline Bytes xxch_exss(bool in_core, Bytes rear, XxchLayer layer, bool correct_rears = true,
                       bool with_lfe = true, RearCoding coding = RearCoding::joint) {
    return xxch_components(in_core, std::move(rear),
                           layer == XxchLayer::xbr ? xxch_xbr(in_core, correct_rears, coding) : Bytes{},
                           layer == XxchLayer::x96 ? xxch_x96(coding) : Bytes{}, with_lfe);
}

// Table 5-4 and Tables 6-22, 7-10. Keep the Core, XXCH and ExSS
// declarations independent so mismatched assignments can be exercised.
struct XxchPrimary {
    unsigned mode, count, mask, groups;
    std::span<const int> levels{};
    unsigned corrected{1};
    X96Band high_left{}, high_right{};

    Bytes packet(bool in_core, bool sub, XxchLayer layer, RearCoding coding = RearCoding::pair) const {
        using namespace xxch_sets;
        const bool pair = coding == RearCoding::pair;
        const bool reverse = coding == RearCoding::reversed;
        const unsigned l = mode ? 2 : 1, r = mode ? 4 : 1;
        const auto a = group(left, {61, l, {125}});
        const auto b = group(right, {61, r, {125}});
        auto rear = pair ? xxch({true, 61, 125, l, r}, mask | (sub ? 0x20 : 0))
                         : extension(reverse ? b : a, reverse ? a : b, true, sub, 0, mask);
        const unsigned size = 196 + (in_core ? static_cast<unsigned>(rear.size()) : 0);
        auto data = core_layout(mode, count, sub, size, 2, 13, {}, levels);
        if (in_core) {
            data[10] |= 0xd0;
            std::ranges::copy(rear, data.begin() + 196);
            if (layer == XxchLayer::none) return data;
            rear.clear();
            while (data.size() % 4) data.push_back(0);
        }
        const int pulse = reverse ? -1 : 1;
        auto extra = xxch_components(in_core, std::move(rear),
            layer == XxchLayer::xbr ? xxch_xbr(in_core, true, coding, count, corrected) : Bytes{},
            layer == XxchLayer::x96 ? xxch_x96(!pair, high_right, {pulse}, {-pulse}, false, count, high_left) : Bytes{},
            sub, count, groups);
        data.insert(data.end(), extra.begin(), extra.end());
        return data;
    }
};

// 196 bytes align the syncword on both 32-bit and 28-bit boundaries.
inline Bytes xxch_core(const Bytes& payload, unsigned offset = 196, CoreWindow window = {}) {
    auto bytes = core(offset + static_cast<unsigned>(payload.size()), true, 7, 13, true, window);
    bytes[10] |= 0xd0; // EXT_AUDIO_ID 6 with EXT_AUDIO set.
    std::ranges::copy(payload, bytes.begin() + offset);
    return bytes;
}

// Table E-2 constructions 3, 8 and 12. Each call produces a complete AU.
inline Bytes embedded_xxch(XxchLayer layer = XxchLayer::none, XxchMatrix mix = {}, bool correct_rears = true) {
    auto bytes = xxch_core(xxch(mix));
    if (layer != XxchLayer::none) {
        while (bytes.size() % 4) bytes.push_back(0);
        const auto extra = xxch_exss(true, {}, layer, correct_rears);
        bytes.insert(bytes.end(), extra.begin(), extra.end());
    }
    return bytes;
}

} // namespace dts_fixture
