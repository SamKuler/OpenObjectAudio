// SPDX-License-Identifier: Apache-2.0
// Exercise the callback with the real C transport queue and host-owned
// buffers. No HAL calls, including device/format queries.
#include "../src/platform/hdmi_ac3.hpp"
#include "fixtures/dts_audio.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"
#include "fixtures/hdmi_mat.hpp"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::hdmi;
using State = CoreAudioAc3::State;
using Bytes = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

struct Source {
    ooa_transport_api_v1 api{};
    ooa_transport* queue{};
    Bytes wire;

    explicit Source(unsigned format = OOA_TRANSPORT_AC3) {
        CHECK(ooa_transport_get_api(1, 5, sizeof(api), &api) == OOA_TRANSPORT_OK);
        CHECK(api.create(format, &queue) == OOA_TRANSPORT_OK);
        CHECK(api.prepare_output(queue, 4) == OOA_TRANSPORT_OK);
    }
    ~Source() { api.destroy(queue); }

    void push(const Bytes& unit) {
        ooa_transport_result result{};
        CHECK(api.push(queue, unit.data(), static_cast<std::uint32_t>(unit.size()), &result) == OOA_TRANSPORT_OK);
        append(result);
    }

    void finish() {
        ooa_transport_result result{};
        CHECK(api.finish(queue, &result) == OOA_TRANSPORT_OK);
        append(result);
    }

    void append(const ooa_transport_result& result) {
        for (unsigned i = 0; i < result.burst_count; ++i) {
            const auto& burst = result.bursts[i];
            wire.insert(wire.end(), burst.bytes, burst.bytes + burst.byte_count);
        }
    }
};

void selection() {
    Source empty;
    CHECK(!CoreAudioDelivery{}.prime(empty.queue));
    empty.push(eac3_fixture::mono_frame(6, false, false).bytes);
    CHECK(!CoreAudioDelivery{}.prime(empty.queue)); // Same transport type, different IEC data type.
    CHECK(!CoreAudioDelivery{}.prime(empty.queue, fourcc("ec-3")));
    CHECK(!CoreAudioDelivery{}.prime(empty.queue, fourcc("lpcm")));
    CHECK(CoreAudioDelivery{}.prime(empty.queue, fourcc("cc+3")));

    for (const auto hz : {32000u, 44100u, 48000u}) {
        Source source;
        auto unit = eac3_fixture::ac3_mono();
        if (hz != 48000) {
            unit[4] = hz == 32000 ? 0x80 : 0x40;
            unit.resize(hz == 32000 ? 192 : 138);
        }
        source.push(unit);
        source.push(unit);
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        const auto rate = static_cast<double>(hz);
        const StreamFormat ac3{fourcc("cac3"), 0x4c, rate, rate, rate, 2, 16, 4, 1536, 6144};
        CHECK(out.accepts(rate, ac3, ac3));
        CHECK(!out.accepts(rate * 2, ac3, ac3));
        auto range = ac3;
        range.rate = 0;
        CHECK(!out.accepts(rate, range, range)); // Available, not current.
        auto pcm = ac3;
        pcm.id = fourcc("lpcm");
        CHECK(!out.accepts(rate, ac3, pcm) && !out.accepts(rate, pcm, ac3));

        std::uint8_t first[4]{};
        out.render(first, sizeof(first), 0, 64);
        CHECK(!CoreAudioDelivery{}.prime(source.queue)); // Queue no longer at frame zero.
    }
}

