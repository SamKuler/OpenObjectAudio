// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core_xbr.hpp"
#include "fixtures/dts_audio.hpp"

#include <bit>
#include <stdexcept>

namespace {
using namespace ooa::dts;
using dts_fixture::Bits;
using dts_fixture::Bytes;
using Planes = std::vector<std::vector<CoreBlock>>;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// One channel per set. Subframe 0 switches the scale of band 0 at the
// second group. Subframe 1 moves the correction to the last active band.
Bytes channel(bool seven, bool change, bool sync_each, unsigned block = 108, unsigned last = 1) {
    Bits b;
    const unsigned width = seven ? 7 : 6;
    b.put(2, 0); b.put(2, 2);
    for (unsigned i = 0; i < last; ++i) b.put(2, 0);
    b.put(3, width); b.put(width, seven ? 90 : 46);
    if (change) b.put(width, 40);
    for (unsigned group = 0; group < 2; ++group) {
        b.put(10, block); b.put(10, 312); // Base 5: +1 -1 +2 -2, then silence
        if (sync_each || group == 1) b.put(16, 0xffff);
    }
    b.put(2, 2);
    for (unsigned i = 0; i < last; ++i) b.put(4, 0);
    b.put(4, 8);
    b.put(3, width); b.put(width, seven ? 92 : 46);
    for (unsigned group = 0; group < 2; ++group) {
        b.put(5, 1); b.put(5, 31); b.put(30, 0); // Signed 5-bit codes
        if (sync_each || group == 1) b.put(16, 0xffff);
    }
    return b.data;
}

Bytes component(bool use_transients, const Bytes& first, const Bytes& second = {}, unsigned last = 1) {
    Bits b;
    b.put(32, 0x655e315e); b.put(6, 15); b.put(2, !second.empty());
    b.put(14, static_cast<unsigned>(first.size() - 1));
    if (!second.empty()) b.put(14, static_cast<unsigned>(second.size() - 1));
    b.put(1, use_transients);
    const auto width = std::max(5u, static_cast<unsigned>(std::bit_width(last)));
    for (unsigned i = 0; i < (second.empty() ? 1u : 2u); ++i) {
        b.put(3, 0); b.put(2, width - 5); b.put(width, last);
    }
    b.data.resize(14);
    b.crc(4);
    b.data.insert(b.data.end(), first.begin(), first.end());
    b.data.insert(b.data.end(), second.begin(), second.end());
    return b.data;
}

template<class Block = CoreBlock>
auto decode(const Bytes& bytes, bool sync_each, unsigned count = 2) {
    std::vector pcm(count, std::vector<Block>(32));
    for (auto& block : pcm.front()) block.fill(31);
    std::array<XbrLink, 2> links{};
    links[0].transient[0][0] = 1;
    links[1].seven = true;
    constexpr unsigned groups[]{2, 2};
    apply_xbr(bytes, std::span(pcm), std::span(links).first(count), groups, sync_each);
    return pcm;
}

void scales() {
    for (bool use_transients : {false, true}) {
        for (bool sync_each : {false, true}) {
            const auto first = channel(false, use_transients, sync_each);
            const auto second = channel(true, false, sync_each);
            const auto actual = decode(component(use_transients, first, second), sync_each);
            // D.2.2: ABITSH 2 has step 1/2. Scale 31623 exercises both
            // signs at the rounding boundary. ABITSH 8 has step 1/16.
            Planes expected(2, std::vector<CoreBlock>(32));
            for (auto& block : expected[0]) block.fill(31);
            for (unsigned base : {0u, 8u}) {
                const int left = base && use_transients ? 31623 : 144544;
                expected[0][base][0] += (left + 1) / 2;
                expected[0][base + 1][0] -= left / 2;
                expected[0][base + 2][0] += left;
                expected[0][base + 3][0] -= left;
                expected[1][base][0] = 56101;
                expected[1][base + 1][0] = -56101;
                expected[1][base + 2][0] = 112202;
                expected[1][base + 3][0] = -112202;
            }
            for (auto& plane : expected)
                for (unsigned base : {16u, 24u}) {
                    plane[base][1] += 9034;
                    plane[base + 1][1] -= 9034;
                }
            CHECK(actual == expected);
        }
    }
}

// Two silent 512-sample Core subframes. The first has TMODE=1 and
// the second TMODE=0, so retaining only the last side information
// would lose the first change and misalign the XBR samples.
void inherited_transition() {
    Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, 31); b.put(14, 1023);
    b.put(6, 0); b.put(4, 13); b.put(5, 15); b.put(13, 0);
    b.put(1, 1); b.put(4, 7); b.put(2, 0); b.put(3, 6); b.put(6, 0);
    b.put(4, 1); b.put(3, 0); b.put(5, 0); b.put(5, 1);
    b.put(5, 0); b.put(3, 5); b.put(3, 6); b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < 2; ++sf) {
        b.put(2, 1); b.put(5, 0); b.put(5, 2); b.put(5, 0);
        if (!sf) b.put(2, 2); // A4 encodes TMODE=1 as 10
        else b.put(1, 0);
        b.put(6, 46);
        if (!sf) b.put(6, 40);
        for (unsigned n = 0; n < 4; ++n) b.put(10, 312);
        b.put(16, 0xffff);
    }
    b.data.resize(1024);
    const auto frame = ooa::probe_dts_frame(b.data, true).frame;
    for (bool enabled : {false, true}) {
        const auto layer = component(enabled, channel(false, enabled, false));
        const auto result = CoreSubbands{}.decode(frame, CoreExtension::none, {.xbr = layer});
        CHECK(result.channels[0][0][0] == 72272);
        CHECK(result.channels[0][8][0] == (enabled ? 15812 : 72272));
        CHECK(result.channels[0][24][1] == 9034);
    }
}

