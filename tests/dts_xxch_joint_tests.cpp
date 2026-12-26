// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xxch.hpp"

#include <bit>
#include <stdexcept>

namespace {
using namespace ooa;
using dts_fixture::Bits;
using dts_fixture::Bytes;
using dts::CoreDecoder;
using dts::core::JointCoding;
constexpr auto hra = CoreDecoder::Output::hra;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// Core channels carry distinct positive pulses. An active bit puts
// the pulse in band 2, otherwise band 1 is its last coded band.
Bytes primary(unsigned active = 0x1f, bool lfe = true) {
    Bits b;
    b.data = dts_fixture::core(192, true, 16, 13, lfe);
    b.data.resize(13); // Keep the fixed header through DIALNORM.
    b.count = 104;
    b.put(4, 1); b.put(3, 4);
    const auto high = [&](unsigned c) { return (active >> c) & 1u; };
    for (unsigned field : {0u, 1u})
        for (unsigned c = 0; c < 5; ++c) b.put(5, field + high(c));
    b.put(25, 0);
    for (unsigned c = 0; c < 10; ++c) b.put(3, 6);
    for (unsigned c = 0; c < 5; ++c) b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < 2; ++sf) {
        b.put(15 + std::popcount(active), 0);
        for (unsigned c = 0; c < 5; ++c) b.put(10 + 5 * high(c), 11);
        for (unsigned c = 0; c < 5; ++c) b.put(7, 110);
        if (lfe) { b.put(32, 0x002800d8); b.put(8, 90); }
        for (unsigned c = 0; c < 5; ++c)
            for (unsigned i = 0; i < 8; ++i) b.put(8, i == c + sf ? 7 * (c + 1) : 0);
        b.put(16, 0xffff);
    }
    b.data.resize(192);
    return b.data;
}

// Tables 6-21, 6-23 and 6-24. The target codes a pulse in band 0.
// With JOINX disabled it also codes the Rss pulse directly in band 2.
struct Rear {
    unsigned join{1}, target{1}; // 0 = Lsr, 1 = Rsr
    bool extra_band{true}; // Other rear channel reaches band 2.
    bool copy_rear{}; // Unity gain, pulse of the other rear channel instead of Rss.
};

Bytes rear_set(Rear rear, unsigned first, unsigned count, unsigned subframes = 2) {
    const auto end = first + count;
    const auto high = [&](unsigned c) { return c == rear.target ? !rear.join : rear.extra_band; };
    Bits set;
    set.put(7, 0); set.put(3, count - 1);
    set.put(5, count == 2 ? 6 : (2u << first)); set.put(1, 0); // No downmix.
    for (unsigned field : {0u, 1u})
        for (unsigned c = first; c < end; ++c) set.put(5, field + high(c));
    for (unsigned c = first; c < end; ++c) set.put(3, c == rear.target ? rear.join : 0);
    set.put(2 * count, 0);
    for (unsigned i = 0; i < 2 * count; ++i) set.put(3, 6);
    for (unsigned i = 0; i < count; ++i) set.put(24, 0xffffff);
    set.data.front() |= static_cast<std::uint8_t>((set.data.size() + 1) << 1);
    set.crc();
    Bits audio;
    for (unsigned sf = 0; sf < subframes; ++sf) {
        for (unsigned c = first; c < end; ++c) audio.put(2 + high(c), 0);
        for (unsigned c = first; c < end; ++c) {
            if (c == rear.target) {
                audio.put(10, 11 << 5);
                if (!rear.join) audio.put(5, 11);
            } else audio.put(high(c) ? 15 : 10, 11);
        }
        for (unsigned c = first; c < end; ++c) {
            audio.put(7, 110);
            if (c == rear.target && !rear.join) audio.put(7, 110);
        }
        if (rear.join && first <= rear.target && rear.target < end) {
            audio.put(3, 5); audio.put(6, rear.extra_band && !rear.copy_rear && sf ? 12 : 0);
        }
        const auto pulse = [&](unsigned t, unsigned value) {
            for (unsigned i = 0; i < 8; ++i) audio.put(8, i == t + sf ? value : 0);
        };
        for (unsigned c = first; c < end; ++c) {
            if (c == rear.target) {
                pulse(1, 11);
                if (!rear.join) {
                    if (rear.copy_rear) pulse(5, 221);
                    else pulse(4, 35);
                }
            } else pulse(5, 221);
        }
        audio.put(16, 0xffff);
    }
    set.data.insert(set.data.end(), audio.data.begin(), audio.data.end());
    return set.data;
}