void unsupported() {
    for (const auto code : {1u, 2u}) { // 44.1 and 32 kHz programmes.
        auto unit = eac3_fixture::mono_frame(6, false, false).bytes;
        eac3_fixture::write(unit, 32, 2, code);
        eac3_fixture::update_crc(unit);
        Source eac3;
        eac3.push(unit);
        CHECK(!CoreAudioDelivery{}.prime(eac3.queue, fourcc("cec3")));
    }
    for (const auto blocks : {16u, 32u, 64u}) {
        Source core(OOA_TRANSPORT_DTS_CORE);
        core.push(dts_fixture::core(1024, false, 16, 13, false, {blocks, 0}));
        CHECK(!CoreAudioDelivery{}.prime(core.queue, fourcc("cac3")));
    }
    for (const auto type : {OOA_TRANSPORT_DTS_HD, OOA_TRANSPORT_DTS_HD_2CH}) {
        auto unit = dts_fixture::core(1024);
        const auto exss = dts_fixture::exss(2, 16, true);
        unit.insert(unit.end(), exss.begin(), exss.end());
        Source hd(type);
        hd.push(unit);
        CHECK(!CoreAudioDelivery{}.prime(hd.queue, fourcc("mtct")));
        CHECK(!CoreAudioDelivery{}.prime(hd.queue, fourcc("cec3")));
    }
    Source low_mat(OOA_TRANSPORT_TRUEHD_MAT);
    low_mat.push(hdmi_fixture::major_sync(true));
    low_mat.finish();
    CHECK(!CoreAudioDelivery{}.prime(low_mat.queue, fourcc("mtct")));
}

void callbacks(Source& source, std::uint32_t id, unsigned rate, std::initializer_list<unsigned> sizes) {
    source.finish();
    CoreAudioDelivery out;
    CHECK(out.prime(source.queue, id));
    CHECK(out.status().submitted_frames == 0);
    constexpr double origin = 8192.25;
    std::size_t sent{};
    double time = origin;
    auto size = sizes.begin();
    while (out.status().state == State::running) {
        const unsigned frames = *size;
        if (++size == sizes.end()) size = sizes.begin();
        Bytes buffer(4 * frames, 0xcc);
        const double now = time - 1024;
        out.render(buffer.data(), frames * 4, now, time);
        const auto count = std::min(buffer.size(), source.wire.size() - sent);
        CHECK(std::memcmp(buffer.data(), source.wire.data() + sent, count) == 0);
        CHECK(std::all_of(buffer.data() + count, buffer.data() + buffer.size(), [](auto b) { return b == 0xcc; }));
        sent += count;
        const auto report = out.status();
        CHECK(report.carrier_rate_hz == rate && report.submitted_frames == sent / 4);
        CHECK(report.first_output_sample == origin);
        CHECK(report.state == (now >= origin + source.wire.size() / 4 ? State::drained : State::running));
        time += frames;
    }
    CHECK(sent == source.wire.size());
    out.stop();
    CHECK(out.status().state == State::drained);
}

void ac3_callbacks(std::initializer_list<unsigned> sizes) {
    Source source;
    auto unit = eac3_fixture::ac3_mono();
    for (unsigned i = 0; i < 4; ++i) {
        unit[5] = static_cast<std::uint8_t>(0x40 + i);
        source.push(unit);
    }
    callbacks(source, fourcc("cac3"), 48000, sizes);
}

void enhanced_callbacks() {
    Source enhanced;
    enhanced.push(eac3_fixture::mono_frame(6, false, false).bytes);
    enhanced.push(eac3_fixture::mono_with_joc_oamd());
    callbacks(enhanced, fourcc("cc+3"), 192000, {257, 255, 8215});
    CHECK(enhanced.wire.size() == 2 * 24576);
    Source mat(OOA_TRANSPORT_TRUEHD_MAT);
    for (const auto& unit : hdmi_fixture::mat_units()) mat.push(unit);
    callbacks(mat, fourcc("mtct"), 768000, {257, 255, 15361, 1});
    CHECK(mat.wire.size() == 3 * 61440);
}