template<class Block = CoreBlock>
void reject(const Bytes& bytes, unsigned count = 1) {
    try {
        (void)decode<Block>(bytes, false, count);
    } catch (std::string_view) {
        return;
    }
    throw std::runtime_error("unexpected XBR output");
}

void double_rate() {
    // §6.3.6 and Table 6-16. Both scale tables still apply at 96 kHz.
    // Only the low band inherits a transient at the second group.
    const auto frame = [](unsigned last) {
        return component(true, channel(false, true, false, 108, last),
                         channel(true, false, false, 108, last), last);
    };
    for (unsigned last : {32u, 63u}) {
        const auto data = frame(last);
        const auto pcm = decode<CoreBlock96>(data, false);
        CHECK(pcm[0][0][0] == 31 + 72272 && pcm[0][8][0] == 31 + 15812);
        CHECK(pcm[0][16][last] == 31 + 9034 && pcm[1][17][last] == -9034);
        CHECK(pcm[0][24][last] == 31 + 9034 && pcm[1][25][last] == -9034);
        reject(data, 2);
    }
    reject<CoreBlock96>(frame(64), 2);
}

void boundaries() {
    auto payload = channel(false, true, false);
    const auto valid = component(true, payload);
    CHECK(decode(valid, false, 1)[0][8][0] == 31 + 15812);
    auto broken = valid;
    broken[15] ^= 1;
    reject(broken);
    broken = valid;
    broken[broken.size() - 2] ^= 0x40;
    reject(broken);
    reject(valid, 2); // Unmatched primary channel
    auto bad_scale = payload;
    bad_scale[1] |= 0x7e; // Bits 9..14 select 63, outside the six-bit RMS table.
    reject(component(true, bad_scale));
    reject(component(true, channel(false, true, false, 625))); // Outside the four-digit radix
    reject(component(true, channel(false, false, false))); // Missing post-transient index
    // The final DSYNC byte is physically present but lies outside the
    // declared set. Shortening the set also changes its protected header.
    const auto last = payload.back();
    payload.pop_back();
    broken = component(true, payload);
    broken.push_back(last);
    reject(broken);
}
} // namespace

int main() {
    scales();
    inherited_transition();
    double_rate();
    boundaries();
}