Bytes rear_pair(Rear rear, bool lfe = true) {
    return dts_fixture::xxch_sets::extension(rear_set(rear, 0, 2), {}, true, lfe);
}

Bytes access_unit(const Bytes& rear, unsigned active, bool lfe) {
    auto packet = primary(active, lfe);
    const auto exss = dts_fixture::xxch_exss(false, rear, dts_fixture::XxchLayer::none, true, lfe);
    packet.insert(packet.end(), exss.begin(), exss.end());
    return packet;
}

DtsPcmResult decode(const Bytes& rear, unsigned active = 0x1f, bool lfe = true) {
    return CoreDecoder{hra}.decode(access_unit(rear, active, lfe));
}

void joint() {
    const auto bytes = primary();
    const auto probe = probe_dts_frame(bytes, true);
    CHECK(probe.status == DtsProbeStatus::frame_ready);
    const auto rear = rear_pair({2});
    const auto bands = dts::CoreSubbands{}.decode(probe.frame, dts::CoreExtension::none, {.xxch = rear});
    CHECK(bands.channels.size() == 7 && bands.channels[6].size() == 16);
    for (unsigned i = 0; i < 16; ++i) {
        const auto& right = bands.channels[6][i];
        CHECK(bands.channels[4][i][2] == (i == 4 || i == 13 ? 1730363 : 0));
        CHECK(bands.channels[5][i][2] == (i == 5 || i == 14 ? -1730363 : 0));
        CHECK(right[0] == (i == 1 || i == 10 ? 543828 : 0));
        // D.3 indices 64 and 76, Q17 gains 131072 and 261523.
        CHECK(right[2] == (i == 5 ? -1730363 : i == 14 ? -3452528 : 0));
    }
    // FFmpeg 9.1 +bitexact Q23 samples in Rss, Lsr, Rsr order.
    const auto frame = decode(rear);
    CHECK(frame && frame.channels == 8 && frame.frames == 512);
    const auto pcm = [&](unsigned i, unsigned ch) { return frame.pcm.at(8 * i + ch) * 0x1p23f; };
    CHECK(pcm(250, 5) == 46112 && pcm(250, 6) == 2468 && pcm(250, 7) == 114474);
    CHECK(pcm(495, 5) == 3826 && pcm(495, 6) == 34263 && pcm(495, 7) == 117041);
}

void set_local() {
    // Table 6-24 numbers the first channel of this set as JOINX=1.
    // Only Lsr reaches band 2. The same waveform uses 2 in DCA ordering.
    for (const bool lfe : {false, true}) {
        const auto local = decode(rear_pair({1}, lfe), 0, lfe);
        const auto reference = decode(rear_pair({2}, lfe), 0, lfe);
        CHECK(local && reference && local.pcm == reference.pcm);
        CHECK(local.speakers.back() == SpeakerRole::rear_right);
        const auto right = local.channels - 1;
        CHECK(local.pcm.at(250 * local.channels + right) * 0x1p23f == 114474);
        CHECK(local.pcm.at(495 * local.channels + right) * 0x1p23f == 117041);
    }
    // Both Rss and Lsr carry the requested band. Choosing the indexing
    // convention explicitly must select the corresponding signal.
    const auto au = access_unit(rear_pair({1}), 0x1f, true);
    const auto ambiguous = CoreDecoder{hra}.decode(au);
    CHECK(!ambiguous && ambiguous.failure == DtsDecodeFailure::unsupported && ambiguous.pcm.empty());
    CoreDecoder local{hra, JointCoding::local};
    CoreDecoder dca{hra, JointCoding::dca};
    const auto from_left = local.decode(au);
    const auto from_side = dca.decode(au);
    CHECK(from_left && from_side && from_left.pcm == decode(rear_pair({2})).pcm);
    CHECK(from_side.pcm.at(250 * 8 + 7) * 0x1p23f == 158118);
    CHECK(from_side.pcm.at(495 * 8 + 7) * 0x1p23f == 83488);
    local.reset();
    CHECK(local.decode(au).pcm == from_left.pcm);
    const auto self = local.decode(access_unit(rear_pair({2}), 0x1f, true));
    CHECK(!self && self.failure == DtsDecodeFailure::corrupt && self.pcm.empty());
}