void interruptions() {
    Source source;
    auto frame = eac3_fixture::ac3_mono();
    source.push(frame);
    CoreAudioDelivery old;
    CHECK(old.prime(source.queue));
    Bytes b(257 * 4);
    old.render(b.data(), 257 * 4, 0, 64);
    CHECK(old.status().submitted_frames == 257);
    old.interrupt();
    old.stop();
    CHECK(old.status().state == State::interrupted);
    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    source.wire.clear();
    frame[5] |= 5;
    source.push(frame);
    b.assign(b.size(), 0xaa);
    old.render(b.data(), 257 * 4, 257, 321);
    CHECK(b == Bytes(b.size(), 0xaa) && old.status().submitted_frames == 257);
    CoreAudioDelivery next;
    CHECK(next.prime(source.queue));
    next.render(b.data(), 257 * 4, 888, 999);
    CHECK(!std::memcmp(b.data(), source.wire.data(), b.size()));
    CHECK(next.status().first_output_sample == 999 && next.status().submitted_frames == 257);
    const auto last = b;
    next.render(b.data(), 257 * 4, 1145, 1257); // One dropped frame.
    CHECK(next.status().state == State::discontinuity && b == last);

    for (const auto size : {0u, 5u, 8u}) {
        Source invalid;
        invalid.push(frame);
        CoreAudioDelivery out;
        CHECK(out.prime(invalid.queue));
        out.render(b.data(), size, 0, size == 8 ? std::numeric_limits<double>::quiet_NaN() : 0.0);
        CHECK(out.status().state == (size == 8 ? State::discontinuity : State::interrupted));
        CHECK(out.status().submitted_frames == 0 && b == last);
    }
}

void starvation() {
    Source source;
    source.push(eac3_fixture::ac3_mono());
    CoreAudioDelivery out;
    CHECK(out.prime(source.queue));
    Bytes b(1600 * 4, 0xaa);
    out.render(b.data(), 1600 * 4, 0, 64);
    CHECK(out.status().state == State::underrun && out.status().submitted_frames == 1536);
    CHECK(!std::memcmp(b.data(), source.wire.data(), source.wire.size()));
    CHECK(std::all_of(b.data() + 6144, b.data() + b.size(), [](auto byte) { return byte == 0xaa; }));
    source.push(eac3_fixture::ac3_mono());
    b.assign(b.size(), 0xcc);
    // The entire previous buffer counts toward the output cadence, even
    // though its last 64 frames carried no data. Stop just before the end.
    out.render(b.data(), 1600 * 4, 1599.75, 1664);
    CHECK(out.status().submitted_frames == 1536 && b == Bytes(b.size(), 0xcc));
    const auto clock = out.stop();
    CHECK(clock && clock->wakeup_sample == 1599.75 && clock->elapsed_frames == 1535);
    out.render(b.data(), 1600 * 4, 3200, 3264);
    const auto retry = out.stop();
    CHECK(retry && retry->wakeup_sample == clock->wakeup_sample && retry->elapsed_frames == clock->elapsed_frames);
}

void wakeup_clock() {
    for (const auto second : {0.0, 900.0, 1430.5}) {
        Source source;
        source.push(eac3_fixture::ac3_mono());
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes block(512 * 4);
        out.render(block.data(), 2048, 900, 1024);
        block.assign(block.size(), 0xcc);
        out.render(block.data(), 2048, second, 1536);
        if (second <= 900) {
            CHECK(out.status().state == State::discontinuity);
            CHECK(out.status().submitted_frames == 512 && block == Bytes(block.size(), 0xcc));
            continue;
        }
        // Scheduling jitter changes the wakeup interval, not the output interval.
        out.render(block.data(), 2048, 1888, 2048);
        out.render(block.data(), 2048, 2496, 2560);
        CHECK(out.status().state == State::running && out.status().submitted_frames == 1536);
        // Freeze during drain, before inNow reaches the final queued sample.
        out.render(block.data(), 2048, 2496, 3072);
        CHECK(out.status().state == State::discontinuity && out.status().submitted_frames == 1536);
        const auto clock = out.stop();
        CHECK(clock && clock->wakeup_sample == 2496 && clock->elapsed_frames == 1472);
    }
}

