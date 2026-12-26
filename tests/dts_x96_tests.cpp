// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xch.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreExtension;
using dts::CoreSubbands;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

// Two subframes. The first channel has a pulse in its upper band, the
// second copies it by intensity coding. Revision 1 also corrects band 0.
void set_header(Bits& b, unsigned revision) {
    b.put(1, 0);
    if (revision == 1) b.put(5, 0);
    b.put(6, 32); b.put(6, 31); // Last independent band per channel
    b.put(3, 0); b.put(3, 1);
    b.put(3, 5); b.put(3, 5); // Linear scales
    b.put(3, 7); b.put(3, 7); // Linear allocations
    b.put(24, 0xffffff);
}

void audio(Bits& b, unsigned revision, unsigned allocation = 3, bool predict = false) {
    const unsigned first = revision == 1 ? 0 : 32;
    const unsigned bands = 33 + 32 - 2 * first;
    for (unsigned sf = 0; sf < 2; ++sf) {
        for (unsigned n = 0; n < bands; ++n) b.put(1, predict && sf == 0);
        if (predict && sf == 0) b.put(12, 0); // D.10.1 address zero
        for (unsigned n = 0; n < bands; ++n) b.put(3, allocation);
        for (unsigned last : {32u, 31u})
            for (unsigned n = first; n <= last; ++n)
                b.put(6, n == 0 ? 62 : 46); // A full-scale correction crosses the Q23 limit.
        b.put(3, 5); b.put(6, 0); // Joint gain 1
        for (unsigned last : {32u, 31u}) {
            for (unsigned n = first; n <= last; ++n) {
                if (allocation == 0) continue;
                if (allocation == 1) {
                    b.put(10, 1);
                    continue;
                }
                // Base-five packet, zero is digit 2. Opposite signs on
                // opposite channels in the lower band.
                const bool positive = (last == 32) != (sf == 1);
                const int delta = n == 0 || n == 32 ? (positive ? 1 : -1) : 0;
                b.put(10, static_cast<unsigned>(312 + delta)); b.put(10, 312);
            }
        }
        b.put(16, 0xffff);
    }
}

Bytes embedded(unsigned revision, unsigned allocation = 3, CoreWindow window = {}) {
    auto packet = core(192 + 640, false, 16, 13, false, window);
    packet[10] |= 0x50;
    Bits tail;
    tail.put(32, 0x1d95f262); tail.put(12, 639); tail.put(4, revision);
    set_header(tail, revision);
    audio(tail, revision, allocation);
    CHECK(tail.data.size() <= 640);
    std::ranges::copy(tail.data, packet.begin() + 192);
    return packet;
}

// Tables 6-3/4. Include both nested header checksums and bound the
// audio by its own set length, independently of the component length.
Bytes external(unsigned allocation = 3, bool predict = false) {
    Bits set;
    set.put(7, 9);
    set_header(set, 8);
    set.crc();
    CHECK(set.data.size() == 10);
    Bits payload;
    audio(payload, 8, allocation, predict);
    Bits frame;
    frame.put(32, 0x1d95f262); frame.put(6, 9); frame.put(4, 8);
    frame.put(1, 1); frame.put(2, 0);
    frame.put(12, 9 + static_cast<unsigned>(payload.data.size()));
    frame.put(3, 1);
    frame.crc(4);
    frame.data.insert(frame.data.end(), set.data.begin(), set.data.end());
    frame.data.insert(frame.data.end(), payload.data.begin(), payload.data.end());
    return frame.data;
}

