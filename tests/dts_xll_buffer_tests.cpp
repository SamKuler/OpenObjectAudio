// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xch.hpp"
#include "fixtures/dts_xll_standalone.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreDecoder;
using pbr::View;
constexpr auto lossless = CoreDecoder::Output::xll;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Bytes stereo(unsigned number, bool residual) {
    Bytes body;
    append_sets(body, {{2, 0, 6, residual}}, 24, false, {}, [number](unsigned c, unsigned i) {
        return static_cast<int>(number * 10000 + 1024 * c + i);
    });
    return xll_frame(body, 1);
}

Bytes join(View a, View b) {
    Bytes result(a.begin(), a.end());
    result.insert(result.end(), b.begin(), b.end());
    return result;
}

// Start out of sync, acquire a sync after the tail of an old frame, and
// prime for two AUs. The next sync advertises a different cold-start delay.
// A complete preloaded frame must still play on the following Core clock.
void schedule() {
    const auto a = stereo(3, true), b = stereo(4, false), c = stereo(5, true);
    const auto lead = join(View(b).last(28), View(a).first(4));
    const auto middle = join(View(a).subspan(4), join(b, View(c).first(68)));
    const auto tail = View(c).subspan(68);
    const auto packets = std::array{
        pbr::packet(core(), View(b).last(16), {.channels=2, .sync=false}),
        pbr::packet(core(192, false, 8), lead, {.channels=2, .delay=2, .offset=28}),
        pbr::packet(core(192, false, 9), View(a).subspan(4, 8), {.channels=2, .sync=false}),
        pbr::packet(core(192, false, 10), View(middle).subspan(8),
                    {.channels=2, .delay=7, .offset=static_cast<unsigned>(a.size()-12)}),
        pbr::packet(core(192, false, 11), tail.first(4), {.channels=2, .sync=false}),
        pbr::packet(core(192, false, 12), tail.subspan(4), {.channels=2, .sync=false})};
    CoreDecoder reader(lossless), reference(lossless), base;
    for (unsigned i = 0; i < packets.size(); ++i) {
        const auto carrier = pbr::carrier(packets[i]);
        const auto low = base.decode(carrier);
        const auto full = reference.decode(pbr::packet(carrier, i == 3 ? a : i == 5 ? c : b, {.channels=2}));
        const auto actual = reader.decode(packets[i]);
        CHECK(low && full && actual && actual.compatibility_fallback == (i < 3));
        CHECK(actual.pcm == (i < 3 ? low.pcm : full.pcm));
        if (i == 3 || i == 5) {
            for (unsigned n = 0; n < 512; ++n)
                CHECK(actual.pcm[n*2] * 0x1p23f == low.pcm[n*2] * 0x1p23f + static_cast<float>(i * 10000 + n));
        }
    }
}

// A delayed residual needs the coded Q23 history, while the listener
// hears the same speaker-domain tail as a standalone Core decoder.
void pair_schedule() {
    const auto data = stereo(1, true);
    for (bool initial_pair : {false, true}) {
        CoreDecoder reader(lossless), playback, predictor;
        const bool paired[]{initial_pair, !initial_pair, true};
        for (unsigned i = 0; i < 3; ++i) {
            auto carrier = core(192, false, 2 + i);
            const auto coded = predictor.decode(carrier);
            if (paired[i]) carrier[12] |= 0x20;
            const auto audible = playback.decode(carrier);
            const auto slice = i < 2 ? View(data).subspan(i * 8, 8) : View(data).subspan(16);
            const auto packet = pbr::packet(carrier, slice, {.channels=2, .sync=!i, .delay=2});
            const auto actual = reader.decode(packet);
            CHECK(coded && audible && actual && actual.compatibility_fallback == (i < 2));
            if (i < 2) {
                CHECK(actual.pcm == audible.pcm);
                continue;
            }
            for (unsigned n = 0; n < 512; ++n) {
                const auto sum = coded.pcm[2*n] * 0x1p23f;
                const auto diff = coded.pcm[2*n+1] * 0x1p23f;
                CHECK(actual.pcm[2*n] * 0x1p23f == sum + diff + static_cast<float>(10000 + n));
                // Only the first channel carries a residual in this set.
                CHECK(actual.pcm[2*n+1] * 0x1p23f == static_cast<float>(11024 + n));
            }
        }
        // Changing stream IDs exposes the tail of the last paired AU.
        const auto silent = core(192, false, 0);
        const auto fallback = reader.decode(pbr::packet(silent, data, {.channels=2, .id=1}));
        const auto tail = playback.decode(silent);
        CHECK(fallback && fallback.compatibility_fallback && tail && fallback.pcm == tail.pcm);
    }
}