void dca_order() {
    // FFmpeg 9.1 single-set reference. JOINX=1 takes the last Core
    // full-band channel (Rss), irrespective of the LFE bit.
    for (const bool lfe : {false, true}) {
        for (const auto target : {0u, 1u}) {
            const Rear joint{1, target, false};
            const auto encoded = rear_pair(joint, lfe);
            const auto direct = decode(rear_pair({0, target, false}, lfe), 0x10, lfe);
            const auto compat = [&](const Bytes& data) {
                return CoreDecoder{hra, JointCoding::dca}.decode(access_unit(data, 0x10, lfe));
            };
            const auto copied = compat(encoded);
            CHECK(direct && copied && copied.pcm == direct.pcm);
            const auto channel = copied.channels - 2 + target;
            CHECK(copied.pcm.at(250 * copied.channels + channel) * 0x1p23f == 158118);
            CHECK(copied.pcm.at(495 * copied.channels + channel) * 0x1p23f == 83985);
            const auto refused = decode(encoded, 0x10, lfe);
            CHECK(!refused && refused.failure == DtsDecodeFailure::unsupported);
            const auto missing = CoreDecoder{hra, JointCoding::local}.decode(access_unit(encoded, 0x10, lfe));
            CHECK(!missing && missing.failure == DtsDecodeFailure::corrupt);

            // The first set follows the Core. The other rear channel
            // cannot supply an extra band when transmitted first.
            const auto first = rear_set(joint, target, 1);
            const auto other = rear_set(joint, 1 - target, 1);
            using dts_fixture::xxch_sets::extension;
            const auto split = compat(extension(first, other, true, lfe));
            CHECK(split && split.pcm == direct.pcm);
            const auto later = compat(extension(other, first, true, lfe));
            CHECK(!later && later.failure == DtsDecodeFailure::corrupt && later.pcm.empty());
        }
    }
}

void split_joint() {
    using dts_fixture::xxch_sets::extension;
    for (bool lfe : {false, true}) {
        CoreDecoder paired{hra, JointCoding::dca}, control{hra};
        for (unsigned target : {1u, 0u, 1u}) {
            // The previous set carries a negative pulse at sample 5. Rss
            // carries the opposite polarity one sample earlier.
            const Rear joint{1, target, true, true};
            const auto sets = extension(rear_set(joint, 1 - target, 1), rear_set(joint, target, 1), true, lfe);
            const auto coded = access_unit(sets, 0x10, lfe);
            const auto direct = access_unit(rear_pair({0, target, true, true}, lfe), 0x10, lfe);
            const auto got = paired.decode(coded);
            const auto expected = control.decode(direct);
            CHECK(got && expected && got.speakers == expected.speakers && got.pcm == expected.pcm);
            const auto automatic = CoreDecoder{hra}.decode(coded);
            const auto local = CoreDecoder{hra, JointCoding::local}.decode(coded);
            CHECK(!automatic && automatic.failure == DtsDecodeFailure::unsupported);
            CHECK(!local && local.failure == DtsDecodeFailure::corrupt);
        }
    }
}

// One long Core, two ExSS windows. The second window transmits Rsr
// first, so the earlier source moves to a higher numbered output plane.
void split_windows() {
    using dts_fixture::xxch_sets::extension;
    const auto bytes = primary();
    const auto frame = probe_dts_frame(bytes, true);
    CHECK(frame.status == DtsProbeStatus::frame_ready);
    const auto split = [](unsigned target) {
        const Rear r{1, target, true, true};
        return extension(rear_set(r, 1 - target, 1, 1), rear_set(r, target, 1, 1));
    };
    const auto a = split(1), b = split(0);
    const std::span<const std::uint8_t> sets[]{a, b};
    const auto output = dts::CoreSubbands{JointCoding::dca}.decode_windows(frame.frame, 2, sets);
    for (unsigned i = 0; i < 2; ++i) {
        const auto& channels = output.at(i).channels;
        CHECK(channels.size() == 7 && channels[6].size() == 8);
        CHECK(channels[6 - i][1][0] == 543828 && channels[5 + i][1][0] == 0);
        CHECK(channels[5][5][2] == -1730363 && channels[6][5][2] == -1730363);
    }
}

void reject(const Bytes& rear) {
    const auto frame = decode(rear);
    CHECK(!frame && frame.failure == DtsDecodeFailure::corrupt && frame.pcm.empty());
    CHECK(frame.error == "invalid_dts_core_joint_source");
}
} // namespace

int main() {
    joint();
    set_local();
    split_joint();
    split_windows();
    dca_order();
    reject(rear_pair({3}));           // Self-reference
    reject(rear_pair({3, 0}));        // Later source
    reject(rear_pair({6}));           // Absolute Core + XXCH numbering
    reject(rear_pair({2, 1, false})); // No additional source subbands
}