void mat_half_frame() {
    // Schedule the last two-word frame separately. Adding 15,359 to
    // any of these three initial sample times rounds to 16,383.5.
    for (const int edge : {-1, 1}) {
        for (const int side : {-1, 0, 1}) {
            Source mat(OOA_TRANSPORT_TRUEHD_MAT);
            mat.push(hdmi_fixture::major_sync());
            mat.finish();
            CoreAudioDelivery out;
            CHECK(out.prime(mat.queue, fourcc("mtct")));
            const double first = 1024.5 + side * 0x1p-42;
            const double last = 16383.5 + edge * 0.5;
            Bytes bytes(15360 * 4, 0xaa);
            out.render(bytes.data(), 15359 * 4, 900, first);
            out.render(bytes.data() + 15359 * 4, 4, 16382, last);
            if (side == edge) { // Just inside the half-frame limit.
                CHECK(out.status().submitted_frames == 15360 && bytes == mat.wire);
                const auto clock = out.stop(last + 1);
                CHECK(out.status().state == State::drained && clock && clock->elapsed_frames == 15360);
            } else {
                CHECK(out.status().state == State::discontinuity && out.status().submitted_frames == 15359);
                CHECK(std::all_of(bytes.end() - 4, bytes.end(), [](auto b) { return b == 0xaa; }));
            }
        }
    }
}