// An XCh reference contains Cs both as a coded channel and folded into
// the two surrounds. The ES compatibility mix removes the second copy.
void es_recovery() {
    const auto data = xll(8, 24, Heights::none);
    for (const auto flags : {0, 0x10, 0x30}) {
        auto primary = xch(0);
        primary[12] |= flags;
        const auto lead = pbr::packet(primary, View(data).first(32), {.delay=1});
        const auto next = pbr::packet(xch(1), View(data).subspan(32), {.sync=false});
        CoreDecoder reader(lossless);
        const auto fallback = reader.decode(lead);
        const auto expected = CoreDecoder{CoreDecoder::Output::es}.decode(primary);
        CHECK(fallback && fallback.compatibility_fallback && fallback.profile == DtsPcmProfile::es);
        CHECK(fallback.speakers == expected.speakers && fallback.pcm == expected.pcm);
        const auto full = reader.decode(next);
        CHECK(full && !full.compatibility_fallback && full.channels == 8);
    }
}

void independent() {
    const auto a = stereo(1, false), b = stereo(2, false);
    const auto lead = pbr::packet({}, View(a).first(8), {.channels=2, .delay=1});
    const auto rest = pbr::packet({}, join(View(a).subspan(8), View(b).first(8)),
                                  {.channels=2, .offset=static_cast<unsigned>(a.size()-8)});
    const auto end = pbr::packet({}, View(b).subspan(8), {.channels=2, .sync=false});
    dts::XllBedDecoder reader;
    CHECK(reader.preroll(lead).empty());
    const auto first = reader.decode(rest);
    const auto second = reader.decode(end);
    CHECK(first && second && first.pcm[0] == 10000 * 0x1p-23f && second.pcm[0] == 20000 * 0x1p-23f);
    reader.reset();
    const auto muted = reader.decode(lead);
    CHECK(muted && reader.muted() && reader.missing_xll() && !reader.fade_in());
    CHECK(muted.frames == 512 && muted.sample_rate == 48000 && muted.speakers == first.speakers);
    CHECK(muted.pcm == std::vector<float>(1024, 0));
    CHECK(reader.decode(rest).pcm == first.pcm && !reader.muted() && !reader.missing_xll());
    // One due frame has been consumed, but the next header is split.
    auto copy = reader;
    reader.reset();
    CHECK(copy.decode(end).pcm == second.pcm);
    CHECK(reader.decode(pbr::packet({}, join(a, View(b).first(8)), {.channels=2})).pcm == first.pcm);
    CHECK(reader.decode(end).pcm == second.pcm);
}

void loro_delay() {
    // The matrix itself crosses the AU boundary. A Core fallback has
    // no matching matrix, so it can only be consumed during preroll.
    const unsigned matrix[]{497, 497, 0, 497, 0, 0, 497, 0, 497, 0, 497, 0};
    Bytes body;
    // The right sum exceeds 16-bit full scale, while each input fits.
    append_sets(body, {{6, 0, 0x3f, false, 0, matrix}}, 16, false, {},
                [](unsigned ch, unsigned i) { return 3 * sample(ch, i); });
    while ((14 + body.size()) % 4) body.push_back(0);
    const auto frame = xll_frame(body, 1);
    const auto head = View(frame).first(24), tail = View(frame).subspan(24);
    constexpr pbr::Header start{.channels=6, .bits=16, .delay=1}, end{.static_fields=false, .sync=false};
    dts::XllBedDecoder reader({}, dts::XllBedDecoder::Output::loro);
    const auto waiting = reader.decode(pbr::packet({}, head, start));
    CHECK(waiting && waiting.xll_muted && waiting.channels == 2 && waiting.pcm == std::vector<float>(1024, 0));
    const auto due = reader.decode(pbr::packet({}, tail, end));
    CHECK(due && !due.xll_muted && due.frames == 512 && due.speakers == waiting.speakers);
    for (unsigned i = 0; i < due.frames; ++i) {
        CHECK(due.pcm[2 * i] * 0x1p15 == 3 * (sample(0, i) + sample(1, i) + sample(3, i)));
        CHECK(due.pcm[2 * i + 1] * 0x1p15 == 3 * (sample(0, i) + sample(2, i) + sample(4, i)));
    }
    const auto missing = reader.decode(exss(6, 16));
    CHECK(!missing && missing.failure == DtsDecodeFailure::unsupported && missing.pcm.empty());
    const auto lead = pbr::packet(core(192, true), head, start);
    CoreDecoder ma{CoreDecoder::Output::xll_loro};
    const auto rejected = ma.decode(lead);
    CHECK(!rejected && rejected.failure == DtsDecodeFailure::unsupported && rejected.pcm.empty());
    ma.reset();
    CHECK(ma.decode(lead, true));
    CHECK(ma.decode(pbr::packet(core(192, true), tail, end)).pcm == due.pcm);
}