// A six-channel X96 set over the nonzero XCh fixture. Each channel
// ends at band 31, so the two subframes need only their DSYNC words.
Bytes x96_over_xch() {
    Bits set;
    set.put(7, 23); set.put(1, 0);
    for (unsigned ch = 0; ch < 6; ++ch) set.put(6, 31);
    set.put(18, 0);
    for (unsigned ch = 0; ch < 6; ++ch) set.put(3, 5);
    for (unsigned ch = 0; ch < 6; ++ch) set.put(3, 7);
    for (unsigned ch = 0; ch < 6; ++ch) set.put(12, 0xfff);
    set.data.resize(22);
    set.crc();
    set.data.insert(set.data.end(), 4, 0xff);
    Bits frame;
    frame.put(32, 0x1d95f262); frame.put(6, 9); frame.put(4, 8);
    frame.put(1, 1); frame.put(2, 0); frame.put(12, 27); frame.put(3, 5);
    frame.crc(4);
    frame.data.insert(frame.data.end(), set.data.begin(), set.data.end());
    return frame.data;
}

// Core followed by one external X96 component. The active asset and
// speaker groups are inherited when static fields are omitted.
Bytes access_unit(unsigned groups = 2, unsigned rate = 13, bool active = true, bool inherit = false,
                  bool duplicate = false) {
    const bool es = groups == 0x1f;
    const auto payload = es ? x96_over_xch() : external();
    const auto size = static_cast<unsigned>(payload.size());
    Bits h;
    h.put(32, 0x64582025); h.put(11, 0); h.put(8, 35); h.put(16, size + 35);
    h.put(1, !inherit);
    if (!inherit) {
        h.put(2, 2); h.put(10, 0); h.put(1, 1); h.put(8, active); h.put(1, 0);
    }
    h.put(16, size - 1);
    const auto end = h.count + 16 * 8;
    h.put(9, 15); h.put(3, 0);
    if (!inherit) {
        h.put(3, 0); h.put(5, 23); h.put(4, rate); h.put(8, es ? 6 : 1);
        if (es) { h.put(4, 9); h.put(2, 2); h.put(12, groups); }
        else { h.put(2, 3); h.put(2, 0); h.put(4, groups); }
        h.put(3, 0);
    }
    h.put(4, 0); h.put(12, es ? 0x089 : duplicate ? 0x085 : 0x081); h.put(12, size - 1);
    while (h.count < end) h.put(1, 0);
    h.put(1, 1); h.put(5, 0);
    h.data.resize(34);
    h.crc(5);
    auto bytes = es ? xch(0) : duplicate ? embedded(8) : core();
    bytes.insert(bytes.end(), h.data.begin(), h.data.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

void presentation() {
    using dts::CoreDecoder;
    constexpr auto mode = CoreDecoder::Output::x96;
    CoreDecoder decoder(mode);
    const auto first = decoder.decode(access_unit());
    CHECK(first && first.channels == 2 && first.sample_rate == 96000 && first.frames == 1024);
    CHECK(first.pcm == CoreDecoder(mode).decode(embedded(8)).pcm);
    const auto expanded = CoreDecoder(mode).decode(access_unit(0x1f));
    CHECK(expanded && expanded.profile == DtsPcmProfile::core_96_24 && expanded.sample_rate == 96000);
    CHECK(expanded.channels == 7 && expanded.speakers.back() == SpeakerRole::back_centre);
    const auto next = access_unit(2, 13, true, true);
    CHECK(decoder.decode(next));
    decoder.reset();
    CHECK(!decoder.decode(next));
    for (const auto& au : {access_unit(4), access_unit(2, 12), access_unit(2, 13, false)}) {
        CHECK(inspect_dts_access_unit(au, true).status == DtsProbeStatus::frame_ready);
        const auto result = CoreDecoder(mode).decode(au);
        CHECK(!result && result.pcm.empty());
    }
    CHECK(CoreDecoder(mode).decode(embedded(9)).failure == DtsDecodeFailure::unsupported);
#ifdef OOA_HAVE_DTS_HRA
    // A matching descriptor cannot make two X96 sources a single layer.
    const auto duplicate = access_unit(2, 13, true, false, true);
    CHECK(inspect_dts_access_unit(duplicate, true).status == DtsProbeStatus::frame_ready);
    const auto conflict = CoreDecoder(CoreDecoder::Output::hra).decode(duplicate);
    CHECK(conflict.failure == DtsDecodeFailure::unsupported && conflict.pcm.empty());
#endif
}

void sample_clocks() {
    using dts::CoreDecoder;
    using Mode = CoreDecoder::Output;
    // The synthesis banks operate in sample units. Retiming the same
    // coefficients changes the output clock, including on inherited AUs.
    const auto compare = [](Mode mode, const Bytes& first, const Bytes& next) {
        CoreDecoder base(mode), alternate(mode);
        for (const auto* unit : {&first, &next}) {
            const auto expected = base.decode(*unit);
            const auto got = alternate.decode(clock_44100(*unit));
            CHECK(expected && got && expected.sample_rate == 96000 && got.sample_rate == 88200);
            CHECK(got.frames == 1024 && got.speakers == expected.speakers && got.pcm == expected.pcm);
        }
        CHECK(!alternate.decode(first));
        alternate.reset();
        CHECK(alternate.decode(first).sample_rate == 96000);
    };
    for (const auto& unit : {embedded(1), embedded(8)}) compare(Mode::x96, unit, unit);
    for (const auto allocation : {0u, 1u, 3u}) {
        const auto full = CoreDecoder(Mode::x96).decode(embedded(8, allocation));
        const auto tail = CoreDecoder(Mode::x96).decode(embedded(8, allocation, {9, 17}));
        CHECK(tail && full && tail.frames == 2 * (288 + 17) && tail.core_padding_samples == 34);
        CHECK(std::equal(tail.pcm.begin(), tail.pcm.begin() + 576 * 2, full.pcm.begin()));
        CHECK(std::all_of(tail.pcm.begin() + 576 * 2, tail.pcm.end(), [](float x) { return !x; }));
    }
    for (auto groups : {2u, 0x1fu}) {
        const auto first = access_unit(groups);
        const auto next = access_unit(groups, 13, true, true);
        compare(Mode::x96, first, next);
#ifdef OOA_HAVE_DTS_HRA
        compare(Mode::hra, first, next);
#endif
    }

    // FFmpeg 9.1 +bitexact, 88.2 kHz stereo, Q23 at sample 500.
    const auto stereo = CoreDecoder(Mode::x96).decode(clock_44100(access_unit()));
    CHECK(stereo && stereo.pcm.at(1000) == 766711 * 0x1p-23f && stereo.pcm.at(1001) == 1488237 * 0x1p-23f);
    CHECK(!CoreDecoder(Mode::x96).decode(clock_44100(access_unit(2, 12))));
}

void vector_history() {
    CoreSubbands decoder;
    auto bytes = core();
    bytes[10] |= 1; // HFLAG
    const auto frame = probe_dts_frame(bytes, true).frame;
    const auto vectors = decoder.decode(frame, CoreExtension::x96, {.x96 = external(1)});
    // HFREQ address 1 starts at -4 in Q4. With one group per subframe,
    // both subframes start at the beginning of their respective vector.
    const auto& plane = vectors.x96.at(0);
    CHECK(plane.at(0)[32] == -36136 && plane.at(8)[32] == -36136);
    const auto continuation = external(3, true);
    const auto warm = decoder.decode(frame, CoreExtension::x96, {.x96 = continuation});
    const auto cold = CoreSubbands{}.decode(frame, CoreExtension::x96, {.x96 = continuation});
    CHECK(cold.x96[0][0][32] == 144544);
    const auto dot = 9928LL * plane[15][32] - 2618LL * plane[14][32] -
                     1093LL * plane[13][32] - 1263LL * plane[12][32];
    CHECK(warm.x96[0][0][32] == 144544 + ((dot + 4096) >> 13));
    for (unsigned i = 0; i < 16; ++i) CHECK(warm.x96[1][i][32] == warm.x96[0][i][32]);
    bytes[10] &= 0xfe;
    CHECK(decoder.decode(frame, CoreExtension::x96, {.x96 = continuation}).x96 == cold.x96);
}

dts::CoreBands decode(const Bytes& packet, const Bytes& exss = {}) {
    const auto probe = probe_dts_frame(packet, true);
    CHECK(probe.status == DtsProbeStatus::frame_ready);
    return CoreSubbands{}.decode(probe.frame, CoreExtension::x96, {.x96 = exss});
}

void waveform() {
    const auto original = embedded(1);
    const auto base = CoreSubbands{}.decode(probe_dts_frame(original, true).frame);
    const auto low = decode(original);
    const auto high = decode(embedded(8));
    const auto outside = decode(core(), external());
    CHECK(base.x96.empty() && low.channels == base.channels && high.channels == base.channels);
    CHECK(low.x96.size() == 2 && high.x96.size() == 2 && outside.x96 == high.x96);
    for (unsigned ch = 0; ch < 2; ++ch) {
        CHECK(low.x96[ch].size() == 16 && high.x96[ch].size() == 16);
        for (unsigned i = 0; i < 16; ++i) {
            const int sign = i == 0 ? 1 : i == 8 ? -1 : 0;
            const int correction = (ch ? -sign : sign) * 8317638;
            CHECK(low.x96[ch][i][0] == base.channels[ch][i][0] + correction);
            CHECK(high.x96[ch][i][0] == base.channels[ch][i][0]);
            const int pulse = sign * 144544;
            CHECK(low.x96[ch][i][32] == pulse && high.x96[ch][i][32] == pulse);
        }
    }
}

void noise() {
    // Band 32 carries no samples. It uses scale 46 (144544) and a
    // unity joint gain on the right. The next AU continues the sequence.
    const auto packet = embedded(8, 0);
    const auto frame = probe_dts_frame(packet, true).frame;
    CoreSubbands reader;
    const auto first = reader.decode(frame, CoreExtension::x96);
    const auto next = reader.decode(frame, CoreExtension::x96);
    CHECK(first.x96 == decode(core(), external(0)).x96);
    CHECK(first.x96[0][0][32] == -72269 && first.x96[0][8][32] == -34270);
    CHECK(next.x96[0][0][32] == 54440);
    for (const auto* part : {&first, &next}) {
        for (unsigned i = 0; i < 16; ++i) {
            const auto v = part->x96[0][i][32];
            CHECK(v >= -72272 && v <= 72272 && part->x96[1][i][32] == v);
            for (unsigned ch = 0; ch < 2; ++ch)
                CHECK(std::ranges::equal(part->channels[ch][i], std::span(part->x96[ch][i]).first<32>()));
        }
    }

    // A decoder checkpoint includes the noise cursor and QMF history.
    dts::CoreDecoder decoder(dts::CoreDecoder::Output::x96);
    const auto initial = decoder.decode(packet);
    auto snapshot = decoder;
    const auto following = decoder.decode(packet);
    CHECK(initial && following && initial.pcm != following.pcm);
    CHECK(snapshot.decode(packet).pcm == following.pcm);
    decoder.reset();
    CHECK(decoder.decode(packet).pcm == initial.pcm);
}

void reject(const Bytes& component, bool unsupported = false) {
    try {
        (void)decode(core(), component);
    } catch (std::string_view error) {
        CHECK(error.starts_with("unsupported_") == unsupported);
        return;
    }
    throw std::runtime_error("unexpected X96 output");
}

void boundaries() {
    const auto data = external();
    for (auto end = data.begin() + 1; end != data.end(); ++end) reject(Bytes(data.begin(), end));
    for (unsigned i : {9U, 19U, static_cast<unsigned>(data.size() - 2)}) {
        auto broken = data;
        broken[i] ^= 0x80; // Component CRC, set CRC and final DSYNC
        reject(broken);
    }
    reject({}, true);
}
} // namespace

int main() {
    presentation();
    sample_clocks();
    waveform();
    vector_history();
    noise();
    boundaries();
}