void period_clock() {
    // A single write ends two periods, then another write is scheduled.
    // Stop at an earlier point inside a write or at the first period end.
    for (const unsigned frame : {29u, 1536u}) {
        Source source;
        for (const auto& unit : eac3_fixture::numbered_ac3_mono(3)) source.push(unit);
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes block(3072 * 4);
        out.render(block.data(), 16 * 4, -128, 0);
        out.render(block.data(), 16 * 4, -96, 16.25);
        out.render(block.data(), 3040 * 4, -64, 31.75);
        out.render(block.data(), 32 * 4, -32, 3072.375);
        const auto clock = out.stop(frame + (frame < 32 ? 0.25 : -0.25));
        CHECK(clock && clock->elapsed_frames == frame);
    }
    // One frame per callback, a distinct phase on every write. After
    // wrapping twice, the second AU ends at the oldest retained
    // write or immediately before it.
    constexpr unsigned period = 1536;
    for (const unsigned extra : {0u, 1u}) {
        Source source;
        for (const auto& unit : eac3_fixture::numbered_ac3_mono(4)) source.push(unit);
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes wire(4 * (3 * period + extra));
        for (unsigned i = 0; i < wire.size() / 4; ++i) {
            const double shift = i == 0 ? 0. : (i % 2 ? -0.25 : 0.25);
            out.render(wire.data() + i * 4, 4, i - 4. * period, i + shift);
        }
        CHECK(std::equal(wire.begin(), wire.end(), source.wire.begin()));
        const auto clock = out.stop(2 * period - 0.25);
        CHECK(clock && clock->elapsed_frames == 2 * period);
    }
    // The last period uses one frame per callback. The first AU's
    // boundary has been overwritten with an earlier phase. The second
    // still has its own boundary after the per-write records wrap.
    constexpr unsigned completed = period + 2;
    for (const unsigned boundary : {1u, 2u}) {
        Source source;
        CHECK(source.api.prepare_output(source.queue, completed + 1) == OOA_TRANSPORT_OK);
        for (const auto& frame : eac3_fixture::numbered_ac3_mono(completed + 1)) source.push(frame);
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes wire(4 * (completed * period + 1));
        const auto write = [&](unsigned start, unsigned length, double phase) {
            out.render(wire.data() + 4 * start, 4 * length, start - (completed + 1.) * period, start + phase);
        };
        write(0, 1, 0.);
        write(1, period - 1, 0.25);
        for (unsigned i = 1; i < completed - 1; ++i) write(i * period, period, i % 2 ? -0.25 : 0.25);
        for (unsigned i = (completed - 1) * period; i <= completed * period; ++i)
            write(i, 1, i % 2 ? -0.25 : 0.25);
        CHECK(std::equal(wire.begin(), wire.end(), source.wire.begin()));
        const auto clock = out.stop(boundary * period - 0.25);
        CHECK(clock && clock->elapsed_frames == (boundary == 1 ? period - 1 : 2 * period));
    }
    // Output minus the first sample rounds to an exact half-frame in
    // either direction. The sign of the low part determines the start
    // of the write that completed AU 2, even after crossing zero.
    for (const double edge : {-0.5, 0.5}) {
        Source source;
        for (const auto& frame : eac3_fixture::numbered_ac3_mono(3)) source.push(frame);
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes block(2 * period * 4);
        out.render(block.data(), (2 * period - 1) * 4, -4000, 1. - 2 * period);
        out.render(block.data(), 4, -128, std::nextafter(edge, 0.));
        out.render(block.data(), 4, -64, 1.25);
        const auto clock = out.stop(std::nextafter(1. + edge, 1.));
        CHECK(clock && clock->elapsed_frames == (edge < 0 ? 3072 : 3071));
    }
    // Measuring back from the end of the write would round the instant
    // just before the second AU up to its boundary.
    {
        Source source;
        for (const auto& frame : eac3_fixture::numbered_ac3_mono(4)) source.push(frame);
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes block(4096 * 4);
        out.render(block.data(), 4096 * 4, -256, 0);
        out.render(block.data(), 128 * 4, std::nextafter(1536., 0.), 4096);
        const auto clock = out.stop();
        CHECK(clock && clock->elapsed_frames == 1535);
    }
    // Crossing time zero with a sub-ULP phase change at AU 2 can
    // lose that delay when the output origin is stored as one double.
    // The next write may have a larger delay of its own.
    for (const double delay : {0., 0x1p-43}) {
        Source source;
        for (const auto& frame : eac3_fixture::numbered_ac3_mono(4)) source.push(frame);
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes block(3000 * 4);
        out.render(block.data(), 3000 * 4, -4000, -3000);
        out.render(block.data(), 512 * 4, -2000, delay);
        out.render(block.data(), 512 * 4, -500, 512.25);
        out.render(block.data(), 512 * 4, 72, 1024);
        const auto clock = out.stop();
        CHECK(clock && clock->elapsed_frames == (delay > 0 ? 3071u : 3072u));
    }
    // A late second write and an early third one. The third straddles
    // the AC-3 boundary at 1536. A nominal time would replay a whole AU.
    for (const auto wake : {1800.0, 2559.5, 2559.75}) {
        Source source;
        for (const auto& frame : eac3_fixture::numbered_ac3_mono(2)) source.push(frame);
        source.finish();
        CoreAudioDelivery out;
        CHECK(out.prime(source.queue));
        Bytes block(1024 * 4);
        out.render(block.data(), 512 * 4, 800, 1024);
        out.render(block.data(), 512 * 4, 1100, 1536.25);
        out.render(block.data(), 1024 * 4, 1799, 2047.75);
        out.render(block.data(), 256 * 4, wake, 3072);
        CHECK(out.status().state == State::running);
        const auto clock = out.stop();
        const auto expected = wake == 1800.0 ? 775u : wake < 2559.75 ? 1535u : 1536u;
        CHECK(clock && clock->wakeup_sample == wake && clock->elapsed_frames == expected);
    }
}