void long_delay() {
    // More than eight bits of delay, with a single split frame. Exercising
    // the last AU both ways distinguishes waiting from a late truncation.
    constexpr unsigned delay = 260;
    const auto data = standalone::waveform(2, 1);
    dts::XllBedDecoder reader;
    for (unsigned i = 0; i < delay; ++i) {
        const auto unit = pbr::packet({}, View(data).subspan(4 * i, 4),
                                      {.channels=2, .static_fields=!i, .sync=!i, .delay=delay});
        const auto muted = reader.decode(unit);
        CHECK(muted && reader.muted() && reader.missing_xll());
        CHECK(muted.pcm.size() == 1024 && std::ranges::all_of(muted.pcm, [](float v) { return v == 0; }));
    }
    auto truncated = reader;
    const auto rest = View(data).subspan(4 * delay);
    constexpr pbr::Header continuation{.static_fields=false, .sync=false};
    const auto actual = reader.decode(pbr::packet({}, rest, continuation));
    const auto full = dts::XllBedDecoder{}.decode(pbr::packet({}, data, {.channels=2}));
    CHECK(actual && full && actual.pcm == full.pcm && !reader.missing_xll());
    const auto failed = truncated.decode(pbr::packet({}, rest.first(rest.size()-1), continuation));
    CHECK(!failed && failed.failure == DtsDecodeFailure::framing && failed.pcm.empty());
    truncated.reset();
    CHECK(!truncated.missing_xll() && !truncated.muted());
    CHECK(!truncated.decode(pbr::packet({}, rest, continuation)));
}

void switches() {
    const auto units = standalone::switched();
    dts::XllBedDecoder reader;
    const auto normal = reader.decode(units[0]);
    CHECK(normal && !reader.fade_in());
    CHECK(reader.decode(units[1]) && reader.muted());
    auto copy = reader;
    // Switch a second time before the first stream's fade can run.
    for (auto i : {4, 5}) {
        const auto quiet = reader.decode(units[i]);
        CHECK(quiet && reader.muted() && !reader.missing_xll() && !reader.fade_in());
        CHECK(quiet.pcm == std::vector<float>(8 * 512, 0));
    }
    const auto resumed = [&](dts::XllBedDecoder& branch, unsigned index) {
        for (auto au : {index, index + 1}) {
            const auto frame = branch.decode(units[au]);
            CHECK(frame && !branch.muted() && branch.fade_in() == (au == index));
            // The first channel in the 7.1 mask is C. FL is coded second.
            for (unsigned i = 0; i < 512; ++i) {
                const auto raw = static_cast<int>(au * 10000 + 2 * 1301 + i) * (i % 2 ? -1 : 1);
                const auto gain = au == index ? float(i) / 511 : 1.0f;
                CHECK(frame.pcm.at(8 * i) == raw * 0x1p-23f * gain);
            }
        }
    };
    resumed(reader, 6);
    resumed(copy, 2);
    CHECK(reader.decode(units[1]) && reader.muted()); // Switch back, then cancel the fade.
    reader.reset();
    CHECK(reader.decode(units[0]).pcm == normal.pcm && !reader.fade_in() && !reader.muted());
}

void boundaries() {
    const auto frame = stereo(1, false);
    const auto head = View(frame).first(8), tail = View(frame).subspan(8);
    const auto lead = pbr::packet(core(), head, {.channels=2, .delay=1});
    const auto reject = [&](View suffix, pbr::Header h) {
        CoreDecoder reader(lossless);
        CHECK(reader.decode(lead));
        const auto failed = reader.decode(pbr::packet(core(), suffix, h));
        CHECK(!failed && failed.pcm.empty() && !reader.decode(lead));
        reader.reset();
        CHECK(reader.decode(pbr::packet(core(), frame, {.channels=2})));
    };
    reject(tail.first(tail.size()-1), {.channels=2, .sync=false}); // Due before complete.
    reject(join(tail, head), {.channels=2, .sync=false}); // Unannounced new frame.
    auto damaged = Bytes(tail.begin(), tail.end());
    damaged[4] ^= 1; // Common header CRC crossing the packet boundary.
    reject(damaged, {.channels=2, .sync=false});
    // A valid-looking sync word inside the preceding payload cannot
    // override the common header's declared frame extent.
    damaged.assign(tail.begin(), tail.end());
    std::ranges::copy(head, damaged.begin()+600);
    reject(damaged, {.channels=2, .offset=600});
    Bytes many;
    while (many.size() <= 16384) many.insert(many.end(), frame.begin(), frame.end());
    CHECK(!CoreDecoder{lossless}.decode(pbr::packet(core(), many, {.channels=2, .delay=1, .buffer_kib=16})));
    CHECK(!CoreDecoder{lossless}.decode(pbr::packet(core(), head, {.channels=2, .delay=1, .buffer_kib=0})));
}
} // namespace

int main() {
    schedule();
    pair_schedule();
    es_recovery();
    independent();
    loro_delay();
    long_delay();
    switches();
    boundaries();
}