// The callback stops after the HAL loses the route or skips output time.
// The host stops the run, resets the queue and refills from the AU that
// holds the last sample time the HAL reported as current, then primes a
// new run on the restarted device clock. Prefetched bytes never count.
void dropout_recovery() {
    constexpr unsigned units = 4, period = 1536, latency = 128; // The test queue holds four periods.
    const auto frames = eac3_fixture::numbered_ac3_mono(units);
    Source whole;
    for (const auto& frame : frames) whole.push(frame);
    whole.finish();
    const auto& full = whole.wire;
    CHECK(full.size() == 4u * units * period);
    enum Fault { route_lost, output_skipped };
    for (const unsigned size : {512u, 257u}) {
        const unsigned cycles = (units * period + size - 1) / size;
        for (const auto fault : {route_lost, output_skipped}) {
            for (const unsigned before : {0u, 1u, cycles / 2, cycles - 1}) {
                // The first callback sets the origin, so it cannot skip.
                if (fault == output_skipped && !before) continue;
                Source source;
                for (const auto& frame : frames) source.push(frame);
                source.finish();
                CoreAudioDelivery out;
                CHECK(out.prime(source.queue));
                Bytes received;
                constexpr double start = 4096.5;
                double time = start, now = 0;
                const auto render = [&](CoreAudioDelivery& run, Bytes& sink, unsigned total) {
                    Bytes block(4 * size, 0xcc);
                    now = time - latency;
                    run.render(block.data(), 4 * size, now, time);
                    const auto copied = std::min(block.size(), 4 * total - sink.size());
                    sink.insert(sink.end(), block.begin(), block.begin() + copied);
                    CHECK(run.status().submitted_frames == sink.size() / 4);
                    CHECK(std::all_of(block.begin() + copied, block.end(), [](auto b) { return b == 0xcc; }));
                    time += size;
                };
                for (unsigned i = 0; i < before; ++i) {
                    render(out, received, units * period);
                    CHECK(out.status().state == State::running);
                }
                const auto last_now = before ? now : 0.0;
                const unsigned submitted = before * size;
                if (fault == route_lost) {
                    out.interrupt();
                } else {
                    time += 1; // The device skipped one frame of output time.
                    render(out, received, submitted);
                }
                CHECK(out.status().state == (fault == route_lost ? State::interrupted : State::discontinuity));
                CHECK(out.status().submitted_frames == submitted && received.size() == 4 * submitted);
                CHECK(std::equal(received.begin(), received.end(), full.begin()));
                const auto clock = out.stop();
                CHECK(clock.has_value() == bool(before));
                // The callback can prefetch past what reached the HAL.
                ooa_transport_period head{};
                const auto peeked = source.api.peek_output(source.queue, &head);
                const auto prefetched = (submitted + period - 1) / period * period;
                if (prefetched == units * period) CHECK(peeked == OOA_TRANSPORT_END);
                else CHECK(peeked == OOA_TRANSPORT_OK && head.first_carrier_frame == prefetched);

                const auto origin = out.status().first_output_sample;
                if (submitted) CHECK(origin == start);
                const auto played = clock ? clock->elapsed_frames : 0;
                const auto resume = static_cast<unsigned>(played / period);
                const auto confirmed = before > 1 ? (before - 1) * size - latency : 0;
                CHECK(played == confirmed && (!clock || clock->wakeup_sample == last_now));
                received.resize(4 * resume * period);
                CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
                for (unsigned i = resume; i < units; ++i) source.push(frames[i]);
                source.finish();
                CoreAudioDelivery next;
                CHECK(next.prime(source.queue));
                constexpr double restart = 900.25;
                time = restart;
                Bytes resumed;
                const auto remaining = (units - resume) * period;
                do {
                    render(next, resumed, remaining);
                    CHECK(next.status().state == (now >= restart + remaining ? State::drained : State::running));
                } while (next.status().state == State::running);
                CHECK(next.status().first_output_sample == restart);
                received.insert(received.end(), resumed.begin(), resumed.end());
                CHECK(received == full);
            }
        }
    }
}

} // namespace

int main() try {
    selection();
    unsupported();
    ac3_callbacks({512});
    ac3_callbacks({257, 255, 300, 303});
    ac3_callbacks({1536});
    ac3_callbacks({4103, 2088});
    enhanced_callbacks();
    interruptions();
    mat_half_frame();
    period_clock();
    starvation();
    wakeup_clock();
    dropout_recovery();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
